/*
 * bionz_looks.so — Zero-libc LD_PRELOAD runtime look loader for Sony DSC-RX100M2 (v1.10)
 *
 * IMPORTANT: EXPERIMENTAL — DO NOT STAGE PERSISTENTLY ON /setting UNTIL
 * RAM-ONLY `rx100_isp_test` AND A PROVEN RECOVERY PATH ARE VERIFIED ON HARDWARE.
 *
 * Linked with src/sonyld_2seg.ld so `/lib/libsonyld.so` accepts it:
 *   - Exactly 2 PT_LOAD segments (RX + RW), SysV DT_HASH, lazy binding, DT_NEEDED libsonydl.so.
 *
 * Hooks WrapperCreativeStyle::setCreativeStyle(...) in wrapperCreativeStyle.so:
 *   - Valid RX100 II Creative Style menu enum values: {1, 2, 7, 8, 9, 12}.
 *   - Enum 1 (Standard) restores stock ISP writers + snapshot BEFORE calling Sony's handler.
 *   - Enums {2, 7, 8, 9, 12} load `/mnt/LOOKS/slot_XX.blook` (v2) after Sony's handler succeeds.
 */

#include <stdint.h>
#include "isp_engine.h"

#define RTLD_LAZY   0x00001
#define RTLD_NOLOAD 0x00004
#define RTLD_NEXT   ((void *)-1)

extern void *dlopen(const char *filename, int flags);
extern void *dlsym(void *handle, const char *symbol);

static const char SYM_SET_CREATIVE_STYLE[] =
    "_ZN20WrapperCreativeStyle16setCreativeStyleEP15ViewBaseProductNS_22WRAPPER_CREATIVE_STYLEEiiii";

typedef int (*fn_set_creative_style_t)(
    void *self, void *view_base, int style_enum,
    int style_box_idx, int contrast, int saturation, int sharpness);

static fn_set_creative_style_t g_real_set_creative_style = 0;
static uint32_t g_avcam_pa = CAM_AVCAM_DEFAULT_PA;
static int g_active_custom = 0;
static struct isp_snapshot g_stock_snap;    /* stock state behind the active look; refreshed per apply */
static struct isp_snapshot g_scratch_snap;  /* static: keep 2 KB off Sony's UI thread stack */

/*
 * Sony's handler only queues the ISP update (requestModelExecute). Give it a head start before
 * sampling: two equal reads could otherwise both predate the update. Tune on hardware.
 */
#define QUEUED_UPDATE_WAIT_MS 200u

static void log_line(const char *msg) {
    int fd = (int)sys_open("/mnt/LOOKS/bionz_looks.log",
                           SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND, 0644);
    if (fd >= 0) {
        tiny_puts_fd(fd, msg);
        sys_close(fd);
    }
}

static int is_allowed_custom_slot(int style_enum) {
    return (style_enum >= 2 && style_enum <= 13);
}

static void build_slot_path(int style_enum, char out[64]) {
    const char *prefix = "/mnt/LOOKS/slot_";
    const char *suffix = ".blook";
    int i = 0;
    while (prefix[i]) { out[i] = prefix[i]; i++; }
    int s = (style_enum < 0) ? 0 : (style_enum > 99 ? 99 : style_enum);
    out[i++] = (char)('0' + (s / 10));
    out[i++] = (char)('0' + (s % 10));
    int j = 0;
    while (suffix[j]) { out[i++] = suffix[j++]; }
    out[i] = '\0';
}

__attribute__((visibility("default")))
int _ZN20WrapperCreativeStyle16setCreativeStyleEP15ViewBaseProductNS_22WRAPPER_CREATIVE_STYLEEiiii(
    void *self,
    void *view_base,
    int style_enum,
    int style_box_idx,
    int contrast,
    int saturation,
    int sharpness);

static fn_set_creative_style_t resolve_real_handler(void) {
    if (g_real_set_creative_style) return g_real_set_creative_style;

    /* Prefer explicit handle to wrapperCreativeStyle.so (H9: avoids RTLD_NEXT miss under sonyld) */
    void *h = dlopen("/usr/lib/wrapperCreativeStyle.so", RTLD_LAZY | RTLD_NOLOAD);
    void *sym = h ? dlsym(h, SYM_SET_CREATIVE_STYLE) : 0;
    if (!sym || sym == (void *)_ZN20WrapperCreativeStyle16setCreativeStyleEP15ViewBaseProductNS_22WRAPPER_CREATIVE_STYLEEiiii) {
        sym = dlsym(RTLD_NEXT, SYM_SET_CREATIVE_STYLE);
    }
    if (!sym || sym == (void *)_ZN20WrapperCreativeStyle16setCreativeStyleEP15ViewBaseProductNS_22WRAPPER_CREATIVE_STYLEEiiii) {
        return 0;
    }
    g_real_set_creative_style = (fn_set_creative_style_t)sym;
    return g_real_set_creative_style;
}

__attribute__((visibility("default")))
int _ZN20WrapperCreativeStyle16setCreativeStyleEP15ViewBaseProductNS_22WRAPPER_CREATIVE_STYLEEiiii(
    void *self,
    void *view_base,
    int style_enum,
    int style_box_idx,
    int contrast,
    int saturation,
    int sharpness)
{
    fn_set_creative_style_t real_fn = resolve_real_handler();
    if (!real_fn) {
        log_line("[bionz_looks] ERROR: failed to resolve real setCreativeStyle\n");
        return -1;
    }

    /* H2: Always un-patch writers BEFORE calling Sony's handler so stock ISP writes succeed */
    if (g_active_custom) {
        if (isp_restore_stock(g_avcam_pa, &g_stock_snap) == ISP_OK) {
            g_active_custom = 0;
            g_stock_snap.valid = 0; /* never compose the next look with an old snapshot */
        } else {
            log_line("[bionz_looks] WARN: pre-call isp_restore_stock failed\n");
        }
    }

    int ret = real_fn(self, view_base, style_enum, style_box_idx, contrast, saturation, sharpness);
    /* H9: Never apply a look if Sony's handler rejected the Creative Style */
    if (ret != 0) {
        return ret;
    }

    /* H7: Enum 1 (Standard) is always stock */
    if (style_enum == 1 || !is_allowed_custom_slot(style_enum)) {
        return ret;
    }

    char path[64];
    build_slot_path(style_enum, path);

    struct blook_v2 blk;
    if (load_blook_file(path, &blk) == 0) {
        blk.name[31] = '\0';
        struct isp_readback rb;
        int rc = isp_take_stock_snapshot(g_avcam_pa, &g_stock_snap, &g_scratch_snap,
                                         QUEUED_UPDATE_WAIT_MS);
        if (rc == ISP_OK) {
            rc = isp_apply_blook(g_avcam_pa, &blk, &g_stock_snap, &rb);
        }
        if (rc == ISP_OK) {
            g_active_custom = 1;
            log_line("[bionz_looks] applied ");
            log_line(blk.name);
            log_line(rb.bad_words == 0u ? " (rb ok)\n" : " (rb mismatch)\n");
        } else {
            log_line("[bionz_looks] REFUSED apply: ");
            log_line(isp_strerror(rc));
            log_line("\n");
        }
    }

    return ret;
}

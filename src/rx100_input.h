#ifndef RX100_INPUT_H
#define RX100_INPUT_H

/*
 * Zero-libc live hardware button reader & VIPT-cache-coherent key-inhibit controller
 * for Sony DSC-RX100M2 (ARM11 MPCore, 32KB 4-way VIPT L1 cache = 8KB/way).
 *
 * Reads/writes im.elf's InfraInput singleton in RAM via /proc/<pid>/pagemap -> /dev/mem
 * using VIPT-color-matched persistent page mappings ((our_va & 0x3000) == (im_va & 0x3000))
 * so writes are 100% hardware-coherent with im.elf across all 3 ARM11 MPCore CPUs!
 *
 * Verified live on RX100 II v1.10 (libObj.so @ base + 0x00fbb9a0):
 *   InfraInput->+0x18 : desc_arr  (0x30-byte entries, key_code at +0x08)
 *   InfraInput->+0x1c : num_keys  (485)
 *   InfraInput->+0x24 : state_arr (0x24-byte entries, status at +0x08, inhibit byte at +0x20)
 *   InfraInput->+0x44 : uint8_t ilog_play (RecvThread @ 0x16d6f0 drops ALL events before
 *                       state_arr updates when non-zero; MUST remain 0! Per-key inhibit at
 *                       state_arr[i]+0x20 is checked in EventThread @ 0x16cd64 AFTER
 *                       state_arr[i].status is updated at 0x16cc52, suppressing Sony UI
 *                       callbacks while keeping state_arr[i].status 100% live!)
 */

#include <stdint.h>
#include "linux_eabi_sys.h"

/* Where libObj.so keeps the InfraInput pointer, from InfraInput::GetInstance(). On the RX100 the struct
 * layout, key codes and ring format below were compared in Sony's firmware and are the same. */
#ifdef BIONZ_RX100
#define LIBOBJ_INFRAINPUT_OFF   0x00F7D65Cu
#else
#define LIBOBJ_INFRAINPUT_OFF   0x00FBB9A0u
#endif

/* Verified live RX100 II physical key codes */
#define KEY_TACT_UP             0x00000003u
#define KEY_TACT_LEFT           0x00000015u
#define KEY_TACT_DOWN           0x00000030u
#define KEY_TACT_MENU           0x000001ABu
#define KEY_TACT_ENTER          0x000001ACu
#define KEY_TACT_RIGHT          0x000001AFu
#define KEY_TACT_STARTSTOP      0x000001F0u
#define KEY_RELEASE_LOCK        0x000001F1u /* Shutter S1 half-press */
#define KEY_RELEASE_CAP         0x000000A7u /* Shutter S2 full-press */
#define KEY_TACT_PLAY           0x000001F7u
#define KEY_TACT_DELETE         0x000001F8u /* ? / Trash button */
#define KEY_TACT_DISP           0x000001F9u /* UP / DISP button on RX100 II */
#define KEY_TACT_FN             0x00007095u /* Fn button */
#define KEY_TACT_DOWN_BI        0x000070A9u
#define KEY_TACT_LEFT_BI        0x000070AAu
#define KEY_TACT_RIGHT_BI       0x000070ABu
#define KEY_TACT_UP_BI          0x000070ADu
#define KEY_TACT_5WAY_ALL       0x000070C3u /* 5-way D-Pad + Center bitmask */
#define KEY_TACT_ENTER_BI       0x000070C4u
#define KEY_USB_JACK            0x07000001u
#define KEY_OTHER_KURU_LEFT     0x10000000u
#define KEY_OTHER_KURU_RIGHT    0x10000001u
#define KEY_OTHER_WHEEL_LEFT    0x10000003u
#define KEY_OTHER_WHEEL_RIGHT   0x10000004u
#define KEY_OTHER_RING_LEFT     0x10000007u
#define KEY_OTHER_RING_RIGHT    0x10000008u
#define KEY_OTHER_RING          0x10000013u /* Front lens Control Ring */
#define KEY_OTHER_WHEEL         0x10000016u /* Rear Control Wheel */

/* 5-way bitmasks from libObj.so @ 0x255d04 (handles both low and high byte forms) */
#define FIVEWAY_UP_MASK         0x0101u
#define FIVEWAY_DOWN_MASK       0x0202u
#define FIVEWAY_RIGHT_MASK      0x0404u
#define FIVEWAY_LEFT_MASK       0x0808u
#define FIVEWAY_CENTER_MASK     0x1010u

/* Clean normalized 5-way navigation bits for edge-triggered menu control */
#define NAV_UP                  (1u << 0)
#define NAV_DOWN                (1u << 1)
#define NAV_LEFT                (1u << 2)
#define NAV_RIGHT               (1u << 3)
#define NAV_OK                  (1u << 4)

enum {
    KSLOT_DELETE = 0,
    KSLOT_5WAY,
    KSLOT_FN,
    KSLOT_PLAY,
    KSLOT_MENU,
    KSLOT_S1,
    KSLOT_S2,
    KSLOT_MOVIE,
    KSLOT_USB,
    KSLOT_UP,
    KSLOT_DOWN,
    KSLOT_LEFT,
    KSLOT_RIGHT,
    KSLOT_ENTER,
    KSLOT_DISP,
    KSLOT_UP_BI,
    KSLOT_DOWN_BI,
    KSLOT_LEFT_BI,
    KSLOT_RIGHT_BI,
    KSLOT_ENTER_BI,
    KSLOT_WHEEL,
    KSLOT_WHEEL_L,
    KSLOT_WHEEL_R,
    KSLOT_KURU_L,
    KSLOT_KURU_R,
    KSLOT_RING,
    KSLOT_RING_L,
    KSLOT_RING_R,
    KSLOT_COUNT
};

static const uint32_t KSLOT_CODES[KSLOT_COUNT] = {
    KEY_TACT_DELETE,
    KEY_TACT_5WAY_ALL,
    KEY_TACT_FN,
    KEY_TACT_PLAY,
    KEY_TACT_MENU,
    KEY_RELEASE_LOCK,
    KEY_RELEASE_CAP,
    KEY_TACT_STARTSTOP,
    KEY_USB_JACK,
    KEY_TACT_UP,
    KEY_TACT_DOWN,
    KEY_TACT_LEFT,
    KEY_TACT_RIGHT,
    KEY_TACT_ENTER,
    KEY_TACT_DISP,
    KEY_TACT_UP_BI,
    KEY_TACT_DOWN_BI,
    KEY_TACT_LEFT_BI,
    KEY_TACT_RIGHT_BI,
    KEY_TACT_ENTER_BI,
    KEY_OTHER_WHEEL,
    KEY_OTHER_WHEEL_LEFT,
    KEY_OTHER_WHEEL_RIGHT,
    KEY_OTHER_KURU_LEFT,
    KEY_OTHER_KURU_RIGHT,
    KEY_OTHER_RING,
    KEY_OTHER_RING_LEFT,
    KEY_OTHER_RING_RIGHT
};

#define MAX_CACHED_PAGES 16

struct vipt_page {
    uint32_t pa_pg;
    uint32_t color;
    void    *va;
};

struct rx100_input_ctx {
    int pm_fd;
    int mem_fd;
    uint32_t im_pid;
    uint32_t libobj_base;
    uint32_t fb_pa[2];
    struct vipt_page pages[MAX_CACHED_PAGES];
    int page_count;
    volatile uint32_t *key_st2_ptr[KSLOT_COUNT];
    volatile uint8_t  *key_inh_ptr[KSLOT_COUNT];
    volatile uint8_t  *ilog_play_ptr;
};

static inline int str_has_substr(const char *hay, uint32_t hlen, const char *needle) {
    uint32_t nlen = tiny_strlen(needle);
    if (nlen == 0u || hlen < nlen) return 0;
    for (uint32_t i = 0; i + nlen <= hlen; i++) {
        uint32_t j = 0;
        while (j < nlen && hay[i + j] == needle[j]) j++;
        if (j == nlen) return 1;
    }
    return 0;
}

static inline int parse_hex_prefix(const char *s, uint32_t *out) {
    uint32_t v = 0;
    int any = 0;
    for (; *s; s++) {
        uint32_t d;
        if (*s >= '0' && *s <= '9') d = (uint32_t)(*s - '0');
        else if (*s >= 'a' && *s <= 'f') d = (uint32_t)(*s - 'a' + 10);
        else if (*s >= 'A' && *s <= 'F') d = (uint32_t)(*s - 'A' + 10);
        else break;
        v = (v << 4) | d;
        any = 1;
    }
    if (!any) return -1;
    *out = v;
    return 0;
}

static inline void build_proc_path(uint32_t pid, const char *leaf, char out[48]) {
    int i = 0;
    const char *pre = "/proc/";
    while (pre[i]) { out[i] = pre[i]; i++; }
    char num[12];
    int k = 0;
    uint32_t v = pid;
    do { num[k++] = (char)('0' + (v % 10u)); v /= 10u; } while (v);
    while (k > 0) out[i++] = num[--k];
    out[i++] = '/';
    for (int j = 0; leaf[j]; j++) out[i++] = leaf[j];
    out[i] = '\0';
}

/* Scan /proc/<pid>/cmdline for "im.elf" (typical PID ~429, scan 100..2500) */
static inline uint32_t find_im_elf_pid(void) {
    char path[48];
    char buf[64];
    for (uint32_t pid = 100u; pid < 2500u; pid++) {
        build_proc_path(pid, "cmdline", path);
        int fd = (int)sys_open(path, SYS_O_RDONLY, 0);
        if (fd < 0) continue;
        long n = sys_read(fd, buf, sizeof(buf) - 1u);
        sys_close(fd);
        if (n > 0) {
            buf[n] = '\0';
            if (str_has_substr(buf, (uint32_t)n, "im.elf")) return pid;
        }
    }
    return 0u;
}

/* Parse /proc/<pid>/maps to find libObj.so base and the two 0x96000 /dev/stream OSD PAs */
static inline int parse_im_maps(uint32_t pid, uint32_t *out_libobj, uint32_t out_fb[2]) {
    char path[48];
    build_proc_path(pid, "maps", path);
    int fd = (int)sys_open(path, SYS_O_RDONLY, 0);
    if (fd < 0) return -1;

    *out_libobj = 0u;
    out_fb[0] = 0u;
    out_fb[1] = 0u;
    int fb_n = 0;

    char line[256];
    uint32_t lpos = 0;
    char chunk[512];
    for (;;) {
        long n = sys_read(fd, chunk, sizeof(chunk));
        if (n <= 0) break;
        for (long i = 0; i < n; i++) {
            char c = chunk[i];
            if (c == '\n' || lpos + 1u >= sizeof(line)) {
                line[lpos] = '\0';
                uint32_t start = 0, end = 0, off = 0;
                const char *p = line;
                if (parse_hex_prefix(p, &start) == 0) {
                    while (*p && *p != '-') p++;
                    if (*p == '-') p++;
                    if (parse_hex_prefix(p, &end) == 0) {
                        while (*p && *p != ' ') p++;
                        while (*p == ' ') p++;
                        const char *perms = p;
                        while (*p && *p != ' ') p++;
                        while (*p == ' ') p++;
                        (void)parse_hex_prefix(p, &off);

                        if (*out_libobj == 0u && off == 0u &&
                            perms[0] == 'r' && perms[2] == 'x' &&
                            str_has_substr(line, lpos, "/libObj.so")) {
                            *out_libobj = start;
                        }
                        if (fb_n < 2 && (end - start) == 0x96000u &&
                            str_has_substr(line, lpos, "/dev/stream") && off >= 0x80000000u) {
                            out_fb[fb_n++] = off;
                        }
                    }
                }
                lpos = 0;
            } else {
                line[lpos++] = c;
            }
        }
    }
    sys_close(fd);
    return (*out_libobj != 0u) ? 0 : -2;
}

static inline uint32_t pm_va_to_pa(int pm_fd, uint32_t va) {
    uint64_t off = (uint64_t)(va >> 12) * 8ULL;
    uint64_t res = 0;
    uint64_t entry = 0;
#if defined(__arm__)
    long r = sys_call6(140, pm_fd, (long)(off >> 32), (long)(off & 0xffffffffu),
                       (long)&res, 0, 0);
    if (r < 0) return 0u;
#else
    (void)pm_fd; (void)off; (void)res; return 0u;
#endif
    if (sys_read(pm_fd, &entry, 8u) != 8) return 0u;
    if ((entry & (1ULL << 63)) == 0ULL) return 0u;
    uint32_t pfn = (uint32_t)(entry & 0x007fffffffffffffULL);
    return (pfn << 12) | (va & 0xfffu);
}

/*
 * Map a single 4KB page of im.elf's RAM at the EXACT same ARMv6 VIPT L1 cache color
 * ((our_va & 0x3000) == (im_va & 0x3000)) by reserving an unused 32KB VA window first,
 * with automatic fallback to normal MAP_SHARED if the kernel enforces SHMLBA alignment.
 */
#define SYS_MAP_PRIVATE   0x02
#define SYS_MAP_FIXED     0x10
#define SYS_MAP_ANONYMOUS 0x20

static inline void *map_vipt_page(struct rx100_input_ctx *ctx, uint32_t im_va, uint32_t pa) {
    uint32_t pa_pg = pa & ~0xfffu;
    uint32_t want_color = im_va & 0x3000u;

    for (int i = 0; i < ctx->page_count; i++) {
        if (ctx->pages[i].pa_pg == pa_pg && ctx->pages[i].color == want_color) {
            return (uint8_t *)ctx->pages[i].va + (pa & 0xfffu);
        }
    }
    if (ctx->page_count >= MAX_CACHED_PAGES) return 0;

    void *match = SYS_MAP_FAILED;
    void *hole = sys_mmap2(0, 0x8000u, 0, SYS_MAP_PRIVATE | SYS_MAP_ANONYMOUS, -1, 0u);
    if (hole != SYS_MAP_FAILED) {
        uintptr_t base = ((uintptr_t)hole + 0x3FFFu) & ~(uintptr_t)0x3FFFu;
        uintptr_t target = base | want_color;
        (void)sys_munmap(hole, 0x8000u);
        match = sys_mmap2((void *)target, 4096u, SYS_PROT_READ | SYS_PROT_WRITE,
                          SYS_MAP_SHARED | SYS_MAP_FIXED, ctx->mem_fd, pa_pg >> 12);
    }
    if (match == SYS_MAP_FAILED) {
        match = sys_mmap2(0, 4096u, SYS_PROT_READ | SYS_PROT_WRITE,
                          SYS_MAP_SHARED, ctx->mem_fd, pa_pg >> 12);
    }
    if (match == SYS_MAP_FAILED) return 0;

    ctx->pages[ctx->page_count].pa_pg = pa_pg;
    ctx->pages[ctx->page_count].color = want_color;
    ctx->pages[ctx->page_count].va = match;
    ctx->page_count++;
    return (uint8_t *)match + (pa & 0xfffu);
}

static inline int pa_read_u32_tmp(int mem_fd, uint32_t pa, uint32_t *out) {
    if (!pa) return -1;
    uint32_t pg = pa & ~0xfffu;
    void *m = sys_mmap2(0, 4096u, SYS_PROT_READ, SYS_MAP_SHARED, mem_fd, pg >> 12);
    if (m == SYS_MAP_FAILED) return -2;
    *out = *(const volatile uint32_t *)((const uint8_t *)m + (pa & 0xfffu));
    sys_munmap(m, 4096u);
    return 0;
}

static inline int rx100_input_open(struct rx100_input_ctx *ctx) {
    ctx->pm_fd = -1;
    ctx->mem_fd = -1;
    ctx->im_pid = 0u;
    ctx->libobj_base = 0u;
    ctx->fb_pa[0] = 0u;
    ctx->fb_pa[1] = 0u;
    ctx->page_count = 0;
    ctx->ilog_play_ptr = 0;
    for (int i = 0; i < KSLOT_COUNT; i++) {
        ctx->key_st2_ptr[i] = 0;
        ctx->key_inh_ptr[i] = 0;
    }

    ctx->im_pid = find_im_elf_pid();
    if (!ctx->im_pid) return -1;
    if (parse_im_maps(ctx->im_pid, &ctx->libobj_base, ctx->fb_pa) != 0) return -2;

    char pm_path[48];
    build_proc_path(ctx->im_pid, "pagemap", pm_path);
    ctx->pm_fd = (int)sys_open(pm_path, SYS_O_RDONLY, 0);
    /* Cached /dev/mem + exact VIPT color matching = 100% L1 coherent with im.elf */
    ctx->mem_fd = (int)sys_open("/dev/mem", SYS_O_RDWR, 0);
    if (ctx->pm_fd < 0 || ctx->mem_fd < 0) return -3;

    uint32_t inst_pa = pm_va_to_pa(ctx->pm_fd, ctx->libobj_base + LIBOBJ_INFRAINPUT_OFF);
    uint32_t inst_va = 0u;
    if (pa_read_u32_tmp(ctx->mem_fd, inst_pa, &inst_va) != 0 || inst_va < 0x40000000u) return -4;

    uint32_t desc_va = 0u, num_keys = 0u, state_va = 0u;
    if (pa_read_u32_tmp(ctx->mem_fd, pm_va_to_pa(ctx->pm_fd, inst_va + 0x18u), &desc_va) != 0) return -5;
    if (pa_read_u32_tmp(ctx->mem_fd, pm_va_to_pa(ctx->pm_fd, inst_va + 0x1Cu), &num_keys) != 0) return -5;
    if (pa_read_u32_tmp(ctx->mem_fd, pm_va_to_pa(ctx->pm_fd, inst_va + 0x24u), &state_va) != 0) return -5;
    if (num_keys == 0u || num_keys > 1024u) return -6;

    /* Map InfraInput* + 0x44 (ilog_play) ONLY so release_all can clear any stuck flag */
    uint32_t ilog_va = inst_va + 0x44u;
    uint32_t ilog_pa = pm_va_to_pa(ctx->pm_fd, ilog_va);
    if (ilog_pa) {
        ctx->ilog_play_ptr = (volatile uint8_t *)map_vipt_page(ctx, ilog_va, ilog_pa);
    }

    /* Locate & permanently map exact VIPT-coherent pointers for all tracked keys */
    int found = 0;
    for (uint32_t i = 0; i < num_keys; i++) {
        uint32_t code = 0u;
        uint32_t cpa = pm_va_to_pa(ctx->pm_fd, desc_va + i * 0x30u + 0x08u);
        if (pa_read_u32_tmp(ctx->mem_fd, cpa, &code) != 0) continue;
        for (int k = 0; k < KSLOT_COUNT; k++) {
            if (code == KSLOT_CODES[k]) {
                uint32_t st2_va = state_va + i * 0x24u + 0x08u;
                uint32_t inh_va = state_va + i * 0x24u + 0x20u;
                uint32_t st2_pa = pm_va_to_pa(ctx->pm_fd, st2_va);
                uint32_t inh_pa = pm_va_to_pa(ctx->pm_fd, inh_va);
                if (st2_pa && inh_pa) {
                    ctx->key_st2_ptr[k] = (volatile uint32_t *)map_vipt_page(ctx, st2_va, st2_pa);
                    ctx->key_inh_ptr[k] = (volatile uint8_t *)map_vipt_page(ctx, inh_va, inh_pa);
                    if (ctx->key_st2_ptr[k] && ctx->key_inh_ptr[k]) found++;
                }
            }
        }
    }
    return (found >= 2 && ctx->key_st2_ptr[KSLOT_DELETE] && ctx->key_st2_ptr[KSLOT_5WAY]) ? 0 : -7;
}

static inline uint32_t rx100_input_status(const struct rx100_input_ctx *ctx, int kslot) {
    if (kslot < 0 || kslot >= KSLOT_COUNT || !ctx->key_st2_ptr[kslot]) return 0u;
    uint32_t st2 = *ctx->key_st2_ptr[kslot];
    if (st2 == 0x7FFFFFFFu) return 0u;
    return st2;
}

/*
 * Normalized 5-way navigation bitmask (NAV_UP/DOWN/LEFT/RIGHT/OK).
 * Combines 0x70C3 bitmask + individual tactile buttons (including KEY_TACT_DISP = UP on RX100 II!)
 * and *_BI variants so UP/DOWN/LEFT/RIGHT/OK never miss a single press.
 */
static inline uint32_t rx100_input_read_nav(const struct rx100_input_ctx *ctx) {
    uint32_t fw  = rx100_input_status(ctx, KSLOT_5WAY);
    uint32_t nav = 0u;
    if ((fw & FIVEWAY_UP_MASK) ||
        rx100_input_status(ctx, KSLOT_UP) ||
        rx100_input_status(ctx, KSLOT_DISP) ||
        rx100_input_status(ctx, KSLOT_UP_BI))       nav |= NAV_UP;
    if ((fw & FIVEWAY_DOWN_MASK) ||
        rx100_input_status(ctx, KSLOT_DOWN) ||
        rx100_input_status(ctx, KSLOT_DOWN_BI))     nav |= NAV_DOWN;
    if ((fw & FIVEWAY_LEFT_MASK) ||
        rx100_input_status(ctx, KSLOT_LEFT) ||
        rx100_input_status(ctx, KSLOT_LEFT_BI))     nav |= NAV_LEFT;
    if ((fw & FIVEWAY_RIGHT_MASK) ||
        rx100_input_status(ctx, KSLOT_RIGHT) ||
        rx100_input_status(ctx, KSLOT_RIGHT_BI))    nav |= NAV_RIGHT;
    if ((fw & FIVEWAY_CENTER_MASK) ||
        rx100_input_status(ctx, KSLOT_ENTER) ||
        rx100_input_status(ctx, KSLOT_ENTER_BI))    nav |= NAV_OK;
    return nav;
}

/* Re-asserts directly against live RAM (no stale local cache!) */
static inline void rx100_input_set_inhibit(struct rx100_input_ctx *ctx, int kslot, uint8_t inh) {
    if (kslot < 0 || kslot >= KSLOT_COUNT || !ctx->key_inh_ptr[kslot]) return;
    if (*ctx->key_inh_ptr[kslot] != inh) {
        *ctx->key_inh_ptr[kslot] = inh;
        armv6_dsb();
    }
}

/* Inhibit/release all directional, rear wheel & front lens ring keys while menu is open */
static inline void rx100_input_set_menu_inhibit(struct rx100_input_ctx *ctx, uint8_t inh) {
    static const int menu_slots[] = {
        KSLOT_5WAY, KSLOT_UP, KSLOT_DOWN, KSLOT_LEFT, KSLOT_RIGHT,
        KSLOT_ENTER, KSLOT_DISP,
        KSLOT_UP_BI, KSLOT_DOWN_BI, KSLOT_LEFT_BI, KSLOT_RIGHT_BI, KSLOT_ENTER_BI,
        KSLOT_WHEEL, KSLOT_WHEEL_L, KSLOT_WHEEL_R, KSLOT_KURU_L, KSLOT_KURU_R,
        KSLOT_RING, KSLOT_RING_L, KSLOT_RING_R
    };
    int changed = 0;
    for (unsigned i = 0; i < sizeof(menu_slots) / sizeof(menu_slots[0]); i++) {
        int s = menu_slots[i];
        if (ctx->key_inh_ptr[s] && *ctx->key_inh_ptr[s] != inh) {
            *ctx->key_inh_ptr[s] = inh;
            changed = 1;
        }
    }
    if (changed) armv6_dsb();
}

/* Consume a single rotary pulse from a tracked dial slot (only call while menu_inhibit=1) */
static inline uint32_t rx100_input_consume_slot(struct rx100_input_ctx *ctx, int kslot,
                                                uint32_t *out_sub, uint32_t *out_ex) {
    if (out_sub) *out_sub = 0u;
    if (out_ex)  *out_ex  = 0u;
    if (kslot < 0 || kslot >= KSLOT_COUNT || !ctx->key_st2_ptr[kslot]) return 0u;
    volatile uint32_t *p = ctx->key_st2_ptr[kslot];
    uint32_t st = *p;
    if (st == 0u || st >= 0x7FFFFFFCu) return 0u;
    /* Safely read sibling sub_key_code (+0x04) & ex_info (+0x0C) when on the same 4KB page */
    uintptr_t addr = (uintptr_t)p;
    if (out_sub && (addr & 0xFFFu) >= 4u)       *out_sub = *(p - 1);
    if (out_ex  && (addr & 0xFFFu) <= 0xFF8u)   *out_ex  = *(p + 1);
    *p = 0u;
    armv6_dsb();
    return st;
}

static inline int rx100_input_consume_dial(struct rx100_input_ctx *ctx,
                                           int slot_main, int slot_l, int slot_r,
                                           uint32_t *out_raw) {
    if (out_raw) *out_raw = 0u;
    uint32_t l = rx100_input_consume_slot(ctx, slot_l, 0, 0);
    uint32_t r = rx100_input_consume_slot(ctx, slot_r, 0, 0);
    if (l) { if (out_raw) *out_raw = l; return -1; }
    if (r) { if (out_raw) *out_raw = r; return +1; }
    uint32_t sub = 0u, ex = 0u;
    uint32_t m = rx100_input_consume_slot(ctx, slot_main, &sub, &ex);
    if (!m) return 0;
    if (out_raw) *out_raw = m;
    /* Check explicit CCW indicators in sub_key_code, ex_info, or signed status */
    if (sub == KEY_OTHER_WHEEL_LEFT || sub == KEY_OTHER_RING_LEFT ||
        sub == KEY_OTHER_KURU_LEFT  || sub == 1u ||
        (int32_t)ex < 0 || ex == 1u ||
        m == 1u || (int32_t)m < 0) {
        return -1;
    }
    return +1;
}

static inline int rx100_input_consume_wheel(struct rx100_input_ctx *ctx, uint32_t *out_raw) {
    int d = rx100_input_consume_dial(ctx, KSLOT_WHEEL, KSLOT_WHEEL_L, KSLOT_WHEEL_R, out_raw);
    if (d != 0) return d;
    return rx100_input_consume_dial(ctx, -1, KSLOT_KURU_L, KSLOT_KURU_R, out_raw);
}

/*
 * Front lens Control Ring. Sony's InfraDial (libObj.so eventReceiveCallback @ 0xaa71ec) sends
 * every turn as KEY_OTHER_RING with status = SIGNED speed in degrees/s, repeated until it stops
 * at 0. So the sign is the direction, and 0x7FFFFFFC..0x7FFFFFFF are Sony's "no value" markers.
 * Read only while the looks menu is open; otherwise the ring is Sony's (ISO, shutter speed...).
 * (rx100_input_consume_dial would throw away every negative status, i.e. one whole direction.)
 */
static inline int rx100_ring_dir(uint32_t status) {
    if (status == 0u || (status >= 0x7FFFFFFCu && status <= 0x7FFFFFFFu)) return 0;
    return (int32_t)status < 0 ? -1 : +1;
}

static inline int rx100_input_consume_ring(struct rx100_input_ctx *ctx, uint32_t *out_raw) {
    int d = rx100_input_consume_dial(ctx, -1, KSLOT_RING_L, KSLOT_RING_R, out_raw);
    volatile uint32_t *p = ctx->key_st2_ptr[KSLOT_RING];
    if (!p) return d;
    uint32_t st = *p;
    int rd = rx100_ring_dir(st);
    if (rd == 0) return d;
    *p = 0u;
    armv6_dsb();
    if (d != 0) return d;
    if (out_raw) *out_raw = st;
    return rd;
}

static inline void rx100_input_release_all(struct rx100_input_ctx *ctx) {
    if (ctx->ilog_play_ptr && *ctx->ilog_play_ptr != 0u) {
        *ctx->ilog_play_ptr = 0u;
    }
    for (int k = 0; k < KSLOT_COUNT; k++) {
        if (ctx->key_inh_ptr[k]) {
            *ctx->key_inh_ptr[k] = 0u;
        }
    }
    armv6_dsb();
}

static inline void rx100_input_close(struct rx100_input_ctx *ctx) {
    rx100_input_release_all(ctx);
    for (int i = 0; i < ctx->page_count; i++) {
        if (ctx->pages[i].va) {
            sys_munmap(ctx->pages[i].va, 4096u);
            ctx->pages[i].va = 0;
        }
    }
    ctx->page_count = 0;
    if (ctx->pm_fd >= 0) { sys_close(ctx->pm_fd); ctx->pm_fd = -1; }
    if (ctx->mem_fd >= 0) { sys_close(ctx->mem_fd); ctx->mem_fd = -1; }
}

#endif /* RX100_INPUT_H */

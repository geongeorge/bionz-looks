#ifndef ISP_ENGINE_H
#define ISP_ENGINE_H

/*
 * RAM-only CXD4132 ISP engine. Cameras and their addresses: include/cxd4132_isp.h.
 *
 * Safety contract:
 *   1. Never writes to NAND flash.
 *   2. Validates avcam_pa alignment + memrsv bounds + ORIL magic + 32-byte writer sigs
 *      before touching any 0xF4xxxxxx register.
 *   3. Patches Thumb prologues with a single atomic 16-bit write (never byte-by-byte),
 *      followed by ARMv6 DSB + per-CPU cacheflush across online Linux CPUs.
 *   4. Pre-maps all DDR/MMIO regions before modifying hardware; rolls back on any error.
 *   5. Every apply is preceded by isp_take_stock_snapshot(): writers stock, two identical
 *      consecutive reads, plausible content. A snapshot is never carried over between looks.
 *   6. isp_restore_stock() un-patches writers first (DDR-only, cannot bus-fault), then
 *      rewrites SRAM only for the blocks that were actually patched.
 *   7. Refuses if the gamma segment registers differ from the .blook. Only exception, on explicit
 *      request (`prime`): they and the main matrix hold the exact power-on values seen after a
 *      wake-up. Then it writes the camera's own stock layout, as Sony's writer does at a shot.
 *   8. Always clears 3D LUT WEN (0xF4015D40) after touching the banks.
 */

#include <stdint.h>
#include "../include/blook_format.h"
#include "../include/cxd4132_isp.h"
#include "linux_eabi_sys.h"

#define PAGE_SIZE_4K 4096u
#define PAGE_MASK_4K (~(PAGE_SIZE_4K - 1u))

#define SNAP_MAGIC 0x50414E53u /* "SNAP" */

struct isp_snapshot {
    uint32_t magic;
    uint32_t valid;
    uint32_t gamma_segs[BLOOK_GAMMA_SEG_COUNT];
    uint32_t gamma[BLOOK_GAMMA_COUNT];
    int32_t  matrix_main[9];   /* raw 0xF401550C.. words; decode with isp_decode_main() */
    uint32_t matrix_lv_raw[6]; /* raw 0xF401C308..0xF401C31C */
    int16_t  matrix_lv[9];     /* unpacked 13-bit signed */
    uint32_t lut3d_ctrl[4];    /* 0xF4015D00 (en), +0x30 (gain), +0x34 (mode), +0x38 (bypass) */
    uint32_t lut3d[BLOOK_LUT3D_COUNT];
};

/* What the ISP must contain while a look is active */
struct isp_expect {
    uint32_t valid, blocks;
    uint32_t segs[BLOOK_GAMMA_SEG_COUNT];
    uint32_t gamma[BLOOK_GAMMA_COUNT];
    uint32_t main[9]; /* low 13 bits */
    uint32_t ctrl_valid, ctrl[3]; /* 0xF4015500..08, kept when `valid` is cleared */
};

/*
 * Record of one wake-up write. `torn` = it failed and could not be rolled back completely, so the
 * registers may hold a mixture of the power-on values, the look and stock.
 */
struct isp_wake {
    uint32_t torn;
    uint32_t on_gamma[BLOOK_GAMMA_COUNT], look_gamma[BLOOK_GAMMA_COUNT], on_ctrl[3];
};

static inline int isp_segs_equal(const volatile uint32_t *live, const uint32_t *want) {
    for (uint32_t i = 0; i < BLOOK_GAMMA_SEG_COUNT; i++) if (live[i] != want[i]) return 0;
    return 1;
}

/* Power-on layout, read from the camera after waking from sleep */
static const uint32_t ISP_POWER_ON_SEGS[BLOOK_GAMMA_SEG_COUNT] = {4u, 4u, 4u, 4u, 3u, 3u, 2u, 3u, 2u};

static inline int isp_gamma_equal(const volatile uint32_t *live, const uint32_t *want) {
    for (uint32_t i = 0; i < CXD4132_GAMMA_WORDS; i++) if ((live[i] & 0xFFFFu) != (want[i] & 0xFFFFu)) return 0;
    return 1;
}

static inline int isp_main_equal(const volatile uint32_t *live, const uint32_t *want) {
    for (uint32_t i = 0; i < 9u; i++) if ((live[i] & 0x1FFFu) != (want[i] & 0x1FFFu)) return 0;
    return 1;
}

struct devmem_region {
    void     *base;
    uint32_t  map_len;
    volatile uint8_t *ptr;
};

static inline int devmem_open_region(int fd, uint32_t phys, uint32_t size,
                                     int writable, struct devmem_region *r) {
    r->base = 0;
    r->map_len = 0;
    r->ptr = 0;
    uint32_t page = phys & PAGE_MASK_4K;
    uint32_t off  = phys - page;
    uint32_t mlen = (off + size + PAGE_SIZE_4K - 1u) & PAGE_MASK_4K;
    int prot = SYS_PROT_READ | (writable ? SYS_PROT_WRITE : 0);
    void *base = sys_mmap2(0, mlen, prot, SYS_MAP_SHARED, fd, page >> 12);
    if (base == SYS_MAP_FAILED) {
        return -1;
    }
    r->base = base;
    r->map_len = mlen;
    r->ptr = ((volatile uint8_t *)base) + off;
    return 0;
}

static inline void devmem_close_region(struct devmem_region *r) {
    if (r->base) {
        (void)sys_munmap(r->base, r->map_len);
        r->base = 0;
        r->map_len = 0;
        r->ptr = 0;
    }
}

static inline int avcam_pa_in_bounds(uint32_t avcam_pa) {
    if ((avcam_pa & (PAGE_SIZE_4K - 1u)) != 0u) return 0;
    if (avcam_pa < CAM_MEMRSV_START) return 0;
    if (avcam_pa > CAM_MEMRSV_END - CAM_AVCAM_SIZE) return 0;
    return 1;
}

static inline int16_t sign_extend_13(uint32_t v) {
    v &= 0x1FFFu;
    if (v & 0x1000u) v |= 0xE000u;
    return (int16_t)v;
}

static inline int32_t clamp_s13(int32_t v) {
    if (v < -4096) return -4096;
    if (v >  4095) return  4095;
    return v;
}

/* Flush I/D cache across all online Linux CPUs by cycling affinity */
static inline void flush_code_all_cpus(void *addr, uint32_t len) {
    uint32_t orig_mask = 0;
    long got = sys_sched_getaffinity(0, sizeof(orig_mask), &orig_mask);
    armv6_dsb();
    sys_cacheflush(addr, (uint8_t *)addr + len);
    if (got >= 0 && orig_mask != 0) {
        for (uint32_t cpu = 0; cpu < 4u; cpu++) {
            uint32_t m = 1u << cpu;
            if ((orig_mask & m) == 0) continue;
            if (sys_sched_setaffinity(0, sizeof(m), &m) == 0) {
                armv6_dsb();
                sys_cacheflush(addr, (uint8_t *)addr + len);
            }
        }
        (void)sys_sched_setaffinity(0, sizeof(orig_mask), &orig_mask);
    }
    armv6_dsb();
}

/* Check 32-byte signature: 0 = stock, 1 = patched (bx lr), -1 = mismatch */
static inline int check_writer_sig32(const volatile uint8_t *code, const uint8_t expected[WRITER_SIG_LEN]) {
    for (uint32_t i = 2u; i < WRITER_SIG_LEN; i++) {
        if (code[i] != expected[i]) return -1;
    }
    uint16_t cur   = *(const volatile uint16_t *)code;
    uint16_t stock = (uint16_t)expected[0] | ((uint16_t)expected[1] << 8);
    if (cur == stock) return 0;
    if (cur == THUMB_BX_LR_U16) return 1;
    return -1;
}

/* Atomic 16-bit Thumb prologue patch/unpatch. Returns 0 only if DDR reads back as wanted. */
static inline int set_writer_patched(volatile uint8_t *code, const uint8_t expected[WRITER_SIG_LEN], int enable) {
    int st = check_writer_sig32(code, expected);
    if (st < 0) return -1;
    uint16_t stock = (uint16_t)expected[0] | ((uint16_t)expected[1] << 8);
    uint16_t want  = enable ? THUMB_BX_LR_U16 : stock;
    if ((enable && st == 0) || (!enable && st == 1)) {
        armv6_dmb();
        *(volatile uint16_t *)code = want;
        flush_code_all_cpus((void *)code, WRITER_SIG_LEN);
    }
    return (check_writer_sig32(code, expected) == (enable ? 1 : 0)) ? 0 : -2;
}

/* Hardware blocks, in the same order as the writer tables below */
#define ISP_BLK_GAMMA 0
#define ISP_BLK_MAIN  1
#define ISP_BLK_LV    2
#define ISP_BLK_LUT   3
#if CAM_HAVE_LUT3D
#define ISP_BLK_COUNT 4
#else
#define ISP_BLK_COUNT 3 /* no LUT block: a look that needs one is refused */
#endif
#define ISP_ALL_BLOCKS ((1u << ISP_BLK_COUNT) - 1u)

static const uint32_t ISP_WRITER_OFFS[ISP_BLK_COUNT] = {
    CAM_OFF_GAMMA_WRITER, CAM_OFF_MAT_MAIN_WRITER,
    CAM_OFF_MAT_LV_WRITER,
#if CAM_HAVE_LUT3D
    CAM_OFF_LUT3D_WRITER
#endif
};

static inline const uint8_t *isp_writer_sig(int blk) {
    switch (blk) {
    case ISP_BLK_GAMMA: return SIG_GAMMA_WRITER;
    case ISP_BLK_MAIN:  return SIG_MAT_MAIN_WRITER;
#if CAM_HAVE_LUT3D
    case ISP_BLK_LV:    return SIG_MAT_LV_WRITER;
    default:            return SIG_LUT3D_WRITER;
#else
    default:            return SIG_MAT_LV_WRITER;
#endif
    }
}

static inline uint32_t isp_blocks_from_flags(uint32_t flags) {
    return ((flags & BLOOK_HAS_GAMMA)     ? (1u << ISP_BLK_GAMMA) : 0u) |
           ((flags & BLOOK_HAS_MATRIX)    ? (1u << ISP_BLK_MAIN)  : 0u) |
           ((flags & BLOOK_HAS_LV_MATRIX) ? (1u << ISP_BLK_LV)    : 0u) |
           ((flags & BLOOK_HAS_LUT3D)     ? (1u << ISP_BLK_LUT)   : 0u);
}

/* Verify ORIL magic at avcam_pa + 4 (read-only) */
static inline int isp_verify_oril(int mem_fd, uint32_t avcam_pa) {
    if (!avcam_pa_in_bounds(avcam_pa)) return -1;
    struct devmem_region r;
    if (devmem_open_region(mem_fd, avcam_pa, 16u, 0, &r) != 0) return -2;
    uint32_t magic = ((const volatile uint32_t *)r.ptr)[1];
    devmem_close_region(&r);
    return (magic == CAM_ORIL_MAGIC) ? 0 : -3;
}

/* Read-only signature check for every ISP writer function */
static inline int isp_verify_all_writers(int mem_fd, uint32_t avcam_pa, int out_states[ISP_BLK_COUNT]) {
    if (isp_verify_oril(mem_fd, avcam_pa) != 0) {
        for (int i = 0; i < ISP_BLK_COUNT; i++) out_states[i] = -20;
        return -1;
    }
    int all_ok = 1;
    for (int i = 0; i < ISP_BLK_COUNT; i++) {
        struct devmem_region r;
        if (devmem_open_region(mem_fd, avcam_pa + ISP_WRITER_OFFS[i], WRITER_SIG_LEN, 0, &r) != 0) {
            out_states[i] = -10;
            all_ok = 0;
            continue;
        }
        out_states[i] = check_writer_sig32(r.ptr, isp_writer_sig(i));
        if (out_states[i] < 0) all_ok = 0;
        devmem_close_region(&r);
    }
    return all_ok ? 0 : -1;
}

/* Result codes shared by the CLI, the detached tester and the .so */
enum {
    ISP_OK              =   0,
    ISP_ERR_PA          =  -1, /* avcam_pa unaligned / outside memrsv */
    ISP_ERR_BLOOK       =  -2,
    ISP_ERR_DEVMEM      =  -3,
    ISP_ERR_ORIL        =  -4,
    ISP_ERR_MAP_DDR     =  -5,
    ISP_ERR_SIG         =  -6,
    ISP_ERR_PATCH       =  -7, /* prologue write did not stick (rolled back) */
    ISP_ERR_MAP_MMIO    =  -8,
    ISP_ERR_NOT_STOCK   =  -9, /* a writer is still patched */
    ISP_ERR_NO_STOCK    = -10, /* look was active and no stock snapshot exists for it */
    ISP_ERR_UNSTABLE    = -11, /* no two consecutive snapshots matched */
    ISP_ERR_IMPLAUSIBLE = -12, /* all-zero / idle / polluted ISP registers */
    ISP_ERR_SEGS        = -13, /* live gamma segment counts != .blook counts */
    ISP_ERR_VERIFY      = -15, /* registers did not hold the look; writers un-patched */
    ISP_ERR_LV_IDLE     = -14  /* compose requested but live-view matrix is idle */
};

static inline const char *isp_strerror(int rc) {
    switch (rc) {
    case ISP_OK:              return "ok";
    case ISP_ERR_PA:          return "avcam_pa not 4KB-aligned inside memrsv";
    case ISP_ERR_BLOOK:       return "invalid .blook v2";
    case ISP_ERR_DEVMEM:      return "cannot open /dev/mem";
    case ISP_ERR_ORIL:        return "ORIL magic mismatch (wrong avcam_pa or firmware)";
    case ISP_ERR_MAP_DDR:     return "mmap of av-cam DDR failed";
    case ISP_ERR_SIG:         return "writer signature mismatch (wrong firmware)";
    case ISP_ERR_PATCH:       return "writer patch did not stick (rolled back)";
    case ISP_ERR_MAP_MMIO:    return "mmap of ISP registers failed";
    case ISP_ERR_NOT_STOCK:   return "a writer is still patched";
    case ISP_ERR_NO_STOCK:    return "look was active without a stock snapshot; writers un-patched, "
                                     "change Creative Style and retry";
    case ISP_ERR_UNSTABLE:    return "ISP registers never settled";
    case ISP_ERR_IMPLAUSIBLE: return "ISP registers implausible (idle/all-zero?); enter Live View";
    case ISP_ERR_SEGS:        return "live gamma segment counts differ from .blook";
    case ISP_ERR_VERIFY:      return "look did not read back; writers un-patched";
    case ISP_ERR_LV_IDLE:     return "live-view matrix idle; cannot compose look x stock";
    default:                  return "unknown error";
    }
}

/* All MMIO regions the engine uses. Map first, touch later. */
struct isp_mmio {
    struct devmem_region gam, segs, mat, lv, lut_clk, lut_ctrl, wen, banks[8];
};

static inline void isp_mmio_unmap(struct isp_mmio *m) {
    for (int b = 0; b < 8; b++) devmem_close_region(&m->banks[b]);
    devmem_close_region(&m->wen);
    devmem_close_region(&m->lut_ctrl);
    devmem_close_region(&m->lut_clk);
    devmem_close_region(&m->lv);
    devmem_close_region(&m->mat);
    devmem_close_region(&m->segs);
    devmem_close_region(&m->gam);
}

static inline void devmem_clear_region(struct devmem_region *r) {
    r->base = 0;
    r->map_len = 0;
    r->ptr = 0;
}

/* Map the regions for `blocks` (bitmask of 1 << ISP_BLK_*); all-or-nothing. */
static inline int isp_mmio_map(int fd, uint32_t blocks, int writable, struct isp_mmio *m) {
    devmem_clear_region(&m->gam);
    devmem_clear_region(&m->segs);
    devmem_clear_region(&m->mat);
    devmem_clear_region(&m->lv);
    devmem_clear_region(&m->lut_clk);
    devmem_clear_region(&m->lut_ctrl);
    devmem_clear_region(&m->wen);
    for (int b = 0; b < 8; b++) devmem_clear_region(&m->banks[b]);

    int bad = 0;
    if (blocks & (1u << ISP_BLK_GAMMA)) {
        bad |= devmem_open_region(fd, CXD4132_GAMMA_PA, CXD4132_GAMMA_WORDS * 4u, writable, &m->gam);
        bad |= devmem_open_region(fd, CXD4132_GAMMA_SEGS_PA, BLOOK_GAMMA_SEG_COUNT * 4u, writable, &m->segs);
    }
    if (blocks & (1u << ISP_BLK_MAIN)) {
        bad |= devmem_open_region(fd, CXD4132_MAT_MAIN_PA, CXD4132_MAT_MAIN_WORDS * 4u, writable, &m->mat);
    }
    if (blocks & (1u << ISP_BLK_LV)) {
        bad |= devmem_open_region(fd, CXD4132_MAT_LV_BASE_PA, 0x40u, writable, &m->lv);
    }
    if (CAM_HAVE_LUT3D && (blocks & (1u << ISP_BLK_LUT))) {
        if (writable) {
            bad |= devmem_open_region(fd, CXD4132_LUT3D_CLK_PA, 4u, 1, &m->lut_clk);
        }
        bad |= devmem_open_region(fd, CXD4132_LUT3D_CTRL_PA, 0x40u, writable, &m->lut_ctrl);
        bad |= devmem_open_region(fd, CXD4132_LUT3D_WEN_PA, 4u, writable, &m->wen);
        for (int b = 0; b < 8; b++) {
            bad |= devmem_open_region(fd, CXD4132_LUT3D_BANKS[b].phys_addr,
                                      CXD4132_LUT3D_BANKS[b].word_count * 4u, writable, &m->banks[b]);
        }
    }
    if (bad) {
        isp_mmio_unmap(m);
        return ISP_ERR_MAP_MMIO;
    }
    return ISP_OK;
}

/*
 * Decode one main-matrix readback word. Sony stores s16 sign-extended to 32 bits, but the
 * register may only implement the low 13..32 bits, so -96 can read back as 0x00001FA0,
 * 0x0000FFA0 or 0xFFFFFFA0. The coefficients share their source (P+0x0E) with the 13-bit
 * live-view matrix, so 13 bits always hold the full value. Returns -1 if the upper bits are
 * neither zero nor a (possibly truncated) sign extension.
 */
static inline int isp_decode_main(uint32_t raw, int32_t *out) {
    int32_t  v  = sign_extend_13(raw);
    uint32_t hi = raw & ~0x1FFFu;
    *out = v;
    if (hi == 0u) return 0;
    if (v >= 0) return -1;
    return ((hi + 0x2000u) & (hi + 0x1FFFu)) == 0u ? 0 : -1;
}

static inline int isp_mat3_plausible(const int32_t m[9]) {
    for (int r = 0; r < 3; r++) {
        if (m[r * 4] <= 0) return 0;                              /* stock diagonal is positive */
        if (m[r * 3] + m[r * 3 + 1] + m[r * 3 + 2] <= 0) return 0; /* neutral must not go black */
    }
    return 1;
}

/*
 * Bitmask (1 << ISP_BLK_*) of blocks whose content cannot be a live stock configuration.
 * An all-zero 3D LUT is legitimate (zero deltas = neutral), so only stray bits reject it.
 */
static inline uint32_t isp_snapshot_implausible(const struct isp_snapshot *s) {
    uint32_t bad = 0;

    uint32_t knots = 0;
    for (uint32_t i = 0; i < BLOOK_GAMMA_SEG_COUNT; i++) {
        if (s->gamma_segs[i] > 6u) bad |= 1u << ISP_BLK_GAMMA;
        else knots += 1u << s->gamma_segs[i];
    }
    if (knots != BLOOK_GAMMA_COUNT) bad |= 1u << ISP_BLK_GAMMA;
    for (uint32_t i = 0; i < BLOOK_GAMMA_COUNT; i++) {
        if (s->gamma[i] > 1023u) bad |= 1u << ISP_BLK_GAMMA;
    }
    if (s->gamma[BLOOK_GAMMA_COUNT - 1u] <= s->gamma[0]) bad |= 1u << ISP_BLK_GAMMA;

    int32_t m[9];
    for (int i = 0; i < 9; i++) {
        if (isp_decode_main((uint32_t)s->matrix_main[i], &m[i]) != 0) bad |= 1u << ISP_BLK_MAIN;
    }
    if (!isp_mat3_plausible(m)) bad |= 1u << ISP_BLK_MAIN;

    for (int i = 0; i < 9; i++) m[i] = s->matrix_lv[i];
    if (!isp_mat3_plausible(m)) bad |= 1u << ISP_BLK_LV;

    for (uint32_t i = 0; i < BLOOK_LUT3D_COUNT; i++) {
        if (s->lut3d[i] & ~0x007F7F7Fu) bad |= 1u << ISP_BLK_LUT;
    }
    return bad;
}

/*
 * Blocks that must be plausible before anything is applied. The live-view matrix is excluded:
 * av-cam only writes it on the mode-9 path (0xC34E8778), so it can be idle in stills modes.
 * isp_apply_blook() rejects an idle one when a look has to be composed with it.
 */
#define ISP_REQUIRED_BLOCKS ((1u << ISP_BLK_GAMMA) | (1u << ISP_BLK_MAIN) | (1u << ISP_BLK_LUT))

static inline int isp_snapshot_usable(const struct isp_snapshot *s) {
    return s->magic == SNAP_MAGIC && s->valid &&
           (isp_snapshot_implausible(s) & ISP_REQUIRED_BLOCKS) == 0u;
}

/* Read every ISP register the engine can modify (read-only mapping already in `m`) */
static inline void isp_read_mmio(const struct isp_mmio *m, struct isp_snapshot *snap) {
    snap->magic = SNAP_MAGIC;
    snap->valid = 1u;

    const volatile uint32_t *segs = (const volatile uint32_t *)m->segs.ptr;
    for (uint32_t i = 0; i < BLOOK_GAMMA_SEG_COUNT; i++) snap->gamma_segs[i] = segs[i];

    const volatile uint32_t *gam = (const volatile uint32_t *)m->gam.ptr;
    for (uint32_t i = 0; i < CXD4132_GAMMA_WORDS; i++) snap->gamma[i] = gam[i];

    const volatile uint32_t *mat = (const volatile uint32_t *)m->mat.ptr;
    for (uint32_t i = 0; i < CXD4132_MAT_MAIN_WORDS; i++) snap->matrix_main[i] = (int32_t)mat[i];

    const volatile uint32_t *lv = (const volatile uint32_t *)m->lv.ptr;
    for (int row = 0; row < 3; row++) {
        uint32_t v0 = lv[2u + (uint32_t)(row * 2)];
        uint32_t v1 = lv[3u + (uint32_t)(row * 2)];
        snap->matrix_lv_raw[row * 2 + 0] = v0;
        snap->matrix_lv_raw[row * 2 + 1] = v1;
        snap->matrix_lv[row * 3 + 0] = sign_extend_13(v0 >> 16);
        snap->matrix_lv[row * 3 + 1] = sign_extend_13(v0);
        snap->matrix_lv[row * 3 + 2] = sign_extend_13(v1 >> 16);
    }

#if CAM_HAVE_LUT3D
    const volatile uint32_t *lc = (const volatile uint32_t *)m->lut_ctrl.ptr;
    snap->lut3d_ctrl[0] = lc[0];   /* 0xF4015D00: master enable */
    snap->lut3d_ctrl[1] = lc[12];  /* 0xF4015D30: gain/strength (0x20 = 100%) */
    snap->lut3d_ctrl[2] = lc[13];  /* 0xF4015D34: mode */
    snap->lut3d_ctrl[3] = lc[14];  /* 0xF4015D38: bypass (0 = active, 1 = bypass) */

    for (int b = 0; b < 8; b++) {
        const volatile uint32_t *bk = (const volatile uint32_t *)m->banks[b].ptr;
        uint32_t woff = CXD4132_LUT3D_BANKS[b].word_offset;
        uint32_t cnt  = CXD4132_LUT3D_BANKS[b].word_count;
        for (uint32_t i = 0; i < cnt; i++) snap->lut3d[woff + i] = bk[i];
    }
#else /* never read; keep the snapshot file format */
    for (uint32_t i = 0; i < 4u; i++) ((volatile uint32_t *)snap->lut3d_ctrl)[i] = 0;
    for (uint32_t i = 0; i < BLOOK_LUT3D_COUNT; i++) ((volatile uint32_t *)snap->lut3d)[i] = 0;
#endif
}

static inline int isp_snapshot_equal(const struct isp_snapshot *a, const struct isp_snapshot *b) {
    for (uint32_t i = 0; i < BLOOK_GAMMA_SEG_COUNT; i++) if (a->gamma_segs[i] != b->gamma_segs[i]) return 0;
    for (uint32_t i = 0; i < BLOOK_GAMMA_COUNT; i++)     if (a->gamma[i] != b->gamma[i]) return 0;
    for (uint32_t i = 0; i < 9u; i++)                    if (a->matrix_main[i] != b->matrix_main[i]) return 0;
    for (uint32_t i = 0; i < 6u; i++)                    if (a->matrix_lv_raw[i] != b->matrix_lv_raw[i]) return 0;
    for (uint32_t i = 0; i < 4u; i++)                    if (a->lut3d_ctrl[i] != b->lut3d_ctrl[i]) return 0;
    for (uint32_t i = 0; i < BLOOK_LUT3D_COUNT; i++)     if (a->lut3d[i] != b->lut3d[i]) return 0;
    return 1;
}

#define ISP_SETTLE_INTERVAL_MS 50u
#define ISP_SETTLE_MAX_READS   40u /* ~2 s upper bound */

/*
 * Read the ISP until two consecutive snapshots ~50 ms apart match and no 3D LUT write is in
 * flight. `snap` always holds the last read, even on ISP_ERR_UNSTABLE.
 */
static inline int isp_read_settled(int fd, struct isp_snapshot *snap, struct isp_snapshot *scratch) {
    struct isp_mmio m;
    int rc = isp_mmio_map(fd, ISP_ALL_BLOCKS, 0, &m);
    if (rc != ISP_OK) return rc;

    rc = ISP_ERR_UNSTABLE;
    isp_read_mmio(&m, snap);
    for (uint32_t n = 1; n < ISP_SETTLE_MAX_READS; n++) {
        sys_sleep_ms(ISP_SETTLE_INTERVAL_MS);
        struct isp_snapshot *cur = (n & 1u) ? scratch : snap;
        isp_read_mmio(&m, cur);
        if ((!CAM_HAVE_LUT3D || *(const volatile uint32_t *)m.wen.ptr == 0u) && isp_snapshot_equal(snap, scratch)) {
            rc = ISP_OK;
            break;
        }
        if (n == ISP_SETTLE_MAX_READS - 1u && cur == scratch) isp_read_mmio(&m, snap);
    }
    isp_mmio_unmap(&m);
    return rc;
}

/* Patch or un-patch the 3D LUT control writer; nothing to do on a camera without LUT support. */
static inline int isp_patch_lut_ctrl(const struct devmem_region *r, int enable) {
#if CAM_HAVE_LUT3D
    return set_writer_patched(r->ptr, SIG_LUT3D_CTRL_WRITER, enable);
#else
    (void)r; (void)enable;
    return 0;
#endif
}

/* Map every writer prologue (and the 3D LUT ctrl writer), verify ORIL + signatures. */
static inline int isp_map_writers(int fd, uint32_t avcam_pa, int writable,
                                  struct devmem_region rw[ISP_BLK_COUNT],
                                  struct devmem_region *lut_ctrl_rw,
                                  uint32_t *out_patched) {
    int rc = ISP_OK;
    *out_patched = 0;
    for (int i = 0; i < ISP_BLK_COUNT; i++) devmem_clear_region(&rw[i]);
    devmem_clear_region(lut_ctrl_rw);
    if (!avcam_pa_in_bounds(avcam_pa)) return ISP_ERR_PA;
    if (isp_verify_oril(fd, avcam_pa) != 0) return ISP_ERR_ORIL;
    for (int i = 0; i < ISP_BLK_COUNT && rc == ISP_OK; i++) {
        if (devmem_open_region(fd, avcam_pa + ISP_WRITER_OFFS[i], WRITER_SIG_LEN, writable, &rw[i]) != 0) {
            rc = ISP_ERR_MAP_DDR;
            break;
        }
        int st = check_writer_sig32(rw[i].ptr, isp_writer_sig(i));
        if (st < 0) rc = ISP_ERR_SIG;
        else if (st == 1) *out_patched |= 1u << i;
    }
#if CAM_HAVE_LUT3D
    if (rc == ISP_OK) {
        if (devmem_open_region(fd, avcam_pa + CAM_OFF_LUT3D_CTRL_WRITER, WRITER_SIG_LEN, writable, lut_ctrl_rw) != 0) {
            rc = ISP_ERR_MAP_DDR;
        } else {
            int st = check_writer_sig32(lut_ctrl_rw->ptr, SIG_LUT3D_CTRL_WRITER);
            if (st < 0) rc = ISP_ERR_SIG;
            else if (st == 1) *out_patched |= 1u << ISP_BLK_LUT;
        }
    }
#endif
    if (rc != ISP_OK) {
        devmem_close_region(lut_ctrl_rw);
        for (int i = 0; i < ISP_BLK_COUNT; i++) devmem_close_region(&rw[i]);
    }
    return rc;
}

static inline void isp_pack_lv(const int16_t m[9], const volatile uint32_t *lv, uint32_t out[6]) {
    for (int row = 0; row < 3; row++) {
        uint32_t c0 = ((uint32_t)(uint16_t)m[row * 3 + 0]) & 0x1FFFu;
        uint32_t c1 = ((uint32_t)(uint16_t)m[row * 3 + 1]) & 0x1FFFu;
        uint32_t c2 = ((uint32_t)(uint16_t)m[row * 3 + 2]) & 0x1FFFu;
        out[row * 2 + 0] = (lv[2u + (uint32_t)(row * 2)] & 0xE000E000u) | (c0 << 16) | c1;
        out[row * 2 + 1] = (lv[3u + (uint32_t)(row * 2)] & 0xE000FFFFu) | (c2 << 16);
    }
}

static inline void isp_write_lut(const struct isp_mmio *m, const uint32_t *lut,
                                 int enable_block, const uint32_t *restore_ctrl) {
    volatile uint32_t *lc  = (volatile uint32_t *)m->lut_ctrl.ptr;
    volatile uint32_t *wen = (volatile uint32_t *)m->wen.ptr;

    if (enable_block) {
        /* Preserve Sony's live control values when already enabled (live RX100M2: 1, 0x20, 0x20, 1) */
        if (m->lut_clk.ptr) *(volatile uint32_t *)m->lut_clk.ptr = 4u;
        armv6_dsb();
        if (lc[0] == 0u) {
            lc[0]  = 1u;    /* 0xF4015D00: 3D LUT master enable */
            lc[12] = 0x20u; /* 0xF4015D30: 100% primary gain */
            lc[13] = 0x20u; /* 0xF4015D34: 100% secondary gain */
            lc[14] = 1u;    /* 0xF4015D38: active flag */
            armv6_dsb();
        }
    }

    *wen = 1u;
    armv6_dsb();
    for (int b = 0; b < 8; b++) {
        volatile uint32_t *bk = (volatile uint32_t *)m->banks[b].ptr;
        uint32_t woff = CXD4132_LUT3D_BANKS[b].word_offset;
        uint32_t cnt  = CXD4132_LUT3D_BANKS[b].word_count;
        for (uint32_t i = 0; i < cnt; i++) bk[i] = lut[woff + i];
    }
    armv6_dsb();
    *wen = 0u;
    armv6_dsb();

    if (!enable_block && restore_ctrl) {
        lc[0]  = restore_ctrl[0];
        lc[12] = restore_ctrl[1];
        lc[13] = restore_ctrl[2];
        lc[14] = restore_ctrl[3];
        armv6_dsb();
    }
}

/*
 * Un-patch all writers, then (if `snap` is valid) put the stock SRAM content back for the
 * blocks that were patched. Un-patching comes first because it only touches DDR: if the ISP
 * is clock-gated and the MMIO access faults, av-cam is already back to stock code.
 * Blocks whose writer was never patched are left alone: av-cam kept them current. Exception:
 * `left` (may be 0) describes a look whose writers were released earlier without rewriting SRAM;
 * its blocks are put back too, but only while they still hold exactly that look.
 */
static inline int isp_restore_stock_left(uint32_t avcam_pa, const struct isp_snapshot *snap,
                                         const struct isp_expect *left) {
    if (!avcam_pa_in_bounds(avcam_pa)) return ISP_ERR_PA;
    int fd = (int)sys_open("/dev/mem", SYS_O_RDWR | SYS_O_SYNC, 0);
    if (fd < 0) return ISP_ERR_DEVMEM;

    struct devmem_region rw[ISP_BLK_COUNT], lut_ctrl_rw;
    uint32_t patched = 0;
    int rc = isp_map_writers(fd, avcam_pa, 1, rw, &lut_ctrl_rw, &patched);
    if (rc != ISP_OK) {
        sys_close(fd);
        return rc;
    }
    for (int i = 0; i < ISP_BLK_COUNT; i++) {
        if (set_writer_patched(rw[i].ptr, isp_writer_sig(i), 0) != 0) rc = ISP_ERR_PATCH;
        devmem_close_region(&rw[i]);
    }
    if (isp_patch_lut_ctrl(&lut_ctrl_rw, 0) != 0) rc = ISP_ERR_PATCH;
    devmem_close_region(&lut_ctrl_rw);

    uint32_t old = (left && left->valid) ? (left->blocks & ~patched) : 0u;
    old &= (1u << ISP_BLK_GAMMA) | (1u << ISP_BLK_MAIN) | (1u << ISP_BLK_LV);
    if ((patched | old) != 0u && snap && snap->magic == SNAP_MAGIC && snap->valid) {
        struct isp_mmio m;
        if (isp_mmio_map(fd, patched | old, 1, &m) != ISP_OK) {
            rc = ISP_ERR_MAP_MMIO;
        } else {
            if ((old & (1u << ISP_BLK_GAMMA)) && !isp_gamma_equal((const volatile uint32_t *)m.gam.ptr, left->gamma)) {
                old &= ~(1u << ISP_BLK_GAMMA);
            }
            /* The live-view matrix is always programmed together with the main one */
            if ((old & (1u << ISP_BLK_MAIN)) && !isp_main_equal((const volatile uint32_t *)m.mat.ptr, left->main)) {
                old &= ~((1u << ISP_BLK_MAIN) | (1u << ISP_BLK_LV));
            }
            const uint32_t todo = patched | old;
            if (m.gam.ptr && (todo & (1u << ISP_BLK_GAMMA))) {
                /* After an ISP reset the knots mean something else: leave them for Sony's writer */
                const volatile uint32_t *segs = (const volatile uint32_t *)m.segs.ptr;
                int same = 1;
                for (uint32_t i = 0; i < BLOOK_GAMMA_SEG_COUNT; i++) {
                    if (segs[i] != snap->gamma_segs[i]) same = 0;
                }
                volatile uint32_t *g = (volatile uint32_t *)m.gam.ptr;
                for (uint32_t i = 0; same && i < CXD4132_GAMMA_WORDS; i++) g[i] = snap->gamma[i];
            }
            if (m.mat.ptr && (todo & (1u << ISP_BLK_MAIN))) {
                volatile uint32_t *mat = (volatile uint32_t *)m.mat.ptr;
                for (uint32_t i = 0; i < CXD4132_MAT_MAIN_WORDS; i++) {
                    int32_t v;
                    (void)isp_decode_main((uint32_t)snap->matrix_main[i], &v);
                    mat[i] = (uint32_t)v; /* same sign-extended form av-cam writes */
                }
            }
            if (m.lv.ptr && (todo & (1u << ISP_BLK_LV))) {
                volatile uint32_t *lv = (volatile uint32_t *)m.lv.ptr;
                for (uint32_t i = 0; i < 6u; i++) lv[2u + i] = snap->matrix_lv_raw[i];
            }
            if (m.wen.ptr) isp_write_lut(&m, snap->lut3d, 0, snap->lut3d_ctrl);
            armv6_dsb();
            isp_mmio_unmap(&m);
        }
    }
    sys_close(fd);
    return rc;
}

static inline int isp_restore_stock(uint32_t avcam_pa, const struct isp_snapshot *snap) {
    return isp_restore_stock_left(avcam_pa, snap, 0);
}

/*
 * Produce a fresh stock snapshot to compose against and to restore to later.
 *   - `snap` in:  snapshot belonging to the currently applied look, if any (else valid = 0).
 *   - `snap` out: fresh settled + plausible stock snapshot (valid = 0 on any error).
 *   - `initial_wait_ms`: extra delay so a queued av-cam update can start before sampling;
 *     two equal reads alone cannot distinguish "settled" from "not started yet".
 * On return all writers are stock, whatever the result (unless DDR verification failed).
 */
static inline int isp_take_stock_snapshot(uint32_t avcam_pa, struct isp_snapshot *snap,
                                          struct isp_snapshot *scratch, uint32_t initial_wait_ms) {
    int have_old = (snap->magic == SNAP_MAGIC && snap->valid);
    int rc;
    int fd = -1;
    uint32_t patched = 0;
    struct devmem_region rw[ISP_BLK_COUNT], lut_ctrl_rw;

    if (!avcam_pa_in_bounds(avcam_pa)) { rc = ISP_ERR_PA; goto fail; }
    fd = (int)sys_open("/dev/mem", SYS_O_RDONLY | SYS_O_SYNC, 0);
    if (fd < 0) { rc = ISP_ERR_DEVMEM; goto fail; }
    rc = isp_map_writers(fd, avcam_pa, 0, rw, &lut_ctrl_rw, &patched);
    if (rc != ISP_OK) goto fail;
    devmem_close_region(&lut_ctrl_rw);
    for (int i = 0; i < ISP_BLK_COUNT; i++) devmem_close_region(&rw[i]);

    if (patched != 0u) {
        rc = isp_restore_stock(avcam_pa, have_old ? snap : 0);
        if (rc != ISP_OK) goto fail;
        if (!have_old) { rc = ISP_ERR_NO_STOCK; goto fail; } /* SRAM still holds the old look */
    }

    if (initial_wait_ms) sys_sleep_ms(initial_wait_ms);
    rc = isp_read_settled(fd, snap, scratch);
    if (rc == ISP_OK && !isp_snapshot_usable(snap)) rc = ISP_ERR_IMPLAUSIBLE;
    if (rc != ISP_OK) goto fail;
    sys_close(fd);
    return ISP_OK;

fail:
    if (fd >= 0) sys_close(fd);
    snap->valid = 0;
    return rc;
}

#define ISP_INFLIGHT_MS 5u /* a Sony writer already past its entry finishes within microseconds */

/* Writers blocked: put back a complete stock state. Returns 0 only if all of it reads back. */
static inline int isp_write_whole_stock(const struct isp_mmio *m, const struct isp_snapshot *snap,
                                        const uint32_t on_ctrl[3]) {
    volatile uint32_t *gam = (volatile uint32_t *)m->gam.ptr;
    volatile uint32_t *segs = (volatile uint32_t *)m->segs.ptr;
    volatile uint32_t *mat = (volatile uint32_t *)m->mat.ptr;
    uint32_t want[9];
    for (int i = 0; i < 9; i++) {
        int32_t v;
        (void)isp_decode_main((uint32_t)snap->matrix_main[i], &v);
        want[i] = (uint32_t)v;
    }
    for (int tries = 0; tries < 3; tries++) {
        for (uint32_t i = 0; i < CXD4132_GAMMA_WORDS; i++) gam[i] = snap->gamma[i];
        for (uint32_t i = 0; i < BLOOK_GAMMA_SEG_COUNT; i++) segs[i] = snap->gamma_segs[i];
        for (int i = 0; i < 3; i++) if (mat[i - 3] != on_ctrl[i]) mat[i - 3] = on_ctrl[i];
        for (uint32_t i = 0; i < 9u; i++) mat[i] = want[i];
        if (m->lv.ptr) {
            volatile uint32_t *lv = (volatile uint32_t *)m->lv.ptr;
            for (uint32_t i = 0; i < 6u; i++) lv[2u + i] = snap->matrix_lv_raw[i];
        }
        armv6_dsb();
        if (isp_gamma_equal(gam, snap->gamma) && isp_main_equal(mat, want) &&
            isp_segs_equal(segs, snap->gamma_segs)) return 0;
    }
    return -1;
}

/* Does the gamma block still hold nothing but leftovers of wake-up write `w`? One word that is
 * neither power-on, look nor stock means that Sony has programmed it since. */
static inline int isp_wake_leftover(const struct isp_mmio *m, const struct isp_snapshot *snap,
                                    const struct isp_wake *w) {
    const volatile uint32_t *gam = (const volatile uint32_t *)m->gam.ptr;
    const volatile uint32_t *segs = (const volatile uint32_t *)m->segs.ptr;
    int on = 1, stock = 1;
    for (uint32_t i = 0; i < BLOOK_GAMMA_SEG_COUNT; i++) {
        uint32_t v = segs[i];
        if (v != ISP_POWER_ON_SEGS[i]) on = 0;
        if (v != snap->gamma_segs[i]) stock = 0;
        if (v != ISP_POWER_ON_SEGS[i] && v != snap->gamma_segs[i]) return 0;
    }
    for (uint32_t i = 0; i < BLOOK_GAMMA_COUNT; i++) {
        uint32_t v = gam[i] & 0xFFFFu;
        if (v != (w->on_gamma[i] & 0xFFFFu)) on = 0;
        if (v != (snap->gamma[i] & 0xFFFFu)) stock = 0;
        if (v != (w->on_gamma[i] & 0xFFFFu) && v != (w->look_gamma[i] & 0xFFFFu) &&
            v != (snap->gamma[i] & 0xFFFFu)) return 0;
    }
    return !on && !stock; /* completely power-on or completely stock is fine as it is */
}

/*
 * Finish the rollback of a torn wake-up write. Blocks Sony's writers first, lets one that is
 * already running finish, and only then judges and writes. The writers are always released.
 */
static inline int isp_wake_recover(uint32_t avcam_pa, const struct isp_snapshot *snap, struct isp_wake *w) {
    if (!w->torn) return ISP_OK;
    if (!isp_snapshot_usable(snap)) return ISP_ERR_IMPLAUSIBLE;
    if (!avcam_pa_in_bounds(avcam_pa)) return ISP_ERR_PA;
    int fd = (int)sys_open("/dev/mem", SYS_O_RDWR | SYS_O_SYNC, 0);
    if (fd < 0) return ISP_ERR_DEVMEM;
    struct devmem_region rw[ISP_BLK_COUNT], lut_ctrl_rw;
    struct isp_mmio m;
    uint32_t already = 0;
    const uint32_t blocks = (1u << ISP_BLK_GAMMA) | (1u << ISP_BLK_MAIN) | (1u << ISP_BLK_LV);
    int rc = isp_map_writers(fd, avcam_pa, 1, rw, &lut_ctrl_rw, &already);
    if (rc != ISP_OK) { sys_close(fd); return rc; }
    rc = isp_mmio_map(fd, blocks, 1, &m);
    if (rc == ISP_OK) {
        for (int i = 0; i < ISP_BLK_COUNT; i++) {
            if ((blocks & (1u << i)) && set_writer_patched(rw[i].ptr, isp_writer_sig(i), 1) != 0) rc = ISP_ERR_PATCH;
        }
        if (rc == ISP_OK) {
            sys_sleep_ms(ISP_INFLIGHT_MS);
            if (isp_wake_leftover(&m, snap, w) && isp_write_whole_stock(&m, snap, w->on_ctrl) != 0) rc = ISP_ERR_VERIFY;
            if (rc == ISP_OK) w->torn = 0;
        }
        isp_mmio_unmap(&m);
    }
    for (int i = 0; i < ISP_BLK_COUNT; i++) {
        if (set_writer_patched(rw[i].ptr, isp_writer_sig(i), 0) != 0) rc = ISP_ERR_PATCH;
        devmem_close_region(&rw[i]);
    }
    devmem_close_region(&lut_ctrl_rw);
    sys_close(fd);
    return rc;
}

/* Compose Q10 3x3 matrix: out = (look * stock) >> 10 */
static inline void mat3_mul_q10_i32(const int32_t look[9], const int32_t stock[9], int32_t out[9]) {
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            int32_t acc = 512;
            for (int k = 0; k < 3; k++) acc += look[r * 3 + k] * stock[k * 3 + c];
            out[r * 3 + c] = clamp_s13(acc >> 10);
        }
    }
}

struct isp_readback {
    uint32_t bad_blocks;  /* 1 << ISP_BLK_* that did not read back as written */
    uint32_t bad_words;   /* total mismatching words */
    uint32_t first_block; /* details of the first mismatch */
    uint32_t first_index;
    uint32_t first_want;
    uint32_t first_got;
};

static inline void isp_rb_check(struct isp_readback *rb, uint32_t blk, uint32_t idx,
                                uint32_t want, uint32_t got) {
    if (want == got) return;
    if (rb->bad_words == 0u) {
        rb->first_block = blk;
        rb->first_index = idx;
        rb->first_want  = want;
        rb->first_got   = got;
    }
    rb->bad_words++;
    rb->bad_blocks |= 1u << blk;
}

static inline int32_t sign_extend_7(uint32_t v) {
    v &= 0x7Fu;
    if (v & 0x40u) v |= 0xFFFFFF80u;
    return (int32_t)v;
}

static inline uint32_t blend_lut3d_word(uint32_t stock_w, uint32_t look_w, uint32_t pct) {
    int32_t sy  = sign_extend_7(stock_w >> 16);
    int32_t scb = sign_extend_7(stock_w >> 8);
    int32_t scr = sign_extend_7(stock_w);
    int32_t ly  = sign_extend_7(look_w >> 16);
    int32_t lcb = sign_extend_7(look_w >> 8);
    int32_t lcr = sign_extend_7(look_w);
    int32_t p   = (int32_t)pct;
    int32_t dy  = sy  + ((ly  - sy)  * p + (ly  >= sy  ? 50 : -50)) / 100;
    int32_t dcb = scb + ((lcb - scb) * p + (lcb >= scb ? 50 : -50)) / 100;
    int32_t dcr = scr + ((lcr - scr) * p + (lcr >= scr ? 50 : -50)) / 100;
    if (dy  < -64) dy  = -64; else if (dy  > 63) dy  = 63;
    if (dcb < -64) dcb = -64; else if (dcb > 63) dcb = 63;
    if (dcr < -64) dcr = -64; else if (dcr > 63) dcr = 63;
    return (((uint32_t)dy & 0x7Fu) << 16) | (((uint32_t)dcb & 0x7Fu) << 8) | ((uint32_t)dcr & 0x7Fu);
}

/*
 * Apply a validated `.blook` v2 to the hardware ISP SRAM (RAM-only) at `strength_pct`
 * (0..100, linearly blending gamma, matrices, and 3D LUT deltas against `snap`).
 * `snap` must come from isp_take_stock_snapshot() just before this call; persist it first so
 * the look stays restorable if this process dies. Nothing is modified until every DDR and
 * MMIO region is mapped and every check passed. ISP_OK means "written"; `rb` then tells
 * whether every word of every enabled block still read back after the 60 ms settle.
 */
static inline int isp_apply_blook_strength(uint32_t avcam_pa, const struct blook_v2 *blk,
                                           const struct isp_snapshot *snap, uint32_t strength_pct,
                                           struct isp_readback *rb) {
    rb->bad_blocks = rb->bad_words = 0;
    rb->first_block = rb->first_index = rb->first_want = rb->first_got = 0;
    if (blook_validate(blk) != 0) return ISP_ERR_BLOOK;
    if (!avcam_pa_in_bounds(avcam_pa)) return ISP_ERR_PA;
    if (!isp_snapshot_usable(snap)) return ISP_ERR_IMPLAUSIBLE;
    if (strength_pct > 100u) strength_pct = 100u;

    const uint32_t blocks  = isp_blocks_from_flags(blk->flags);
#if !CAM_HAVE_LUT3D
    if (blocks & ~ISP_ALL_BLOCKS) return ISP_ERR_BLOOK; /* look uses the 3D LUT */
#endif
    const int      compose = (blk->flags & BLOOK_MATRIX_COMPOSE) != 0u;
    if (compose && (blocks & (1u << ISP_BLK_LV)) &&
        (isp_snapshot_implausible(snap) & (1u << ISP_BLK_LV))) {
        return ISP_ERR_LV_IDLE;
    }

    /* Effective gamma, matrices, and 3D LUT (blended with stock when strength_pct < 100) */
    uint32_t eff_gamma[BLOOK_GAMMA_COUNT];
    for (uint32_t i = 0; i < BLOOK_GAMMA_COUNT; i++) {
        if (strength_pct >= 100u) {
            eff_gamma[i] = blk->gamma[i];
        } else {
            int32_t sg = (int32_t)(snap->gamma[i] & 0x3FFu);
            int32_t lg = (int32_t)(blk->gamma[i] & 0x3FFu);
            int32_t v  = sg + ((lg - sg) * (int32_t)strength_pct + (lg >= sg ? 50 : -50)) / 100;
            if (v < 0) v = 0; else if (v > 1023) v = 1023;
            eff_gamma[i] = (uint32_t)v;
        }
    }

    int32_t eff_main[9];
    int16_t eff_lv[9];
    int32_t look[9], stock[9], tmp[9];
    for (int i = 0; i < 9; i++) (void)isp_decode_main((uint32_t)snap->matrix_main[i], &stock[i]);
    for (int i = 0; i < 9; i++) look[i] = blk->matrix_main[i];
    if (compose) mat3_mul_q10_i32(look, stock, eff_main);
    else for (int i = 0; i < 9; i++) eff_main[i] = look[i];
    if (strength_pct < 100u) {
        for (int i = 0; i < 9; i++) {
            int32_t d = eff_main[i] - stock[i];
            eff_main[i] = clamp_s13(stock[i] + (d * (int32_t)strength_pct + (d >= 0 ? 50 : -50)) / 100);
        }
    }

    for (int i = 0; i < 9; i++) { look[i] = blk->matrix_lv[i]; stock[i] = snap->matrix_lv[i]; }
    if (compose) mat3_mul_q10_i32(look, stock, tmp);
    else for (int i = 0; i < 9; i++) tmp[i] = look[i];
    if (strength_pct < 100u) {
        for (int i = 0; i < 9; i++) {
            int32_t d = tmp[i] - stock[i];
            tmp[i] = clamp_s13(stock[i] + (d * (int32_t)strength_pct + (d >= 0 ? 50 : -50)) / 100);
        }
    }
    for (int i = 0; i < 9; i++) eff_lv[i] = (int16_t)tmp[i];

    uint32_t eff_lut[BLOOK_LUT3D_COUNT];
    if (blocks & (1u << ISP_BLK_LUT)) {
        for (uint32_t i = 0; i < BLOOK_LUT3D_COUNT; i++) {
            eff_lut[i] = (strength_pct >= 100u)
                ? blk->lut3d[i]
                : blend_lut3d_word(0u, blk->lut3d[i], strength_pct);
        }
    }

    int fd = (int)sys_open("/dev/mem", SYS_O_RDWR | SYS_O_SYNC, 0);
    if (fd < 0) return ISP_ERR_DEVMEM;

    struct devmem_region rw[ISP_BLK_COUNT], lut_ctrl_rw;
    struct isp_mmio m;
    uint32_t already = 0;
    uint32_t lv_want[6];
    for (int i = 0; i < 6; i++) lv_want[i] = 0;
    int rc = isp_map_writers(fd, avcam_pa, 1, rw, &lut_ctrl_rw, &already);
    if (rc != ISP_OK) {
        sys_close(fd);
        return rc;
    }
    if (already != 0u) { rc = ISP_ERR_NOT_STOCK; goto out_writers; }
    rc = isp_mmio_map(fd, blocks, 1, &m);
    if (rc != ISP_OK) goto out_writers;

    /* The knot layout decides what the 96 gamma words mean: never overwrite, only compare */
    if (m.segs.ptr) {
        const volatile uint32_t *segs = (const volatile uint32_t *)m.segs.ptr;
        for (uint32_t i = 0; i < BLOOK_GAMMA_SEG_COUNT; i++) {
            if (segs[i] != blk->gamma_seg_counts[i]) { rc = ISP_ERR_SEGS; goto out_mmio; }
        }
    }

    /* 1. Patch writers; on failure un-patch them all again (SRAM is still untouched) */
    for (int i = 0; i < ISP_BLK_COUNT; i++) {
        if (!(blocks & (1u << i))) continue;
        if (set_writer_patched(rw[i].ptr, isp_writer_sig(i), 1) != 0) {
            for (int j = 0; j <= i; j++) (void)set_writer_patched(rw[j].ptr, isp_writer_sig(j), 0);
            rc = ISP_ERR_PATCH;
            goto out_mmio;
        }
    }
    if (blocks & (1u << ISP_BLK_LUT)) {
        if (isp_patch_lut_ctrl(&lut_ctrl_rw, 1) != 0) {
            for (int j = 0; j < ISP_BLK_COUNT; j++) (void)set_writer_patched(rw[j].ptr, isp_writer_sig(j), 0);
            (void)isp_patch_lut_ctrl(&lut_ctrl_rw, 0);
            rc = ISP_ERR_PATCH;
            goto out_mmio;
        }
    }

    /* 2. Write SRAM */
    if (m.gam.ptr) {
        volatile uint32_t *gam = (volatile uint32_t *)m.gam.ptr;
        for (uint32_t i = 0; i < CXD4132_GAMMA_WORDS; i++) gam[i] = eff_gamma[i];
    }
    if (m.mat.ptr) {
        volatile uint32_t *mat = (volatile uint32_t *)m.mat.ptr;
        for (uint32_t i = 0; i < CXD4132_MAT_MAIN_WORDS; i++) mat[i] = (uint32_t)eff_main[i];
    }
    if (m.lv.ptr) {
        volatile uint32_t *lv = (volatile uint32_t *)m.lv.ptr;
        isp_pack_lv(eff_lv, lv, lv_want);
        for (uint32_t i = 0; i < 6u; i++) lv[2u + i] = lv_want[i];
    }
    armv6_dsb();
    if (m.wen.ptr) isp_write_lut(&m, eff_lut, 1, 0);

    /* 3. Settle, then compare every word (masked to the bits this block owns) */
    sys_sleep_ms(60u);
    if (m.gam.ptr) {
        const volatile uint32_t *gam = (const volatile uint32_t *)m.gam.ptr;
        for (uint32_t i = 0; i < CXD4132_GAMMA_WORDS; i++) {
            isp_rb_check(rb, ISP_BLK_GAMMA, i, eff_gamma[i], gam[i] & 0x3FFu);
        }
    }
    if (m.mat.ptr) {
        const volatile uint32_t *mat = (const volatile uint32_t *)m.mat.ptr;
        for (uint32_t i = 0; i < CXD4132_MAT_MAIN_WORDS; i++) {
            isp_rb_check(rb, ISP_BLK_MAIN, i, (uint32_t)eff_main[i] & 0x1FFFu, mat[i] & 0x1FFFu);
        }
    }
    if (m.lv.ptr) {
        const volatile uint32_t *lv = (const volatile uint32_t *)m.lv.ptr;
        for (uint32_t i = 0; i < 6u; i++) {
            uint32_t mask = (i & 1u) ? 0x1FFF0000u : 0x1FFF1FFFu;
            isp_rb_check(rb, ISP_BLK_LV, i, lv_want[i] & mask, lv[2u + i] & mask);
        }
    }
    if (m.wen.ptr) {
        volatile uint32_t *wen = (volatile uint32_t *)m.wen.ptr;
        *wen = 1u;
        armv6_dsb();
        for (int b = 0; b < 8; b++) {
            const volatile uint32_t *bk = (const volatile uint32_t *)m.banks[b].ptr;
            uint32_t woff = CXD4132_LUT3D_BANKS[b].word_offset;
            uint32_t cnt  = CXD4132_LUT3D_BANKS[b].word_count;
            for (uint32_t i = 0; i < cnt; i++) {
                isp_rb_check(rb, ISP_BLK_LUT, woff + i, eff_lut[woff + i], bk[i] & 0x007F7F7Fu);
            }
        }
        *wen = 0u;
        armv6_dsb();
    }

out_mmio:
    isp_mmio_unmap(&m);
out_writers:
    devmem_close_region(&lut_ctrl_rw);
    for (int i = 0; i < ISP_BLK_COUNT; i++) devmem_close_region(&rw[i]);
    sys_close(fd);
    return rc;
}

static inline int isp_apply_blook(uint32_t avcam_pa, const struct blook_v2 *blk,
                                  const struct isp_snapshot *snap, struct isp_readback *rb) {
    return isp_apply_blook_strength(avcam_pa, blk, snap, 100u, rb);
}

/*
 * Fast-swap look directly into ISP SRAM using an already-captured live stock snapshot (`snap`).
 * Skips the 50-150ms restore+settle cycle and 60ms readback sleep so switching looks or
 * sliding Strength inside the interactive Film Picker takes ~3-5 ms (zero UI stall!).
 * Still 100% fail-closed: validates blook, ORIL, all 32-byte writer signatures, and gamma segs.
 */
static inline int isp_fast_swap_blook_strength(uint32_t avcam_pa, const struct blook_v2 *blk,
                                               const struct isp_snapshot *snap, uint32_t strength_pct,
                                               struct isp_expect *exp, struct isp_wake *prime) {
    if (blook_validate(blk) != 0) return ISP_ERR_BLOOK;
    if (!avcam_pa_in_bounds(avcam_pa)) return ISP_ERR_PA;
    if (!isp_snapshot_usable(snap)) return ISP_ERR_IMPLAUSIBLE;
    if (strength_pct > 100u) strength_pct = 100u;

    const uint32_t blocks  = isp_blocks_from_flags(blk->flags);
#if !CAM_HAVE_LUT3D
    if (blocks & ~ISP_ALL_BLOCKS) return ISP_ERR_BLOOK; /* look uses the 3D LUT */
#endif
    const int      compose = (blk->flags & BLOOK_MATRIX_COMPOSE) != 0u;
    if (compose && (blocks & (1u << ISP_BLK_LV)) &&
        (isp_snapshot_implausible(snap) & (1u << ISP_BLK_LV))) {
        return ISP_ERR_LV_IDLE;
    }

    uint32_t eff_gamma[BLOOK_GAMMA_COUNT];
    for (uint32_t i = 0; i < BLOOK_GAMMA_COUNT; i++) {
        if (strength_pct >= 100u) {
            eff_gamma[i] = blk->gamma[i];
        } else {
            int32_t sg = (int32_t)(snap->gamma[i] & 0x3FFu);
            int32_t lg = (int32_t)(blk->gamma[i] & 0x3FFu);
            int32_t v  = sg + ((lg - sg) * (int32_t)strength_pct + (lg >= sg ? 50 : -50)) / 100;
            if (v < 0) v = 0; else if (v > 1023) v = 1023;
            eff_gamma[i] = (uint32_t)v;
        }
    }

    int32_t eff_main[9];
    int16_t eff_lv[9];
    int32_t look[9], stock[9], tmp[9];
    for (int i = 0; i < 9; i++) (void)isp_decode_main((uint32_t)snap->matrix_main[i], &stock[i]);
    for (int i = 0; i < 9; i++) look[i] = blk->matrix_main[i];
    if (compose) mat3_mul_q10_i32(look, stock, eff_main);
    else for (int i = 0; i < 9; i++) eff_main[i] = look[i];
    if (strength_pct < 100u) {
        for (int i = 0; i < 9; i++) {
            int32_t d = eff_main[i] - stock[i];
            eff_main[i] = clamp_s13(stock[i] + (d * (int32_t)strength_pct + (d >= 0 ? 50 : -50)) / 100);
        }
    }

    for (int i = 0; i < 9; i++) { look[i] = blk->matrix_lv[i]; stock[i] = snap->matrix_lv[i]; }
    if (compose) mat3_mul_q10_i32(look, stock, tmp);
    else for (int i = 0; i < 9; i++) tmp[i] = look[i];
    if (strength_pct < 100u) {
        for (int i = 0; i < 9; i++) {
            int32_t d = tmp[i] - stock[i];
            tmp[i] = clamp_s13(stock[i] + (d * (int32_t)strength_pct + (d >= 0 ? 50 : -50)) / 100);
        }
    }
    for (int i = 0; i < 9; i++) eff_lv[i] = (int16_t)tmp[i];

    uint32_t eff_lut[BLOOK_LUT3D_COUNT];
    if (blocks & (1u << ISP_BLK_LUT)) {
        for (uint32_t i = 0; i < BLOOK_LUT3D_COUNT; i++) {
            eff_lut[i] = (strength_pct >= 100u)
                ? blk->lut3d[i]
                : blend_lut3d_word(0u, blk->lut3d[i], strength_pct);
        }
    }

    int fd = (int)sys_open("/dev/mem", SYS_O_RDWR | SYS_O_SYNC, 0);
    if (fd < 0) return ISP_ERR_DEVMEM;

    struct devmem_region rw[ISP_BLK_COUNT], lut_ctrl_rw;
    struct isp_mmio m;
    uint32_t already = 0;
    int rc = isp_map_writers(fd, avcam_pa, 1, rw, &lut_ctrl_rw, &already);
    if (rc != ISP_OK) {
        sys_close(fd);
        return rc;
    }

    uint32_t restore_blocks = already & ~blocks;
    rc = isp_mmio_map(fd, blocks | restore_blocks, 1, &m);
    if (rc != ISP_OK) goto out_writers;

    if (m.segs.ptr && (blocks & (1u << ISP_BLK_GAMMA))) {
        const volatile uint32_t *segs = (const volatile uint32_t *)m.segs.ptr;
        if (prime && (!exp || !exp->ctrl_valid)) { rc = ISP_ERR_NO_STOCK; goto out_mmio; }
        if (prime) {
            /* Every one of these must hold, or Sony's code is (or was) at work: leave it alone */
            static const uint32_t identity[9] = {1024u, 0, 0, 0, 1024u, 0, 0, 0, 1024u};
            if (!isp_segs_equal(segs, ISP_POWER_ON_SEGS) || !m.mat.ptr ||
                !isp_main_equal((const volatile uint32_t *)m.mat.ptr, identity) ||
                !isp_segs_equal(snap->gamma_segs, blk->gamma_seg_counts)) { rc = ISP_ERR_SEGS; goto out_mmio; }
        } else if (!isp_segs_equal(segs, blk->gamma_seg_counts)) { rc = ISP_ERR_SEGS; goto out_mmio; }
    }

    int wrote = 0;
    /* Until here nothing was changed, so an earlier *exp still describes the ISP */
    if (exp) exp->valid = 0;

    /* Patch needed writers, unpatch any blocks not used by the new look */
    for (int i = 0; i < ISP_BLK_COUNT; i++) {
        int want = (blocks & (1u << i)) ? 1 : 0;
        if (set_writer_patched(rw[i].ptr, isp_writer_sig(i), want) != 0) {
            rc = ISP_ERR_PATCH;
            goto unwind;
        }
    }
    if (isp_patch_lut_ctrl(&lut_ctrl_rw, (blocks & (1u << ISP_BLK_LUT)) ? 1 : 0) != 0) {
        rc = ISP_ERR_PATCH;
        goto unwind;
    }

    /* The ISP may have been reset, or Sony may have switched layout, since the check above */
    if (m.segs.ptr) {
        const uint32_t *want = (blocks & (1u << ISP_BLK_GAMMA)) ? blk->gamma_seg_counts : snap->gamma_segs;
        if (prime) {
            static const uint32_t identity[9] = {1024u, 0, 0, 0, 1024u, 0, 0, 0, 1024u};
            sys_sleep_ms(ISP_INFLIGHT_MS); /* then judge again, with nobody else writing */
            want = ISP_POWER_ON_SEGS;
            if (!isp_main_equal((const volatile uint32_t *)m.mat.ptr, identity)) { rc = ISP_ERR_SEGS; goto unwind; }
            for (uint32_t i = 0; i < BLOOK_GAMMA_COUNT; i++) {
                prime->on_gamma[i] = ((const volatile uint32_t *)m.gam.ptr)[i];
                prime->look_gamma[i] = eff_gamma[i];
            }
            for (int i = 0; i < 3; i++) prime->on_ctrl[i] = ((const volatile uint32_t *)m.mat.ptr)[i - 3];
        }
        if (!isp_segs_equal((const volatile uint32_t *)m.segs.ptr, want)) { rc = ISP_ERR_SEGS; goto unwind; }
    }

    wrote = 1;
    /* Write SRAM (or restore stock for any previously patched block not in this look) */
    if (m.gam.ptr) {
        volatile uint32_t *gam = (volatile uint32_t *)m.gam.ptr;
        const uint32_t *src_g = (blocks & (1u << ISP_BLK_GAMMA)) ? eff_gamma : snap->gamma;
        for (uint32_t i = 0; i < CXD4132_GAMMA_WORDS; i++) gam[i] = src_g[i];
        if (prime && m.segs.ptr) { /* same order as Sony's writer: curve, then layout */
            volatile uint32_t *segs = (volatile uint32_t *)m.segs.ptr;
            for (uint32_t i = 0; i < BLOOK_GAMMA_SEG_COUNT; i++) segs[i] = blk->gamma_seg_counts[i];
        }
    }
    if (m.mat.ptr) {
        volatile uint32_t *mat = (volatile uint32_t *)m.mat.ptr;
        if (prime) { /* Sony's (now blocked) matrix writer sets these three words first */
            for (int i = 0; i < 3; i++) if (mat[i - 3] != exp->ctrl[i]) mat[i - 3] = exp->ctrl[i];
        }
        if (blocks & (1u << ISP_BLK_MAIN)) {
            for (uint32_t i = 0; i < CXD4132_MAT_MAIN_WORDS; i++) mat[i] = (uint32_t)eff_main[i];
        } else {
            for (uint32_t i = 0; i < CXD4132_MAT_MAIN_WORDS; i++) {
                int32_t v; (void)isp_decode_main((uint32_t)snap->matrix_main[i], &v);
                mat[i] = (uint32_t)v;
            }
        }
    }
    if (m.lv.ptr) {
        volatile uint32_t *lv = (volatile uint32_t *)m.lv.ptr;
        if (blocks & (1u << ISP_BLK_LV)) {
            uint32_t lv_want[6];
            isp_pack_lv(eff_lv, lv, lv_want);
            for (uint32_t i = 0; i < 6u; i++) lv[2u + i] = lv_want[i];
        } else {
            for (uint32_t i = 0; i < 6u; i++) lv[2u + i] = snap->matrix_lv_raw[i];
        }
    }
    armv6_dsb();
    if (m.wen.ptr) {
        if (blocks & (1u << ISP_BLK_LUT)) isp_write_lut(&m, eff_lut, 1, 0);
        else isp_write_lut(&m, snap->lut3d, 0, snap->lut3d_ctrl);
    }

    /* Never report a look as applied without reading it back. The registers may take a frame to
     * show new values, so a mismatch only counts if it persists (no delay when it is right). */
    armv6_dsb();
    uint32_t main13[9];
    for (uint32_t i = 0; i < 9u; i++) main13[i] = (uint32_t)eff_main[i] & 0x1FFFu;
    for (int tries = 0; tries < 4; tries++) {
        rc = ISP_OK;
        if (m.gam.ptr && (blocks & (1u << ISP_BLK_GAMMA)) &&
            !isp_gamma_equal((const volatile uint32_t *)m.gam.ptr, eff_gamma)) rc = ISP_ERR_VERIFY;
        if (m.mat.ptr && (blocks & (1u << ISP_BLK_MAIN)) &&
            !isp_main_equal((const volatile uint32_t *)m.mat.ptr, main13)) rc = ISP_ERR_VERIFY;
        for (int i = 0; prime && i < 3; i++) {
            if (((const volatile uint32_t *)m.mat.ptr)[i - 3] != exp->ctrl[i]) rc = ISP_ERR_VERIFY;
        }
        if (rc == ISP_OK) break;
        if (m.segs.ptr && (blocks & (1u << ISP_BLK_GAMMA)) &&
            !isp_segs_equal((const volatile uint32_t *)m.segs.ptr, blk->gamma_seg_counts)) break;
        if (tries < 3) sys_sleep_ms(20u);
    }
    if (m.segs.ptr && (blocks & (1u << ISP_BLK_GAMMA)) &&
        !isp_segs_equal((const volatile uint32_t *)m.segs.ptr, blk->gamma_seg_counts)) rc = ISP_ERR_SEGS;
    if (rc != ISP_OK) goto unwind;
    if (exp) {
        exp->blocks = blocks;
        if (!prime && m.mat.ptr) { /* values the camera itself uses while a look is known to work */
            for (int i = 0; i < 3; i++) exp->ctrl[i] = ((const volatile uint32_t *)m.mat.ptr)[i - 3];
            exp->ctrl_valid = 1;
        }
        for (uint32_t i = 0; i < BLOOK_GAMMA_SEG_COUNT; i++) exp->segs[i] = blk->gamma_seg_counts[i];
        for (uint32_t i = 0; i < BLOOK_GAMMA_COUNT; i++) exp->gamma[i] = eff_gamma[i];
        for (uint32_t i = 0; i < 9u; i++) exp->main[i] = main13[i];
        exp->valid = 1;
    }
    goto out_mmio;

unwind:
    if (wrote && prime) prime->torn = (isp_write_whole_stock(&m, snap, prime->on_ctrl) != 0);
    /* Give every register back to Sony's code: a half-applied look must never block it */
    for (int i = 0; i < ISP_BLK_COUNT; i++) {
        if (set_writer_patched(rw[i].ptr, isp_writer_sig(i), 0) != 0) rc = ISP_ERR_PATCH;
    }
    if (isp_patch_lut_ctrl(&lut_ctrl_rw, 0) != 0) rc = ISP_ERR_PATCH;
out_mmio:
    isp_mmio_unmap(&m);
out_writers:
    devmem_close_region(&lut_ctrl_rw);
    for (int i = 0; i < ISP_BLK_COUNT; i++) devmem_close_region(&rw[i]);
    sys_close(fd);
    return rc;
}

#define ISP_LIVE_RESET  0 /* gamma layout is not the expected one */
#define ISP_LIVE_GAMMA  1 /* layout ok, main matrix still identity */
#define ISP_LIVE_READY  2 /* layout ok, main matrix programmed */
#define ISP_LIVE_ERR   -1

/*
 * Read-only look at the ISP. Returns ISP_LIVE_*; *identity = main matrix is the reset value;
 * *mat_sum fingerprints the matrix. If `exp` is valid, *match says whether the look still holds:
 * every layout and matrix register, plus 12 of the 96 gamma words, rotating with `phase`.
 * Without `exp` the question is "has Sony finished programming?", so gamma and matrix must also
 * make sense; right layout with leftover reset values reports ISP_LIVE_RESET.
 */
static inline int isp_live_state(const uint32_t segs[BLOOK_GAMMA_SEG_COUNT], const struct isp_expect *exp,
                                 uint32_t phase, int *identity, uint32_t *mat_sum, int *match) {
    *identity = 0; *mat_sum = 0; *match = 0;
    int fd = (int)sys_open("/dev/mem", SYS_O_RDONLY | SYS_O_SYNC, 0);
    if (fd < 0) return ISP_LIVE_ERR;
    struct isp_mmio m;
    int st = ISP_LIVE_ERR;
    if (isp_mmio_map(fd, (1u << ISP_BLK_GAMMA) | (1u << ISP_BLK_MAIN), 0, &m) == ISP_OK) {
        const volatile uint32_t *mat = (const volatile uint32_t *)m.mat.ptr;
        const volatile uint32_t *gam = (const volatile uint32_t *)m.gam.ptr;
        uint32_t v[9];
        int offdiag = 0, same = 1;
        for (uint32_t i = 0; i < 9u; i++) {
            v[i] = mat[i] & 0x1FFFu;
            if ((i % 4u) != 0u && v[i] != 0u) offdiag = 1;
            *mat_sum = *mat_sum * 31u + v[i];
        }
        *identity = (!offdiag && v[0] == 1024u && v[4] == 1024u && v[8] == 1024u);
        if (!isp_segs_equal((const volatile uint32_t *)m.segs.ptr, segs)) st = ISP_LIVE_RESET;
        else st = offdiag ? ISP_LIVE_READY : ISP_LIVE_GAMMA;
        if (!exp) {
            *match = isp_segs_equal((const volatile uint32_t *)m.segs.ptr, segs); /* layout only */
            int32_t sm[9];
            for (uint32_t i = 0; i < 9u; i++) sm[i] = sign_extend_13(v[i]);
            if (!isp_mat3_plausible(sm)) st = ISP_LIVE_RESET;
            for (uint32_t i = 0; i < BLOOK_GAMMA_COUNT; i++) {
                if ((gam[i] & 0xFFFFu) > 1023u) st = ISP_LIVE_RESET;
            }
            if ((gam[BLOOK_GAMMA_COUNT - 1u] & 0xFFFFu) <= (gam[0] & 0xFFFFu)) st = ISP_LIVE_RESET;
        }
        if (exp && exp->valid) {
            if (st == ISP_LIVE_RESET) same = 0;
            if (exp->blocks & (1u << ISP_BLK_MAIN)) {
                for (uint32_t i = 0; i < 9u; i++) if (v[i] != exp->main[i]) same = 0;
            }
            if (exp->blocks & (1u << ISP_BLK_GAMMA)) {
                for (uint32_t i = phase % 8u; i < BLOOK_GAMMA_COUNT; i += 8u) {
                    if ((gam[i] & 0xFFFFu) != exp->gamma[i]) same = 0;
                }
            }
            *match = same;
        }
        isp_mmio_unmap(&m);
    }
    sys_close(fd);
    return st;
}

static inline int load_blook_file(const char *path, struct blook_v2 *out) {
    int fd = (int)sys_open(path, SYS_O_RDONLY, 0);
    if (fd < 0) return -1;
    uint8_t *dst = (uint8_t *)out;
    uint32_t got = 0;
    while (got < sizeof(*out)) {
        long n = sys_read(fd, dst + got, (uint32_t)(sizeof(*out) - got));
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    sys_close(fd);
    if (got != sizeof(*out)) return -2;
    out->name[31] = '\0';
    return blook_validate(out);
}

static inline int save_snapshot_file(const char *path, const struct isp_snapshot *snap) {
    int fd = (int)sys_open(path, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, 0644);
    if (fd < 0) return -1;
    const uint8_t *src = (const uint8_t *)snap;
    uint32_t sent = 0;
    while (sent < sizeof(*snap)) {
        long n = sys_write(fd, src + sent, (uint32_t)(sizeof(*snap) - sent));
        if (n <= 0) { sys_close(fd); return -2; }
        sent += (uint32_t)n;
    }
    sys_close(fd);
    return 0;
}

static inline int load_snapshot_file(const char *path, struct isp_snapshot *snap) {
    int fd = (int)sys_open(path, SYS_O_RDONLY, 0);
    if (fd < 0) return -1;
    uint8_t *dst = (uint8_t *)snap;
    uint32_t got = 0;
    while (got < sizeof(*snap)) {
        long n = sys_read(fd, dst + got, (uint32_t)(sizeof(*snap) - got));
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    sys_close(fd);
    if (got != sizeof(*snap) || snap->magic != SNAP_MAGIC || !snap->valid) return -2;
    return 0;
}

#endif /* ISP_ENGINE_H */

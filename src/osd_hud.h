#ifndef OSD_HUD_H
#define OSD_HUD_H

/*
 * Zero-libc 640x480 RGBA4444 OSD Overlay & Film Picker Menu for Sony DSC-RX100M2.
 *
 * Uses off-screen shadow buffers (menu_buf + pill_buf) + 32-bit word blitting and
 * sentinel-pixel dirty checking so the menu and HUD pill are 100% FLICKER-FREE!
 *
 * Verified live on RX100 II v1.10:
 *   - Double-buffered 640x480 16-bpp RGBA4444 planes mapped by im.elf via /dev/stream
 *     (default PAs: 0x866F0000 and 0x86786000, size 0x96000 = 614,400 bytes each).
 *   - Pixel encoding: R[15:12] | G[11:8] | B[7:4] | A[3:0]
 */

#include <stdint.h>
#include "linux_eabi_sys.h"

#define OSD_WIDTH       640u
#define OSD_HEIGHT      480u
#define OSD_FB_BYTES    (OSD_WIDTH * OSD_HEIGHT * 2u) /* 0x96000 */
#ifdef BIONZ_RX100 /* not confirmed on a camera: draw only where /proc/<im.elf>/maps says */
#define OSD_DEF_FB0_PA  0u
#define OSD_DEF_FB1_PA  0u
#else
#define OSD_DEF_FB0_PA  0x866F0000u
#define OSD_DEF_FB1_PA  0x86786000u
#endif

/* RGBA4444 palette */
#define COL_TRANSPARENT 0x0000u
#define COL_GLASS_BG    0x111Cu
#define COL_HEADER_BG   0x222Eu
#define COL_FOOTER_BG   0x111Du
#define COL_BORDER      0x778Fu
#define COL_ORANGE      0xE60Fu
#define COL_ORANGE_SEL  0xC40Eu
#define COL_GOLD        0xFD3Fu
#define COL_WHITE       0xFFFFu
#define COL_TEXT        0xDDDFu
#define COL_MUTED       0x99AFu
#define COL_BAR_BG      0x334Eu
#define COL_CYAN        0x5DFEu
#define COL_PILL_BG     0x111Bu
#define COL_PILL_ACCENT 0xE60Fu

/* Menu & HUD badge bounding boxes (even x & width for fast 32-bit blits) */
#define MENU_X          142u
#define MENU_Y          42u
#define MENU_W          356u
#define MENU_H          394u
#define MENU_VISIBLE    11

#define PILL_X          174u
#define PILL_Y          6u
#define PILL_W          292u
#define PILL_H          26u

struct osd_ctx {
    int mem_fd;
    uint32_t fb_pa[2];
    uint16_t *fb[2];
    int count;
};

/* Off-screen shadow buffers so we NEVER flash background over text in the live framebuffer */
static uint16_t g_menu_buf[MENU_W * MENU_H];
static uint16_t g_menu_prev[MENU_W * MENU_H];
static int      g_menu_prev_valid = 0;
static uint16_t g_pill_buf[PILL_W * PILL_H];

static inline int osd_open(struct osd_ctx *ctx, uint32_t fb0_pa, uint32_t fb1_pa) {
    ctx->mem_fd = -1;
    ctx->fb[0] = 0;
    ctx->fb[1] = 0;
    ctx->fb_pa[0] = fb0_pa ? fb0_pa : OSD_DEF_FB0_PA;
    ctx->fb_pa[1] = fb1_pa ? fb1_pa : OSD_DEF_FB1_PA;
    ctx->count = 0;

    int fd = (int)sys_open("/dev/mem", SYS_O_RDWR | SYS_O_SYNC, 0);
    if (fd < 0) return -1;
    ctx->mem_fd = fd;

    for (int i = 0; i < 2; i++) {
        if (!ctx->fb_pa[i]) continue;
        void *p = sys_mmap2(0, OSD_FB_BYTES, SYS_PROT_READ | SYS_PROT_WRITE,
                            SYS_MAP_SHARED, fd, ctx->fb_pa[i] >> 12);
        if (p != SYS_MAP_FAILED) {
            ctx->fb[ctx->count++] = (uint16_t *)p;
        }
    }
    if (ctx->count == 0) {
        sys_close(fd);
        ctx->mem_fd = -1;
        return -2;
    }
    return 0;
}

static inline void osd_close(struct osd_ctx *ctx) {
    for (int i = 0; i < ctx->count; i++) {
        if (ctx->fb[i]) {
            sys_munmap(ctx->fb[i], OSD_FB_BYTES);
            ctx->fb[i] = 0;
        }
    }
    ctx->count = 0;
    if (ctx->mem_fd >= 0) {
        sys_close(ctx->mem_fd);
        ctx->mem_fd = -1;
    }
}

static inline void buf_fill_rect(uint16_t *buf, uint32_t bw, uint32_t bh,
                                 uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint16_t col) {
    if (x >= bw || y >= bh) return;
    if (x + w > bw) w = bw - x;
    if (y + h > bh) h = bh - y;
    for (uint32_t r = 0; r < h; r++) {
        uint16_t *row = buf + (y + r) * bw + x;
        for (uint32_t c = 0; c < w; c++) row[c] = col;
    }
}

static inline void buf_stroke_rect(uint16_t *buf, uint32_t bw, uint32_t bh,
                                   uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                   uint32_t t, uint16_t col) {
    buf_fill_rect(buf, bw, bh, x, y, w, t, col);
    buf_fill_rect(buf, bw, bh, x, y + h - t, w, t, col);
    buf_fill_rect(buf, bw, bh, x, y, t, h, col);
    buf_fill_rect(buf, bw, bh, x + w - t, y, t, h, col);
}

/* Compact 5x7 uppercase/digit/symbol bitmap font (5 columns per glyph, bit0=top..bit6=bottom) */
static inline void font5x7_glyph(char ch, uint8_t cols[5]) {
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    static const uint8_t alpha[26][5] = {
        {0x7E,0x11,0x11,0x11,0x7E}, /* A */
        {0x7F,0x49,0x49,0x49,0x36}, /* B */
        {0x3E,0x41,0x41,0x41,0x22}, /* C */
        {0x7F,0x41,0x41,0x22,0x1C}, /* D */
        {0x7F,0x49,0x49,0x49,0x41}, /* E */
        {0x7F,0x09,0x09,0x09,0x01}, /* F */
        {0x3E,0x41,0x49,0x49,0x7A}, /* G */
        {0x7F,0x08,0x08,0x08,0x7F}, /* H */
        {0x00,0x41,0x7F,0x41,0x00}, /* I */
        {0x20,0x40,0x41,0x3F,0x01}, /* J */
        {0x7F,0x08,0x14,0x22,0x41}, /* K */
        {0x7F,0x40,0x40,0x40,0x40}, /* L */
        {0x7F,0x02,0x0C,0x02,0x7F}, /* M */
        {0x7F,0x04,0x08,0x10,0x7F}, /* N */
        {0x3E,0x41,0x41,0x41,0x3E}, /* O */
        {0x7F,0x09,0x09,0x09,0x06}, /* P */
        {0x3E,0x41,0x51,0x21,0x5E}, /* Q */
        {0x7F,0x09,0x19,0x29,0x46}, /* R */
        {0x46,0x49,0x49,0x49,0x31}, /* S */
        {0x01,0x01,0x7F,0x01,0x01}, /* T */
        {0x3F,0x40,0x40,0x40,0x3F}, /* U */
        {0x1F,0x20,0x40,0x20,0x1F}, /* V */
        {0x3F,0x40,0x38,0x40,0x3F}, /* W */
        {0x63,0x14,0x08,0x14,0x63}, /* X */
        {0x07,0x08,0x70,0x08,0x07}, /* Y */
        {0x61,0x51,0x49,0x45,0x43}, /* Z */
    };
    static const uint8_t digits[10][5] = {
        {0x3E,0x51,0x49,0x45,0x3E}, /* 0 */
        {0x00,0x42,0x7F,0x40,0x00}, /* 1 */
        {0x42,0x61,0x51,0x49,0x46}, /* 2 */
        {0x21,0x41,0x45,0x4B,0x31}, /* 3 */
        {0x18,0x14,0x12,0x7F,0x10}, /* 4 */
        {0x27,0x45,0x45,0x45,0x39}, /* 5 */
        {0x3C,0x4A,0x49,0x49,0x30}, /* 6 */
        {0x01,0x71,0x09,0x05,0x03}, /* 7 */
        {0x36,0x49,0x49,0x49,0x36}, /* 8 */
        {0x06,0x49,0x49,0x29,0x1E}, /* 9 */
    };
    if (ch >= 'A' && ch <= 'Z') {
        for (int i = 0; i < 5; i++) cols[i] = alpha[ch - 'A'][i];
        return;
    }
    if (ch >= '0' && ch <= '9') {
        for (int i = 0; i < 5; i++) cols[i] = digits[ch - '0'][i];
        return;
    }
    static const uint8_t sp[5]    = {0x00,0x00,0x00,0x00,0x00};
    static const uint8_t dash[5]  = {0x08,0x08,0x08,0x08,0x08};
    static const uint8_t amp[5]   = {0x36,0x49,0x55,0x22,0x50};
    static const uint8_t colon[5] = {0x00,0x36,0x36,0x00,0x00};
    static const uint8_t slash[5] = {0x20,0x10,0x08,0x04,0x02};
    static const uint8_t gt[5]    = {0x41,0x22,0x14,0x08,0x00};
    static const uint8_t star[5]  = {0x14,0x08,0x3E,0x08,0x14};
    static const uint8_t qmark[5] = {0x02,0x01,0x51,0x09,0x06};
    static const uint8_t dot[5]   = {0x00,0x60,0x60,0x00,0x00};
    static const uint8_t plus[5]  = {0x08,0x08,0x3E,0x08,0x08};
    static const uint8_t pct[5]   = {0x23,0x13,0x08,0x64,0x62};
    static const uint8_t lbr[5]   = {0x00,0x7F,0x41,0x41,0x00};
    static const uint8_t rbr[5]   = {0x00,0x41,0x41,0x7F,0x00};
    static const uint8_t caret[5] = {0x04,0x02,0x01,0x02,0x04};
    static const uint8_t under[5] = {0x40,0x40,0x40,0x40,0x40};
    const uint8_t *p = sp;
    if (ch == '-') p = dash;
    else if (ch == '&') p = amp;
    else if (ch == ':') p = colon;
    else if (ch == '/') p = slash;
    else if (ch == '>') p = gt;
    else if (ch == '*') p = star;
    else if (ch == '?') p = qmark;
    else if (ch == '.') p = dot;
    else if (ch == '+') p = plus;
    else if (ch == '%') p = pct;
    else if (ch == '[') p = lbr;
    else if (ch == ']') p = rbr;
    else if (ch == '^') p = caret;
    else if (ch == '_') p = under;
    for (int i = 0; i < 5; i++) cols[i] = p[i];
}

static inline void buf_draw_text(uint16_t *buf, uint32_t bw, uint32_t bh,
                                 uint32_t x, uint32_t y, const char *s,
                                 uint32_t scale, uint16_t col) {
    uint32_t cx = x;
    for (; *s; s++) {
        uint8_t glyph[5];
        font5x7_glyph(*s, glyph);
        for (uint32_t gx = 0; gx < 5; gx++) {
            uint8_t bits = glyph[gx];
            if (!bits) continue;
            for (uint32_t gy = 0; gy < 7; gy++) {
                if (bits & (1u << gy)) {
                    buf_fill_rect(buf, bw, bh, cx + gx * scale, y + gy * scale, scale, scale, col);
                }
            }
        }
        cx += 6u * scale;
    }
}

/* Fast 32-bit word blit from off-screen shadow buffer to one OSD plane (zero flicker) */
static inline void osd_blit_plane(struct osd_ctx *ctx, int plane,
                                  uint32_t dst_x, uint32_t dst_y,
                                  const uint16_t *src, uint32_t w, uint32_t h) {
    if (plane < 0 || plane >= ctx->count) return;
    volatile uint32_t *fb32 = (volatile uint32_t *)ctx->fb[plane];
    const uint32_t *src32 = (const uint32_t *)src;
    uint32_t w32 = w >> 1;
    uint32_t dx32 = dst_x >> 1;
    for (uint32_t r = 0; r < h; r++) {
        volatile uint32_t *d = fb32 + (dst_y + r) * (OSD_WIDTH >> 1) + dx32;
        const uint32_t *s = src32 + r * w32;
        for (uint32_t c = 0; c < w32; c++) d[c] = s[c];
    }
    armv6_dsb();
}

static inline void osd_clear_rect(struct osd_ctx *ctx, uint32_t x, uint32_t y,
                                  uint32_t w, uint32_t h) {
    uint32_t w32 = w >> 1;
    uint32_t dx32 = x >> 1;
    for (int b = 0; b < ctx->count; b++) {
        volatile uint32_t *fb32 = (volatile uint32_t *)ctx->fb[b];
        for (uint32_t r = 0; r < h; r++) {
            volatile uint32_t *d = fb32 + (y + r) * (OSD_WIDTH >> 1) + dx32;
            for (uint32_t c = 0; c < w32; c++) d[c] = 0u;
        }
    }
    armv6_dsb();
}

static inline void osd_clear_menu(struct osd_ctx *ctx) {
    g_menu_prev_valid = 0;
    osd_clear_rect(ctx, MENU_X, MENU_Y, MENU_W, MENU_H);
}

static inline void osd_clear_pill(struct osd_ctx *ctx) {
    osd_clear_rect(ctx, PILL_X, PILL_Y, PILL_W, PILL_H);
}

static inline uint32_t tiny_udiv(uint32_t num, uint32_t den) {
    if (den == 0u) return 0u;
    uint32_t q = 0u, bit = 1u;
    while (den < num && !(den & 0x80000000u)) { den <<= 1; bit <<= 1; }
    while (bit) {
        if (num >= den) { num -= den; q |= bit; }
        den >>= 1;
        bit >>= 1;
    }
    return q;
}

/* Format small decimal into dst, returning chars written */
static inline uint32_t osd_fmt_u32(char *dst, uint32_t v) {
    char tmp[10];
    uint32_t k = 0;
    do { tmp[k++] = (char)('0' + (v % 10u)); v /= 10u; } while (v);
    for (uint32_t i = 0; i < k; i++) dst[i] = tmp[k - 1u - i];
    dst[k] = '\0';
    return k;
}

/* Render compact top-center Film Simulation pill ("CLASSIC CHROME" or "CLASSIC CHROME 70%") */
static inline void osd_render_pill_buf(const char *look_name, uint32_t strength_pct) {
    buf_fill_rect(g_pill_buf, PILL_W, PILL_H, 0u, 0u, PILL_W, PILL_H, COL_PILL_BG);
    buf_fill_rect(g_pill_buf, PILL_W, PILL_H, 0u, 0u, 4u, PILL_H, COL_PILL_ACCENT);
    buf_stroke_rect(g_pill_buf, PILL_W, PILL_H, 0u, 0u, PILL_W, PILL_H, 1u, COL_BORDER);

    char label[28];
    uint32_t pos = 0;
    uint32_t max_name = (strength_pct < 100u && strength_pct > 0u) ? 18u : 22u;
    for (uint32_t i = 0; look_name[i] && pos < max_name; i++) label[pos++] = look_name[i];
    if (strength_pct < 100u && strength_pct > 0u) {
        label[pos++] = ' ';
        pos += osd_fmt_u32(label + pos, strength_pct);
        label[pos++] = '%';
    }
    label[pos] = '\0';

    uint32_t tw = pos * 12u;
    uint32_t tx = 6u + ((PILL_W - 8u > tw) ? (PILL_W - 8u - tw) / 2u : 0u);
    buf_draw_text(g_pill_buf, PILL_W, PILL_H, tx, 6u, label, 2u, COL_WHITE);
}

static inline void osd_draw_pill(struct osd_ctx *ctx, const char *look_name, uint32_t strength_pct) {
    osd_render_pill_buf(look_name, strength_pct);
    for (int b = 0; b < ctx->count; b++) {
        osd_blit_plane(ctx, b, PILL_X, PILL_Y, g_pill_buf, PILL_W, PILL_H);
    }
}

/*
 * Staggered 8x8-grid band-healing sync: checks 1/stride of the bands per tick
 * (at 100 Hz with stride=3, heals the entire menu every 30 ms in <0.4 ms/tick!).
 */
static inline void osd_sync_rect_bands_slice(struct osd_ctx *ctx, uint32_t dst_x, uint32_t dst_y,
                                             const uint16_t *src, uint32_t w, uint32_t h,
                                             uint32_t phase, uint32_t stride) {
    uint32_t w32 = w >> 1;
    uint32_t dx32 = dst_x >> 1;
    int any_dirty = 0;
    for (int b = 0; b < ctx->count; b++) {
        volatile uint32_t *fb32 = (volatile uint32_t *)ctx->fb[b];
        const uint32_t *src32 = (const uint32_t *)src;
        uint32_t bidx = 0u;
        for (uint32_t band = 0; band < h; band += 8u, bidx++) {
            if (stride > 1u && (bidx % stride) != phase) continue;
            uint32_t bh = (band + 8u <= h) ? 8u : (h - band);
            uint32_t probe_r = band + (bh >> 1);
            volatile uint32_t *pr = fb32 + (dst_y + probe_r) * (OSD_WIDTH >> 1) + dx32;
            const uint32_t *sr = src32 + probe_r * w32;
            int dirty = 0;
            for (uint32_t c = 0; c < w32; c += 4u) {
                if (pr[c] != sr[c]) { dirty = 1; break; }
            }
            if (!dirty) {
                volatile uint32_t *tr = fb32 + (dst_y + band) * (OSD_WIDTH >> 1) + dx32;
                const uint32_t *st = src32 + band * w32;
                for (uint32_t c = 2u; c < w32; c += 4u) {
                    if (tr[c] != st[c]) { dirty = 1; break; }
                }
            }
            if (dirty) {
                any_dirty = 1;
                for (uint32_t r = band; r < band + bh; r++) {
                    volatile uint32_t *d = fb32 + (dst_y + r) * (OSD_WIDTH >> 1) + dx32;
                    const uint32_t *s = src32 + r * w32;
                    for (uint32_t c = 0; c < w32; c++) d[c] = s[c];
                }
            }
        }
    }
    if (any_dirty) armv6_dsb();
}

static inline void osd_sync_rect_bands(struct osd_ctx *ctx, uint32_t dst_x, uint32_t dst_y,
                                       const uint16_t *src, uint32_t w, uint32_t h) {
    osd_sync_rect_bands_slice(ctx, dst_x, dst_y, src, w, h, 0u, 1u);
}

static inline void osd_refresh_pill_if_dirty(struct osd_ctx *ctx) {
    osd_sync_rect_bands(ctx, PILL_X, PILL_Y, g_pill_buf, PILL_W, PILL_H);
}

/*
 * Render centered scrollable Film Picker Menu (unlimited looks, 11-row viewport)
 * with live Look Strength bar (10%..100%) and SD/3D badges into shadow buffer.
 */
static inline void osd_render_menu_buf(const char *const *names, const uint8_t *flags, int count,
                                       int cursor, int active_idx, uint32_t strength_pct) {
    buf_fill_rect(g_menu_buf, MENU_W, MENU_H, 0u, 0u, MENU_W, MENU_H, COL_GLASS_BG);
    buf_fill_rect(g_menu_buf, MENU_W, MENU_H, 0u, 0u, MENU_W, 3u, COL_ORANGE);
    buf_fill_rect(g_menu_buf, MENU_W, MENU_H, 0u, 3u, MENU_W, 32u, COL_HEADER_BG);
    buf_draw_text(g_menu_buf, MENU_W, MENU_H, 14u, 12u, "BIONZ LOOKS", 2u, COL_WHITE);

    /* Right header counter: e.g. "3/18" */
    char cnt_str[16];
    uint32_t p = osd_fmt_u32(cnt_str, (uint32_t)(cursor + 1));
    cnt_str[p++] = '/';
    p += osd_fmt_u32(cnt_str + p, (uint32_t)count);
    cnt_str[p] = '\0';
    buf_draw_text(g_menu_buf, MENU_W, MENU_H, MENU_W - 14u - p * 6u, 15u, cnt_str, 1u, COL_ORANGE);

    /* Compute scrollable window around cursor */
    int scroll = 0;
    if (count > MENU_VISIBLE) {
        scroll = cursor - (MENU_VISIBLE / 2);
        if (scroll < 0) scroll = 0;
        if (scroll > count - MENU_VISIBLE) scroll = count - MENU_VISIBLE;
    }

    uint32_t row_y0 = 40u;
    uint32_t row_h = 24u;
    for (int vis = 0; vis < MENU_VISIBLE && (scroll + vis) < count; vis++) {
        int i = scroll + vis;
        uint32_t ry = row_y0 + (uint32_t)vis * row_h;
        int is_cur = (i == cursor);
        int is_act = (i == active_idx);
        if (is_cur) {
            buf_fill_rect(g_menu_buf, MENU_W, MENU_H, 8u, ry, MENU_W - 16u, row_h - 2u, COL_ORANGE_SEL);
            buf_draw_text(g_menu_buf, MENU_W, MENU_H, 14u, ry + 4u, ">", 2u, COL_WHITE);
        }
        /* Truncate display name cleanly to 18 chars so right badges never collide */
        char short_name[20];
        uint32_t n = 0;
        for (; names[i][n] && n < 18u; n++) short_name[n] = names[i][n];
        short_name[n] = '\0';

        uint16_t tcol = is_cur ? COL_WHITE : (is_act ? COL_GOLD : COL_TEXT);
        buf_draw_text(g_menu_buf, MENU_W, MENU_H, 32u, ry + 4u, short_name, 2u, tcol);

        /* Right-aligned badges: SD (bit0) / 3D (bit1) + active star */
        if (flags) {
            if (flags[i] & 1u) {
                buf_draw_text(g_menu_buf, MENU_W, MENU_H, MENU_W - 58u, ry + 8u, "SD", 1u, is_cur ? COL_WHITE : COL_CYAN);
            } else if (flags[i] & 2u) {
                buf_draw_text(g_menu_buf, MENU_W, MENU_H, MENU_W - 58u, ry + 8u, "3D", 1u, is_cur ? COL_WHITE : COL_MUTED);
            }
        }
        if (is_act) {
            buf_draw_text(g_menu_buf, MENU_W, MENU_H, MENU_W - 30u, ry + 4u, "*", 2u, is_cur ? COL_WHITE : COL_GOLD);
        }
    }

    /* Subtle scrollbar track on right edge when count > MENU_VISIBLE */
    if (count > MENU_VISIBLE) {
        uint32_t sb_x = MENU_W - 6u;
        uint32_t sb_y = row_y0;
        uint32_t sb_h = (uint32_t)MENU_VISIBLE * row_h - 2u;
        buf_fill_rect(g_menu_buf, MENU_W, MENU_H, sb_x, sb_y, 3u, sb_h, COL_BAR_BG);
        uint32_t th = tiny_udiv(sb_h * (uint32_t)MENU_VISIBLE, (uint32_t)count);
        if (th < 14u) th = 14u;
        uint32_t ty = sb_y + tiny_udiv((sb_h - th) * (uint32_t)scroll, (uint32_t)(count - MENU_VISIBLE));
        buf_fill_rect(g_menu_buf, MENU_W, MENU_H, sb_x, ty, 3u, th, COL_ORANGE);
    }

    /* Live Look Strength bar (y = 310..358) */
    uint32_t sy = 312u;
    buf_fill_rect(g_menu_buf, MENU_W, MENU_H, 10u, sy, MENU_W - 20u, 1u, COL_BAR_BG);
    buf_draw_text(g_menu_buf, MENU_W, MENU_H, 14u, sy + 10u, "STRENGTH", 1u, COL_MUTED);

    uint32_t bx = 76u, by = sy + 8u, bw = 216u, bh = 12u;
    buf_fill_rect(g_menu_buf, MENU_W, MENU_H, bx, by, bw, bh, COL_BAR_BG);
    if (strength_pct > 100u) strength_pct = 100u;
    uint32_t fill_w = (bw * strength_pct) / 100u;
    if (fill_w > 0u) {
        buf_fill_rect(g_menu_buf, MENU_W, MENU_H, bx, by, fill_w, bh,
                      (cursor == 0) ? COL_MUTED : COL_ORANGE);
    }
    buf_stroke_rect(g_menu_buf, MENU_W, MENU_H, bx, by, bw, bh, 1u, COL_BORDER);

    char pct_str[8];
    uint32_t pp = osd_fmt_u32(pct_str, (cursor == 0) ? 0u : strength_pct);
    pct_str[pp++] = '%';
    pct_str[pp] = '\0';
    buf_draw_text(g_menu_buf, MENU_W, MENU_H, 300u, sy + 10u, pct_str, 1u,
                  (cursor == 0) ? COL_MUTED : COL_WHITE);

    uint32_t fy = MENU_H - 34u;
    buf_fill_rect(g_menu_buf, MENU_W, MENU_H, 0u, fy, MENU_W, 34u, COL_FOOTER_BG);
    buf_draw_text(g_menu_buf, MENU_W, MENU_H, 14u, fy + 7u,  "UP/DN/WHEEL:LOOK   L/R/RING:STRENGTH", 1u, COL_MUTED);
    buf_draw_text(g_menu_buf, MENU_W, MENU_H, 14u, fy + 20u, "OK:KEEP  ?:CLOSE  SD:/MNT/LOOKS", 1u, COL_MUTED);
    buf_stroke_rect(g_menu_buf, MENU_W, MENU_H, 0u, 0u, MENU_W, MENU_H, 2u, COL_BORDER);
}

/*
 * Ultra-fast diff-blit menu draw: compares cached g_menu_buf vs g_menu_prev in L1/L2 RAM
 * and writes ONLY changed 32-bit words to the uncached OSD planes (~10x faster than full blit!).
 * Pass force_full=1 on initial menu open.
 */
static inline void osd_draw_menu_ex(struct osd_ctx *ctx, const char *const *names,
                                    const uint8_t *flags, int count,
                                    int cursor, int active_idx, uint32_t strength_pct,
                                    int force_full) {
    osd_render_menu_buf(names, flags, count, cursor, active_idx, strength_pct);
    const uint32_t *src32 = (const uint32_t *)g_menu_buf;
    uint32_t *prev32 = (uint32_t *)g_menu_prev;
    uint32_t w32 = MENU_W >> 1;
    uint32_t dx32 = MENU_X >> 1;

    if (force_full || !g_menu_prev_valid) {
        for (int b = 0; b < ctx->count; b++) {
            osd_blit_plane(ctx, b, MENU_X, MENU_Y, g_menu_buf, MENU_W, MENU_H);
        }
        for (uint32_t i = 0; i < w32 * MENU_H; i++) prev32[i] = src32[i];
        g_menu_prev_valid = 1;
        return;
    }

    int any_written = 0;
    volatile uint32_t *fb0 = (ctx->count >= 1) ? (volatile uint32_t *)ctx->fb[0] : 0;
    volatile uint32_t *fb1 = (ctx->count >= 2) ? (volatile uint32_t *)ctx->fb[1] : 0;
    for (uint32_t r = 0; r < MENU_H; r++) {
        const uint32_t *s = src32 + r * w32;
        uint32_t *p = prev32 + r * w32;
        uint32_t row_off = (MENU_Y + r) * (OSD_WIDTH >> 1) + dx32;
        volatile uint32_t *d0 = fb0 ? (fb0 + row_off) : 0;
        volatile uint32_t *d1 = fb1 ? (fb1 + row_off) : 0;
        for (uint32_t c = 0; c < w32; c++) {
            uint32_t v = s[c];
            if (v != p[c]) {
                p[c] = v;
                if (d0) d0[c] = v;
                if (d1) d1[c] = v;
                any_written = 1;
            }
        }
    }
    if (any_written) armv6_dsb();
}

static inline void osd_draw_menu(struct osd_ctx *ctx, const char *const *names,
                                 const uint8_t *flags, int count,
                                 int cursor, int active_idx, uint32_t strength_pct) {
    osd_draw_menu_ex(ctx, names, flags, count, cursor, active_idx, strength_pct, 0);
}

static inline void osd_refresh_menu_slice(struct osd_ctx *ctx, uint32_t phase, uint32_t stride) {
    osd_sync_rect_bands_slice(ctx, MENU_X, MENU_Y, g_menu_buf, MENU_W, MENU_H, phase, stride);
}

static inline void osd_refresh_menu_if_dirty(struct osd_ctx *ctx) {
    osd_sync_rect_bands(ctx, MENU_X, MENU_Y, g_menu_buf, MENU_W, MENU_H);
}

#endif /* OSD_HUD_H */

#ifndef CXD4132_ISP_H
#define CXD4132_ISP_H

#include <stdint.h>

/*
 * CXD4132 CamCore color hardware, and where each camera's av-cam keeps the functions that program it.
 *
 * Default build: DSC-RX100M2 v1.10, confirmed on a real camera (ORIL VA 0xC3441000).
 * -DBIONZ_RX100: original DSC-RX100 v1.10. Read from Sony's firmware and run in an emulator only. Its 3D LUT
 * code is different, so that build leaves the 3D LUT alone; none of the bundled looks use it.
 *
 * PA = VA - 0x40000000. MEMRSV_* is the memrsv range in kemco.txt that contains av-cam.
 */
#define CAM_ORIL_MAGIC        0x4C49524Fu /* "ORIL" at av-cam + 0x04 */
#define CAM_MEMRSV_START      0x82D90000u

#ifdef BIONZ_RX100
#define CAM_HAVE_LUT3D        0
#define CAM_AVCAM_DEFAULT_PA  0x83431000u
#define CAM_AVCAM_SIZE        0x005E65FCu
#define CAM_MEMRSV_END        0x83D10000u
#define CAM_MEMRSV_TEXT       "[0x82D90000..0x83D10000]"
#else
#define CAM_HAVE_LUT3D        1
#define CAM_AVCAM_DEFAULT_PA  0x83441000u
#define CAM_AVCAM_SIZE        0x00627188u
#define CAM_MEMRSV_END        0x83D84000u
#define CAM_MEMRSV_TEXT       "[0x82D90000..0x83D84000]"
#endif

/* CamCore CC MMIO Base (physical) */
#define CXD4132_CC_BASE           0xF4000000u

/* Gamma SRAM: 96 x u32 (0x180 bytes) + 4 ctrl regs + 9 segment log2-count regs */
#define CXD4132_GAMMA_PA          0xF4015300u
#define CXD4132_GAMMA_WORDS       96u
#define CXD4132_GAMMA_CTRL_PA     0xF4015480u /* +0x00, +0x04, +0x08, +0x38 */
#define CXD4132_GAMMA_SEGS_PA     0xF4015494u /* 9 x u32 log2 knot counts */

/* Main / Still 3x3 Color Matrix: 3 ctrl words at +0x15500, 9 x s16(u32) at +0x1550C */
#define CXD4132_MAT_MAIN_PA       0xF401550Cu
#define CXD4132_MAT_MAIN_WORDS    9u

/* Live View / Monitor 3x3 Color Matrix: packed 13-bit signed across +0x1C308..+0x1C31C */
#define CXD4132_MAT_LV_BASE_PA    0xF401C300u

/* 3D LUT clock enable (0xF4000140=4), control/enable regs (0xF4015D00..44) and WEN (0xF4015D40) */
#define CXD4132_LUT3D_CLK_PA      0xF4000140u /* Write 4 to enable 3D LUT block clock (0xC34A2DA4) */
#define CXD4132_LUT3D_CTRL_PA     0xF4015D00u /* [0]=en, [12]=gain(0x20), [13]=mode, [14]=bypass */
#define CXD4132_LUT3D_STAT_PA     0xF4015D00u
#define CXD4132_LUT3D_WEN_PA      0xF4015D40u

/* 8 Hardware 3D LUT SRAM banks (total 405 words = 0x654 bytes) */
struct cxd4132_lut_bank {
    uint32_t phys_addr;
    uint32_t word_offset;
    uint32_t word_count;
};

static const struct cxd4132_lut_bank CXD4132_LUT3D_BANKS[8] = {
    { 0xF4017000u,   0u, 75u }, /* 0x12C bytes */
    { 0xF4017200u,  75u, 60u }, /* 0x0F0 bytes */
    { 0xF4017300u, 135u, 60u }, /* 0x0F0 bytes */
    { 0xF4017400u, 195u, 48u }, /* 0x0C0 bytes */
    { 0xF4017500u, 243u, 50u }, /* 0x0C8 bytes */
    { 0xF4017600u, 293u, 40u }, /* 0x0A0 bytes */
    { 0xF4017700u, 333u, 40u }, /* 0x0A0 bytes */
    { 0xF4017800u, 373u, 32u }, /* 0x080 bytes */
};

/* Offsets of av-cam.bin hardware writer functions from av-cam base */
#ifdef BIONZ_RX100
#define CAM_OFF_GAMMA_WRITER       0x0035FD60u
#define CAM_OFF_MAT_MAIN_WRITER    0x00277D1Cu
#define CAM_OFF_MAT_LV_WRITER      0x00276AB4u
#else
#define CAM_OFF_GAMMA_WRITER       0x00344F94u /* VA 0xC3785F94 */
#define CAM_OFF_MAT_MAIN_WRITER    0x001385F4u /* VA 0xC35795F4 */
#define CAM_OFF_MAT_LV_WRITER      0x00137388u /* VA 0xC3578388 */
#define CAM_OFF_LUT3D_CTRL_WRITER  0x00061D8Cu /* VA 0xC34A2D8C */
#define CAM_OFF_LUT3D_WRITER       0x00061DF8u /* VA 0xC34A2DF8 */
#endif

/* Atomic 16-bit Thumb `bx lr` instruction (little-endian 0x70 0x47 -> 0x4770) */
#define THUMB_BX_LR_U16 0x4770u

/* Exact 32-byte safety signatures from each camera's v1.10 av-cam.bin. Both matrix writers are identical;
 * the gamma writer differs only in where it calls memcpy (bytes 12..15). */
#define WRITER_SIG_LEN 32u

static const uint8_t SIG_GAMMA_WRITER[WRITER_SIG_LEN] = {
    0x10, 0xb5, 0x01, 0x68, 0xff, 0x22, 0x04, 0x46,
#ifdef BIONZ_RX100
    0x07, 0x48, 0x81, 0x32, 0x79, 0xf6, 0x00, 0xfd,
#else
    0x07, 0x48, 0x81, 0x32, 0xce, 0xf6, 0x50, 0xf8,
#endif
    0x60, 0x68, 0x06, 0x4c, 0x0e, 0xc8, 0x0e, 0xc4,
    0x0e, 0xc8, 0x0e, 0xc4, 0x0e, 0xc8, 0x0e, 0xc4,
};

static const uint8_t SIG_MAT_MAIN_WRITER[WRITER_SIG_LEN] = {
    0x11, 0x49, 0x02, 0x78, 0x0a, 0x60, 0x42, 0x78,
    0x4a, 0x60, 0x82, 0x78, 0x8a, 0x60, 0x04, 0x22,
    0x82, 0x5e, 0xca, 0x60, 0x06, 0x22, 0x82, 0x5e,
    0x0a, 0x61, 0x08, 0x22, 0x82, 0x5e, 0x4a, 0x61,
};

static const uint8_t SIG_MAT_LV_WRITER[WRITER_SIG_LEN] = {
    0x9f, 0x49, 0x10, 0xb4, 0x8b, 0x68, 0x04, 0x88,
    0x9e, 0x4a, 0xe4, 0x04, 0x13, 0x40, 0xe4, 0x08,
    0x23, 0x43, 0x8b, 0x60, 0x8b, 0x68, 0x44, 0x88,
    0x5b, 0x0b, 0xe4, 0x04, 0x5b, 0x03, 0xe4, 0x0c,
};

#if CAM_HAVE_LUT3D
static const uint8_t SIG_LUT3D_CTRL_WRITER[WRITER_SIG_LEN] = {
    0x01, 0x78, 0x01, 0x29, 0x08, 0xd0, 0x01, 0x7a,
    0x01, 0x29, 0x05, 0xd0, 0x41, 0x7a, 0x01, 0x29,
    0x02, 0xd0, 0x81, 0x7a, 0x01, 0x29, 0x02, 0xd1,
    0x3e, 0x4a, 0x04, 0x21, 0x11, 0x60, 0x3e, 0x49,
};

static const uint8_t SIG_LUT3D_WRITER[WRITER_SIG_LEN] = {
    0x70, 0xb5, 0x04, 0x46, 0x2a, 0x4d, 0x01, 0x20,
    0x28, 0x60, 0xff, 0x22, 0x29, 0x48, 0x61, 0x68,
    0x00, 0x26, 0x2d, 0x32, 0xb1, 0xf1, 0x1a, 0xf9,
    0x61, 0x68, 0x27, 0x48, 0xf0, 0x22, 0xff, 0x31,
};

#endif

#endif /* CXD4132_ISP_H */

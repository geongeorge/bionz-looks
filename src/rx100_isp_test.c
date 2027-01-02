/*
 * rx100_isp_test — Standalone, zero-libc ARMv6 RAM-only ISP probe & tester
 * for Sony DSC-RX100M2 (v1.10), or DSC-RX100 (v1.10) with -DBIONZ_RX100, over pmca-console serviceshell.
 *
 * Usage:
 *   rx100_isp_test probe-ddr    [avcam_pa_hex]              (read-only, DDR only: safe in USB mode)
 *   rx100_isp_test probe-mmio   [avcam_pa_hex]              (read-only; saves stock snapshot)
 *   rx100_isp_test apply        <file.blook> [avcam_pa_hex] (RAM-only; full readback check)
 *   rx100_isp_test restore      [avcam_pa_hex]              (un-patches writers & restores SRAM)
 *   rx100_isp_test run-detached-noop <delay_s> <duration_s> (does a detached child survive?)
 *   rx100_isp_test run-detached <file.blook> <delay_s> <duration_s> [avcam_pa_hex]
 *
 * Exit codes: 0 ok, 1 usage/environment, 2 DDR verification or .blook invalid,
 *             3 apply/restore refused, 4 applied but readback differed,
 *             5 MMIO read ok but stock snapshot rejected (not saved).
 */

#include <stdint.h>
#include "isp_engine.h"
#include "osd_hud.h"
#include "rx100_input.h"

#define STOCK_SNAP_PATH   "/tmp/rx100_stock_isp.bin"
#define STOCK_STD_PATH    "/tmp/rx100_stock_std.bin"
#define DETACHED_LOG_PATH "/tmp/rx100_detached.log"
#define WATCH_LOG_PATH    "/tmp/bionz_watch.log"
#define WATCH_PID_PATH    "/tmp/bionz_watch.pid"
#define HUD_LOG_PATH      "/tmp/bionz_hud.log"
#define LAST_LOOK_PATH    "/tmp/bionz_last.txt"
#define MAX_DETACHED_S    3600u

static const char *const BLOCK_NAMES[ISP_BLK_COUNT] = {
    "gamma", "mat_main", "mat_lv",
#if CAM_HAVE_LUT3D
    "lut3d"
#endif
};

static int str_eq(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return (*a == 0 && *b == 0);
}

/* Strict: rejects empty, trailing garbage and overflow */
static int parse_uint(const char *s, uint32_t base, uint32_t *out) {
    if (base == 16u && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    if (*s == 0) return -1;
    const uint32_t limit = (base == 16u) ? 0x0FFFFFFFu : 99999999u; /* no libgcc division */
    uint32_t v = 0;
    for (; *s; s++) {
        uint32_t d;
        if (*s >= '0' && *s <= '9') d = (uint32_t)(*s - '0');
        else if (*s >= 'a' && *s <= 'f') d = (uint32_t)(*s - 'a' + 10);
        else if (*s >= 'A' && *s <= 'F') d = (uint32_t)(*s - 'A' + 10);
        else return -1;
        if (d >= base || v > limit) return -1;
        v = v * base + d;
    }
    *out = v;
    return 0;
}

static void put_words(int fd, const char *label, const uint32_t *w, uint32_t n) {
    tiny_puts_fd(fd, label);
    for (uint32_t i = 0; i < n; i++) {
        tiny_puts_fd(fd, " ");
        tiny_puthex_fd(fd, w[i]);
    }
    tiny_puts_fd(fd, "\n");
}

static void put_blocks(int fd, uint32_t mask) {
    for (int i = 0; i < ISP_BLK_COUNT; i++) {
        if (mask & (1u << i)) {
            tiny_puts_fd(fd, " ");
            tiny_puts_fd(fd, BLOCK_NAMES[i]);
        }
    }
}

/* "<what>: rc=0 (ok)" / "<what>: rc=-12 (...)" */
static void put_result(int fd, const char *what, int rc) {
    tiny_puts_fd(fd, what);
    tiny_puts_fd(fd, ": rc=");
    if (rc < 0) tiny_puts_fd(fd, "-");
    tiny_putdec_fd(fd, (uint32_t)(rc < 0 ? -rc : rc));
    tiny_puts_fd(fd, " (");
    tiny_puts_fd(fd, isp_strerror(rc));
    tiny_puts_fd(fd, ")\n");
}

static void put_readback(int fd, const struct isp_readback *rb) {
    tiny_puts_fd(fd, "  readback mismatch in:");
    put_blocks(fd, rb->bad_blocks);
    tiny_puts_fd(fd, "; words=");
    tiny_putdec_fd(fd, rb->bad_words);
    tiny_puts_fd(fd, "; first: ");
    tiny_puts_fd(fd, BLOCK_NAMES[rb->first_block]);
    tiny_puts_fd(fd, "[");
    tiny_putdec_fd(fd, rb->first_index);
    tiny_puts_fd(fd, "] want ");
    tiny_puthex_fd(fd, rb->first_want);
    tiny_puts_fd(fd, " got ");
    tiny_puthex_fd(fd, rb->first_got);
    tiny_puts_fd(fd, "\n");
}

/* RAM-only verification. Never maps 0xF4xxxxxx. Returns exit code; states valid if 0. */
static int do_probe_ddr(int out, uint32_t avcam_pa, int states[ISP_BLK_COUNT]) {
    static const char *const names[ISP_BLK_COUNT] = {
        "gamma_writer", "mat_main_writer", "mat_lv_writer",
#if CAM_HAVE_LUT3D
        "lut3d_writer"
#endif
    };
    tiny_puts_fd(out, "[rx100_isp_test] DDR PROBE (read-only, no MMIO) avcam_pa=");
    tiny_puthex_fd(out, avcam_pa);
    tiny_puts_fd(out, "\n");
    if (!avcam_pa_in_bounds(avcam_pa)) {
        tiny_puts_fd(out, "ERROR: avcam_pa must be 4KB-aligned with the image inside memrsv "
                          CAM_MEMRSV_TEXT "\n");
        return 2;
    }
    int fd = (int)sys_open("/dev/mem", SYS_O_RDONLY | SYS_O_SYNC, 0);
    if (fd < 0) {
        tiny_puts_fd(out, "ERROR: failed to open /dev/mem (need root)\n");
        return 1;
    }
    int oril_rc = isp_verify_oril(fd, avcam_pa);
    tiny_puts_fd(out, "  ORIL header @ +0x04: ");
    tiny_puts_fd(out, (oril_rc == 0) ? "OK (ORIL)\n" : (oril_rc == -2) ? "MMAP FAILED\n" : "MISMATCH\n");
    int ok = isp_verify_all_writers(fd, avcam_pa, states);
    sys_close(fd);
    for (int i = 0; i < ISP_BLK_COUNT; i++) {
        tiny_puts_fd(out, "  ");
        tiny_puts_fd(out, names[i]);
        tiny_puts_fd(out, states[i] == 0   ? ": OK (stock v1.10 32B sig)\n"
                        : states[i] == 1   ? ": OK (patched bx lr)\n"
                        : states[i] == -10 ? ": MMAP FAILED\n"
                        : states[i] == -20 ? ": SKIPPED (no ORIL)\n"
                                           : ": MISMATCH\n");
    }
    tiny_puts_fd(out, ok == 0 ? "DDR OK\n" : "ERROR: DDR verification failed; do not touch the ISP\n");
    return ok == 0 ? 0 : 2;
}

static int do_probe_mmio(uint32_t avcam_pa) {
    int states[ISP_BLK_COUNT];
    int rc = do_probe_ddr(1, avcam_pa, states);
    if (rc != 0) return rc;

    int fd = (int)sys_open("/dev/mem", SYS_O_RDONLY | SYS_O_SYNC, 0);
    if (fd < 0) {
        tiny_puts_fd(2, "ERROR: failed to open /dev/mem (need root)\n");
        return 1;
    }
    /* Printed first: if the ISP is clock-gated the next access may kill us with SIGBUS */
    tiny_puts_fd(1, "[rx100_isp_test] MMIO PROBE (read-only); dying here = ISP clock-gated\n");
    struct isp_snapshot snap, scratch;
    int settled = isp_read_settled(fd, &snap, &scratch);
    if (settled == ISP_ERR_MAP_MMIO) {
        sys_close(fd);
        put_result(2, "ERROR: MMIO read", settled);
        return 1;
    }

    put_words(1, "  GammaSegs[0..8] @ 0xF4015494:", snap.gamma_segs, BLOOK_GAMMA_SEG_COUNT);
    static const uint8_t gidx[10] = {0, 4, 8, 16, 32, 48, 64, 80, 88, 95};
    uint32_t smp[10];
    for (int i = 0; i < 10; i++) smp[i] = snap.gamma[gidx[i]];
    put_words(1, "  Gamma samples (0,4,8,16,32,48,64,80,88,95):", smp, 10);

    struct devmem_region r;
    if (devmem_open_region(fd, CXD4132_GAMMA_CTRL_PA, 0x40u, 0, &r) == 0) {
        const volatile uint32_t *c = (const volatile uint32_t *)r.ptr;
        smp[0] = c[0]; smp[1] = c[1]; smp[2] = c[2]; smp[3] = c[14];
        put_words(1, "  GammaCtrl (0xF4015480 +0,+4,+8,+38):", smp, 4);
        devmem_close_region(&r);
    }
    put_words(1, "  MainMatrix[0..8] @ 0xF401550C:", (const uint32_t *)snap.matrix_main, 9);
    put_words(1, "  LVMatrixRaw[0..5] @ 0xF401C308:", snap.matrix_lv_raw, 6);
#if CAM_HAVE_LUT3D
    if (devmem_open_region(fd, CXD4132_LUT3D_STAT_PA, 0x44u, 0, &r) == 0) {
        const volatile uint32_t *ls = (const volatile uint32_t *)r.ptr;
        smp[0] = ls[0]; smp[1] = ls[10]; smp[2] = ls[16];
        put_words(1, "  LUT3DStat (0xF4015D00,+0x28,WEN+0x40):", smp, 3);
        devmem_close_region(&r);
    }
#endif
    sys_close(fd);
#if CAM_HAVE_LUT3D
    put_words(1, "  LUT3D[0..7]:", snap.lut3d, 8);
#endif

    int stock = 1;
    for (int i = 0; i < ISP_BLK_COUNT; i++) if (states[i] != 0) stock = 0;
    uint32_t bad = isp_snapshot_implausible(&snap);
    if (bad & (1u << ISP_BLK_LV)) {
        tiny_puts_fd(1, "  NOTE: live-view matrix idle/implausible (expected outside mode 9)\n");
    }
    if (settled != ISP_OK || !isp_snapshot_usable(&snap) || !stock) {
        tiny_puts_fd(1, "SNAPSHOT NOT SAVED:");
        if (settled != ISP_OK) tiny_puts_fd(1, " registers still changing;");
        if (!stock) tiny_puts_fd(1, " a writer is patched (run restore);");
        if (bad & ISP_REQUIRED_BLOCKS) {
            tiny_puts_fd(1, " implausible (idle ISP?):");
            put_blocks(1, bad & ISP_REQUIRED_BLOCKS);
        }
        tiny_puts_fd(1, "\n");
        return 5;
    }
    if (save_snapshot_file(STOCK_SNAP_PATH, &snap) != 0) {
        tiny_puts_fd(2, "ERROR: could not write " STOCK_SNAP_PATH "\n");
        return 1;
    }
    tiny_puts_fd(1, "  Saved stock ISP snapshot -> " STOCK_SNAP_PATH "\n");
    return 0;
}

/*
 * Fresh stock snapshot -> persist it -> apply. The snapshot file is written before the first
 * register write so `restore` keeps working even if this process dies half way.
 */
static int apply_look(int out, uint32_t pa, const struct blook_v2 *blk,
                      struct isp_snapshot *snap, struct isp_readback *rb) {
    struct isp_snapshot scratch;
    if (load_snapshot_file(STOCK_SNAP_PATH, snap) != 0) { snap->magic = 0; snap->valid = 0; }
    tiny_puts_fd(out, "  taking stock snapshot (touches MMIO)...\n");
    int rc = isp_take_stock_snapshot(pa, snap, &scratch, 0u);
    put_result(out, "  stock snapshot", rc);
    if (rc != ISP_OK) return 3;
    if (save_snapshot_file(STOCK_SNAP_PATH, snap) != 0) {
        tiny_puts_fd(out, "ERROR: could not write " STOCK_SNAP_PATH "; nothing applied\n");
        return 3;
    }
    rc = isp_apply_blook(pa, blk, snap, rb);
    put_result(out, "  apply", rc);
    if (rc != ISP_OK) return 3;
    if (rb->bad_words != 0u) {
        put_readback(out, rb);
        tiny_puts_fd(out, "WARN: applied, but MMIO readback differed (another writer may be active)\n");
        return 4;
    }
    tiny_puts_fd(out, "OK (all words read back; RAM-only)\n");
    return 0;
}

static int load_look(const char *path, struct blook_v2 *blk) {
    if (load_blook_file(path, blk) != 0) {
        tiny_puts_fd(2, "ERROR: missing or invalid .blook v2 file\n");
        return 2;
    }
    return 0;
}

static int do_apply(const char *path, uint32_t pa) {
    struct blook_v2 blk;
    if (load_look(path, &blk) != 0) return 2;
    tiny_puts_fd(1, "[rx100_isp_test] Applying look: ");
    tiny_puts_fd(1, blk.name);
    tiny_puts_fd(1, "\n");
    struct isp_snapshot snap;
    struct isp_readback rb;
    return apply_look(1, pa, &blk, &snap, &rb);
}

static int load_best_stock_snap(struct isp_snapshot *snap) {
    if (load_snapshot_file(STOCK_STD_PATH, snap) == 0) return 0;
    if (load_snapshot_file(STOCK_SNAP_PATH, snap) == 0) return 0;
    snap->magic = 0;
    snap->valid = 0;
    return -1;
}

static int do_restore(uint32_t pa) {
    struct isp_snapshot snap;
    const struct isp_snapshot *sp = (load_best_stock_snap(&snap) == 0) ? &snap : 0;
    int rc = isp_restore_stock(pa, sp);
    if (rc != ISP_OK) {
        put_result(2, "ERROR: restore", rc);
        return 3;
    }
    tiny_puts_fd(1, sp ? "Restored stock writers + stock ISP SRAM for the blocks that were patched.\n"
                       : "Restored stock writers (no snapshot file found; switch Creative Style to refresh SRAM).\n");
    return 0;
}

/* Every line is its own O_APPEND write, so the log shows the last step reached if we are killed */
static int open_log(void) {
    return (int)sys_open(DETACHED_LOG_PATH, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND, 0644);
}

static void log_ticks(int log, uint32_t secs, const char *what) {
    for (uint32_t t = 1; t <= secs; t++) {
        sys_sleep_ms(1000u);
        tiny_puts_fd(log, what);
        tiny_puts_fd(log, " ");
        tiny_putdec_fd(log, t);
        tiny_puts_fd(log, "/");
        tiny_putdec_fd(log, secs);
        tiny_puts_fd(log, "\n");
    }
}

/*
 * fork + setsid. In the parent: prints the child PID and returns -1 with *exit_code set.
 * In the child: returns the log fd; stdio is closed so the USB shell is not held open.
 */
static int detach(const char *title, int *exit_code) {
    int log = (int)sys_open(DETACHED_LOG_PATH, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, 0644);
    if (log < 0) {
        tiny_puts_fd(2, "ERROR: cannot create " DETACHED_LOG_PATH "\n");
        *exit_code = 1;
        return -1;
    }
    sys_close(log);

    long pid = sys_fork();
    if (pid < 0) {
        tiny_puts_fd(2, "ERROR: fork failed\n");
        *exit_code = 1;
        return -1;
    }
    if (pid > 0) {
        tiny_puts_fd(1, "Detached child PID ");
        tiny_putdec_fd(1, (uint32_t)pid);
        tiny_puts_fd(1, "; log: " DETACHED_LOG_PATH "\n");
        *exit_code = 0;
        return -1;
    }
    long sid = sys_setsid();
    log = open_log();
    if (log < 0) sys_exit_group(1);
    sys_close(0);
    sys_close(1);
    sys_close(2);
    tiny_puts_fd(log, title);
    tiny_puts_fd(log, " start pid=");
    tiny_putdec_fd(log, (uint32_t)sys_getpid());
    tiny_puts_fd(log, sid < 0 ? " setsid=FAILED\n" : " setsid=ok\n");
    return log;
}

static int do_detached_noop(uint32_t delay, uint32_t duration) {
    int code = 0;
    int log = detach("run-detached-noop", &code);
    if (log < 0) return code;
    log_ticks(log, delay, "delay");
    log_ticks(log, duration, "tick");
    tiny_puts_fd(log, "clean exit\n");
    sys_close(log);
    return 0;
}

static int do_detached(const char *path, uint32_t delay, uint32_t duration, uint32_t pa) {
    /* Everything that can fail without the ISP fails here, while the user is still connected */
    struct blook_v2 blk;
    int states[ISP_BLK_COUNT];
    int code = load_look(path, &blk);
    if (code != 0) return code;
    code = do_probe_ddr(1, pa, states);
    if (code != 0) return code;

    int log = detach("run-detached", &code);
    if (log < 0) return code;
    tiny_puts_fd(log, "look: ");
    tiny_puts_fd(log, blk.name);
    tiny_puts_fd(log, "\n");
    log_ticks(log, delay, "delay");

    code = do_probe_ddr(log, pa, states);
    if (code == 0) {
        struct isp_snapshot snap;
        struct isp_readback rb;
        code = apply_look(log, pa, &blk, &snap, &rb);
        if (code == 0 || code == 4) {
            log_ticks(log, duration, "hold");
            int rc = ISP_ERR_PATCH;
            for (int attempt = 0; attempt < 3 && rc != ISP_OK; attempt++) {
                if (attempt) sys_sleep_ms(200u);
                rc = isp_restore_stock(pa, &snap);
                put_result(log, "  auto-restore", rc);
            }
            if (rc != ISP_OK) code = 3;
        }
        (void)do_probe_ddr(log, pa, states); /* records that all writers are stock again */
    }
    tiny_puts_fd(log, "exit code ");
    tiny_putdec_fd(log, (uint32_t)code);
    tiny_puts_fd(log, "\n");
    sys_close(log);
    return code;
}

/*
 * Map Sony Backup ID 0x01070175 (COLOR_MODE_TYPE) raw byte to WrapperCreativeStyle slot 1..13.
 * Verified against wrapperCreativeStyle.so (getCreativeStyle @ 0x11bc..0x123a) and live RX100M2.
 */
static int color_mode_to_slot(int raw) {
    switch (raw) {
    case 0x01: return 1;  /* Standard (stock Sony) */
    case 0x02: return 2;  /* Vivid */
    case 0x03: return 3;  /* Neutral */
    case 0x07: return 4;  /* Clear */
    case 0x08: return 5;  /* Deep */
    case 0x09: return 6;  /* Light */
    case 0x04: return 7;  /* Portrait */
    case 0x05: return 8;  /* Landscape */
    case 0x0a: return 9;  /* Sunset */
    case 0x0b: return 10; /* Night Scene */
    case 0x0c: return 11; /* Autumn Leaves */
    case 0x06: return 12; /* Black & White */
    case 0x0e: return 13; /* Sepia */
    default:   return -1;
    }
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Invoke `/usr/bin/bk.elf r 01070175` via pipe+fork+execve and parse the hex byte after "data:". */
static int read_creative_style_raw(int close_extra_fd) {
    int pfd[2];
    if (sys_pipe(pfd) != 0) return -1;
    long pid = sys_fork();
    if (pid < 0) {
        sys_close(pfd[0]);
        sys_close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        if (close_extra_fd >= 0 && close_extra_fd != pfd[1]) sys_close(close_extra_fd);
        if (pfd[0] != 1 && pfd[0] != 2) sys_close(pfd[0]);
        if (pfd[1] != 1) (void)sys_dup2(pfd[1], 1);
        if (pfd[1] != 2) (void)sys_dup2(pfd[1], 2);
        if (pfd[1] != 1 && pfd[1] != 2) sys_close(pfd[1]);
        char *argv[] = { (char *)"/usr/bin/bk.elf", (char *)"r", (char *)"01070175", 0 };
        char *envp[] = {
            (char *)"PATH=/bin:/usr/bin:/sbin:/usr/sbin",
            (char *)"LD_LIBRARY_PATH=/lib:/usr/lib",
            0
        };
        (void)sys_execve("/usr/bin/bk.elf", argv, envp);
        sys_exit_group(127);
    }
    sys_close(pfd[1]);
    char buf[128];
    uint32_t got = 0;
    while (got + 1u < sizeof(buf)) {
        long n = sys_read(pfd[0], buf + got, (uint32_t)(sizeof(buf) - 1u - got));
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    buf[got] = '\0';
    sys_close(pfd[0]);
    int status = 0;
    (void)sys_wait4((int)pid, &status, 0, 0);

    /* Find "data:" then two hex digits */
    for (uint32_t i = 0; i + 5u < got; i++) {
        if (buf[i] == 'd' && buf[i + 1] == 'a' && buf[i + 2] == 't' &&
            buf[i + 3] == 'a' && buf[i + 4] == ':') {
            uint32_t j = i + 5u;
            while (j < got && (buf[j] == ' ' || buf[j] == '\r' || buf[j] == '\n' || buf[j] == '\t')) j++;
            if (j + 1u < got) {
                int hi = hex_nibble(buf[j]);
                int lo = hex_nibble(buf[j + 1u]);
                if (hi >= 0 && lo >= 0) return (hi << 4) | lo;
            }
            break;
        }
    }
    return -1;
}

static void format_slot_path(const char *dir, int slot, char out[64]) {
    int i = 0;
    while (dir[i] && i < 40) { out[i] = dir[i]; i++; }
    const char *mid = "/slot_";
    for (int k = 0; mid[k]; k++) out[i++] = mid[k];
    out[i++] = (char)('0' + (slot / 10));
    out[i++] = (char)('0' + (slot % 10));
    const char *suf = ".blook";
    for (int k = 0; suf[k]; k++) out[i++] = suf[k];
    out[i] = '\0';
}

/* Prefer SD card (/mnt/LOOKS) over internal fallback (/tmp/LOOKS) */
static int load_slot_blook(int slot, struct blook_v2 *blk, const char **out_dir) {
    char path[64];
    format_slot_path("/mnt/LOOKS", slot, path);
    if (load_blook_file(path, blk) == 0) { *out_dir = "/mnt"; return 0; }
    format_slot_path("/tmp/LOOKS", slot, path);
    if (load_blook_file(path, blk) == 0) { *out_dir = "/tmp"; return 0; }
    return -1;
}

/* Read two live sentinel words (gamma[0] and main_matrix[0]) to detect wake/playback SRAM reset */
static int read_isp_sentinels(uint32_t *out_g0, uint32_t *out_m0) {
    int fd = (int)sys_open("/dev/mem", SYS_O_RDONLY | SYS_O_SYNC, 0);
    if (fd < 0) return -1;
    struct devmem_region rg, rm;
    int ok = 0;
    if (devmem_open_region(fd, CXD4132_GAMMA_PA, 4u, 0, &rg) == 0) {
        if (devmem_open_region(fd, CXD4132_MAT_MAIN_PA, 4u, 0, &rm) == 0) {
            *out_g0 = (*(const volatile uint32_t *)rg.ptr) & 0x3FFu;
            *out_m0 = (*(const volatile uint32_t *)rm.ptr) & 0x1FFFu;
            ok = 1;
            devmem_close_region(&rm);
        }
        devmem_close_region(&rg);
    }
    sys_close(fd);
    return ok ? 0 : -1;
}

/* True only if /proc/<pid> is one of our own daemons ("...rx100_isp_test" "hud..."/"watch"). */
static int is_our_daemon(uint32_t pid) {
    char path[32], cl[96];
    char num[12];
    int n = 0, k = 0;
    const char *pre = "/proc/", *post = "/cmdline";
    uint32_t v = pid;
    do { num[n++] = (char)('0' + v % 10u); v /= 10u; } while (v != 0u);
    while (pre[k]) { path[k] = pre[k]; k++; }
    while (n > 0) path[k++] = num[--n];
    for (int i = 0; post[i]; i++) path[k++] = post[i];
    path[k] = '\0';
    int fd = (int)sys_open(path, SYS_O_RDONLY, 0);
    if (fd < 0) return 0;
    long len = sys_read(fd, cl, sizeof(cl) - 1u);
    sys_close(fd);
    if (len <= 0) return 0; /* exited or zombie */
    cl[len] = '\0';
    long e = 0;
    while (e < len && cl[e]) e++;
    static const char name[] = "rx100_isp_test";
    long nl = (long)sizeof(name) - 1;
    if (e < nl || e + 1 >= len) return 0;
    for (long i = 0; i < nl; i++) if (cl[e - nl + i] != name[i]) return 0;
    if (e > nl && cl[e - nl - 1] != '/') return 0;
    const char *arg = cl + e + 1;
    return str_eq(arg, "hud") || str_eq(arg, "hud-boot") || str_eq(arg, "watch");
}

static void kill_existing_watch(void) {
    int fd = (int)sys_open(WATCH_PID_PATH, SYS_O_RDONLY, 0);
    if (fd < 0) return;
    char buf[24];
    long n = sys_read(fd, buf, sizeof(buf) - 1u);
    sys_close(fd);
    if (n <= 0) return;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) buf[--n] = '\0';
    uint32_t pid = 0;
    /* The PID file is on NAND and outlives a reboot: the number may now belong to Sony's code */
    if (parse_uint(buf, 10u, &pid) == 0 && pid > 1u && pid != (uint32_t)sys_getpid() && is_our_daemon(pid)) {
        (void)sys_kill((int)pid, 15);
        for (int i = 0; i < 20 && is_our_daemon(pid); i++) sys_sleep_ms(50u);
    }
}

static void write_watch_pid(uint32_t pid) {
    int fd = (int)sys_open(WATCH_PID_PATH, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, 0644);
    if (fd < 0) return;
    tiny_putdec_fd(fd, pid);
    tiny_puts_fd(fd, "\n");
    sys_close(fd);
}

static int do_stop(uint32_t pa) {
    kill_existing_watch();
    write_watch_pid(0u);
    /* Ensure no key inhibit flags stay set if stopping hud */
    struct rx100_input_ctx inp;
    if (rx100_input_open(&inp) == 0) {
        rx100_input_release_all(&inp);
        struct osd_ctx osd;
        if (osd_open(&osd, inp.fb_pa[0], inp.fb_pa[1]) == 0) {
            if ((osd.fb[0][240u * OSD_WIDTH + 120u] & 0xFu) == 0u) {
                osd_clear_menu(&osd);
                osd_clear_pill(&osd);
            }
            osd_close(&osd);
        }
        rx100_input_close(&inp);
    }
    return do_restore(pa);
}

/* Dynamic Film Picker catalog: 0=Stock, 1..12=curated slots, 13..47=extra SD/tmp .blook files */
#define MAX_HUD_LOOKS     48
#define BUILTIN_LOOK_CNT  13

static const uint8_t BUILTIN_SLOTS[BUILTIN_LOOK_CNT] = {
    0, 8, 9, 7, 6, 2, 4, 5, 10, 11, 3, 12, 13
};
static const char *const BUILTIN_NAMES[BUILTIN_LOOK_CNT] = {
    "STOCK SONY",
    "CLASSIC CHROME",
    "CLASSIC CUBAN NEG",
    "KODAK PORTRA 400",
    "KODAK GOLD 200",
    "FUJI VELVIA 50",
    "FUJI PRO 400H",
    "CINESTILL 800T",
    "FUJI ETERNA",
    "KODACHROME 64",
    "FUJI PROVIA 100F",
    "FUJI ACROS 100 BW",
    "ILFORD HP5 WARM"
};

struct look_catalog {
    int count;
    int sd_loaded;
    char names[MAX_HUD_LOOKS][32];
    char paths[MAX_HUD_LOOKS][80];
    const char *name_ptrs[MAX_HUD_LOOKS];
    uint8_t flags[MAX_HUD_LOOKS]; /* bit0 = SD (/mnt), bit1 = has 3D LUT */
    uint8_t blook_valid[MAX_HUD_LOOKS];
    struct blook_v2 blooks[MAX_HUD_LOOKS];
};

static struct look_catalog g_cat;
static struct isp_snapshot g_live_stock;
static int g_live_stock_valid = 0;
static int g_stock_saved_nand = 0;

static inline char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int has_blook_ext(const char *s) {
    uint32_t n = tiny_strlen(s);
    if (n < 7u) return 0;
    const char *ext = ".blook";
    for (uint32_t i = 0; i < 6u; i++) {
        if (ascii_lower(s[n - 6u + i]) != ext[i]) return 0;
    }
    return 1;
}

static int is_builtin_slot_filename(const char *s) {
    /* Match "slot_02.blook" .. "slot_13.blook" case-insensitively */
    if (tiny_strlen(s) != 13u) return 0;
    if (ascii_lower(s[0]) != 's' || ascii_lower(s[1]) != 'l' ||
        ascii_lower(s[2]) != 'o' || ascii_lower(s[3]) != 't' || s[4] != '_') return 0;
    if (s[5] < '0' || s[5] > '9' || s[6] < '0' || s[6] > '9') return 0;
    int num = (s[5] - '0') * 10 + (s[6] - '0');
    return (num >= 2 && num <= 13) ? 1 : 0;
}

static void copy_str_lim(char *dst, const char *src, uint32_t max_len) {
    uint32_t i = 0;
    for (; src[i] && i + 1u < max_len; i++) dst[i] = src[i];
    dst[i] = '\0';
}

static void join_dir_file(char *dst, uint32_t max_len, const char *dir, const char *file) {
    uint32_t i = 0;
    for (; dir[i] && i + 2u < max_len; i++) dst[i] = dir[i];
    if (i + 1u < max_len) dst[i++] = '/';
    for (uint32_t j = 0; file[j] && i + 1u < max_len; j++) dst[i++] = file[j];
    dst[i] = '\0';
}

static int catalog_has_name(const struct look_catalog *cat, const char *name) {
    for (int i = 0; i < cat->count; i++) {
        const char *a = cat->names[i];
        const char *b = name;
        int eq = 1;
        while (*a && *b) {
            if (ascii_lower(*a++) != ascii_lower(*b++)) { eq = 0; break; }
        }
        if (eq && *a == '\0' && *b == '\0') return 1;
    }
    return 0;
}

static void scan_extra_looks_dir(struct look_catalog *cat, const char *dir, int is_sd) {
    int dfd = (int)sys_open(dir, SYS_O_RDONLY | SYS_O_DIRECTORY, 0);
    if (dfd < 0) return;
    uint8_t buf[1024];
    for (;;) {
        long n = sys_getdents64(dfd, buf, sizeof(buf));
        if (n <= 0) break;
        long pos = 0;
        while (pos < n && cat->count < MAX_HUD_LOOKS) {
            const struct sys_dirent64 *de = (const struct sys_dirent64 *)(buf + pos);
            if (de->d_reclen == 0u) break;
            const char *fn = de->d_name;
            if (fn[0] != '.' && has_blook_ext(fn) && !is_builtin_slot_filename(fn)) {
                char full[80];
                join_dir_file(full, sizeof(full), dir, fn);
                int slot_idx = cat->count;
                if (load_blook_file(full, &cat->blooks[slot_idx]) == 0) {
                    const struct blook_v2 *blk = &cat->blooks[slot_idx];
                    const char *disp = blk->name[0] ? blk->name : fn;
                    if (!catalog_has_name(cat, disp)) {
                        cat->count++;
                        copy_str_lim(cat->names[slot_idx], disp, sizeof(cat->names[slot_idx]));
                        copy_str_lim(cat->paths[slot_idx], full, sizeof(cat->paths[slot_idx]));
                        cat->name_ptrs[slot_idx] = cat->names[slot_idx];
                        cat->flags[slot_idx] = (uint8_t)((is_sd ? 1u : 0u) |
                                               ((blk->flags & BLOOK_HAS_LUT3D) ? 2u : 0u));
                        cat->blook_valid[slot_idx] = 1u;
                        if (is_sd) cat->sd_loaded = 1;
                    }
                }
            }
            pos += (long)de->d_reclen;
        }
    }
    sys_close(dfd);
}

static void refresh_look_catalog(struct look_catalog *cat) {
    cat->count = 0;
    cat->sd_loaded = 0;
    /* 0: Stock Sony */
    copy_str_lim(cat->names[0], BUILTIN_NAMES[0], sizeof(cat->names[0]));
    cat->paths[0][0] = '\0';
    cat->name_ptrs[0] = cat->names[0];
    cat->flags[0] = 0u;
    cat->blook_valid[0] = 0u;
    cat->count = 1;

    /* 1..12: Curated slots cached in RAM (prefer SD /mnt/LOOKS over /tmp/LOOKS) */
    for (int i = 1; i < BUILTIN_LOOK_CNT; i++) {
        char p_sd[64], p_tmp[64];
        format_slot_path("/mnt/LOOKS", BUILTIN_SLOTS[i], p_sd);
        format_slot_path("/tmp/LOOKS", BUILTIN_SLOTS[i], p_tmp);
        int idx = cat->count++;
        if (load_blook_file(p_sd, &cat->blooks[idx]) == 0) {
            const struct blook_v2 *blk = &cat->blooks[idx];
            copy_str_lim(cat->names[idx], blk->name[0] ? blk->name : BUILTIN_NAMES[i], sizeof(cat->names[idx]));
            copy_str_lim(cat->paths[idx], p_sd, sizeof(cat->paths[idx]));
            cat->flags[idx] = (uint8_t)(1u | ((blk->flags & BLOOK_HAS_LUT3D) ? 2u : 0u));
            cat->blook_valid[idx] = 1u;
            cat->sd_loaded = 1;
        } else if (load_blook_file(p_tmp, &cat->blooks[idx]) == 0) {
            const struct blook_v2 *blk = &cat->blooks[idx];
            copy_str_lim(cat->names[idx], BUILTIN_NAMES[i], sizeof(cat->names[idx]));
            copy_str_lim(cat->paths[idx], p_tmp, sizeof(cat->paths[idx]));
            cat->flags[idx] = (uint8_t)((blk->flags & BLOOK_HAS_LUT3D) ? 2u : 0u);
            cat->blook_valid[idx] = 1u;
        } else {
            copy_str_lim(cat->names[idx], BUILTIN_NAMES[i], sizeof(cat->names[idx]));
            copy_str_lim(cat->paths[idx], p_tmp, sizeof(cat->paths[idx]));
            cat->flags[idx] = 0u;
            cat->blook_valid[idx] = 0u;
        }
        cat->name_ptrs[idx] = cat->names[idx];
    }

    /* 13..47: Any extra custom .blook / .cube-compiled looks on SD card (/mnt/LOOKS) or /tmp/LOOKS */
    scan_extra_looks_dir(cat, "/mnt/LOOKS", 1);
    scan_extra_looks_dir(cat, "/mnt/looks", 1);
    scan_extra_looks_dir(cat, "/tmp/LOOKS", 0);
}

/* True if main matrix is the boot-default identity [1024,0,0, 0,1024,0, 0,0,1024] (uncalibrated!) */
static int is_identity_main_matrix(const struct isp_snapshot *s) {
    int32_t m[9];
    for (int i = 0; i < 9; i++) {
        if (isp_decode_main((uint32_t)s->matrix_main[i], &m[i]) != 0) return 1;
    }
    return (m[1] == 0 && m[2] == 0 && m[3] == 0 && m[5] == 0 && m[6] == 0 && m[7] == 0) ? 1 : 0;
}

/*
 * ISP-reset recovery. When the camera resets the ISP, only Sony's writers can program the gamma
 * layout again, but while a look is active those writers are patched out, so the look could
 * neither be re-applied nor ever recover. Recovery un-patches them, waits for Sony's code to
 * program the ISP, then puts the look back. Tick = 40 ms.
 */
#define HEAL_POLL_TICKS   5u   /* look at the ISP every 200 ms */
#define HEAL_READY_POLLS  2u   /* same fully programmed state twice in a row */
#define HEAL_GAMMA_POLLS  10u  /* matrix still identity: wait ~2 s, then use the saved stock matrix */
#define HEAL_WAIT_FIRST   6u
#define HEAL_WAIT_MAX     100u /* 4 s: never fight a camera that keeps resetting */
#define HEAL_HELD_TICKS   250u /* look held for 10 s: forget earlier resets */
#define WATCH_TICKS       6u   /* check an active look every 240 ms */
#define WATCH_CONFIRM     3u   /* layout differs but matrix intact: confirm on consecutive ticks */

#define HEAL_REWRITES     2u   /* quick repairs of an overwritten look before backing off */
#define HEAL_PRIME_POLLS  2u   /* power-on values twice in a row: Sony will not program before a shot */
#define HEAL_PRIME_FAILS  3u   /* then stop trying this session and wait for Sony */
#define HEAL_PRIME_SHORT  50u  /* wiped again within 2 s counts as a failure too */
#define HEAL_PRIME_OFF    1000u /* rollback impossible: not again this session */
#define HEAL_MENDS        8u   /* rollback attempts, with back-off, before leaving it to Sony */
#define HEAL_LOGS         20u  /* per session: the log lives on NAND */

static struct {
    int pending, idx;   /* a look waits for the ISP to be ready */
    int dirty;          /* un-patching (or restoring stock) failed: retried until it succeeds */
    uint32_t strength, wait, backoff, ready, gamma_only, mat_sum, held, suspect, rewrites, logs, asleep, prime_fails, primed, mends;
} g_heal;
static struct isp_expect g_expect; /* look verified on the ISP, its writers patched */
static struct isp_expect g_left;   /* look last seen on the ISP when its writers were released */

static void expect_keep_left(void) {
    if (!g_expect.valid) return;
    const uint32_t *src = (const uint32_t *)&g_expect;
    volatile uint32_t *dst = (volatile uint32_t *)&g_left; /* volatile: no libc memcpy here */
    for (uint32_t i = 0; i < sizeof(g_left) / 4u; i++) dst[i] = src[i];
}

static struct isp_wake g_wake;

/* Finish rolling back a torn wake-up write. 1 = nothing (left) to do, -1 = try again later. */
static int hud_mend(int log, uint32_t pa) {
    if (!g_wake.torn) return 1;
    int rc = isp_wake_recover(pa, &g_live_stock, &g_wake);
    if (rc == ISP_OK) { g_heal.mends = 0; return 1; }
    if (rc == ISP_ERR_PATCH) { g_heal.dirty = 1; return -1; } /* un-patching always comes first */
    if (++g_heal.mends < HEAL_MENDS) return -1;
    g_heal.mends = 0;
    g_wake.torn = 0; /* the writers are free: the next shot programs everything anyway */
    tiny_puts_fd(log, "rollback gave up -> next shot repairs it\n");
    g_heal.prime_fails = HEAL_PRIME_OFF;
    return 1;
}

static int hud_apply_now(int log, uint32_t pa, const struct look_catalog *cat,
                         int idx, uint32_t strength_pct, int quiet_log,
                         int *out_custom) {
    if (idx <= 0 || idx >= cat->count || strength_pct == 0u) {
        struct isp_snapshot snap;
        const struct isp_snapshot *sp = g_live_stock_valid
            ? &g_live_stock
            : ((load_best_stock_snap(&snap) == 0) ? &snap : 0);
        expect_keep_left();
        g_expect.valid = 0;
        *out_custom = 0;
        int rc = isp_restore_stock_left(pa, sp, &g_left);
        if (rc == ISP_OK && hud_mend(log, pa) < 0) rc = ISP_ERR_VERIFY; /* `dirty` retries it */
        if (rc == ISP_OK) g_left.valid = 0;
        if (!quiet_log) {
            tiny_puts_fd(log, "apply 0 -> STOCK SONY rc=");
            if (rc < 0) tiny_puts_fd(log, "-");
            tiny_putdec_fd(log, (uint32_t)(rc < 0 ? -rc : rc));
            tiny_puts_fd(log, "\n");
        }
        return rc;
    }
    struct blook_v2 tmp_blk;
    const struct blook_v2 *blk = 0;
    if (cat->blook_valid[idx]) {
        blk = &cat->blooks[idx];
    } else if (load_blook_file(cat->paths[idx], &tmp_blk) == 0) {
        blk = &tmp_blk;
    } else {
        tiny_puts_fd(log, "missing .blook: ");
        tiny_puts_fd(log, cat->paths[idx]);
        tiny_puts_fd(log, "\n");
        return ISP_ERR_BLOOK;
    }

    int rc;
    if (g_live_stock_valid) {
        /* Ultra-fast RAM-cached swap (~3-5ms, zero NAND I/O, zero 50ms/60ms sleeps!) */
        rc = isp_fast_swap_blook_strength(pa, blk, &g_live_stock, strength_pct, &g_expect, 0);
    } else {
        /* First apply of session: capture settled live stock snapshot & reject boot-identity matrix! */
        struct isp_snapshot scratch;
        (void)load_best_stock_snap(&g_live_stock);
        rc = isp_take_stock_snapshot(pa, &g_live_stock, &scratch, 0u);
        if (rc == ISP_OK && is_identity_main_matrix(&g_live_stock)) {
            /* Cold-boot ISP hasn't loaded real Bayer color matrix yet — use saved Standard stock if valid, else retry */
            if (load_snapshot_file(STOCK_STD_PATH, &g_live_stock) == 0 && !is_identity_main_matrix(&g_live_stock)) {
                tiny_puts_fd(log, "live mat was identity -> using stock_std\n");
            } else {
                if (!g_heal.pending) tiny_puts_fd(log, "live mat still identity -> deferring apply\n");
                return ISP_ERR_IMPLAUSIBLE;
            }
        }
        /* A baseline with other knot positions must be neither blended with nor saved */
        if (rc == ISP_OK && !isp_segs_equal(g_live_stock.gamma_segs, blk->gamma_seg_counts)) rc = ISP_ERR_SEGS;
        if (rc == ISP_OK) {
            g_live_stock_valid = 1;
            if (!g_stock_saved_nand && !is_identity_main_matrix(&g_live_stock)) {
                (void)save_snapshot_file(STOCK_SNAP_PATH, &g_live_stock);
                g_stock_saved_nand = 1;
            }
            rc = isp_fast_swap_blook_strength(pa, blk, &g_live_stock, strength_pct, &g_expect, 0);
        }
    }

    if (rc == ISP_OK) {
        g_left.valid = 0;
        *out_custom = 1;
        if (!quiet_log) {
            tiny_puts_fd(log, "apply ");
            tiny_putdec_fd(log, (uint32_t)idx);
            tiny_puts_fd(log, " -> ");
            tiny_puts_fd(log, cat->names[idx]);
            tiny_puts_fd(log, " ");
            tiny_putdec_fd(log, strength_pct);
            tiny_puts_fd(log, "%\n");
        }
    } else if (!g_heal.pending) { /* once per reset: the log lives on NAND */
        tiny_puts_fd(log, "apply failed: ");
        tiny_puts_fd(log, isp_strerror(rc));
        tiny_puts_fd(log, "\n");
    }
    return rc;
}

static void hud_heal_log(int log, const char *msg) {
    if (g_heal.logs >= HEAL_LOGS) return;
    g_heal.logs++;
    tiny_puts_fd(log, msg);
}

static void hud_heal_back_off(void) {
    g_heal.backoff = (g_heal.backoff == 0u) ? HEAL_WAIT_FIRST : g_heal.backoff * 2u;
    if (g_heal.backoff > HEAL_WAIT_MAX) g_heal.backoff = HEAL_WAIT_MAX;
    g_heal.wait = g_heal.backoff;
}

/* Hand the ISP back to Sony's code and remember what to re-apply. If un-patching fails now,
 * `dirty` keeps hud_isp_tick() trying: Sony's writers must never stay blocked. */
static void hud_heal_arm(int log, uint32_t pa, int idx, uint32_t strength_pct, int *out_custom) {
    expect_keep_left();
    g_expect.valid = 0;
    *out_custom = 0;
    int rc = isp_restore_stock(pa, 0); /* snap = 0: un-patch only, SRAM is Sony's to rewrite */
    if (rc != ISP_OK && !g_heal.dirty) hud_heal_log(log, "un-patch failed -> will retry\n");
    if (!g_heal.pending) hud_heal_log(log, "isp was reset -> waiting for Sony to program it\n");
    g_heal.dirty    = (rc != ISP_OK);
    g_heal.pending  = 1;
    g_heal.idx      = idx;
    g_heal.strength = strength_pct;
    g_heal.ready    = g_heal.gamma_only = g_heal.asleep = 0;
    if (g_heal.primed && g_heal.held < HEAL_PRIME_SHORT) g_heal.prime_fails++; /* did not last */
    g_heal.primed   = 0;
    if (g_heal.held >= HEAL_PRIME_SHORT) g_heal.backoff = 0; /* it did last: a new sleep, not a fight */
    g_heal.held     = 0;
    hud_heal_back_off();
}

/*
 * After waking up the ISP holds its power-on values until the first shot, which would then miss
 * the look. Program it ourselves with the camera's own stock layout plus the look. Any doubt
 * (other values, no verified stock data) means: do nothing and keep waiting for Sony.
 */
static int hud_prime(int log, uint32_t pa, const struct look_catalog *cat, int *custom) {
    const uint32_t need = (1u << ISP_BLK_GAMMA) | (1u << ISP_BLK_MAIN);
    if (!g_live_stock_valid || !cat->blook_valid[g_heal.idx] || !g_expect.ctrl_valid ||
        (isp_blocks_from_flags(cat->blooks[g_heal.idx].flags) & need) != need) return 0;
    if (g_heal.prime_fails >= HEAL_PRIME_FAILS) return 0;
    int identity = 0, match = 0;
    uint32_t sum = 0;
    int st = isp_live_state(ISP_POWER_ON_SEGS, 0, 0, &identity, &sum, &match);
    if (st == ISP_LIVE_ERR || !match || !identity) { g_heal.asleep = 0; return 0; }
    if (++g_heal.asleep < HEAL_PRIME_POLLS) return 0;
    g_heal.asleep = 0;
    int rc = isp_fast_swap_blook_strength(pa, &cat->blooks[g_heal.idx], &g_live_stock, g_heal.strength, &g_expect, &g_wake);
    if (rc != ISP_OK) {
        g_heal.prime_fails++;
        hud_heal_log(log, "programming after wake-up failed\n");
        hud_heal_arm(log, pa, g_heal.idx, g_heal.strength, custom);
        return 1;
    }
    g_left.valid = 0;
    *custom = 1;
    g_heal.pending = 0;
    g_heal.held = g_heal.suspect = 0;
    g_heal.primed = 1;
    hud_heal_log(log, "woke up -> look restored\n");
    return 1;
}

/* Everything that may pass later. A bad look file, or an ISP that is merely busy at the first
 * apply, changed nothing and stays a plain error. */
static int hud_needs_heal(int rc) {
    return rc != ISP_OK && rc != ISP_ERR_BLOOK && rc != ISP_ERR_UNSTABLE && rc != ISP_ERR_PA;
}

/*
 * Apply the user's choice, or queue it if that is not possible yet. A queued choice returns ISP_OK
 * (it is the current choice and hud_isp_tick() will carry it out) with *out_custom = 0.
 */
static int hud_apply_index(int log, uint32_t pa, const struct look_catalog *cat,
                           int idx, uint32_t strength_pct, int quiet_log, int *out_custom) {
    if (idx > 0 && (g_heal.pending || g_heal.dirty)) { /* hud_isp_tick() is the only one that applies now */
        g_heal.pending = 1;
        g_heal.idx = idx;
        g_heal.strength = strength_pct;
        return ISP_OK;
    }
    g_heal.held = g_heal.suspect = g_heal.primed = 0;
    if (idx <= 0) {
        g_heal.pending = 0;
        g_heal.backoff = g_heal.rewrites = 0;
    }
    int rc = hud_apply_now(log, pa, cat, idx, strength_pct, quiet_log, out_custom);
    if (idx <= 0) {
        g_heal.dirty = (rc != ISP_OK);
        if (g_heal.dirty) hud_heal_back_off();
        return ISP_OK;
    }
    if (hud_needs_heal(rc)) {
        hud_heal_arm(log, pa, idx, strength_pct, out_custom);
        return ISP_OK;
    }
    return rc;
}

/* Once per 40 ms tick while the shooting screen is live: guard the active look, or bring it back. */
static void hud_isp_tick(int log, uint32_t pa, const struct look_catalog *cat, uint32_t tick,
                         int idx, uint32_t strength_pct, int *custom) {
    int identity = 0, match = 0;
    uint32_t sum = 0;

    if (g_heal.dirty) {
        if (g_heal.wait > 0u) { g_heal.wait--; return; }
        int rc = g_heal.pending ? isp_restore_stock(pa, 0)
                                : hud_apply_now(log, pa, cat, 0, 0u, 1, custom);
        if (rc != ISP_OK) { hud_heal_back_off(); return; }
        g_heal.dirty = 0;
        hud_heal_log(log, "un-patched\n");
        g_heal.ready = g_heal.gamma_only = 0;
        return;
    }

    if (!g_heal.pending) {
        if (g_heal.held < HEAL_HELD_TICKS) g_heal.held++;
        else {
            g_heal.backoff = g_heal.rewrites = 0;
            if (g_heal.prime_fails < HEAL_PRIME_OFF) g_heal.prime_fails = 0;
        }
        if (!*custom || !g_expect.valid) return;
        if (g_heal.suspect == 0u && (tick % WATCH_TICKS) != 0u) return;
        int st = isp_live_state(g_expect.segs, &g_expect, tick / WATCH_TICKS, &identity, &sum, &match);
        if (st == ISP_LIVE_ERR || match) { g_heal.suspect = 0; return; }
        if (st == ISP_LIVE_RESET && !identity && ++g_heal.suspect < WATCH_CONFIRM) return;
        if (st == ISP_LIVE_RESET || ++g_heal.rewrites > HEAL_REWRITES) {
            g_heal.suspect = 0;
            hud_heal_arm(log, pa, idx, strength_pct, custom); /* reads `held` */
            g_heal.held = 0;
            return;
        }
        (void)hud_apply_index(log, pa, cat, idx, strength_pct, 1, custom); /* same layout: rewrite */
        return;
    }

    if (g_heal.wait > 0u) { g_heal.wait--; return; }
    g_heal.wait = HEAL_POLL_TICKS - 1u;
    if (g_heal.idx >= cat->count) { g_heal.pending = 0; return; }
    if (hud_mend(log, pa) < 0) { hud_heal_back_off(); return; }
    if (hud_prime(log, pa, cat, custom)) return;
    const uint32_t *segs = cat->blook_valid[g_heal.idx] ? cat->blooks[g_heal.idx].gamma_seg_counts
                         : g_live_stock_valid ? g_live_stock.gamma_segs : 0;
    if (segs) {
        int st = isp_live_state(segs, 0, 0, &identity, &sum, &match);
        if (st == ISP_LIVE_READY) {
            g_heal.ready = (g_heal.ready > 0u && sum == g_heal.mat_sum) ? g_heal.ready + 1u : 1u;
            g_heal.mat_sum = sum;
            g_heal.gamma_only = 0;
        } else {
            g_heal.ready = 0;
            g_heal.gamma_only = (st == ISP_LIVE_GAMMA) ? g_heal.gamma_only + 1u : 0u;
        }
        if (g_heal.ready < HEAL_READY_POLLS && g_heal.gamma_only < HEAL_GAMMA_POLLS) return;
    }
    int rc = hud_apply_now(log, pa, cat, g_heal.idx, g_heal.strength, 1, custom);
    if (rc == ISP_OK) {
        g_heal.pending = 0;
        g_heal.held = g_heal.suspect = 0;
        hud_heal_log(log, "isp ready -> look restored\n");
    } else {
        hud_heal_arm(log, pa, g_heal.idx, g_heal.strength, custom);
    }
}

static void save_last_look(int idx, uint32_t strength_pct) {
    static int saved_idx = -1;
    static uint32_t saved_str = 0;
    if (idx == saved_idx && strength_pct == saved_str) return; /* NAND: write only real changes */
    char buf[32];
    uint32_t v[2] = { (uint32_t)(idx < 0 ? 0 : idx), strength_pct }, n = 0;
    for (int k = 0; k < 2; k++) {
        char d[12];
        int c = 0;
        do { d[c++] = (char)('0' + v[k] % 10u); v[k] /= 10u; } while (v[k] != 0u);
        while (c > 0) buf[n++] = d[--c];
        buf[n++] = k ? '\n' : ' ';
    }
    int fd = (int)sys_open(LAST_LOOK_PATH, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, 0644);
    if (fd < 0) return;
    int ok = (sys_write(fd, buf, n) == (long)n);
    sys_close(fd);
    if (ok) {
        saved_idx = idx;
        saved_str = strength_pct;
    }
}

static int load_last_look(int *out_idx, uint32_t *out_str) {
    int fd = (int)sys_open(LAST_LOOK_PATH, SYS_O_RDONLY, 0);
    if (fd < 0) return -1;
    char buf[32];
    long n = sys_read(fd, buf, sizeof(buf) - 1u);
    sys_close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    int i = 0;
    while (i < n && (buf[i] == ' ' || buf[i] == '\t')) i++;
    int s0 = i;
    while (i < n && buf[i] >= '0' && buf[i] <= '9') i++;
    if (i == s0) return -1;
    buf[i] = '\0';
    uint32_t idx_u = 0, str_u = 100u;
    if (parse_uint(buf + s0, 10u, &idx_u) != 0) return -1;
    if (i + 1 < n) {
        int j = i + 1;
        while (j < n && (buf[j] == ' ' || buf[j] == '\t')) j++;
        int s1 = j;
        while (j < n && buf[j] >= '0' && buf[j] <= '9') j++;
        if (j > s1) {
            buf[j] = '\0';
            if (parse_uint(buf + s1, 10u, &str_u) != 0) str_u = 100u;
        }
    }
    if (str_u < 10u || str_u > 100u) str_u = 100u;
    *out_idx = (int)idx_u;
    *out_str = str_u;
    return 0;
}

/* The ring repeats while it turns: at most one 10% step per 80 ms (8 menu ticks), or a small
 * turn would jump straight to the end of the scale. */
static int ring_paced(int dir, uint32_t *wait) {
    if (*wait > 0u) { (*wait)--; return 0; }
    if (dir != 0) *wait = 7u;
    return dir;
}

static int do_hud(uint32_t pa, int boot_wait) {
    int states[ISP_BLK_COUNT];
    int code = 0;
    struct rx100_input_ctx pre_inp;
    int irc = -1;

    if (boot_wait) {
        /* Cold-boot startup: wait patiently up to 30s for av-cam DDR + im.elf + OSD */
        for (int attempt = 0; attempt < 60; attempt++) {
            code = do_probe_ddr(1, pa, states);
            if (code == 0) {
                irc = rx100_input_open(&pre_inp);
                if (irc == 0 && pre_inp.fb_pa[0] != 0u) break;
                if (irc == 0) rx100_input_close(&pre_inp);
                irc = -1;
            }
            sys_sleep_ms(500u);
        }
        if (code != 0) return code;
        if (irc != 0) {
            tiny_puts_fd(2, "ERROR: boot-wait timed out waiting for im.elf/OSD\n");
            return 1;
        }
    } else {
        code = do_probe_ddr(1, pa, states);
        if (code != 0) return code;

        /* Preflight input + OSD discovery in foreground so errors report immediately */
        irc = rx100_input_open(&pre_inp);
        if (irc != 0) {
            tiny_puts_fd(2, "ERROR: InfraInput discovery failed rc=");
            tiny_putdec_fd(2, (uint32_t)(-irc));
            tiny_puts_fd(2, "\n");
            return 1;
        }
    }
#ifdef BIONZ_RX100
    if (!pre_inp.fb_pa[0] || !pre_inp.fb_pa[1]) {
        tiny_puts_fd(2, "ERROR: screen buffers not found; nothing was started\n");
        rx100_input_close(&pre_inp);
        return 1;
    }
#endif
    uint32_t fb0_pa = pre_inp.fb_pa[0] ? pre_inp.fb_pa[0] : OSD_DEF_FB0_PA;
    uint32_t fb1_pa = pre_inp.fb_pa[1] ? pre_inp.fb_pa[1] : OSD_DEF_FB1_PA;
    tiny_puts_fd(1, "  im.elf PID="); tiny_putdec_fd(1, pre_inp.im_pid);
    tiny_puts_fd(1, " libObj="); tiny_puthex_fd(1, pre_inp.libobj_base);
    tiny_puts_fd(1, " OSD="); tiny_puthex_fd(1, fb0_pa);
    tiny_puts_fd(1, ","); tiny_puthex_fd(1, fb1_pa);
    tiny_puts_fd(1, "\n");
    rx100_input_close(&pre_inp);

    kill_existing_watch();

    int log = (int)sys_open(HUD_LOG_PATH, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, 0644);
    if (log < 0) {
        tiny_puts_fd(2, "ERROR: cannot create " HUD_LOG_PATH "\n");
        return 1;
    }
    sys_close(log);

    long pid = sys_fork();
    if (pid < 0) {
        tiny_puts_fd(2, "ERROR: fork failed\n");
        return 1;
    }
    if (pid > 0) {
        tiny_puts_fd(1, "Started Custom HUD & Film Picker PID ");
        tiny_putdec_fd(1, (uint32_t)pid);
        tiny_puts_fd(1, "; log: " HUD_LOG_PATH "\n");
        return 0;
    }

    (void)sys_setsid();
    uint32_t mypid = (uint32_t)sys_getpid();
    write_watch_pid(mypid);
    int devnull = (int)sys_open("/dev/null", SYS_O_RDWR, 0);
    if (devnull >= 0) {
        (void)sys_dup2(devnull, 0);
        (void)sys_dup2(devnull, 1);
        (void)sys_dup2(devnull, 2);
        if (devnull > 2) sys_close(devnull);
    } else {
        sys_close(0); sys_close(1); sys_close(2);
    }

    log = (int)sys_open(HUD_LOG_PATH, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND, 0644);
    if (log < 0) sys_exit_group(1);

    struct rx100_input_ctx inp;
    struct osd_ctx osd;
    if (rx100_input_open(&inp) != 0 || osd_open(&osd, fb0_pa, fb1_pa) != 0) {
        tiny_puts_fd(log, "FATAL: failed to open input or OSD in child\n");
        sys_close(log);
        return 1;
    }

    /* Ensure no stale inhibits or ilog_play flag remain from any prior run */
    rx100_input_release_all(&inp);
    refresh_look_catalog(&g_cat);

    tiny_puts_fd(log, "hud start pid=");
    tiny_putdec_fd(log, mypid);
    tiny_puts_fd(log, " fb0="); tiny_puthex_fd(log, fb0_pa);
    tiny_puts_fd(log, " fb1="); tiny_puthex_fd(log, fb1_pa);
    tiny_puts_fd(log, " looks="); tiny_putdec_fd(log, (uint32_t)g_cat.count);
    tiny_puts_fd(log, "\n");

    int menu_open = 0;
    int in_playback = 0;
    int active_idx = 0;
    int cursor = 1; /* start highlighted on Classic Chrome */
    uint32_t strength_pct = 100u;
    uint32_t active_strength = 100u;
    int active_custom = 0;

    /* Restore user's last confirmed film look automatically once Live View settles */
    int pending_restore_idx = 0;
    uint32_t pending_restore_str = 100u;
    int restore_delay_ticks = 0;
    int restore_retries = 0;
    if (load_last_look(&pending_restore_idx, &pending_restore_str) == 0 &&
        pending_restore_idx > 0 && pending_restore_idx < g_cat.count) {
        restore_delay_ticks = 50; /* ~2.0s after Live View first arms so Sony finishes loading color matrix */
        restore_retries = 6;
        cursor = pending_restore_idx;
        strength_pct = pending_restore_str;
        tiny_puts_fd(log, "queued restore idx=");
        tiny_putdec_fd(log, (uint32_t)pending_restore_idx);
        tiny_puts_fd(log, " str=");
        tiny_putdec_fd(log, pending_restore_str);
        tiny_puts_fd(log, "%\n");
    } else {
        pending_restore_idx = 0;
    }

    uint32_t prev_del  = rx100_input_status(&inp, KSLOT_DELETE);
    uint32_t prev_5way = rx100_input_read_nav(&inp);
    uint32_t prev_play = rx100_input_status(&inp, KSLOT_PLAY);
    uint32_t prev_s1   = rx100_input_status(&inp, KSLOT_S1);
    uint32_t prev_s2   = rx100_input_status(&inp, KSLOT_S2);
    uint32_t prev_mov  = rx100_input_status(&inp, KSLOT_MOVIE);
    uint32_t prev_menu = rx100_input_status(&inp, KSLOT_MENU);
    uint32_t prev_fn   = rx100_input_status(&inp, KSLOT_FN);
    uint32_t auto_review_ticks = 0;
    uint32_t del_hold_ticks = 0;
    int del_hold_fired = (prev_del != 0u) ? 1 : 0; /* require clean release if held on startup */
    uint32_t fw_hold_ticks = 0;
    uint32_t ring_wait_ticks = 0;
    int pending_apply_ticks = 0;
    uint32_t stock_pill_ticks = 0;
    uint32_t idle_ticks = 0;
    uint32_t tick = 0;
    int pill_drawn = 0;
    int prev_armed = -1;

    for (;;) {
        /*
         * Robust Live View detection across all aspect ratios (3:2, 4:3, 16:9, 1:1) and DISP modes:
         * Sample 4 well-separated interior points outside pillarboxes and outside Sony's edge icons.
         * Require transparency in BOTH planes (&&) so USB Mode / Sony MENU / Help Guide
         * (opaque front buffer + stale transparent back buffer) NEVER falsely trigger Live View!
         */
        static const uint32_t lv_pts[4] = {
            140u * OSD_WIDTH + 180u,
            140u * OSD_WIDTH + 460u,
            340u * OSD_WIDTH + 180u,
            340u * OSD_WIDTH + 460u
        };
        int is_liveview = 0;
        if (menu_open) {
            /* Our own menu covers interior points; check outside menu at (110,140) & (530,140) */
            uint32_t pL = 140u * OSD_WIDTH + 110u;
            uint32_t pR = 140u * OSD_WIDTH + 530u;
            int l_ok = (osd.count >= 2)
                ? (((osd.fb[0][pL] & 0xFu) == 0u) && ((osd.fb[1][pL] & 0xFu) == 0u))
                : ((osd.fb[0][pL] & 0xFu) == 0u);
            int r_ok = (osd.count >= 2)
                ? (((osd.fb[0][pR] & 0xFu) == 0u) && ((osd.fb[1][pR] & 0xFu) == 0u))
                : ((osd.fb[0][pR] & 0xFu) == 0u);
            is_liveview = (l_ok || r_ok);
        } else {
            for (int p = 0; p < 4; p++) {
                uint32_t pt = lv_pts[p];
                int ok = (osd.count >= 2)
                    ? (((osd.fb[0][pt] & 0xFu) == 0u) && ((osd.fb[1][pt] & 0xFu) == 0u))
                    : ((osd.fb[0][pt] & 0xFu) == 0u);
                if (ok) {
                    is_liveview = 1;
                    break;
                }
            }
        }

        uint32_t del  = rx100_input_status(&inp, KSLOT_DELETE);
        uint32_t fw   = rx100_input_read_nav(&inp);
        uint32_t play = rx100_input_status(&inp, KSLOT_PLAY);
        uint32_t s1   = rx100_input_status(&inp, KSLOT_S1);
        uint32_t s2   = rx100_input_status(&inp, KSLOT_S2);
        uint32_t mov  = rx100_input_status(&inp, KSLOT_MOVIE);
        uint32_t mbtn = rx100_input_status(&inp, KSLOT_MENU);
        uint32_t fn   = rx100_input_status(&inp, KSLOT_FN);

        /*
         * Track Playback & Post-Shot Auto Review preview so ?/Trash ALWAYS deletes in preview/gallery!
         *   - Pressing Play inside Sony MENU/UI (is_liveview==0) ALWAYS enters Playback (never toggles!)
         *   - Pressing Play in Live View/Playback toggles cleanly between Shooting and Playback
         *   - Pressing Fn in Playback does NOT exit Playback (Fn = Send to Smartphone on RX100 II!)
         *   - Full shutter capture (S2) disarms ? for ~3.6s so ? deletes during Auto Review preview
         *   - Half-shutter (S1) or Movie exits Playback/Auto Review back to Live View
         */
        if (play && !prev_play) {
            in_playback = is_liveview ? !in_playback : 1;
            auto_review_ticks = 0u;
            if (menu_open) {
                if (cursor != active_idx || (cursor > 0 && strength_pct != active_strength)) {
                    if (hud_apply_index(log, pa, &g_cat, cursor, strength_pct, 0,
                                        &active_custom) == ISP_OK) {
                        active_idx = cursor;
                        active_strength = strength_pct;
                    }
                }
                pending_apply_ticks = 0;
                menu_open = 0;
                osd_clear_menu(&osd);
                rx100_input_set_menu_inhibit(&inp, 0u);
                save_last_look(active_idx, active_strength);
            }
        }
        if (s2 && !prev_s2) {
            in_playback = 0;
            auto_review_ticks = 90u; /* ~3.6s (@ 40ms): let ?/Trash delete during Auto Review preview */
            if (menu_open) {
                if (cursor != active_idx || (cursor > 0 && strength_pct != active_strength)) {
                    if (hud_apply_index(log, pa, &g_cat, cursor, strength_pct, 0,
                                        &active_custom) == ISP_OK) {
                        active_idx = cursor;
                        active_strength = strength_pct;
                    }
                }
                pending_apply_ticks = 0;
                menu_open = 0;
                osd_clear_menu(&osd);
                rx100_input_set_menu_inhibit(&inp, 0u);
                save_last_look(active_idx, active_strength);
            }
        }
        if ((s1 && !prev_s1) || (mov && !prev_mov)) {
            in_playback = 0;
            if (!s2 && auto_review_ticks > 0u && auto_review_ticks < 82u) {
                /* Fresh half-press after capture dismisses Auto Review back to Live View */
                auto_review_ticks = 0u;
            }
            if (menu_open) {
                if (cursor != active_idx || (cursor > 0 && strength_pct != active_strength)) {
                    if (hud_apply_index(log, pa, &g_cat, cursor, strength_pct, 0,
                                        &active_custom) == ISP_OK) {
                        active_idx = cursor;
                        active_strength = strength_pct;
                    }
                }
                pending_apply_ticks = 0;
                menu_open = 0;
                osd_clear_menu(&osd);
                rx100_input_set_menu_inhibit(&inp, 0u);
                save_last_look(active_idx, active_strength);
            }
        }
        if (((fn && !prev_fn) || (mbtn && !prev_menu)) && menu_open) {
            if (cursor != active_idx || (cursor > 0 && strength_pct != active_strength)) {
                if (hud_apply_index(log, pa, &g_cat, cursor, strength_pct, 0,
                                    &active_custom) == ISP_OK) {
                    active_idx = cursor;
                    active_strength = strength_pct;
                }
            }
            pending_apply_ticks = 0;
            menu_open = 0;
            osd_clear_menu(&osd);
            rx100_input_set_menu_inhibit(&inp, 0u);
            save_last_look(active_idx, active_strength);
        }
        if (auto_review_ticks > 0u) {
            if (!is_liveview) {
                /* Opaque Delete confirmation dialog opened during Auto Review -> stay disarmed */
                if (auto_review_ticks < 20u) auto_review_ticks = 20u;
            } else {
                auto_review_ticks--;
            }
        }

        /* Only inhibit ?/Trash in Live View shooting mode so Trash works in Playback & Auto Review */
        int armed = (is_liveview && !in_playback && auto_review_ticks == 0u) ? 1 : 0;
        if (armed != prev_armed) {
            prev_armed = armed;
            tiny_puts_fd(log, armed ? "armed=1 (lv)\n" : "armed=0 (");
            if (!armed) {
                tiny_puts_fd(log, in_playback ? "pb)\n" : (auto_review_ticks ? "ar)\n" : "ui)\n"));
            }
        }
        if (armed) {
            rx100_input_set_inhibit(&inp, KSLOT_DELETE, 1u);
            if (menu_open) {
                rx100_input_set_menu_inhibit(&inp, 1u);
            }
        } else {
            rx100_input_set_inhibit(&inp, KSLOT_DELETE, 0u);
            if (menu_open) {
                menu_open = 0;
                osd_clear_menu(&osd);
                rx100_input_set_menu_inhibit(&inp, 0u);
            }
            if (pill_drawn) {
                if (is_liveview) osd_clear_pill(&osd);
                pill_drawn = 0;
            }
        }

        /*
         * ?/Trash button in Live View:
         *   - When menu is OPEN: confirms highlighted look & closes cleanly (never resets!).
         *   - When menu is CLOSED:
         *       * Short tap (<360ms): QUICK SHIFT to next film look + update top HUD pill!
         *       * Hold (>=360ms):     Rescan /mnt/LOOKS & open scrollable Film Picker Menu!
         */
        if (armed) {
            if (menu_open) {
                if (del && !prev_del) {
                    pending_apply_ticks = 0;
                    if (cursor != active_idx || (cursor > 0 && strength_pct != active_strength)) {
                        if (hud_apply_index(log, pa, &g_cat, cursor, strength_pct, 0,
                                            &active_custom) == ISP_OK) {
                            active_idx = cursor;
                            active_strength = strength_pct;
                        }
                    }
                    menu_open = 0;
                    pending_restore_idx = 0;
                    osd_clear_menu(&osd);
                    rx100_input_set_menu_inhibit(&inp, 0u);
                    if (active_custom && active_idx > 0 && active_idx < g_cat.count) {
                        osd_draw_pill(&osd, g_cat.names[active_idx], active_strength);
                        pill_drawn = 1;
                    } else {
                        osd_clear_pill(&osd);
                        pill_drawn = 0;
                    }
                    del_hold_fired = 1; /* ignore release so closing menu never Quick-Shifts */
                    save_last_look(active_idx, active_strength);
                    tiny_puts_fd(log, "menu close\n");
                }
            } else {
                if (del) {
                    if (!prev_del) {
                        del_hold_ticks = 0;
                        del_hold_fired = 0;
                    } else {
                        del_hold_ticks++;
                        if (!del_hold_fired && del_hold_ticks >= 9u) {
                            /* 360ms hold -> scan SD /mnt/LOOKS once if mounted, then open menu instantly */
                            if (!g_cat.sd_loaded) {
                                int sd_dir = (int)sys_open("/mnt/LOOKS", SYS_O_RDONLY | SYS_O_DIRECTORY, 0);
                                if (sd_dir >= 0) {
                                    sys_close(sd_dir);
                                    refresh_look_catalog(&g_cat);
                                }
                            }
                            if (active_idx >= g_cat.count) active_idx = 0;
                            del_hold_fired = 1;
                            menu_open = 1;
                            idle_ticks = 0;
                            cursor = active_idx;
                            if (pending_restore_idx > 0 && pending_restore_idx < g_cat.count) {
                                cursor = pending_restore_idx; /* closing the menu applies it */
                                strength_pct = pending_restore_str;
                            }
                            pending_restore_idx = 0;
                            if (pill_drawn) {
                                osd_clear_pill(&osd);
                                pill_drawn = 0;
                            }
                            rx100_input_set_menu_inhibit(&inp, 1u);
                            /* Clear any stale rotary state before accepting menu turns */
                            (void)rx100_input_consume_wheel(&inp, 0);
                            (void)rx100_input_consume_ring(&inp, 0);
                            osd_draw_menu_ex(&osd, g_cat.name_ptrs, g_cat.flags, g_cat.count,
                                             cursor, active_idx, strength_pct, 1);
                        }
                    }
                } else if (prev_del && !del_hold_fired) {
                    /* Short tap released -> instant QUICK SHIFT to next look! */
                    pending_restore_idx = 0;
                    int next_idx = active_idx + 1;
                    if (next_idx >= g_cat.count) next_idx = 0;
                    if (hud_apply_index(log, pa, &g_cat, next_idx, strength_pct, 0,
                                        &active_custom) == ISP_OK) {
                        active_idx = next_idx;
                        active_strength = strength_pct;
                        save_last_look(active_idx, active_strength);
                    }
                    if (active_idx == 0 || active_custom) { /* a queued look shows once it is on */
                        osd_draw_pill(&osd, g_cat.names[active_idx],
                                      (active_idx == 0) ? 100u : active_strength);
                        pill_drawn = 1;
                    }
                    stock_pill_ticks = (active_idx == 0) ? 50u : 0u; /* hide STOCK SONY badge after 2s */
                }
            }
        } else {
            del_hold_ticks = 0;
            del_hold_fired = 0;
        }

        if (menu_open) {
            idle_ticks++;
            /* Read Rear Control Wheel (look scroll) + Front Lens Ring (strength) */
            uint32_t wheel_raw = 0, ring_raw = 0;
            int wheel_dir = rx100_input_consume_wheel(&inp, &wheel_raw);
            int ring_dir  = rx100_input_consume_ring(&inp, &ring_raw);
            (void)wheel_raw; (void)ring_raw;
            ring_dir = ring_paced(ring_dir, &ring_wait_ticks);

            /*
             * Crisp 100 Hz (10ms) per-bit edge detection + fast auto-repeat:
             *   - Any newly pressed direction fires immediately (even rocking DOWN -> UP without release!)
             *   - Holding any direction repeats after 220ms (22 ticks), then every 70ms (7 ticks = ~14/sec)
             */
            uint32_t nav_edge = fw & ~prev_5way;
            uint32_t nav_act  = 0u;
            if (nav_edge != 0u) {
                fw_hold_ticks = 0;
                nav_act = nav_edge;
            } else if (fw != 0u) {
                fw_hold_ticks++;
                if (fw_hold_ticks >= 22u && ((fw_hold_ticks - 22u) % 7u) == 0u) {
                    nav_act = fw & (NAV_UP | NAV_DOWN | NAV_LEFT | NAV_RIGHT);
                }
            } else {
                fw_hold_ticks = 0;
            }

            int ui_changed = 0;
            if (wheel_dir != 0) {
                idle_ticks = 0;
                cursor += (wheel_dir > 0 ? -1 : 1); /* directions as felt on the camera */
                if (cursor < 0) cursor = g_cat.count - 1;
                else if (cursor >= g_cat.count) cursor = 0;
                pending_apply_ticks = 22; /* 220ms debounce (@ 10ms) */
                ui_changed = 1;
            }
            if (ring_dir != 0 && cursor > 0) {
                idle_ticks = 0;
                int ns = (int)strength_pct + (ring_dir > 0 ? -10 : 10);
                if (ns < 10) ns = 10;
                if (ns > 100) ns = 100;
                if ((uint32_t)ns != strength_pct) {
                    strength_pct = (uint32_t)ns;
                    pending_apply_ticks = 22;
                    ui_changed = 1;
                }
            }

            if (nav_act != 0u) {
                idle_ticks = 0;
                if (nav_act & NAV_UP) {
                    /* Wrap around cleanly: first item (0) -> last item (count - 1) */
                    cursor = (cursor > 0) ? (cursor - 1) : (g_cat.count - 1);
                    pending_apply_ticks = 22;
                    ui_changed = 1;
                } else if (nav_act & NAV_DOWN) {
                    /* Wrap around cleanly: last item (count - 1) -> first item (0) */
                    cursor++;
                    if (cursor >= g_cat.count) cursor = 0;
                    pending_apply_ticks = 22;
                    ui_changed = 1;
                } else if (nav_act & NAV_RIGHT) { /* reported reversed on the camera */
                    if (cursor > 0 && strength_pct > 10u) {
                        strength_pct -= 10u;
                        pending_apply_ticks = 22;
                        ui_changed = 1;
                    }
                } else if (nav_act & NAV_LEFT) {
                    if (cursor > 0 && strength_pct < 100u) {
                        strength_pct += 10u;
                        pending_apply_ticks = 22;
                        ui_changed = 1;
                    }
                } else if (nav_act & NAV_OK) {
                    pending_apply_ticks = 0;
                    if (cursor != active_idx || (cursor > 0 && strength_pct != active_strength)) {
                        if (hud_apply_index(log, pa, &g_cat, cursor, strength_pct, 0,
                                            &active_custom) == ISP_OK) {
                            active_idx = cursor;
                            active_strength = strength_pct;
                        }
                    }
                    menu_open = 0;
                    pending_restore_idx = 0;
                    osd_clear_menu(&osd);
                    rx100_input_set_menu_inhibit(&inp, 0u);
                    save_last_look(active_idx, active_strength);
                    if (active_custom && active_idx > 0) {
                        osd_draw_pill(&osd, g_cat.names[active_idx], active_strength);
                        pill_drawn = 1;
                    } else {
                        osd_clear_pill(&osd);
                        pill_drawn = 0;
                    }
                }
            }

            if (ui_changed && menu_open) {
                /* Ultra-fast diff-blit (<1.5ms) + instant full-height heal of any Sony icon */
                osd_draw_menu(&osd, g_cat.name_ptrs, g_cat.flags, g_cat.count,
                              cursor, active_idx, strength_pct);
                osd_refresh_menu_if_dirty(&osd);
            } else if (pending_apply_ticks > 0 && menu_open) {
                pending_apply_ticks--;
                if (pending_apply_ticks == 0 &&
                    (cursor != active_idx || (cursor > 0 && strength_pct != active_strength))) {
                    if (hud_apply_index(log, pa, &g_cat, cursor, strength_pct, 1,
                                        &active_custom) == ISP_OK) {
                        active_idx = cursor;
                        active_strength = strength_pct;
                        osd_draw_menu(&osd, g_cat.name_ptrs, g_cat.flags, g_cat.count,
                                      cursor, active_idx, strength_pct);
                    }
                }
            } else if (idle_ticks > 1000u && menu_open) {
                /* 10-second auto-close safety watchdog (@ 10ms tick) */
                if (cursor != active_idx || (cursor > 0 && strength_pct != active_strength)) {
                    if (hud_apply_index(log, pa, &g_cat, cursor, strength_pct, 0,
                                        &active_custom) == ISP_OK) {
                        active_idx = cursor;
                        active_strength = strength_pct;
                    }
                }
                pending_apply_ticks = 0;
                pending_restore_idx = 0;
                menu_open = 0;
                osd_clear_menu(&osd);
                rx100_input_set_menu_inhibit(&inp, 0u);
                save_last_look(active_idx, active_strength);
                if (active_custom && active_idx > 0) {
                    osd_draw_pill(&osd, g_cat.names[active_idx], active_strength);
                    pill_drawn = 1;
                }
            }
            if (menu_open && !ui_changed) {
                /* Full-height instant band-healing (zero horizontal tearing/glitching, <0.15ms when clean) */
                osd_refresh_menu_if_dirty(&osd);
            }
        } else {
            pending_apply_ticks = 0;
            fw_hold_ticks = 0;
            /* Keep compact top-center pill rock-solid without flicker */
            if (armed) {
                if (active_idx > 0 && !active_custom) {
                    /* Look is not on the image right now: do not claim it is */
                    if (pill_drawn) {
                        osd_clear_pill(&osd);
                        pill_drawn = 0;
                    }
                } else if (active_idx > 0 && active_idx < g_cat.count) {
                    if (!pill_drawn) {
                        osd_draw_pill(&osd, g_cat.names[active_idx], active_strength);
                        pill_drawn = 1;
                    } else {
                        osd_refresh_pill_if_dirty(&osd);
                    }
                } else if (stock_pill_ticks > 0u) {
                    stock_pill_ticks--;
                    if (stock_pill_ticks == 0u) {
                        osd_clear_pill(&osd);
                        pill_drawn = 0;
                    } else {
                        osd_refresh_pill_if_dirty(&osd);
                    }
                }
            }
            /* Auto-restore last confirmed look once Live View settles after cold boot */
            if (pending_restore_idx > 0 && armed) {
                if (restore_delay_ticks > 0) {
                    restore_delay_ticks--;
                } else {
                    if (hud_apply_index(log, pa, &g_cat, pending_restore_idx, pending_restore_str, 0,
                                        &active_custom) == ISP_OK) {
                        active_idx = pending_restore_idx;
                        active_strength = pending_restore_str;
                        cursor = active_idx;
                        strength_pct = active_strength;
                        if (active_custom) {
                            osd_draw_pill(&osd, g_cat.names[active_idx], active_strength);
                            pill_drawn = 1;
                        }
                        pending_restore_idx = 0;
                    } else if (restore_retries > 0) {
                        restore_retries--;
                        restore_delay_ticks = 25; /* retry in 1.0s */
                    } else {
                        pending_restore_idx = 0;
                    }
                }
            }
            /* Not limited to `armed`: burst shots during Auto Review need the look too */
            if (is_liveview && !in_playback) {
                hud_isp_tick(log, pa, &g_cat, tick, active_idx, active_strength, &active_custom);
            }
        }

        prev_del  = del;
        prev_5way = fw;
        prev_play = play;
        prev_s1   = s1;
        prev_s2   = s2;
        prev_mov  = mov;
        prev_menu = mbtn;
        prev_fn   = fn;
        tick++;
        sys_sleep_ms(menu_open ? 10u : 40u);
    }
    return 0;
}

static int do_watch(uint32_t pa) {
    uint32_t active_g0 = 0, active_m0 = 0;
    int states[ISP_BLK_COUNT];
    int code = do_probe_ddr(1, pa, states);
    if (code != 0) return code;

    kill_existing_watch();

    int log = (int)sys_open(WATCH_LOG_PATH, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, 0644);
    if (log < 0) {
        tiny_puts_fd(2, "ERROR: cannot create " WATCH_LOG_PATH "\n");
        return 1;
    }
    sys_close(log);

    long pid = sys_fork();
    if (pid < 0) {
        tiny_puts_fd(2, "ERROR: fork failed\n");
        return 1;
    }
    if (pid > 0) {
        tiny_puts_fd(1, "Started Creative Style watcher PID ");
        tiny_putdec_fd(1, (uint32_t)pid);
        tiny_puts_fd(1, "; log: " WATCH_LOG_PATH "\n");
        return 0;
    }

    (void)sys_setsid();
    uint32_t mypid = (uint32_t)sys_getpid();
    write_watch_pid(mypid);
    int devnull = (int)sys_open("/dev/null", SYS_O_RDWR, 0);
    if (devnull >= 0) {
        (void)sys_dup2(devnull, 0);
        (void)sys_dup2(devnull, 1);
        (void)sys_dup2(devnull, 2);
        if (devnull > 2) sys_close(devnull);
    } else {
        sys_close(0);
        sys_close(1);
        sys_close(2);
    }
    log = (int)sys_open(WATCH_LOG_PATH, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND, 0644);
    if (log < 0) sys_exit_group(1);

    tiny_puts_fd(log, "watch start pid=");
    tiny_putdec_fd(log, mypid);
    tiny_puts_fd(log, "\n");

    int applied_slot = -1;
    int last_err_slot = -1;
    int active_custom = 0;
    uint32_t tick = 0;

    for (;;) {
        int raw = read_creative_style_raw(log);
        int slot = color_mode_to_slot(raw);

        if (slot > 0 && slot != applied_slot) {
            if (slot == 1) {
                struct isp_snapshot snap;
                const struct isp_snapshot *sp = (load_best_stock_snap(&snap) == 0) ? &snap : 0;
                int rc = isp_restore_stock(pa, sp);
                tiny_puts_fd(log, "slot 01 (Standard) -> STOCK rc=");
                if (rc < 0) tiny_puts_fd(log, "-");
                tiny_putdec_fd(log, (uint32_t)(rc < 0 ? -rc : rc));
                tiny_puts_fd(log, "\n");
                if (rc == ISP_OK) {
                    applied_slot = 1;
                    active_custom = 0;
                    last_err_slot = -1;
                }
            } else {
                struct blook_v2 blk;
                const char *src_dir = 0;
                if (load_slot_blook(slot, &blk, &src_dir) != 0) {
                    if (active_custom) {
                        struct isp_snapshot snap;
                        const struct isp_snapshot *sp = (load_best_stock_snap(&snap) == 0) ? &snap : 0;
                        (void)isp_restore_stock(pa, sp);
                        active_custom = 0;
                    }
                    applied_slot = slot;
                    last_err_slot = -1;
                    tiny_puts_fd(log, "slot ");
                    tiny_putdec_fd(log, (uint32_t)slot);
                    tiny_puts_fd(log, " -> no .blook (stock)\n");
                } else {
                    sys_sleep_ms(180u);
                    struct isp_snapshot snap, scratch;
                    (void)load_best_stock_snap(&snap);
                    int rc = isp_take_stock_snapshot(pa, &snap, &scratch, 0u);
                    struct isp_readback rb;
                    rb.bad_words = 0;
                    if (rc == ISP_OK) {
                        (void)save_snapshot_file(STOCK_SNAP_PATH, &snap);
                        rc = isp_apply_blook(pa, &blk, &snap, &rb);
                    }
                    if (rc == ISP_OK) {
                        applied_slot = slot;
                        active_custom = 1;
                        last_err_slot = -1;
                        (void)read_isp_sentinels(&active_g0, &active_m0);
                        tiny_puts_fd(log, "slot ");
                        tiny_putdec_fd(log, (uint32_t)slot);
                        tiny_puts_fd(log, " -> ");
                        tiny_puts_fd(log, blk.name);
                        tiny_puts_fd(log, " (");
                        tiny_puts_fd(log, src_dir);
                        tiny_puts_fd(log, ", bad=");
                        tiny_putdec_fd(log, rb.bad_words);
                        tiny_puts_fd(log, ")\n");
                    } else if (last_err_slot != slot) {
                        last_err_slot = slot;
                        tiny_puts_fd(log, "slot ");
                        tiny_putdec_fd(log, (uint32_t)slot);
                        tiny_puts_fd(log, " deferred: ");
                        tiny_puts_fd(log, isp_strerror(rc));
                        tiny_puts_fd(log, "\n");
                    }
                }
            }
        } else if (active_custom && (tick & 3u) == 0u) {
            uint32_t g0 = 0, m0 = 0;
            if (read_isp_sentinels(&g0, &m0) == 0 && (g0 != active_g0 || m0 != active_m0)) {
                tiny_puts_fd(log, "slot ");
                tiny_putdec_fd(log, (uint32_t)applied_slot);
                tiny_puts_fd(log, " SRAM reset detected -> re-applying\n");
                applied_slot = -1;
                sys_sleep_ms(200u);
                continue;
            }
        }

        tick++;
        sys_sleep_ms(350u);
    }
    return 0;
}

#ifdef BIONZ_HEAL_TEST
/* Emulator-only build (never deployed): the HUD's apply/heal/sentinel path without im.elf or OSD.
 * /tmp/ticks holds one char per 40 ms tick: '.' idle, '1'..'9' pick that look, '0' stock,
 * 'A'..'C' looks 1..3 at 50%. */
static int do_heal_test(uint32_t pa) {
    static char script[4096];
    int fd = (int)sys_open("/tmp/ticks", SYS_O_RDONLY, 0);
    long n = sys_read(fd, script, sizeof(script));
    sys_close(fd);
    refresh_look_catalog(&g_cat);
    int custom = 0, idx = 0;
    uint32_t str = 100u;
    for (long t = 0; t < n; t++) {
        char c = script[t];
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'C')) {
            idx = (c >= 'A') ? c - 'A' + 1 : c - '0';
            str = (c >= 'A') ? 50u : 100u;
            if (hud_apply_index(1, pa, &g_cat, idx, str, 0, &custom) != ISP_OK) return 3;
        }
        hud_isp_tick(1, pa, &g_cat, (uint32_t)t, idx, str, &custom);
        sys_sleep_ms(40u);
    }
    return 0;
}

/* /tmp/ring holds one u32 per 10 ms menu tick: the status Sony stored (0 = nothing new).
 * Prints '+', '-' or '.' per tick, exactly what the menu acts on. */
static int do_ring_test(void) {
    static uint32_t in[256];
    static volatile uint32_t status;
    static struct rx100_input_ctx inp;
    int fd = (int)sys_open("/tmp/ring", SYS_O_RDONLY, 0);
    long n = sys_read(fd, in, sizeof(in));
    sys_close(fd);
    uint32_t wait = 0;
    inp.key_st2_ptr[KSLOT_RING] = &status;
    for (long t = 0; t < n / 4; t++) {
        if (in[t] != 0u) status = in[t];
        int d = ring_paced(rx100_input_consume_ring(&inp, 0), &wait);
        tiny_puts_fd(1, d > 0 ? "+" : d < 0 ? "-" : ".");
    }
    return 0;
}
#endif

#ifdef BIONZ_RX100
/* Addresses for the screen and buttons come from Sony's firmware, not from a camera: log what is really there.
 * Never closes `inp`, because closing writes to Sony's key table. */
static void capture_input(int log, struct rx100_input_ctx *inp, struct osd_ctx *osd, int *have_input, int *have_osd) {
    int rc = rx100_input_open(inp);
    *have_input = (rc == 0);
    tiny_puts_fd(log, "buttons: ");
    if (rc == 0) tiny_puts_fd(log, "found"); else { tiny_puts_fd(log, "NOT FOUND step "); tiny_putdec_fd(log, (uint32_t)-rc); }
    tiny_puts_fd(log, " libObj="); tiny_puthex_fd(log, inp->libobj_base);
    tiny_puts_fd(log, "\nscreen: "); tiny_puthex_fd(log, inp->fb_pa[0]);
    tiny_puts_fd(log, " "); tiny_puthex_fd(log, inp->fb_pa[1]);
    *have_osd = inp->fb_pa[0] && inp->fb_pa[1] && osd_open(osd, inp->fb_pa[0], inp->fb_pa[1]) == 0;
    tiny_puts_fd(log, *have_osd ? " found\n" : " NOT FOUND\n");
}

/*
 * Read-only. Runs after USB is unplugged: saves this camera's own stock colors to STOCK_SNAP_PATH, and logs
 * which buttons reacted and whether the shooting screen is recognized. Writes to log and snapshot files only.
 */
static int do_capture(uint32_t delay, uint32_t duration) {
    const uint32_t pa = CAM_AVCAM_DEFAULT_PA;
    int states[ISP_BLK_COUNT], code = do_probe_ddr(1, pa, states);
    if (code != 0) return code;
    for (int i = 0; i < ISP_BLK_COUNT; i++) {
        if (states[i] != 0) { tiny_puts_fd(2, "ERROR: a look is active; run stop first\n"); return 2; }
    }
    int log = detach("capture", &code);
    if (log < 0) return code;
    log_ticks(log, delay, "delay");

    struct rx100_input_ctx inp;
    struct osd_ctx osd;
    int have_input = 0, have_osd = 0, saved = 0, last_rc = ISP_OK;
    uint32_t seen[KSLOT_COUNT], ring_plus = 0, ring_minus = 0, live = 0, looks = 0;
    for (int k = 0; k < KSLOT_COUNT; k++) ((volatile uint32_t *)seen)[k] = 0;
    capture_input(log, &inp, &osd, &have_input, &have_osd);

    for (uint32_t t = 0; t < duration * 25u; t++) {
        for (int k = 0; have_input && k < KSLOT_COUNT; k++) {
            uint32_t v = rx100_input_status(&inp, k);
            if (v) seen[k] = v;
            if (k == KSLOT_RING && v) { if (rx100_ring_dir(v) > 0) ring_plus++; else if (rx100_ring_dir(v) < 0) ring_minus++; }
        }
        if (t % 25u == 0u) {
            if (have_osd) {
                const uint32_t p = 140u * OSD_WIDTH + 180u;
                looks++;
                if ((osd.fb[0][p] & 0xFu) == 0u && (osd.fb[1][p] & 0xFu) == 0u) live++;
            }
            if (!saved) {
                /* Logged first: reading a switched-off ISP would end this process here */
                if (t == 0u) tiny_puts_fd(log, "reading ISP\n");
                struct isp_snapshot snap, scratch;
                int fd = (int)sys_open("/dev/mem", SYS_O_RDONLY | SYS_O_SYNC, 0);
                last_rc = fd < 0 ? ISP_ERR_DEVMEM : isp_read_settled(fd, &snap, &scratch);
                if (fd >= 0) sys_close(fd);
                if (last_rc == ISP_OK && (!isp_snapshot_usable(&snap) || is_identity_main_matrix(&snap) ||
                                          (isp_snapshot_implausible(&snap) & (1u << ISP_BLK_LV)))) last_rc = ISP_ERR_IMPLAUSIBLE;
                if (last_rc == ISP_OK && save_snapshot_file(STOCK_SNAP_PATH, &snap) == 0) {
                    saved = 1;
                    put_words(log, "segments:", snap.gamma_segs, BLOOK_GAMMA_SEG_COUNT);
                    put_words(log, "matrix:", (const uint32_t *)snap.matrix_main, 9);
                }
            }
        }
        sys_sleep_ms(40u);
    }
    tiny_puts_fd(log, "keys seen:");
    for (int k = 0; k < KSLOT_COUNT; k++) {
        if (!seen[k]) continue;
        tiny_puts_fd(log, " "); tiny_puthex_fd(log, KSLOT_CODES[k]);
        tiny_puts_fd(log, "="); tiny_puthex_fd(log, seen[k]);
    }
    tiny_puts_fd(log, "\nring: +"); tiny_putdec_fd(log, ring_plus);
    tiny_puts_fd(log, " -"); tiny_putdec_fd(log, ring_minus);
    tiny_puts_fd(log, "\nshooting screen: "); tiny_putdec_fd(log, live);
    tiny_puts_fd(log, "/"); tiny_putdec_fd(log, looks);
    tiny_puts_fd(log, "\n");
    put_result(log, "stock colors", last_rc);
    tiny_puts_fd(log, saved ? "capture complete\n" : "capture incomplete\n");
    sys_close(log);
    return saved ? 0 : 5;
}
#endif

static int usage(const char *err) {
    if (err) {
        tiny_puts_fd(2, "ERROR: ");
        tiny_puts_fd(2, err);
        tiny_puts_fd(2, "\n");
    }
    tiny_puts_fd(1,
        "Usage:\n"
        "  rx100_isp_test probe-ddr  [avcam_pa_hex]\n"
        "  rx100_isp_test probe-mmio [avcam_pa_hex]\n"
        "  rx100_isp_test apply      <file.blook> [avcam_pa_hex]\n"
        "  rx100_isp_test restore    [avcam_pa_hex]\n"
        "  rx100_isp_test watch      [avcam_pa_hex]\n"
        "  rx100_isp_test hud        [avcam_pa_hex]\n"
        "  rx100_isp_test hud-boot   [avcam_pa_hex]\n"
        "  rx100_isp_test stop       [avcam_pa_hex]\n"
        "  rx100_isp_test run-detached-noop <delay_s> <duration_s>\n"
        "  rx100_isp_test run-detached <file.blook> <delay_s> <duration_s> [avcam_pa_hex]\n"
#ifdef BIONZ_RX100
        "  rx100_isp_test capture <delay_s> <duration_s>\n"
#endif
        );
    return 1;
}

static int parse_times(char **argv, uint32_t *delay, uint32_t *duration) {
    return parse_uint(argv[0], 10u, delay) == 0 && parse_uint(argv[1], 10u, duration) == 0 &&
           *delay <= MAX_DETACHED_S && *duration >= 1u && *duration <= MAX_DETACHED_S;
}

int main_c(int argc, char **argv) {
    if (argc < 2) return usage(0);
    const char *cmd = argv[1];
    uint32_t pa = CAM_AVCAM_DEFAULT_PA;
    uint32_t delay = 0, duration = 0;

    /* Index of the optional trailing [avcam_pa_hex]; 0 = command does not take one */
    int pa_idx = (str_eq(cmd, "probe-ddr") || str_eq(cmd, "probe-mmio") ||
                  str_eq(cmd, "restore") || str_eq(cmd, "watch") ||
                  str_eq(cmd, "hud") || str_eq(cmd, "hud-boot") || str_eq(cmd, "stop")) ? 2
               : str_eq(cmd, "apply") ? 3
               : str_eq(cmd, "run-detached") ? 5 : 0;
    if (pa_idx != 0) {
        if (argc < pa_idx) return usage("missing argument");
        if (argc > pa_idx + 1) return usage("too many arguments");
        if (argc > pa_idx && parse_uint(argv[pa_idx], 16u, &pa) != 0) return usage("bad avcam_pa_hex");
    }

    if (str_eq(cmd, "probe-ddr")) {
        int states[ISP_BLK_COUNT];
        return do_probe_ddr(1, pa, states);
    }
#ifdef BIONZ_HEAL_TEST
    if (str_eq(cmd, "ring-test"))  return do_ring_test();
    if (str_eq(cmd, "heal-test"))  return do_heal_test(CAM_AVCAM_DEFAULT_PA);
#endif
#ifdef BIONZ_RX100
    if (str_eq(cmd, "capture")) {
        if (argc != 4 || !parse_times(&argv[2], &delay, &duration)) {
            return usage("need <delay_s 0..3600> <duration_s 1..3600>");
        }
        return do_capture(delay, duration);
    }
    /* `watch` needs a Sony setting ID that was only checked on the RX100 II; `hud-boot` is for auto-start */
    if (str_eq(cmd, "watch") || str_eq(cmd, "hud-boot")) return usage("not available on the RX100 yet");
#endif
    if (str_eq(cmd, "probe-mmio")) return do_probe_mmio(pa);
    if (str_eq(cmd, "apply"))      return do_apply(argv[2], pa);
    if (str_eq(cmd, "restore"))    return do_restore(pa);
    if (str_eq(cmd, "watch"))      return do_watch(pa);
    if (str_eq(cmd, "hud"))        return do_hud(pa, 0);
    if (str_eq(cmd, "hud-boot"))   return do_hud(pa, 1);
    if (str_eq(cmd, "stop"))       return do_stop(pa);
    if (str_eq(cmd, "run-detached-noop")) {
        if (argc != 4 || !parse_times(&argv[2], &delay, &duration)) {
            return usage("need <delay_s 0..3600> <duration_s 1..3600>");
        }
        return do_detached_noop(delay, duration);
    }
    if (str_eq(cmd, "run-detached")) {
        if (!parse_times(&argv[3], &delay, &duration)) {
            return usage("need <delay_s 0..3600> <duration_s 1..3600>");
        }
        return do_detached(argv[2], delay, duration, pa);
    }
    if (str_eq(cmd, "probe")) return usage("`probe` was split: run probe-ddr first, then probe-mmio");
    return usage("unknown subcommand");
}

#if defined(__arm__)
__attribute__((naked)) void _start(void) {
    __asm__ volatile(
        "ldr r0, [sp]\n"
        "add r1, sp, #4\n"
        "bl main_c\n"
        "mov r7, #248\n"
        "svc #0\n"
    );
}
#else
int main(int argc, char **argv) { return main_c(argc, argv); }
#endif

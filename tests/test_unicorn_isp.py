"""ARMv6 regression suite: runs the compiled build/rx100_isp_test against the real av-cam.bin.

Needs `unicorn`, a built `build/` tree and the (never committed) unpacked v1.10 firmware;
skips cleanly when any of them is missing. Override the firmware path with RX100M2_AVCAM_BIN.

Physical memory is modelled with host mmap buffers handed to Unicorn via mem_map_ptr(), so two
/dev/mem mappings of the same 4 KB page alias each other exactly like on the camera (gamma,
segment counts, main matrix and WEN share 0xF4015000; all 8 LUT banks share 0xF4017000).

BIONZ_TEST_CAMERA=rx100 runs the same tests for the original RX100: its build (build/rx100) against its own
v1.10 av-cam.bin (RX100_AVCAM_BIN).

What this cannot prove: the load address, clock gating, real register widths and read side
effects. The hardware quirks below are injected assumptions, not measurements.
"""

from __future__ import annotations

import ctypes
import mmap
import os
import pathlib
import random
import struct
import sys
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

try:
    import unicorn
    from unicorn import arm_const as A
except ImportError:
    unicorn = None

from cube_to_blook import load_scatter_map, pack_lut3d_word, unpack_lut3d_word  # noqa: E402

M1 = os.environ.get("BIONZ_TEST_CAMERA") == "rx100"
BUILD = ROOT / "build" / "rx100" if M1 else ROOT / "build"
EXE = BUILD / "rx100_isp_test"
PRESETS = ROOT / "build" / "LOOKS" / "tests"
AVCAM = pathlib.Path(
    os.environ.get("RX100_AVCAM_BIN" if M1 else "RX100M2_AVCAM_BIN")
    or ROOT.parent / ("unpacked_m1" if M1 else "unpacked") / "firmware.tar_unpacked/0700_part_image/dev"
    "/nflasha3_unpacked_unpacked/av-cam.bin"
)

PAGE = 0x1000
DDR_PA, DDR_END = 0x82D90000, (0x83D10000 if M1 else 0x83D84000)
AVCAM_PA, AVCAM_VA = (0x83431000, 0xC3431000) if M1 else (0x83441000, 0xC3441000)
VA_DELTA = AVCAM_VA - AVCAM_PA

GAMMA, SEGS, WEN = 0xF4015300, 0xF4015494, 0xF4015D40
MAIN, LV = 0xF401550C, 0xF401C308
BANKS = [(0xF4017000, 75), (0xF4017200, 60), (0xF4017300, 60), (0xF4017400, 48),
         (0xF4017500, 50), (0xF4017600, 40), (0xF4017700, 40), (0xF4017800, 32)]
MMIO_PAGES = (0xF4000000, 0xF4015000, 0xF4017000, 0xF401C000)

FW_GAMMA, FW_MAIN, FW_LV, FW_LUT = 0xC3785F94, 0xC35795F4, 0xC3578388, 0xC34A2DF8
FW_WRITERS = (FW_GAMMA, FW_MAIN, FW_LV, FW_LUT)
FW_CREATE3DLUT, FW_CREATE3DLUT_LEVEL = 0xC37DBB2C, 0xC37DB5B8
FW_MEMCPY = (0xC3654032, 0xC3654044)  # veneers through a run-time function table
FW_MEMCLR = 0xC364C604
if M1:  # same routines in the RX100's av-cam; its 3D LUT code differs and is not used
    FW_GAMMA, FW_MAIN, FW_LV = 0xC3790D60, 0xC36A8D1C, 0xC36A7AB4
    FW_WRITERS = (FW_GAMMA, FW_MAIN, FW_LV)
    FW_MEMCPY, FW_MEMCLR = (0xC360A75E, 0xC360A770), 0xC36027F0

SNAP, LOG = "/tmp/rx100_stock_isp.bin", "/tmp/rx100_detached.log"

STOCK_SEGS = (2, 2, 4, 3, 4, 4, 3, 4, 3)
STOCK_GAMMA = [min(1023, int(1023 * (i / 95) ** 0.5)) for i in range(96)]
STOCK_MATRIX = [1500, -400, -76, -300, 1450, -126, -20, -500, 1544]
STOCK_LUT = [0 if M1 else (i * 37) & 0x007F7F7F for i in range(405)]


def setUpModule():
    if unicorn is None:
        raise unittest.SkipTest("unicorn not installed")
    if not AVCAM.is_file():
        raise unittest.SkipTest(f"firmware image not found: {AVCAM}")
    if not EXE.is_file() or not PRESETS.is_dir():
        raise unittest.SkipTest("run `make` first (build/ artifacts missing)")


class Phys:
    """A physical region backed by one page-aligned host buffer."""

    def __init__(self, pa, size):
        self.pa, self.size = pa, size
        self.buf = mmap.mmap(-1, size)
        self._c = (ctypes.c_char * size).from_buffer(self.buf)
        self.ptr = ctypes.addressof(self._c)


class Result:
    def __init__(self):
        self.code = None      # exit code, None if killed by a fault
        self.fault = None
        self.out = ""
        self.sleeps = []
        self.mmaps = []       # (pa, len, prot)
        self.mmio = []        # ("r"/"w", pa, value)
        self.calls = []       # other syscall numbers

    @property
    def mmio_writes(self):
        return [(pa, v) for k, pa, v in self.mmio if k == "w"]


class Camera:
    """Physical memory + /tmp that persist across emulated processes."""

    def __init__(self, seed=True):
        self.ddr = Phys(DDR_PA, DDR_END - DDR_PA)
        self.image = AVCAM.read_bytes()
        self.ddr.buf[AVCAM_PA - DDR_PA:AVCAM_PA - DDR_PA + len(self.image)] = self.image
        self.mmio = {p: Phys(p, PAGE) for p in MMIO_PAGES}
        self.fs = {}
        self.extra = []               # further Phys regions (screen, im.elf memory)
        self.on_sleep = None          # callable(camera, n_sleeps)
        self.fail_mmap = None         # callable(pa, prot) -> bool
        self.readonly_ddr = set()     # DDR pages that silently drop writes
        self.clock_gated = False      # any MMIO access faults
        if seed:
            self.seed_stock()

    # -- physical access -------------------------------------------------------------------
    def region(self, pa):
        if DDR_PA <= pa < DDR_END:
            return self.ddr
        for r in self.extra:
            if r.pa <= pa < r.pa + r.size:
                return r
        return self.mmio.get(pa & ~(PAGE - 1))

    def rd(self, pa, n=1):
        r = self.region(pa)
        return list(struct.unpack_from(f"<{n}I", r.buf, pa - r.pa))

    def wr(self, pa, words):
        r = self.region(pa)
        struct.pack_into(f"<{len(words)}I", r.buf, pa - r.pa, *[w & 0xFFFFFFFF for w in words])

    def avcam_ram(self):
        o = AVCAM_PA - DDR_PA
        return self.ddr.buf[o:o + len(self.image)]

    def mmio_dump(self):
        return {p: bytes(r.buf[:]) for p, r in self.mmio.items()}

    def lut(self):
        return [w for pa, n in BANKS for w in self.rd(pa, n)]

    # -- run Sony's own code ---------------------------------------------------------------
    def firmware(self, entry, *args):
        """Call a Thumb function of av-cam.bin at its linked address."""
        uc = new_cpu()
        uc.mem_map_ptr(DDR_PA + VA_DELTA, self.ddr.size, unicorn.UC_PROT_ALL, self.ddr.ptr)
        for p, r in self.mmio.items():
            uc.mem_map_ptr(p, PAGE, unicorn.UC_PROT_READ | unicorn.UC_PROT_WRITE, r.ptr)
        uc.mem_map(0x10000, 0x20000)
        ret = 0x10000

        def libc(u, addr, _size, _ud):
            if addr in FW_MEMCPY:
                dst, src, n = (u.reg_read(r) for r in (A.UC_ARM_REG_R0, A.UC_ARM_REG_R1, A.UC_ARM_REG_R2))
                u.mem_write(dst, bytes(u.mem_read(src, n)))
            elif addr == FW_MEMCLR:
                u.mem_write(u.reg_read(A.UC_ARM_REG_R0), bytes(u.reg_read(A.UC_ARM_REG_R1)))
            u.reg_write(A.UC_ARM_REG_PC, u.reg_read(A.UC_ARM_REG_LR))

        for a in FW_MEMCPY + (FW_MEMCLR,):
            uc.hook_add(unicorn.UC_HOOK_CODE, libc, begin=a, end=a)
        for reg, v in zip((A.UC_ARM_REG_R0, A.UC_ARM_REG_R1, A.UC_ARM_REG_R2, A.UC_ARM_REG_R3), args):
            uc.reg_write(reg, v)
        uc.reg_write(A.UC_ARM_REG_SP, 0x2F000)
        uc.reg_write(A.UC_ARM_REG_LR, ret | 1)
        uc.emu_start(entry | 1, ret, count=5_000_000)
        if uc.reg_read(A.UC_ARM_REG_PC) & ~1 != ret:
            raise AssertionError(f"firmware {entry:#x} did not return")

    def scratch(self, offset, data):
        """Place call arguments in memrsv below av-cam; returns the av-cam VA."""
        self.ddr.buf[offset:offset + len(data)] = data
        return DDR_PA + offset + VA_DELTA

    def sony_write_gamma(self, gamma=STOCK_GAMMA, segs=STOCK_SEGS):
        g = self.scratch(0x1000, struct.pack("<96I", *gamma))
        s = self.scratch(0x1200, struct.pack("<9I", *segs))
        self.firmware(FW_GAMMA, self.scratch(0x1300, struct.pack("<2I", g, s)))

    def sony_write_main(self, m=STOCK_MATRIX):
        self.firmware(FW_MAIN, self.scratch(0x1400, struct.pack("<4B9h", 0, 0, 0, 0, *m)))

    def sony_write_lv(self, m=STOCK_MATRIX):
        self.firmware(FW_LV, self.scratch(0x1500, struct.pack("<9h", *m)))

    def sony_write_lut(self, lut=STOCK_LUT):
        if M1:
            return
        ctrl = bytearray(18)
        ctrl[0], ctrl[12], ctrl[14] = 1, 0x20, 0
        self.firmware(0xC34A2D8C, self.scratch(0x1680, bytes(ctrl)))
        t = self.scratch(0x2000, struct.pack("<405I", *lut))
        self.firmware(FW_LUT, self.scratch(0x1600, struct.pack("<2I", 0, t)))

    def seed_stock(self):
        self.sony_write_gamma()
        self.sony_write_main()
        self.sony_write_lv()
        self.sony_write_lut()

    # -- run our binary --------------------------------------------------------------------
    def run(self, *argv, fork_child=False):
        return Process(self, argv, fork_child).run()


def new_cpu():
    uc = unicorn.Uc(unicorn.UC_ARCH_ARM, unicorn.UC_MODE_ARM)
    uc.ctl_set_cpu_model(A.UC_CPU_ARM_11MPCORE)
    return uc


class Process:
    """Minimal ARM EABI Linux user-mode emulation for the static test binary."""

    O_CREAT, O_TRUNC, O_APPEND = 0o100, 0o1000, 0o2000

    def __init__(self, cam, argv, fork_child):
        self.cam, self.fork_child, self.res = cam, fork_child, Result()
        self.uc = new_cpu()
        self.fds = {0: None, 1: "out", 2: "out"}
        self.vmas = {}                # va -> (pa, len)
        self.next_va = 0x40000000
        self.holes = set()
        self.load(argv)

    def load(self, argv):
        d = EXE.read_bytes()
        entry, phoff = struct.unpack_from("<II", d, 24)
        phentsize, phnum = struct.unpack_from("<HH", d, 42)
        for i in range(phnum):
            t, off, va, _, fsz, msz, _fl, _ = struct.unpack_from("<8I", d, phoff + i * phentsize)
            if t != 1:
                continue
            lo, hi = va & ~(PAGE - 1), (va + msz + PAGE - 1) & ~(PAGE - 1)
            self.uc.mem_map(lo, hi - lo)
            self.uc.mem_write(va, d[off:off + fsz])
        self.uc.mem_map(0x7F000000, 0x40000)
        strs, ptrs = 0x7F03F000, []
        for a in ("rx100_isp_test",) + tuple(str(x) for x in argv):
            b = a.encode() + b"\0"
            self.uc.mem_write(strs, b)
            ptrs.append(strs)
            strs += len(b)
        sp = 0x7F03E000
        self.uc.mem_write(sp, struct.pack(f"<I{len(ptrs)}II", len(ptrs), *ptrs, 0))
        self.uc.reg_write(A.UC_ARM_REG_SP, sp)
        self.entry = entry

    def run(self):
        self.uc.hook_add(unicorn.UC_HOOK_INTR, self.svc)
        self.uc.hook_add(unicorn.UC_HOOK_MEM_READ | unicorn.UC_HOOK_MEM_WRITE, self.access,
                         begin=0x40000000, end=0x5FFFFFFF)
        try:
            self.uc.emu_start(self.entry, 0xFFFFFFFC)
        except unicorn.UcError as e:
            if self.res.code is None:
                self.res.fault = str(e)
        return self.res

    def access(self, uc, kind, va, size, value, _ud):
        for base, (pa, n) in self.vmas.items():
            if base <= va < base + n:
                pa += va - base
                break
        else:
            return
        if pa < 0xF4000000:
            return
        if size != 4:
            raise AssertionError(f"non-word MMIO access size {size} at {pa:#x}")
        w = kind == unicorn.UC_MEM_WRITE
        self.res.mmio.append(("w" if w else "r", pa, value & 0xFFFFFFFF if w else None))

    def cstr(self, va):
        out = b""
        while not out.endswith(b"\0"):
            out += bytes(self.uc.mem_read(va, 1))
            va += 1
        return out[:-1].decode()

    def svc(self, uc, _intno, _ud):
        nr = uc.reg_read(A.UC_ARM_REG_R7)
        a = [uc.reg_read(r) for r in (A.UC_ARM_REG_R0, A.UC_ARM_REG_R1, A.UC_ARM_REG_R2,
                                      A.UC_ARM_REG_R3, A.UC_ARM_REG_R4, A.UC_ARM_REG_R5)]
        fn = {2: self.fork, 3: self.read, 4: self.write, 5: self.open, 6: self.close,
              20: lambda *_: 4321, 66: lambda *_: 4321, 91: self.munmap, 162: self.sleep,
              140: self.llseek, 192: self.mmap2, 241: lambda *_: 0, 242: self.getaffinity,
              0x0F0002: lambda *_: 0, 248: self.exit}.get(nr)
        if fn is None:
            raise AssertionError(f"unexpected syscall {nr}")
        self.res.calls.append(nr)
        uc.reg_write(A.UC_ARM_REG_R0, fn(*a) & 0xFFFFFFFF)

    def fork(self, *_):
        return 0 if self.fork_child else 4321

    def exit(self, code, *_):
        self.res.code = code
        self.uc.emu_stop()
        return code

    def open(self, path, flags, *_):
        name = self.cstr(path)
        if name != "/dev/mem":
            if name not in self.cam.fs and not flags & self.O_CREAT:
                return -2
            if flags & self.O_TRUNC or name not in self.cam.fs:
                self.cam.fs[name] = b""
        fd = min(set(range(64)) - set(self.fds))
        self.fds[fd] = [name, 0]
        return fd

    def close(self, fd, *_):
        return 0 if self.fds.pop(fd, -1) != -1 else -9

    def read(self, fd, buf, n, *_):
        f = self.fds[fd]
        data = self.cam.fs[f[0]][f[1]:f[1] + n]
        self.uc.mem_write(buf, data)
        f[1] += len(data)
        return len(data)

    def write(self, fd, buf, n, *_):
        data = bytes(self.uc.mem_read(buf, n))
        f = self.fds.get(fd)
        if f == "out":
            self.res.out += data.decode()
        elif f is None:
            return -9
        else:
            self.cam.fs[f[0]] += data
        return n

    def sleep(self, req, *_):
        s, ns = struct.unpack("<ii", self.uc.mem_read(req, 8))
        self.res.sleeps.append(s * 1000 + ns // 1_000_000)
        if self.cam.on_sleep:
            self.cam.on_sleep(self.cam, len(self.res.sleeps))
        return 0

    def getaffinity(self, _pid, _n, mask, *_):
        self.uc.mem_write(mask, struct.pack("<I", 0b11))
        return 4

    def mmap2(self, addr, length, prot, flags, fd, pgoff):
        if flags & 0x20:  # anonymous: only used to reserve an address range
            va = self.next_va
            self.next_va += length + PAGE
            self.holes.add(va)
            return va
        assert self.fds[fd][0] == "/dev/mem"
        pa = pgoff << 12
        self.res.mmaps.append((pa, length, prot))
        if self.cam.fail_mmap and self.cam.fail_mmap(pa, prot):
            return -12
        r = self.cam.region(pa)
        if r is None or length % PAGE or pa + length > r.pa + r.size:
            raise AssertionError(f"unexpected mapping {pa:#x}+{length:#x}")
        if flags & 0x10:  # MAP_FIXED
            va = addr
        else:
            va = self.next_va
            self.next_va += length + PAGE
        if pa in self.cam.readonly_ddr and prot & 2:
            def rd(_uc, off, size, _d):
                return int.from_bytes(r.buf[pa - r.pa + off:pa - r.pa + off + size], "little")
            self.uc.mmio_map(va, length, rd, None, lambda *_a: None, None)
        else:
            perms = prot & 3  # SYS_PROT_* and UC_PROT_* agree: 1 = read, 2 = write
            if self.cam.clock_gated and pa >= 0xF4000000:
                perms = unicorn.UC_PROT_NONE
            self.uc.mem_map_ptr(va, length, perms, r.ptr + pa - r.pa)
        self.vmas[va] = (pa, length)
        return va

    def llseek(self, fd, hi, lo, result, *_):
        self.fds[fd][1] = (hi << 32) | lo
        self.uc.mem_write(result, struct.pack("<Q", self.fds[fd][1]))
        return 0

    def munmap(self, va, length, *_):
        if va in self.holes:
            self.holes.remove(va)
            return 0
        assert self.vmas.pop(va)[1] == length
        self.uc.mem_unmap(va, length)
        return 0


def parse_blook(name):
    b = (PRESETS / name).read_bytes()
    f = struct.unpack("<4sII32s9I96I9i9hH405II", b)
    return {"raw": b, "flags": f[2], "segs": f[4:13], "gamma": list(f[13:109]),
            "main": list(f[109:118]), "lv": list(f[118:127]), "lut": list(f[128:533])}


def reseal(raw):
    import zlib
    return raw[:-4] + struct.pack("<I", zlib.crc32(raw[:-4]) & 0xFFFFFFFF)


def pack_lv(m):
    out = []
    for r in range(3):
        a, b, c = (v & 0x1FFF for v in m[r * 3:r * 3 + 3])
        out += [(a << 16) | b, c << 16]
    return out


def compose(look, stock):
    return [max(-4096, min(4095, (512 + sum(look[r * 3 + k] * stock[k * 3 + c] for k in range(3))) >> 10))
            for r in range(3) for c in range(3)]


GAMMA_BLK, MAIN_BLK, LV_BLK, LUT_BLK = (
    "test_01_gamma_invert.blook", "test_02_matrix_main_swaprb.blook",
    "test_03_matrix_lv_swaprb.blook", "test_04_lut3d_shift.blook")
ALL_PRESETS = (GAMMA_BLK, MAIN_BLK, LV_BLK) + (() if M1 else (LUT_BLK,))
ONE_BLK = MAIN_BLK if M1 else LUT_BLK


class IspCase(unittest.TestCase):
    def setUp(self):
        self.cam = Camera()
        self.stock = self.cam.mmio_dump()

    def put(self, name, raw=None):
        self.cam.fs["/tmp/look"] = raw if raw is not None else (PRESETS / name).read_bytes()
        return "/tmp/look"

    def composed_look(self):
        """Full gamma + main + LV + LUT look with matrix composition."""
        raw = bytearray((PRESETS / GAMMA_BLK).read_bytes())
        struct.pack_into("<I", raw, 8, 0b11011 if M1 else 0b11111)
        look = [1100, -50, -26, -30, 1080, -26, -10, -60, 1094]
        struct.pack_into("<9i9h", raw, 464, *look, *look)
        struct.pack_into("<405I", raw, 520, *parse_blook(LUT_BLK)["lut"])
        return reseal(bytes(raw)), look

    def assert_untouched(self, res):
        self.assertEqual(self.cam.avcam_ram(), self.cam.image)
        self.assertEqual(self.cam.mmio_dump(), self.stock)
        self.assertEqual(res.mmio_writes, [])

    def assert_writers_stock(self):
        self.assertEqual(self.cam.avcam_ram(), self.cam.image)


class TestProbe(IspCase):
    def assert_no_mmio(self, res):
        self.assertEqual(res.mmio, [])
        self.assertFalse([m for m in res.mmaps if m[0] >= 0xF0000000])

    def test_ddr_pass_even_when_isp_is_clock_gated(self):
        self.cam.clock_gated = True
        r = self.cam.run("probe-ddr")
        self.assertEqual((r.code, r.fault), (0, None), r.out)
        self.assertEqual(r.out.count("OK (stock v1.10 32B sig)"), len(FW_WRITERS))
        self.assert_no_mmio(r)
        self.assertTrue(all(prot == 1 for _, _, prot in r.mmaps))

    def test_bad_oril_never_reaches_mmio(self):
        self.cam.wr(AVCAM_PA + 4, [0xDEADBEEF])
        for cmd in ("probe-ddr", "probe-mmio"):
            r = self.cam.run(cmd)
            self.assertEqual(r.code, 2)
            self.assert_no_mmio(r)
        self.assertNotIn(SNAP, self.cam.fs)

    def test_bad_writer_signature(self):
        for va in FW_WRITERS:
            pa = (va - VA_DELTA + 28) & ~3
            old = self.cam.rd(pa)
            self.cam.wr(pa, [old[0] ^ 0x01000000])
            for cmd in ("probe-ddr", "probe-mmio"):
                r = self.cam.run(cmd)
                self.assertEqual(r.code, 2, hex(va))
                self.assertEqual(r.out.count(": MISMATCH"), 1)
                self.assert_no_mmio(r)
            self.cam.wr(pa, old)

    def test_out_of_bounds_or_garbage_pa(self):
        for pa in ("82d8f000", "83441001", "83800000", "f4015000", "ffffffff"):
            r = self.cam.run("probe-ddr", pa)
            self.assertEqual((r.code, r.mmaps), (2, []), pa)
        for pa in ("0x", "8344100g", "183441000"):
            self.assertEqual(self.cam.run("probe-ddr", pa).code, 1, pa)

    def test_wrong_but_in_bounds_pa(self):
        self.assertEqual(self.cam.run("probe-ddr", "83440000").code, 2)

    def test_old_probe_name_is_refused(self):
        r = self.cam.run("probe")
        self.assertEqual((r.code, r.mmaps), (1, []))

    def test_mmio_pass_saves_snapshot(self):
        r = self.cam.run("probe-mmio")
        self.assertEqual(r.code, 0, r.out)
        self.assert_untouched(r)
        snap = self.cam.fs[SNAP]
        self.assertEqual(struct.unpack_from("<96I", snap, 44), tuple(STOCK_GAMMA))
        self.assertEqual(struct.unpack_from("<9i", snap, 428), tuple(STOCK_MATRIX))
        self.assertEqual(struct.unpack_from("<9h", snap, 488), tuple(STOCK_MATRIX))
        self.assertEqual(struct.unpack_from("<4I", snap, 508), (0, 0, 0, 0) if M1 else (1, 0x20, 0, 0))
        self.assertEqual(struct.unpack_from("<405I", snap, 524), tuple(STOCK_LUT))

    def test_mmio_rejects_idle_isp(self):
        for pa, n in ((GAMMA, 96), (SEGS, 9), (MAIN, 9)):
            cam = self.cam = Camera()
            cam.wr(pa, [0] * n)
            r = cam.run("probe-mmio")
            self.assertEqual(r.code, 5, r.out)
            self.assertNotIn(SNAP, cam.fs)

    def test_mmio_rejects_floating_bus(self):
        for p in self.cam.mmio.values():
            p.buf[:] = b"\xff" * PAGE
        self.assertEqual(self.cam.run("probe-mmio").code, 5)

    def test_mmio_accepts_idle_lv_matrix_and_neutral_lut(self):
        self.cam.wr(LV, [0] * 6)
        for pa, n in BANKS:
            self.cam.wr(pa, [0] * n)
        self.assertEqual(self.cam.run("probe-mmio").code, 0)

    def test_mmio_clock_gated_dies_after_warning_without_writes(self):
        self.cam.clock_gated = True
        r = self.cam.run("probe-mmio")
        self.assertIsNotNone(r.fault)
        self.assertIn("dying here = ISP clock-gated", r.out)
        self.assertNotIn(SNAP, self.cam.fs)
        self.assert_writers_stock()

    def test_mmio_does_not_save_while_look_active(self):
        self.assertEqual(self.cam.run("apply", self.put(ONE_BLK)).code, 0)
        del self.cam.fs[SNAP]
        self.assertEqual(self.cam.run("probe-mmio").code, 5)
        self.assertNotIn(SNAP, self.cam.fs)


class TestApplyRestore(IspCase):
    def expect(self, look):
        """Whole-page MMIO expectation: only the enabled block may differ from stock."""
        exp = Camera(seed=False)
        for p, data in self.stock.items():
            exp.mmio[p].buf[:] = data
        if look["flags"] & 1:
            exp.wr(GAMMA, look["gamma"])
        if look["flags"] & 2:
            exp.wr(MAIN, look["main"])
        if look["flags"] & 8:
            exp.wr(LV, pack_lv(look["lv"]))
        if look["flags"] & 4:
            o = 0
            for pa, n in BANKS:
                exp.wr(pa, look["lut"][o:o + n])
                o += n
        return exp.mmio_dump()

    def test_isolated_presets_round_trip(self):
        for idx, name in enumerate(ALL_PRESETS):
            with self.subTest(name):
                look = parse_blook(name)
                r = self.cam.run("apply", self.put(name))
                self.assertEqual(r.code, 0, r.out)
                self.assertEqual(self.cam.mmio_dump(), self.expect(look))
                self.assertEqual(self.cam.rd(WEN), [0])
                if name == LUT_BLK:
                    self.assertEqual([v for pa, v in r.mmio_writes if pa == WEN], [1, 0, 1, 0])

                # Exactly the expected writer halfword(s) of av-cam changed
                ram = bytearray(self.cam.avcam_ram())
                offs = [FW_WRITERS[idx] - AVCAM_VA]
                if name == LUT_BLK:
                    offs.append(0xC34A2D8C - AVCAM_VA)
                for off in offs:
                    self.assertEqual(ram[off:off + 2], b"\x70\x47")
                    ram[off:off + 2] = self.cam.image[off:off + 2]
                self.assertEqual(bytes(ram), self.cam.image)

                r = self.cam.run("restore")
                self.assertEqual(r.code, 0, r.out)
                self.assert_writers_stock()
                self.assertEqual(self.cam.mmio_dump(), self.stock)

    def test_full_composed_look(self):
        raw, look = self.composed_look()
        r = self.cam.run("apply", self.put(None, raw))
        self.assertEqual(r.code, 0, r.out)
        eff = compose(look, STOCK_MATRIX)
        self.assertEqual(self.cam.rd(MAIN, 9), [v & 0xFFFFFFFF for v in eff])
        self.assertEqual(self.cam.rd(LV, 6), pack_lv(eff))
        self.assertEqual(self.cam.run("restore").code, 0)
        self.assert_writers_stock()
        self.assertEqual(self.cam.mmio_dump(), self.stock)

    def test_truncated_matrix_readback_is_sign_extended(self):
        """Register may implement only 13, 16, ... bits; negatives must survive composition."""
        raw, look = self.composed_look()
        for mask in (0x1FFF, 0x3FFF, 0xFFFF, 0x1FFFFF):
            with self.subTest(hex(mask)):
                self.cam = Camera()

                def truncate(cam, _n, mask=mask):
                    cam.wr(MAIN, [w & mask for w in cam.rd(MAIN, 9)])
                truncate(self.cam, 0)
                self.cam.on_sleep = truncate
                r = self.cam.run("apply", self.put(None, raw))
                self.assertEqual(r.code, 0, r.out)
                self.assertEqual(self.cam.rd(MAIN, 9), [v & mask for v in compose(look, STOCK_MATRIX)])
                self.cam.run("restore")
                self.assertEqual(self.cam.rd(MAIN, 9), [v & 0xFFFFFFFF for v in STOCK_MATRIX])

    def test_patched_writers_block_sony_and_restore_unblocks(self):
        raw, _ = self.composed_look()
        self.cam.run("apply", self.put(None, raw))
        applied = self.cam.mmio_dump()
        self.cam.seed_stock()  # runs all four real av-cam writers
        self.assertEqual(self.cam.mmio_dump(), applied)
        self.cam.run("restore")
        self.cam.sony_write_gamma([v // 2 for v in STOCK_GAMMA])
        self.assertEqual(self.cam.rd(GAMMA, 96), [v // 2 for v in STOCK_GAMMA])

    def test_second_look_composes_with_stock_not_first_look(self):
        raw, look = self.composed_look()
        self.cam.run("apply", self.put(None, raw))
        self.assertEqual(self.cam.run("apply", self.put(None, raw)).code, 0)
        self.assertEqual(self.cam.rd(MAIN, 9), [v & 0xFFFFFFFF for v in compose(look, STOCK_MATRIX)])
        # Switching to a look with fewer blocks leaves nothing stale behind
        self.assertEqual(self.cam.run("apply", self.put(GAMMA_BLK)).code, 0)
        self.assertEqual(self.cam.mmio_dump(), self.expect(parse_blook(GAMMA_BLK)))

    def test_stale_snapshot_file_is_ignored(self):
        self.cam.run("probe-mmio")
        fresh = [1200, -100, -76, -90, 1240, -126, -20, -200, 1244]
        self.cam.sony_write_main(fresh)  # user changed WB / style since the probe
        self.cam.sony_write_lv(fresh)
        raw, look = self.composed_look()
        self.assertEqual(self.cam.run("apply", self.put(None, raw)).code, 0)
        self.assertEqual(self.cam.rd(MAIN, 9), [v & 0xFFFFFFFF for v in compose(look, fresh)])
        self.cam.run("restore")
        self.assertEqual(self.cam.rd(MAIN, 9), [v & 0xFFFFFFFF for v in fresh])

    def test_waits_for_queued_sony_update(self):
        raw, look = self.composed_look()

        def updating(cam, n):
            if n <= 6:
                m = list(STOCK_MATRIX)
                m[0] += n
                cam.sony_write_main(m)
        self.cam.on_sleep = updating
        self.assertEqual(self.cam.run("apply", self.put(None, raw)).code, 0)
        final = [STOCK_MATRIX[0] + 6] + STOCK_MATRIX[1:]
        self.assertEqual(self.cam.rd(MAIN, 9), [v & 0xFFFFFFFF for v in compose(look, final)])

    def test_restore_leaves_unpatched_blocks_current(self):
        self.cam.run("apply", self.put(GAMMA_BLK))
        newer = [1200, -100, -76, -90, 1240, -126, -20, -200, 1244]
        self.cam.sony_write_main(newer)
        self.assertEqual(self.cam.run("restore").code, 0)
        self.assertEqual(self.cam.rd(MAIN, 9), [v & 0xFFFFFFFF for v in newer])
        self.assertEqual(self.cam.rd(GAMMA, 96), STOCK_GAMMA)

    def test_restore_unpatches_even_if_isp_is_clock_gated(self):
        self.cam.run("apply", self.put(ONE_BLK))
        self.cam.clock_gated = True
        r = self.cam.run("restore")
        self.assertIsNotNone(r.fault)
        self.assert_writers_stock()


class TestRefusals(IspCase):
    def test_every_mmap_failure_rolls_back(self):
        raw, _ = self.composed_look()
        path = self.put(None, raw)
        total = len(self.cam.run("apply", path).mmaps)
        for n in range(total):
            self.cam = Camera()
            self.put(None, raw)
            seen = []

            def fail(_pa, _prot, n=n, seen=seen):
                seen.append(1)
                return len(seen) == n + 1
            self.cam.fail_mmap = fail
            r = self.cam.run("apply", path)
            self.assertEqual(r.code, 3, f"mmap #{n}: {r.out}")
            self.assert_untouched(r)

    def test_partial_patch_rolls_back(self):
        """Third/fourth prologue writes do not stick -> earlier ones are undone, SRAM untouched."""
        raw, _ = self.composed_look()
        for va in FW_WRITERS:
            self.cam = Camera()
            self.cam.readonly_ddr = {(va - VA_DELTA) & ~(PAGE - 1)}
            r = self.cam.run("apply", self.put(None, raw))
            self.assertEqual(r.code, 3)
            self.assertIn("rolled back", r.out)
            self.assert_untouched(r)

    def test_idle_isp_never_yields_black(self):
        raw, _ = self.composed_look()
        self.cam.run("probe-mmio")  # a good snapshot file must not mask an idle ISP
        for p in self.cam.mmio.values():
            p.buf[:] = bytes(PAGE)
        self.stock = self.cam.mmio_dump()
        saved = self.cam.fs[SNAP]
        r = self.cam.run("apply", self.put(None, raw))
        self.assertEqual(r.code, 3)
        self.assertIn("implausible", r.out)
        self.assertEqual(self.cam.fs[SNAP], saved)
        self.assert_untouched(r)

    def test_idle_lv_matrix_refuses_composition_only(self):
        self.cam.wr(LV, [0] * 6)
        self.stock = self.cam.mmio_dump()
        raw, _ = self.composed_look()
        r = self.cam.run("apply", self.put(None, raw))
        self.assertEqual(r.code, 3)
        self.assertIn("live-view matrix idle", r.out)
        self.assert_untouched(r)
        self.assertEqual(self.cam.run("apply", self.put(LV_BLK)).code, 0)

    def test_never_settling_isp(self):
        def churn(cam, n):
            cam.wr(GAMMA + 4, [n & 0xFF])
        self.cam.on_sleep = churn
        r = self.cam.run("apply", self.put(MAIN_BLK))
        self.assertEqual(r.code, 3)
        self.assertIn("never settled", r.out)
        self.assertLess(sum(r.sleeps), 3000)
        self.assertEqual(r.mmio_writes, [])
        self.assert_writers_stock()

    def test_gamma_segment_mismatch(self):
        segs = (2, 2, 3, 4, 4, 4, 4, 3, 3)  # valid sum, different layout
        self.assertEqual(sum(1 << s for s in segs), 96)
        self.cam.sony_write_gamma(segs=segs)
        self.stock = self.cam.mmio_dump()
        r = self.cam.run("apply", self.put(GAMMA_BLK))
        self.assertEqual(r.code, 3)
        self.assertIn("segment counts differ", r.out)
        self.assert_untouched(r)

    def test_active_look_without_snapshot(self):
        self.cam.run("apply", self.put(MAIN_BLK))
        del self.cam.fs[SNAP]
        r = self.cam.run("apply", self.put(MAIN_BLK))
        self.assertEqual(r.code, 3)
        self.assert_writers_stock()
        self.assertNotIn(SNAP, self.cam.fs)

    def test_corrupt_blook(self):
        raw = bytearray((PRESETS / GAMMA_BLK).read_bytes())
        raw[100] ^= 1
        for bad in (bytes(raw), bytes(raw[:-1]), b""):
            r = self.cam.run("apply", self.put(None, bad))
            self.assertEqual((r.code, r.mmaps), (2, []))

    def test_readback_covers_every_word(self):
        """A single word changed behind our back anywhere in any block must be reported."""
        raw, _ = self.composed_look()
        words = ([GAMMA + 4 * i for i in (1, 47, 94)] + [MAIN + 4 * i for i in range(9)]
                 + [LV + 4 * i for i in range(6)] + [pa + 4 * (n - 1) for pa, n in BANKS if not M1])
        for pa in words:
            self.cam = Camera()

            def clobber(cam, _n, pa=pa):
                if cam.avcam_ram() != cam.image:  # only once patched, i.e. in the 60 ms settle
                    cam.wr(pa, [cam.rd(pa)[0] ^ 0x00010000 if pa >= LV else cam.rd(pa)[0] ^ 1])
            self.cam.on_sleep = clobber
            r = self.cam.run("apply", self.put(None, raw))
            self.assertEqual(r.code, 4, hex(pa))
            self.assertIn("words=1;", r.out)


class TestDetached(IspCase):
    def test_noop(self):
        parent = self.cam.run("run-detached-noop", "2", "3")
        self.assertEqual(parent.code, 0)
        self.assertIn("child PID 4321", parent.out)
        self.assertEqual(parent.sleeps, [])
        child = self.cam.run("run-detached-noop", "2", "3", fork_child=True)
        self.assertEqual((child.code, child.sleeps, child.mmaps, child.out), (0, [1000] * 5, [], ""))
        self.assertIn(66, child.calls)
        log = self.cam.fs[LOG].decode()
        for line in ("setsid=ok", "delay 2/2", "tick 1/3", "tick 3/3", "clean exit"):
            self.assertIn(line, log)

    def test_apply_hold_restore(self):
        states = []
        self.cam.on_sleep = lambda cam, _n: states.append(cam.mmio_dump())
        path = self.put(ONE_BLK)
        parent = self.cam.run("run-detached", path, "3", "4")
        self.assertEqual(parent.code, 0, parent.out)
        self.assertEqual(parent.mmio, [])
        child = self.cam.run("run-detached", path, "3", "4", fork_child=True)
        log = self.cam.fs[LOG].decode()
        self.assertEqual(child.code, 0, log)
        self.assertTrue(all(s == self.stock for s in states[:3]))  # nothing before the delay ends
        self.assertTrue(all(s != self.stock for s in states[-4:]))  # look active during the hold
        self.assertEqual(self.cam.mmio_dump(), self.stock)
        self.assert_writers_stock()
        for line in ("delay 3/3", "stock snapshot: rc=0", "apply: rc=0", "hold 4/4",
                     "auto-restore: rc=0", "exit code 0"):
            self.assertIn(line, log)

    def test_idle_isp_is_refused_and_logged(self):
        self.cam.wr(GAMMA, [0] * 96)
        r = self.cam.run("run-detached", self.put(GAMMA_BLK), "0", "5", fork_child=True)
        log = self.cam.fs[LOG].decode()
        self.assertEqual(r.code, 3)
        self.assertIn("implausible", log)
        self.assertNotIn("hold", log)
        self.assertEqual(r.mmio_writes, [])
        self.assert_writers_stock()

    def test_preflight_fails_in_foreground(self):
        self.cam.wr(AVCAM_PA + 4, [0])
        r = self.cam.run("run-detached", self.put(GAMMA_BLK), "0", "5")
        self.assertEqual(r.code, 2)
        self.assertNotIn(2, r.calls)  # never forked

    def test_argument_validation(self):
        for args in (("run-detached-noop", "1"), ("run-detached-noop", "x", "1"),
                     ("run-detached-noop", "1", "0"), ("run-detached-noop", "1", "99999999999"),
                     ("run-detached", "/tmp/look", "1"), ("run-detached", "/tmp/look", "1", "-1")):
            r = self.cam.run(*args)
            self.assertEqual((r.code, 2 in r.calls), (1, False), args)


class TestFirmwareEncoding(IspCase):
    """Check our data formats against Sony's own routines rather than our notes."""

    C, D, OBJ, WORK, SRC = 0x3000, 0x4000, 0x5000, 0x6000, 0x9000

    def create(self, entry, planes, conv_sd=0):
        """Run Create3DLUT; planes = 3 x 405 signed bytes. Returns the 405 produced words."""
        cam = self.cam
        c, d = bytearray(0x200), bytearray(0x200)
        c[0x27] = 8  # >= 8: plain re-pack path without level scaling
        struct.pack_into("<I", c, 0, cam.scratch(0xC000, bytes(0x1000)))
        d[2] = 1
        struct.pack_into("<IBB", d, 0xA0, cam.scratch(self.SRC, struct.pack("<1215b", *planes)), 1, conv_sd)
        work = cam.scratch(self.WORK, bytes(0x1800))
        obj = struct.pack("<6I", cam.scratch(self.C, bytes(c)), 0, cam.scratch(self.D, bytes(d)), work, 0, 0)
        cam.firmware(entry, cam.scratch(self.OBJ, obj))
        return list(struct.unpack_from("<405I", cam.ddr.buf, self.WORK + 0x8A0))

    @unittest.skipIf(M1, "3D LUT not used on the RX100")
    def test_word_packing_and_scatter_match_create3dlut(self):
        rng = random.Random(1)
        planes = [rng.randint(-64, 63) for _ in range(1215)]
        got = self.create(FW_CREATE3DLUT, planes)
        scatter = load_scatter_map()
        want = [0] * 405
        for i in range(405):
            want[scatter[i]] = pack_lut3d_word(planes[i], planes[405 + i], planes[810 + i])[0]
        self.assertEqual(got, want)

    @unittest.skipIf(M1, "3D LUT not used on the RX100")
    def test_field_and_axis_names_and_chroma_companding(self):
        """Sony's BT.709->601 conversion identifies which field/axis is Cb and which is Cr.

        Y' = Y + 0.108*Cb + 0.205*Cr, Cb' = 0.989*Cb - 0.111*Cr, Cr' = 0.983*Cr - 0.073*Cb,
        evaluated on *linear* chroma: node codes and dCb/dCr live in a companded domain, so
        they are expanded through the firmware's own table (0xC3A01B68: 0..128 -> 0..512).
        """
        expand = struct.unpack_from("<129h", self.cam.image, 0xC3A01B68 - AVCAM_VA)
        self.assertEqual([expand[i] for i in (0, 32, 64, 96, 128)], [0, 55, 143, 285, 512])

        words = self.create(FW_CREATE3DLUT_LEVEL, [0] * 1215, conv_sd=1)
        scatter = load_scatter_map()

        def at(cb, cr):
            return unpack_lut3d_word(words[scatter[2 * 81 + cb * 9 + cr]])

        self.assertEqual(at(4, 4), (0, 0, 0))
        (y_cb, _, cr_cb), (y_cr, cb_cr, _) = at(8, 4), at(4, 8)  # full-scale Cb, full-scale Cr
        self.assertAlmostEqual(y_cb / 128, 0.108, delta=0.01)
        self.assertAlmostEqual(y_cr / 128, 0.205, delta=0.01)
        self.assertLess(cr_cb, 0)
        self.assertLess(cb_cr, 0)
        self.assertAlmostEqual(expand[round(-cb_cr * 0.75)] / 512, 0.111, delta=0.01)
        self.assertAlmostEqual(expand[round(-cr_cb * 0.75)] / 512, 0.073, delta=0.01)

    def test_apply_writes_same_sram_as_sony_writers(self):
        raw, look = self.composed_look()
        self.cam.run("apply", self.put(None, raw))
        ours = self.cam.mmio_dump()
        sony = Camera()
        b, eff = parse_blook(LUT_BLK), compose(look, STOCK_MATRIX)
        sony.sony_write_gamma(parse_blook(GAMMA_BLK)["gamma"])
        sony.sony_write_main(eff)
        sony.sony_write_lv(eff)
        sony.sony_write_lut(b["lut"])
        self.assertEqual(ours, sony.mmio_dump())


if __name__ == "__main__":
    unittest.main()

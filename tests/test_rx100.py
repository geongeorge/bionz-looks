"""Original RX100 only: refusing 3D LUT looks, and the read-only `capture` step.

im.elf is modelled from Sony's firmware (InfraInput::GetInstance and its constructor): this proves our program
handles that layout, not that a real camera has it.
"""
import struct
import unittest

import test_unicorn_isp as T
from test_unicorn_isp import setUpModule  # noqa: F401  (same skip rules)

IM, IM_PA = 0x41000000, 0x90000000
LIBOBJ, LIBOBJ_PA, INSTANCE = 0x42000000, 0x90100000, 0x00F7D65C
FB = (0x86600000, 0x86700000)
KEYS = {0x1F8: 0, 0x70C3: 1, 0x10000013: 2}  # ?, 5-way pad, lens ring


@unittest.skipUnless(T.M1, "RX100 only")
class TestRx100(unittest.TestCase):
    def setUp(self):
        self.cam = T.Camera()
        self.im = T.Phys(IM_PA, 0x10000)
        self.lib = T.Phys(LIBOBJ_PA, T.PAGE)
        self.screens = [T.Phys(pa, 0x96000) for pa in FB]
        self.cam.extra = [self.im, self.lib, *self.screens]
        w = lambda off, *v: struct.pack_into(f"<{len(v)}I", self.im.buf, off, *v)
        struct.pack_into("<I", self.lib.buf, INSTANCE & 0xFFF, IM + 0x100)
        w(0x100 + 0x18, IM + 0x1000, len(KEYS))
        w(0x100 + 0x24, IM + 0x2000)
        for code, i in KEYS.items():
            w(0x1000 + i * 0x30 + 8, code)
            w(0x2000 + i * 0x24 + 8, 0x7FFFFFFF)
            w(0x2000 + i * 0x24 + 0x20, 0x01)  # Sony's own "ignore" flag: must survive
        pagemap = bytearray(((LIBOBJ + INSTANCE) >> 12) * 8 + 8)
        for va, pa, n in ((IM, IM_PA, 16), (LIBOBJ + (INSTANCE & ~0xFFF), LIBOBJ_PA, 1)):
            for p in range(n):
                struct.pack_into("<Q", pagemap, ((va >> 12) + p) * 8, 1 << 63 | (pa >> 12) + p)
        self.cam.fs.update({
            "/proc/429/cmdline": b"/usr/bin/im.elf\0", "/proc/429/pagemap": bytes(pagemap),
            "/proc/429/maps": (f"{LIBOBJ:08x}-42e00000 r-xp 00000000 00:01 9 /lib/libObj.so\n" + "".join(
                f"{0x43000000 + i * 0x100000:08x}-{0x43096000 + i * 0x100000:08x} rwxs {pa:08x} 00:08 4 /dev/stream\n"
                for i, pa in enumerate(FB))).encode()})

    def key(self, code, value):
        struct.pack_into("<i", self.im.buf, 0x2000 + KEYS[code] * 0x24 + 8, value)

    def capture(self, seconds=3):
        r = self.cam.run("capture", "1", str(seconds), fork_child=True)
        self.assertIsNone(r.fault, r.out)
        return r, self.cam.fs[T.LOG].decode()

    def test_look_with_3d_lut_is_refused(self):
        self.cam.fs["/tmp/look"] = (T.PRESETS / T.LUT_BLK).read_bytes()
        before = self.cam.mmio_dump()
        r = self.cam.run("apply", "/tmp/look")
        self.assertEqual(r.code, 3, r.out)
        self.assertEqual(r.mmio_writes, [])
        self.assertEqual(self.cam.mmio_dump(), before)
        self.assertEqual(self.cam.avcam_ram(), self.cam.image)

    def test_lut_registers_are_never_mapped(self):
        self.cam.run("probe-mmio")
        r = self.cam.run("capture", "0", "1", fork_child=True)
        self.assertFalse([pa for pa, _, _ in r.mmaps if pa in (0xF4017000, 0xF4000000)])

    def test_capture_saves_stock_and_writes_nothing(self):
        mem = [bytes(p.buf[:]) for p in (self.im, self.lib, *self.screens)]
        r, log = self.capture()
        self.assertEqual(r.code, 0, log)
        self.assertEqual(r.mmio_writes, [])
        self.assertEqual(self.cam.avcam_ram(), self.cam.image)
        self.assertEqual([bytes(p.buf[:]) for p in (self.im, self.lib, *self.screens)], mem)
        self.assertEqual(struct.unpack_from("<96I", self.cam.fs[T.SNAP], 44), tuple(T.STOCK_GAMMA))
        for line in ("buttons: found", "screen: 0x86600000 0x86700000 found", "shooting screen: 3/3", "capture complete"):
            self.assertIn(line, log)

    def test_capture_reports_buttons_and_ring_direction(self):
        def press(cam, n):
            self.key(0x1F8, 1 if n == 5 else 0x7FFFFFFF)
            self.key(0x10000013, {8: 90, 10: -90, 11: -90}.get(n, 0))
        self.cam.on_sleep = press
        _, log = self.capture()
        self.assertIn("0x000001f8=0x00000001", log.lower())
        self.assertIn("ring: +1 -2", log)

    def test_capture_survives_missing_screen_and_buttons(self):
        self.cam.fs["/proc/429/maps"] = b""
        r, log = self.capture()
        self.assertEqual(r.code, 0, log)
        self.assertIn("buttons: NOT FOUND", log)
        self.assertIn("NOT FOUND\nreading ISP", log)
        self.assertFalse([m for m in r.mmaps if m[0] in (0x866F0000, 0x86786000)])  # the RX100 II's screen

    def test_capture_waits_for_the_isp(self):
        gamma = self.cam.rd(T.GAMMA, 96)
        self.cam.wr(T.GAMMA, [0] * 96)
        self.cam.on_sleep = lambda cam, n: cam.wr(T.GAMMA, gamma) if n == 40 else None
        r, log = self.capture()
        self.assertEqual(r.code, 0, log)

    def test_capture_of_an_idle_isp_saves_nothing(self):
        self.cam.wr(T.GAMMA, [0] * 96)
        r, log = self.capture()
        self.assertEqual(r.code, 5)
        self.assertNotIn(T.SNAP, self.cam.fs)
        self.assertIn("capture incomplete", log)

    def test_capture_refused_while_a_look_is_active(self):
        self.cam.fs["/tmp/look"] = (T.PRESETS / T.MAIN_BLK).read_bytes()
        self.cam.run("apply", "/tmp/look")
        r = self.cam.run("capture", "0", "1", fork_child=True)
        self.assertEqual((r.code, r.mmio), (2, []))

    def test_menu_needs_the_real_screen(self):
        self.cam.fs["/proc/429/maps"] = f"{LIBOBJ:08x}-42e00000 r-xp 00000000 00:01 9 /lib/libObj.so\n".encode()
        r = self.cam.run("hud")
        self.assertEqual(r.code, 1)
        self.assertIn("screen buffers not found", r.out)
        self.assertNotIn(2, r.calls)  # never forked

    def test_autostart_and_watch_are_not_available(self):
        for cmd in ("hud-boot", "watch"):
            self.assertEqual(self.cam.run(cmd).code, 1)


if __name__ == "__main__":
    unittest.main()

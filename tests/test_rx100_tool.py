"""tools/rx100_test.py: nothing is written before the camera is verified, and looks fit that camera's own colors."""
import argparse
import json
import pathlib
import struct
import sys
import tempfile
import unittest

import test_unicorn_isp as T

sys.path.insert(0, str(T.ROOT / "tools"))
import bringup  # noqa: E402
import check_camera  # noqa: E402
import cube_to_blook  # noqa: E402
import rx100_test as R  # noqa: E402

GOOD_LOG = ("capture start pid=9 setsid=ok\nbuttons: found libObj=0x1\nscreen: 0x86600000 0x86700000 found\n"
            "keys seen: 0x000001F8=0x1 0x000070C3=0x1000\nshooting screen: 55/60\ncapture complete")
M2 = (cube_to_blook.STOCK_GAMMA_SEG_COUNTS, cube_to_blook.STOCK_GAMMA_CURVE_96, cube_to_blook.STOCK_STANDARD_MAT_Q10)


class FakeCam:
    def __init__(self, bad=None):
        self.base, self.sigs = check_camera.PROFILES["DSC-RX100"]
        self.bad, self.changes, self.files = bad, [], {check_camera.KEMCO: b"memrsv=0xF80000@0x82D90000\n"}

    def readMemory(self, pa, n):
        if pa == self.base:
            return b"\0\0\0\0ORIL" + bytes(n - 8)
        name, sig = next((k, s) for k, (o, s) in self.sigs.items() if self.base + o == pa)
        return bytes(n) if name == self.bad else sig

    def readFile(self, p):
        return self.files[p]

    def writeFile(self, p, d):
        self.changes.append(p)
        self.files[p] = d

    def runShellCommand(self, c):
        if "rx100_isp_test" in c or "rm " in c:
            self.changes.append(c)
        if c == f"cat {R.LOG}":
            return self.files.get(R.LOG, b"").decode()
        return "Detached child PID 9" if "capture" in c or "run-detached" in c else ""


class TestTool(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        d = pathlib.Path(self.tmp.name)
        (d / "rx100_isp_test").write_bytes(b"ELF")
        self.a = argparse.Namespace(step="record", build_dir=d, looks=d / "LOOKS", stock=d / "s.json",
                                    report=d / "r.txt", look="08_kodak_trix_400.blook", found=[])

    def tearDown(self):
        cube_to_blook.use_stock(*M2)
        self.tmp.cleanup()

    def test_wrong_camera_or_firmware_is_never_written_to(self):
        for step in ("record", "try", "menu", "results"):
            for bad in check_camera.PROFILES["DSC-RX100"][1]:
                self.a.step, cam = step, FakeCam(bad)
                with self.assertRaises(bringup.BringupError):
                    R.run(cam, self.a)
                self.assertEqual(cam.changes, [], step)

    def test_record_starts_the_capture(self):
        cam = FakeCam()
        R.run(cam, self.a)
        self.assertIn("capture 45 60", cam.changes[-1])
        self.assertEqual([c for c in cam.changes if "/setting" in c], [])

    def test_menu_needs_screen_and_buttons(self):
        self.assertEqual(R.menu_problems(GOOD_LOG), [])
        for a, b in (("buttons: found", "buttons: NOT FOUND step 4"), ("86700000 found", "0 NOT FOUND"),
                     ("55/60", "0/60"), ("0x000001F8=0x1", ""), ("0x000070C3=0x1000", ""), (GOOD_LOG, "")):
            self.assertTrue(R.menu_problems(GOOD_LOG.replace(a, b)), a)

    def test_rx100m2_colors_give_the_same_looks_as_before(self):
        self.a.stock.write_text(json.dumps(dict(zip(("segments", "gamma", "matrix"), map(list, M2)))))
        R.compile_looks(self.a.stock, self.a.looks)
        built = sorted(self.a.looks.rglob("*.blook"))
        self.assertGreater(len(built), 20)
        for p in built:
            self.assertEqual(p.read_bytes(), (T.ROOT / "build/LOOKS" / p.relative_to(self.a.looks)).read_bytes(), p.name)

    def test_nonsense_colors_are_refused(self):
        s, g, m = M2
        for bad in ((s[:8], g, m), ((2,) * 9, g, m), (s, g[::-1], m), (s, [0] * 96, m), (s, g, [0] * 9)):
            with self.assertRaises(ValueError):
                cube_to_blook.use_stock(*bad)

    def test_damaged_recording_is_refused(self):
        with self.assertRaises(bringup.BringupError):
            R.parse_snapshot(b"SNAP")

    @unittest.skipUnless(T.M1, "RX100 emulator run only")
    def test_looks_fit_a_camera_with_other_colors(self):
        """Whole path: other curve spacing, curve and matrix -> record -> rebuild -> try -> back to normal."""
        T.setUpModule()
        cam, segs = T.Camera(), (2, 2, 3, 4, 4, 4, 4, 3, 3)
        mat = [1400, -300, -76, -200, 1350, -126, -20, -400, 1444]
        curve = [min(1023, 4 + int(1019 * (i / 95) ** 0.6)) for i in range(96)]
        cam.sony_write_gamma(curve, segs)
        cam.sony_write_main(mat)
        cam.sony_write_lv(mat)
        stock = cam.mmio_dump()
        name = self.a.look
        cam.fs["/tmp/look"] = (T.ROOT / "build/LOOKS" / name).read_bytes()
        r = cam.run("apply", "/tmp/look")  # built for the RX100 II: refused
        self.assertEqual((r.code, r.mmio_writes), (3, []))

        self.assertEqual(cam.run("capture", "1", "1", fork_child=True).code, 0)
        cam2 = FakeCam()
        cam2.files.update({R.LOG: cam.fs[T.LOG], R.SNAPSHOT: cam.fs[T.SNAP]})
        self.a.step = "results"
        R.run(cam2, self.a)
        got = json.loads(self.a.stock.read_text())
        self.assertEqual((got["segments"], got["gamma"], got["matrix"]), (list(segs), curve, mat))

        R.compile_looks(self.a.stock, self.a.looks)
        cam.fs["/tmp/look"] = (self.a.looks / name).read_bytes()
        seen = []
        cam.on_sleep = lambda c, _n: seen.append(c.rd(T.MAIN, 9))
        r = cam.run("run-detached", "/tmp/look", "1", "3", fork_child=True)
        self.assertEqual(r.code, 0, cam.fs[T.LOG].decode())
        want = struct.unpack_from("<9I", cam.fs["/tmp/look"], 464)
        self.assertIn(list(want), seen)
        rows = [want[i:i + 3] for i in (0, 3, 6)]
        self.assertTrue(rows[0] == rows[1] == rows[2], "black and white: every output channel is equal")
        self.assertEqual(cam.mmio_dump(), stock)
        self.assertEqual(cam.avcam_ram(), cam.image)


if __name__ == "__main__":
    unittest.main()

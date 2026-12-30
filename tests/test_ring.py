"""Lens ring -> look strength: Sony reports the ring as a signed speed in degrees per second."""
import struct
import unittest

import test_unicorn_isp as T
from test_heal import EXE
from test_unicorn_isp import setUpModule  # noqa: F401  (same skip rules)


@unittest.skipUnless(EXE.is_file(), "run `make` first")
class TestRing(unittest.TestCase):
    def ring(self, *status):
        old, T.EXE = T.EXE, EXE
        try:
            cam = T.Camera()
            cam.fs["/tmp/ring"] = struct.pack(f"<{len(status)}I", *(s & 0xFFFFFFFF for s in status))
            r = T.Process(cam, ("ring-test",), False).run()
        finally:
            T.EXE = old
        self.assertEqual((r.code, r.fault), (0, None), r.out)
        return r.out.strip()

    def test_each_direction(self):
        for speed in (1, 45, 720):
            self.assertEqual(self.ring(speed), "+")
            self.assertEqual(self.ring(-speed), "-")  # was ignored: the reported bug

    def test_no_value_markers_are_not_turns(self):
        self.assertEqual(self.ring(0, 0x7FFFFFFC, 0x7FFFFFFD, 0x7FFFFFFE, 0x7FFFFFFF), ".....")

    def test_one_event_is_one_step(self):
        self.assertEqual(self.ring(-90, *[0] * 20), "-" + "." * 20)

    def test_steady_turn_is_paced(self):
        self.assertEqual(self.ring(*[-90] * 24), ("-" + "." * 7) * 3)

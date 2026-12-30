"""ISP-reset recovery: the HUD's real apply path against Sony's real writers, in Unicorn.

Reset values are the ones read from the camera on 2026-12-30 while it was stuck.
Set HEAL_EXE to run another build (used to reproduce the lockup with the old code).
"""
import os
import pathlib
import struct
import unittest

import test_unicorn_isp as T
from test_unicorn_isp import setUpModule  # noqa: F401  (same skip rules)

EXE = pathlib.Path(os.environ.get("HEAL_EXE") or T.ROOT / "build" / "rx100_heal_test")
RESET_SEGS = (4, 4, 4, 4, 3, 3, 2, 3, 2)
IDENTITY = [1024, 0, 0, 0, 1024, 0, 0, 0, 1024]
LOOKS = T.ROOT / "build" / "LOOKS"
SLOTS = {1: "slot_08", 2: "slot_09", 3: "slot_07"}


def look(n):
    b = (LOOKS / f"{SLOTS[n]}.blook").read_bytes()
    f = struct.unpack("<4sII32s9I96I9i9hH405II", b)
    return {"gamma": list(f[13:109]), "main": [v & 0xFFFFFFFF for v in f[109:118]]}


def isp_reset(cam):
    cam.wr(T.GAMMA, [min(0x6C4, 5 + 18 * i) for i in range(96)])
    cam.wr(T.SEGS, RESET_SEGS)
    cam.wr(T.MAIN, IDENTITY)
    cam.wr(T.LV, T.pack_lv(IDENTITY))


def almost_reset(cam):
    """Not the exact power-on state: only Sony's own code may program the ISP."""
    isp_reset(cam)
    cam.wr(T.MAIN, [1023])


def sony(cam, matrix=True):
    """Sony re-programs the ISP; goes through the (possibly patched) firmware writers."""
    cam.sony_write_gamma()
    if matrix:
        cam.sony_write_main()
        cam.sony_write_lv()


@unittest.skipUnless(EXE.is_file(), "run `make` first")
class TestHeal(unittest.TestCase):
    def setUp(self):
        self.old, T.EXE = T.EXE, EXE
        self.cam = T.Camera()
        for p in LOOKS.glob("slot_*.blook"):
            self.cam.fs[f"/tmp/LOOKS/{p.name}"] = p.read_bytes()

    def tearDown(self):
        T.EXE = self.old

    def ticks(self, script, events, on_write=None):
        """events: {tick: callable(cam)}; tick n = the n-th 40 ms sleep of the HUD loop."""
        self.cam.fs["/tmp/ticks"] = script.encode()
        count = [0]

        def on_sleep(cam, _n):
            if self.proc.res.sleeps[-1] != 40:
                return
            count[0] += 1
            for when, fn in events.items():
                if when(count[0]) if callable(when) else when == count[0]:
                    fn(cam)
        self.cam.on_sleep = on_sleep
        self.proc = T.Process(self.cam, ("heal-test",), False)
        self.n = lambda: count[0]
        if on_write:
            real = self.proc.access

            def access(uc, kind, va, size, value, ud):
                real(uc, kind, va, size, value, ud)
                last = self.proc.res.mmio[-1] if self.proc.res.mmio else None
                if last and last[0] == "w":
                    on_write(self.cam, len(self.proc.res.mmio_writes))
            self.proc.access = access
        r = self.proc.run()
        self.assertEqual((r.code, r.fault), (0, None), r.out)
        return r

    def showing(self, n):
        return (self.cam.rd(T.SEGS, 9) == list(T.STOCK_SEGS)
                and self.cam.rd(T.GAMMA, 96) == look(n)["gamma"]
                and self.cam.rd(T.MAIN, 9) == look(n)["main"])

    def assert_look(self, n):
        self.assertEqual(self.cam.rd(T.SEGS, 9), list(T.STOCK_SEGS))
        self.assertEqual(self.cam.rd(T.GAMMA, 96), look(n)["gamma"])
        self.assertEqual(self.cam.rd(T.MAIN, 9), look(n)["main"])

    def test_normal_use_unchanged(self):
        r = self.ticks("1" + "." * 60 + "2" + "." * 60, {lambda t: t % 5 == 0: sony})
        self.assert_look(2)
        self.assertNotIn("reset", r.out)

    def test_reset_recovers_by_itself(self):
        r = self.ticks("1" + "." * 150, {20: isp_reset, lambda t: t > 20 and t % 5 == 0: sony})
        self.assert_look(1)
        self.assertIn("isp ready -> look restored", r.out)

    def test_reset_right_after_startup(self):
        self.ticks("1" + "." * 150, {1: isp_reset, lambda t: t > 1 and t % 5 == 0: sony})
        self.assert_look(1)

    # -- failures found by the independent review ------------------------------------------------
    def test_reset_between_any_two_register_writes(self):
        """A reset while the look is being written must never be accepted as the look."""
        for k in list(range(1, 100, 7)) + [96, 97, 100, 105, 106, 111]:
            with self.subTest(write=k):
                self.setUp()
                fired = []

                def hit(cam, n, k=k):
                    if n == k and not fired:
                        fired.append(1)
                        isp_reset(cam)
                self.ticks("1" + "." * 150, {lambda t: t > 1 and t % 5 == 0: sony}, on_write=hit)
                self.assertTrue(fired)
                self.assert_look(1)
                T.EXE = self.old

    def test_damage_to_any_register_is_noticed(self):
        for pa in [T.GAMMA + 4 * i for i in (0, 25, 50, 95)] + [T.MAIN + 4 * i for i in range(9)]:
            with self.subTest(pa=hex(pa)):
                self.setUp()
                self.ticks("1" + "." * 120, {20: lambda c, pa=pa: c.wr(pa, [c.rd(pa)[0] ^ 5])})
                self.assert_look(1)
                T.EXE = self.old

    def test_other_layout_with_same_first_segments(self):
        swapped = list(T.STOCK_SEGS)
        swapped[2], swapped[3] = swapped[3], swapped[2]
        self.ticks("1" + "." * 150, {20: lambda c: c.wr(T.SEGS, swapped),
                                     lambda t: t > 20 and t % 10 == 0: sony})
        self.assert_look(1)

    def test_one_tick_layout_glitch_keeps_the_look(self):
        """Only the layout flickers: Sony's writers must stay blocked so no shot loses the look."""
        seen = []
        ev = {t: (lambda c: c.wr(T.SEGS, RESET_SEGS)) for t in (18,)}
        ev[19] = lambda c: c.wr(T.SEGS, T.STOCK_SEGS)
        ev[lambda t: t > 2] = lambda c: seen.append(c.avcam_ram() != c.image)
        r = self.ticks("1" + "." * 60, ev)
        self.assertTrue(all(seen))
        self.assertNotIn("isp was reset", r.out)
        self.assert_look(1)

    def test_matrix_seen_only_once_is_not_ready(self):
        applied = []
        self.ticks("1" + "." * 60, {10: isp_reset, 20: lambda c: sony(c, matrix=False),
                                    33: lambda c: (c.sony_write_main(), c.sony_write_lv()),
                                    lambda t: t > 33: lambda c: applied.append(self.showing(1))})
        self.assertFalse(applied[0])
        self.assert_look(1)

    def test_partial_strength_survives_reset(self):
        self.ticks("A" + "." * 20, {})
        want = self.cam.rd(T.GAMMA, 96), self.cam.rd(T.MAIN, 9)
        self.setUp()
        self.ticks("A" + "." * 150, {20: isp_reset, lambda t: t > 20 and t % 5 == 0: sony})
        self.assertEqual((self.cam.rd(T.GAMMA, 96), self.cam.rd(T.MAIN, 9)), want)
        self.assertNotEqual(want[0], look(1)["gamma"])

    def test_failed_patch_leaves_sony_in_charge(self):
        """If one writer cannot be patched, none may stay blocked."""
        self.cam.readonly_ddr.add((T.FW_LV - T.VA_DELTA) & ~0xFFF)
        self.cam.fs["/tmp/ticks"] = b"1....."
        self.proc = T.Process(self.cam, ("heal-test",), False)
        self.proc.run()
        self.assertEqual(self.cam.avcam_ram(), self.cam.image)

    # -- second independent review --------------------------------------------------------------
    @staticmethod
    def refuse_gamma_writer(cam):
        page = (T.FW_GAMMA - T.VA_DELTA) & ~0xFFF
        cam.fail_mmap = lambda pa, prot: pa == page and prot & 2

    @staticmethod
    def allow(cam):
        cam.fail_mmap = None

    def test_unpatch_refused_for_a_while(self):
        """Reset while Sony's code cannot be mapped: keep trying, never strand the writers."""
        for until in (9, 40, 300):
            with self.subTest(until=until):
                self.setUp()
                self.ticks("1" + "." * 600, {6: lambda c: (isp_reset(c), self.refuse_gamma_writer(c)),
                                             until: self.allow, lambda t: t >= 20 and t % 5 == 0: sony})
                self.assert_look(1)
                T.EXE = self.old

    def test_unpatch_silently_ignored_for_a_while(self):
        page = (T.FW_GAMMA - T.VA_DELTA) & ~0xFFF
        self.ticks("1" + "." * 400, {6: lambda c: (isp_reset(c), c.readonly_ddr.add(page)),
                                     30: lambda c: c.readonly_ddr.clear(),
                                     lambda t: t >= 20 and t % 5 == 0: sony})
        self.assert_look(1)

    def test_rewrite_refused_then_reset(self):
        self.ticks("1" + "." * 400, {6: lambda c: (c.wr(T.MAIN, [0]), self.refuse_gamma_writer(c)),
                                     9: self.allow, 12: isp_reset,
                                     lambda t: t >= 20 and t % 5 == 0: sony})
        self.assert_look(1)

    def test_stock_while_unpatch_is_refused(self):
        self.ticks("1" + "." * 10 + "0" + "." * 200, {6: self.refuse_gamma_writer, 40: self.allow})
        self.assertEqual(self.cam.avcam_ram(), self.cam.image)
        self.assertEqual(self.cam.rd(T.GAMMA, 96), T.STOCK_GAMMA)

    def test_new_look_while_stock_is_stuck(self):
        self.ticks("1" + "." * 10 + "0...3" + "." * 300, {6: self.refuse_gamma_writer, 40: self.allow,
                                                          lambda t: t % 5 == 0: sony})
        self.assert_look(3)

    def test_constant_interference_is_not_fought(self):
        r = self.ticks("1" + "." * 3000, {lambda t: t % 6 == 0: lambda c: c.wr(T.MAIN, [0])})
        self.assertLess(len(r.mmio_writes), 111 * 45)   # about one attempt per 4 s
        self.assertLessEqual(len(r.out.splitlines()), 22)

    def test_single_overwrite_is_repaired_at_once(self):
        ok = []
        self.ticks("1" + "." * 40, {20: lambda c: c.wr(T.MAIN, [0]),
                                    lambda t: t >= 28: lambda c: ok.append(self.showing(1))})
        self.assertTrue(all(ok))

    def test_stock_after_release_without_sony(self):
        swapped = list(T.STOCK_SEGS)
        swapped[2], swapped[3] = swapped[3], swapped[2]
        before = [self.cam.rd(a, n) for a, n in ((T.GAMMA, 96), (T.MAIN, 9), (T.LV, 6))]
        self.ticks("1" + "." * 10 + "0" + "." * 60, {4: lambda c: c.wr(T.SEGS, swapped),
                                                     11: lambda c: c.wr(T.SEGS, T.STOCK_SEGS)})
        self.assertEqual([self.cam.rd(a, n) for a, n in ((T.GAMMA, 96), (T.MAIN, 9), (T.LV, 6))], before)
        self.assertEqual(self.cam.avcam_ram(), self.cam.image)

    def test_stock_never_overwrites_what_sony_wrote_meanwhile(self):
        """Released, then Sony programs a different white balance, then Stock: keep Sony's values."""
        def wb(c):
            c.wr(T.SEGS, T.STOCK_SEGS)
            c.wr(T.GAMMA, [min(1023, 11 * i) for i in range(96)])
            c.wr(T.MAIN, [1500, 0x1F00, 0x1F80, 0x1F00, 1400, 0x1F80, 0x1F00, 0x1F80, 1450])
        swapped = list(T.STOCK_SEGS)
        swapped[2], swapped[3] = swapped[3], swapped[2]
        self.ticks("1" + "." * 10 + "0..", {4: lambda c: c.wr(T.SEGS, swapped), 11: wb})
        self.assertEqual(self.cam.rd(T.MAIN, 1), [1500])
        self.assertEqual(self.cam.rd(T.GAMMA + 4, 1), [11])

    def test_half_programmed_isp_is_not_ready(self):
        """Right layout but reset gamma / nonsense matrix must keep waiting."""
        def partial(c):
            c.wr(T.SEGS, T.STOCK_SEGS)
            c.wr(T.MAIN, [0, 1, 0, 0, 0, 0, 0, 0, 0])
        r = self.ticks("1" + "." * 200, {6: isp_reset, 9: partial})
        self.assertNotIn("isp ready", r.out)
        self.assertEqual(self.cam.avcam_ram(), self.cam.image)

    def test_baseline_with_other_layout_is_not_kept(self):
        swapped = list(T.STOCK_SEGS)
        swapped[2], swapped[3] = swapped[3], swapped[2]
        self.ticks("A" + "." * 200, {})
        want = self.cam.rd(T.GAMMA, 96)
        self.setUp()
        self.cam.wr(T.SEGS, swapped)
        self.cam.wr(T.GAMMA, [min(1023, 11 * i) for i in range(96)])
        self.ticks("A" + "." * 200, {12: sony})
        self.assertEqual(self.cam.rd(T.GAMMA, 96), want)

    # -- wake-up: Sony programs the ISP only at the first shot ----------------------------------
    def test_look_is_back_before_the_first_shot_after_waking(self):
        for script, n in (("1", 1), ("3", 3)):
            with self.subTest(look=n):
                self.setUp()
                shown = []
                r = self.ticks(script + "." * 100, {20: isp_reset, 20 + 50: lambda c: (shown.append(self.showing(n)),
                                                                                    sony(c), shown.append(self.showing(n)))})
                self.assertEqual(shown, [True, True])        # before, and through, the shot
                self.assertIn("woke up -> look restored", r.out)
                self.assert_look(n)
                T.EXE = self.old

    def test_waking_gives_the_same_registers_as_a_normal_apply(self):
        for ch in "13A":
            with self.subTest(pick=ch):
                self.setUp()
                self.ticks(ch + "." * 60, {})
                want = [self.cam.rd(a, k) for a, k in ((T.GAMMA, 96), (T.SEGS, 9), (T.MAIN, 9), (T.LV, 6))]
                self.setUp()
                self.ticks(ch + "." * 100, {20: isp_reset})
                got = [self.cam.rd(a, k) for a, k in ((T.GAMMA, 96), (T.SEGS, 9), (T.MAIN, 9), (T.LV, 6))]
                self.assertEqual(got, want)
                T.EXE = self.old

    def test_many_sleeps(self):
        r = self.ticks("1" + "." * 3000, {lambda t: t % 300 == 20: isp_reset})
        self.assertEqual(r.out.count("woke up"), 10)
        self.assert_look(1)

    def test_stock_after_waking(self):
        before = [self.cam.rd(a, k) for a, k in ((T.GAMMA, 96), (T.SEGS, 9), (T.MAIN, 9), (T.LV, 6))]
        self.ticks("1" + "." * 80 + "0....", {20: isp_reset})
        self.assertEqual([self.cam.rd(a, k) for a, k in ((T.GAMMA, 96), (T.SEGS, 9), (T.MAIN, 9), (T.LV, 6))], before)
        self.assertEqual(self.cam.avcam_ram(), self.cam.image)

    def test_stock_user_is_never_touched(self):
        r = self.ticks("1....0" + "." * 200, {20: isp_reset})
        self.assertEqual(self.cam.rd(T.SEGS, 9), list(RESET_SEGS))
        self.assertEqual(self.cam.avcam_ram(), self.cam.image)
        self.assertNotIn("woke", r.out)

    def test_any_other_state_is_left_to_sony(self):
        def other_layout(c):
            isp_reset(c)
            c.wr(T.SEGS, [4, 4, 4, 4, 3, 3, 2, 2, 3])
        for bad in (almost_reset, other_layout):
            with self.subTest(state=bad.__name__):
                self.setUp()
                self.ticks("1" + "." * 200, {20: bad})
                self.assertEqual(self.cam.avcam_ram(), self.cam.image)
                self.assertNotEqual(self.cam.rd(T.SEGS, 9), list(T.STOCK_SEGS))
                T.EXE = self.old

    def test_gives_up_programming_if_it_never_lasts(self):
        """A camera that wipes it again and again: after three tries wait for Sony, as before."""
        r = self.ticks("1" + "." * 3000, {lambda t: t % 25 == 20 and t < 2500: isp_reset})
        self.assertLessEqual(r.out.count("woke up"), 4)
        self.setUp()
        self.ticks("1" + "." * 3000, {lambda t: t % 25 == 20 and t < 2000: isp_reset, lambda t: t in (2500, 2600): sony})
        self.assert_look(1)

    COHERENT = (list(T.STOCK_SEGS), list(RESET_SEGS))

    def wake_with(self, script, inject, ticks=None):
        """Wake at tick 20; `inject(cam, n)` runs before register write n. Sony never writes."""
        self.setUp()
        try:
            return self.ticks(script, {20: isp_reset, **(ticks or {})}, on_write=inject)
        finally:
            T.EXE = self.old

    def test_reset_at_every_wakeup_write_without_sony(self):
        """No help from Sony: the look must come back by itself, and Stock must leave a whole layout."""
        for k in range(112, 233):
            for script in ("1" + "." * 250, "1" + "." * 60 + "0" + "." * 60):
                with self.subTest(write=k, stock="0" in script):
                    fired = []

                    def hit(cam, n, k=k):
                        if n == k and not fired:
                            fired.append(1)
                            isp_reset(cam)
                    self.wake_with(script, hit)
                    if "0" not in script:
                        self.assert_look(1)
                    self.assertIn(self.cam.rd(T.SEGS, 9), self.COHERENT)

    def test_lost_segment_write_is_mended(self):
        for i in range(9):
            for lasting in (False, True):
                with self.subTest(word=i, lasting=lasting):
                    lost = []

                    def lose(cam, n, i=i, lasting=lasting):
                        # emulate a store that never arrived, seen when the next one is made
                        if (lasting or len(lost) < 1) and n > 112 and cam.rd(T.SEGS + 4 * i)[0] == T.STOCK_SEGS[i] \
                                and RESET_SEGS[i] != T.STOCK_SEGS[i] and self.n() < 100:
                            lost.append(1)
                            cam.wr(T.SEGS + 4 * i, [RESET_SEGS[i]])
                    self.wake_with("1" + "." * 700, lose)
                    self.assertIn(self.cam.rd(T.SEGS, 9), self.COHERENT)
                    self.assert_look(1)

    STOCK_STATE = [T.STOCK_GAMMA, list(T.STOCK_SEGS)]

    def lose_first_segment(self, until):
        def lose(cam, n):
            if 112 < n <= until and cam.rd(T.SEGS)[0] == T.STOCK_SEGS[0]:
                cam.wr(T.SEGS, [RESET_SEGS[0]])
        return lose

    def test_reset_during_the_rollback_then_stock(self):
        """The rollback itself is hit too: Stock must still end with a complete curve and layout."""
        for k in range(460, 920, 13):
            with self.subTest(write=k):
                lose, fired = self.lose_first_segment(456), []

                def hit(cam, n, k=k):
                    lose(cam, n)
                    if n == k and not fired:
                        fired.append(1)
                        isp_reset(cam)
                self.wake_with("1" + "." * 39 + "0" + "." * 150, hit)
                got = [self.cam.rd(T.GAMMA, 96), self.cam.rd(T.SEGS, 9)]
                on = [[min(0x6C4, 5 + 18 * i) for i in range(96)], list(RESET_SEGS)]
                self.assertIn(got, (self.STOCK_STATE, on))
                self.assertEqual(self.cam.avcam_ram(), self.cam.image)

    def test_lasting_store_failure_is_bounded(self):
        r = self.wake_with("1" + "." * 4000, self.lose_first_segment(10 ** 9))
        self.assertLess(len(r.mmio_writes), 4000)
        self.assertEqual(self.cam.avcam_ram(), self.cam.image)
        self.assertIn("rollback gave up", r.out)
        self.assertLess(len(r.out.splitlines()), 25)
        # the next shot repairs everything
        lose = self.lose_first_segment(10 ** 9)
        self.wake_with("1" + "." * 4000, lambda c, n: lose(c, n) if self.n() < 2900 else None,
                       {3000: sony, 3100: sony})
        self.assert_look(1)

    def test_sony_is_never_overwritten_by_a_rollback(self):
        """Sony programs other values after a failed rollback: they stay, for a look and for Stock."""
        curve = [v // 2 for v in T.STOCK_GAMMA]
        for tick in range(23, 60):
            with self.subTest(tick=tick):
                self.wake_with("1" + "." * 39 + "0" + "." * 100, self.lose_first_segment(456),
                               {tick: lambda c: c.sony_write_gamma(curve)})
                if tick >= 30:
                    self.assertIn(self.cam.rd(T.GAMMA, 96), (curve, T.STOCK_GAMMA))
                self.assertEqual(self.cam.rd(T.SEGS, 9), list(T.STOCK_SEGS))

    def test_sony_cannot_write_into_a_running_rollback(self):
        for k in range(460, 800, 17):
            with self.subTest(write=k):
                lose = self.lose_first_segment(456)

                def hit(cam, n, k=k):
                    lose(cam, n)
                    if n == k:
                        cam.sony_write_gamma([v // 2 for v in T.STOCK_GAMMA])
                self.wake_with("1" + "." * 39 + "0" + "." * 150, hit)
                self.assertEqual([self.cam.rd(T.GAMMA, 96), self.cam.rd(T.SEGS, 9)], self.STOCK_STATE)

    def test_foreign_mixed_layouts_are_left_alone(self):
        for segs in ([4, 4, 4, 3, 3, 3, 2, 4, 2], list(T.STOCK_SEGS[:4]) + list(RESET_SEGS[4:])):
            with self.subTest(segs=segs):
                self.setUp()
                self.ticks("1" + "." * 20 + "0" + "." * 100, {18: lambda c: c.wr(T.SEGS, segs)})
                self.assertEqual(self.cam.rd(T.SEGS, 9), segs)
                T.EXE = self.old

    def test_release_fails_during_a_rollback(self):
        page = (T.FW_LV - T.VA_DELTA) & ~0xFFF
        for start in range(455, 800, 23):
            with self.subTest(write=start):
                lose = self.lose_first_segment(456)

                def hit(cam, n, start=start):
                    lose(cam, n)
                    if n == start:
                        cam.readonly_ddr.add(page)
                self.wake_with("1" + "." * 400, hit, {90: lambda c: c.readonly_ddr.clear(),
                                                      lambda t: t > 200 and t % 20 == 0: sony})
                self.assert_look(1)

    def test_matrix_controls_are_set_like_sony_does(self):
        ctrl = T.MAIN - 12
        self.cam.wr(ctrl, [1, 2, 3])                 # what Sony's code had programmed
        self.ticks("1" + "." * 80, {20: lambda c: (isp_reset(c), c.wr(ctrl, [0, 0, 0]))})
        self.assertEqual(self.cam.rd(ctrl, 3), [1, 2, 3])
        self.assert_look(1)
        self.setUp()                                 # one that does not stick is not accepted
        self.cam.wr(ctrl, [1, 2, 3])
        r = self.ticks("1" + "." * 80, {20: lambda c: (isp_reset(c), c.wr(ctrl, [0, 0, 0]))},
                       on_write=lambda c, n: c.wr(ctrl, [0]) if n > 112 and c.rd(ctrl)[0] == 1 else None)
        self.assertNotIn("woke up", r.out)
        r = self.wake_with("1" + "." * 80, None)     # already right: not written at all
        self.assertFalse([w for w in r.mmio_writes if ctrl <= w[0] < T.MAIN])

    def test_quick_sleeps_do_not_use_up_the_attempts(self):
        ok = []
        self.ticks("1" + "." * 900, {lambda t: t % 90 == 20: isp_reset,
                                     lambda t: t % 90 == 80: lambda c: ok.append(self.showing(1))})
        self.assertEqual(ok, [True] * 10)

    def test_stale_pid_never_kills_a_stranger(self):
        for cmdline, killed in ((b"/usr/bin/im.elf\0", False), (b"", False), (b"/tmp/rx100_isp_test\0stop\0", False),
                                (b"/tmp/other_rx100_isp_test\0hud\0", False),
                                (b"/tmp/rx100_isp_test\0hud-boot\0", True)):
            with self.subTest(cmdline=cmdline):
                kills = []
                self.cam.fs["/tmp/bionz_watch.pid"] = b"628\n"
                self.cam.fs["/proc/628/cmdline"] = cmdline
                p = T.Process(self.cam, ("stop",), False)
                orig = p.svc

                def svc(uc, n, u, p=p, orig=orig):
                    if uc.reg_read(T.A.UC_ARM_REG_R7) == 37:
                        kills.append(uc.reg_read(T.A.UC_ARM_REG_R0))
                        self.cam.fs.pop("/proc/628/cmdline")
                        uc.reg_write(T.A.UC_ARM_REG_R0, 0)
                        return
                    orig(uc, n, u)
                p.svc = svc
                try:
                    p.run()
                except AssertionError as e:   # later /proc scan uses syscalls the emulator lacks
                    self.assertIn("unexpected syscall", str(e))
                self.assertEqual(kills, [628] if killed else [])

    def test_sony_code_unblocked_while_waiting(self):
        r = self.ticks("1" + "." * 300, {20: almost_reset})
        self.assertEqual(self.cam.avcam_ram(), self.cam.image)      # nothing left patched
        self.assertEqual(self.cam.rd(T.SEGS, 9), list(RESET_SEGS))  # and we wrote nothing
        self.assertEqual(r.out.count("isp was reset"), 1)           # log does not grow
        self.assertLess(len(r.out), 400)

    def test_sony_is_slow(self):
        self.ticks("1" + "." * 700, {20: isp_reset, 600: sony})
        self.assert_look(1)

    def test_matrix_late(self):
        self.ticks("1" + "." * 200, {20: isp_reset, 40: lambda c: sony(c, matrix=False)})
        self.assert_look(1)

    def test_new_look_picked_while_waiting(self):
        self.ticks("1" + "." * 40 + "3" + "." * 200, {20: isp_reset, 100: sony})
        self.assert_look(3)

    def test_stock_picked_while_waiting_stays_stock(self):
        self.ticks("1" + "." * 40 + "0" + "." * 200, {20: isp_reset, 100: sony})
        self.assertEqual(self.cam.rd(T.GAMMA, 96), T.STOCK_GAMMA)
        self.assertEqual(self.cam.avcam_ram(), self.cam.image)

    def test_stock_picked_before_reset_is_noticed(self):
        """Stock tone values must not be written into the reset layout."""
        # Reset lands on tick 1; '0' runs on tick 2 before the next sentinel check.
        self.ticks("10", {1: isp_reset})
        self.assertEqual(self.cam.rd(T.GAMMA, 96), [min(0x6C4, 5 + 18 * i) for i in range(96)])
        self.assertEqual(self.cam.avcam_ram(), self.cam.image)

    def test_reset_layout_at_first_apply(self):
        isp_reset(self.cam)
        self.ticks("1" + "." * 200, {30: sony})
        self.assert_look(1)

    def test_repeated_resets_back_off_then_settle(self):
        def flap(cam):
            isp_reset(cam)
        r = self.ticks("1" + "." * 900,
                       {lambda t: t < 500 and t % 25 == 0: flap,
                        lambda t: t % 25 == 5: sony})
        self.assert_look(1)
        self.assertLess(r.out.count("isp was reset"), 12)

    def test_every_reset_moment(self):
        for t in range(1, 32):
            with self.subTest(tick=t):
                self.setUp()
                self.ticks("1" + "." * 120, {t: isp_reset, lambda n, t=t: n > t and n % 5 == 0: sony})
                self.assert_look(1)
                T.EXE = self.old


if __name__ == "__main__":
    unittest.main()

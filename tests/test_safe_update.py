"""safe_update.py against a fake camera, including a lost connection at every single operation."""
import pathlib
import re
import contextlib
import io
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools"))
import safe_update as S  # noqa: E402


def elf(text):
    body = b"hud-boot " + text
    n = 84 + len(body)
    return (b"\x7fELF\x01\x01\x01" + bytes(9)
            + struct.pack("<HHIIIIIHHHHHH", 2, 40, 1, 0x10000, 52, 0, 0, 52, 32, 1, 40, 0, 0)
            + struct.pack("<IIIIIIII", 1, 0, 0x10000, 0x10000, n, n, 5, 4096) + body)


OLD, NEWBIN = elf(b"old program"), elf(b"the new program")


class Lost(Exception):
    pass


class FakeCam:
    stuck = False                                    # the look program ignores `stop`

    def __init__(self):
        self.fs = {S.TARGET: OLD, S.LAUNCHER: b"\x7fELF launcher /tmp/bionz_disable", "/setting/env.txt": b"PATH=x\n",
                   "/setting/mode/dmode": b"3\n", "/setting/kemco.txt": b"warm.mode=0\n",
                   "/tmp/bionz_last.txt": b"12 100\n", S.PIDFILE: b"628\n"}
        self.free, self.t, self.boot = 24080, 1000.0, 200.0
        self.up, self.ops, self.die_at, self.corrupt, self.touched = True, 0, None, None, set()

    def op(self):
        self.ops += 1
        self.t += 0.2
        if self.die_at is not None and self.ops >= self.die_at:
            raise Lost

    def reboot(self):
        self.t += 30
        self.boot = self.t
        self.up = S.DISABLE not in self.fs and S.TARGET in self.fs
        self.die_at = None

    def readFile(self, p):
        self.op()
        return self.fs[p]

    def writeFile(self, p, d):
        self.ops += 1
        self.touched.add(p)
        if self.die_at is not None and self.ops >= self.die_at:
            self.fs[p] = d[:len(d) // 2]        # interrupted upload leaves half a file
            raise Lost
        self.fs[p] = d[:-1] + b"?" if p == self.corrupt else d

    def runShellCommand(self, c):
        self.op()
        cmd, out, rc = c.split('; echo "RC"')[0], "", 0
        if cmd.startswith("if [ -e"):
            out = "IS=yes\n" if cmd.split()[3] in self.fs else "IS=no\n"
        elif cmd == "ps":
            out = " 429 ? im.elf\n" + (" 628 ? rx100_isp_test\n" if self.up else "")
        elif cmd == "cat /proc/uptime":
            out = f"{self.t - self.boot:.2f} 0.00\n"
        elif cmd == "df -k /tmp":
            out = ("Filesystem           1K-blocks      Used Available Use% Mounted on\n"
                   f"/dev/nflasha7            46048     21968     {self.free} 48% /tmp\n")
        elif cmd.startswith("mv -f"):
            _, _, a, b = cmd.split()
            self.fs[b] = self.fs.pop(a)
            self.touched.add(b)
        elif cmd.startswith("rm -f"):
            self.fs.pop(cmd.split()[2], None)
        elif cmd.startswith(f"{S.TARGET} stop"):
            self.up = self.up and self.stuck
        elif not re.match(r"sync|chmod 755|test -x|sleep 1|echo 3 > /proc/sys/vm/drop_caches", cmd):
            raise AssertionError(cmd)
        return f"/ # {c}\r\n{out}RC={rc}\r\n/ # "


class TestSafeUpdate(unittest.TestCase):
    def setUp(self):
        t = tempfile.TemporaryDirectory()
        self.addCleanup(t.cleanup)
        self.root = pathlib.Path(t.name)
        self.cam = FakeCam()
        self.u = self.updater(self.cam, "b")

    def updater(self, cam, name):
        u = S.Updater(cam, self.root / name, say=lambda *_: None, now=lambda: cam.t)
        real = u.prepare
        u.prepare = lambda program=NEWBIN, digest=S.sha(NEWBIN): real(program, digest)
        return u

    def test_full_update_and_rollback(self):
        c, u = self.cam, self.u
        before = dict(c.fs)
        u.prepare(); c.reboot(); u.install()
        self.assertIn(S.DISABLE, c.fs)
        c.reboot(); u.enable(); c.reboot()
        self.assertTrue(c.up)
        self.assertEqual((c.fs[S.TARGET], c.fs[S.PIDFILE]), (NEWBIN, b"0\n"))
        self.assertNotIn(S.NEW, c.fs)
        for p in S.UNCHANGED + ["/tmp/bionz_last.txt"]:
            self.assertEqual(c.fs[p], before[p])
            self.assertNotIn(p, c.touched)
        u.disable(); c.reboot(); u.rollback(); c.reboot(); u.enable(); c.reboot()
        self.assertEqual((c.fs[S.TARGET], c.up), (OLD, True))

    def test_update_in_one_go(self):
        c = self.cam
        self.u.update(NEWBIN, S.sha(NEWBIN))
        self.assertNotIn(S.DISABLE, c.fs)
        c.reboot()
        self.assertEqual((c.fs[S.TARGET], c.up), (NEWBIN, True))
        for p in S.UNCHANGED:
            self.assertNotIn(p, c.touched)

    def test_update_never_replaces_a_running_program(self):
        self.cam.stuck = True
        with self.assertRaisesRegex(S.Stop, "still running"):
            self.u.update(NEWBIN, S.sha(NEWBIN))
        self.assertEqual(self.cam.fs[S.TARGET], OLD)
        self.assertIn(S.DISABLE, self.cam.fs)

    def test_update_connection_lost_at_every_operation(self):
        """A cut leaves a complete program; the documented steps then finish the job."""
        k = 0
        while True:
            k += 1
            cam = FakeCam()
            u = self.updater(cam, f"u{k}")
            cam.die_at = k
            try:
                u.update(NEWBIN, S.sha(NEWBIN))
                break
            except Lost:
                pass
            self.assertIn(cam.fs[S.TARGET], (OLD, NEWBIN), k)
            cam.reboot()
            if S.DISABLE not in cam.fs:              # not started yet, or already done
                self.assertTrue(cam.up)
                continue
            u.install(); cam.reboot(); u.enable(); cam.reboot()
            self.assertEqual((cam.fs[S.TARGET], cam.up), (NEWBIN, True), k)
        self.assertGreater(k, 60)

    def test_steps_refuse_out_of_order(self):
        for step in ("install", "enable", "rollback"):
            with self.assertRaises(S.Stop):
                getattr(self.u, step)()
        self.u.prepare()
        with self.assertRaisesRegex(S.Stop, "still running"):
            self.u.install()
        self.u.prepare()                             # repeating it is harmless
        self.assertEqual(self.cam.fs[S.TARGET], OLD)

    def test_corrupt_upload_is_never_installed(self):
        self.u.prepare(); self.cam.reboot(); self.cam.corrupt = S.NEW
        with self.assertRaisesRegex(S.Stop, "did not verify"):
            self.u.install()
        self.assertEqual(self.cam.fs[S.TARGET], OLD)

    def test_changed_launcher_blocks_update(self):
        self.u.prepare(); self.cam.reboot(); self.cam.fs[S.LAUNCHER] = b"other"
        with self.assertRaisesRegex(S.Stop, "changed"):
            self.u.install()

    def test_enable_needs_install_and_a_real_restart(self):
        c, u = self.cam, self.u
        u.prepare(); c.reboot()
        with self.assertRaisesRegex(S.Stop, "nothing verified"):
            u.enable()
        u.install()
        with self.assertRaisesRegex(S.Stop, "not been restarted"):
            u.enable()
        c.t += 3600                                  # waiting is not restarting
        with self.assertRaisesRegex(S.Stop, "not been restarted"):
            u.enable()
        c.reboot(); c.t += 5000                      # longer on than before, but restarted
        u.enable()

    def test_enable_rechecks_everything(self):
        for path, val, why in ((S.TARGET, NEWBIN[:-1], "changed after"), (S.PIDFILE, b"675\n", "process number"),
                               (S.LAUNCHER, b"x", "changed since")):
            with self.subTest(path=path):
                cam = FakeCam()
                u = self.updater(cam, why.replace(" ", ""))
                u.prepare(); cam.reboot(); u.install(); cam.reboot()
                cam.fs[path] = val
                with self.assertRaisesRegex(S.Stop, why):
                    u.enable()
                self.assertIn(S.DISABLE, cam.fs)

    def test_only_the_complete_tested_program_is_accepted(self):
        for data in (b"\x7fELF", NEWBIN[:-1], NEWBIN[:60], b"", elf(b"heal-test")):
            for digest in (S.sha(NEWBIN), S.sha(data)):
                with self.assertRaises(S.Stop):
                    self.u.prepare(data, digest)
        self.assertFalse(self.cam.touched)
        self.u.prepare(); self.cam.reboot()
        (self.root / "b/new_program").write_bytes(NEWBIN[:-1])
        with self.assertRaisesRegex(S.Stop, "damaged"):
            self.u.install()

    def test_real_build_passes_the_program_check(self):
        real = pathlib.Path(S.TOOLS.parent / "build/rx100_isp_test").read_bytes()
        S.check_program(real, "x")
        for cut in (1, 100, len(real) // 2):
            with self.assertRaises(S.Stop):
                S.check_program(real[:-cut], "x")
        with self.assertRaises(S.Stop):
            S.check_program((S.TOOLS.parent / "build/rx100_heal_test").read_bytes(), "x")

    def test_full_or_unknown_camera_is_left_alone(self):
        self.u.prepare(); self.cam.reboot(); self.cam.free = 100
        with self.assertRaisesRegex(S.Stop, "free space"):
            self.u.install()
        self.cam.free = 24080
        self.cam.fs[S.TARGET] = b"something else"
        with self.assertRaisesRegex(S.Stop, "neither"):
            self.u.install()
        self.u.rollback(); self.cam.reboot(); self.u.enable()     # the way back always works
        self.assertEqual(self.cam.fs[S.TARGET], OLD)

    def test_help_runs(self):
        r = subprocess.run([sys.executable, S.__file__, "--help"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        for step in S.STEPS:
            self.assertIn(step, r.stdout)

    def test_real_command_line(self):
        """Every step through main(), with only the USB connection replaced."""
        import bringup
        import deploy_hud
        cam = self.cam
        prog = self.root / "prog"
        prog.write_bytes(NEWBIN)
        unmounts = []

        @contextlib.contextmanager
        def adapter(_dir):
            yield cam

        def run(step, *more):
            argv = ["safe_update.py", step, "--pmca-dir", "x", "--backup-dir", str(self.root / "cli"), *more]
            err = io.StringIO()
            with mock.patch.object(sys, "argv", argv), mock.patch.object(bringup, "PmcaSenserAdapter", adapter), \
                    mock.patch.object(deploy_hud, "unmount_sony_volumes", lambda: unmounts.append(1)), \
                    mock.patch.object(S.time, "sleep"), mock.patch.object(S.time, "time", lambda: cam.t), \
                    mock.patch.object(S.Updater.__init__, "__defaults__", (lambda *_: None, lambda: cam.t)), \
                    contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
                return S.main(), err.getvalue()

        self.assertEqual(run("install")[0], 1)                       # nothing prepared
        self.assertEqual(run("prepare", "--program", str(prog), "--sha256", S.sha(NEWBIN)), (0, ""))
        for step in ("install", "enable", "check", "disable", "rollback", "enable"):
            if step != "check":
                cam.reboot()
            self.assertEqual(run(step), (0, ""), step)
        cam.reboot()
        self.assertEqual((cam.fs[S.TARGET], cam.up), (OLD, True))
        cam.ops, cam.die_at = 0, 1
        rc, err = run("check")
        self.assertEqual(rc, 1)
        self.assertIn("connection or file error", err)
        self.assertEqual(len(unmounts), 18)                          # before and after, even on failure

    def test_second_update_later(self):
        c, u = self.cam, self.u
        u.prepare(); c.reboot(); u.install(); c.reboot(); u.enable(); c.reboot()
        v = self.updater(c, "second")
        v.prepare(); c.reboot(); v.install(); c.reboot(); v.enable(); c.reboot()
        self.assertTrue(c.up)

    def test_connection_lost_at_every_operation(self):
        """Whenever USB dies, only a complete old or new program can start, and repeating works."""
        n = 0
        order = ("prepare", "install", "enable", "disable", "rollback")
        for step in order:
            k = 1
            while True:
                cam = FakeCam()
                u = self.updater(cam, f"{step}{k}")
                for s in order[:order.index(step)]:
                    getattr(u, s)(); cam.reboot()
                cam.ops, cam.die_at = 0, k
                try:
                    getattr(u, step)()
                    break
                except Lost:
                    pass
                n += 1
                for boot in (False, True):           # state right now and after a restart
                    if boot:
                        cam.reboot()
                    self.assertIn(cam.fs[S.TARGET], (OLD, NEWBIN), (step, k))
                    for p in S.UNCHANGED:
                        self.assertNotIn(p, cam.touched)
                cam.die_at = None
                if step in ("install", "rollback"):
                    self.assertFalse(cam.up)
                if step == "enable" and S.DISABLE not in cam.fs:
                    self.assertTrue(cam.up)          # lost after the switch: already done
                    k += 1
                    continue
                getattr(u, step)()
                for s in order[order.index(step) + 1:]:
                    cam.reboot(); getattr(u, s)()
                cam.reboot(); u.enable(); cam.reboot()
                self.assertEqual((cam.fs[S.TARGET], cam.up), (OLD, True))
                k += 1
        self.assertGreater(n, 80)


if __name__ == "__main__":
    unittest.main()

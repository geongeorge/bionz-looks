#!/usr/bin/env python3
"""Offline tests for the camera check and the installer's model gate."""
import pathlib
import sys
import tempfile
import unittest
from unittest import mock

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import bringup
import check_camera as cc
import deploy_hud
import scan_firmware

KEMCO = {"DSC-RX100": b"memrsv=32K@0x80000000 memrsv=0xF80000@0x82D90000\n",
         "DSC-RX100M2": b"memrsv=32K@0x80000000 memrsv=0xFF4000@0x82D90000\n",
         "DSC-RX100M3": b"memrsv=0x13B1000@0x82D90000\n",
         "DSC-RX100M4": b"memrsv=0x14F1000@0x82D90000\n",
         "DSC-RX100M5": b"memrsv=0x15F1000@0x82D90000\n"}


class Cam:
    """Any method that could change the camera is missing, so using one fails the test."""

    def __init__(self, model):
        self.base, sigs = cc.PROFILES[model]
        self.kemco, self.reads, self.cmds = KEMCO[model], [], []
        self.mem = {0: b"\x28\xf0\x8f\xe2ORIL" + bytes(8), **{off: sig for off, sig in sigs.values()}}

    def readFile(self, path):
        assert path == cc.KEMCO
        return self.kemco

    def runShellCommand(self, cmd):
        self.cmds.append(cmd)
        return "ok"

    def readMemory(self, addr, n):
        self.reads.append(addr)
        return self.mem[addr - self.base][:n]


class TestDeepCheck(unittest.TestCase):
    def test_match(self):
        for model in cc.PROFILES:
            cam = Cam(model)
            ok, lines = cc.deep_check(cam, model)
            self.assertTrue(ok, lines)
            self.assertEqual(tuple(cam.cmds), cc.READ_ONLY_COMMANDS)

    def test_shell_noise_is_removed(self):
        raw = '[ 1.0] x\r\nash: no tty\r\n/usr # df -k; echo __BL_""DONE__\r\nUsed 5%\r\n/tmp # 1\r\n__BL_DONE__\r\n'
        self.assertEqual(cc.shell_output(raw), "Used 5%\n/tmp # 1")
        self.assertEqual(cc.shell_output("ok"), "ok")

    def test_wrong_function_is_reported(self):
        cam = Cam("DSC-RX100")
        cam.mem[0x277D1C] = bytes(32)
        ok, lines = cc.deep_check(cam, "DSC-RX100")
        self.assertFalse(ok)
        self.assertTrue(any("matrix_main_writer: DIFFERENT 0000" in x for x in lines))

    def test_unexpected_memory_layout_is_never_read(self):
        for kemco in (b"", b"memrsv=0x100000@0x82D90000"):
            cam = Cam("DSC-RX100")
            cam.kemco = kemco
            self.assertFalse(cc.deep_check(cam, "DSC-RX100")[0])
            self.assertEqual(cam.reads, [])

    def test_wrong_program_stops_after_header(self):
        cam = Cam("DSC-RX100")
        cam.mem[0] = bytes(16)
        self.assertFalse(cc.deep_check(cam, "DSC-RX100")[0])
        self.assertEqual(len(cam.reads), 1)


class TestReport(unittest.TestCase):
    def run_main(self, model, *args, adapter=None):
        with tempfile.TemporaryDirectory() as d:
            out = pathlib.Path(d) / "r.txt"
            with mock.patch.object(sys, "argv", ["x", "-o", str(out), *args]), \
                    mock.patch.object(cc, "identify", **model), \
                    mock.patch.object(deploy_hud, "unmount_sony_volumes"), \
                    mock.patch.object(bringup, "PmcaSenserAdapter", adapter or mock.Mock(side_effect=AssertionError)):
                return cc.main(), out.read_text()

    def test_answers(self):
        for model, words in (("DSC-RX100M2", "Supported on"), ("DSC-RX100", "best candidate"), ("DSC-RX100M4", "looks possible"), ("NEX-6", "recipe-lab"),
                             ("DSC-RX100M5A", "signed"), ("DSC-RX100M6", "signed"), ("FOO", "Do not run the installer")):
            rc, text = self.run_main({"return_value": (model, "1.10")})
            self.assertEqual(rc, 0)
            self.assertIn(words, text)

    def test_deep_is_refused_without_a_profile(self):
        rc, text = self.run_main({"return_value": ("DSC-RX100M5A", "1.00")}, "--deep")
        self.assertIn("not available", text)

    def test_deep(self):
        adapter = mock.MagicMock()
        adapter.return_value.__enter__.return_value = Cam("DSC-RX100")
        adapter.return_value.__exit__.return_value = False
        rc, text = self.run_main({"return_value": ("DSC-RX100", "1.10")}, "--deep", adapter=adapter)
        self.assertIn("all functions found", text)
        self.assertEqual(adapter.call_args.kwargs, {"require_model": "DSC-RX100"})

    def test_errors_still_make_a_report(self):
        rc, text = self.run_main({"side_effect": OSError("no usb")})
        self.assertEqual(rc, 1)
        self.assertIn("no usb", text)


class TestInstallerGate(unittest.TestCase):
    def test_model_names(self):
        bringup.check_model("DSC-RX100M2\0", "DSC-RX100M2")
        for other in ("DSC-RX100", "DSC-RX100M3", "DSC-RX100M2A", ""):
            with self.assertRaises(bringup.BringupError):
                bringup.check_model(other, "DSC-RX100M2")

    def deploy(self, probe, *args):
        cam = mock.MagicMock()
        cam.runShellCommand.return_value = ""
        with tempfile.TemporaryDirectory() as d, \
                mock.patch.object(bringup, "PmcaSenserAdapter") as adapter, \
                mock.patch.object(bringup, "probe_ddr", side_effect=probe), \
                mock.patch.object(deploy_hud, "unmount_sony_volumes"), mock.patch.object(deploy_hud.time, "sleep"):
            adapter.return_value.__enter__.return_value = cam
            adapter.return_value.__exit__.return_value = False
            for f in ("rx100_isp_test", "bionz_im_launcher"):
                (pathlib.Path(d) / f).write_bytes(b"x")
            try:
                deploy_hud.main(["--build-dir", d, "--backup-dir", d, *args])
            except bringup.BringupError:
                pass
        return adapter.call_args.kwargs["require_model"], cam

    def test_wrong_firmware_is_untouched(self):
        for args in ((), ("--install-persist",)):
            model, cam = self.deploy(bringup.BringupError("mismatch"), *args)
            self.assertEqual(model, "DSC-RX100M2")
            cam.writeFile.assert_not_called()
            cam.runShellCommand.assert_not_called()

    def test_right_camera_installs_and_undo_is_never_blocked(self):
        self.deploy(None)[1].writeFile.assert_called()
        model, cam = self.deploy(AssertionError("must not probe"), "--stop")
        self.assertIsNone(model)
        cam.runShellCommand.assert_called()


class TestScan(unittest.TestCase):
    def test_finds_functions_even_when_call_addresses_moved(self):
        sig = bytearray(bringup.WRITER_SIGNATURES["gamma_writer"][1])
        sig[12], sig[14] = 0x79, 0x22  # inside the BL
        hits = scan_firmware.scan(bytes(100) + bytes(sig))
        self.assertEqual(hits["gamma_writer"], [100])
        self.assertEqual(hits["lut3d_writer"], [])


if __name__ == "__main__":
    unittest.main()

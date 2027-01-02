#!/usr/bin/env python3
"""Offline tests for the firmware updater. No camera and no Sony files needed."""
import hashlib
import pathlib
import sys
import tempfile
import unittest
from unittest import mock

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import bringup
import update_firmware as uf

FDAT = bytes(range(256)) * 400


class Cam:
    def __init__(self, old="1.00", new="1.10", guard=None, fail_at=None):
        self.versions, self.guard, self.fail_at, self.calls, self.got = (old, new), guard, fail_at, [], b""

    def init(self):
        self.calls.append("init")

    def checkGuard(self, f, size):
        if self.guard:
            raise Exception(self.guard)
        assert f.read() == FDAT and size == len(FDAT)
        self.calls.append("guard")

    def getFirmwareVersion(self):
        return self.versions

    def switchMode(self):
        self.calls.append("switch")

    def writeFirmware(self, f, size):
        self.calls.append("write")
        while len(self.got) < size:
            if self.fail_at and len(self.got) >= self.fail_at:
                raise OSError("USB")
            self.got += f.read(4096)

    def complete(self):
        self.calls.append("complete")


class TestUpdate(unittest.TestCase):
    def start(self, cam, model="DSC-RX100", answer="UPDATE"):
        return uf.start_update_mode(cam, model, "DSC-RX100", FDAT, ask=lambda _: answer)

    def test_normal_update(self):
        cam = Cam()
        self.assertTrue(self.start(cam))
        uf.write(cam, FDAT)
        self.assertEqual(cam.got, FDAT)
        self.assertEqual(cam.calls, ["init", "init", "guard", "switch", "init", "guard", "write", "complete"])

    def test_nothing_is_started_when_it_should_not(self):
        for cam, kw in ((Cam(), {"model": "DSC-RX100M2"}), (Cam(new="1.00"), {}), (Cam(guard="Low battery"), {})):
            with self.assertRaises(Exception):
                self.start(cam, **kw)
            self.assertNotIn("switch", cam.calls)
        for cam, kw in ((Cam(old="1.10"), {}), (Cam(), {"answer": "y"})):
            self.assertFalse(self.start(cam, **kw))
            self.assertNotIn("switch", cam.calls)

    def test_wrong_file_is_not_written_in_update_mode(self):
        for cam in (Cam(new="2.00"), Cam(guard="Invalid model")):
            with self.assertRaises(Exception):
                uf.write(cam, FDAT)
            self.assertNotIn("write", cam.calls)

    def test_interrupted_update_says_how_to_go_on_and_never_completes(self):
        cam = Cam(fail_at=30000)
        with self.assertRaisesRegex(bringup.BringupError, "same command again"):
            uf.write(cam, FDAT)
        self.assertNotIn("complete", cam.calls)
        again = Cam()
        uf.write(again, FDAT)
        self.assertEqual(again.got, FDAT)

    def test_only_sonys_exact_file(self):
        exe = b"MZ" + uf.UFU_MAGIC + b"firmware"
        entry = ("DSC-RX100", "https://example.invalid/Update.exe", hashlib.sha256(exe).hexdigest())
        with tempfile.TemporaryDirectory() as d, mock.patch.dict(uf.CAMERAS, rx100=entry):
            f = pathlib.Path(d) / "Update.exe"
            f.write_bytes(exe)
            self.assertEqual(uf.load_firmware("rx100", pathlib.Path(d)), uf.UFU_MAGIC + b"firmware")
            f.write_bytes(exe + b"x")
            with self.assertRaisesRegex(bringup.BringupError, "not Sony's file"):
                uf.load_firmware("rx100", pathlib.Path(d))


if __name__ == "__main__":
    unittest.main()

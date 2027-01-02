#!/usr/bin/env python3
"""Update an RX100 or RX100 II to Sony's firmware 1.10 from a Mac. Read docs/UPDATE_FIRMWARE.md first.

    update_firmware.py rx100       original RX100 (DSC-RX100)
    update_firmware.py rx100m2     RX100 II (DSC-RX100M2)

Installs Sony's own, unchanged firmware with the same USB commands Sony's updater uses. An interrupted update can
leave a camera that does not start. If it stops, run the same command again with the camera still in update mode.
"""
from __future__ import annotations

import argparse
import hashlib
import io
import sys
import time
import urllib.request
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS))
import bringup  # noqa: E402

VERSION = "1.10"
CAMERAS = {  # model, Sony's Windows updater, its SHA-256
    "rx100": ("DSC-RX100", "https://di.update.sony.net/IMT/Update_DSCRX100V110.exe",
              "7fc73ad23f5e1872feab55b4baa774b969adb52775bba5a2365d15035bffa155"),
    "rx100m2": ("DSC-RX100M2", "https://di.update.sony.net/IMT/Update_DSCRX100M2V110.exe",
                "0621fe4cce53c80497fbae3647ed6da1b621c9b12d6c423a4100f3271d630e5f"),
}
UFU_MAGIC = b"\x89UFU\r\n\x1a\n"
# The camera goes quiet for up to 17 seconds while it writes. Sony-PMCA-RE gives up after 5, which stopped our first
# update at 30%.
USB_TIMEOUT_MS = 120_000
AGAIN = ("Leave the battery in. Unplug only the USB cable, plug it straight into the computer (no hub) and run the same "
         "command again.")


def load_firmware(camera: str, folder: Path) -> bytes:
    """The firmware inside Sony's updater, downloaded if needed. Refuses any file that is not exactly Sony's."""
    _, url, sha = CAMERAS[camera]
    path = folder / url.rsplit("/", 1)[1]
    if not path.is_file():
        print(f"Downloading {url}")
        try:
            with urllib.request.urlopen(url, timeout=60) as r:
                data = r.read()
        except OSError as e:
            raise bringup.BringupError(f"Download failed ({e}). Open {url} in a browser, move the file to "
                                       f"{folder.resolve()} and run this again.") from e
    else:
        data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != sha:
        raise bringup.BringupError(f"{path.name} is damaged or not Sony's file. Delete it and run this again.")
    if not path.is_file():
        path.write_bytes(data)
    return data[data.index(UFU_MAGIC):]


class Progress(io.BytesIO):
    """Prints how much of the firmware was sent."""

    def __init__(self, data: bytes):
        super().__init__(data)
        self.size, self.shown = len(data), 0

    def read(self, n=-1):
        out = super().read(n)
        pct = self.tell() * 100 // self.size
        if pct >= self.shown + 5:
            self.shown = pct - pct % 5
            print(f"  {self.shown}%", flush=True)
        return out


def check(cam, fdat: bytes) -> tuple[str, str]:
    """Let the camera itself check battery, memory card, model and file. Returns (old, new) version."""
    cam.init()
    cam.checkGuard(io.BytesIO(fdat), len(fdat))
    old, new = cam.getFirmwareVersion()
    if new != VERSION:
        raise bringup.BringupError(f"The camera reads this file as version {new}, not {VERSION}. Nothing was written.")
    return old, new


def start_update_mode(cam, model: str, want: str, fdat: bytes, ask=input) -> bool:
    """Camera in normal USB mode. Returns False if there is nothing to do."""
    if model != want:
        raise bringup.BringupError(f"This is a {model}, not a {want}. Nothing was written.")
    cam.init()
    if cam.getFirmwareVersion()[0] == VERSION:
        print(f"Already on {VERSION}. Nothing to do.")
        return False
    old, new = check(cam, fdat)
    print(f"{model}: {old} -> {new}. Battery full, memory card out, cable straight into the computer?")
    if ask("Type UPDATE to start: ").strip() != "UPDATE":
        print("Stopped. Nothing was written.")
        return False
    cam.switchMode()
    print("Look at the camera: if it asks to reset, choose yes. Then do not touch it. A dark screen is normal.")
    return True


def write(cam, fdat: bytes) -> None:
    """Camera in update mode."""
    old, new = check(cam, fdat)
    print(f"Writing {old} -> {new}. This takes a few minutes and can pause for a while. Do not touch the camera.")
    try:
        cam.writeFirmware(Progress(fdat), len(fdat))
        cam.complete()
    except BaseException as e:
        raise bringup.BringupError(f"The update stopped before the end ({type(e).__name__}: {e}).\n{AGAIN}") from e
    print(f"Done. The camera restarts by itself. Then check MENU > Setup > Version: it should say {VERSION}.")


def update(camera: str, folder: Path, pmca_dir: Path) -> None:
    sys.path.insert(0, str(pmca_dir))
    try:
        from pmca import firmware
        from pmca.commands.usb import importDriver, listDevices
        from pmca.usb.driver.generic import libusb
        from pmca.usb.sony import SonyExtCmdCamera, SonyExtCmdDevice, SonyUpdaterCamera, SonyUpdaterDevice
    except ImportError as e:
        raise bringup.BringupError(f"Cannot load Sony-PMCA-RE from {pmca_dir}: {e}") from e

    original = libusb.UsbBackend.__init__

    def patient(self, device):
        original(self, device)
        self.dev.default_timeout = USB_TIMEOUT_MS
    libusb.UsbBackend.__init__ = patient

    dat = io.BytesIO(load_firmware(camera, folder))
    offset, size = firmware.readDat(dat)
    fdat = dat.getvalue()[offset:offset + size]

    from deploy_hud import unmount_sony_volumes
    unmount_sony_volumes()
    with importDriver("libusb") as driver:
        devices = list(listDevices(driver, quiet=True))
        if len(devices) != 1:
            raise bringup.BringupError(f"Found {len(devices)} Sony cameras, expected 1. Turn the camera on, set USB "
                                       "Connection to Mass Storage, check the cable, and run this with sudo.")
        device = devices[0]
        if isinstance(device, SonyExtCmdDevice):
            model = SonyExtCmdCamera(device).getCameraInfo().modelName.strip("\0 ")
            if not start_update_mode(SonyUpdaterCamera(device), model, CAMERAS[camera][0], fdat):
                return
            device = None
            for _ in range(120):
                time.sleep(0.5)
                try:
                    found = list(listDevices(driver, quiet=True))
                except Exception:  # the camera is restarting
                    continue
                if len(found) == 1 and isinstance(found[0], SonyUpdaterDevice):
                    device = found[0]
                    break
        if not isinstance(device, SonyUpdaterDevice):
            raise bringup.BringupError("The camera is not in update mode yet, so nothing was written. If it asks to "
                                       "reset, choose yes, wait 10 seconds and run the same command again.")
        write(SonyUpdaterCamera(device), fdat)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("camera", choices=sorted(CAMERAS))
    ap.add_argument("--folder", type=Path, default=Path("."), help="where Sony's updater is kept")
    ap.add_argument("--pmca-dir", type=Path, default=bringup.default_pmca_dir())
    a = ap.parse_args()
    if sys.platform == "win32":
        print("On Windows, use Sony's own updater: " + CAMERAS[a.camera][1], file=sys.stderr)
        return 1
    try:
        update(a.camera, a.folder, a.pmca_dir)
        return 0
    except Exception as e:  # USB errors from the PMCA tools are plain Exceptions
        print(f"STOPPED: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

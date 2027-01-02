#!/usr/bin/env python3
"""Is my Sony camera supported by bionz-looks? Read-only: nothing is installed or changed.

    check_camera.py            ask the camera for its model and firmware, print the answer
    check_camera.py --deep     also look for the functions bionz-looks needs in the camera's memory.
                               Only for models listed in PROFILES. Switches the camera to Sony's USB
                               service mode until it is unplugged and restarted.

Both write camera-report.txt, to attach to a GitHub issue. The serial number is never included.
"""
from __future__ import annotations

import argparse
import platform
import re
import sys
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS))
import bringup  # noqa: E402

RECIPE_LAB = "Not supported by bionz-looks. Another free project runs on it: https://github.com/voxivoid/recipe-lab-sony-pmca"
POSSIBLE = ("Not supported yet, but a version for it looks possible: Sony's 2.00 firmware has the functions we need. "
            "Please run this again with --deep and send the report.")
SIGNED = "Not possible today: this model only accepts software signed by Sony."
SAME_CHIP = ("Not supported yet. It has the same chip family as the RX100 II, so a port may be possible. "
             "Please send the report.")

# Firmware facts: docs/SUPPORTED_CAMERAS.md
VERDICTS = {
    "DSC-RX100": "Not supported yet, but the best candidate: its 1.10 firmware has the same tone and color "
                 "functions as the RX100 II. Please run this again with --deep and send the report.",
    "DSC-RX100M2": "Supported on firmware 1.10. Follow the README to install.",
    "DSC-RX100M3": POSSIBLE, "DSC-RX100M4": POSSIBLE, "DSC-RX100M5": POSSIBLE,
    "DSC-RX100M5A": SIGNED, "DSC-RX100M6": SIGNED, "DSC-RX100M7": SIGNED, "DSC-RX100M7A": SIGNED,
    "NEX-5R": RECIPE_LAB, "NEX-5T": RECIPE_LAB, "NEX-6": RECIPE_LAB,
    **{m: SAME_CHIP for m in ("DSC-RX1", "DSC-RX1R", "DSC-QX10", "DSC-QX100", "DSC-HX20V", "DSC-HX50", "DSC-HX50V",
                              "DSC-HX300", "DSC-WX300", "NEX-3N", "NEX-5N", "NEX-7", "NEX-F3", "SLT-A37", "SLT-A57",
                              "SLT-A58", "SLT-A65", "SLT-A65V", "SLT-A77", "SLT-A77V", "SLT-A99", "SLT-A99V")},
}
UNKNOWN = "Not supported, and not looked at yet. Please send the report. Do not run the installer."

# The RX100 III, IV and V set the spacing of the tone curve's 96 points with this function.
GAMMA_SPACING_BIONZ_X = bytes.fromhex("70b50d4600f5aa360fcd943634460fc40fcd0fc42b68236070bd")

# Where av-cam sits in memory, and the first bytes of each function we need, taken from Sony's last firmware for
# each model (1.10 for the RX100 and RX100 II, 2.00 for the others). av-cam's own header says it runs at
# base - 0x40000000 on the III, IV and V, and at base + 0x40000000 on the older two.
PROFILES = {
    "DSC-RX100M2": (bringup.AVCAM_DEFAULT_PA, bringup.WRITER_SIGNATURES),
    "DSC-RX100": (0x83431000, {
        "gamma_writer": (0x0035FD60, bytes.fromhex(
            "10b50168ff2204460748813279f600fd6068064c0ec80ec40ec80ec40ec80ec4")),
        "matrix_main_writer": (0x00277D1C, bringup.WRITER_SIGNATURES["matrix_main_writer"][1]),
        "matrix_lv_writer": (0x00276AB4, bringup.WRITER_SIGNATURES["matrix_lv_writer"][1]),
    }),
    "DSC-RX100M3": (0x83541000, {
        "gamma_writer": (0x005EB422, bytes.fromhex("00f5a8304ff4c07200f5407016f0fbbe")),
        "gamma_spacing_writer": (0x005EB432, GAMMA_SPACING_BIONZ_X),
        "matrix_writer": (0x005EB5EE, bytes.fromhex(
            "70b50c4605466df7c1fd2178fff761ff28466df7bbfd6178fff769ff28466df7")),
    }),
    "DSC-RX100M4": (0x83541000, {
        "gamma_writer": (0x006B4032, bytes.fromhex("00f5a8304ff4c07200f5407018f0bbbe")),
        "gamma_spacing_writer": (0x006B4042, GAMMA_SPACING_BIONZ_X),
        "matrix_writer": (0x006B41FE, bytes.fromhex(
            "70b50c46054663f7f7ff2178fff761ff284663f7f1ff6178fff769ff284663f7")),
    }),
    "DSC-RX100M5": (0x83541000, {
        "gamma_writer": (0x00748B76, bytes.fromhex("00f5a8304ff4c07200f5407003f051bb")),
        "gamma_spacing_writer": (0x00748B86, GAMMA_SPACING_BIONZ_X),
        "matrix_writer": (0x0070E7B6, bytes.fromhex(
            "70b50c46054673f749fe2178fff761ff284673f743fe6178fff769ff284673f7")),
    }),
}

KEMCO = "/setting/kemco.txt"
READ_ONLY_COMMANDS = (
    "uname -a",
    "mount",
    "df -k",
    # The camera's interface runs as many threads with the same map: the first one is enough
    "for p in /proc/[0-9]*; do if grep -q /dev/stream $p/maps 2>/dev/null; then "
    "grep -e /dev/stream -e libObj.so $p/maps; break; fi; done",
)


def verdict(model: str) -> str:
    return VERDICTS.get(model, UNKNOWN)


def reserved_memory(kemco: str) -> list[tuple[int, int]]:
    """(start, end) of every memory range the camera's own boot settings reserve, e.g. 0xF80000@0x82D90000."""
    return [(int(a, 16), int(a, 16) + int(n, 16))
            for n, a in re.findall(r"\bmemrsv=(0x[0-9A-Fa-f]+)@(0x[0-9A-Fa-f]+)", kemco)]


def shell_output(raw: str) -> str:
    """What the command printed, without the shell's greeting, prompt and end marker."""
    text = re.sub(r"(?s)^.*?# [^\n]*DONE__\n", "", raw.replace("\r", ""), count=1)
    return text.replace("__BL_DONE__", "").strip()


def deep_check(cam, model: str) -> tuple[bool, list[str]]:
    """Reads only. Returns (everything found, report lines)."""
    base, sigs = PROFILES[model]
    kemco = cam.readFile(KEMCO).decode("latin1")
    lines = [f"--- {KEMCO}", "\n".join(x for x in kemco.strip().splitlines() if not x.startswith("secgrp="))]
    for cmd in READ_ONLY_COMMANDS:
        lines += [f"--- {cmd}", shell_output(cam.runShellCommand(cmd))]
    lines.append("--- functions in memory")
    end = base + max(off + len(sig) for off, sig in sigs.values())
    # Reading an address with nothing behind it can hang a camera, so ask its own settings first.
    if not any(a <= base and end <= b for a, b in reserved_memory(kemco)):
        return False, lines + ["memory layout differs from the expected one; memory was not read"]
    head = cam.readMemory(base, 16)
    if head[4:8] != bringup.ORIL_MAGIC:
        return False, lines + [f"camera program not at {base:#x}: {head.hex()}"]
    ok = True
    for name, (off, sig) in sigs.items():
        got = cam.readMemory(base + off, len(sig))
        same = got[2:] == sig[2:] and got[:2] in (sig[:2], bringup.THUMB_BX_LR)
        ok &= same
        lines.append(f"{name}: {'found' if same else 'DIFFERENT ' + got.hex()}")
    return ok, lines


def identify(pmca_dir: Path) -> tuple[str, str]:
    """Model and firmware version, asked in the camera's normal USB mode. The serial number is dropped."""
    sys.path.insert(0, str(pmca_dir))
    try:
        from pmca.commands.usb import importDriver, listDevices
        from pmca.usb.sony import SonyExtCmdCamera, SonyExtCmdDevice, SonyUpdaterCamera
    except ImportError as e:
        raise bringup.BringupError(f"Cannot load Sony-PMCA-RE from {pmca_dir}: {e}") from e
    with importDriver(None if sys.platform == "win32" else "libusb") as driver:
        devices = list(listDevices(driver, quiet=True))
        if len(devices) != 1:
            raise bringup.BringupError(
                f"Found {len(devices)} Sony cameras, expected 1. Check the cable, turn the camera on, set USB "
                "Connection to Mass Storage, and on Mac or Linux run this with sudo. If you just ran --deep, wait "
                "10 seconds and try again, or restart the camera.")
        if not isinstance(devices[0], SonyExtCmdDevice):
            raise bringup.BringupError(bringup.REPLUG)
        model = SonyExtCmdCamera(devices[0]).getCameraInfo().modelName.strip("\0 ")
        try:
            updater = SonyUpdaterCamera(devices[0])
            updater.init()
            firmware = updater.getFirmwareVersion()[0]
        except Exception as e:  # not every model answers this; the model name is what matters
            firmware = f"unknown ({type(e).__name__})"
        return model, firmware


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--pmca-dir", type=Path, default=bringup.default_pmca_dir())
    ap.add_argument("--deep", action="store_true")
    ap.add_argument("-o", "--output", type=Path, default=Path("camera-report.txt"))
    a = ap.parse_args()

    from deploy_hud import unmount_sony_volumes
    report, rc = ["bionz-looks camera report", f"computer: {platform.system()} {platform.machine()}"], 0
    try:
        unmount_sony_volumes()
        model, firmware = identify(a.pmca_dir)
        report += [f"model: {model}", f"firmware: {firmware}", f"answer: {verdict(model)}"]
        print("\n".join(report[2:]))
        if a.deep and model not in PROFILES:
            report.append("deep check: not available for this model")
            print(report[-1])
        elif a.deep:
            with bringup.PmcaSenserAdapter(a.pmca_dir, require_model=model) as cam:
                ok, lines = deep_check(cam, model)
            report += [f"deep check: {'all functions found' if ok else 'NOT a match'}"] + lines
            print(f"deep check: {'all functions found' if ok else 'NOT a match'}")
    except Exception as e:  # USB errors from the PMCA tools are plain Exceptions
        report.append(f"error: {type(e).__name__}: {e}")
        print(report[-1], file=sys.stderr)
        rc = 1
    a.output.write_text("\n".join(report) + "\n", encoding="utf-8")
    print(f"\nReport saved to {a.output.resolve()}. Nothing was installed or changed on the camera.")
    if a.deep:
        print("Unplug USB, turn the camera off, take the battery out for 10 seconds, then start it again.")
    return rc


if __name__ == "__main__":
    raise SystemExit(main())

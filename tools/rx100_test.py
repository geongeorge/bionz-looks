#!/usr/bin/env python3
"""EXPERIMENTAL: try bionz-looks on an original Sony RX100 (DSC-RX100, firmware 1.10).

Nobody has run this on a real RX100 yet. Nothing starts by itself and no Sony setting is changed: taking the
battery out for 10 seconds ends everything. Full steps: docs/RX100_TEST.md

    rx100_test.py record     1. read this camera's own colors, screen and buttons (read-only)
    rx100_test.py results       fetch what the last step found; also writes rx100-report.txt to send us
    rx100_test.py try        2. one black and white look for a minute, then back to normal by itself
    rx100_test.py menu       3. the film look menu, until the battery is taken out
    rx100_test.py remove        stop, and delete our files from the camera
"""
from __future__ import annotations

import argparse
import json
import struct
import subprocess
import sys
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
REPO = TOOLS.parent
sys.path.insert(0, str(TOOLS))
import bringup  # noqa: E402
import check_camera  # noqa: E402
import cube_to_blook  # noqa: E402

MODEL = "DSC-RX100"
EXE = "/tmp/rx100_isp_test"
LOG = "/tmp/rx100_detached.log"
SNAPSHOT = "/tmp/rx100_stock_isp.bin"
WAIT, HOLD = 45, 60
OUR_FILES = (f"{EXE} {LOG} {SNAPSHOT} /tmp/rx100_stock_std.bin /tmp/rx100_look.blook /tmp/bionz_hud.log "
             "/tmp/bionz_watch.pid /tmp/bionz_last.txt /tmp/LOOKS")
NEEDED_KEYS = {"the ? button": ("0x000001f8",), "the control wheel": ("0x000070c3", "0x00000030", "0x000070a9")}


def parse_snapshot(raw: bytes) -> dict:
    """Stock colors from the program's snapshot file (struct isp_snapshot in src/isp_engine.h)."""
    if len(raw) != 524 + 405 * 4 or raw[:4] != b"SNAP" or struct.unpack_from("<I", raw, 4)[0] != 1:
        raise bringup.BringupError(f"The recording is damaged ({len(raw)} bytes). Please run `record` again.")
    def s13(v: int) -> int:
        return ((v & 0x1FFF) ^ 0x1000) - 0x1000
    return {"segments": list(struct.unpack_from("<9I", raw, 8)),
            "gamma": list(struct.unpack_from("<96I", raw, 44)),
            "matrix": [s13(v) for v in struct.unpack_from("<9I", raw, 428)],
            "matrix_lv": list(struct.unpack_from("<9h", raw, 488))}


def menu_problems(log: str) -> list[str]:
    """Why the menu must not be tried yet, from the log of `record`."""
    low = log.lower()
    out = [] if "buttons: found" in low else ["the buttons were not found in memory"]
    if not any(x.startswith("screen:") and x.endswith(" found") and "not found" not in x for x in low.splitlines()):
        out.append("the screen was not found in memory")
    if "shooting screen: 0/" in low or "shooting screen:" not in low:
        out.append("the shooting screen was not recognized")
    keys = next((x for x in low.splitlines() if x.startswith("keys seen:")), "")
    return out + [f"{name} was not seen (press it during `record`)" 
                  for name, codes in NEEDED_KEYS.items() if not any(c in keys for c in codes)]


def verify(cam) -> list[str]:
    """Right firmware at the right place, before the first write. Reads only."""
    ok, lines = check_camera.deep_check(cam, MODEL)
    if not ok:
        raise bringup.BringupError("This RX100 does not match what we expect, so nothing was copied to it. Please send "
                                   "us rx100-report.txt.\n" + lines[-1])
    return lines


def upload(cam, build: Path) -> None:
    cam.runShellCommand(f"{EXE} stop >/dev/null 2>&1; true")
    cam.runShellCommand(f"rm -f {EXE}")  # an earlier step may still be running from it
    data = (build / "rx100_isp_test").read_bytes()
    cam.writeFile(EXE, data)
    if cam.readFile(EXE) != data:
        raise bringup.BringupError("The program did not arrive intact. Try another cable or USB port.")
    cam.runShellCommand(f"chmod 755 {EXE}")


def start(cam, args: str) -> None:
    out = check_camera.shell_output(cam.runShellCommand(f"{EXE} {args} 2>&1"))
    print(out)
    if "PID" not in out:
        raise bringup.BringupError("The camera refused to start it. Nothing was changed.")


def compile_looks(stock_file: Path, out: Path) -> None:
    subprocess.run([sys.executable, str(TOOLS / "cube_to_blook.py"), "recipes", str(REPO / "presets/recipes.json"),
                    "--stock", str(stock_file), "-o", str(out)], check=True, stdout=subprocess.DEVNULL)


def results(cam, a) -> None:
    log = check_camera.shell_output(cam.runShellCommand(f"cat {LOG}"))
    menu = check_camera.shell_output(cam.runShellCommand("cat /tmp/bionz_hud.log 2>/dev/null"))
    print(log)
    a.report.write_text("bionz-looks RX100 test\n" + "\n".join(a.found) + f"\n--- {LOG}\n{log}\n--- menu\n{menu}\n", encoding="utf-8")
    if log.startswith("capture ") and "capture complete" in log:
        stock = parse_snapshot(cam.readFile(SNAPSHOT))
        with a.report.open("a", encoding="utf-8") as f:
            f.write(f"--- stock colors\n{json.dumps(stock)}\n")
        cube_to_blook.use_stock(stock["segments"], stock["gamma"], stock["matrix"])  # raises if it makes no sense
        a.stock.write_text(json.dumps({**stock, "log": log}, indent=1) + "\n", encoding="utf-8")
        problems = menu_problems(log)
        print("\nThis camera's colors were saved. Next: `try`."
              + "".join(f"\nFor the menu, still missing: {p}" for p in problems))
    print(f"\nReport: {a.report.resolve()}")


def run(cam, a) -> None:
    if a.step == "remove":
        print(check_camera.shell_output(cam.runShellCommand(f"{EXE} stop 2>&1; rm -rf {OUR_FILES}; sync")))
        print("Removed. Take the battery out for 10 seconds to finish.")
        return
    a.found = verify(cam)
    if a.step == "results":
        results(cam, a)
        return
    upload(cam, a.build_dir)
    if a.step == "record":
        cam.runShellCommand(f"rm -f {SNAPSHOT}")
        start(cam, f"capture {WAIT} {HOLD}")
        print(f"\nUnplug USB now and go to the shooting screen. From {WAIT} seconds on, for a minute: press ?, press up, "
              "down, left, right and the center, and turn the lens ring both ways. After 2 minutes plug in again and "
              "run `results`.")
    elif a.step == "try":
        look = a.looks / a.look
        cam.writeFile("/tmp/rx100_look.blook", look.read_bytes())
        start(cam, f"run-detached /tmp/rx100_look.blook {WAIT} {HOLD}")
        print(f"\nUnplug USB now and go to the shooting screen. After {WAIT} seconds the picture should turn black and "
              f"white for {HOLD} seconds: take a JPEG photo. Then it goes back to normal by itself. Plug in again and "
              "run `results`.")
    else:
        cam.runShellCommand("mkdir -p /tmp/LOOKS")
        for p in sorted(a.looks.glob("*.blook")):
            cam.writeFile(f"/tmp/LOOKS/{p.name}", p.read_bytes())
        start(cam, "hud")
        print("\nUnplug USB and go to the shooting screen. Hold ? to open the menu. To stop: battery out for "
              "10 seconds.")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("step", choices=("record", "results", "try", "menu", "remove"))
    ap.add_argument("--pmca-dir", type=Path, default=bringup.default_pmca_dir())
    ap.add_argument("--build-dir", type=Path, default=REPO / "build" / "rx100")
    ap.add_argument("--stock", type=Path, default=Path("rx100-stock.json"))
    ap.add_argument("--report", type=Path, default=Path("rx100-report.txt"))
    ap.add_argument("--look", default="08_kodak_trix_400.blook", help="file name for `try`")
    a = ap.parse_args()
    a.looks = a.build_dir / "LOOKS"
    a.found = []
    try:
        if a.step in ("record", "try", "menu") and not (a.build_dir / "rx100_isp_test").is_file():
            raise bringup.BringupError("Run `make rx100` first.")
        if a.step in ("try", "menu"):
            if not a.stock.is_file():
                raise bringup.BringupError("Do `record` and `results` first: looks are built on your camera's own colors.")
            problems = menu_problems(json.loads(a.stock.read_text(encoding="utf-8"))["log"]) if a.step == "menu" else []
            if problems:
                raise bringup.BringupError("The menu cannot be tried yet: " + "; ".join(problems) + ".")
            compile_looks(a.stock, a.looks)
        from deploy_hud import unmount_sony_volumes
        unmount_sony_volumes()
        with bringup.PmcaSenserAdapter(a.pmca_dir, require_model=MODEL) as cam:
            run(cam, a)
        return 0
    except Exception as e:  # USB errors from the PMCA tools are plain Exceptions
        print(f"STOPPED: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""
Host-side one-command deployer for bionz-looks Custom On-Screen HUD & Film Picker Menu
(and optional Creative Style watcher) over USB Service Mode (ma1co/Sony-PMCA-RE).

Installs only on a DSC-RX100M2 with the known firmware. Without --install-persist it writes only to /tmp
and live RAM, and pulling the battery (10 s) returns to factory stock. --install-persist also changes boot
settings in /setting; undo it with --uninstall-persist.

Example:
    sudo .pmca-venv/bin/python tools/deploy_hud.py --pmca-dir ../Sony-PMCA-RE
    sudo .pmca-venv/bin/python tools/deploy_hud.py --pmca-dir ../Sony-PMCA-RE --mode watch
    sudo .pmca-venv/bin/python tools/deploy_hud.py --pmca-dir ../Sony-PMCA-RE --stop
"""

from __future__ import annotations

import argparse
import plistlib
import subprocess
import sys
import time
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
REPO_DIR = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))
import bringup  # noqa: E402


def unmount_sony_volumes() -> None:
    """On macOS, cleanly unmount Sony SD/PMHOME volumes so USB mode switching never leaves FAT/exFAT dirty."""
    if sys.platform != "darwin":
        return
    res = subprocess.run(["diskutil", "list", "-plist", "external"], capture_output=True)
    if res.returncode != 0:
        return
    try:
        data = plistlib.loads(res.stdout)
    except Exception:
        return
    for disk in data.get("WholeDisks", []):
        info = subprocess.run(["diskutil", "info", f"/dev/{disk}"], capture_output=True, text=True).stdout
        if any(k in info for k in ("DSC-RX100", "Sony", "PMHOME")):
            subprocess.run(["diskutil", "unmountDisk", f"/dev/{disk}"], capture_output=True)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Deploy bionz-looks HUD/watcher to RX100 II over USB.")
    ap.add_argument(
        "--pmca-dir",
        type=Path,
        default=REPO_DIR.parent / "Sony-PMCA-RE",
        help="Path to ma1co/Sony-PMCA-RE checkout (default: ../Sony-PMCA-RE)",
    )
    ap.add_argument(
        "--build-dir",
        type=Path,
        default=REPO_DIR / "build",
        help="Path to bionz-looks build directory (default: ./build)",
    )
    ap.add_argument(
        "--mode",
        choices=("hud", "watch"),
        default="hud",
        help="Daemon to start: 'hud' (Custom On-Screen HUD & 13-Look Picker, default) or 'watch' (Creative Style menu watcher)",
    )
    ap.add_argument(
        "--stop",
        action="store_true",
        help="Stop any running daemon and restore stock ISP registers, then exit",
    )
    ap.add_argument(
        "--skip-looks",
        action="store_true",
        help="Skip uploading build/LOOKS/slot_*.blook (use if already staged in /tmp/LOOKS or /mnt/LOOKS)",
    )
    ap.add_argument(
        "--install-persist",
        action="store_true",
        help="Install cold-boot auto-start persistence (/tmp/bionz_bin/im.elf + /setting/env.txt PATH + warm.mode=0)",
    )
    ap.add_argument(
        "--uninstall-persist",
        action="store_true",
        help="Remove persistence hooks and restore stock /setting/kemco.txt (warm.mode=2) + WBI header if backed up",
    )
    ap.add_argument(
        "--backup-dir",
        type=Path,
        default=REPO_DIR.parent / "dumps" / "setting_backup",
        help="Directory for stock /setting/kemco.txt & nflasha5 header backups",
    )
    args = ap.parse_args(argv)

    bin_path = args.build_dir / "rx100_isp_test"
    launcher_path = args.build_dir / "bionz_im_launcher"
    looks_dir = args.build_dir / "LOOKS"
    if not args.uninstall_persist and not bin_path.exists():
        print(f"ERROR: {bin_path} not found. Run `make` first.", file=sys.stderr)
        return 1
    if args.install_persist and not launcher_path.exists():
        print(f"ERROR: {launcher_path} not found. Run `make` first.", file=sys.stderr)
        return 1

    unmount_sony_volumes()
    # Undoing must always work; installing is only for the one camera these addresses belong to.
    undo = args.stop or args.uninstall_persist
    with bringup.PmcaSenserAdapter(
        args.pmca_dir, require_model=None if undo else bringup.SUPPORTED_MODEL
    ) as adapter:
        if not undo:
            bringup.probe_ddr(adapter)  # right firmware too, before the first write
        if args.uninstall_persist:
            print("--- Uninstalling cold-boot persistence & restoring stock ---")
            print(adapter.runShellCommand("/tmp/rx100_isp_test stop 2>/dev/null || true"))
            print(adapter.runShellCommand("rm -rf /tmp/bionz_bin /tmp/bionz_last.txt /setting/mode/dmode /setting/env.txt"))
            kemco_bak = args.backup_dir / "setting__kemco.txt"
            if kemco_bak.exists():
                raw_k = kemco_bak.read_bytes()
                adapter.writeFile("/setting/kemco.txt", raw_k)
                assert adapter.readFile("/setting/kemco.txt") == raw_k, "kemco.txt restore readback mismatch!"
                print(f"  Restored stock /setting/kemco.txt ({len(raw_k)} bytes)")
            else:
                cur_k = adapter.readFile("/setting/kemco.txt")
                if b"warm.mode=0\n" in cur_k:
                    restored_k = cur_k.replace(b"warm.mode=0\n", b"warm.mode=2\n", 1)
                    adapter.writeFile("/setting/kemco.txt", restored_k)
                    print("  Restored warm.mode=2 in /setting/kemco.txt")
            wbi_bak = args.backup_dir / "nflasha5_head4k.bin"
            if wbi_bak.exists():
                adapter.writeFile("/tmp/wbi_restore.bin", wbi_bak.read_bytes()[:512])
                print(adapter.runShellCommand(
                    "dd if=/tmp/wbi_restore.bin of=/dev/nflasha5 bs=512 count=1 2>&1; rm -f /tmp/wbi_restore.bin; sync"
                ))
            else:
                adapter.runShellCommand("sync")
            time.sleep(1.5)
            unmount_sony_volumes()
            print("Persistence removed and factory stock restored!")
            return 0

        if args.stop:
            print("--- Stopping daemon & restoring stock ISP ---")
            print(adapter.runShellCommand("/tmp/rx100_isp_test stop 2>&1 || true"))
            return 0

        print("--- Stopping any previous daemon ---")
        print(adapter.runShellCommand("/tmp/rx100_isp_test stop 2>/dev/null || true"))

        print(f"--- Uploading {bin_path.name} ({bin_path.stat().st_size} bytes) ---")
        adapter.writeFile("/tmp/rx100_isp_test", bin_path.read_bytes())

        if not args.skip_looks and looks_dir.is_dir():
            blooks = sorted(looks_dir.glob("*.blook"))
            if blooks:
                print(f"--- Uploading {len(blooks)} film look presets to /tmp/LOOKS ---")
                adapter.runShellCommand("mkdir -p /tmp/LOOKS")
                for p in blooks:
                    adapter.writeFile(f"/tmp/LOOKS/{p.name}", p.read_bytes())
                adapter.runShellCommand("sync")

        if args.install_persist:
            print("--- Installing cold-boot persistence (/tmp/bionz_bin/im.elf + /setting/env.txt) ---")
            args.backup_dir.mkdir(parents=True, exist_ok=True)
            kemco = adapter.readFile("/setting/kemco.txt")
            kemco_bak = args.backup_dir / "setting__kemco.txt"
            if b"warm.mode=2\n" in kemco:
                if not kemco_bak.exists():
                    kemco_bak.write_bytes(kemco)
                patched_k = kemco.replace(b"warm.mode=2\n", b"warm.mode=0\n", 1)
                assert len(patched_k) == len(kemco)
                adapter.writeFile("/setting/kemco.txt", patched_k)
                assert adapter.readFile("/setting/kemco.txt") == patched_k, "kemco.txt readback mismatch!"
                print("  Patched /setting/kemco.txt: warm.mode=2 -> warm.mode=0")
            elif b"warm.mode=0\n" in kemco:
                print("  /setting/kemco.txt already has warm.mode=0")
            else:
                raise RuntimeError("Unexpected /setting/kemco.txt (no warm.mode=2 or warm.mode=0)")

            # Ensure WBI header is dropped if still present
            wbi_bak = args.backup_dir / "nflasha5_head4k.bin"
            adapter.runShellCommand("dd if=/dev/nflasha5 of=/tmp/wbi_chk.bin bs=512 count=8 2>/dev/null")
            wbi_head = adapter.readFile("/tmp/wbi_chk.bin")
            if wbi_head[:4] == b"WBI1":
                if not wbi_bak.exists():
                    wbi_bak.write_bytes(wbi_head)
                print(adapter.runShellCommand("dd if=/dev/zero of=/dev/nflasha5 bs=512 count=1 2>&1; sync"))
                print("  Dropped WBI1 header on /dev/nflasha5")
            else:
                print("  /dev/nflasha5 WBI1 already dropped")
            adapter.runShellCommand("rm -f /tmp/wbi_chk.bin")

            # Upload tiny static im.elf launcher to /tmp/bionz_bin/im.elf
            launcher_bytes = launcher_path.read_bytes()
            adapter.runShellCommand("mkdir -p /tmp/bionz_bin")
            adapter.writeFile("/tmp/bionz_bin/im.elf", launcher_bytes)
            assert adapter.readFile("/tmp/bionz_bin/im.elf") == launcher_bytes, "launcher readback mismatch!"
            adapter.runShellCommand("chmod 755 /tmp/bionz_bin/im.elf")

            # Write /setting/mode/dmode ("3\n") and /setting/env.txt (PATH hook only — NO LD_PRELOAD!)
            env_bytes = b"PATH=/tmp/bionz_bin:/sbin:/bin:/usr/sbin:/usr/bin:/devel/usr/bin\n"
            adapter.writeFile("/setting/mode/dmode", b"3\n")
            adapter.writeFile("/setting/env.txt", env_bytes)
            assert adapter.readFile("/setting/mode/dmode") == b"3\n"
            assert adapter.readFile("/setting/env.txt") == env_bytes
            print(adapter.runShellCommand(
                "chmod 644 /setting/mode/dmode /setting/env.txt; sync; "
                "ls -la /tmp/bionz_bin/im.elf /setting/mode/dmode /setting/env.txt"
            ))

        print(f"--- Starting /tmp/rx100_isp_test {args.mode} ---")
        print(adapter.runShellCommand(f"chmod +x /tmp/rx100_isp_test && /tmp/rx100_isp_test {args.mode}"))
        time.sleep(0.8)

        log_path = "/tmp/bionz_hud.log" if args.mode == "hud" else "/tmp/bionz_watch.log"
        print(f"--- Live status ({log_path}) ---")
        print(adapter.runShellCommand(f"cat {log_path} 2>/dev/null; echo '=== PS ==='; ps | grep rx100_isp_test | grep -v grep"))

    time.sleep(1.5)
    unmount_sony_volumes()
    print("Done! Sony SD volumes cleanly unmounted — safe to unplug USB and shoot.")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except bringup.BringupError as e:
        raise SystemExit(f"STOPPED: {e}") from None

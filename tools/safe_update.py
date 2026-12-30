#!/usr/bin/env python3
"""Step-by-step, verified update of the one program file /tmp/rx100_isp_test (persistent NAND).

Only for a camera that already has cold-boot persistence. The launcher, boot settings, looks and
saved look are never written. Every step refuses to run unless the previous one is proven, and
the look program stays disabled until the new file has survived a restart.

    update    everything below in one go, with a single restart at the end. The running look
              program is stopped over USB, and the new file is read back from flash itself
              (caches dropped) instead of after a restart.                          -> restart

Or, one step at a time:

    prepare   pin the new program (--sha256), back up + verify, disable autostart   -> restart
    install   (look program must not be running) stage, verify, rename              -> restart
    enable    after that restart: verify again, enable autostart                    -> restart
    check     read-only status and log
    rollback  like `install`, but with the backed-up program; then restart and `enable`
    disable   disable autostart only                                                -> restart

"Restart" always means: battery out for 10 seconds. The power switch only suspends the camera.

After any STOPPED or lost connection the look program is either disabled or untouched:
  * during update: restart the camera, then `install`, restart, `enable` (or `check` if it was done).
  * during prepare / install / rollback: run the same step again; it is safe to repeat.
  * during enable: run `check`. If autostart is already on, just restart; else repeat `enable`.
  * to go back to the old program at any time: disable, restart, rollback, restart, enable.
  * without a computer: a file named DISABLE in the SD card's LOOKS folder also stops autostart.
Everything needed, old and new program included, is in --backup-dir. Keep that folder.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import sys
import time
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS))

TARGET, NEW = "/tmp/rx100_isp_test", "/tmp/rx100_isp_test.new"
DISABLE, PIDFILE, LAUNCHER = "/tmp/bionz_disable", "/tmp/bionz_watch.pid", "/tmp/bionz_bin/im.elf"
MUST = [TARGET, LAUNCHER, "/setting/env.txt", "/setting/mode/dmode", "/setting/kemco.txt"]
NICE = ["/tmp/bionz_last.txt", "/tmp/bionz_hud.log", PIDFILE, "/tmp/rx100_stock_isp.bin", "/tmp/rx100_stock_std.bin"]
UNCHANGED = MUST[1:]  # verified against the backup before anything is replaced
MIN_FREE_KB = 1024


class Stop(RuntimeError):
    pass


def sha(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def check_program(data: bytes, what: str) -> None:
    """A complete 32-bit ARM executable of ours: every part named by the ELF header is present."""
    try:
        if data[:7] != b"\x7fELF\x01\x01\x01":
            raise ValueError
        etype, mach, _, _, phoff, shoff, _, _, phsz, phn, shsz, shn, _ = struct.unpack_from("<HHIIIIIHHHHHH", data, 16)
        ends = [phoff + phsz * phn, shoff + shsz * shn]
        for i in range(phn):
            _, off, _, _, filesz = struct.unpack_from("<IIIII", data, phoff + i * phsz)
            ends.append(off + filesz)
        if etype != 2 or mach != 40 or phn == 0 or max(ends) > len(data):
            raise ValueError
    except (ValueError, struct.error):
        raise Stop(f"{what} is not a complete camera program") from None
    if b"hud-boot" not in data or b"heal-test" in data:
        raise Stop(f"{what} is not the production look program")


class Updater:
    def __init__(self, cam, backup: Path, say=print, now=time.time):
        self.cam, self.dir, self.say, self.now = cam, backup, say, now

    # -- camera primitives ----------------------------------------------------------------------
    def sh(self, cmd: str) -> list[str]:
        """Run a command; returns its output lines, and insists it finished with status 0."""
        out = self.cam.runShellCommand(cmd + '; echo "RC""=$?"').replace("\r", "")
        codes = re.findall(r"^RC=(\d+)$", out, re.M)
        if not codes:
            raise Stop(f"no answer from the camera for: {cmd}")
        if codes[-1] != "0":
            raise Stop(f"camera command failed ({codes[-1]}): {cmd}")
        return out.split("\n")

    def exists(self, path: str) -> bool:
        lines = self.sh(f'if [ -e {path} ]; then echo "IS""=yes"; else echo "IS""=no"; fi')
        if "IS=yes" in lines:
            return True
        if "IS=no" in lines:
            return False
        raise Stop(f"cannot tell whether {path} exists")

    def read(self, path: str) -> bytes:
        a, b = self.cam.readFile(path), self.cam.readFile(path)
        if a != b:
            raise Stop(f"two reads of {path} differ: unreliable connection")
        return a

    def write(self, path: str, data: bytes) -> None:
        self.cam.writeFile(path, data)
        self.sh("sync")
        if self.read(path) != data:
            raise Stop(f"{path} did not verify after writing")

    def running(self) -> bool:
        lines = self.sh("ps")
        if not any("im.elf" in x for x in lines):
            raise Stop("process list looks wrong (Sony's im.elf not found)")
        return any("rx100_isp_test" in x for x in lines)

    def uptime(self) -> float:
        for x in self.sh("cat /proc/uptime"):
            m = re.match(r"^(\d+\.\d+) \d+\.\d+\s*$", x)
            if m:
                return float(m[1])
        raise Stop("cannot read how long the camera has been on")

    def free_kb(self) -> int:
        for x in self.sh("df -k /tmp"):
            m = re.match(r"^\S+\s+\d+\s+\d+\s+(\d+)\s+\d+%\s+/(tmp|log)\s*$", x)
            if m:
                return int(m[1])
        raise Stop("cannot read the free space in /tmp")

    # -- host backup and progress ---------------------------------------------------------------
    def file(self, path: str) -> Path:
        return self.dir / path.strip("/").replace("/", "__")

    def manifest(self) -> dict:
        try:
            m = json.loads((self.dir / "manifest.json").read_text())
            for path, digest in m["files"].items():
                if sha(self.file(path).read_bytes()) != digest:
                    raise Stop(f"backup of {path} is damaged")
            if sha((self.dir / "new_program").read_bytes()) != m["new"]:
                raise Stop("the saved copy of the new program is damaged")
        except FileNotFoundError:
            raise Stop("no complete backup here: run `prepare` first") from None
        except (ValueError, KeyError, TypeError):
            raise Stop("the backup's manifest is damaged") from None
        return m

    def save(self, m: dict) -> None:
        tmp = self.dir / "manifest.json.part"
        tmp.write_text(json.dumps(m, indent=1))
        tmp.replace(self.dir / "manifest.json")

    def old_program(self) -> bytes:
        return self.file(TARGET).read_bytes()

    def new_program(self) -> bytes:
        return (self.dir / "new_program").read_bytes()

    def check_unchanged(self, m: dict) -> None:
        for p in UNCHANGED:
            if sha(self.read(p)) != m["files"][p]:
                raise Stop(f"{p} changed since the backup")

    # -- steps ----------------------------------------------------------------------------------
    def prepare(self, program: bytes, digest: str) -> None:
        if sha(program) != digest.lower():
            raise Stop("the new program is not the tested one (sha256 differs)")
        check_program(program, "the new program")
        if (self.dir / "manifest.json").exists():     # interrupted earlier: finish the same job
            m = self.manifest()
            if m["new"] != sha(program) or m["phase"] != "prepared":
                raise Stop(f"{self.dir} belongs to another update; use a new folder")
            if sha(self.read(TARGET)) != m["files"][TARGET]:
                raise Stop("the program on the camera changed since the backup")
        else:
            self.dir.mkdir(parents=True, exist_ok=True)
            files = {}
            for p in MUST + NICE:
                if not self.exists(p):
                    if p in MUST:
                        raise Stop(f"{p} is missing: this camera is not set up as expected")
                    continue
                data = self.read(p)
                if p in MUST and not data:
                    raise Stop(f"{p} is empty")
                self.file(p).write_bytes(data)
                files[p] = sha(data)
            check_program(self.old_program(), "the program on the camera")
            if DISABLE.encode() not in self.file(LAUNCHER).read_bytes():
                raise Stop("the launcher on the camera does not know the off switch")
            (self.dir / "new_program").write_bytes(program)
            self.save({"files": files, "new": sha(program), "phase": "prepared"})
            self.manifest()
        self.write(DISABLE, b"1\n")
        self.say(f"Backup verified (old program sha256 {sha(self.old_program())}). Looks are switched off for now.")

    def replace(self, data: bytes, phase: str) -> None:
        m = self.manifest()
        check_program(data, "the program to install")
        if not self.exists(DISABLE):
            raise Stop("autostart is not disabled: run `disable` and restart the camera")
        if self.running():
            raise Stop("the look program is still running: take the battery out for 10 seconds, then retry")
        self.check_unchanged(m)
        if self.exists(TARGET) and sha(self.read(TARGET)) not in (m["files"][TARGET], m["new"]):
            if phase != "rolled back":
                raise Stop("the program on the camera is neither the old nor the new one; use `rollback`")
            self.say("The program on the camera is damaged or unknown; replacing it with the backup.")
        self.sh(f"rm -f {NEW}")
        if self.free_kb() < MIN_FREE_KB:
            raise Stop("not enough free space on the camera")
        self.write(DISABLE, b"1\n")
        self.write(PIDFILE, b"0\n")
        self.write(NEW, data)
        self.sh(f"chmod 755 {NEW}")
        self.sh(f"test -x {NEW}")
        # From here until the next line is saved, only a repeat of this step is accepted
        m.update(phase="replacing")
        self.save(m)
        self.sh(f"mv -f {NEW} {TARGET}")
        self.sh("sync")
        if self.read(TARGET) != data or not self.exists(DISABLE):
            raise Stop("the installed file did not verify; looks stay off, Sony's software is unaffected")
        m.update(phase=phase, expect=sha(data), uptime=self.uptime(), time=self.now())
        self.save(m)
        self.say("Installed and verified. Looks are still switched off.")

    def install(self) -> None:
        self.manifest()
        self.replace(self.new_program(), "installed")

    def rollback(self) -> None:
        self.manifest()
        self.replace(self.old_program(), "rolled back")

    def update(self, program: bytes, digest: str) -> None:
        self.prepare(program, digest)
        if self.running():
            self.sh(f"{TARGET} stop > /dev/null 2>&1 || true")
            for _ in range(10):
                if not self.running():
                    break
                self.sh("sleep 1")
        self.install()
        self.sh("echo 3 > /proc/sys/vm/drop_caches")
        self.enable(restarted=False)

    def enable(self, restarted: bool = True) -> None:
        m = self.manifest()
        if m["phase"] not in ("installed", "rolled back"):
            raise Stop("nothing verified to enable: run `install` (or `rollback`) first")
        up = self.uptime()
        if restarted and not (up < m["uptime"] or self.now() - up > m["time"] + 2):
            raise Stop("the camera has not been restarted since the last step")
        if not self.exists(DISABLE):
            raise Stop("autostart is already enabled; run `check`")
        if self.running():
            raise Stop("the look program is running although it should be disabled")
        if self.read(PIDFILE) != b"0\n":
            raise Stop("the process number was not reset: repeat the last step")
        if sha(self.read(TARGET)) != m["expect"]:
            raise Stop("the program changed after the restart; not enabling it")
        self.check_unchanged(m)
        self.sh(f"test -x {TARGET}")
        self.sh(f"rm -f {DISABLE}")
        self.sh("sync")
        if self.exists(DISABLE):
            raise Stop("could not enable autostart")
        self.say("Verified. Looks will start with the camera again.")

    def disable(self) -> None:
        self.write(DISABLE, b"1\n")
        self.say("Looks will not start after the next restart.")

    def check(self) -> None:
        m = self.manifest()
        kind = "MISSING"
        if self.exists(TARGET):
            now = sha(self.read(TARGET))
            kind = "new" if now == m["new"] else "old" if now == m["files"][TARGET] else "UNKNOWN"
        self.say(f"program: {kind}; running: {self.running()}; disabled: {self.exists(DISABLE)}; last step: {m['phase']}")
        if self.exists("/tmp/bionz_hud.log"):
            self.say(self.cam.readFile("/tmp/bionz_hud.log").decode("latin1")[-4000:])


STEPS = ("update", "prepare", "install", "enable", "check", "rollback", "disable")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("step", choices=STEPS)
    ap.add_argument("--pmca-dir", type=Path, required=True)
    ap.add_argument("--backup-dir", type=Path, required=True)
    ap.add_argument("--program", type=Path, default=TOOLS.parent / "build" / "rx100_isp_test")
    ap.add_argument("--sha256", help="digest of the tested program (required by update and prepare)")
    a = ap.parse_args()
    if a.step in ("update", "prepare") and not a.sha256:
        ap.error(f"{a.step} needs --sha256")
    import bringup
    import deploy_hud
    ok = False
    try:
        deploy_hud.unmount_sony_volumes()
        with bringup.PmcaSenserAdapter(a.pmca_dir) as cam:
            u = Updater(cam, a.backup_dir)
            if a.step in ("update", "prepare"):
                getattr(u, a.step)(a.program.read_bytes(), a.sha256)
            else:
                getattr(u, a.step)()
        ok = True
    except Stop as e:
        print(f"STOPPED in {a.step}: {e}", file=sys.stderr)
    except Exception as e:  # USB / file transfer errors from the PMCA tools are plain Exceptions
        print(f"STOPPED in {a.step}: connection or file error: {type(e).__name__}: {e}\n"
              "See --help for what to do next; the command may or may not have taken effect.", file=sys.stderr)
    finally:
        time.sleep(1.5)
        deploy_hud.unmount_sony_volumes()
    if ok and a.step != "check":
        print("Now unplug USB, turn the camera off, take the battery out for 10 seconds, then start it again.\n"
              "(The power switch alone only puts the camera to sleep.)")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())

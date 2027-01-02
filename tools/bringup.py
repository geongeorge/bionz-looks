#!/usr/bin/env python3
"""Host-side USB Service Mode bring-up helper for Sony DSC-RX100 II (CXD4132).

Runs read-only DDR verification (`ORIL` header + 4x 32-byte writer signatures),
captures the 9.3 MB `av-cam` + BSS RAM dump (`0x83441000..0x83D84000`), analyzes
captured dumps against the H10 source-level color pipeline map, checks live
`serviceshell` access, and pushes/runs RAM-only bring-up binaries.

Safety:
  - Read-only commands (`probe-ddr`, `dump-ram`, `analyze-dump`, `shell-check`)
    never modify camera memory or flash.
  - `push` refuses paths under `/setting` (writable NAND flash) unless
    `--allow-nand-write` is explicitly supplied.
  - Requires `ma1co/Sony-PMCA-RE` (`--pmca-dir` or `PMCA_DIR` env var or
    `../Sony-PMCA-RE`) only for live USB subcommands; `analyze-dump` works
    completely offline.
"""

from __future__ import annotations

import argparse
import hashlib
import io
import os
import pathlib
import struct
import sys
import time
from typing import Dict, Iterable, List, Optional, Protocol, Tuple

AVCAM_DEFAULT_PA = 0x83441000
AVCAM_VA_BASE = 0xC3441000
AVCAM_DUMP_SIZE = 0x943000  # 0x83441000..0x83D84000 (9,711,616 bytes)
MEMRSV_START = 0x82D90000
MEMRSV_END = 0x83D84000
ORIL_MAGIC = b"ORIL"
THUMB_BX_LR = b"\x70\x47"

# Exact 32-byte safety signatures from DSC-RX100M2 v1.10 (and v1.00) av-cam.bin
WRITER_SIGNATURES: Dict[str, Tuple[int, bytes]] = {
    "gamma_writer": (
        0x00344F94,
        bytes([
            0x10, 0xB5, 0x01, 0x68, 0xFF, 0x22, 0x04, 0x46,
            0x07, 0x48, 0x81, 0x32, 0xCE, 0xF6, 0x50, 0xF8,
            0x60, 0x68, 0x06, 0x4C, 0x0E, 0xC8, 0x0E, 0xC4,
            0x0E, 0xC8, 0x0E, 0xC4, 0x0E, 0xC8, 0x0E, 0xC4,
        ]),
    ),
    "matrix_main_writer": (
        0x001385F4,
        bytes([
            0x11, 0x49, 0x02, 0x78, 0x0A, 0x60, 0x42, 0x78,
            0x4A, 0x60, 0x82, 0x78, 0x8A, 0x60, 0x04, 0x22,
            0x82, 0x5E, 0xCA, 0x60, 0x06, 0x22, 0x82, 0x5E,
            0x0A, 0x61, 0x08, 0x22, 0x82, 0x5E, 0x4A, 0x61,
        ]),
    ),
    "matrix_lv_writer": (
        0x00137388,
        bytes([
            0x9F, 0x49, 0x10, 0xB4, 0x8B, 0x68, 0x04, 0x88,
            0x9E, 0x4A, 0xE4, 0x04, 0x13, 0x40, 0xE4, 0x08,
            0x23, 0x43, 0x8B, 0x60, 0x8B, 0x68, 0x44, 0x88,
            0x5B, 0x0B, 0xE4, 0x04, 0x5B, 0x03, 0xE4, 0x0C,
        ]),
    ),
    "lut3d_writer": (
        0x00061DF8,
        bytes([
            0x70, 0xB5, 0x04, 0x46, 0x2A, 0x4D, 0x01, 0x20,
            0x28, 0x60, 0xFF, 0x22, 0x29, 0x48, 0x61, 0x68,
            0x00, 0x26, 0x2D, 0x32, 0xB1, 0xF1, 0x1A, 0xF9,
            0x61, 0x68, 0x27, 0x48, 0xF0, 0x22, 0xFF, 0x31,
        ]),
    ),
}

SUPPORTED_MODEL = "DSC-RX100M2"
REPLUG = ("The camera is already in USB service mode, so its model cannot be checked. Unplug USB, take the "
          "battery out for 10 seconds, start the camera, plug it in again and retry.")

NAND_PROTECTED_PREFIXES = ("/setting", "/system", "/usr", "/dev/nflash")


class BringupError(RuntimeError):
    """Raised when a bring-up safety check or USB transfer fails."""


class SenserClient(Protocol):
    """Minimal subset of SonySenserCamera needed by bringup operations."""

    def readMemory(self, address: int, length: int) -> bytes: ...
    def readHasp(self) -> bytes: ...
    def writeFile(self, path: str, data: bytes) -> None: ...
    def readFile(self, path: str) -> bytes: ...
    def runShellCommand(self, command: str) -> str: ...


def check_model(found: str, wanted: str) -> None:
    found = found.strip("\0 ")
    if found != wanted:
        raise BringupError(f"This is a {found or 'camera that does not tell its model'}, not a {wanted}. "
                           "Nothing was changed. See docs/SUPPORTED_CAMERAS.md")


def validate_avcam_pa(pa: int) -> None:
    if (pa & 0xFFF) != 0:
        raise BringupError(f"Physical address {pa:#x} is not 4 KB page-aligned")
    if not (MEMRSV_START <= pa < MEMRSV_END):
        raise BringupError(
            f"Physical address {pa:#x} is outside RX100M2 memrsv [{MEMRSV_START:#x}, {MEMRSV_END:#x})"
        )


def check_remote_path_safe(remote_path: str, allow_nand: bool = False) -> None:
    norm = "/" + remote_path.lstrip("/")
    if not allow_nand:
        for prefix in NAND_PROTECTED_PREFIXES:
            if norm == prefix or norm.startswith(prefix + "/"):
                raise BringupError(
                    f"Refusing to write to NAND path {remote_path!r} without --allow-nand-write"
                )


def probe_ddr(client: SenserClient, avcam_pa: int = AVCAM_DEFAULT_PA) -> dict:
    """Read-only verification of ORIL header and all 4 writer signatures over USB."""
    validate_avcam_pa(avcam_pa)
    header = client.readMemory(avcam_pa, 64)
    if len(header) < 8:
        raise BringupError(f"Short header read at {avcam_pa:#x}: got {len(header)} bytes")
    magic = header[4:8]
    if magic != ORIL_MAGIC:
        raise BringupError(
            f"ORIL magic mismatch at {avcam_pa + 4:#x}: got {magic!r}, expected {ORIL_MAGIC!r}"
        )

    writers: Dict[str, str] = {}
    mismatches: List[str] = []
    for name, (offset, expected) in WRITER_SIGNATURES.items():
        pa = avcam_pa + offset
        got = client.readMemory(pa, len(expected))
        if len(got) != len(expected):
            raise BringupError(f"Short read for {name} at {pa:#x}: got {len(got)} bytes")
        if got == expected:
            writers[name] = "stock"
        elif got[:2] == THUMB_BX_LR and got[2:] == expected[2:]:
            writers[name] = "patched"
        else:
            writers[name] = "mismatch"
            mismatches.append(f"{name}@{pa:#x} (got {got[:8].hex()}, want {expected[:8].hex()})")

    if mismatches:
        raise BringupError("Writer signature mismatch: " + "; ".join(mismatches))

    return {
        "avcam_pa": avcam_pa,
        "oril": True,
        "writers": writers,
    }


def dump_ram(
    client: SenserClient,
    out_path: pathlib.Path,
    start_pa: int = AVCAM_DEFAULT_PA,
    size: int = AVCAM_DUMP_SIZE,
    chunk_size: int = 0x10000,
    progress_cb=None,
) -> dict:
    """Dump [start_pa, start_pa + size) via senser readMemory in fixed chunks."""
    validate_avcam_pa(start_pa)
    if size <= 0 or start_pa + size > MEMRSV_END:
        raise BringupError(
            f"Dump range [{start_pa:#x}, {start_pa + size:#x}) exceeds memrsv end {MEMRSV_END:#x}"
        )
    if chunk_size <= 0:
        raise BringupError("chunk_size must be positive")

    h = hashlib.sha256()
    total = 0
    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out_path.with_suffix(out_path.suffix + ".part")
    try:
        with open(tmp_path, "wb") as f:
            while total < size:
                n = min(chunk_size, size - total)
                chunk = client.readMemory(start_pa + total, n)
                if len(chunk) != n:
                    raise BringupError(
                        f"Short RAM read at {start_pa + total:#x}: requested {n}, got {len(chunk)}"
                    )
                f.write(chunk)
                h.update(chunk)
                total += n
                if progress_cb:
                    progress_cb(total, size)
        tmp_path.replace(out_path)
    except Exception:
        if tmp_path.exists():
            tmp_path.unlink()
        raise

    return {
        "path": str(out_path),
        "start_pa": start_pa,
        "size": total,
        "sha256": h.hexdigest(),
    }


def analyze_ram_dump(data: bytes) -> dict:
    """Parse H10 color-pipeline structures from a 9.3 MB live av-cam + BSS dump."""
    if len(data) < 0x943000:
        raise BringupError(
            f"Dump too short: got {len(data)} bytes, expected at least {0x943000} (0x943000)"
        )
    if data[4:8] != ORIL_MAGIC:
        raise BringupError(f"Bad ORIL magic in dump: {data[4:8]!r}")

    def u(va: int, fmt: str):
        return struct.unpack_from("<" + fmt, data, va - AVCAM_VA_BASE)

    sel = u(0xC3C66D5F, "B")[0]
    t_base = 0xC3AA4148 if sel == 1 else 0xC3AA2448
    matrices = []
    for idx in range(15):
        off = 0x48 if idx <= 7 else 0x370
        m = list(u(t_base + off + 18 * idx, "9h"))
        sums = [sum(m[0:3]), sum(m[3:6]), sum(m[6:9])]
        matrices.append({"index": idx, "q10": m, "row_sums": sums})

    p_structs = []
    for lut_va in (0xC3AB5138, 0xC3AB578C):
        pat = struct.pack("<IH", lut_va, 1)
        pos = -1
        while (pos := data.find(pat, pos + 1)) >= 0:
            if pos % 4 == 0 and pos >= 0x90:
                p_va = AVCAM_VA_BASE + pos - 0x90
                mat = list(struct.unpack_from("<9h", data, pos - 0x90 + 0x0E))
                p_structs.append({"va": p_va, "lut_va": lut_va, "matrix_q10": mat})

    g_structs = []
    seg_pat = struct.pack("<9I", 2, 2, 3, 4, 4, 4, 4, 3, 3)
    pos = -1
    while (pos := data.find(seg_pat, pos + 1)) >= 0:
        if pos >= 0x180:
            g = struct.unpack_from("<96I", data, pos - 0x180)
            if max(g) <= 1023:
                mode_off = pos - 0x180 + 0xC71
                mode = data[mode_off] if mode_off < len(data) else None
                g_structs.append({
                    "va": AVCAM_VA_BASE + pos - 0x180,
                    "mode": mode,
                    "gamma_head": list(g[:4]),
                    "gamma_tail": list(g[-2:]),
                })

    lut_sources = []
    for t_va in (0xC3AA2D48, 0xC3AA3248, 0xC3AA3748):
        planes = u(t_va, "1215b")
        peaks = [max(abs(v) for v in planes[i : i + 405]) for i in (0, 405, 810)]
        in_range = all(p <= 64 for p in peaks)
        lut_sources.append({"va": t_va, "max_abs_dy_dcb_dcr": peaks, "in_range": in_range})

    gamma_ptrs = [p for p in u(0xC3C737F0, "16I") if p != 0]

    return {
        "selector": sel,
        "active_T_va": t_base,
        "matrices": matrices,
        "P_structs": p_structs,
        "G_structs": g_structs,
        "lut_sources": lut_sources,
        "gamma_table_ptrs": gamma_ptrs,
    }


def check_shell(client: SenserClient) -> dict:
    """Verify HASP access and read-only serviceshell environment."""
    hasp = client.readHasp()
    out = client.runShellCommand("uname -a && ls -l /dev/mem && mount")
    tmp_is_nand = "/dev/nflash" in out and " /tmp " in out
    return {
        "hasp_len": len(hasp),
        "shell_output": out,
        "tmp_is_nand": tmp_is_nand,
    }


class PmcaSenserAdapter:
    """Live USB adapter around ma1co/Sony-PMCA-RE's SonySenserCamera."""

    def __init__(self, pmca_dir: pathlib.Path, timeout_ms: int = 30000, require_model: Optional[str] = None):
        self.require_model = require_model
        self.pmca_dir = pmca_dir
        self.timeout_ms = timeout_ms
        self._ctx = None
        self._auth = None
        self._cam = None
        self._dev = None

    def __enter__(self) -> "PmcaSenserAdapter":
        if str(self.pmca_dir) not in sys.path:
            sys.path.insert(0, str(self.pmca_dir))
        try:
            from pmca.commands.usb import importDriver, listDevices
            from pmca.usb.driver.generic import libusb as libusb_drv
            from pmca.usb.sony import (
                SonyExtCmdCamera,
                SonyMscExtCmdDevice,
                SonySenserAuthDevice,
                SonySenserCamera,
                SonySenserDevice,
            )
        except ImportError as exc:
            raise BringupError(
                f"Cannot import Sony-PMCA-RE from {self.pmca_dir}: {exc}"
            ) from exc

        orig_init = libusb_drv.UsbBackend.__init__
        timeout_ms = self.timeout_ms

        def patched_init(backend_self, device):
            orig_init(backend_self, device)
            backend_self.dev.default_timeout = timeout_ms

        libusb_drv.UsbBackend.__init__ = patched_init

        self._ctx = importDriver("libusb")
        driver = self._ctx.__enter__()
        devices = list(listDevices(driver, quiet=True))
        if not devices:
            raise BringupError("No Sony USB camera found (check cable, power, Mass Storage mode, sudo)")
        if len(devices) != 1:
            raise BringupError(f"Expected 1 Sony USB device, found {len(devices)}")

        dev = devices[0]
        if self.require_model:
            # Before service mode, and before anything is written
            if not isinstance(dev, SonyMscExtCmdDevice):
                raise BringupError(REPLUG)
            check_model(SonyExtCmdCamera(dev).getCameraInfo().modelName, self.require_model)
        if isinstance(dev, SonyMscExtCmdDevice):
            # Stage 1: start + authenticate on MSC to switch into Service Mode
            auth1 = SonySenserAuthDevice(dev.driver)
            auth1.start()
            auth1.authenticate()
            dev = None
            for _ in range(40):
                time.sleep(0.5)
                try:
                    found = list(listDevices(driver, quiet=True))
                except Exception:
                    continue
                if len(found) == 1 and isinstance(found[0], SonySenserDevice):
                    dev = found[0]
                    break
            if dev is None:
                raise BringupError("Timed out waiting for camera to enter USB Service Mode")

        if not isinstance(dev, SonySenserDevice):
            raise BringupError(f"Unsupported USB device mode: {type(dev).__name__}")

        # Stage 2: start + authenticate on the senser vendor-specific interface
        self._auth = SonySenserAuthDevice(dev.driver)
        self._auth.start()
        self._auth.authenticate()
        self._dev = dev
        self._cam = SonySenserCamera(dev)
        self._cam.readHasp()
        return self

    def __exit__(self, exc_type, exc, tb):
        if self._auth is not None:
            try:
                self._auth.stop()
            except Exception:
                pass
        if self._ctx is not None:
            self._ctx.__exit__(exc_type, exc, tb)

    def readMemory(self, address: int, length: int) -> bytes:
        buf = io.BytesIO()
        self._cam.readMemory(address, length, buf)
        return buf.getvalue()

    def readHasp(self) -> bytes:
        res = self._cam.readHasp()
        return res if isinstance(res, (bytes, bytearray)) else bytes(str(res), "ascii")

    def writeFile(self, path: str, data: bytes) -> None:
        self._cam.writeFile(path, data)

    def readFile(self, path: str) -> bytes:
        buf = io.BytesIO()
        self._cam.readFile(path, buf)
        return buf.getvalue()

    def runShellCommand(self, command: str) -> str:
        self._cam.setTerminalEnable(False)
        self._cam.setTerminalEnable(True)
        try:
            marker = "__BL_DONE__"
            # Split marker with empty quotes so ash's command echo doesn't trip the terminator
            payload = f"{command}; echo __BL_\"\"DONE__\n".encode("ascii")
            for i in range(0, len(payload), 0x40):
                self._dev.writeTerminal(payload[i : i + 0x40])
            buf = bytearray()
            deadline = time.time() + 15.0
            while time.time() < deadline:
                chunk = self._dev.readTerminal()
                if chunk:
                    buf.extend(chunk)
                    if marker.encode("ascii") in buf:
                        break
                else:
                    time.sleep(0.05)
            return buf.decode("utf-8", errors="replace")
        finally:
            try:
                self._cam.setTerminalEnable(False)
            except Exception:
                pass


def default_pmca_dir() -> pathlib.Path:
    env = os.environ.get("PMCA_DIR")
    if env:
        return pathlib.Path(env)
    return pathlib.Path(__file__).resolve().parents[2] / "Sony-PMCA-RE"


def main(argv: Optional[Iterable[str]] = None) -> int:
    ap = argparse.ArgumentParser(
        description="Host-side USB Service Mode bring-up helper for Sony DSC-RX100 II"
    )
    ap.add_argument(
        "--pmca-dir",
        type=pathlib.Path,
        default=default_pmca_dir(),
        help="Path to ma1co/Sony-PMCA-RE checkout (or set PMCA_DIR)",
    )
    ap.add_argument(
        "--avcam-pa",
        type=lambda s: int(s, 0),
        default=AVCAM_DEFAULT_PA,
        help="Physical load address of av-cam.bin (default: 0x83441000)",
    )
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("probe-ddr", help="Host-only read of ORIL header & 4 writer signatures")

    p_dump = sub.add_parser("dump-ram", help="Dump 9.3 MB av-cam + BSS DDR over USB")
    p_dump.add_argument("-o", "--output", type=pathlib.Path, required=True)
    p_dump.add_argument("--size", type=lambda s: int(s, 0), default=AVCAM_DUMP_SIZE)

    p_ana = sub.add_parser("analyze-dump", help="Offline H10 parser for a captured 9.3 MB RAM dump")
    p_ana.add_argument("dump", type=pathlib.Path)

    sub.add_parser("shell-check", help="Check HASP + read-only serviceshell access & mounts")

    p_push = sub.add_parser("push", help="Upload a file to camera via senser writeFile")
    p_push.add_argument("local", type=pathlib.Path)
    p_push.add_argument("remote", type=str)
    p_push.add_argument("--allow-nand-write", action="store_true", help="Allow writes under /setting etc.")

    p_cmd = sub.add_parser("run-cmd", help="Run a single command on serviceshell")
    p_cmd.add_argument("shell_cmd", type=str)

    args = ap.parse_args(list(argv) if argv is not None else None)

    try:
        if args.cmd == "analyze-dump":
            report = analyze_ram_dump(args.dump.read_bytes())
            print(f"Selector 0xC3C66D5F = {report['selector']} -> active T = {report['active_T_va']:#x}")
            for m in report["matrices"]:
                print(f"  matrix {m['index']:2d}: {m['q10']} row_sums={m['row_sums']}")
            print(f"Found {len(report['P_structs'])} P struct(s), {len(report['G_structs'])} G struct(s)")
            for p in report["P_structs"]:
                print(f"  P @ {p['va']:#x} (lut={p['lut_va']:#x}): matrix={p['matrix_q10']}")
            for g in report["G_structs"]:
                print(f"  G @ {g['va']:#x}: mode={g['mode']} gamma={g['gamma_head']}..{g['gamma_tail']}")
            for src in report["lut_sources"]:
                print(
                    f"  LUT source {src['va']:#x}: max |dY,dCb,dCr|={src['max_abs_dy_dcb_dcr']} "
                    f"({'OK' if src['in_range'] else 'OUT OF RANGE'})"
                )
            print(f"Gamma table ptrs @ 0xC3C737F0: {[hex(p) for p in report['gamma_table_ptrs']]}")
            return 0

        with PmcaSenserAdapter(args.pmca_dir) as client:
            if args.cmd == "probe-ddr":
                res = probe_ddr(client, avcam_pa=args.avcam_pa)
                print(f"ORIL OK at PA {res['avcam_pa']:#x}")
                for name, state in res["writers"].items():
                    print(f"  {name:20s}: {state}")
                print("DDR OK")
                return 0

            if args.cmd == "dump-ram":
                def prog(done: int, total: int) -> None:
                    if done == total or (done % (1024 * 1024) == 0):
                        print(f"  {done}/{total} bytes ({100 * done // total}%)", flush=True)

                res = dump_ram(client, args.output, start_pa=args.avcam_pa, size=args.size, progress_cb=prog)
                print(f"Saved {res['path']} ({res['size']} bytes, sha256={res['sha256']})")
                return 0

            if args.cmd == "shell-check":
                res = check_shell(client)
                print(f"HASP OK ({res['hasp_len']} bytes)")
                print(res["shell_output"])
                if res["tmp_is_nand"]:
                    print("WARNING: /tmp is mounted on NAND (/dev/nflash*) — clean up test files after use!")
                return 0

            if args.cmd == "push":
                check_remote_path_safe(args.remote, allow_nand=args.allow_nand_write)
                data = args.local.read_bytes()
                client.writeFile(args.remote, data)
                print(f"Uploaded {args.local} ({len(data)} bytes) -> {args.remote}")
                return 0

            if args.cmd == "run-cmd":
                out = client.runShellCommand(args.shell_cmd)
                print(out)
                return 0

    except BringupError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2

    return 0


if __name__ == "__main__":
    sys.exit(main())

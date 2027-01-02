#!/usr/bin/env python3
"""Look for the functions bionz-looks needs in unpacked Sony firmware. No camera needed.

    scan_firmware.py av-cam.bin [...]

Get av-cam.bin by unpacking Sony's official updater with ma1co/fwtool.py (see docs/SUPPORTED_CAMERAS.md).
Addresses of called functions differ between builds, so those bytes are ignored when matching.
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bringup  # noqa: E402


def pattern(sig: bytes) -> re.Pattern:
    out, i = b"", 0
    while i < len(sig):
        if i + 4 <= len(sig) and sig[i + 1] & 0xF8 == 0xF0 and sig[i + 3] & 0xC0 == 0xC0:  # Thumb BL/BLX
            out, i = out + rb"[\x00-\xff]{4}", i + 4
        else:
            out, i = out + re.escape(sig[i:i + 2]), i + 2
    return re.compile(out)


def scan(data: bytes) -> dict[str, list[int]]:
    return {name: [m.start() for m in pattern(sig).finditer(data)]
            for name, (_, sig) in bringup.WRITER_SIGNATURES.items()}


def main(paths: list[str]) -> int:
    if not paths:
        print(__doc__)
        return 1
    for p in paths:
        data = Path(p).read_bytes()
        print(f"{p}{'' if data[4:8] == bringup.ORIL_MAGIC else '  (not an av-cam.bin!)'}")
        for name, hits in scan(data).items():
            print(f"  {name:20s} {', '.join(map(hex, hits)) or 'not found'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))

#!/usr/bin/env python3
"""Compile a .cube 3D LUT (or built-in recipe JSON) into a RX100 II `.blook` v2 file.

Pure Python (no numpy dependency required) so it runs anywhere with Python 3.8+.
Outputs a verified 2,144-byte `BLOK` v2 binary ready for CXD4132 CamCore CC SRAM:
  - 9 x u32 gamma segment log2 knot counts (0xF4015494, stock (2,2,4,3,4,4,3,4,3))
  - 96 x u32 piecewise hardware 1D gamma curve (0xF4015300, 11-bit input -> 10-bit out)
  - 3x3 Q10 main/still color matrix (0xF401550C)
  - 3x3 Q10 signed 13-bit live-view color matrix (0xF401C308)
  - 405 x u32 pre-scattered 8-bank hardware 3D LUT (0xF4017000..0xF4017800)
      word packing: dY [22:16], dCb [14:8], dCr [6:0] (7-bit signed [-64, +63])
"""

from __future__ import annotations

import argparse
import json
import math
import pathlib
import struct
import sys
import zlib
from typing import List, Sequence, Tuple

BLOOK_MAGIC = b"BLOK"
BLOOK_VERSION = 2

BLOOK_HAS_GAMMA = 1 << 0
BLOOK_HAS_MATRIX = 1 << 1
BLOOK_HAS_LUT3D = 1 << 2
BLOOK_HAS_LV_MATRIX = 1 << 3
BLOOK_MATRIX_COMPOSE = 1 << 4
BLOOK_VALID_FLAGS = (
    BLOOK_HAS_GAMMA | BLOOK_HAS_MATRIX | BLOOK_HAS_LUT3D
    | BLOOK_HAS_LV_MATRIX | BLOOK_MATRIX_COMPOSE
)

# Stock RX100 II Creative Style menu enum slots (1 = Standard / stock; 0 is invalid)
# Maps to WrapperCreativeStyle enum 2..13:
#   2=Vivid, 3=Neutral, 4=Clear, 5=Deep, 6=Light, 7=Portrait,
#   8=Landscape, 9=Sunset, 10=Night, 11=Autumn, 12=B&W, 13=Sepia
VALID_CUSTOM_STYLE_SLOTS = frozenset(range(2, 14))

# Real stock Standard Creative Style 3x3 Q10 color matrix captured live from RX100M2 v1.10
# (0xF401550C / 0xF401C308). Row sums = (1024, 1024, 1025).
STOCK_STANDARD_MAT_Q10 = (1252, -257, 29, -98, 1227, -105, 37, -256, 1244)

# Hardware 9-segment piecewise gamma layout (verified live on RX100M2 v1.10 at 0xF4015494)
# Diffuse white (1023) sits around input ~1024/2048 (+1 stop highlight headroom in 1024..2047).
STOCK_GAMMA_SEG_COUNTS = (2, 2, 4, 3, 4, 4, 3, 4, 3)  # sum(1 << n) == 96
GAMMA_SEG_STARTS = (0, 8, 16, 32, 64, 128, 256, 512, 1024)
GAMMA_SEG_WIDTHS = (8, 8, 16, 32, 64, 128, 256, 512, 1024)

# Real stock Standard Creative Style 96-knot gamma curve captured live from RX100M2 0xF4015300
STOCK_GAMMA_CURVE_96 = (
    9, 19, 32, 42, 52, 62, 73, 85, 96, 106, 117, 127, 140, 150, 160, 171,
    181, 193, 203, 213, 223, 232, 244, 253, 263, 272, 280, 291, 299, 308, 315, 325,
    340, 354, 370, 383, 398, 410, 422, 435, 446, 458, 469, 479, 491, 501, 512, 521,
    540, 557, 573, 588, 603, 617, 631, 645, 657, 669, 681, 692, 703, 713, 723, 733,
    751, 767, 783, 798, 811, 823, 835, 848, 860, 871, 881, 891, 900, 908, 915, 922,
    946, 966, 981, 992, 1002, 1012, 1021, 1023, 1023, 1023, 1023, 1023, 1023, 1023, 1023, 1023,
)
STOCK_GAMMA_NORM_96 = tuple(v / 1023.0 for v in STOCK_GAMMA_CURVE_96)

# Hardware 3D LUT delta scaling:
# - Y axis is linear: nodes at 0, 64, 128, 192, 256; 1 dY step = 1/256.
# - Cb/Cr axes are companded in code domain [-128, +128] with 9 lattice nodes at (i-4)*32
#   mapping to fractions (0, 55/512, 143/512, 285/512, 1.0) of full-scale chroma (+/-0.5).
#   1 chroma delta step = 0.75 companded code units -> delta_code = (u_out - u_in) * (4/3).
LUT_DY_SCALE = 256.0
LUT_CHROMA_DELTA_SCALE = 4.0 / 3.0
CHROMA_KNOT_CODES = (0.0, 32.0, 64.0, 96.0, 128.0)
CHROMA_KNOT_LINEAR = (0.0, 55.0 / 512.0, 143.0 / 512.0, 285.0 / 512.0, 1.0)

# Fritsch-Carlson PCHIP tangents through the 5 CXD4132 companded chroma lattice knots
def _build_chroma_pchip_tangents() -> Tuple[float, ...]:
    sec = [
        (CHROMA_KNOT_LINEAR[i + 1] - CHROMA_KNOT_LINEAR[i])
        / (CHROMA_KNOT_CODES[i + 1] - CHROMA_KNOT_CODES[i])
        for i in range(4)
    ]
    m = [0.0] * 5
    m[0] = max(0.0, (3.0 * sec[0] - sec[1]) / 2.0)
    for i in range(1, 4):
        m[i] = 2.0 * sec[i - 1] * sec[i] / (sec[i - 1] + sec[i])
    m[4] = (3.0 * sec[3] - sec[2]) / 2.0
    return tuple(m)

_CHROMA_PCHIP_M = _build_chroma_pchip_tangents()


def chroma_code_to_linear(u: float) -> float:
    """Map companded chroma code u in [-128, +128] to linear YCbCr chroma in [-0.5, +0.5]."""
    sign = -1.0 if u < 0.0 else 1.0
    au = clamp(abs(u), 0.0, 128.0)
    if au <= 0.0:
        return 0.0
    if au >= 128.0:
        return sign * 0.5
    k = min(3, int(au // 32.0))
    h = 32.0
    t = (au - CHROMA_KNOT_CODES[k]) / h
    t2 = t * t
    t3 = t2 * t
    h00 = 2.0 * t3 - 3.0 * t2 + 1.0
    h10 = t3 - 2.0 * t2 + t
    h01 = -2.0 * t3 + 3.0 * t2
    h11 = t3 - t2
    frac = (
        h00 * CHROMA_KNOT_LINEAR[k]
        + h10 * h * _CHROMA_PCHIP_M[k]
        + h01 * CHROMA_KNOT_LINEAR[k + 1]
        + h11 * h * _CHROMA_PCHIP_M[k + 1]
    )
    return sign * 0.5 * clamp(frac, 0.0, 1.0)


def chroma_linear_to_code(c_lin: float) -> float:
    """Inverse of chroma_code_to_linear: map linear chroma in [-0.5, +0.5] to code in [-128, +128]."""
    sign = -1.0 if c_lin < 0.0 else 1.0
    target = clamp(abs(c_lin), 0.0, 0.5)
    if target <= 0.0:
        return 0.0
    if target >= 0.5:
        return sign * 128.0
    lo, hi = 0.0, 128.0
    for _ in range(36):
        mid = 0.5 * (lo + hi)
        if chroma_code_to_linear(mid) < target:
            lo = mid
        else:
            hi = mid
    return sign * 0.5 * (lo + hi)

DEFAULT_SCATTER_PATH = pathlib.Path(__file__).resolve().parent / "data" / "rx100m2_scatter.json"

# Rec.709 / sRGB <-> YCbCr (full-range 0..1 / -0.5..0.5)
KR, KG, KB = 0.2126, 0.7152, 0.0722


def use_stock(segments: Sequence[int], gamma: Sequence[int], matrix: Sequence[int]) -> None:
    """Build every following look on another camera's own Standard colors instead of the RX100 II's."""
    global STOCK_GAMMA_SEG_COUNTS, STOCK_GAMMA_CURVE_96, STOCK_GAMMA_NORM_96, STOCK_STANDARD_MAT_Q10
    if len(segments) != 9 or sum(1 << n for n in segments) != 96 or len(gamma) != 96 or len(matrix) != 9:
        raise ValueError("stock colors need 9 segment counts (96 points), 96 gamma values and 9 matrix values")
    if max(gamma) > 1023 or min(gamma) < 0 or list(gamma) != sorted(gamma) or gamma[0] == gamma[-1]:
        raise ValueError("stock gamma is not a rising 10-bit curve")
    if any(not 950 <= sum(matrix[r:r + 3]) <= 1100 for r in (0, 3, 6)):
        raise ValueError(f"stock matrix does not keep gray neutral: {list(matrix)}")
    STOCK_GAMMA_SEG_COUNTS = tuple(segments)
    STOCK_GAMMA_CURVE_96 = tuple(gamma)
    STOCK_GAMMA_NORM_96 = tuple(v / 1023.0 for v in gamma)
    STOCK_STANDARD_MAT_Q10 = tuple(matrix)


def clamp(v: float, lo: float, hi: float) -> float:
    return lo if v < lo else (hi if v > hi else v)


def gamma_knot_inputs(seg_counts: Sequence[int] = STOCK_GAMMA_SEG_COUNTS) -> List[float]:
    """Return the 96 normalized linear input knot positions in [0, 1) for CXD4132 gamma SRAM."""
    knots: List[float] = []
    for st, width, n in zip(GAMMA_SEG_STARTS, GAMMA_SEG_WIDTHS, seg_counts):
        k = 1 << n
        step = width / float(k)
        for r in range(k):
            knots.append((st + r * step) / 2048.0)
    if len(knots) != 96:
        raise ValueError(f"Gamma segment counts must sum to 96 knots, got {len(knots)}")
    return knots


def rgb_to_ycbcr(r: float, g: float, b: float) -> Tuple[float, float, float]:
    y = KR * r + KG * g + KB * b
    cb = (b - y) / (2.0 * (1.0 - KB))
    cr = (r - y) / (2.0 * (1.0 - KR))
    return y, cb, cr


def ycbcr_to_rgb(y: float, cb: float, cr: float) -> Tuple[float, float, float]:
    r = y + 2.0 * (1.0 - KR) * cr
    b = y + 2.0 * (1.0 - KB) * cb
    g = (y - KR * r - KB * b) / KG
    return clamp(r, 0.0, 1.0), clamp(g, 0.0, 1.0), clamp(b, 0.0, 1.0)


def srgb_encode(x: float) -> float:
    x = clamp(x, 0.0, 1.0)
    if x <= 0.0031308:
        return 12.92 * x
    return 1.055 * (x ** (1.0 / 2.4)) - 0.055


def srgb_decode(x: float) -> float:
    x = clamp(x, 0.0, 1.0)
    if x <= 0.04045:
        return x / 12.92
    return ((x + 0.055) / 1.055) ** 2.4


class CubeLUT:
    """Standard Adobe/Resolve 3D .cube LUT with trilinear interpolation."""

    def __init__(self, size: int, table: List[Tuple[float, float, float]],
                 domain_min=(0.0, 0.0, 0.0), domain_max=(1.0, 1.0, 1.0), title=""):
        self.size = size
        self.table = table  # R fastest, then G, then B (Adobe .cube spec)
        self.domain_min = domain_min
        self.domain_max = domain_max
        self.title = title

    @classmethod
    def from_file(cls, path: pathlib.Path) -> "CubeLUT":
        size = 0
        dmin = [0.0, 0.0, 0.0]
        dmax = [1.0, 1.0, 1.0]
        title = path.stem
        entries: List[Tuple[float, float, float]] = []

        with open(path, "r", encoding="utf-8", errors="ignore") as f:
            for lineno, raw in enumerate(f, start=1):
                line = raw.strip()
                if not line or line.startswith("#"):
                    continue
                upper = line.upper()
                if upper.startswith("TITLE"):
                    parts = line.split(None, 1)
                    if len(parts) == 2:
                        title = parts[1].strip().strip('"')
                    continue
                if upper.startswith("LUT_3D_SIZE"):
                    parts = line.split()
                    if len(parts) < 2:
                        raise ValueError(f"{path}:{lineno}: missing value for LUT_3D_SIZE")
                    size = int(parts[1])
                    continue
                if upper.startswith("DOMAIN_MIN"):
                    parts = line.split()
                    if len(parts) != 4:
                        raise ValueError(f"{path}:{lineno}: DOMAIN_MIN requires 3 floats")
                    dmin = [float(x) for x in parts[1:4]]
                    continue
                if upper.startswith("DOMAIN_MAX"):
                    parts = line.split()
                    if len(parts) != 4:
                        raise ValueError(f"{path}:{lineno}: DOMAIN_MAX requires 3 floats")
                    dmax = [float(x) for x in parts[1:4]]
                    continue
                if upper.startswith(("LUT_1D_SIZE", "LUT_1D_INPUT_RANGE", "LUT_3D_INPUT_RANGE")):
                    raise ValueError(f"{path}:{lineno}: unsupported directive: {line}")
                parts = line.split()
                if len(parts) == 3:
                    try:
                        entries.append((float(parts[0]), float(parts[1]), float(parts[2])))
                        continue
                    except ValueError as exc:
                        raise ValueError(f"{path}:{lineno}: invalid LUT entry: {line!r}") from exc
                raise ValueError(f"{path}:{lineno}: unrecognized .cube keyword/line: {line!r}")

        if size < 2:
            raise ValueError(f"{path}: invalid or missing LUT_3D_SIZE")
        expected = size * size * size
        if len(entries) != expected:
            raise ValueError(f"{path}: expected {expected} LUT entries for size {size}, got {len(entries)}")
        return cls(size, entries, tuple(dmin), tuple(dmax), title)

    def _at(self, ri: int, gi: int, bi: int) -> Tuple[float, float, float]:
        n = self.size
        return self.table[(bi * n + gi) * n + ri]

    def sample(self, r: float, g: float, b: float) -> Tuple[float, float, float]:
        n = self.size - 1
        rn = clamp((r - self.domain_min[0]) / max(1e-6, self.domain_max[0] - self.domain_min[0]), 0.0, 1.0) * n
        gn = clamp((g - self.domain_min[1]) / max(1e-6, self.domain_max[1] - self.domain_min[1]), 0.0, 1.0) * n
        bn = clamp((b - self.domain_min[2]) / max(1e-6, self.domain_max[2] - self.domain_min[2]), 0.0, 1.0) * n

        r0 = min(int(math.floor(rn)), n - 1)
        g0 = min(int(math.floor(gn)), n - 1)
        b0 = min(int(math.floor(bn)), n - 1)
        fr, fg, fb = rn - r0, gn - g0, bn - b0

        c000 = self._at(r0, g0, b0)
        c100 = self._at(r0 + 1, g0, b0)
        c010 = self._at(r0, g0 + 1, b0)
        c110 = self._at(r0 + 1, g0 + 1, b0)
        c001 = self._at(r0, g0, b0 + 1)
        c101 = self._at(r0 + 1, g0, b0 + 1)
        c011 = self._at(r0, g0 + 1, b0 + 1)
        c111 = self._at(r0 + 1, g0 + 1, b0 + 1)

        out = []
        for ch in range(3):
            c00 = c000[ch] * (1.0 - fr) + c100[ch] * fr
            c10 = c010[ch] * (1.0 - fr) + c110[ch] * fr
            c01 = c001[ch] * (1.0 - fr) + c101[ch] * fr
            c11 = c011[ch] * (1.0 - fr) + c111[ch] * fr
            c0 = c00 * (1.0 - fg) + c10 * fg
            c1 = c01 * (1.0 - fg) + c11 * fg
            out.append(clamp(c0 * (1.0 - fb) + c1 * fb, 0.0, 1.0))
        return out[0], out[1], out[2]


def load_scatter_map(path: pathlib.Path = DEFAULT_SCATTER_PATH) -> List[int]:
    with open(path, "r", encoding="utf-8") as f:
        obj = json.load(f)
    scatter = obj["scatter_y_cb_cr"]
    if len(scatter) != 405 or sorted(scatter) != list(range(405)):
        raise ValueError("Invalid 405-entry scatter map")
    return scatter


def pack_lut3d_word(dy: float, dcb: float, dcr: float) -> Tuple[int, bool]:
    """Pack 3x 7-bit signed deltas [-64, +63] into CXD4132 word: dY[22:16], dCb[14:8], dCr[6:0].

    Returns (word, clipped).
    """
    dy_i = int(round(dy))
    dcb_i = int(round(dcb))
    dcr_i = int(round(dcr))
    clipped = (
        dy_i < -64 or dy_i > 63 or
        dcb_i < -64 or dcb_i > 63 or
        dcr_i < -64 or dcr_i > 63
    )
    dy_c = max(-64, min(63, dy_i))
    dcb_c = max(-64, min(63, dcb_i))
    dcr_c = max(-64, min(63, dcr_i))
    word = ((dy_c & 0x7F) << 16) | ((dcb_c & 0x7F) << 8) | (dcr_c & 0x7F)
    return word, clipped


def unpack_lut3d_word(word: int) -> Tuple[int, int, int]:
    """Decode CXD4132 3D LUT SRAM word into signed (dY, dCb, dCr)."""
    def s7(v: int) -> int:
        v &= 0x7F
        return v - 128 if v >= 64 else v
    return s7(word >> 16), s7(word >> 8), s7(word)


def invert_monotone_1d(xs: Sequence[float], ys: Sequence[float], y_val: float) -> float:
    """Invert a monotone-ish 1D lookup table ys[i] = f(xs[i]) via linear interpolation."""
    if y_val <= ys[0]:
        return xs[0]
    if y_val >= ys[-1]:
        return xs[-1]
    for i in range(len(ys) - 1):
        y0, y1 = ys[i], ys[i + 1]
        if y0 <= y_val <= y1 or y1 <= y_val <= y0:
            dy = y1 - y0
            t = 0.0 if abs(dy) < 1e-9 else (y_val - y0) / dy
            return xs[i] + t * (xs[i + 1] - xs[i])
    return clamp(y_val, 0.0, 1.0)


def eval_piecewise_gamma(lin_x: float, knots: Sequence[float], gamma_out: Sequence[float]) -> float:
    """Evaluate the 96-knot hardware gamma curve on a linear input in [0, 1].

    Knot 95 sits at 1920/2048 (0.9375); inputs in (knots[95], 1.0] continue linearly with
    the final sub-interval's slope clamped to [0, 1] rather than flattening whites.
    """
    x = clamp(lin_x, 0.0, 1.0)
    if x <= knots[0]:
        return gamma_out[0]
    if x >= knots[-1]:
        dx_last = knots[-1] - knots[-2]
        dy_last = gamma_out[-1] - gamma_out[-2]
        t = (x - knots[-1]) / dx_last if dx_last > 0.0 else 0.0
        return clamp(gamma_out[-1] + t * dy_last, 0.0, 1.0)
    for i in range(len(knots) - 1):
        if knots[i] <= x <= knots[i + 1]:
            dx = knots[i + 1] - knots[i]
            t = 0.0 if dx <= 0.0 else (x - knots[i]) / dx
            return gamma_out[i] + t * (gamma_out[i + 1] - gamma_out[i])
    return gamma_out[-1]


def eval_remapped_gamma(srgb_val: float, gamma_out: Sequence[float]) -> float:
    """Evaluate a stock-calibrated 96-knot gamma curve on an sRGB channel value in [0, 1]."""
    v = clamp(srgb_val, 0.0, 1.0)
    x0 = STOCK_GAMMA_NORM_96[0]
    y0 = gamma_out[0]
    if v <= x0:
        # Preserve black lift while keeping identity curves exact at 0.0
        black_y = clamp(y0 - x0, 0.0, 1.0)
        t = v / x0 if x0 > 0.0 else 0.0
        return black_y + t * (y0 - black_y)
    for i in range(len(STOCK_GAMMA_NORM_96) - 1):
        xa, xb = STOCK_GAMMA_NORM_96[i], STOCK_GAMMA_NORM_96[i + 1]
        if xa <= v <= xb:
            dx = xb - xa
            t = 0.0 if dx <= 0.0 else (v - xa) / dx
            return gamma_out[i] + t * (gamma_out[i + 1] - gamma_out[i])
    return gamma_out[-1]


def solve_3x3_neutral_constrained(xs: Sequence[Tuple[float, float, float]],
                                  ys: Sequence[Tuple[float, float, float]]) -> List[int]:
    """Fit a 3x3 linear matrix M (Q10) with every row constrained to sum to 1024 (neutral-preserving)."""
    # For each output channel c, solve M[c,0]*r + M[c,1]*g + (1 - M[c,0] - M[c,1])*b = y_c
    # i.e. M[c,0]*(r - b) + M[c,1]*(g - b) = y_c - b  (exact 2x2 least squares per row!)
    a00 = a01 = a11 = 1e-4
    for r, g, b in xs:
        u, v = r - b, g - b
        a00 += u * u
        a01 += u * v
        a11 += v * v
    det = a00 * a11 - a01 * a01

    mat_q10: List[int] = []
    for ch in range(3):
        b0 = b1 = 0.0
        for (r, g, b), y in zip(xs, ys):
            u, v = r - b, g - b
            rhs = y[ch] - b
            b0 += u * rhs
            b1 += v * rhs
        m0 = (a11 * b0 - a01 * b1) / det
        m1 = (-a01 * b0 + a00 * b1) / det
        q0 = max(-4096, min(4095, int(round(m0 * 1024.0))))
        q1 = max(-4096, min(4095, int(round(m1 * 1024.0))))
        q2 = 1024 - q0 - q1
        if q2 < -4096 or q2 > 4095:
            q2 = max(-4096, min(4095, q2))
        mat_q10.extend([q0, q1, q2])
    return mat_q10


def compile_cube(cube: CubeLUT, scatter: Sequence[int], name: str | None = None,
                 compose_matrix: bool = True) -> dict:
    """Decompose a .cube LUT into non-overlapping (gamma[96], matrix_q10[9], lut3d_scattered[405]).

    Pipeline order in CXD4132 CamCore CC:
      1. Linear RGB -> 3x3 Color Matrix (neutral-constrained so rows sum to 1024)
      2. Piecewise 9-segment 96-knot 1D Gamma SRAM (absorbs neutral tone curve ONCE)
      3. YCbCr 5x9x9 Hardware 3D LUT residual deltas vs actual matrix->gamma output
    """
    knots = gamma_knot_inputs(STOCK_GAMMA_SEG_COUNTS)

    # 1. Sample neutral 1D tone curve f_neutral(srgb_in) -> lum_out along 65 points
    diag_in = [i / 64.0 for i in range(65)]
    diag_out: List[float] = []
    for v in diag_in:
        ro, go, bo = cube.sample(v, v, v)
        diag_out.append(clamp(KR * ro + KG * go + KB * bo, 0.0, 1.0))

    # Build 96-knot hardware gamma SRAM directly on top of Sony's live stock exposure curve
    # so diffuse white (input ~1024/2048) and highlight headroom (1024..2047) stay calibrated.
    gamma_out_norm: List[float] = []
    gamma_96: List[int] = []
    for srgb_stock in STOCK_GAMMA_NORM_96:
        ro, go, bo = cube.sample(srgb_stock, srgb_stock, srgb_stock)
        lum = clamp(KR * ro + KG * go + KB * bo, 0.0, 1.0)
        gamma_out_norm.append(lum)
        gamma_96.append(int(round(lum * 1023.0)))

    # 2. Remove neutral tone curve BEFORE fitting 3x3 color matrix (prevents tone doubling, H11)
    xs, ys = [], []
    for ri in range(5):
        for gi in range(5):
            for bi in range(5):
                r, g, b = ri / 4.0, gi / 4.0, bi / 4.0
                ro, go, bo = cube.sample(r, g, b)
                # Undo neutral curve per channel back to pre-tone sRGB, then linearize
                r_det = srgb_decode(invert_monotone_1d(diag_in, diag_out, ro))
                g_det = srgb_decode(invert_monotone_1d(diag_in, diag_out, go))
                b_det = srgb_decode(invert_monotone_1d(diag_in, diag_out, bo))
                xs.append((srgb_decode(r), srgb_decode(g), srgb_decode(b)))
                ys.append((r_det, g_det, b_det))
    mat_q10 = solve_3x3_neutral_constrained(xs, ys)

    # 3. Compute 5(Y) x 9(Cb) x 9(Cr) 3D LUT residual deltas against REAL matrix-then-gamma output.
    #    Cb/Cr lattice nodes and deltas live in Sony's companded chroma code domain [-128, +128].
    lut3d = [0] * 405
    clipped_count = 0
    for yi in range(5):
        y_in = yi / 4.0
        for cbi in range(9):
            cb_in = chroma_code_to_linear((cbi - 4) * 32.0)
            for cri in range(9):
                cr_in = chroma_code_to_linear((cri - 4) * 32.0)
                r_in, g_in, b_in = ycbcr_to_rgb(y_in, cb_in, cr_in)

                # Target from .cube
                rt, gt, bt = cube.sample(r_in, g_in, b_in)
                yt, cbt, crt = rgb_to_ycbcr(rt, gt, bt)

                # Actual hardware stage 1 (3x3 matrix) -> stage 2 (96-knot piecewise gamma over stock)
                rl, gl, bl = srgb_decode(r_in), srgb_decode(g_in), srgb_decode(b_in)
                rm = clamp((mat_q10[0] * rl + mat_q10[1] * gl + mat_q10[2] * bl) / 1024.0, 0.0, 1.0)
                gm = clamp((mat_q10[3] * rl + mat_q10[4] * gl + mat_q10[5] * bl) / 1024.0, 0.0, 1.0)
                bm = clamp((mat_q10[6] * rl + mat_q10[7] * gl + mat_q10[8] * bl) / 1024.0, 0.0, 1.0)
                rg = eval_remapped_gamma(srgb_encode(rm), gamma_out_norm)
                gg = eval_remapped_gamma(srgb_encode(gm), gamma_out_norm)
                bg = eval_remapped_gamma(srgb_encode(bm), gamma_out_norm)
                yb, cbb, crb = rgb_to_ycbcr(rg, gg, bg)

                dy = (yt - yb) * LUT_DY_SCALE
                dcb = (chroma_linear_to_code(cbt) - chroma_linear_to_code(cbb)) * LUT_CHROMA_DELTA_SCALE
                dcr = (chroma_linear_to_code(crt) - chroma_linear_to_code(crb)) * LUT_CHROMA_DELTA_SCALE

                word, clipped = pack_lut3d_word(dy, dcb, dcr)
                if clipped:
                    clipped_count += 1
                slot = scatter[yi * 81 + cbi * 9 + cri]
                lut3d[slot] = word

    if clipped_count > 0:
        print(f"WARN: {clipped_count}/405 3D LUT entries clipped to [-64, +63]", file=sys.stderr)

    flags = BLOOK_HAS_GAMMA | BLOOK_HAS_MATRIX | BLOOK_HAS_LUT3D | BLOOK_HAS_LV_MATRIX
    if compose_matrix:
        flags |= BLOOK_MATRIX_COMPOSE

    return {
        "name": (name or cube.title or "Custom Look")[:31],
        "flags": flags,
        "gamma_seg_counts": list(STOCK_GAMMA_SEG_COUNTS),
        "gamma": gamma_96,
        "matrix_main": mat_q10,
        "matrix_lv": mat_q10,
        "lut3d": lut3d,
    }


def mat3_mul_q10(look: Sequence[int], stock: Sequence[int]) -> List[int]:
    """Compose Q10 3x3 matrices matching C mat3_mul_q10_i32(): out = clamp_s13((look * stock + 512) >> 10)."""
    out: List[int] = []
    for r in range(3):
        for c in range(3):
            acc = 512
            for k in range(3):
                acc += int(look[r * 3 + k]) * int(stock[k * 3 + c])
            v = acc >> 10
            out.append(max(-4096, min(4095, v)))
    return out


def make_parametric_recipe(spec: dict, scatter: Sequence[int]) -> dict:
    """Build a `.blook` v2 from parametric piecewise gamma + 3x3 matrix + 3D LUT tune."""
    name = spec["name"][:31]
    flags = 0
    knots = gamma_knot_inputs(STOCK_GAMMA_SEG_COUNTS)

    # Piecewise 9-segment gamma curve built on top of RX100M2's live stock exposure curve
    gamma_96 = list(STOCK_GAMMA_CURVE_96)
    if "gamma" in spec:
        g = spec["gamma"]
        mode = g.get("mode", "scurve")
        if mode == "invert":
            gamma_96 = [1023 - v for v in STOCK_GAMMA_CURVE_96]
        else:
            contrast = float(g.get("contrast", 1.0))
            lift = float(g.get("lift", 0.0))
            rolloff = float(g.get("highlight_rolloff", 0.0))
            gamma_pow = float(g.get("power", 1.0))
            gamma_96 = []
            for x in STOCK_GAMMA_NORM_96:
                x = clamp(x, 0.0, 1.0) ** gamma_pow
                if abs(contrast - 1.0) > 1e-4:
                    if x < 0.5:
                        x = 0.5 * ((2.0 * x) ** contrast)
                    else:
                        x = 1.0 - 0.5 * ((2.0 * (1.0 - x)) ** contrast)
                x = lift + x * (1.0 - lift - rolloff * (x ** 2))
                gamma_96.append(int(round(clamp(x, 0.0, 1.0) * 1023.0)))
        flags |= BLOOK_HAS_GAMMA

    # 3x3 Color Matrix (Q10, optional independent main/lv flags for isolated hardware tests)
    mat_main = [1024, 0, 0, 0, 1024, 0, 0, 0, 1024]
    mat_lv = [1024, 0, 0, 0, 1024, 0, 0, 0, 1024]
    if "matrix_q10" in spec:
        m = [int(v) for v in spec["matrix_q10"]]
        if len(m) != 9:
            raise ValueError("matrix_q10 must have 9 ints")
        if spec.get("precompose_stock_standard", False):
            m = mat3_mul_q10(m, STOCK_STANDARD_MAT_Q10)
        mat_main = m
        mat_lv = m
        flags |= BLOOK_HAS_MATRIX | BLOOK_HAS_LV_MATRIX
    if "matrix_main_only_q10" in spec:
        m = [int(v) for v in spec["matrix_main_only_q10"]]
        if len(m) != 9:
            raise ValueError("matrix_main_only_q10 must have 9 ints")
        mat_main = m
        flags |= BLOOK_HAS_MATRIX
    if "matrix_lv_only_q10" in spec:
        m = [int(v) for v in spec["matrix_lv_only_q10"]]
        if len(m) != 9:
            raise ValueError("matrix_lv_only_q10 must have 9 ints")
        mat_lv = m
        flags |= BLOOK_HAS_LV_MATRIX

    default_compose = not spec.get("precompose_stock_standard", False)
    if spec.get("compose_matrix", default_compose) and (flags & (BLOOK_HAS_MATRIX | BLOOK_HAS_LV_MATRIX)):
        flags |= BLOOK_MATRIX_COMPOSE

    # Optional 3D LUT chroma/luma tuning using CXD4132 companded chroma nodes
    lut3d = [0] * 405
    clipped_count = 0
    if "lut3d_tune" in spec:
        t = spec["lut3d_tune"]
        cr_gain = float(t.get("cr_gain", 1.0))
        cb_gain = float(t.get("cb_gain", 1.0))
        shadow_cb = float(t.get("shadow_cb", 0.0))
        shadow_cr = float(t.get("shadow_cr", 0.0))
        hi_cb = float(t.get("highlight_cb", 0.0))
        hi_cr = float(t.get("highlight_cr", 0.0))
        dy_bias = float(t.get("dy_bias", 0.0))
        hue_tweaks = t.get("hue_tweaks", [])
        for yi in range(5):
            yf = yi / 4.0
            for cbi in range(9):
                u_cb = (cbi - 4) * 32.0
                cb_lin = chroma_code_to_linear(u_cb)
                for cri in range(9):
                    u_cr = (cri - 4) * 32.0
                    cr_lin = chroma_code_to_linear(u_cr)
                    cb_t = cb_lin * cb_gain
                    cr_t = cr_lin * cr_gain
                    dy_t = dy_bias
                    if hue_tweaks:
                        rad = math.hypot(cb_t, cr_t)
                        if rad > 1e-4:
                            ang = math.degrees(math.atan2(cr_t, cb_t))
                            sat_mul = 1.0
                            ang_shift = 0.0
                            for tw in hue_tweaks:
                                center = float(tw["angle_deg"])
                                width = max(5.0, float(tw.get("width_deg", 45.0)))
                                diff = ((ang - center + 180.0) % 360.0) - 180.0
                                w = math.exp(-0.5 * (diff / (width * 0.5)) ** 2)
                                if w > 1e-4:
                                    sat_mul *= 1.0 + (float(tw.get("sat_gain", 1.0)) - 1.0) * w
                                    ang_shift += float(tw.get("hue_shift_deg", 0.0)) * w
                                    dy_t += float(tw.get("luma_shift", 0.0)) * w * min(1.0, rad * 3.5)
                            new_ang = math.radians(ang + ang_shift)
                            new_rad = rad * sat_mul
                            cb_t = new_rad * math.cos(new_ang)
                            cr_t = new_rad * math.sin(new_ang)
                    u_cb_out = chroma_linear_to_code(clamp(cb_t, -0.5, 0.5))
                    u_cr_out = chroma_linear_to_code(clamp(cr_t, -0.5, 0.5))
                    dcb = (u_cb_out - u_cb) * LUT_CHROMA_DELTA_SCALE + (1.0 - yf) * shadow_cb + yf * hi_cb
                    dcr = (u_cr_out - u_cr) * LUT_CHROMA_DELTA_SCALE + (1.0 - yf) * shadow_cr + yf * hi_cr
                    word, clipped = pack_lut3d_word(dy_t, dcb, dcr)
                    if clipped:
                        clipped_count += 1
                    slot = scatter[yi * 81 + cbi * 9 + cri]
                    lut3d[slot] = word
        flags |= BLOOK_HAS_LUT3D

    if clipped_count > 0:
        print(f"WARN [{name}]: {clipped_count}/405 3D LUT entries clipped to [-64, +63]", file=sys.stderr)

    return {
        "name": name,
        "flags": flags,
        "gamma_seg_counts": list(STOCK_GAMMA_SEG_COUNTS),
        "gamma": gamma_96,
        "matrix_main": mat_main,
        "matrix_lv": mat_lv,
        "lut3d": lut3d,
    }


def validate_look_dict(look: dict) -> None:
    """Mirror C blook_validate() range checks in Python (M3)."""
    flags = int(look["flags"])
    if (flags & ~BLOOK_VALID_FLAGS) != 0:
        raise ValueError(f"Unknown blook flags: 0x{flags:x}")
    segs = look["gamma_seg_counts"]
    if len(segs) != 9 or sum(1 << int(n) for n in segs) != 96:
        raise ValueError(f"Invalid gamma_seg_counts: {segs}")
    if len(look["gamma"]) != 96 or any(not (0 <= int(x) <= 1023) for x in look["gamma"]):
        raise ValueError("gamma entries must be 96 ints in [0, 1023]")
    for key in ("matrix_main", "matrix_lv"):
        m = look[key]
        if len(m) != 9 or any(not (-4096 <= int(x) <= 4095) for x in m):
            raise ValueError(f"{key} entries must be 9 ints in [-4096, 4095]")
    if len(look["lut3d"]) != 405 or any((int(w) & ~0x007F7F7F) != 0 for w in look["lut3d"]):
        raise ValueError("lut3d must be 405 words masked to 0x007F7F7F")


def serialize_blook(look: dict) -> bytes:
    """Serialize look dict to 2,144-byte binary `BLOK` v2 format with trailing CRC32."""
    validate_look_dict(look)
    name_bytes = look["name"].encode("ascii", errors="replace")[:31]
    name_padded = name_bytes + b"\x00" * (32 - len(name_bytes))

    body = bytearray()
    body += struct.pack("<4sII32s", BLOOK_MAGIC, BLOOK_VERSION, look["flags"], name_padded)
    body += struct.pack("<9I", *[int(x) for x in look["gamma_seg_counts"]])
    body += struct.pack("<96I", *[int(x) for x in look["gamma"]])
    body += struct.pack("<9i", *[int(x) for x in look["matrix_main"]])
    body += struct.pack("<9hH", *[int(x) for x in look["matrix_lv"]], 0)
    body += struct.pack("<405I", *[int(x) for x in look["lut3d"]])
    crc = zlib.crc32(body) & 0xFFFFFFFF
    body += struct.pack("<I", crc)
    assert len(body) == 2144, f"Unexpected blook v2 size: {len(body)}"
    return bytes(body)


def deserialize_blook(blob: bytes) -> dict:
    """Parse and validate a 2,144-byte `BLOK` v2 binary back into a look dict."""
    if len(blob) != 2144:
        raise ValueError(f"Expected 2144-byte .blook v2 file, got {len(blob)}")
    magic, version, flags, raw_name = struct.unpack_from("<4sII32s", blob, 0)
    if magic != BLOOK_MAGIC:
        raise ValueError(f"Bad .blook magic: {magic!r}")
    if version != BLOOK_VERSION:
        raise ValueError(f"Unsupported .blook version: {version} (expected {BLOOK_VERSION})")
    expected_crc = zlib.crc32(blob[:-4]) & 0xFFFFFFFF
    actual_crc = struct.unpack_from("<I", blob, 2140)[0]
    if actual_crc != expected_crc:
        raise ValueError(f"CRC32 mismatch: got 0x{actual_crc:08x}, expected 0x{expected_crc:08x}")

    off = 44
    seg_counts = list(struct.unpack_from("<9I", blob, off))
    off += 36
    gamma = list(struct.unpack_from("<96I", blob, off))
    off += 384
    matrix_main = list(struct.unpack_from("<9i", blob, off))
    off += 36
    lv_vals = struct.unpack_from("<9hH", blob, off)
    matrix_lv = list(lv_vals[:9])
    off += 20
    lut3d = list(struct.unpack_from("<405I", blob, off))
    off += 1620
    assert off == 2140

    name = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="replace")
    look = {
        "name": name,
        "flags": flags,
        "gamma_seg_counts": seg_counts,
        "gamma": gamma,
        "matrix_main": matrix_main,
        "matrix_lv": matrix_lv,
        "lut3d": lut3d,
    }
    validate_look_dict(look)
    return look


def main() -> None:
    ap = argparse.ArgumentParser(description="Compile .cube LUT or recipes.json into RX100 II .blook v2 files")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_cube = sub.add_parser("cube", help="Compile a single .cube file to .blook")
    p_cube.add_argument("input", type=pathlib.Path, help="Input .cube 3D LUT")
    p_cube.add_argument("-o", "--output", type=pathlib.Path, required=True, help="Output .blook file")
    p_cube.add_argument("--name", type=str, default=None, help="Override on-camera display name (<=31 ASCII chars)")
    p_cube.add_argument("--raw-matrix", action="store_true", help="Overwrite ISP matrix directly instead of composing with stock")
    p_cube.add_argument("--scatter", type=pathlib.Path, default=DEFAULT_SCATTER_PATH)

    p_rec = sub.add_parser("recipes", help="Compile all presets from a recipes.json file into an output folder")
    p_rec.add_argument("input", type=pathlib.Path, help="Input recipes.json")
    p_rec.add_argument("-o", "--outdir", type=pathlib.Path, required=True, help="Output directory for .blook files")
    p_rec.add_argument("--stock", type=pathlib.Path, help="JSON with another camera's stock colors (tools/rx100_test.py)")
    p_rec.add_argument("--scatter", type=pathlib.Path, default=DEFAULT_SCATTER_PATH)

    args = ap.parse_args()
    scatter = load_scatter_map(args.scatter)

    if args.cmd == "cube":
        cube = CubeLUT.from_file(args.input)
        look = compile_cube(cube, scatter, name=args.name, compose_matrix=not args.raw_matrix)
        blob = serialize_blook(look)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_bytes(blob)
        print(f"Wrote {args.output} ({len(blob)} bytes, name={look['name']!r}, flags=0x{look['flags']:x})")
    elif args.cmd == "recipes":
        if args.stock:
            st = json.loads(args.stock.read_text(encoding="utf-8"))
            use_stock(st["segments"], st["gamma"], st["matrix"])
        specs = json.loads(args.input.read_text(encoding="utf-8"))
        args.outdir.mkdir(parents=True, exist_ok=True)
        seen_slots = set()
        for spec in specs:
            slot = spec.get("creative_style_slot")
            if slot is not None:
                if slot not in VALID_CUSTOM_STYLE_SLOTS:
                    raise ValueError(f"Invalid RX100 II Creative Style slot {slot}; allowed: {sorted(VALID_CUSTOM_STYLE_SLOTS)}")
                if slot in seen_slots:
                    raise ValueError(f"Duplicate Creative Style slot {slot} in {args.input}")
                seen_slots.add(slot)
                out_name = f"slot_{slot:02d}.blook"
            else:
                out_name = spec["filename"]
            look = make_parametric_recipe(spec, scatter)
            blob = serialize_blook(look)
            out_path = args.outdir / out_name
            out_path.parent.mkdir(parents=True, exist_ok=True)
            out_path.write_bytes(blob)
            print(f"Wrote {out_path} ({len(blob)} bytes, slot={slot}, name={look['name']!r})")


if __name__ == "__main__":
    main()

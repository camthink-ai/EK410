#!/usr/bin/env python3
"""Generate main/font_latin.h and main/font_latin.c — proportional Inter Medium
Latin-1 + extended typographic glyphs (204 code points).

Source font: Inter Medium (SIL Open Font License 1.1).
The font file is not committed — point EK410_LATIN_FONT at a copy of
Inter-Medium.ttf (from Inter v4.1 extras/ttf/Inter-Medium.ttf):
  https://github.com/rsms/inter/releases/tag/v4.1
Verified input: Version 4.1,
  sha256 97ad806f526e41546d46365bb3a393145f75b7b1568913db74549ad8b8dba872

Output combines:
  - 4 native hinted 1-bit bitmap tiers for scales 1..4 (cell_h = 16, 32, 48, 64)
  - 1 high-resolution 8-bit SDF tier (cell_h = 36, spread = 4.0) for scales >= 5
    so large text (up to scale 13 = 208 px) renders with crisp curves and no
    pixelation while keeping total flash around ~150 KB.

Usage:
  EK410_LATIN_FONT=/path/to/Inter-Medium.ttf python3 tools/gen_font_latin.py
"""
import hashlib
import math
import os
import sys
from pathlib import Path
import numpy as np
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[1]
FONT_NAME = "Inter"
FONT_STYLE = "Medium"
FONT_SHA256 = "97ad806f526e41546d46365bb3a393145f75b7b1568913db74549ad8b8dba872"
FONT_CANDIDATES = [
    os.environ.get("EK410_LATIN_FONT", ""),
    str(ROOT / "assets/fonts/Inter-Medium.ttf"),
]

FONT_H = 16
NATIVE_TIERS = [
    # (scale, cell_h, font_px, baseline_y, threshold)
    (1, 16, 14, 13, 136),
    (2, 32, 28, 25, 128),
    (3, 48, 42, 38, 128),
    (4, 64, 56, 51, 128),
]

REF_CELL_H = 256
REF_FONT_PX = round(0.88 * REF_CELL_H)  # 225

SDF_CELL_H = 36
SDF_SPREAD = 4.0
SDF_SS = 10
SDF_CELL_HI = SDF_CELL_H * SDF_SS       # 360
SDF_FONT_HI = round(0.88 * SDF_CELL_HI) # 317
SDF_BASE_HI = round(0.79 * SDF_CELL_HI) # 284
SDF_MARGIN_TEX = 6
SDF_KEEP_MIN_TEX = -2.2

EXTRA_CPS = [
    0x2013,  # EN DASH
    0x2014,  # EM DASH
    0x2018,  # LEFT SINGLE QUOTATION MARK
    0x2019,  # RIGHT SINGLE QUOTATION MARK
    0x201C,  # LEFT DOUBLE QUOTATION MARK
    0x201D,  # RIGHT DOUBLE QUOTATION MARK
    0x2022,  # BULLET
    0x2026,  # HORIZONTAL ELLIPSIS
    0x20AC,  # EURO SIGN
    0x2122,  # TRADE MARK SIGN
    0x2190,  # LEFTWARDS ARROW
    0x2191,  # UPWARDS ARROW
    0x2192,  # RIGHTWARDS ARROW
    0x2193,  # DOWNWARDS ARROW
]


def build_codepoints():
    cps = list(range(0x0020, 0x007F))
    cps.extend(cp for cp in range(0x00A0, 0x0100) if cp != 0x00AD)
    cps.extend(EXTRA_CPS)
    assert cps == sorted(set(cps)), "codepoints must be strictly increasing"
    assert len(cps) == 204, f"unexpected count {len(cps)}"
    return cps


def dt_1d(f: np.ndarray) -> np.ndarray:
    """1D squared Euclidean distance transform (Felzenszwalb & Huttenlocher)."""
    n = f.shape[0]
    v = np.zeros(n, dtype=np.int32)
    z = np.zeros(n + 1, dtype=np.float64)
    k = 0
    v[0] = 0
    z[0] = -1e18
    z[1] = 1e18
    for q in range(1, n):
        fq = float(f[q])
        while True:
            r = int(v[k])
            s = ((fq + q * q) - (float(f[r]) + r * r)) / (2.0 * (q - r))
            if s <= z[k]:
                k -= 1
            else:
                break
        k += 1
        v[k] = q
        z[k] = s
        z[k + 1] = 1e18

    d = np.empty(n, dtype=np.float64)
    k = 0
    for q in range(n):
        while z[k + 1] < q:
            k += 1
        r = int(v[k])
        diff = q - r
        d[q] = diff * diff + float(f[r])
    return d


def edt_2d_sq(target: np.ndarray) -> np.ndarray:
    """Exact 2D squared Euclidean distance to nearest True cell in target."""
    f = np.where(target, 0.0, 1e12).astype(np.float64)
    h, w = f.shape
    tmp = np.empty_like(f)
    for y in range(h):
        tmp[y] = dt_1d(f[y])
    out = np.empty_like(f)
    for x in range(w):
        out[:, x] = dt_1d(tmp[:, x])
    return out


def pack_1bit(mask: np.ndarray) -> bytes:
    """Pack boolean 2D array (bh, bw) row-major MSB-first."""
    bh, bw = mask.shape
    stride = (bw + 7) >> 3
    out = bytearray(bh * stride)
    for y in range(bh):
        row = mask[y]
        base = y * stride
        for x in range(bw):
            if row[x]:
                out[base + (x >> 3)] |= 0x80 >> (x & 7)
    return bytes(out)


def raster_native_tier(font_path: str, cps: list[int], adv16: list[int],
                       scale: int, cell_h: int, font_px: int,
                       baseline_y: int, threshold: int):
    font = ImageFont.truetype(font_path, font_px)
    pad_x = cell_h
    pad_y = max(8, cell_h // 2)
    cw = cell_h * 4
    ch = cell_h + 2 * pad_y

    glyphs = []
    pool = bytearray()

    for idx, cp in enumerate(cps):
        nominal_adv = (adv16[idx] * scale + 8) >> 4
        if cp in (0x0020, 0x00A0):
            glyphs.append((0, nominal_adv, 0, 0, 0, 0))
            continue

        im = Image.new("L", (cw, ch), 255)
        ImageDraw.Draw(im).text(
            (pad_x, pad_y + baseline_y), chr(cp), font=font, anchor="ls", fill=0
        )
        arr = np.asarray(im, dtype=np.uint8)
        fg = arr < threshold
        ys, xs = np.nonzero(fg)
        assert len(xs) > 0, f"unexpected blank glyph U+{cp:04X} at scale {scale}"

        min_x = int(xs.min()) - pad_x
        max_x = int(xs.max()) - pad_x
        min_y = int(ys.min()) - pad_y
        max_y = int(ys.max()) - pad_y

        # Shift horizontally only if left overhang is negative
        bx = min_x if min_x >= 0 else 0
        bw = max_x - min_x + 1

        # Keep vertical ink inside [0, cell_h) without clipping accents/descenders
        by = min_y
        bh = max_y - min_y + 1
        if by < 0:
            by = 0
        if by + bh > cell_h:
            if bh <= cell_h:
                by = cell_h - bh
            else:
                # Taller than cell_h (rare at 16px): keep top & trim bottom only if needed
                by = 0
                bh = cell_h

        src_x0 = pad_x + min_x
        src_y0 = pad_y + min_y
        crop = fg[src_y0:src_y0 + bh, src_x0:src_x0 + bw]
        assert crop.shape == (bh, bw)

        adv = max(nominal_adv, bx + bw + (1 if bx + bw >= nominal_adv else 0))
        if adv > 255:
            adv = 255
        assert bx + bw <= adv <= 255

        packed = pack_1bit(crop)
        off = len(pool)
        pool.extend(packed)
        glyphs.append((off, adv, bx, by, bw, bh))

    return glyphs, bytes(pool)


def raster_sdf_tier(font_path: str, cps: list[int], adv16: list[int]):
    font = ImageFont.truetype(font_path, SDF_FONT_HI)
    pad_tex = SDF_MARGIN_TEX
    pad_hi = pad_tex * SDF_SS

    glyphs = []
    pool = bytearray()

    for idx, cp in enumerate(cps):
        if cp in (0x0020, 0x00A0):
            glyphs.append((0, 0, 0, 0, 0))
            continue

        adv_hi_nom = max(int(math.ceil(adv16[idx] * SDF_CELL_HI / REF_CELL_H)), SDF_CELL_HI // 4)
        tex_w = max(8, (adv_hi_nom + SDF_SS - 1) // SDF_SS + 2 * pad_tex + 8)
        tex_h = SDF_CELL_H + 2 * pad_tex
        cw = tex_w * SDF_SS
        ch = tex_h * SDF_SS

        im = Image.new("L", (cw, ch), 255)
        ImageDraw.Draw(im).text(
            (pad_hi, pad_hi + SDF_BASE_HI), chr(cp), font=font, anchor="ls", fill=0
        )
        arr = np.asarray(im, dtype=np.uint8)
        fg = arr < 128
        ys, xs = np.nonzero(fg)
        assert len(xs) > 0, f"unexpected blank SDF glyph U+{cp:04X}"

        min_x_hi = int(xs.min()) - pad_hi
        max_x_hi = int(xs.max()) - pad_hi
        min_y_hi = int(ys.min()) - pad_hi
        max_y_hi = int(ys.max()) - pad_hi
        bh_hi = max_y_hi - min_y_hi + 1

        dx_hi = -min_x_hi if min_x_hi < 0 else 0
        dy_hi = 0
        if min_y_hi < 0:
            dy_hi = -min_y_hi
        elif max_y_hi >= SDF_CELL_HI and bh_hi <= SDF_CELL_HI:
            dy_hi = (SDF_CELL_HI - 1) - max_y_hi

        if dx_hi != 0 or dy_hi != 0 or bh_hi > SDF_CELL_HI:
            cw_adj = cw + dx_hi + SDF_SS
            im = Image.new("L", (cw_adj, ch), 255)
            ImageDraw.Draw(im).text(
                (pad_hi + dx_hi, pad_hi + SDF_BASE_HI + dy_hi),
                chr(cp), font=font, anchor="ls", fill=0,
            )
            arr = np.asarray(im, dtype=np.uint8)
            fg = arr < 128
            # Keep tall glyphs (e.g. '|') strictly inside [0, SDF_CELL_HI).
            fg[:pad_hi, :] = False
            fg[pad_hi + SDF_CELL_HI:, :] = False
            ys, xs = np.nonzero(fg)
            assert len(xs) > 0, f"unexpected blank SDF glyph U+{cp:04X} after shift"
            cw = cw_adj

        # Ensure adv16[idx] accommodates SDF ink without clipping at scales 5..13
        max_x_hi = int(xs.max()) - pad_hi
        min_adv16 = int(math.ceil((max_x_hi + 6) * REF_CELL_H / SDF_CELL_HI))
        if min_adv16 > adv16[idx]:
            adv16[idx] = min_adv16

        # Crop to ink bbox +/- pad_hi before running 2D EDT for speed
        x0 = max(0, int(xs.min()) - pad_hi)
        x1 = min(cw, int(xs.max()) + pad_hi + 1)
        y0 = max(0, int(ys.min()) - pad_hi)
        y1 = min(ch, int(ys.max()) + pad_hi + 1)

        # Align crop origin to SDF_SS grid in texel space
        tx0 = x0 // SDF_SS
        ty0 = y0 // SDF_SS
        tx1 = (x1 + SDF_SS - 1) // SDF_SS
        ty1 = (y1 + SDF_SS - 1) // SDF_SS
        sub_fg = fg[ty0 * SDF_SS:ty1 * SDF_SS, tx0 * SDF_SS:tx1 * SDF_SS]

        d_bg = np.sqrt(edt_2d_sq(~sub_fg))
        d_fg = np.sqrt(edt_2d_sq(sub_fg))
        sd_hi = np.where(sub_fg, d_bg - 0.5, -(d_fg - 0.5))

        # Sample at SDF texel centers (sx + 0.5) * SS
        sample_y = np.arange(ty1 - ty0) * SDF_SS + (SDF_SS // 2)
        sample_x = np.arange(tx1 - tx0) * SDF_SS + (SDF_SS // 2)
        sd_tex = sd_hi[np.ix_(sample_y, sample_x)] / float(SDF_SS)

        keep = sd_tex >= SDF_KEEP_MIN_TEX
        ky, kx = np.nonzero(keep)
        assert len(kx) > 0

        ky0, ky1 = int(ky.min()), int(ky.max()) + 1
        kx0, kx1 = int(kx.min()), int(kx.max()) + 1

        cropped_sd = sd_tex[ky0:ky1, kx0:kx1]
        quant = np.clip(np.rint(128.0 + (cropped_sd / SDF_SPREAD) * 127.0), 0, 255).astype(np.uint8)

        # Verify border texels stay safely below threshold 128 so bilinear edges never clip
        assert quant[0, :].max() < 128 and quant[-1, :].max() < 128, f"U+{cp:04X} Y edge >=128"
        assert quant[:, 0].max() < 128 and quant[:, -1].max() < 128, f"U+{cp:04X} X edge >=128"

        bx = (tx0 + kx0) - pad_tex
        by = (ty0 + ky0) - pad_tex
        bh, bw = quant.shape
        assert -128 <= bx <= 127 and -128 <= by <= 127
        assert 1 <= bw <= 255 and 1 <= bh <= 255

        # Verify zero clipping of active SDF contour (>= 128) against [0, adv) x [0, SDF_CELL_H].
        ink_y, ink_x = np.nonzero(quant >= 128)
        assert len(ink_x) > 0, f"U+{cp:04X} no active SDF contour"
        adv_sdf = adv16[idx] * float(SDF_CELL_H) / float(REF_CELL_H)
        assert (bx + ink_x + 0.5).min() >= 0.0, f"U+{cp:04X} SDF left clip"
        assert (bx + ink_x + 0.5).max() <= adv_sdf, f"U+{cp:04X} SDF right clip"
        assert (by + ink_y + 0.5).min() >= 0.0, f"U+{cp:04X} SDF top clip"
        assert (by + ink_y + 0.5).max() <= float(SDF_CELL_H), f"U+{cp:04X} SDF bot clip"

        off = len(pool)
        pool.extend(quant.tobytes())
        glyphs.append((off, bx, by, bw, bh))

    return glyphs, bytes(pool)


def format_u8_array(name: str, data: bytes, indent: str = "    ") -> str:
    lines = [f"static const uint8_t {name}[{len(data)}] = {{"]
    for i in range(0, len(data), 16):
        chunk = data[i:i + 16]
        lines.append(indent + ", ".join(f"0x{b:02X}" for b in chunk) + ",")
    lines.append("};")
    return "\n".join(lines)


def main() -> None:
    path = next((p for p in FONT_CANDIDATES if p and Path(p).is_file()), None)
    if path is None:
        raise SystemExit(
            f"{FONT_NAME} {FONT_STYLE} not found: set EK410_LATIN_FONT=<path to Inter-Medium.ttf>"
        )
    digest = hashlib.sha256(Path(path).read_bytes()).hexdigest()
    if digest != FONT_SHA256:
        print(
            f"warning: {path}\n  sha256 {digest}\n  differs from verified input {FONT_SHA256}",
            file=sys.stderr,
        )

    probe = ImageFont.truetype(path, REF_FONT_PX)
    gname = probe.getname()
    if gname[0] != FONT_NAME or FONT_STYLE not in gname[1]:
        raise SystemExit(f"{path} is {gname}, expected ({FONT_NAME}, {FONT_STYLE})")

    cps = build_codepoints()
    adv16 = []
    for cp in cps:
        w = int(round(probe.getlength(chr(cp))))
        if w < 1:
            w = 1
        adv16.append(w)

    # Generate SDF first so any rare overhang adjustment updates adv16 before native checks
    sdf_glyphs, sdf_pool = raster_sdf_tier(path, cps, adv16)

    native_results = []
    for scale, cell_h, font_px, baseline_y, thr in NATIVE_TIERS:
        glyphs, pool = raster_native_tier(
            path, cps, adv16, scale, cell_h, font_px, baseline_y, thr
        )
        native_results.append((scale, glyphs, pool))

    # Write main/font_latin.h
    h_path = ROOT / "main/font_latin.h"
    h_path.write_text(
        f"""/* Auto-generated by tools/gen_font_latin.py — proportional Inter Medium
 * Source font: Inter Medium, SIL Open Font License 1.1.
 */
#ifndef FONT_LATIN_H
#define FONT_LATIN_H

#include <stdbool.h>
#include <stdint.h>

#define FONT_H 16
#define FONT_LATIN_COUNT {len(cps)}

#ifdef __cplusplus
extern "C" {{
#endif

int font_latin_glyph_count(void);
int font_latin_index(uint32_t cp);
bool font_latin_has(uint32_t cp);
int font_latin_advance_px(uint32_t cp, int scale);
bool font_latin_pixel(uint32_t cp, int scale, int lx, int ly);

#ifdef __cplusplus
}}
#endif

#endif /* FONT_LATIN_H */
""",
        encoding="utf-8",
    )

    # Write main/font_latin.c
    c_path = ROOT / "main/font_latin.c"
    parts = [
        "/* Auto-generated by tools/gen_font_latin.py — proportional Inter Medium\n"
        " * Source font: Inter Medium, SIL Open Font License 1.1.\n"
        " */\n"
        '#include "font_latin.h"\n'
        "#include <stddef.h>\n\n"
        "#define SDF_CELL_H 36\n\n"
        "typedef struct {\n"
        "    uint32_t offset;\n"
        "    uint8_t adv;\n"
        "    uint8_t bx;\n"
        "    uint8_t by;\n"
        "    uint8_t bw;\n"
        "    uint8_t bh;\n"
        "} latin_bmp_glyph_t;\n\n"
        "typedef struct {\n"
        "    uint32_t offset;\n"
        "    int8_t bx;\n"
        "    int8_t by;\n"
        "    uint8_t bw;\n"
        "    uint8_t bh;\n"
        "} latin_sdf_glyph_t;\n\n"
    ]

    # Codepoint table
    cp_lines = ["static const uint16_t s_latin_cp[FONT_LATIN_COUNT] = {"]
    for i in range(0, len(cps), 12):
        cp_lines.append("    " + ", ".join(f"0x{cp:04X}" for cp in cps[i:i + 12]) + ",")
    cp_lines.append("};")
    parts.append("\n".join(cp_lines) + "\n\n")

    # Reference advance table (16x scale)
    adv_lines = ["static const uint16_t s_latin_adv16[FONT_LATIN_COUNT] = {"]
    for i in range(0, len(adv16), 16):
        adv_lines.append("    " + ", ".join(f"{a}" for a in adv16[i:i + 16]) + ",")
    adv_lines.append("};")
    parts.append("\n".join(adv_lines) + "\n\n")

    # 4 Native bitmap tiers
    for scale, glyphs, pool in native_results:
        parts.append(format_u8_array(f"s_bmp_pool_{scale}", pool) + "\n\n")
        glines = [f"static const latin_bmp_glyph_t s_bmp_glyphs_{scale}[FONT_LATIN_COUNT] = {{"]
        for off, adv, bx, by, bw, bh in glyphs:
            glines.append(f"    {{ {off}U, {adv}, {bx}, {by}, {bw}, {bh} }},")
        glines.append("};")
        parts.append("\n".join(glines) + "\n\n")

    parts.append(
        "static const latin_bmp_glyph_t *const s_bmp_glyphs[4] = {\n"
        "    s_bmp_glyphs_1, s_bmp_glyphs_2, s_bmp_glyphs_3, s_bmp_glyphs_4\n"
        "};\n"
        "static const uint8_t *const s_bmp_pools[4] = {\n"
        "    s_bmp_pool_1, s_bmp_pool_2, s_bmp_pool_3, s_bmp_pool_4\n"
        "};\n\n"
    )

    # SDF tier
    parts.append(format_u8_array("s_sdf_pool", sdf_pool) + "\n\n")
    slines = ["static const latin_sdf_glyph_t s_sdf_glyphs[FONT_LATIN_COUNT] = {"]
    for off, bx, by, bw, bh in sdf_glyphs:
        slines.append(f"    {{ {off}U, {bx}, {by}, {bw}, {bh} }},")
    slines.append("};")
    parts.append("\n".join(slines) + "\n\n")

    # Runtime functions
    parts.append(
        """int font_latin_glyph_count(void)
{
    return FONT_LATIN_COUNT;
}

int font_latin_index(uint32_t cp)
{
    if (cp >= 0x0020U && cp <= 0x007EU) {
        return (int)(cp - 0x0020U);
    }
    if (cp >= 0x00A0U && cp <= 0x00FFU && cp != 0x00ADU) {
        int idx = 95 + (int)(cp - 0x00A0U);
        if (cp > 0x00ADU) {
            idx--;
        }
        return idx;
    }
    int lo = 190;
    int hi = FONT_LATIN_COUNT - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        uint32_t v = s_latin_cp[mid];
        if (v == cp) {
            return mid;
        }
        if (v < cp) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return -1;
}

bool font_latin_has(uint32_t cp)
{
    return font_latin_index(cp) >= 0;
}

int font_latin_advance_px(uint32_t cp, int scale)
{
    if (scale < 1) {
        scale = 1;
    }
    int idx = font_latin_index(cp);
    if (idx < 0) {
        idx = (int)('?' - 0x0020U);
    }
    if (scale <= 4) {
        return (int)s_bmp_glyphs[scale - 1][idx].adv;
    }
    return (int)(((uint32_t)s_latin_adv16[idx] * (uint32_t)scale + 8U) >> 4);
}

bool font_latin_pixel(uint32_t cp, int scale, int lx, int ly)
{
    if (scale < 1 || lx < 0 || ly < 0 || ly >= FONT_H * scale) {
        return false;
    }
    int idx = font_latin_index(cp);
    if (idx < 0) {
        return false;
    }

    if (scale <= 4) {
        const latin_bmp_glyph_t *g = &s_bmp_glyphs[scale - 1][idx];
        if (g->bw == 0 || g->bh == 0) {
            return false;
        }
        int rx = lx - (int)g->bx;
        int ry = ly - (int)g->by;
        if (rx < 0 || ry < 0 || rx >= (int)g->bw || ry >= (int)g->bh) {
            return false;
        }
        uint32_t stride = ((uint32_t)g->bw + 7U) >> 3;
        const uint8_t *bits = &s_bmp_pools[scale - 1][g->offset];
        uint8_t byte = bits[(uint32_t)ry * stride + ((uint32_t)rx >> 3)];
        return ((byte >> (7 - (rx & 7))) & 1U) != 0U;
    }

    const latin_sdf_glyph_t *g = &s_sdf_glyphs[idx];
    if (g->bw == 0 || g->bh == 0) {
        return false;
    }
    int32_t cell_h = (int32_t)FONT_H * (int32_t)scale;
    int32_t u256 = ((2 * (int32_t)lx + 1) * SDF_CELL_H * 128) / cell_h - 128;
    int32_t v256 = ((2 * (int32_t)ly + 1) * SDF_CELL_H * 128) / cell_h - 128;
    int32_t ux = u256 - ((int32_t)g->bx << 8);
    int32_t vy = v256 - ((int32_t)g->by << 8);
    if (ux < 0 || vy < 0 || ux >= ((int32_t)g->bw << 8) || vy >= ((int32_t)g->bh << 8)) {
        return false;
    }

    int32_t x0 = ux >> 8;
    int32_t y0 = vy >> 8;
    int32_t x1 = (x0 + 1 < (int32_t)g->bw) ? (x0 + 1) : x0;
    int32_t y1 = (y0 + 1 < (int32_t)g->bh) ? (y0 + 1) : y0;
    uint32_t wx = (uint32_t)(ux & 0xFF);
    uint32_t wy = (uint32_t)(vy & 0xFF);
    uint32_t ix = 256U - wx;
    uint32_t iy = 256U - wy;

    const uint8_t *p = &s_sdf_pool[g->offset];
    uint32_t row0 = (uint32_t)y0 * (uint32_t)g->bw;
    uint32_t row1 = (uint32_t)y1 * (uint32_t)g->bw;
    uint32_t p00 = p[row0 + (uint32_t)x0];
    uint32_t p01 = p[row0 + (uint32_t)x1];
    uint32_t p10 = p[row1 + (uint32_t)x0];
    uint32_t p11 = p[row1 + (uint32_t)x1];

    uint32_t top = p00 * ix + p01 * wx;
    uint32_t bot = p10 * ix + p11 * wx;
    uint32_t val = (top * iy + bot * wy + 32768U) >> 16;
    return val >= 128U;
}
"""
    )

    c_path.write_text("".join(parts), encoding="utf-8")

    total_bytes = sum(len(p) for _, _, p in native_results) + len(sdf_pool)
    print(
        f"wrote {h_path} & {c_path}: {len(cps)} glyphs, "
        f"native={sum(len(p) for _, _, p in native_results)}B "
        f"({[len(p) for _, _, p in native_results]}), "
        f"sdf={len(sdf_pool)}B, raw_data={total_bytes}B"
    )


if __name__ == "__main__":
    main()

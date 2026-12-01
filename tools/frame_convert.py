#!/usr/bin/env python3
"""Convert an image into the raw native frame that a `displayUrl` / `wakeUrl`
fetch streams straight to the panel (the same bytes `uploadFrame` takes).

Native layout (main/epd709.h; stream_raw_native / stream_render_unlocked in
main/app_epd.c):
- Two driver ICs side by side: CS0 drives native x 0..599, CS1 x 600..1199 of a
  1200 x 1600 portrait raster.
- Frame = CS0 half (1600 lines x 300 bytes) followed by the CS1 half,
  960000 bytes in total.
- Each byte packs 2 native pixels, high nibble = left one.
- Logical landscape 1600x1200 is that raster rotated 90 deg CCW:
  lx = ny, ly = 1199 - nx  (inverse: nx = 1199 - ly, ny = lx).
- Logical portrait 1200x1600 is the raster as it is (lx = nx, ly = ny).

Colour codes (4 bits): BLACK=0x0 WHITE=0x1 YELLOW=0x2 RED=0x3 BLUE=0x5 GREEN=0x6.

Three ways to pick the codes:
- default: each pixel to the nearest of the six (pure RGB). Flat diagrams keep
  their flat colours; gradients get bands. Right for a picture that is already
  drawn in the six colours.
- --dither panel (the same as `--dither`): serpentine Floyd-Steinberg on the
  six inks as the panel shows them, with the rule the firmware's own dither
  uses (main/img_dither.c): a near-neutral pixel only takes black or white,
  so grey text and grey areas stay grey. Photos, gradients, anti-aliased text.
- --dither console: exactly what the web console does when it pushes a picture
  (main/www/index.html: E6_INK, prepEinkSample, ditherE6Buffer), verified
  pixel for pixel against that code. It has no rule for grey: the panel's
  colour inks are dark, so a mid-grey comes out as speckle of white, yellow,
  red, blue and green.

Both dithers lift the shadows a little (x^0.92) and add contrast (1.12) first,
and cap the diffused error at 210.

Usage: python3 frame_convert.py input.png -o frame.bin [--dither [panel|console]]
                                         [--fit stretch|contain|cover] [--portrait]
Then serve it:  python3 -m http.server 8000  (in the same directory)
"""
import argparse
from PIL import Image, ImageOps

PANEL_W, PANEL_H = 1600, 1200  # logical landscape
NATIVE_W, NATIVE_H = 1200, 1600
CS_PX = 600  # pixels per driver IC
CS_BYTES = CS_PX // 2  # 300 bytes per native line
HALF_BYTES = CS_BYTES * NATIVE_H  # 480000 per driver IC

PALETTE = (
    (0x0, (0, 0, 0)),       # black
    (0x1, (255, 255, 255)), # white
    (0x2, (255, 255, 0)),   # yellow
    (0x3, (255, 0, 0)),     # red
    (0x5, (0, 0, 255)),     # blue
    (0x6, (0, 255, 0)),     # green
)

# The six inks as the panel shows them (the console's E6_INK, the firmware's
# kInkRgb) and their codes.
E6_INK = (
    (0x0, (22, 22, 22)),    # black
    (0x1, (248, 248, 242)), # white
    (0x2, (228, 198, 42)),  # yellow
    (0x3, (188, 42, 40)),   # red
    (0x5, (42, 72, 158)),   # blue
    (0x6, (42, 122, 68)),   # green
)
BLACK_RGB, WHITE_RGB = E6_INK[0][1], E6_INK[1][1]
NEUTRAL_WHITE = (255.0, 255.0, 255.0)  # a grey dot's error is booked against this
NEUTRAL_SPREAD = 8                      # channels closer than this make a grey
# SoftAP / firmware: hard grey below 32; soft zone to 64 needs a near chromatic ink.
NEUTRAL_SOFT = 64
NEUTRAL_SOFT_NEAR = 5000
_CHR_INK = tuple(rgb for code, rgb in E6_INK if code not in (0x0, 0x1))
SOFT_CAP = 210.0


def _bayer(n):
    m = [[0]]
    while len(m) < n:
        k = len(m)
        m = [[4 * v for v in row] + [4 * v + 2 for v in row] for row in m] + \
            [[4 * v + 3 for v in row] + [4 * v + 1 for v in row] for row in m]
    top = n * n
    return [[(v + 0.5) * 255.0 / top for v in row] for row in m]


_BAYER8 = _bayer(8)


def nearest_code(rgb):
    best, bestd = 0x1, 1 << 30
    for code, (r, g, b) in PALETTE:
        d = (rgb[0] - r) ** 2 + (rgb[1] - g) ** 2 + (rgb[2] - b) ** 2
        if d < bestd:
            best, bestd = code, d
    return best


def pack_native(code, portrait=False):
    """Byte for byte what stream_render_unlocked() sends for a logical image:
    `code(lx, ly)` returns the 4-bit colour of a logical pixel — of a
    1600x1200 landscape image, or of a 1200x1600 portrait one."""
    out = bytearray()
    for csx in range(2):
        for ny in range(NATIVE_H):
            for b in range(CS_BYTES):
                nx = csx * CS_PX + b * 2
                if portrait:
                    hi = code(nx, ny)
                    lo = code(nx + 1, ny)
                else:
                    hi = code(ny, NATIVE_W - 1 - nx)
                    lo = code(ny, NATIVE_W - 1 - (nx + 1))
                out.append(((hi & 0x0F) << 4) | (lo & 0x0F))
    return out


def _pairs(values):
    return bytes(((a & 0x0F) << 4) | (b & 0x0F) for a, b in zip(values[0::2], values[1::2]))


def pack_codes(codes, portrait=False):
    """pack_native() for a finished code image: a flat sequence, one code per
    logical pixel, row by row — 1600x1200 landscape or 1200x1600 portrait."""
    half0 = bytearray()
    half1 = bytearray()
    if portrait:
        # ny = ly, nx = lx: two halves of every logical row.
        for ny in range(NATIVE_H):
            row = codes[ny * NATIVE_W:(ny + 1) * NATIVE_W]
            half0 += _pairs(row[:CS_PX])
            half1 += _pairs(row[CS_PX:])
        return bytes(half0) + bytes(half1)
    # lx = ny, ly = 1199 - nx: for a native line ny, run down logical column
    # ny from ly 1199 to 0, then split it into the two halves.
    span = NATIVE_H * PANEL_W
    for ny in range(NATIVE_H):
        col = codes[ny:span:PANEL_W]      # codes[ly * 1600 + ny], ly = 0..1199
        col = col[::-1]                   # index nx → ly = 1199 - nx
        half0 += _pairs(col[:CS_PX])
        half1 += _pairs(col[CS_PX:])
    return bytes(half0) + bytes(half1)


def _clamp8(v):
    return 0.0 if v < 0 else (255.0 if v > 255 else v)


def _lift(c):
    """prepEinkSample.lift: x^0.92 (slight shadow lift), then 1.12 contrast."""
    x = c / 255.0
    x = min(1.0, max(0.0, x)) ** 0.92
    x = (x - 0.5) * 1.12 + 0.5
    return _clamp8(x * 255.0)


_LIFT = tuple(_lift(c) for c in range(256))   # of whole source bytes


def _redmean2(r, g, b, pr, pg, pb):
    rm = (r + pr) / 2.0
    dr, dg, db = r - pr, g - pg, b - pb
    return (2 + rm / 256.0) * dr * dr + 4 * dg * dg + (2 + (255 - rm) / 256.0) * db * db


def _nearest_ink(r, g, b):
    """The console's nearestE6Ink: first ink of the smallest distance wins."""
    bd = 1e15
    best = 0x1
    br = bg = bb = 0.0
    for code, (pr, pg, pb) in E6_INK:
        d = _redmean2(r, g, b, pr, pg, pb)
        if d < bd:
            bd, best = d, code
            br, bg, bb = pr, pg, pb
    return best, br, bg, bb


def _soft(e):
    if e > SOFT_CAP:
        return SOFT_CAP
    if e < -SOFT_CAP:
        return -SOFT_CAP
    return e


def dither_e6(rgb, w, h, grey_neutral=True, neutral_spread=NEUTRAL_SPREAD, white_from=None,
              black_to=None, pattern="fs", neutral_soft=NEUTRAL_SOFT,
              neutral_soft_near=NEUTRAL_SOFT_NEAR):
    """One 4-bit ink code per pixel for `rgb` (r,g,b per pixel, row by row).

    grey_neutral=True — the firmware's rule: a pixel whose channels differ by
    less than `neutral_spread` takes black or white only, its error booked
    against a neutral white, so grey stays grey. False — the console's
    ditherE6Buffer, exactly. With the rule on:
      neutral_spread  how far apart the channels may be and still be a grey.
                      The firmware says 8; a light beige or grey-blue page
                      background (10–30 apart) is then dithered as a colour —
                      black and yellow dots that turn a light area dark.
      white_from      a grey at least this light (after the lift) is plain
                      white: no dots, no error. Shadows and light fills.
      black_to        the same at the dark end.
      pattern         "fs": Floyd-Steinberg dots. "bayer": regular 8x8 dots,
                      no error carried — a halftone screen instead of grain."""
    buf = [float(v) for v in rgb]      # what each pixel reads before it is quantised
    err = [0.0] * (w * h * 3) if grey_neutral else None   # the firmware adds the error after the lift
    codes = bytearray(w * h)
    lift = _lift
    clamp = _clamp8
    end = w * h

    if grey_neutral:
        bayer = _BAYER8 if pattern == "bayer" else None

        def pick(x, y, p, ltr):
            q = p * 3
            sr, sg, sb = _LIFT[rgb[q]], _LIFT[rgb[q + 1]], _LIFT[rgb[q + 2]]
            s_hi = max(sr, sg, sb)
            s_lo = min(sr, sg, sb)
            sp = s_hi - s_lo
            near_chr = 1 << 30
            for ir, ig, ib in _CHR_INK:
                d2 = (sr - _LIFT[ir]) ** 2 + (sg - _LIFT[ig]) ** 2 + (sb - _LIFT[ib]) ** 2
                if d2 < near_chr:
                    near_chr = d2
            as_grey = sp < neutral_spread or (sp < neutral_soft and near_chr > neutral_soft_near)
            if as_grey:
                # Grey is decided on the picture, not on the corrected value.
                v = (sr + sg + sb) / 3.0
                if white_from is not None and v >= white_from:
                    codes[y * w + x] = 0x1     # a light grey is the paper: clean, and no error
                    return 0x1, 0.0, 0.0, 0.0
                if black_to is not None and v <= black_to:
                    codes[y * w + x] = 0x0
                    return 0x0, 0.0, 0.0, 0.0
                if bayer is not None:
                    # regular dots: the pattern carries the tone, nothing to diffuse
                    ink = 0x1 if v > bayer[y & 7][x & 7] else 0x0
                    codes[y * w + x] = ink
                    return ink, 0.0, 0.0, 0.0
                r = clamp(sr + err[q])
                g = clamp(sg + err[q + 1])
                b = clamp(sb + err[q + 2])
                if _redmean2(r, g, b, *WHITE_RGB) < _redmean2(r, g, b, *BLACK_RGB):
                    ink, br, bg, bb = 0x1, *NEUTRAL_WHITE
                else:
                    ink, br, bg, bb = 0x0, *BLACK_RGB
            else:
                r = clamp(sr + err[q])
                g = clamp(sg + err[q + 1])
                b = clamp(sb + err[q + 2])
                ink, br, bg, bb = _nearest_ink(r, g, b)
            codes[y * w + x] = ink
            return ink, _soft(r - br), _soft(g - bg), _soft(b - bb)
        target = err
    else:
        def pick(x, y, p, ltr):
            q = p * 3
            r = lift(buf[q])
            g = lift(buf[q + 1])
            b = lift(buf[q + 2])
            ink, br, bg, bb = _nearest_ink(r, g, b)
            codes[y * w + x] = ink
            return ink, _soft(r - br), _soft(g - bg), _soft(b - bb)
        target = buf

    for y in range(h):
        ltr = (y % 2) == 0
        row = y * w
        nrow = row + w
        for x in (range(w) if ltr else range(w - 1, -1, -1)):
            ink, er, eg, eb = pick(x, y, row + x, ltr)
            if ltr:
                step = ((1, row, 7), (-1, nrow, 3), (0, nrow, 5), (1, nrow, 1))
            else:
                step = ((-1, row, 7), (1, nrow, 3), (0, nrow, 5), (-1, nrow, 1))
            for dx, base, w16 in step:
                xx = x + dx
                if xx < 0 or xx >= w or base >= end:
                    continue
                q = (base + xx) * 3
                f = w16 / 16.0
                if grey_neutral:
                    # the buffer is the error alone: signed, never clamped here
                    target[q] += er * f
                    target[q + 1] += eg * f
                    target[q + 2] += eb * f
                else:
                    # the console's buffer is the next pixel's value: clamp8()
                    target[q] = clamp(target[q] + er * f)
                    target[q + 1] = clamp(target[q + 1] + eg * f)
                    target[q + 2] = clamp(target[q + 2] + eb * f)
    return codes


def _flat_white(img):
    """RGB with transparency composited over white, the way the panel shows it."""
    has_alpha = img.mode in ("RGBA", "LA") or (img.mode == "P" and "transparency" in img.info)
    img = ImageOps.exif_transpose(img)          # a phone photo stored on its side
    if has_alpha:
        bg = Image.new("RGBA", img.size, (255, 255, 255, 255))
        return Image.alpha_composite(bg, img.convert("RGBA")).convert("RGB")
    return img.convert("RGB")


def fit_image(img, size, fit):
    """stretch: the whole image onto the panel. contain: the whole image, white
    bands. cover: no bands, the overflowing part cropped (centred)."""
    tw, th = size
    iw, ih = img.size
    if fit == "stretch":
        return img.resize(size, Image.LANCZOS)
    s = min(tw / iw, th / ih) if fit == "contain" else max(tw / iw, th / ih)
    nw, nh = max(1, round(iw * s)), max(1, round(ih * s))
    img = img.resize((nw, nh), Image.LANCZOS)
    if fit == "cover":
        x = (nw - tw) // 2
        y = (nh - th) // 2
        return img.crop((x, y, x + tw, y + th))
    canvas = Image.new("RGB", size, (255, 255, 255))
    canvas.paste(img, ((tw - nw) // 2, (th - nh) // 2))
    return canvas


def convert(src, dst, dither=None, fit="stretch", portrait=False, **grey):
    """dither: None (nearest of the six), "panel" (grey stays grey) or
    "console" (the console's dither, exactly). `grey` options of the panel
    dither: neutral_spread, white_from, black_to, pattern. Returns the frame."""
    img = _flat_white(Image.open(src))
    size = (NATIVE_W, NATIVE_H) if portrait else (PANEL_W, PANEL_H)
    if img.size != size:
        print(f"{fit}: {img.size} -> {size}")
    img = fit_image(img, size, fit)
    tw, th = img.size
    mode = "panel" if dither is True else dither
    if mode:
        codes = dither_e6(img.tobytes(), tw, th, grey_neutral=(mode != "console"),
                          **(grey if mode != "console" else {}))
    else:
        px = img.load()
        cache = {}

        def code(lx, ly):
            rgb = px[lx, ly]
            c = cache.get(rgb)
            if c is None:
                c = cache[rgb] = nearest_code(rgb)
            return c
        codes = bytes(code(lx, ly) for ly in range(th) for lx in range(tw))
    out = pack_codes(codes, portrait)
    with open(dst, "wb") as f:
        f.write(out)
    print(f"wrote {dst}: {len(out)} bytes (expect {HALF_BYTES * 2}) [{mode or 'nearest'}]")
    return out


def unpack(frame, portrait=False):
    """The other way round: a 960000-byte frame → (codes, width, height), for
    previews and comparisons."""
    if len(frame) != HALF_BYTES * 2:
        raise ValueError(f"{len(frame)} bytes, not a {HALF_BYTES * 2}-byte frame")
    w, h = (NATIVE_W, NATIVE_H) if portrait else (PANEL_W, PANEL_H)
    codes = bytearray(w * h)
    for csx in range(2):
        for ny in range(NATIVE_H):
            line = frame[csx * HALF_BYTES + ny * CS_BYTES: csx * HALF_BYTES + (ny + 1) * CS_BYTES]
            for b in range(CS_BYTES):
                byte = line[b]
                nx = csx * CS_PX + b * 2
                if portrait:
                    codes[ny * w + nx] = byte >> 4
                    codes[ny * w + nx + 1] = byte & 0x0F
                else:
                    codes[(NATIVE_W - 1 - nx) * w + ny] = byte >> 4
                    codes[(NATIVE_W - 1 - nx - 1) * w + ny] = byte & 0x0F
    return codes, w, h


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("input")
    ap.add_argument("-o", default="frame.bin")
    ap.add_argument("--dither", nargs="?", const="panel", choices=("panel", "console"), default=None,
                    help="Floyd-Steinberg on the panel's inks: panel = grey stays grey (default), "
                         "console = the web console's dither")
    g = ap.add_argument_group("grey handling of --dither panel")
    g.add_argument("--grey-spread", type=int, default=NEUTRAL_SPREAD,
                   help="channels at most this far apart are a grey (default %(default)s)")
    g.add_argument("--white-from", type=int, default=None,
                   help="a grey at least this light is plain white, no dots (default: none)")
    g.add_argument("--black-to", type=int, default=None,
                   help="a grey at most this dark is plain black (default: none)")
    g.add_argument("--pattern", choices=("fs", "bayer"), default="fs",
                   help="grey dots: fs = Floyd-Steinberg grain, bayer = regular 8x8 screen")
    ap.add_argument("--fit", choices=("stretch", "contain", "cover"), default="stretch")
    ap.add_argument("--portrait", action="store_true", help="output a 1200x1600 logical frame")
    a = ap.parse_args()
    convert(a.input, a.o, dither=a.dither, fit=a.fit, portrait=a.portrait,
            neutral_spread=a.grey_spread, white_from=a.white_from, black_to=a.black_to, pattern=a.pattern)

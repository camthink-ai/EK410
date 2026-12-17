#!/usr/bin/env python3
"""The committed font tables are well formed.

main/font_hz16.c — N code points, strictly increasing (binary search relies
on it), N bitmaps of exactly 32 bytes; only U+3000 (ideographic space) blank.
main/font_latin.{h,c} — 204 proportional Inter Medium glyphs (4 native 1-bit
tiers for scales 1..4 + 1 SDF tier for scales >= 5), only space/NBSP blank.

Run by tools/run_host_tests.py.
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def parse_u8_pool_len(src: str, name: str):
    m = re.search(rf"static const uint8_t {name}\[(\d+)\] = \{{(.*?)\}};", src, flags=re.S)
    if not m:
        return None, 0
    declared = int(m.group(1))
    actual = len(re.findall(r"0x[0-9A-Fa-f]{2}", m.group(2)))
    return declared, actual


def main():
    failed = []

    def check(name, ok, detail=""):
        if not ok:
            failed.append(name + (" (" + detail + ")" if detail else ""))

    c = open(os.path.join(ROOT, "main", "font_hz16.c"), encoding="utf-8").read()
    n = int(re.search(r"#define HZ16_N (\d+)", c).group(1))
    us = [int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]{4}", c.split("s_hz_u[HZ16_N]")[1].split("};")[0])]
    body = c.split("s_hz_bits[HZ16_N][32]")[1].split("};")[0]
    bits = [[int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]{2}", row)] for row in re.findall(r"\{([^{}]*)\}", body)]
    check("HZ16_N == code point count == bitmap count", n == len(us) == len(bits), "%d/%d/%d" % (n, len(us), len(bits)))
    check("code points strictly increasing", all(a < b for a, b in zip(us, us[1:])))
    check("every CJK bitmap is 32 bytes", all(len(b) == 32 for b in bits))
    blank = [u for u, b in zip(us, bits) if not any(b) if u != 0x3000]
    check("no blank CJK glyph besides U+3000", not blank, "blank: %s" % [hex(u) for u in blank[:6]])
    check("GB2312 repertoire (7445)", n == 7445, "n=%d" % n)
    check("CJK table states its OFL source", "SIL OFL" in c and "Noto Sans CJK" in c)

    lh = open(os.path.join(ROOT, "main", "font_latin.h"), encoding="utf-8").read()
    lc = open(os.path.join(ROOT, "main", "font_latin.c"), encoding="utf-8").read()
    m_cnt = re.search(r"#define FONT_LATIN_COUNT (\d+)", lh)
    lcnt = int(m_cnt.group(1)) if m_cnt else 0
    check("Latin table count == 204", lcnt == 204, "%d" % lcnt)
    check("Latin table states Inter Medium SIL OFL source",
          "SIL Open Font License" in lh and "Inter Medium" in lh
          and "SIL Open Font License" in lc and "Inter Medium" in lc)

    m_cps = re.search(r"s_latin_cp\[FONT_LATIN_COUNT\] = \{(.*?)\};", lc, flags=re.S)
    lcps = [int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]{4}", m_cps.group(1))] if m_cps else []
    check("Latin codepoints strictly increasing (204)",
          len(lcps) == lcnt and all(a < b for a, b in zip(lcps, lcps[1:])))
    check("Latin repertoire covers ASCII + Latin-1 + Euro (no U+00AD)",
          0x0020 in lcps and 0x007E in lcps and 0x00A0 in lcps and 0x00F1 in lcps
          and 0x20AC in lcps and 0x00AD not in lcps)

    m_adv = re.search(r"s_latin_adv16\[FONT_LATIN_COUNT\] = \{(.*?)\};", lc, flags=re.S)
    ladv = [int(x) for x in re.findall(r"\b\d+\b", m_adv.group(1))] if m_adv else []
    check("Latin adv16 has 204 positive entries", len(ladv) == lcnt and all(a > 0 for a in ladv))

    for scale in (1, 2, 3, 4):
        cell_h = 16 * scale
        decl, act = parse_u8_pool_len(lc, f"s_bmp_pool_{scale}")
        check(f"Latin native tier {scale} pool matches size", decl is not None and decl == act, f"{decl}/{act}")
        mg = re.search(rf"s_bmp_glyphs_{scale}\[FONT_LATIN_COUNT\] = \{{(.*?)\}};", lc, flags=re.S)
        entries = re.findall(r"\{\s*(\d+)U,\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+)\s*\}", mg.group(1)) if mg else []
        check(f"Latin native tier {scale} has 204 glyphs", len(entries) == lcnt, "%d" % len(entries))
        if len(entries) == lcnt and decl is not None:
            bad = []
            for cp, ent in zip(lcps, entries):
                off, adv, bx, by, bw, bh = (int(v) for v in ent)
                is_space = cp in (0x0020, 0x00A0)
                if is_space:
                    if bw != 0 or bh != 0:
                        bad.append(f"space U+{cp:04X} not blank")
                else:
                    stride = (bw + 7) // 8
                    if bw == 0 or bh == 0 or bx + bw > adv or by + bh > cell_h or off + stride * bh > decl:
                        bad.append(f"U+{cp:04X}({off},{adv},{bx},{by},{bw},{bh})")
            check(f"Latin native tier {scale} bounds/offsets valid", not bad, ", ".join(bad[:4]))

    sdecl, sact = parse_u8_pool_len(lc, "s_sdf_pool")
    check("Latin SDF pool matches size", sdecl is not None and sdecl == sact, f"{sdecl}/{sact}")
    ms_pool = re.search(r"static const uint8_t s_sdf_pool\[\d+\] = \{(.*?)\};", lc, flags=re.S)
    sdf_bytes = [int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]{2}", ms_pool.group(1))] if ms_pool else []
    ms = re.search(r"s_sdf_glyphs\[FONT_LATIN_COUNT\] = \{(.*?)\};", lc, flags=re.S)
    sentries = re.findall(r"\{\s*(\d+)U,\s*(-?\d+),\s*(-?\d+),\s*(\d+),\s*(\d+)\s*\}", ms.group(1)) if ms else []
    check("Latin SDF tier has 204 glyphs", len(sentries) == lcnt, "%d" % len(sentries))
    if len(sentries) == lcnt and sdecl is not None and len(ladv) == lcnt:
        bad = []
        clipped = []
        for cp, a16, ent in zip(lcps, ladv, sentries):
            off, bx, by, bw, bh = (int(v) for v in ent)
            is_space = cp in (0x0020, 0x00A0)
            if is_space:
                if bw != 0 or bh != 0:
                    bad.append(f"space U+{cp:04X} not blank")
            else:
                if bw == 0 or bh == 0 or not (-128 <= bx <= 127) or not (-128 <= by <= 127) or off + bw * bh > sdecl:
                    bad.append(f"U+{cp:04X}({off},{bx},{by},{bw},{bh})")
                else:
                    adv_sdf = a16 * 36.0 / 256.0
                    for ry in range(bh):
                        row_off = off + ry * bw
                        for rx in range(bw):
                            if sdf_bytes[row_off + rx] >= 128:
                                tx = bx + rx + 0.5
                                ty = by + ry + 0.5
                                if tx < 0.0 or tx > adv_sdf or ty < 0.0 or ty > 36.0:
                                    clipped.append(f"U+{cp:04X}({tx:.1f},{ty:.1f})")
                                    break
                        if clipped and clipped[-1].startswith(f"U+{cp:04X}"):
                            break
        check("Latin SDF tier bounds/offsets valid", not bad, ", ".join(bad[:4]))
        check("Latin SDF active contour (>=128) unclipped across all 204 glyphs", not clipped, ", ".join(clipped[:6]))

    if failed:
        print("RESULT: fail - " + "; ".join(failed))
        return 1
    print("RESULT: pass - %d CJK glyphs, %d Inter Latin glyphs" % (n, lcnt))
    return 0


if __name__ == "__main__":
    sys.exit(main())

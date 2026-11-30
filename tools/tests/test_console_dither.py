#!/usr/bin/env python3
"""The console page's dither (main/www/index.html: ditherE6Buffer) and
tools/frame_convert.py (dither_e6 with its grey rule: spread 32, white from
205) are one algorithm written twice — JavaScript for the browser, Python for
servers and the command line. A dashboard pushed from the console, one a
server converted with the tool and one the firmware dithered must not part
ways in how they treat grey, so this runs the page's own functions in node on
fixed inputs and requires the same ink as the Python on every pixel.

Run by tools/run_host_tests.py. Needs node (skipped otherwise).
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile

TOOLS = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, TOOLS)
HTML = os.path.join(os.path.dirname(TOOLS), "main", "www", "index.html")

NODE = r"""
const fs = require("fs");
const html = fs.readFileSync(process.argv[2], "utf8");
function fn(name) {
  const i = html.indexOf("function " + name + "(");
  if (i < 0) throw new Error("no function " + name);
  let j = html.indexOf("{", i), depth = 0, k = j;
  for (; k < html.length; k++) {
    if (html[k] === "{") depth++;
    else if (html[k] === "}") { depth--; if (depth === 0) break; }
  }
  return html.slice(i, k + 1);
}
function between(start, end) {
  const i = html.indexOf(start);
  if (i < 0) throw new Error("not found: " + start);
  const j = html.indexOf(end, i);
  if (j < 0) throw new Error("not found: " + end);
  return html.slice(i, j + end.length);
}
eval(between("const E6_INK=[", "];") + "\n"
  + between("const E6_GREY_SPREAD=", "E6_PAPER_RGB=[255,255,255];") + "\n"
  + ["clamp8", "redmeanDist2", "nearestE6Ink", "prepEinkSample", "ditherE6Buffer"].map(fn).join("\n"));
const cases = JSON.parse(fs.readFileSync(process.argv[3], "utf8"));
const out = {};
for (const [name, c] of Object.entries(cases)) {
  const buf = Float32Array.from(c.rgb);
  const codes = new Uint8Array(c.w * c.h);
  ditherE6Buffer(buf, c.w, c.h, (x, y, ink) => { codes[y * c.w + x] = ink.code; });
  out[name] = Array.from(codes);
}
fs.writeFileSync(process.argv[4], JSON.stringify(out));
"""


def lcg(seed):
    s = seed
    while True:
        s = (s * 1664525 + 1013904223) & 0xFFFFFFFF
        yield s & 255


def cases():
    """Flat greys, tinted light fills, a flat ink, colour noise, a tinted ramp."""
    out = {}
    for name, w, h, rgb in (
        ("mid grey", 64, 48, (128, 128, 128)),
        ("light grey", 64, 48, (230, 230, 230)),
        ("cream fill", 64, 48, (242, 238, 230)),
        ("tinted mid grey", 64, 48, (185, 183, 180)),
        ("red ink", 64, 48, (188, 42, 40)),
    ):
        out[name] = {"w": w, "h": h, "rgb": list(rgb) * (w * h)}
    g = lcg(12345)
    out["colour noise"] = {"w": 96, "h": 64, "rgb": [next(g) for _ in range(96 * 64 * 3)]}
    ramp = bytearray()
    for y in range(48):
        for x in range(64):
            v = 40 + (215 - x * 3)          # grey ramp with a slight tint, 66–255
            ramp += bytes((v, v - (y % 5), v - 2 * (y % 7)))
    out["tinted ramp"] = {"w": 64, "h": 48, "rgb": list(ramp)}
    return out


def main():
    if not shutil.which("node"):
        print("RESULT: skip - node is not installed")
        return 0
    try:
        import frame_convert as fc
    except ImportError as e:
        print("RESULT: skip - frame_convert unavailable (%s)" % e)
        return 0
    fails = 0
    with tempfile.TemporaryDirectory() as tmp:
        script = os.path.join(tmp, "run.js")
        inbox, outbox = os.path.join(tmp, "in.json"), os.path.join(tmp, "out.json")
        with open(script, "w", encoding="utf-8") as f:
            f.write(NODE)
        cs = cases()
        with open(inbox, "w", encoding="utf-8") as f:
            json.dump(cs, f)
        r = subprocess.run(["node", script, HTML, inbox, outbox], capture_output=True, text=True, timeout=120)
        if r.returncode != 0:
            lines = [ln.strip() for ln in r.stderr.strip().splitlines() if ln.strip()]
            print("RESULT: fail - node: %s" % (next((ln for ln in lines if ln.startswith("Error")), lines[-1] if lines else "no output"))[:200])
            return 1
        with open(outbox, encoding="utf-8") as f:
            js = json.load(f)
        for name, c in cs.items():
            mine = list(fc.dither_e6(bytes(c["rgb"]), c["w"], c["h"], grey_neutral=True,
                                     neutral_spread=32, white_from=205))
            theirs = js[name]
            same = sum(1 for a, b in zip(mine, theirs) if a == b)
            if same != len(theirs):
                fails += 1
                print("FAIL %s: %d of %d pixels differ between the page and the tool" % (name, len(theirs) - same, len(theirs)))
    if fails:
        print("RESULT: fail - %d inputs differ" % fails)
        return 1
    print("RESULT: pass - the console page's dither and tools/frame_convert.py give the same ink on every pixel of 7 inputs")
    return 0


if __name__ == "__main__":
    sys.exit(main())

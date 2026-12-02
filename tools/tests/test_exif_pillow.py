#!/usr/bin/env python3
"""Independent EXIF orientation verification against Pillow ImageOps.exif_transpose().

Builds an asymmetric RGB image, encodes real JPEG EXIF Tag 0x0112 for each of
orientations 1..8 (by storing the inverse-transformed pixels + EXIF tag), then
verifies that img_dither_cli with `orient` produces the exact same 960000-byte
native frame as Pillow's ImageOps.exif_transpose() fed with orient=1.
"""
import io
import os
import shutil
import subprocess
import sys
import tempfile

TOOLS = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ROOT = os.path.dirname(TOOLS)


def make_upright(Image, ImageDraw):
    im = Image.new("RGB", (64, 48), (240, 240, 240))
    d = ImageDraw.Draw(im)
    # Asymmetric markers in all quadrants so any mirror/rotation is caught
    d.rectangle([0, 0, 20, 14], fill=(200, 30, 30))      # top-left red
    d.rectangle([42, 0, 63, 18], fill=(30, 80, 180))    # top-right blue
    d.rectangle([0, 34, 16, 47], fill=(40, 150, 60))    # bottom-left green
    d.rectangle([38, 30, 63, 47], fill=(230, 200, 40))  # bottom-right yellow
    return im


# Inverse of ImageOps.exif_transpose (how a camera writes stored pixels for tag o)
def to_stored(im, o, Image):
    if o == 1:
        return im.copy()
    if o == 2:
        return im.transpose(Image.Transpose.FLIP_LEFT_RIGHT)
    if o == 3:
        return im.transpose(Image.Transpose.ROTATE_180)
    if o == 4:
        return im.transpose(Image.Transpose.FLIP_TOP_BOTTOM)
    if o == 5:
        return im.transpose(Image.Transpose.TRANSPOSE)
    if o == 6:
        return im.transpose(Image.Transpose.ROTATE_90)
    if o == 7:
        return im.transpose(Image.Transpose.TRANSVERSE)
    if o == 8:
        return im.transpose(Image.Transpose.ROTATE_270)
    raise ValueError(o)


def main():
    cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc")
    if not cc:
        print("RESULT: skip - no C compiler")
        return 0
    try:
        from PIL import Image, ImageDraw, ImageOps
    except ImportError:
        print("RESULT: skip - Pillow missing")
        return 0

    with tempfile.TemporaryDirectory() as work:
        exe = os.path.join(work, "img_dither_cli")
        build = subprocess.run(
            [cc, "-std=c11", "-O2", "-I", os.path.join(ROOT, "main"),
             os.path.join(ROOT, "main", "img_dither.c"),
             os.path.join(TOOLS, "tests", "img_dither_cli.c"), "-o", exe, "-lm"],
            capture_output=True, text=True)
        if build.returncode:
            print("FAIL compile: " + build.stderr.strip())
            print("RESULT: fail - compile")
            return 1

        upright = make_upright(Image, ImageDraw)
        ref = subprocess.run(
            [exe, str(upright.width), str(upright.height), "1600", "1200", "1"],
            input=upright.tobytes(), capture_output=True)
        if ref.returncode or len(ref.stdout) != 960000:
            print("RESULT: fail - ref dither failed")
            return 1
        ref_frame = ref.stdout

        checks = 0
        failed = 0
        for orient in range(1, 9):
            stored = to_stored(upright, orient, Image)
            exif = Image.Exif()
            exif[0x0112] = orient
            buf = io.BytesIO()
            stored.save(buf, format="PNG", exif=exif)
            buf.seek(0)
            opened = Image.open(buf)
            tag = opened.getexif().get(0x0112, 1)
            assert tag == orient
            pillow_up = ImageOps.exif_transpose(opened).convert("RGB")
            assert pillow_up.tobytes() == upright.tobytes(), f"orient {orient} pillow inverse mismatch"

            got = subprocess.run(
                [exe, str(stored.width), str(stored.height), "1600", "1200", str(tag)],
                input=stored.convert("RGB").tobytes(), capture_output=True)
            checks += 1
            if got.returncode or got.stdout != ref_frame:
                print(f"FAIL orient={orient} differs from Pillow exif_transpose")
                failed += 1
            if orient >= 2:
                neg = subprocess.run(
                    [exe, str(stored.width), str(stored.height), "1600", "1200", "1"],
                    input=stored.convert("RGB").tobytes(), capture_output=True)
                checks += 1
                if neg.stdout == ref_frame:
                    print(f"FAIL orient={orient} negative control matched without tag")
                    failed += 1

        if failed:
            print(f"RESULT: fail - {failed}/{checks} EXIF Pillow checks failed")
            return 1
        print(f"RESULT: pass - {checks} checks: all 8 EXIF orientations match Pillow ImageOps.exif_transpose()")
        return 0


if __name__ == "__main__":
    sys.exit(main())

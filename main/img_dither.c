/**
 * @file img_dither.c
 * @brief Bilinear cover-fit + serpentine Floyd–Steinberg onto the native frame.
 *
 * The URL path used to dither at the decoded resolution (400×300 for a
 * 1600×1200 JPEG, less for a small picture) and then blow the ink codes up by
 * nearest sampling: every dither dot became a 4×4 block on the panel, 6×6 for
 * a wide logo, and mid-tones turned into coarse speckle. Here the picture is
 * upsampled smoothly and dithered on a grid of up to one dot per panel pixel.
 *
 * Three things keep grey content grey. Spectra 6 has six inks and no grey, and
 * per-channel error diffusion used to pick colour inks to cancel a channel
 * error — grey text came out speckled red, yellow and blue. A near-neutral
 * pixel of the picture now only picks black or white, and its error is
 * booked against a neutral white. "Near-neutral" is 32 apart, not 8: a cream
 * or light grey-blue fill is a grey too (NEUTRAL_SPREAD). A soft zone past
 * that used to keep warm plastic shade grey, but it also turned cream fur
 * and muted foliage into grey blotches — hard lock only. A grey at least
 * 205 light is plain paper (GREY_WHITE_FROM). The nearest-ink metric is the
 * same weighted distance as before, evaluated once into a table instead of
 * six float distances per pixel (50 µs a pixel on the C61).
 *
 * The scan runs along a logical column, which is a native line: the panel's
 * frame is column-major, so each column is dithered top to bottom (alternating
 * direction, as a serpentine) and its 300 bytes per IC half are written out
 * in one go. The first version scanned rows and did a read-modify-write per
 * pixel at a 300-byte stride — a PSRAM cache miss for every pixel of the
 * panel, 8.8 s a picture.
 *
 * The tables are built per call into the working memory and released with it:
 * a raw frame is fetched with about 90 KB of PSRAM to spare, so nothing may
 * be kept there between displays.
 *
 * Pure C (no ESP-IDF): the host test compiles this file as it is.
 */
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "img_dither.h"

#define NATIVE_W   1200              /* nx: source lines — CS0 0..599, CS1 600..1199 */
#define NATIVE_H   1600              /* ny: gate lines = logical x                   */
#define CS_PX      600
#define LINE_BYTES 300               /* 600 px, 4 bits each                          */
#define HALF_BYTES ((size_t)LINE_BYTES * NATIVE_H)
#define HALF_ROWS  (IMG_DITHER_PANEL_H / 2)   /* logical rows driven by one IC half */

/* Calibrated quantization & error-diffusion ink targets (neutral B/W endpoints
 * + prepped Spectra 6 primaries) matched to Web Console E6_QUANT. */
static const uint8_t kQuantRgb[6][3] = {
    {15, 15, 15}, {255, 255, 255}, {251, 213, 3}, {224, 28, 26}, {31, 74, 189}, {26, 137, 63},
};
static const uint8_t kInkCode[6] = {0x0, 0x1, 0x2, 0x3, 0x5, 0x6};
static const uint8_t kInkIndex[16] = {0, 1, 2, 3, 1, 4, 5, 1, 1, 1, 1, 1, 1, 1, 1, 1};
#define INK_WHITE 0x1
#define OKLAB_CHROMA_W 12.0f

/* Hard grey lock: channels this far apart or less → black/white only. */
#define NEUTRAL_SPREAD 32
/* A grey at least this light (after the lift) is the paper: plain white, and
 * no error for its neighbours — "a few black dots" over a shadow or a light
 * fill read as dirt on the panel. */
#define GREY_WHITE_FROM 205

/* 5 bits a channel (32x32x32 = 32 KB OKLab LUT) fits comfortably in the 90 KB
 * PSRAM working budget alongside error rows while cutting quantization error. */
#define LUT_BITS 5
#define LUT_DIM  (1 << LUT_BITS)
#define LUT_BYTES (1 << (3 * LUT_BITS))
#define LUT_SHIFT (8 - LUT_BITS)

static inline int clamp8i(int v)
{
    return v < 0 ? 0 : (v > 255 ? 255 : v);
}

/* Same curve the web console applies before dither: x^0.92, contrast 1.12. */
static void prep_table(uint8_t *prep)
{
    for (int c = 0; c < 256; c++) {
        float x = powf(c / 255.f, 0.92f);
        x = (x - 0.5f) * 1.12f + 0.5f;
        prep[c] = (uint8_t)(fminf(fmaxf(x, 0.f), 1.f) * 255.f + 0.5f);
    }
}

/* Apply curve + grey-protected gentle chroma boost (+22% ramping spread 24..56). */
static inline void prep_rgb_sat(const uint8_t *prep, int r, int g, int b,
                                int *out_r, int *out_g, int *out_b)
{
    r = prep[r];
    g = prep[g];
    b = prep[b];
    int hi = r > g ? r : g;
    int lo = r < g ? r : g;
    if (b > hi) {
        hi = b;
    }
    if (b < lo) {
        lo = b;
    }
    int sp = hi - lo;
    if (sp >= 24) {
        int boost = (sp >= 56) ? 56 : (((sp - 24) * 56) >> 5);
        int y = (r * 77 + g * 150 + b * 29) >> 8;
        r = clamp8i(r + (((r - y) * boost) >> 8));
        g = clamp8i(g + (((g - y) * boost) >> 8));
        b = clamp8i(b + (((b - y) * boost) >> 8));
    }
    *out_r = r;
    *out_g = g;
    *out_b = b;
}

static inline float srgb_to_lin_unit(float x)
{
    return (x <= 0.04045f) ? (x / 12.92f) : powf((x + 0.055f) / 1.055f, 2.4f);
}

static inline float fast_cbrt_unit(float x, const float *cbrt_hi, const float *cbrt_lo)
{
    if (x <= 0.f) {
        return 0.f;
    }
    if (x >= 1.f) {
        return 1.f;
    }
    if (x < (1.f / 256.f)) {
        float pos = x * (256.f * 64.f);
        int idx = (int)pos;
        if (idx >= 64) {
            return cbrt_lo[64];
        }
        return cbrt_lo[idx] + (pos - (float)idx) * (cbrt_lo[idx + 1] - cbrt_lo[idx]);
    }
    float pos = x * 256.f;
    int idx = (int)pos;
    if (idx >= 256) {
        return cbrt_hi[256];
    }
    return cbrt_hi[idx] + (pos - (float)idx) * (cbrt_hi[idx + 1] - cbrt_hi[idx]);
}

/* Linear RGB -> OKLab (Björn Ottosson) using fast piecewise cube-root tables. */
static inline void lin_to_oklab(float rl, float gl, float bl,
                                const float *cbrt_hi, const float *cbrt_lo,
                                float *L, float *a, float *b_out)
{
    float l = 0.4122214708f * rl + 0.5363325363f * gl + 0.0514459929f * bl;
    float m = 0.2119034982f * rl + 0.6806995451f * gl + 0.1073969566f * bl;
    float s = 0.0883024619f * rl + 0.2817188376f * gl + 0.6299787005f * bl;
    float l_ = fast_cbrt_unit(l, cbrt_hi, cbrt_lo);
    float m_ = fast_cbrt_unit(m, cbrt_hi, cbrt_lo);
    float s_ = fast_cbrt_unit(s, cbrt_hi, cbrt_lo);
    *L = 0.2104542553f * l_ + 0.7936177850f * m_ - 0.0040720468f * s_;
    *a = 1.9779984951f * l_ - 2.4285922050f * m_ + 0.4505937099f * s_;
    *b_out = 0.0259040371f * l_ + 0.7827717662f * m_ - 0.8086757660f * s_;
}

static void srgb_to_oklab(int r, int g, int b, const float *cbrt_hi, const float *cbrt_lo,
                          float *L, float *a, float *b_out)
{
    lin_to_oklab(srgb_to_lin_unit(r / 255.f),
                 srgb_to_lin_unit(g / 255.f),
                 srgb_to_lin_unit(b / 255.f),
                 cbrt_hi, cbrt_lo, L, a, b_out);
}

static uint8_t nearest_oklab_ink(float L, float a, float b_lab, const float ink_lab[6][3])
{
    float best = 1e30f;
    uint8_t ink = INK_WHITE;
    for (int i = 0; i < 6; i++) {
        float dL = L - ink_lab[i][0];
        float da = a - ink_lab[i][1];
        float db = b_lab - ink_lab[i][2];
        float d = dL * dL + OKLAB_CHROMA_W * (da * da + db * db);
        if (d < best) {
            best = d;
            ink = kInkCode[i];
        }
    }
    return ink;
}

/* 1 = black/white only. */
static int source_is_grey(int sr, int sg, int sb)
{
    int hi = sr > sg ? sr : sg;
    int lo = sr < sg ? sr : sg;
    if (sb > hi) {
        hi = sb;
    }
    if (sb < lo) {
        lo = sb;
    }
    return (hi - lo) < NEUTRAL_SPREAD;
}

/* Fixed-point source coordinate of a dither line: first texel (−1 when it
 * lies outside the cover) and the weight of the next one. */
typedef struct {
    int16_t first;
    uint8_t next_weight;
} texel_t;

static texel_t locate(float f, int n)
{
    texel_t t = {-1, 0};
    if (f >= -0.5f && f <= (float)n - 0.5f) {
        if (f <= 0.f) {
            t.first = 0;
            t.next_weight = 0;
            return t;
        }
        if (f >= (float)(n - 1)) {
            t.first = (int16_t)(n - 1);
            t.next_weight = 0;
            return t;
        }
        int base = (int)floorf(f);
        int w = (int)((f - (float)base) * 256.f + 0.5f);
        if (w >= 256) {
            w = 0;
            if (base < n - 1) {
                base++;
            }
        }
        t.first = (int16_t)base;
        t.next_weight = (uint8_t)w;
    }
    return t;
}

int img_dither_native_o(const uint8_t *rgb, int w, int h, int orient, int grid_w, int grid_h,
                        uint8_t *frame, void *(*alloc)(size_t n), void (*kick)(void))
{
    if (!rgb || !frame || !alloc || w < 1 || h < 1 || w > 32767 || h > 32767 ||
        grid_w < 1 || grid_h < 1 || grid_w > IMG_DITHER_PANEL_W ||
        IMG_DITHER_PANEL_W % grid_w != 0 ||
        (grid_h != IMG_DITHER_PANEL_H && grid_h * 2 != IMG_DITHER_PANEL_H)) {
        return -1;
    }
    const int step_x = IMG_DITHER_PANEL_W / grid_w;    /* panel pixels a dot covers */
    const int step_y = IMG_DITHER_PANEL_H / grid_h;

    /* The EXIF orientation: how the stored picture has to be turned to stand
     * upright. 5–8 swap rows and columns; in EXIF Tag 0x0112 (orient − 1),
     * bit 1 mirrors top/bottom, while horizontal mirror is (bit 0 ^ bit 1).
     * Applied where the source is sampled — no second buffer. */
    if (orient < 1 || orient > 8) {
        orient = 1;
    }
    const int swap = orient >= 5;
    const int flip_x = ((orient - 1) & 1) ^ (((orient - 1) >> 1) & 1);
    const int flip_y = (orient - 1) & 2;
    const int uw = swap ? h : w, uh = swap ? w : h;   /* as it will be shown */

    /* [5-bit OKLab ink table (32 KB)][two error columns][source row of every
     * dither row][source column of every dither column][one output line per IC half] */
    const size_t err_off = LUT_BYTES;
    const size_t err_bytes = (size_t)grid_h * 3 * sizeof(int16_t);
    const size_t row_off = err_off + 2 * err_bytes;
    const size_t col_off = row_off + (size_t)grid_h * sizeof(texel_t);
    const size_t buf_off = col_off + (size_t)grid_w * sizeof(texel_t);
    uint8_t *work = alloc(buf_off + 2 * LINE_BYTES);
    if (!work) {
        return -1;
    }
    uint8_t *lut = work;                    /* 32³ OKLab ink LUT */
    int16_t *err_a = (int16_t *)(work + err_off);
    int16_t *err_b = err_a + (size_t)grid_h * 3;
    const texel_t *rows = (const texel_t *)(work + row_off);
    const texel_t *cols = (const texel_t *)(work + col_off);
    uint8_t *const line0 = work + buf_off;  /* logical rows 600..1199 → CS0 half */
    uint8_t *const line1 = line0 + LINE_BYTES; /* logical rows 0..599 → CS1 half */

    uint8_t prep[256];
    prep_table(prep);
    const int bw_luma0 = kQuantRgb[0][0] * 299 + kQuantRgb[0][1] * 587 + kQuantRgb[0][2] * 114;
    const int bw_luma1 = kQuantRgb[1][0] * 299 + kQuantRgb[1][1] * 587 + kQuantRgb[1][2] * 114;
    const int bw_thresh = (bw_luma0 + bw_luma1) / 2;

    float lin32[LUT_DIM];
    float cbrt_hi[257], cbrt_lo[65];
    for (int i = 0; i < LUT_DIM; i++) {
        int v = (i << LUT_SHIFT) + (1 << (LUT_SHIFT - 1));
        lin32[i] = srgb_to_lin_unit(v / 255.f);
    }
    for (int k = 0; k <= 256; k++) {
        cbrt_hi[k] = cbrtf((float)k / 256.f);
    }
    for (int k = 0; k <= 64; k++) {
        cbrt_lo[k] = cbrtf((float)k / (256.f * 64.f));
    }
    float ink_lab[6][3];
    for (int i = 0; i < 6; i++) {
        srgb_to_oklab(kQuantRgb[i][0], kQuantRgb[i][1], kQuantRgb[i][2],
                      cbrt_hi, cbrt_lo, &ink_lab[i][0], &ink_lab[i][1], &ink_lab[i][2]);
    }
    for (int ri = 0; ri < LUT_DIM; ri++) {
        const float rl = lin32[ri];
        for (int gi = 0; gi < LUT_DIM; gi++) {
            const float gl = lin32[gi];
            const size_t row_base = ((size_t)ri << (2 * LUT_BITS)) | ((size_t)gi << LUT_BITS);
            for (int bi = 0; bi < LUT_DIM; bi++) {
                float L, a, b_lab;
                lin_to_oklab(rl, gl, lin32[bi], cbrt_hi, cbrt_lo, &L, &a, &b_lab);
                lut[row_base | (size_t)bi] = nearest_oklab_ink(L, a, b_lab, ink_lab);
            }
        }
    }

    /* Cover fit of the source onto the dither grid (in grid units). */
    float s = (float)grid_w / (float)uw;
    const float sy = (float)grid_h / (float)uh;
    if (sy > s) {
        s = sy;
    }
    const float dw = (float)uw * s, dh = (float)uh * s;
    const float ox = ((float)grid_w - dw) * 0.5f, oy = ((float)grid_h - dh) * 0.5f;
    const float x_scale = (float)uw / dw, y_scale = (float)uh / dh;
    texel_t *rows_w = (texel_t *)(work + row_off), *cols_w = (texel_t *)(work + col_off);
    for (int gy = 0; gy < grid_h; gy++) {
        rows_w[gy] = locate(((float)gy + 0.5f - oy) * y_scale - 0.5f, uh);
    }
    for (int gx = 0; gx < grid_w; gx++) {
        cols_w[gx] = locate(((float)gx + 0.5f - ox) * x_scale - 0.5f, uw);
    }
    memset(err_a, 0, 2 * err_bytes);        /* the first column starts clean */

    const int soft_cap = 180;
    /* A byte of the frame holds two neighbouring logical rows; on a 800×600
     * grid it holds the four rows of one dot. Both index runs go downwards. */
    const int up_base = HALF_ROWS - 1, lo_base = HALF_ROWS / 2 - 1;

    for (int gx = 0; gx < grid_w; gx++) {
        const int ltr = (gx & 1) == 0;              /* even columns scan downwards */
        const int dir = ltr ? -1 : 1;
        int16_t *cur = ltr ? err_a : err_b;         /* this column: the pixel ahead   */
        int16_t *nxt = ltr ? err_b : err_a;         /* next column                    */
        memset(nxt, 0, err_bytes);
        const texel_t c = cols[gx];
        const int s0 = c.first, tx = c.next_weight, wx = 256 - tx;
        const int s1 = s0 + 1 < uw ? s0 + 1 : s0;
        const int in_cover = s0 >= 0;
        /* upright column → stored column (1–4) or row (5–8) */
        const int cb0 = flip_x ? uw - 1 - s0 : s0;
        const int cb1 = flip_x ? uw - 1 - s1 : s1;
        const size_t da = swap ? 3 : (size_t)w * 3;    /* a step along upright y */
        const size_t db = swap ? (size_t)w * 3 : 3;    /* a step along upright x */
        int pend = 0;                               /* first nibble of a pair */
        int gy = ltr ? grid_h - 1 : 0;

        for (int i = 0; i < grid_h; i++, gy += dir) {
            uint8_t ink = INK_WHITE;                /* outside the cover: white, no error */
            uint8_t *line = gy >= HALF_ROWS / step_y ? line0 : line1;
            int index = (gy >= HALF_ROWS / step_y ? up_base : lo_base) -
                        (step_y == 2 ? gy : (gy >> 1));
            if (in_cover && rows[gy].first >= 0) {
                const int r0 = rows[gy].first, ty = rows[gy].next_weight, wy = 256 - ty;
                const int r1 = r0 + 1 < uh ? r0 + 1 : r0;
                /* upright row → stored row (1–4) or column (5–8) */
                const int ra0 = flip_y ? uh - 1 - r0 : r0;
                const int ra1 = flip_y ? uh - 1 - r1 : r1;
                const uint8_t *p00 = rgb + (size_t)ra0 * da + (size_t)cb0 * db;
                const uint8_t *p01 = rgb + (size_t)ra0 * da + (size_t)cb1 * db;
                const uint8_t *p10 = rgb + (size_t)ra1 * da + (size_t)cb0 * db;
                const uint8_t *p11 = rgb + (size_t)ra1 * da + (size_t)cb1 * db;
                const int16_t *e = cur + (size_t)gy * 3;
#define BILINEAR(c) (((p00[c] * wx + p01[c] * tx) * wy + (p10[c] * wx + p11[c] * tx) * ty) >> 16)
                int sr, sg, sb;
                prep_rgb_sat(prep, BILINEAR(0), BILINEAR(1), BILINEAR(2), &sr, &sg, &sb);
#undef BILINEAR
                int r = sr + e[0];
                int g = sg + e[1];
                int b = sb + e[2];
                if (r < 0) {
                    r = 0;
                } else if (r > 255) {
                    r = 255;
                }
                if (g < 0) {
                    g = 0;
                } else if (g > 255) {
                    g = 255;
                }
                if (b < 0) {
                    b = 0;
                } else if (b > 255) {
                    b = 255;
                }
                const size_t idx = ((size_t)(r >> LUT_SHIFT) << (2 * LUT_BITS)) |
                                   ((size_t)(g >> LUT_SHIFT) << LUT_BITS) | (size_t)(b >> LUT_SHIFT);
                /* Grey is decided on the picture, not on the error-corrected
                 * value. The white ink's own tint (248,248,242) parts the
                 * channels by 8 a white dot; judged on the corrected value a
                 * grey area drifted into the colour table within three rows
                 * and came out 79 % colour. Its error is booked against a
                 * neutral white, so the channels stay together. */
                int er, eg, eb;
                if (!source_is_grey(sr, sg, sb)) {
                    const uint8_t *prgb;
                    ink = lut[idx];
                    prgb = kQuantRgb[kInkIndex[ink]];
                    int dr = ((r - prgb[0]) * 235) >> 8;
                    int dg = ((g - prgb[1]) * 235) >> 8;
                    int db = ((b - prgb[2]) * 235) >> 8;
                    int ey = (dr * 77 + dg * 150 + db * 29) >> 8;
                    er = ey + (((dr - ey) * 3) >> 2);
                    eg = ey + (((dg - ey) * 3) >> 2);
                    eb = ey + (((db - ey) * 3) >> 2);
                } else if ((sr + sg + sb) / 3 >= GREY_WHITE_FROM) {
                    ink = INK_WHITE;
                    er = eg = eb = 0;
                } else {
                    const uint8_t *prgb;
                    ink = ((r * 299 + g * 587 + b * 114) >= bw_thresh) ? INK_WHITE : 0x0;
                    prgb = kQuantRgb[(ink == INK_WHITE) ? 1 : 0];
                    er = r - prgb[0];
                    eg = g - prgb[1];
                    eb = b - prgb[2];
                }
                if (er > soft_cap) {
                    er = soft_cap;
                } else if (er < -soft_cap) {
                    er = -soft_cap;
                }
                if (eg > soft_cap) {
                    eg = soft_cap;
                } else if (eg < -soft_cap) {
                    eg = -soft_cap;
                }
                if (eb > soft_cap) {
                    eb = soft_cap;
                } else if (eb < -soft_cap) {
                    eb = -soft_cap;
                }
                const int ahead = gy + dir;    /* next pixel of this column */
#define ADD_ERR(col, yy, num)                                                                       \
    do {                                                                                            \
        if ((yy) >= 0 && (yy) < grid_h) {                                                           \
            int16_t *q = (col) + (size_t)(yy) * 3;                                                  \
            q[0] = (int16_t)(q[0] + ((er * (num)) >> 4));                                           \
            q[1] = (int16_t)(q[1] + ((eg * (num)) >> 4));                                           \
            q[2] = (int16_t)(q[2] + ((eb * (num)) >> 4));                                           \
        }                                                                                           \
    } while (0)
                ADD_ERR(cur, ahead, 7);
                if (gx + 1 < grid_w) {      /* the next column: behind, same, ahead */
                    ADD_ERR(nxt, gy - dir, 3);
                    ADD_ERR(nxt, gy, 5);
                    ADD_ERR(nxt, ahead, 1);
                }
#undef ADD_ERR
            }
            if (step_y == 2) {
                line[index] = (uint8_t)(ink * 0x11);
            } else if ((gy & 1) == (ltr ? 1 : 0)) {
                pend = ink;                 /* odd logical row: high nibble */
            } else if (ltr) {
                line[index] = (uint8_t)((pend << 4) | ink);   /* went odd → even */
            } else {
                line[index] = (uint8_t)((ink << 4) | pend);   /* went even → odd */
            }
        }
        for (int dx = 0; dx < step_x; dx++) {
            const size_t off = (size_t)(gx * step_x + dx) * LINE_BYTES;
            memcpy(frame + off, line0, LINE_BYTES);
            memcpy(frame + HALF_BYTES + off, line1, LINE_BYTES);
        }
        if (kick && (gx & 15) == 15) {
            kick();
        }
    }
    free(work);
    return 0;
}

int img_dither_native(const uint8_t *rgb, int w, int h, int grid_w, int grid_h,
                      uint8_t *frame, void *(*alloc)(size_t n), void (*kick)(void))
{
    return img_dither_native_o(rgb, w, h, 1, grid_w, grid_h, frame, alloc, kick);
}

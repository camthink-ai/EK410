/* Host unit tests for main/canvas.c (QR quiet zone & finder pattern + UTF-8). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "canvas.h"
#include "font_latin.h"
#include "app_epd.h"
#include "epd709.h"

/* Stubs for EPD symbols referenced by main/canvas.c */
static unsigned char (*s_pixel_fn)(int x, int y, void *ctx);
static void *s_pixel_ctx;

void epd_stream_render(unsigned char (*pixel_fn)(int x, int y, void *ctx), void *ctx)
{
    s_pixel_fn = pixel_fn;
    s_pixel_ctx = ctx;
}

int app_epd_canvas_async(const canvas_t *cv, const char *mqtt_ack_cmd)
{
    (void)cv;
    (void)mqtt_ack_cmd;
    return 0;
}

static int checks, fails;

static void expect(int cond, const char *what)
{
    checks++;
    if (!cond) {
        fails++;
        printf("FAIL %s\n", what);
    }
}

static void check_qr_finder_and_quiet_zone(int scale, int x0, int y0)
{
    static canvas_t cv;
    memset(&cv, 0, sizeof(cv));
    cv.bg = WHITE;
    canvas_item_t *it = &cv.items[0];
    it->type = CI_QR;
    it->x = x0;
    it->y = y0;
    it->scale = scale;
    it->color = BLACK;
    it->qrSlot = 0;

    uint8_t tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(10)];
    bool ok = qrcodegen_encodeText("http://192.168.4.1", tmp, cv.qr[0],
                                   qrcodegen_Ecc_MEDIUM, 1, 10,
                                   qrcodegen_Mask_AUTO, true);
    expect(ok, "qrcodegen_encodeText succeeded");
    it->qrSize = qrcodegen_getSize(cv.qr[0]);
    const int margin = 4 * scale;
    const int outer = (it->qrSize + 8) * scale;
    it->w = outer;
    it->h = outer;
    cv.count = 1;

    canvas_render(&cv);
    expect(s_pixel_fn != NULL, "epd_stream_render captured canvas_pixel");

    /* 1. Entire 4-module quiet zone around all 4 sides must stay WHITE */
    int qz_ok = 1;
    for (int dy = 0; dy < outer && qz_ok; dy++) {
        for (int dx = 0; dx < outer && qz_ok; dx++) {
            int in_sym = (dx >= margin && dx < margin + it->qrSize * scale &&
                          dy >= margin && dy < margin + it->qrSize * scale);
            if (!in_sym) {
                if (s_pixel_fn(x0 + dx, y0 + dy, s_pixel_ctx) != WHITE) {
                    qz_ok = 0;
                }
            }
        }
    }
    expect(qz_ok, "QR 4-module quiet zone purely background");

    /* 2. Top-left finder pattern row across module y=3 (1:1:3:1:1 -> 7 modules)
     *    and column across module x=3 must match module-exact scale widths! */
    int mid_y = y0 + margin + 3 * scale + scale / 2;
    int col_ok = 1;
    for (int mx = 0; mx < 7; mx++) {
        unsigned char want = (mx == 1 || mx == 5) ? WHITE : BLACK;
        for (int s = 0; s < scale; s++) {
            if (s_pixel_fn(x0 + margin + mx * scale + s, mid_y, s_pixel_ctx) != want) {
                col_ok = 0;
            }
        }
    }
    expect(col_ok, "QR finder horizontal 1:1:3:1:1 exact module widths");

    int mid_x = x0 + margin + 3 * scale + scale / 2;
    int row_ok = 1;
    for (int my = 0; my < 7; my++) {
        unsigned char want = (my == 1 || my == 5) ? WHITE : BLACK;
        for (int s = 0; s < scale; s++) {
            if (s_pixel_fn(mid_x, y0 + margin + my * scale + s, s_pixel_ctx) != want) {
                row_ok = 0;
            }
        }
    }
    expect(row_ok, "QR finder vertical 1:1:3:1:1 exact module widths");
}

static void test_utf8_invalid_and_wrap(void)
{
    char lines[8][CANVAS_TEXT_MAX];
    bool trunc = false;

    /* Invalid 2-byte lead 0xC2 followed by ASCII 'A' must not swallow 'A' */
    const char bad1[] = { (char)0xC2, 'A', 'B', '\0' };
    int n = canvas_wrap_text_lines(bad1, 1, lines, 8, &trunc);
    expect(n == 1 && strcmp(lines[0], bad1) == 0, "bad UTF-8 preserves following ASCII");

    /* Truncated 3-byte sequence followed by '\n' must still break line on '\n' */
    const char bad2[] = { (char)0xE4, (char)0xB8, '\n', 'X', '\0' };
    n = canvas_wrap_text_lines(bad2, 1, lines, 8, &trunc);
    expect(n == 2 && strcmp(lines[1], "X") == 0, "bad 3-byte UTF-8 does not swallow newline");

    /* Overlong NUL 0xC0 0x80 must be rejected as invalid (not decoded as U+0000) */
    char out[16];
    const char overlong[] = { (char)0xC0, (char)0x80, 'Z', '\0' };
    canvas_utf8_strlcpy(out, overlong, sizeof(out));
    expect(strcmp(out, overlong) == 0, "utf8_strlcpy handles overlong bytes safely");
}

static int count_ink_in_box(int x0, int y0, int w, int h, unsigned char bg)
{
    int ink = 0;
    for (int y = y0; y < y0 + h; y++) {
        for (int x = x0; x < x0 + w; x++) {
            if (s_pixel_fn(x, y, s_pixel_ctx) != bg) {
                ink++;
            }
        }
    }
    return ink;
}

static void test_proportional_latin_and_layouts(void)
{
    /* 1. Proportional advance: 'i' narrower than 'W' across native & SDF scales */
    expect(font_latin_advance_px('i', 1) < font_latin_advance_px('W', 1),
           "proportional scale 1: adv('i') < adv('W')");
    expect(font_latin_advance_px('i', 4) < font_latin_advance_px('W', 4),
           "proportional scale 4: adv('i') < adv('W')");
    expect(font_latin_advance_px('i', 6) < font_latin_advance_px('W', 6),
           "proportional scale 6: adv('i') < adv('W')");

    /* 2. Native tiers (1..4) and SDF tiers (5, 6, 9, 13) all render non-empty glyphs */
    const int scales[] = { 1, 2, 3, 4, 5, 6, 9, 13 };
    for (size_t si = 0; si < sizeof(scales) / sizeof(scales[0]); si++) {
        int sc = scales[si];
        static canvas_t cv;
        const char *lines[] = { "Ag" };
        expect(canvas_fill_text_screen(&cv, lines, 1, BLACK, WHITE, sc) == 0,
               "canvas_fill_text_screen for Ag");
        canvas_render(&cv);
        int ink = count_ink_in_box(cv.items[0].x, cv.items[0].y,
                                   cv.items[0].w, cv.items[0].h, WHITE);
        expect(ink > 0, "rendered non-empty ink for Inter scale");
    }

    /* 3. Extended Latin-1 & European glyphs render real strokes, not 16x16 hollow boxes */
    {
        static canvas_t cv;
        const char *lines[] = {
            "Sala \xC2\xB7 \xC2\xA1Hola! 22.5\xC2\xB0" "C \xE2\x82\xAC" "19.90 \xE2\x80\x94 \xE2\x86\x90 \xE2\x86\x92"
        };
        expect(canvas_fill_text_screen(&cv, lines, 1, BLACK, WHITE, 3) == 0,
               "extended Latin-1 text screen");
        expect(cv.count == 1 && cv.items[0].w > 0, "extended Latin-1 item bounds valid");
        canvas_render(&cv);
        int ink = count_ink_in_box(cv.items[0].x, cv.items[0].y,
                                   cv.items[0].w, cv.items[0].h, WHITE);
        expect(ink > 100, "extended Latin-1 rendered ink");

        /* Specifically check '¡' (0x00A1) does NOT draw a 16x16 hollow box border */
        expect(!font_latin_pixel(0x00A1, 1, 0, 0), "U+00A1 top-left is empty (not hollow box)");
        expect(font_latin_has(0x20AC) && font_latin_has(0x00B0) && font_latin_has(0x00F1),
               "font_latin_has Euro, degree, n-tilde");
    }

    /* 4. Mixed CJK + Latin wrap & render */
    {
        char lines[12][CANVAS_TEXT_MAX];
        int out_scale = 0;
        bool trunc = false;
        const char *mixed =
            "\xE4\xBC\x9A\xE8\xAE\xAE\xE5\xAE\xA4 Room 302 \xC2\xB7 24.5\xC2\xB0" "C "
            "\xE5\xBC\x80\xE5\x90\xAF\xE7\xA9\xBA\xE8\xB0\x83 Running smoothly";
        int n = canvas_wrap_text_fit(mixed, 4, lines, 12, &out_scale, &trunc);
        expect(n >= 1 && out_scale >= 1 && out_scale <= 4, "mixed CJK+Latin wraps");

        static canvas_t cv;
        const char *ptrs[12] = { 0 };
        for (int i = 0; i < n; i++) {
            ptrs[i] = lines[i];
        }
        expect(canvas_fill_text_screen(&cv, ptrs, n, BLACK, WHITE, out_scale) == 0,
               "mixed CJK+Latin fill_text_screen");
        canvas_render(&cv);
        expect(count_ink_in_box(cv.items[0].x, cv.items[0].y,
                                cv.items[0].w, cv.items[0].h, WHITE) > 0,
               "mixed CJK+Latin renders pixels");
    }

    /* 5. SoftAP setup screen bounds: inside [0, 1600) x [0, 1200) and no QR overlap */
    {
        static canvas_t cv;
        expect(canvas_fill_setup_screen(&cv, "EK410_603839", NULL) == 0,
               "canvas_fill_setup_screen succeeds");
        int qr_x = -1, qr_y = -1, qr_w = 0, qr_h = 0;
        for (int i = 0; i < cv.count; i++) {
            if (cv.items[i].type == CI_QR) {
                qr_x = cv.items[i].x;
                qr_y = cv.items[i].y;
                qr_w = (cv.items[i].qrSize + 8) * cv.items[i].scale;
                qr_h = qr_w;
            }
        }
        expect(qr_x > 0, "setup screen has QR");
        int bounds_ok = 1;
        int no_qr_overlap = 1;
        for (int i = 0; i < cv.count; i++) {
            const canvas_item_t *it = &cv.items[i];
            int w = (it->type == CI_QR) ? qr_w : it->w;
            int h = (it->type == CI_QR) ? qr_h : it->h;
            if (it->x < 0 || it->y < 0 || it->x + w > 1600 || it->y + h > 1200) {
                bounds_ok = 0;
            }
            if (it->type == CI_TEXT) {
                int overlap_x = (it->x < qr_x + qr_w) && (it->x + w > qr_x);
                int overlap_y = (it->y < qr_y + qr_h) && (it->y + h > qr_y);
                if (overlap_x && overlap_y) {
                    no_qr_overlap = 0;
                }
            }
        }
        expect(bounds_ok, "setup screen all items inside 1600x1200");
        expect(no_qr_overlap, "setup screen text does not overlap QR");

        /* Long 63-char custom passphrase must also stay inside left column & bounds */
        static canvas_t cv_long;
        expect(canvas_fill_setup_screen(
                   &cv_long, "EK410_603839",
                   "CamThink_VeryLong_Custom_SoftAP_Passphrase_2026_1234567890_ABCD") == 0,
               "canvas_fill_setup_screen long custom pass succeeds");
        int l_qr_x = -1, l_qr_y = -1, l_qr_w = 0, l_qr_h = 0;
        for (int i = 0; i < cv_long.count; i++) {
            if (cv_long.items[i].type == CI_QR) {
                l_qr_x = cv_long.items[i].x;
                l_qr_y = cv_long.items[i].y;
                l_qr_w = (cv_long.items[i].qrSize + 8) * cv_long.items[i].scale;
                l_qr_h = l_qr_w;
            }
        }
        int l_bounds_ok = 1;
        int l_no_qr_overlap = 1;
        for (int i = 0; i < cv_long.count; i++) {
            const canvas_item_t *it = &cv_long.items[i];
            int w = (it->type == CI_QR) ? l_qr_w : it->w;
            int h = (it->type == CI_QR) ? l_qr_h : it->h;
            if (it->x < 0 || it->y < 0 || it->x + w > 1600 || it->y + h > 1200) {
                l_bounds_ok = 0;
            }
            if (it->type == CI_TEXT && l_qr_x > 0) {
                int overlap_x = (it->x < l_qr_x + l_qr_w) && (it->x + w > l_qr_x);
                int overlap_y = (it->y < l_qr_y + l_qr_h) && (it->y + h > l_qr_y);
                if (overlap_x && overlap_y) {
                    l_no_qr_overlap = 0;
                }
            }
        }
        expect(l_bounds_ok, "setup screen (long pass) inside 1600x1200");
        expect(l_no_qr_overlap, "setup screen (long pass) does not overlap QR");

        /* Worst-case 63 widest Latin glyphs ('W') must still fit inside 1600x1200 without QR overlap */
        static canvas_t cv_wide;
        expect(canvas_fill_setup_screen(
                   &cv_wide, "EK410_603839",
                   "WWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWW") == 0,
               "canvas_fill_setup_screen 63xW pass succeeds");
        int w_qr_x = -1, w_qr_y = -1, w_qr_w = 0, w_qr_h = 0;
        for (int i = 0; i < cv_wide.count; i++) {
            if (cv_wide.items[i].type == CI_QR) {
                w_qr_x = cv_wide.items[i].x;
                w_qr_y = cv_wide.items[i].y;
                w_qr_w = (cv_wide.items[i].qrSize + 8) * cv_wide.items[i].scale;
                w_qr_h = w_qr_w;
            }
        }
        int w_bounds_ok = 1;
        int w_no_qr_overlap = 1;
        for (int i = 0; i < cv_wide.count; i++) {
            const canvas_item_t *it = &cv_wide.items[i];
            int w = (it->type == CI_QR) ? w_qr_w : it->w;
            int h = (it->type == CI_QR) ? w_qr_h : it->h;
            if (it->x < 0 || it->y < 0 || it->x + w > 1600 || it->y + h > 1200) {
                w_bounds_ok = 0;
            }
            if (it->type == CI_TEXT && w_qr_x > 0) {
                int overlap_x = (it->x < w_qr_x + w_qr_w) && (it->x + w > w_qr_x);
                int overlap_y = (it->y < w_qr_y + w_qr_h) && (it->y + h > w_qr_y);
                if (overlap_x && overlap_y) {
                    w_no_qr_overlap = 0;
                }
            }
        }
        expect(w_bounds_ok, "setup screen (63xW) inside 1600x1200");
        expect(w_no_qr_overlap, "setup screen (63xW) does not overlap QR");
    }

    /* 6. Boot screen layout centered and inside 1600x1200 */
    {
        static canvas_t cv;
        const char *blines[] = { "AP: EK410_603839", "IP: 192.168.4.1" };
        expect(canvas_fill_boot_screen(&cv, "EK410 SETUP", blines, 2) == 0,
               "canvas_fill_boot_screen succeeds");
        expect(cv.count == 3, "boot screen has title + 2 body lines");
        int ok = 1;
        for (int i = 0; i < cv.count; i++) {
            if (cv.items[i].x < 0 || cv.items[i].x + cv.items[i].w > 1600 ||
                cv.items[i].y < 0 || cv.items[i].y + cv.items[i].h > 1200) {
                ok = 0;
            }
        }
        expect(ok, "boot screen items inside 1600x1200");
    }
}

int main(void)
{
    check_qr_finder_and_quiet_zone(1, 20, 20);
    check_qr_finder_and_quiet_zone(4, 100, 100);
    check_qr_finder_and_quiet_zone(12, 1094, 430);
    test_utf8_invalid_and_wrap();
    test_proportional_latin_and_layouts();
    printf("RESULT: %s - %d checks, %d failed\n", fails ? "fail" : "pass", checks, fails);
    return fails ? 1 : 0;
}

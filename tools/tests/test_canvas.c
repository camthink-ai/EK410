/* Host unit tests for main/canvas.c (QR quiet zone & finder pattern + UTF-8). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "canvas.h"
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

int main(void)
{
    check_qr_finder_and_quiet_zone(1, 20, 20);
    check_qr_finder_and_quiet_zone(4, 100, 100);
    check_qr_finder_and_quiet_zone(12, 1094, 430);
    test_utf8_invalid_and_wrap();
    printf("RESULT: %s - %d checks, %d failed\n", fails ? "fail" : "pass", checks, fails);
    return fails ? 1 : 0;
}

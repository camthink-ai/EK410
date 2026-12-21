/**
 * @file canvas.h
 * @brief Draw-list canvas: text / rects / QR codes at arbitrary positions
 */
#ifndef __CANVAS_H_
#define __CANVAS_H_

#include <stdbool.h>
#include <stddef.h>
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CANVAS_MAX_ITEMS 48
#define CANVAS_TEXT_MAX 192 /* UTF-8; ~60 CJK or 190 ASCII */
#define CANVAS_QR_SLOTS 2
#define CANVAS_TEXT_SCALE_MAX 13 /* render_text / canvas text; was 8 */

/* QR encoder state is embedded in the canvas struct so a queued render can
 * not be corrupted by the next parse (version capped at 10: ~200 char URLs). */
#include "qrcodegen.h"
#define CANVAS_QR_BUF_LEN qrcodegen_BUFFER_LEN_FOR_VERSION(10)
#define CANVAS_QR_VERSION_MAX 10

typedef enum {
    CI_TEXT = 0,
    CI_RECT,
    CI_QR,
} canvas_item_type_t;

typedef struct {
    canvas_item_type_t type;
    int x, y;                 /* top-left, logical landscape (1600x1200)    */
    unsigned char color;      /* 4bpp code                                   */
    /* text */
    char text[CANVAS_TEXT_MAX];
    int scale;
    /* rect */
    int w, h, thickness;
    bool fill;
    /* qr */
    int qrSlot;               /* index into the encoded-payload slots        */
    int qrSize;               /* module count (from encoder)                 */
} canvas_item_t;

typedef struct {
    unsigned char bg;
    canvas_item_t items[CANVAS_MAX_ITEMS];
    int count;
    uint8_t qr[CANVAS_QR_SLOTS][CANVAS_QR_BUF_LEN]; /* encoded module bitmaps */
} canvas_t;

/* Map a color name ("black".."green") to the 4bpp panel code. */
unsigned char canvas_color(const char *name);

/* Parse {"bg":"white","items":[...]} into canvas_t. QR payloads are encoded
 * into shared slots immediately. Returns 0 on success. */
int canvas_parse_json(const cJSON *root, canvas_t *cv, char *errBuf, int errLen);

/* Async queue a parsed canvas for rendering; 0 = queued, -1 = busy.
 * mqtt_ack_cmd non-NULL → completion cmd_ack for that MQTT command. */
int app_epd_canvas_async(const canvas_t *cv, const char *mqtt_ack_cmd);

/* SoftAP setup layout: large text (SSID/pass/URL) + QR for http://192.168.4.1.
 * Returns 0 on success. */
int canvas_fill_setup_screen(canvas_t *cv, const char *ssid, const char *pass);

/* Boot/status layout: centered title + body lines. Returns 0 on success. */
int canvas_fill_boot_screen(canvas_t *cv, const char *title,
                            const char *const *lines, int line_count);

/* Multiline UTF-8 text screen (Inter proportional Latin + GB2312 16x16).
 * Short copy is centered; dense/long paragraphs use top-left fill. */
int canvas_fill_text_screen(canvas_t *cv, const char *const *lines, int line_count,
                            unsigned char fg, unsigned char bg, int scale);

/* Wrap UTF-8 to panel width at scale (honors \\n; CJK soft-wrap by glyph).
 * Writes up to max_lines into lines[][CANVAS_TEXT_MAX]. Returns line count.
 * If truncated != NULL, sets *truncated when input did not fully fit. */
int canvas_wrap_text_lines(const char *text, int scale,
                           char lines[][CANVAS_TEXT_MAX], int max_lines,
                           bool *truncated);

/* Pick scale (≤ requested) so wrapped text fits panel height; may shrink to 1.
 * Returns line count; sets *out_scale. truncated if still not all text fits. */
int canvas_wrap_text_fit(const char *text, int scale_req,
                         char lines[][CANVAS_TEXT_MAX], int max_lines,
                         int *out_scale, bool *truncated);

/* Copy UTF-8 without splitting a multibyte sequence. */
void canvas_utf8_strlcpy(char *dst, const char *src, size_t dstSz);

/* Render a canvas right now (blocking, 20-40 s) — used by the render task. */
void canvas_render(const canvas_t *cv);

#ifdef __cplusplus
}
#endif

#endif /* __CANVAS_H_ */

/**
 * @file canvas.c
 * @brief Canvas draw-list: JSON parse + per-pixel evaluation + QR encoding.
 *
 * Rendering is per-pixel over logical landscape 1600x1200 (C61 has no full
 * framebuffer). Text supports UTF-8 Latin (Inter proportional) + CJK (16x16 GB2312 set).
 * QR payloads (max 2 per canvas) are encoded up-front with Nayuki qrcodegen.
 */
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "cJSON.h"
#include "qrcodegen.h"

#include "canvas.h"
#include "app_epd.h"
#include "font_latin.h"
#include "font_hz16.h"
#include "epd709.h"

#define TAG "-->CVS"

/* QR scratch (~3.9 KB) is needed only briefly per encode — allocate in PSRAM on
 * ESP32-C61 and free right after so internal DRAM stays free for Wi-Fi/MQTT. */
static uint8_t *qr_tmp_alloc(void)
{
#ifdef ESP_PLATFORM
    uint8_t *p = heap_caps_malloc(qrcodegen_BUFFER_LEN_MAX,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) {
        return p;
    }
#endif
    return malloc(qrcodegen_BUFFER_LEN_MAX);
}

static uint32_t latin_fallback_cp(uint32_t cp);
static int glyph_advance_px(uint32_t cp, int scale);
static int measure_line_px(const char *s, int scale);
static int utf8_decode(const char *s, int *advance, uint32_t *cp);

/* Copy UTF-8 without splitting a multibyte sequence (strlcpy can truncate mid-glyph). */
void canvas_utf8_strlcpy(char *dst, const char *src, size_t dstSz)
{
    if (!dst || dstSz == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    while (src[i] && i + 1 < dstSz) {
        int adv = 1;
        uint32_t cp = 0;
        utf8_decode(src + i, &adv, &cp);
        if (i + (size_t)adv >= dstSz) {
            break;
        }
        for (int k = 0; k < adv; k++) {
            dst[i + (size_t)k] = src[i + (size_t)k];
        }
        i += (size_t)adv;
    }
    dst[i] = '\0';
}

unsigned char canvas_color(const char *name)
{
    if (!name) return 0x00;
    if (!strcasecmp(name, "white"))  return 0x11;
    if (!strcasecmp(name, "yellow")) return 0x22;
    if (!strcasecmp(name, "red"))    return 0x33;
    if (!strcasecmp(name, "blue"))   return 0x55;
    if (!strcasecmp(name, "green"))  return 0x66;
    return 0x00;
}

static int json_int(const cJSON *obj, const char *key, int def)
{
    const cJSON *v = cJSON_GetObjectItem(obj, key);
    return cJSON_IsNumber(v) ? v->valueint : def;
}

static bool json_color(const cJSON *obj, const char *key, unsigned char *out)
{
    const cJSON *v = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsString(v)) {
        *out = canvas_color(v->valuestring);
        return true;
    }
    return false;
}

int canvas_parse_json(const cJSON *root, canvas_t *cv, char *errBuf, int errLen)
{
    memset(cv, 0, sizeof(*cv));
    cv->bg = 0x11;
    json_color(root, "bg", &cv->bg);

    int qrSlot = 0;
    const cJSON *items = cJSON_GetObjectItem(root, "items");
    if (!cJSON_IsArray(items)) {
        snprintf(errBuf, errLen, "missing items[]");
        return -1;
    }

    const cJSON *it;
    cJSON_ArrayForEach(it, items) {
        if (cv->count >= CANVAS_MAX_ITEMS) {
            break;
        }
        const cJSON *type = cJSON_GetObjectItem(it, "type");
        if (!cJSON_IsString(type)) {
            continue;
        }
        canvas_item_t *item = &cv->items[cv->count];
        item->x = json_int(it, "x", 0);
        item->y = json_int(it, "y", 0);
        if (!json_color(it, "color", &item->color)) {
            item->color = 0x00;
        }

        if (!strcasecmp(type->valuestring, "text")) {
            const cJSON *t = cJSON_GetObjectItem(it, "text");
            if (!cJSON_IsString(t)) {
                continue;
            }
            item->type = CI_TEXT;
            canvas_utf8_strlcpy(item->text, t->valuestring, sizeof(item->text));
            item->scale = json_int(it, "scale", 3);
            if (item->scale < 1) item->scale = 1;
            if (item->scale > CANVAS_TEXT_SCALE_MAX) item->scale = CANVAS_TEXT_SCALE_MAX;
            /* UTF-8 advance: proportional Inter Latin, 16*scale CJK cell. */
            int lines = 1, maxW = 0, adv = 0;
            for (int i = 0; item->text[i];) {
                if (item->text[i] == '\n') {
                    if (adv > maxW) {
                        maxW = adv;
                    }
                    lines++;
                    adv = 0;
                    i++;
                    continue;
                }
                int step = 1;
                uint32_t cp = 0;
                utf8_decode(item->text + i, &step, &cp);
                adv += glyph_advance_px(cp, item->scale);
                i += step;
            }
            if (adv > maxW) {
                maxW = adv;
            }
            item->w = maxW;
            item->h = lines * (HZ16_H * item->scale + item->scale);
        } else if (!strcasecmp(type->valuestring, "rect")) {
            item->type = CI_RECT;
            item->w = json_int(it, "w", 100);
            item->h = json_int(it, "h", 100);
            item->thickness = json_int(it, "thickness", 4);
            /* Accept JSON bool or number (SoftAP historically sent fill:1). */
            const cJSON *f = cJSON_GetObjectItem(it, "fill");
            if (cJSON_IsBool(f)) {
                item->fill = cJSON_IsTrue(f);
            } else if (cJSON_IsNumber(f)) {
                item->fill = (f->valuedouble != 0.0);
            } else {
                item->fill = false;
            }
        } else if (!strcasecmp(type->valuestring, "qr")) {
            if (qrSlot >= CANVAS_QR_SLOTS) {
                snprintf(errBuf, errLen, "max %d qr items", CANVAS_QR_SLOTS);
                return -1;
            }
            const cJSON *t = cJSON_GetObjectItem(it, "text");
            if (!cJSON_IsString(t)) {
                continue;
            }
            uint8_t *qr_tmp = qr_tmp_alloc();
            if (!qr_tmp) {
                snprintf(errBuf, errLen, "qr OOM");
                return -1;
            }
            bool ok = qrcodegen_encodeText(t->valuestring, qr_tmp,
                                           cv->qr[qrSlot], qrcodegen_Ecc_MEDIUM,
                                           qrcodegen_VERSION_MIN, CANVAS_QR_VERSION_MAX,
                                           qrcodegen_Mask_AUTO, true);
            free(qr_tmp);
            if (!ok) {
                snprintf(errBuf, errLen, "qr encode failed (payload > v%d?)", CANVAS_QR_VERSION_MAX);
                return -1;
            }
            item->type = CI_QR;
            canvas_utf8_strlcpy(item->text, t->valuestring, sizeof(item->text)); /* keep payload for logs */
            item->qrSlot = qrSlot;
            item->qrSize = qrcodegen_getSize(cv->qr[qrSlot]);
            /* Prefer target pixel size (includes 4-module quiet zone); else scale. */
            int size_px = json_int(it, "size", 0);
            int scale = json_int(it, "scale", 0);
            if (size_px > 0 && item->qrSize > 0) {
                scale = size_px / (item->qrSize + 8);
            }
            if (scale < 2) {
                scale = 2;
            }
            if (scale > 16) {
                scale = 16;
            }
            item->scale = scale;
            /* Dark modules must be black for phone cameras on Spectra-6. */
            item->color = 0x00;
            qrSlot++;
        } else {
            snprintf(errBuf, errLen, "unknown item type");
            return -1;
        }
        cv->count++;
    }
    ESP_LOGI(TAG, "canvas parsed: %d items", cv->count);
    return 0;
}

/* ---------- per-pixel evaluation ---------- */

/* Map unsupported Unicode punctuation (often pasted from Word/IME) to a
 * supported glyph so dashes / quotes / bullets render instead of hollow boxes.
 * Characters natively present in font_latin are handled directly there. */
static uint32_t latin_fallback_cp(uint32_t cp)
{
    if (cp >= 0xFF01 && cp <= 0xFF5E) {
        return cp - 0xFEE0; /* fullwidth ASCII */
    }
    switch (cp) {
    case 0x2010: case 0x2011: case 0x2012:
    case 0x2015: case 0x2212: case 0xFE58:
    case 0xFE63: case 0xFF0D:
        return '-';
    case 0x201A: case 0x2032:
        return '\'';
    case 0x201E: case 0x2033:
        return '"';
    case 0x2023: case 0x2043: case 0x30FB: /* • stand-ins */
        return 0x2022;
    case 0x3000:
        return ' ';
    case 0x2715: case 0x2716: /* ✕ ✖ */
        return 0x00D7;
    default:
        return 0;
    }
}

static int utf8_decode(const char *s, int *advance, uint32_t *cp)
{
    const unsigned char *p = (const unsigned char *)s;
    if (p[0] < 0x80) {
        *cp = p[0];
        *advance = 1;
        return 0;
    }
    if ((p[0] & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
        uint32_t v = ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
        if (v >= 0x80) {
            *cp = v;
            *advance = 2;
            return 0;
        }
    } else if ((p[0] & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 &&
               (p[2] & 0xC0) == 0x80) {
        uint32_t v = ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) |
                     (p[2] & 0x3F);
        if (v >= 0x800 && (v < 0xD800 || v > 0xDFFF)) {
            *cp = v;
            *advance = 3;
            return 0;
        }
    } else if ((p[0] & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 &&
               (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
        uint32_t v = ((uint32_t)(p[0] & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
                     ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
        if (v >= 0x10000 && v <= 0x10FFFF) {
            *cp = v;
            *advance = 4;
            return 0;
        }
    }
    *cp = '?';
    *advance = 1;
    return -1;
}

static int glyph_advance_px(uint32_t cp, int scale)
{
    /* C0 controls other than the '\n' the loops stop at (e.g. the '\r' of a
     * CRLF payload) take no cell — they used to draw a trailing '?'. */
    if (cp < 0x20 || cp == 0x7F) {
        return 0;
    }
    if (scale < 1) {
        scale = 1;
    }
    if (font_latin_has(cp)) {
        return font_latin_advance_px(cp, scale);
    }
    uint32_t fb = latin_fallback_cp(cp);
    if (fb) {
        return font_latin_advance_px(fb, scale);
    }
    return HZ16_W * scale;
}

static int measure_line_px(const char *s, int scale)
{
    int w = 0;
    if (!s) {
        return 0;
    }
    for (int i = 0; s[i] && s[i] != '\n';) {
        int step = 1;
        uint32_t cp = 0;
        utf8_decode(s + i, &step, &cp);
        w += glyph_advance_px(cp, scale);
        i += step;
    }
    return w;
}

/* One pixel of a character cell: Inter proportional Latin or CJK 16x16, or a
 * hollow box when the panel font has no glyph for it. (lx, ly) are screen px. */
static bool cell_glyph_bit(uint32_t cp, int scale, int lx, int ly)
{
    if (scale < 1) {
        scale = 1;
    }
    if (font_latin_has(cp)) {
        return font_latin_pixel(cp, scale, lx, ly);
    }
    uint32_t fb = latin_fallback_cp(cp);
    if (fb) {
        return font_latin_pixel(fb, scale, lx, ly);
    }
    int gx = lx / scale;
    int gy = ly / scale;
    /* Panel font is BMP GB2312 only — emoji / rare CJK / non-BMP → box. */
    uint8_t bits[32];
    bool have = (cp <= 0xFFFF) && hz16_lookup((uint16_t)cp, bits);
    if (!have) {
        /* Visible 16x16 outline so missing glyphs are obvious, not a speck. */
        return (gx == 0 || gy == 0 || gx == HZ16_W - 1 || gy == HZ16_H - 1);
    }
    if (gx < 0 || gx >= HZ16_W || gy < 0 || gy >= HZ16_H) {
        return false;
    }
    uint16_t row = ((uint16_t)bits[gy * 2] << 8) | bits[gy * 2 + 1];
    return (row & (0x8000 >> gx)) != 0;
}

/* Where every cell of a text item starts, built once per render. A panel
   pixel used to re-decode the UTF-8 string to find its cell: a screen of
   long text spent ~37 s in there — more than the panel's own refresh. */
typedef struct {
    int x0;          /* cell start, screen pixels from the item's left edge */
    uint16_t w;      /* cell width in screen pixels at it->scale            */
    uint32_t cp;
} text_cell_t;

typedef struct {
    int nlines;
    int first[CANVAS_TEXT_MAX + 1]; /* cells of line i: first[i] .. first[i+1] */
    int ncells;
    text_cell_t cell[CANVAS_TEXT_MAX];
} text_cache_t;

/* Render task only, one canvas at a time; NULL = use text_pixel(). */
static text_cache_t *s_tcache[CANVAS_MAX_ITEMS];

static text_cache_t *text_cache_build(const canvas_item_t *it)
{
    text_cache_t *tc = calloc(1, sizeof(*tc));
    if (!tc) {
        return NULL;
    }
    int scale = it->scale > 0 ? it->scale : 1;
    int cursor = 0, line = 0, idx = 0;
    while (it->text[idx] && tc->ncells < CANVAS_TEXT_MAX) {
        if (it->text[idx] == '\n') {
            line++;
            tc->first[line] = tc->ncells;
            cursor = 0;
            idx++;
            continue;
        }
        int adv = 1;
        uint32_t cp = 0;
        utf8_decode(it->text + idx, &adv, &cp);
        text_cell_t *c = &tc->cell[tc->ncells++];
        c->x0 = cursor;
        c->w = (uint16_t)glyph_advance_px(cp, scale);
        c->cp = cp;
        cursor += c->w;
        idx += adv;
    }
    tc->first[line + 1] = tc->ncells;
    tc->nlines = line + 1;
    return tc;
}

/* Same answer as text_pixel(), from the cache. A column of a text item
 * stays in one cell of one line for a whole character height, so the cell
 * search is remembered from one pixel to the next. */
static int s_memo_item = -1, s_memo_line = -1, s_memo_q = -1, s_memo_cell = -1;

static bool text_pixel_cached(const canvas_item_t *it, const text_cache_t *tc, int x, int y,
                              int item_index)
{
    if (x < it->x || y < it->y || x >= it->x + it->w || y >= it->y + it->h) {
        return false;
    }
    const int scale = it->scale > 0 ? it->scale : 1;
    const int lineH = HZ16_H * scale + scale;
    const int line = (y - it->y) / lineH;
    const int py = (y - it->y) % lineH;
    if (py >= HZ16_H * scale || line >= tc->nlines) {
        return false;
    }
    const int px = x - it->x; /* screen pixels from the item's left edge */
    if (item_index != s_memo_item || line != s_memo_line || px != s_memo_q) {
        int lo = tc->first[line], hi = tc->first[line + 1];
        while (lo < hi) { /* first cell of the line that starts after px */
            const int mid = (lo + hi) / 2;
            if (tc->cell[mid].x0 <= px) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        /* −1: before the first cell, past the last one, or a zero-width cell */
        s_memo_cell = (lo == tc->first[line] || px >= tc->cell[lo - 1].x0 + tc->cell[lo - 1].w)
                          ? -1 : lo - 1;
        s_memo_item = item_index;
        s_memo_line = line;
        s_memo_q = px;
    }
    if (s_memo_cell < 0) {
        return false;
    }
    const text_cell_t *c = &tc->cell[s_memo_cell];
    return cell_glyph_bit(c->cp, scale, px - c->x0, py);
}

/* multiline UTF-8 text; bbox precomputed at parse time */
static bool text_pixel(const canvas_item_t *it, int x, int y)
{
    if (x < it->x || y < it->y || x >= it->x + it->w || y >= it->y + it->h) {
        return false;
    }
    int scale = it->scale > 0 ? it->scale : 1;
    int lineH = HZ16_H * scale + scale;
    int line = (y - it->y) / lineH;
    int py = (y - it->y) % lineH;
    if (py >= HZ16_H * scale) {
        return false;
    }

    /* seek to line */
    int idx = 0, cur = 0;
    while (cur < line && it->text[idx]) {
        if (it->text[idx] == '\n') {
            cur++;
            idx++;
        } else {
            int adv = 1;
            uint32_t cp;
            utf8_decode(it->text + idx, &adv, &cp);
            idx += adv;
        }
    }
    if (!it->text[idx] || it->text[idx] == '\n') {
        return false;
    }

    int px = x - it->x;
    int cursor = 0;
    while (it->text[idx] && it->text[idx] != '\n') {
        int adv = 1;
        uint32_t cp = 0;
        utf8_decode(it->text + idx, &adv, &cp);
        int cellPx = glyph_advance_px(cp, scale);
        if (px >= cursor && px < cursor + cellPx) {
            return cell_glyph_bit(cp, scale, px - cursor, py);
        }
        cursor += cellPx;
        idx += adv;
    }
    return false;
}

static bool rect_pixel(const canvas_item_t *it, int x, int y)
{
    int dx = x - it->x, dy = y - it->y;
    if (dx < 0 || dy < 0 || dx >= it->w || dy >= it->h) {
        return false;
    }
    if (it->fill) {
        return true;
    }
    int t = it->thickness;
    return (dx < t || dy < t || dx >= it->w - t || dy >= it->h - t);
}

static bool qr_pixel(const canvas_t *cv, const canvas_item_t *it, int x, int y)
{
    /* ISO quiet zone: ≥4 light modules around the symbol (critical for scanners). */
    const int margin = 4 * it->scale;
    const int outer = (it->qrSize + 8) * it->scale;
    int dx = x - it->x, dy = y - it->y;
    if (dx < 0 || dy < 0 || dx >= outer || dy >= outer) {
        return false;
    }
    if (dx < margin || dy < margin) {
        return false; /* quiet zone → panel background (must stay light) */
    }
    int px = (dx - margin) / it->scale;
    int py = (dy - margin) / it->scale;
    if (px >= it->qrSize || py >= it->qrSize) {
        return false; /* quiet zone → panel background (must stay light) */
    }
    return qrcodegen_getModule(cv->qr[it->qrSlot], px, py);
}

/* The panel takes one logical column at a time (a native row is x = const).
 * For the column being streamed, s_ycover lists the items that cover each
 * logical row — in list order, the last one on top — so a pixel tests the one
 * or two items that can cover it. It used to test every item's box, read from
 * PSRAM, for every pixel: a screen of text keeps ~30 full-width items and
 * spent 16 s in there, a third of the refresh. A row covered by more than
 * COLUMN_COVER_MAX items falls back to the column's full list. Render task
 * only; s_ycover is allocated per render and NULL means "not available". */
#define COLUMN_COVER_MAX 4
static int s_col_x = -1;
static int s_col_n;
static uint8_t s_col_item[CANVAS_MAX_ITEMS];
static uint8_t *s_ycover;     /* [EPD_PANEL_H][COLUMN_COVER_MAX], 0xFF = empty */
static uint8_t *s_yoverflow;  /* that row has more items than fit */

/* Box the item can draw in; QR items carry no w/h of their own. */
static void item_extents(const canvas_item_t *it, int *w, int *h)
{
    *w = it->w;
    *h = it->h;
    if (it->type == CI_QR) {
        *w = (it->qrSize + 8) * it->scale; /* quiet zone included */
        *h = *w;
    }
}

static void column_prepare(const canvas_t *cv, int x)
{
    s_col_x = x;
    s_col_n = 0;
    s_memo_item = -1;
    if (s_ycover) {
        memset(s_ycover, 0xFF, (size_t)EPD_PANEL_H * COLUMN_COVER_MAX);
        memset(s_yoverflow, 0, EPD_PANEL_H);
    }
    for (int i = 0; i < cv->count && i < CANVAS_MAX_ITEMS; i++) {
        const canvas_item_t *it = &cv->items[i];
        int w, h;
        item_extents(it, &w, &h);
        const int dx = x - it->x;
        if (w <= 0 || h <= 0 || dx < 0 || dx >= w) {
            continue;
        }
        s_col_item[s_col_n++] = (uint8_t)i;
        if (s_ycover) {
            const int64_t top = it->y, bottom = (int64_t)it->y + h;
            const int y0 = top < 0 ? 0 : (top > EPD_PANEL_H ? EPD_PANEL_H : (int)top);
            const int y1 = bottom < 0 ? 0 : (bottom > EPD_PANEL_H ? EPD_PANEL_H : (int)bottom);
            for (int y = y0; y < y1; y++) {
                uint8_t *slot = s_ycover + (size_t)y * COLUMN_COVER_MAX;
                int k = 0;
                while (k < COLUMN_COVER_MAX && slot[k] != 0xFF) {
                    k++;
                }
                if (k < COLUMN_COVER_MAX) {
                    slot[k] = (uint8_t)i;
                } else {
                    s_yoverflow[y] = 1;
                }
            }
        }
    }
}

static bool item_hit(const canvas_t *cv, int i, int x, int y)
{
    const canvas_item_t *it = &cv->items[i];
    switch (it->type) {
    case CI_TEXT:
        return s_tcache[i] ? text_pixel_cached(it, s_tcache[i], x, y, i) : text_pixel(it, x, y);
    case CI_RECT:
        return rect_pixel(it, x, y);
    case CI_QR:
        return qr_pixel(cv, it, x, y);
    }
    return false;
}

/* Later items draw over earlier ones: testing from the top down and stopping
 * at the first hit gives the same pixel as testing all of them in order. */
static unsigned char canvas_pixel(int x, int y, void *ctx)
{
    const canvas_t *cv = (const canvas_t *)ctx;
    if (x != s_col_x) {
        column_prepare(cv, x);
    }
    if (y < 0 || y >= EPD_PANEL_H) {
        return cv->bg;
    }
    if (s_ycover && !s_yoverflow[y]) {
        const uint8_t *slot = s_ycover + (size_t)y * COLUMN_COVER_MAX;
        for (int k = COLUMN_COVER_MAX - 1; k >= 0; k--) {
            if (slot[k] != 0xFF && item_hit(cv, slot[k], x, y)) {
                return cv->items[slot[k]].color;
            }
        }
        return cv->bg;
    }
    unsigned char c = cv->bg;
    for (int k = s_col_n - 1; k >= 0; k--) {
        if (item_hit(cv, s_col_item[k], x, y)) {
            c = cv->items[s_col_item[k]].color;
            break;
        }
    }
    return c;
}

void canvas_render(const canvas_t *cv)
{
    memset(s_tcache, 0, sizeof(s_tcache));
    s_col_x = -1;
    /* 6 KB; PSRAM (it is larger than the internal-RAM cut-off), read along y */
    s_ycover = calloc((size_t)EPD_PANEL_H * (COLUMN_COVER_MAX + 1), 1);
    s_yoverflow = s_ycover ? s_ycover + (size_t)EPD_PANEL_H * COLUMN_COVER_MAX : NULL;
    for (int i = 0; i < cv->count && i < CANVAS_MAX_ITEMS; i++) {
        if (cv->items[i].type == CI_TEXT) {
            s_tcache[i] = text_cache_build(&cv->items[i]);
        }
    }
    epd_stream_render(canvas_pixel, (void *)cv);
    free(s_ycover);
    s_ycover = NULL;
    s_yoverflow = NULL;
    for (int i = 0; i < CANVAS_MAX_ITEMS; i++) {
        free(s_tcache[i]);
        s_tcache[i] = NULL;
    }
}

static int setup_add_text(canvas_t *cv, int x, int y, int scale, const char *text)
{
    if (cv->count >= CANVAS_MAX_ITEMS || !text) {
        return -1;
    }
    if (scale < 1) {
        scale = 1;
    }
    if (scale > CANVAS_TEXT_SCALE_MAX) {
        scale = CANVAS_TEXT_SCALE_MAX;
    }
    canvas_item_t *it = &cv->items[cv->count++];
    memset(it, 0, sizeof(*it));
    it->type = CI_TEXT;
    it->x = x;
    it->y = y;
    it->scale = scale;
    it->color = 0x00; /* black */
    canvas_utf8_strlcpy(it->text, text, sizeof(it->text));
    it->w = measure_line_px(it->text, scale);
    it->h = FONT_H * scale;
    return 0;
}

static bool wrap_break_after(uint32_t cp)
{
    if (cp == ' ' || cp == '\t') {
        return true;
    }
    /* Common CJK / ASCII punctuation — prefer break after these. */
    switch (cp) {
    case ',': case '.': case ';': case ':': case '!': case '?':
    case 0x3001: case 0x3002: /* 、。 */
    case 0xFF0C: case 0xFF0E: /* ，． */
    case 0xFF1B: case 0xFF1A: /* ；： */
    case 0xFF01: case 0xFF1F: /* ！？ */
    case 0x2014: case 0x2026: /* — … */
        return true;
    default:
        return false;
    }
}

int canvas_wrap_text_lines(const char *text, int scale,
                           char lines[][CANVAS_TEXT_MAX], int max_lines,
                           bool *truncated)
{
    if (truncated) {
        *truncated = false;
    }
    if (!lines || max_lines <= 0) {
        if (truncated && text && text[0]) {
            *truncated = true;
        }
        return 0;
    }
    if (!text) {
        text = "";
    }
    if (scale < 1) {
        scale = 1;
    }
    if (scale > CANVAS_TEXT_SCALE_MAX) {
        scale = CANVAS_TEXT_SCALE_MAX;
    }

    /* Match canvas_fill_text_screen side margin (48px each). */
    const int max_px = EPD_PANEL_W - 96;
    int count = 0;
    int line_px = 0;
    int line_bytes = 0;
    int last_break_bytes = -1; /* soft-break point inside current line */

    lines[0][0] = '\0';

    const char *p = text;
    while (*p && count < max_lines) {
        if (*p == '\r') {
            p++;
            continue;
        }
        if (*p == '\n') {
            lines[count][line_bytes] = '\0';
            count++;
            p++;
            if (count >= max_lines) {
                break;
            }
            lines[count][0] = '\0';
            line_px = 0;
            line_bytes = 0;
            last_break_bytes = -1;
            continue;
        }

        int adv = 1;
        uint32_t cp = 0;
        utf8_decode(p, &adv, &cp);
        int cw = glyph_advance_px(cp, scale);

        if (line_bytes + adv >= CANVAS_TEXT_MAX || line_px + cw > max_px) {
            if (line_bytes == 0) {
                /* Glyph alone exceeds width/buffer — force one cell. */
                if (adv < CANVAS_TEXT_MAX) {
                    memcpy(lines[count], p, (size_t)adv);
                    lines[count][adv] = '\0';
                    line_bytes = adv;
                    line_px = cw;
                }
                p += adv;
                continue;
            }
            /* Flush at last punctuation/space if any; else hard break.
             * Copy remainder BEFORE writing the NUL — lines[count]+cut is the
             * source of rem; nulling first made every subsequent row empty. */
            int cut = line_bytes;
            if (last_break_bytes > 0) {
                cut = last_break_bytes;
                while (cut > 0 && lines[count][cut - 1] == ' ') {
                    cut--;
                }
            }
            int rem = line_bytes - cut;
            char hold[CANVAS_TEXT_MAX];
            if (rem > 0) {
                if (rem >= CANVAS_TEXT_MAX) {
                    rem = CANVAS_TEXT_MAX - 1;
                }
                memcpy(hold, lines[count] + cut, (size_t)rem);
            }
            lines[count][cut] = '\0';
            count++;
            if (count >= max_lines) {
                break;
            }
            /* Drop one leading ASCII space carried from the soft-break. */
            int off = 0;
            if (rem > 0 && hold[0] == ' ') {
                off = 1;
            }
            int kept = rem - off;
            if (kept > 0) {
                memcpy(lines[count], hold + off, (size_t)kept);
            }
            lines[count][kept] = '\0';
            line_bytes = kept;
            line_px = measure_line_px(lines[count], scale);
            last_break_bytes = -1;
            /* Current glyph not consumed yet — loop again without advancing p. */
            continue;
        }

        memcpy(lines[count] + line_bytes, p, (size_t)adv);
        line_bytes += adv;
        line_px += cw;
        lines[count][line_bytes] = '\0';
        if (wrap_break_after(cp)) {
            last_break_bytes = line_bytes;
        }
        p += adv;
    }

    if (count < max_lines && line_bytes > 0) {
        lines[count][line_bytes] = '\0';
        count++;
    }
    if (truncated && *p) {
        *truncated = true;
    }
    return count;
}

int canvas_wrap_text_fit(const char *text, int scale_req,
                         char lines[][CANVAS_TEXT_MAX], int max_lines,
                         int *out_scale, bool *truncated)
{
    int scale = scale_req;
    if (scale < 1) {
        scale = 1;
    }
    if (scale > CANVAS_TEXT_SCALE_MAX) {
        scale = CANVAS_TEXT_SCALE_MAX;
    }

    int count = 0;
    bool trunc = false;
    for (;;) {
        trunc = false;
        count = canvas_wrap_text_lines(text, scale, lines, max_lines, &trunc);
        int line_h = HZ16_H * scale + scale;
        if (line_h < 1) {
            line_h = 1;
        }
        int fit = (EPD_PANEL_H - 80) / line_h;
        if (fit < 1) {
            fit = 1;
        }
        if (fit > max_lines) {
            fit = max_lines;
        }
        if (!trunc && count <= fit) {
            break;
        }
        if (scale <= 1) {
            /* Cap to lines that fit on panel at scale 1. */
            if (count > fit) {
                count = canvas_wrap_text_lines(text, 1, lines, fit, &trunc);
            }
            scale = 1;
            break;
        }
        scale--;
    }

    if (out_scale) {
        *out_scale = scale;
    }
    if (truncated) {
        *truncated = trunc;
    }
    return count;
}

int canvas_fill_text_screen(canvas_t *cv, const char *const *lines, int line_count,
                            unsigned char fg, unsigned char bg, int scale)
{
    if (!cv) {
        return -1;
    }
    memset(cv, 0, sizeof(*cv));
    cv->bg = bg;
    if (scale < 1) {
        scale = 1;
    }
    if (scale > CANVAS_TEXT_SCALE_MAX) {
        scale = CANVAS_TEXT_SCALE_MAX;
    }
    if (line_count < 0) {
        line_count = 0;
    }
    if (line_count > CANVAS_MAX_ITEMS) {
        line_count = CANVAS_MAX_ITEMS;
    }

    /* Short copy → centered (legacy). Dense/long → top-left so the panel fills. */
    const int margin = 48;
    int line_h = HZ16_H * scale + scale;
    if (line_h < 1) {
        line_h = 1;
    }

    int nonempty = 0;
    for (int i = 0; i < line_count; i++) {
        if (lines[i] && lines[i][0]) {
            nonempty++;
        }
    }
    int total_h = nonempty * line_h;
    /* ≥5 lines or taller than ~1/3 panel → treat as dense paragraph. */
    bool dense = (nonempty >= 5) || (total_h > EPD_PANEL_H / 3);
    int top;
    if (dense) {
        top = margin;
    } else {
        top = (EPD_PANEL_H - total_h) / 2;
        if (top < margin) {
            top = margin;
        }
    }

    for (int i = 0; i < line_count; i++) {
        if (!lines[i] || !lines[i][0]) {
            continue;
        }
        if (cv->count >= CANVAS_MAX_ITEMS) {
            break;
        }
        int y = top + cv->count * line_h;
        if (y + HZ16_H * scale > EPD_PANEL_H - margin) {
            break; /* clip remaining lines rather than draw off-panel */
        }
        canvas_item_t *it = &cv->items[cv->count++];
        memset(it, 0, sizeof(*it));
        it->type = CI_TEXT;
        it->scale = scale;
        it->color = fg;
        canvas_utf8_strlcpy(it->text, lines[i], sizeof(it->text));

        it->w = measure_line_px(it->text, scale);
        it->h = HZ16_H * scale;
        if (dense) {
            it->x = margin;
        } else {
            it->x = (EPD_PANEL_W - it->w) / 2;
            if (it->x < margin) {
                it->x = margin;
            }
        }
        it->y = y;
    }
    ESP_LOGI(TAG, "text screen: %d items scale=%d line_h=%d %s top=%d",
             cv->count, scale, line_h, dense ? "dense/top" : "short/center", top);
    return 0;
}

int canvas_fill_setup_screen(canvas_t *cv, const char *ssid, const char *pass)
{
    if (!cv) {
        return -1;
    }
    memset(cv, 0, sizeof(*cv));
    cv->bg = 0x11; /* white */

    const char *ap = (ssid && ssid[0]) ? ssid : "EK410";
    const char *pw = (pass && pass[0]) ? pass : "12345678";
    char lineSsid[80];
    char linePass[80];
    snprintf(lineSsid, sizeof(lineSsid), "%s", ap);
    snprintf(linePass, sizeof(linePass), "Password  %s", pw);

    /* Left column — large readable steps (landscape 1600x1200). Keep < 980px
     * wide so text never reaches the right-side QR (qrX >= 1108). */
    const int colMaxW = 980;
    setup_add_text(cv, 72, 64, 6, "SETUP");
    setup_add_text(cv, 72, 200, 3, "1. Join Wi-Fi");
    setup_add_text(cv, 72, 280, 4, lineSsid);
    int passScale = 4;
    while (passScale > 2 && measure_line_px(linePass, passScale) > colMaxW) {
        passScale--;
    }
    if (measure_line_px(linePass, passScale) <= colMaxW) {
        setup_add_text(cv, 72, 380, passScale, linePass);
    } else {
        /* Long custom passphrase: label + wrapped password within left column. */
        int wrapScale = 2;
        size_t pwLen = strlen(pw);
        char l1[68] = {0}, l2[68] = {0};
        for (int attempt = 0; attempt < 2; attempt++) {
            size_t cut = 0;
            memset(l1, 0, sizeof(l1));
            memset(l2, 0, sizeof(l2));
            for (size_t i = 0; i < pwLen && i + 1 < sizeof(l1); i++) {
                l1[i] = pw[i];
                l1[i + 1] = '\0';
                if (measure_line_px(l1, wrapScale) > colMaxW) {
                    l1[i] = '\0';
                    break;
                }
                cut = i + 1;
            }
            if (cut == 0) {
                cut = 1;
                l1[0] = pw[0];
                l1[1] = '\0';
            }
            snprintf(l2, sizeof(l2), "%s", pw + cut);
            if (!l2[0] || measure_line_px(l2, wrapScale) <= colMaxW || wrapScale == 1) {
                break;
            }
            wrapScale = 1;
        }
        setup_add_text(cv, 72, 360, 3, "Password:");
        setup_add_text(cv, 72, 425, wrapScale, l1);
        if (l2[0]) {
            setup_add_text(cv, 72, 465, wrapScale, l2);
        }
    }
    setup_add_text(cv, 72, 520, 3, "2. Open setup page");
    setup_add_text(cv, 72, 600, 3, "http://192.168.4.1");
    setup_add_text(cv, 72, 720, 2, "or scan the QR code");

    /* Right — URL QR (works after the phone joins SoftAP). */
    static const char *kSetupUrl = "http://192.168.4.1";
    {
        uint8_t *qr_tmp = qr_tmp_alloc();
        if (!qr_tmp) {
            ESP_LOGE(TAG, "setup QR OOM");
            return -1;
        }
        bool ok = qrcodegen_encodeText(kSetupUrl, qr_tmp, cv->qr[0], qrcodegen_Ecc_MEDIUM,
                                       qrcodegen_VERSION_MIN, CANVAS_QR_VERSION_MAX,
                                       qrcodegen_Mask_AUTO, true);
        free(qr_tmp);
        if (!ok) {
            ESP_LOGE(TAG, "setup QR encode failed");
            return -1;
        }
    }
    int qrSize = qrcodegen_getSize(cv->qr[0]);
    /* Target ~420px including 4-module quiet zone. */
    int qrScale = 420 / ((qrSize > 0 ? qrSize : 1) + 8);
    if (qrScale < 8) {
        qrScale = 8;
    }
    if (qrScale > 16) {
        qrScale = 16;
    }
    int qrPx = (qrSize + 8) * qrScale;
    int qrX = 1600 - 72 - qrPx;
    int qrY = 220;
    if (cv->count >= CANVAS_MAX_ITEMS) {
        return -1;
    }
    canvas_item_t *qr = &cv->items[cv->count++];
    memset(qr, 0, sizeof(*qr));
    qr->type = CI_QR;
    qr->x = qrX;
    qr->y = qrY;
    qr->color = 0x00;
    qr->qrSlot = 0;
    qr->qrSize = qrSize;
    qr->scale = qrScale;
    canvas_utf8_strlcpy(qr->text, kSetupUrl, sizeof(qr->text));

    int scanW = measure_line_px("Scan after joining Wi-Fi", 2);
    int scanX = qrX + (qrPx - scanW) / 2;
    if (scanX + scanW > EPD_PANEL_W - 24) {
        scanX = EPD_PANEL_W - 24 - scanW;
    }
    if (scanX < 0) {
        scanX = 0;
    }
    setup_add_text(cv, scanX, qrY + qrPx + 24, 2, "Scan after joining Wi-Fi");
    ESP_LOGI(TAG, "setup screen: ssid=%s qr=%dx%d scale=%d", ap, qrSize, qrSize, qrScale);
    return 0;
}

int canvas_fill_boot_screen(canvas_t *cv, const char *title,
                            const char *const *lines, int line_count)
{
    if (!cv) {
        return -1;
    }
    memset(cv, 0, sizeof(*cv));
    cv->bg = 0x11; /* white */

    const int margin = 24;
    if (title && title[0]) {
        canvas_item_t *it = &cv->items[cv->count++];
        it->type = CI_TEXT;
        it->scale = 4;
        it->color = 0x00;
        canvas_utf8_strlcpy(it->text, title, sizeof(it->text));
        it->w = measure_line_px(it->text, it->scale);
        it->h = FONT_H * it->scale;
        it->x = (EPD_PANEL_W - it->w) / 2;
        if (it->x < margin) {
            it->x = margin;
        }
        it->y = 120;
    }

    if (line_count < 0) {
        line_count = 0;
    }
    const int body_scale = 2;
    const int line_h = FONT_H * body_scale + 4;
    int total_h = line_h * line_count;
    int top = 320;
    if (top + total_h > EPD_PANEL_H - 40) {
        top = EPD_PANEL_H - 40 - total_h;
    }
    if (top < 200) {
        top = 200;
    }
    for (int i = 0; i < line_count && cv->count < CANVAS_MAX_ITEMS; i++) {
        if (!lines || !lines[i] || !lines[i][0]) {
            continue;
        }
        int y = top + i * line_h;
        if (y + FONT_H * body_scale > EPD_PANEL_H - margin) {
            break;
        }
        canvas_item_t *it = &cv->items[cv->count++];
        it->type = CI_TEXT;
        it->scale = body_scale;
        it->color = 0x00;
        canvas_utf8_strlcpy(it->text, lines[i], sizeof(it->text));
        it->w = measure_line_px(it->text, it->scale);
        it->h = FONT_H * it->scale;
        it->x = (EPD_PANEL_W - it->w) / 2;
        if (it->x < margin) {
            it->x = margin;
        }
        it->y = y;
    }
    return 0;
}

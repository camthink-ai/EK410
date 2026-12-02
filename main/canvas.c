/**
 * @file canvas.c
 * @brief Canvas draw-list: JSON parse + per-pixel evaluation + QR encoding.
 *
 * Rendering is per-pixel over logical landscape 1600x1200 (C61 has no full
 * framebuffer). Text supports UTF-8 ASCII (8x16) + CJK (16x16 GB2312 set).
 * QR payloads (max 2 per canvas) are encoded up-front with Nayuki qrcodegen.
 */
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "cJSON.h"
#include "qrcodegen.h"

#include "canvas.h"
#include "app_epd.h"
#include "font8x16.h"
#include "font_hz16.h"
#include "epd709.h"

#define TAG "-->CVS"

/* QR payloads are encoded into cv->qr[] (inside the canvas struct, copied
 * with the render message); temp scratch is shared — serialize encode calls. */
static uint8_t s_qrTemp[qrcodegen_BUFFER_LEN_MAX];
static StaticSemaphore_t s_qrMuxBuf;
static SemaphoreHandle_t s_qrMux;
static portMUX_TYPE s_qrMuxInit = portMUX_INITIALIZER_UNLOCKED;

static SemaphoreHandle_t qr_mux(void)
{
    if (!s_qrMux) {
        taskENTER_CRITICAL(&s_qrMuxInit);
        if (!s_qrMux) {
            s_qrMux = xSemaphoreCreateMutexStatic(&s_qrMuxBuf);
        }
        taskEXIT_CRITICAL(&s_qrMuxInit);
    }
    return s_qrMux;
}

static char ascii_fallback_cp(uint32_t cp);
static int cell_w_for_cp(uint32_t cp);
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
            /* UTF-8 advance: ASCII / punctuation-fallback 8px, CJK/emoji cell 16px. */
            int lines = 1, maxAdv = 0, adv = 0;
            for (int i = 0; item->text[i];) {
                if (item->text[i] == '\n') {
                    if (adv > maxAdv) {
                        maxAdv = adv;
                    }
                    lines++;
                    adv = 0;
                    i++;
                    continue;
                }
                int step = 1;
                uint32_t cp = 0;
                utf8_decode(item->text + i, &step, &cp);
                adv += cell_w_for_cp(cp);
                i += step;
            }
            if (adv > maxAdv) {
                maxAdv = adv;
            }
            item->w = maxAdv * item->scale;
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
            SemaphoreHandle_t mux = qr_mux();
            if (!mux || xSemaphoreTake(mux, pdMS_TO_TICKS(5000)) != pdTRUE) {
                snprintf(errBuf, errLen, "qr encode busy");
                return -1;
            }
            bool ok = qrcodegen_encodeText(t->valuestring, s_qrTemp,
                                           cv->qr[qrSlot], qrcodegen_Ecc_MEDIUM,
                                           qrcodegen_VERSION_MIN, CANVAS_QR_VERSION_MAX,
                                           qrcodegen_Mask_AUTO, true);
            xSemaphoreGive(mux);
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

static unsigned char ascii_glyph_bit(char c, int row, int col)
{
    if (c < FONT_FIRST || c > FONT_LAST) {
        c = '?';
    }
    const unsigned char *g = font8x16[c - FONT_FIRST];
    return (g[row] >> (FONT_W - 1 - col)) & 1;
}

/* Map common Unicode punctuation (often pasted from Word/IME) to ASCII so
 * dashes / quotes / bullets render instead of hollow boxes. */
static char ascii_fallback_cp(uint32_t cp)
{
    if (cp >= 0xFF01 && cp <= 0xFF5E) {
        return (char)(cp - 0xFEE0); /* fullwidth ASCII */
    }
    switch (cp) {
    case 0x2010: case 0x2011: case 0x2012: case 0x2013:
    case 0x2014: case 0x2015: case 0x2212: case 0xFE58:
    case 0xFE63: case 0xFF0D:
        return '-';
    case 0x2018: case 0x2019: case 0x201A: case 0x2032:
        return '\'';
    case 0x201C: case 0x201D: case 0x201E: case 0x2033:
        return '"';
    case 0x2022: case 0x00B7: case 0x2023: case 0x2043:
    case 0x30FB: /* ・ */
        return '*';
    case 0x2026:
        return '.';
    case 0x00A0: case 0x3000:
        return ' ';
    case 0x00D7: case 0x2715: case 0x2716: /* × ✕ ✖ */
        return 'x';
    case 0x00F7: /* ÷ */
        return '/';
    case 0x2190: return '<';
    case 0x2192: return '>';
    case 0x2191: return '^';
    case 0x2193: return 'v';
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

static int cell_w_for_cp(uint32_t cp)
{
    /* C0 controls other than the '\n' the loops stop at (e.g. the '\r' of a
     * CRLF payload) take no cell — they used to draw a trailing '?'. */
    if (cp < 0x20 || cp == 0x7F) {
        return 0;
    }
    if (cp < 0x80 || ascii_fallback_cp(cp)) {
        return FONT_W;
    }
    return HZ16_W;
}

/* One bit of a character cell: ASCII 8x16, CJK 16x16, a box when the panel
   font has no glyph for it. */
static bool cell_glyph_bit(uint32_t cp, int gx, int gy)
{
    char fb = (cp < 0x80) ? (char)cp : ascii_fallback_cp(cp);
    if (fb) {
        if (gy >= FONT_H || gx >= FONT_W) {
            return false;
        }
        return ascii_glyph_bit(fb, gy, gx) != 0;
    }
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
    int x0;          /* cell start, font pixels from the item's left edge   */
    uint8_t w;       /* cell width in font pixels (0: a control character)  */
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
        c->w = (uint8_t)cell_w_for_cp(cp);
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
    const int lineH = HZ16_H * it->scale + it->scale;
    const int line = (y - it->y) / lineH;
    const int py = (y - it->y) % lineH;
    if (py >= HZ16_H * it->scale || line >= tc->nlines) {
        return false;
    }
    const int q = (x - it->x) / it->scale; /* font pixels from the item's left edge */
    if (item_index != s_memo_item || line != s_memo_line || q != s_memo_q) {
        int lo = tc->first[line], hi = tc->first[line + 1];
        while (lo < hi) { /* first cell of the line that starts after q */
            const int mid = (lo + hi) / 2;
            if (tc->cell[mid].x0 <= q) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        /* −1: before the first cell, past the last one, or a zero-width cell */
        s_memo_cell = (lo == tc->first[line] || q >= tc->cell[lo - 1].x0 + tc->cell[lo - 1].w)
                          ? -1 : lo - 1;
        s_memo_item = item_index;
        s_memo_line = line;
        s_memo_q = q;
    }
    if (s_memo_cell < 0) {
        return false;
    }
    const text_cell_t *c = &tc->cell[s_memo_cell];
    return cell_glyph_bit(c->cp, q - c->x0, py / it->scale);
}

/* multiline UTF-8 text; bbox precomputed at parse time */
static bool text_pixel(const canvas_item_t *it, int x, int y)
{
    if (x < it->x || y < it->y || x >= it->x + it->w || y >= it->y + it->h) {
        return false;
    }
    int lineH = HZ16_H * it->scale + it->scale;
    int line = (y - it->y) / lineH;
    int py = (y - it->y) % lineH;
    if (py >= HZ16_H * it->scale) {
        return false;
    }
    int gy = py / it->scale;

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
        int cw = cell_w_for_cp(cp);
        int cellPx = cw * it->scale;
        if (px >= cursor && px < cursor + cellPx) {
            return cell_glyph_bit(cp, (px - cursor) / it->scale, gy);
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
    /* Approximate bounds for hit-testing / layout (ASCII-only setup copy). */
    it->w = (int)strlen(it->text) * FONT_W * scale;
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
    /* Budget in unscaled font cells: glyph takes cell_w, screen uses *scale. */
    const int max_cells = max_px / scale;
    if (max_cells < HZ16_W) {
        /* scale too large for even one CJK — caller should shrink; still proceed. */
    }
    int count = 0;
    int line_cells = 0;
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
            line_cells = 0;
            line_bytes = 0;
            last_break_bytes = -1;
            continue;
        }

        int adv = 1;
        uint32_t cp = 0;
        utf8_decode(p, &adv, &cp);
        int cw = cell_w_for_cp(cp);

        if (line_bytes + adv >= CANVAS_TEXT_MAX || line_cells + cw > max_cells) {
            if (line_bytes == 0) {
                /* Glyph alone exceeds width/buffer — force one cell. */
                if (adv < CANVAS_TEXT_MAX) {
                    memcpy(lines[count], p, (size_t)adv);
                    lines[count][adv] = '\0';
                    line_bytes = adv;
                    line_cells = cw;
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
            line_cells = 0;
            for (int j = 0; j < line_bytes;) {
                int step = 1;
                uint32_t rcp = 0;
                utf8_decode(lines[count] + j, &step, &rcp);
                line_cells += cell_w_for_cp(rcp);
                j += step;
            }
            last_break_bytes = -1;
            /* Current glyph not consumed yet — loop again without advancing p. */
            continue;
        }

        memcpy(lines[count] + line_bytes, p, (size_t)adv);
        line_bytes += adv;
        line_cells += cw;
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

        int adv = 0;
        for (int j = 0; it->text[j];) {
            int step = 1;
            uint32_t cp = 0;
            utf8_decode(it->text + j, &step, &cp);
            adv += cell_w_for_cp(cp);
            j += step;
        }
        it->w = adv * scale;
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

int canvas_fill_setup_screen(canvas_t *cv, const char *ssid)
{
    if (!cv) {
        return -1;
    }
    memset(cv, 0, sizeof(*cv));
    cv->bg = 0x11; /* white */

    const char *ap = (ssid && ssid[0]) ? ssid : "EK410";
    char lineSsid[80];
    char linePass[48];
    snprintf(lineSsid, sizeof(lineSsid), "%s", ap);
    snprintf(linePass, sizeof(linePass), "Password  12345678");

    /* Left column — large readable steps (landscape 1600x1200). */
    setup_add_text(cv, 72, 64, 6, "SETUP");
    setup_add_text(cv, 72, 200, 3, "1. Join Wi-Fi");
    setup_add_text(cv, 72, 280, 4, lineSsid);
    setup_add_text(cv, 72, 380, 4, linePass);
    setup_add_text(cv, 72, 520, 3, "2. Open setup page");
    setup_add_text(cv, 72, 600, 3, "http://192.168.4.1");
    setup_add_text(cv, 72, 720, 2, "or scan the QR code");

    /* Right — URL QR (works after the phone joins SoftAP). */
    static const char *kSetupUrl = "http://192.168.4.1";
    {
        SemaphoreHandle_t mux = qr_mux();
        if (!mux || xSemaphoreTake(mux, pdMS_TO_TICKS(5000)) != pdTRUE) {
            ESP_LOGE(TAG, "setup QR encode busy");
            return -1;
        }
        bool ok = qrcodegen_encodeText(kSetupUrl, s_qrTemp, cv->qr[0], qrcodegen_Ecc_MEDIUM,
                                       qrcodegen_VERSION_MIN, CANVAS_QR_VERSION_MAX,
                                       qrcodegen_Mask_AUTO, true);
        xSemaphoreGive(mux);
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

    setup_add_text(cv, qrX, qrY + qrPx + 24, 2, "Scan after joining Wi-Fi");
    ESP_LOGI(TAG, "setup screen: ssid=%s qr=%dx%d scale=%d", ap, qrSize, qrSize, qrScale);
    return 0;
}

/*
 * app_epd.c — streaming display layer over the ported EPD709 driver.
 *
 * The full frame is 960000 bytes (two 480000-byte halves), which does not fit
 * in ESP32-C6 RAM next to the WiFi/MQTT stacks. Everything here therefore
 * streams: a DTM command is opened on one driver IC, 600-byte lines (or larger
 * chunks from HTTP) are pushed through a small DMA buffer, and CS is released
 * only when the half is complete.
 * Native panel is 1200x1600 with CS0/CS1 = left/right 600 px (VE071A BSP).
 * UI is landscape 1600x1200 via 90° CCW: logical (lx,ly) <-> native
 *   lx = ny, ly = NATIVE_W-1-nx.
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"

#include "app_epd.h"
#include "evtlog.h"
#include "canvas.h"
#include "epd709.h"
#include "comm.h"
#include "pindefine.h"
#include "status.h"
#include "font8x16.h"
#include "frame_data.h"
#include "board_ioext.h"
#include "splash.h"
#include "img_decode.h"
#include "mqtt.h"
#include "ota.h"
#include "wifi.h"
#include "config.h"
#include "last_frame.h"
#include "url_guard.h"

static const char *TAG = "app_epd";

/* Pause MQTT TLS before a second HTTPS client — C61 cannot hold both.
 * Also disable Wi‑Fi modem sleep so large CDN downloads do not stall. */
static void url_tls_prepare(void)
{
    wifi_throughput_boost(true);
    /* Preview b64 (~160KB) + HTTPS body fight for the same 2MB SPIRAM. */
    last_frame_preview_drop();
    /* Hold first: mqtt_stop itself arms a 3 s start-retry on STA. */
    mqtt_hold();
    if (mqtt_stop_wait(4000) != 0) {
        ESP_LOGW(TAG, "url TLS prepare: mqtt still busy — proceed carefully");
    }
    vTaskDelay(pdMS_TO_TICKS(80));
}

static void url_tls_release(void)
{
    wifi_throughput_boost(false);
    /* Before any early return: a leaked hold would keep MQTT down for good. */
    mqtt_release();
    /* Skip restore if deep sleep has already closed the job gate. */
    if (!app_epd_jobs_accepted()) {
        return;
    }
    /* Large HTTPS can leave httpd down and MQTT stopped. Restore LAN Web
     * first (non-SoftAP), then MQTT — SoftAP+STA must also restart MQTT
     * (bringup pauses httpd briefly); BLE exit restores itself. */
    if (!wifi_sta_is_connected() || wifi_ble_prov_is_up()) {
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(800));
    if (!app_epd_jobs_accepted()) {
        return;
    }
    if (!wifi_softap_is_up()) {
        wifi_network_services_restore(true);
    }
    mqtt_restore_after_temp_stop();
}

static int lf_to_upload_writer(const uint8_t *data, size_t len, void *ctx)
{
    (void)ctx;
    return epd_upload_write(data, (int)len) == 0 ? 0 : -1;
}

/** Replay flash lastfrm onto the panel (no sticky error text). */
static int panel_replay_last_frame(void)
{
    last_frame_meta_t m;
    if (last_frame_get_meta(&m) != 0 || !m.present) {
        return -1;
    }
    /* Solid clear/fill must not replace real art on boot (looks like a bug). */
    if (strcmp(m.source, "fill") == 0) {
        ESP_LOGW(TAG, "skip lastfrm src=fill — prefer splash");
        return -1;
    }
    if (epd_upload_start() != 0) {
        return -1;
    }
    last_frame_capture_abort(); /* keep existing flash copy */
    if (last_frame_stream_wait(lf_to_upload_writer, NULL, 3000) != 0) {
        epd_upload_abort();
        return -1;
    }
    return epd_upload_finish();
}

bool app_epd_boot_keep_bistable(void)
{
    last_frame_meta_t m;
    if (last_frame_get_meta(&m) != 0 || !m.present) {
        return false;
    }
    if (strcmp(m.source, "fill") != 0) {
        app_epd_note_user_content();
    }
    ESP_LOGI(TAG, "boot keep bistable glass (seq=%u src=%s)",
             (unsigned)m.seq, m.source[0] ? m.source : "-");
    return true;
}

int app_epd_boot_paint_sync(void)
{
    ESP_LOGI(TAG, "boot paint sync (before Wi-Fi)");
    if (panel_replay_last_frame() == 0) {
        app_epd_note_user_content();
        return 0;
    }
    splash_show_default();
    return 0;
}

/* Max HTTP body for display_url decode path (JPEG/PNG). Raw 960000 also fits.
 * Soft cap keeps PSRAM headroom (body + QUALITY RGB ~720KB). Hard reject
 * before buffering so a huge URL cannot hang/OOM the device. */
#define IMG_URL_MAX_BYTES (1280 * 1024)
/* PSRAM kept free beside a reserved body for the HTTP client, TLS records and
 * in-flight frames while the file is coming in. */
#define URL_BODY_RESERVE (64 * 1024)
/* Deadlines cover network + decode only. Final panel DRF has its own BUSY
 * timeout (~40s). Modem-sleep + large HTTPS used to stall past a short net
 * window (Module.png ~820KB → "URL net timeout" after TLS). */
#define IMG_URL_NET_DEADLINE_MS    120000
#define IMG_URL_DECODE_DEADLINE_MS 180000
#define IMG_URL_HTTP_TIMEOUT_MS    60000
#define IMG_URL_FORCE_SPEED_BYTES  (700 * 1024)
/* A JPEG or PNG is decoded next to its own body: the decoder pool (48 KB)
 * and the RGB buffer come out of what is left of PSRAM. With an 857 KB body
 * free PSRAM fell to ~2 KB for the seconds of the decode — and such a file
 * only decodes to 250×188 anyway. Raw frames are streamed, not decoded. */
#define IMG_URL_IMAGE_MAX_BYTES    (700 * 1024)

#define CHUNK_SIZE 8192

/* Render task stack (internal RAM — FreeRTOS stacks cannot live in PSRAM on
 * the C61). It carries the deepest TLS call chain in the firmware (URL image,
 * proxyImage, URL OTA; esp_https_ota fits in 8 KB in IDF's own example) plus
 * text wrapping, canvas and image decode. 16 KB leaves ~2x over the worst
 * path measured on hardware; the 32 KB it used to reserve was more than the
 * whole internal heap this unit has left with Wi-Fi, httpd and MQTT up. */
#define RENDER_TASK_STACK 16384

static char s_url_err[48];
static bool s_urlTouchedPanel;

const char *epd_url_last_error(void)
{
    return s_url_err;
}

static void url_fail(const char *why)
{
    strlcpy(s_url_err, why ? why : "unknown", sizeof(s_url_err));
    ESP_LOGE(TAG, "url frame fail: %s", s_url_err);
    evtlog_event("EPD", "display_url fail: %s", s_url_err);
}

static unsigned char *s_chunk; /* DMA-capable staging (also used per-line) */

/* ---- async render queue (HTTP/MQTT callers must not block on a refresh) ---- */

typedef struct {
    int kind; /* 0 text … 8 splash, 9 SoftAP proxyImage, 10 lastfrm replay, 11 URL OTA */
    bool persist_frame; /* save lastfrm after this job (user content only) */
    char mqtt_ack_cmd[24]; /* non-empty → completion cmd_ack after job */
    espd_render_t render;
    canvas_t canvas;
    unsigned char fillColor;
    char url[512];
    char bootTitle[40];
    epd_proxy_job_t *proxy;       /* kind 9 */
    SemaphoreHandle_t proxy_done; /* kind 9 */
} render_msg_t;

/* Serialises the proxy-job hand-off between its runner (render task or the
 * queue-drop path) and a waiter timeout, so exactly one side frees the job. */
static portMUX_TYPE s_proxyMux = portMUX_INITIALIZER_UNLOCKED;

static QueueHandle_t s_renderQueue;

/* Single panel lock: every path into the panel (render queue jobs, MQTT
 * commands, HTTP frame upload, main's boot/wake renders) serializes here —
 * the SPI bus and the shared DMA chunk must never have two writers. */
static SemaphoreHandle_t s_panelLock;
static bool s_panelOk;
/* Set when BUSY times out / upload aborts — next paint still draws content
 * directly (no intermediate white wipe; that was blanking the panel). */
static bool s_panelDirty = true;
static bool s_userContent; /* true after customer push; SoftAP close must not wipe */
/* Sleep gate: refuse new queue/upload; sleep_prepare HOLDs panel lock. */
static bool s_acceptJobs = true;
static bool s_sleepHoldsLock;
static volatile bool s_displayBusy;
static bool s_lastDisplayOk = true;
/* True while URL/proxy HTTP transfer runs without holding s_panelLock —
 * sleep_prepare waits for this so wifi_stop cannot cut the socket mid-body. */
static volatile bool s_netFetchBusy;

#define EPD_COLOR_WHITE 0x11

static void render_msg_free(render_msg_t *msg);

static void stream_begin(unsigned char csx);
static void stream_end(unsigned char csx);
static void epd_proxy_download(epd_proxy_job_t *job);

static void lf_commit_capture_cb(void *ctx)
{
    (void)ctx;
    last_frame_capture_commit();
}

static void lf_commit_native_cb(void *ctx)
{
    last_frame_commit_native((const char *)ctx);
}

static int epd_commit_display_with(void (*while_busy)(void *ctx), void *ctx)
{
    /* Full E6 refresh is 20–40 s. Keepalive pings during that window were
     * resetting MQTT (errno 119) and making NeoMind think the push failed
     * even when Display Done succeeded. Pause MQTT for the refresh unless
     * a caller already stopped it (URL TLS path holds mqtt_hold). */
    const bool need_pause =
        !wifi_ble_prov_is_up() &&
        (mqtt_is_started() || mqtt_is_connected());
    if (need_pause) {
        mqtt_hold();
        if (mqtt_stop_wait(3000) != 0) {
            ESP_LOGW(TAG, "display: mqtt still busy — refresh anyway");
        }
    }

    if (s_panelDirty) {
        ESP_LOGI(TAG, "panel dirty — content full refresh (no pre-wipe)");
    }
    int ok = epdDisplayWithWork(while_busy, ctx);
    if (!ok) {
        s_panelDirty = true;
        s_lastDisplayOk = false;
        ESP_LOGW(TAG, "display incomplete — panel marked dirty");
        evtlog_event("EPD", "display incomplete (BUSY timeout)");
    } else {
        s_panelDirty = false;
        s_lastDisplayOk = true;
    }

    if (need_pause) {
        mqtt_release();
        if (!wifi_ble_prov_is_up() && wifi_sta_is_connected()) {
            mqtt_restore_after_temp_stop();
        }
    }
    return ok;
}

static int epd_commit_display(void)
{
    return epd_commit_display_with(NULL, NULL);
}

static void epd_lock(void)
{
    if (s_panelLock) {
        xSemaphoreTake(s_panelLock, portMAX_DELAY);
    }
}

static void epd_unlock(void)
{
    if (s_panelLock) {
        xSemaphoreGive(s_panelLock);
    }
}

/* Native (nx,ny) -> logical landscape (lx,ly), inverse of 90° CCW (left). */
static inline void native_to_logic(int nx, int ny, int *lx, int *ly)
{
    *lx = ny;
    *ly = EPD_NATIVE_W - 1 - nx;
}

static char s_stream_cap_src[LAST_FRAME_SOURCE_MAX];

void app_epd_mark_frame_capture(const char *source)
{
    if (source && source[0]) {
        strlcpy(s_stream_cap_src, source, sizeof(s_stream_cap_src));
    } else {
        s_stream_cap_src[0] = '\0';
    }
}

static bool stream_render_unlocked(unsigned char (*pixel_fn)(int x, int y, void *ctx), void *ctx)
{
    const bool cap = last_frame_capturing();
    /* CS0 = left nx[0..599], CS1 = right nx[600..1199]; each 1600 x 300B. */
    for (int csx = 0; csx < 2; csx++) {
        stream_begin(csx);
        for (int ny = 0; ny < EPD_NATIVE_H; ny++) {
            unsigned char *row = s_chunk;
            int nx_base = csx * EPD_CS_WIDTH_PX;
            for (int b = 0; b < EPD_CS_LINE_BYTES; b++) {
                int nx = nx_base + b * 2;
                int lx0, ly0, lx1, ly1;
                native_to_logic(nx, ny, &lx0, &ly0);
                native_to_logic(nx + 1, ny, &lx1, &ly1);
                unsigned char hi = pixel_fn(lx0, ly0, ctx);
                unsigned char lo = pixel_fn(lx1, ly1, ctx);
                row[b] = (hi & 0x0F) << 4 | (lo & 0x0F);
            }
            writeEpdData(row, EPD_CS_LINE_BYTES);
            if (cap) {
                last_frame_capture_write(row, (size_t)EPD_CS_LINE_BYTES);
            }
            /* Cover sampling is CPU-heavy — yield so IDLE can pet TWDT. */
            if ((ny & 31) == 0) {
                vTaskDelay(1);
            }
        }
        stream_end(csx);
    }
    return epd_commit_display_with(cap ? lf_commit_capture_cb : NULL, NULL) != 0;
}

/* Stream a finished native frame (CS0 half, CS1 half) to the panel in CHUNK_SIZE
 * SPI batches. When commit_src is non-NULL, overlap last_frame_commit_native()
 * with the ~44 s DRF refresh. */
static bool stream_native_frame(const uint8_t *frame, const char *commit_src)
{
    for (int csx = 0; csx < 2; csx++) {
        const uint8_t *half = frame + (size_t)csx * EPD_HALF_BYTES;
        stream_begin(csx);
        for (size_t off = 0; off < EPD_HALF_BYTES; off += CHUNK_SIZE) {
            size_t n = EPD_HALF_BYTES - off;
            if (n > CHUNK_SIZE) {
                n = CHUNK_SIZE;
            }
            memcpy(s_chunk, half + off, n);
            writeEpdData(s_chunk, (unsigned int)n);
        }
        stream_end(csx);
    }
    return epd_commit_display_with(commit_src ? lf_commit_native_cb : NULL,
                                   (void *)commit_src) != 0;
}

void epd_stream_render(unsigned char (*pixel_fn)(int x, int y, void *ctx), void *ctx)
{
    epd_lock();
    bool do_cap = s_stream_cap_src[0] != '\0';
    if (do_cap) {
        if (last_frame_capture_begin(s_stream_cap_src) != 0) {
            do_cap = false;
        }
        s_stream_cap_src[0] = '\0';
    }
    bool ok = stream_render_unlocked(pixel_fn, ctx);
    if (do_cap && !ok) {
        last_frame_capture_abort();
    }
    epd_unlock();
}

static void render_task(void *arg)
{
    /* Queue carries pointers — canvas_t grew with CANVAS_MAX_ITEMS; never
     * copy a full render_msg_t onto this task's stack. */
    render_msg_t *msg = NULL;
    while (xQueueReceive(s_renderQueue, &msg, portMAX_DELAY)) {
        if (!msg) {
            continue;
        }
        s_displayBusy = true;
        switch (msg->kind) {
        case 1: {
            const char *lines[] = { "EPAPER OK", "six color test" };
            if (msg->persist_frame) {
                app_epd_mark_frame_capture("test");
            }
            epd_text_screen(lines, 2, 0x00, 0x11, 4);
            break;
        }
        case 2:
            if (msg->persist_frame) {
                app_epd_mark_frame_capture("canvas");
            }
            canvas_render(&msg->canvas);
            break;
        case 3:
            /* Bare refresh of previous LUT — do not wipe to white first. */
            epd_lock();
            (void)epd_commit_display();
            epd_unlock();
            break;
        case 4:
            if (msg->persist_frame) {
                app_epd_mark_frame_capture("fill");
            }
            epd_fill_refresh(msg->fillColor);
            break;
        case 5:
            if (epd_url_frame(msg->url) != 0) {
                /* The fetch dropped the preview and nothing replaces it:
                 * telemetry would go out without one until the next display. */
                app_epd_preview_restore();
                const char *why = epd_url_last_error();
                if (!why || !why[0]) {
                    why = "unknown error";
                }
                /* E-ink keeps the last paint forever — prefer replaying the
                 * saved frame over a sticky "http init fail" wall of text. */
                if (!s_urlTouchedPanel && app_epd_has_user_content()) {
                    /* Network/decode failed before touching EPD glass: bistable image is
                     * still intact — skip a ~46 s redundant replay of last_frame. */
                    ESP_LOGW(TAG, "url fail (%s) before panel write — keeping current frame", why);
                } else if (panel_replay_last_frame() != 0) {
                    char why_line[48];
                    snprintf(why_line, sizeof(why_line), "Reason: %s", why);
                    const char *err[] = {
                        "Image display failed",
                        why_line,
                        "",
                        "For best results use:",
                        "1. SoftAP web Image upload",
                        "2. Preconvert 6-color raw",
                        "   (960000 bytes 4bpp)",
                        "3. JPEG/PNG under size limit, no WebP",
                    };
                    /* Avoid painting a full error wall for size/timeout/sleep — keep art. */
                    if (strstr(why, "limit") || strstr(why, "timeout") ||
                        strstr(why, "OOM") || strstr(why, "sleep")) {
                        ESP_LOGW(TAG, "url fail (%s) — keep last frame (no error wall)", why);
                    } else {
                        epd_text_screen(err, 8, 0x00, 0x11, 2);
                    }
                } else {
                    ESP_LOGW(TAG, "url fail (%s) — restored last frame", why);
                }
                s_lastDisplayOk = false;
                if (msg->mqtt_ack_cmd[0]) {
                    mqtt_publish_cmd_ack(msg->mqtt_ack_cmd, "error", why);
                }
            } else {
                s_lastDisplayOk = true;
                if (msg->mqtt_ack_cmd[0]) {
                    mqtt_publish_cmd_ack(msg->mqtt_ack_cmd, "ok", "displayed");
                }
            }
            break;
        case 7: {
            /* embedded test frame: stream flash -> panel */
            if (epd_upload_start() == 0) {
                last_frame_capture_begin("testframe");
                for (unsigned long off = 0; off < 960000;) {
                    int n = (960000 - off) > CHUNK_SIZE ? CHUNK_SIZE : (int)(960000 - off);
                    memcpy(s_chunk, FRAME_TEST + off, n);
                    epd_upload_write(s_chunk, n);
                    off += n;
                }
                epd_upload_finish();
            }
            break;
        }
        case 8:
            ESP_LOGI(TAG, "render: default splash");
            splash_show_default();
            break;
        case 10:
            ESP_LOGI(TAG, "render: restore last frame");
            if (panel_replay_last_frame() != 0) {
                ESP_LOGW(TAG, "last frame missing — CamThink splash");
                splash_show_default();
            } else {
                app_epd_note_user_content();
            }
            break;
        case 9:
            if (msg->proxy) {
                epd_proxy_download(msg->proxy);
                /* Hand-off under the lock: a waiter that timed out before
                 * this point set `orphaned` and left the job to us; one that
                 * times out after it sees `done` and frees the job itself. */
                bool orphaned;
                taskENTER_CRITICAL(&s_proxyMux);
                orphaned = msg->proxy->orphaned;
                msg->proxy->done = true;
                taskEXIT_CRITICAL(&s_proxyMux);
                if (orphaned) {
                    epd_proxy_job_free_bufs(msg->proxy);
                    if (msg->proxy_done) {
                        vSemaphoreDelete(msg->proxy_done);
                        msg->proxy_done = NULL;
                    }
                    free(msg->proxy);
                    msg->proxy = NULL;
                    ESP_LOGW(TAG, "proxy fetch orphan cleaned");
                    app_epd_preview_restore();
                } else if (msg->proxy_done) {
                    xSemaphoreGive(msg->proxy_done);
                }
            } else if (msg->proxy_done) {
                xSemaphoreGive(msg->proxy_done);
            }
            break;
        case 6: {
            const char *linePtrs[EPD_TEXT_MAX_LINES] = { 0 };
            for (int i = 0; i < msg->render.count && i < EPD_TEXT_MAX_LINES; i++) {
                linePtrs[i] = msg->render.lines[i];
            }
            epd_boot_screen(msg->bootTitle, linePtrs, msg->render.count);
            break;
        }
        case 11:
            /* No panel work: the URL OTA only borrows this task for its
             * HTTPS stack (see ota_url_run). */
            if (s_acceptJobs) {
                ota_url_run(msg->url);
            } else {
                ota_url_release("sleep pending");
                ota_restore_runtime();
            }
            break;
        default: {
            if (msg->persist_frame) {
                app_epd_mark_frame_capture("text");
            }
            if (msg->render.text[0]) {
                /* Wrap on this deep-stack task — mqtt_cmd must not own wrap buffers. */
                epd_text_paragraph(msg->render.text, msg->render.fg, msg->render.bg,
                                   msg->render.scale);
            } else {
                const char *linePtrs[EPD_TEXT_MAX_LINES] = { 0 };
                for (int i = 0; i < msg->render.count && i < EPD_TEXT_MAX_LINES; i++) {
                    linePtrs[i] = msg->render.lines[i];
                }
                epd_text_screen(linePtrs, msg->render.count, msg->render.fg,
                                msg->render.bg, msg->render.scale);
            }
            break;
        }
        }
        /* MQTT completion ack for clear/render_* (display_url already acked). */
        if (msg->kind != 5 && msg->mqtt_ack_cmd[0]) {
            mqtt_publish_cmd_ack(msg->mqtt_ack_cmd,
                                 s_lastDisplayOk ? "ok" : "error",
                                 s_lastDisplayOk ? "displayed" : "display failed");
        }
        /* Clear any unconsumed capture marker so a failed text/test render
         * cannot leak its source tag into a subsequent non-persistent frame. */
        s_stream_cap_src[0] = '\0';
        render_msg_free(msg);
        msg = NULL;
        s_displayBusy = false;
    }
}

bool app_epd_display_busy(void)
{
    UBaseType_t queued = s_renderQueue ? uxQueueMessagesWaiting(s_renderQueue) : 0;
    return s_displayBusy || queued > 0;
}

void app_epd_preview_restore(void)
{
    /* The frame buffer the preview is rebuilt from is the one renders decode
     * into and uploads capture into, so only under the panel lock — and
     * never for long: the web server's task calls this after a proxyImage. */
    if (!s_panelLock || xSemaphoreTake(s_panelLock, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return;
    }
    last_frame_preview_restore();
    epd_unlock();
}

bool app_epd_last_display_ok(void)
{
    return s_lastDisplayOk;
}

/* Build queue items off the caller's stack — render_msg_t embeds canvas_t
 * (~12KB with 48 items) and must never be a stack local on mqtt_cmd / HTTP
 * paths. Ownership transfers to render_task (pointer queue). */

/* Render job messages are ~19 KB each. They used to come from the heap on
 * every job, and where a message lands decides how much contiguous PSRAM the
 * next URL download gets: allocated while MQTT holds the low end of the free
 * region (right after a display, when MQTT has just restarted), a message
 * sat above it and split the free space in two once MQTT stopped for the
 * download — 835 KB beside 245 KB, too small for a raw frame. Slots reserved
 * once at init never move: one job running plus the two the queue holds. A
 * request that finds no slot falls back to the heap, as before. */
#define RENDER_MSG_SLOTS 3
static render_msg_t *s_msgPool;
static bool s_msgUsed[RENDER_MSG_SLOTS];
static portMUX_TYPE s_msgMux = portMUX_INITIALIZER_UNLOCKED;

/* Free hole kept below the message pool so small long-lived objects land
 * there (see app_epd_init). The pool is never freed, so the hole cannot
 * merge back into the big free region above it. Kept below 25 KB: the event
 * log stages its whole 25–64 KB in one buffer when it compacts, and while
 * such a buffer sat in a larger hole the next small objects went to the big
 * region again. */
#define SMALL_OBJ_NURSERY (20 * 1024)

static render_msg_t *alloc_render_msg(int kind)
{
    render_msg_t *msg = NULL;
    if (s_msgPool) {
        taskENTER_CRITICAL(&s_msgMux);
        for (int i = 0; i < RENDER_MSG_SLOTS; i++) {
            if (!s_msgUsed[i]) {
                s_msgUsed[i] = true;
                msg = &s_msgPool[i];
                break;
            }
        }
        taskEXIT_CRITICAL(&s_msgMux);
        if (msg) {
            memset(msg, 0, sizeof(*msg));
        }
    }
    if (!msg) {
        msg = calloc(1, sizeof(*msg)); /* more jobs in flight than slots */
    }
    if (msg) {
        msg->kind = kind;
    }
    return msg;
}

static void render_msg_free(render_msg_t *msg)
{
    if (!msg) {
        return;
    }
    if (s_msgPool && msg >= s_msgPool && msg < s_msgPool + RENDER_MSG_SLOTS) {
        taskENTER_CRITICAL(&s_msgMux);
        s_msgUsed[msg - s_msgPool] = false;
        taskEXIT_CRITICAL(&s_msgMux);
        return;
    }
    free(msg);
}

/* 0=queued, -1=queue full, -2=sleep pending, -3=internal */
static int queue_render_owned(render_msg_t *msg, TickType_t wait)
{
    if (!msg) {
        return -3;
    }
    if (!s_acceptJobs) {
        ESP_LOGW(TAG, "render rejected — sleep pending");
        render_msg_free(msg);
        return -2;
    }
    if (!s_renderQueue) {
        render_msg_free(msg);
        return -3;
    }
    BaseType_t ok = xQueueSend(s_renderQueue, &msg, wait);
    if (ok != pdTRUE) {
        ESP_LOGW(TAG, "render queue full");
        render_msg_free(msg);
        return -1;
    }
    return 0;
}

/* Drop queued jobs so a fresh uploadFrame is not overwritten by an older
 * MQTT/canvas/text job that arrived while the panel lock was held. */
static void render_queue_drop_pending(const char *reason)
{
    if (!s_renderQueue) {
        return;
    }
    int n = 0;
    render_msg_t *msg = NULL;
    while (xQueueReceive(s_renderQueue, &msg, 0) == pdTRUE) {
        if (!msg) {
            continue;
        }
        /* Cloud already got "queued" — always close with an error completion. */
        const char *why = (reason && reason[0]) ? reason : "superseded";
        if (msg->kind == 5) {
            if (msg->mqtt_ack_cmd[0]) {
                mqtt_publish_cmd_ack(msg->mqtt_ack_cmd, "error", why);
            }
        } else if (msg->kind == 11) {
            /* An OTA that never started: release slot + restore LED/MQTT/sleep. */
            ota_url_release("cancelled before start");
            ota_restore_runtime();
        } else if (msg->mqtt_ack_cmd[0]) {
            mqtt_publish_cmd_ack(msg->mqtt_ack_cmd, "error", why);
        }
        if (msg->kind == 9 && msg->proxy) {
            /* Dropped before the render task ever ran it: play the runner's
             * hand-off here. The waiter reports job->err (a drop is not a
             * 200) and frees the job — unless it already timed out. */
            bool orphaned;
            taskENTER_CRITICAL(&s_proxyMux);
            strlcpy(msg->proxy->err, why, sizeof(msg->proxy->err));
            msg->proxy->done = true;
            orphaned = msg->proxy->orphaned;
            taskEXIT_CRITICAL(&s_proxyMux);
            if (orphaned) {
                epd_proxy_job_free_bufs(msg->proxy);
                free(msg->proxy);
                msg->proxy = NULL;
                if (msg->proxy_done) {
                    vSemaphoreDelete(msg->proxy_done);
                    msg->proxy_done = NULL;
                }
            } else if (msg->proxy_done) {
                xSemaphoreGive(msg->proxy_done);
            }
        } else if (msg->proxy_done) {
            xSemaphoreGive(msg->proxy_done);
        }
        render_msg_free(msg);
        msg = NULL;
        n++;
    }
    if (n > 0) {
        ESP_LOGW(TAG, "dropped %d pending render job(s) (%s)", n,
                 reason ? reason : "superseded");
    }
}

void app_epd_note_user_content(void)
{
    s_userContent = true;
}

void app_epd_note_system_frame(void)
{
    s_userContent = false;
}

bool app_epd_has_user_content(void)
{
    return s_userContent;
}

int app_epd_render_async(const espd_render_t *render, const char *mqtt_ack_cmd)
{
    render_msg_t *msg = alloc_render_msg(0);
    if (!msg || !render) {
        render_msg_free(msg);
        return -1;
    }
    msg->persist_frame = true;
    if (mqtt_ack_cmd && mqtt_ack_cmd[0]) {
        strlcpy(msg->mqtt_ack_cmd, mqtt_ack_cmd, sizeof(msg->mqtt_ack_cmd));
    }
    memset(&msg->render, 0, sizeof(msg->render));
    msg->render.fg = render->fg;
    msg->render.bg = render->bg;
    msg->render.scale = render->scale;
    if (msg->render.scale < 1) {
        msg->render.scale = 1;
    }
    if (msg->render.scale > CANVAS_TEXT_SCALE_MAX) {
        msg->render.scale = CANVAS_TEXT_SCALE_MAX;
    }
    if (render->text[0]) {
        canvas_utf8_strlcpy(msg->render.text, render->text, sizeof(msg->render.text));
    } else {
        if (render->count > EPD_TEXT_MAX_LINES) {
            msg->render.count = EPD_TEXT_MAX_LINES;
        } else {
            msg->render.count = render->count;
        }
        for (int i = 0; i < msg->render.count; i++) {
            canvas_utf8_strlcpy(msg->render.lines[i], render->lines[i],
                                sizeof(msg->render.lines[i]));
        }
    }
    int rc = queue_render_owned(msg, 0);
    if (rc == 0) {
        app_epd_note_user_content();
    }
    return rc;
}

int app_epd_test_pattern_async(void)
{
    render_msg_t *msg = alloc_render_msg(1);
    if (!msg) {
        return -1;
    }
    msg->persist_frame = true;
    int rc = queue_render_owned(msg, 0);
    if (rc == 0) {
        app_epd_note_user_content();
    }
    return rc;
}

int app_epd_canvas_async(const canvas_t *cv, const char *mqtt_ack_cmd)
{
    render_msg_t *msg = alloc_render_msg(2);
    if (!msg) {
        return -1;
    }
    msg->persist_frame = true;
    if (mqtt_ack_cmd && mqtt_ack_cmd[0]) {
        strlcpy(msg->mqtt_ack_cmd, mqtt_ack_cmd, sizeof(msg->mqtt_ack_cmd));
    }
    msg->canvas = *cv; /* deep copy: QR bitmaps ride inside the struct */
    /* Allow a short wait so a finishing splash does not reject the push. */
    int rc = queue_render_owned(msg, pdMS_TO_TICKS(3000));
    if (rc == 0) {
        /* SoftAP setup also uses canvas — caller clears via note_system_frame. */
        app_epd_note_user_content();
    }
    return rc;
}

int app_epd_refresh_async(void)
{
    render_msg_t *msg = alloc_render_msg(3);
    if (!msg) {
        return -1;
    }
    msg->persist_frame = true;
    int rc = queue_render_owned(msg, 0);
    if (rc == 0) {
        app_epd_note_user_content();
    }
    return rc;
}

int app_epd_boot_screen_async(const char *title, const char *const *lines, int count)
{
    render_msg_t *msg = alloc_render_msg(6);
    if (!msg) {
        return -1;
    }
    if (strlen(title) >= sizeof(msg->bootTitle)) {
        render_msg_free(msg);
        return -1;
    }
    strlcpy(msg->bootTitle, title, sizeof(msg->bootTitle));
    if (count > EPD_TEXT_MAX_LINES) {
        count = EPD_TEXT_MAX_LINES;
    }
    for (int i = 0; i < count; i++) {
        strlcpy(msg->render.lines[i], lines[i], sizeof(msg->render.lines[i]));
    }
    msg->render.count = count;
    return queue_render_owned(msg, 0);
}

int app_epd_setup_screen_async(const char *ssid)
{
    /* canvas_t is large — allocate on heap (caller stacks are small). */
    canvas_t *cv = malloc(sizeof(*cv));
    if (!cv) {
        return -1;
    }
    int rc = canvas_fill_setup_screen(cv, ssid);
    if (rc != 0) {
        free(cv);
        return rc;
    }
    /* Queue directly with persist_frame=false — SoftAP QR is not user art. */
    render_msg_t *msg = alloc_render_msg(2);
    if (!msg) {
        free(cv);
        return -1;
    }
    msg->persist_frame = false;
    msg->canvas = *cv;
    free(cv);
    rc = queue_render_owned(msg, pdMS_TO_TICKS(3000));
    if (rc == 0) {
        app_epd_note_system_frame();
    }
    return rc;
}

int app_epd_test_frame_async(void)
{
    render_msg_t *msg = alloc_render_msg(7);
    if (!msg) {
        return -1;
    }
    msg->persist_frame = true;
    int rc = queue_render_owned(msg, 0);
    if (rc == 0) {
        app_epd_note_user_content();
    }
    return rc;
}

void epd_logo_screen(void)
{
    splash_show_default();
    app_epd_note_system_frame();
}

int app_epd_splash_async(void)
{
    render_msg_t *msg = alloc_render_msg(8);
    int rc = queue_render_owned(msg, 0);
    if (rc == 0) {
        app_epd_note_system_frame();
    }
    return rc;
}

int app_epd_last_frame_async(void)
{
    last_frame_meta_t m;
    if (last_frame_get_meta(&m) != 0 || !m.present) {
        return -1;
    }
    render_msg_t *msg = alloc_render_msg(10);
    return queue_render_owned(msg, 0);
}

int app_epd_fill_async(unsigned char color_code, const char *mqtt_ack_cmd)
{
    render_msg_t *msg = alloc_render_msg(4);
    if (!msg) {
        return -1;
    }
    /* Do not persist solid fills (esp. white clear) as lastfrm — boot would
     * restore a blank panel and look like content was wiped. */
    msg->persist_frame = false;
    msg->fillColor = color_code;
    if (mqtt_ack_cmd && mqtt_ack_cmd[0]) {
        strlcpy(msg->mqtt_ack_cmd, mqtt_ack_cmd, sizeof(msg->mqtt_ack_cmd));
    }
    return queue_render_owned(msg, 0);
}

int app_epd_url_async(const char *url, const char *mqtt_ack_cmd)
{
    render_msg_t *msg = alloc_render_msg(5);
    if (!msg) {
        return -1;
    }
    msg->persist_frame = true;
    if (!url || strlen(url) >= sizeof(msg->url)) {
        render_msg_free(msg);
        return -3;
    }
    strlcpy(msg->url, url, sizeof(msg->url));
    if (mqtt_ack_cmd && mqtt_ack_cmd[0]) {
        strlcpy(msg->mqtt_ack_cmd, mqtt_ack_cmd, sizeof(msg->mqtt_ack_cmd));
    }
    int rc = queue_render_owned(msg, 0);
    if (rc == 0) {
        app_epd_note_user_content();
    }
    return rc;
}

int app_epd_ota_async(const char *url)
{
    render_msg_t *msg = alloc_render_msg(11);
    if (!msg || !url || strlen(url) >= sizeof(msg->url)) {
        render_msg_free(msg);
        return -3;
    }
    strlcpy(msg->url, url, sizeof(msg->url));
    return queue_render_owned(msg, 0);
}

void epd_proxy_job_free_bufs(epd_proxy_job_t *job)
{
    if (!job) {
        return;
    }
    free(job->data);
    job->data = NULL;
    for (int i = 0; i < EPD_PROXY_SEGS; i++) {
        free(job->segs[i]);
        job->segs[i] = NULL;
        job->seg_len[i] = 0;
    }
    job->len = 0;
}

int app_epd_proxy_fetch(epd_proxy_job_t *job, int timeout_ms, char *err_out, size_t err_len,
                        bool *job_released)
{
    if (err_out && err_len) {
        err_out[0] = '\0';
    }
    if (job_released) {
        *job_released = false;
    }
    if (!job || !job->url[0]) {
        if (err_out && err_len) {
            strlcpy(err_out, "bad job", err_len);
        }
        return -1;
    }
    job->data = NULL;
    job->len = 0;
    for (int i = 0; i < EPD_PROXY_SEGS; i++) {
        job->segs[i] = NULL;
        job->seg_len[i] = 0;
    }
    job->ctype[0] = '\0';
    job->err[0] = '\0';
    job->orphaned = false;
    job->done = false;

    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    render_msg_t *msg = done ? alloc_render_msg(9) : NULL;
    if (!done || !msg) {
        if (done) {
            vSemaphoreDelete(done);
        }
        render_msg_free(msg);
        if (err_out && err_len) {
            strlcpy(err_out, "OOM", err_len);
        }
        return -1;
    }
    msg->proxy = job;
    msg->proxy_done = done;
    /* Allow splash / prior URL job to finish — panel refresh is 20–40s. */
    if (queue_render_owned(msg, pdMS_TO_TICKS(60000)) != 0) {
        vSemaphoreDelete(done);
        if (err_out && err_len) {
            strlcpy(err_out, "render busy", err_len);
        }
        return -1;
    }
    int wait = (timeout_ms > 0) ? timeout_ms : 90000;
    if (xSemaphoreTake(done, pdMS_TO_TICKS(wait)) != pdTRUE) {
        ESP_LOGE(TAG, "proxy fetch timeout");
        /* From here the caller must not touch *job. Decide ownership under
         * the same lock the runner uses, or a completion racing this timeout
         * leaves the job freed twice / never. */
        bool completed = false;
        taskENTER_CRITICAL(&s_proxyMux);
        if (job->done) {
            completed = true; /* runner is about to give `done`: consume and free */
        } else {
            job->orphaned = true; /* runner frees job + data when it finishes */
        }
        taskEXIT_CRITICAL(&s_proxyMux);
        if (completed) {
            xSemaphoreTake(done, portMAX_DELAY);
            epd_proxy_job_free_bufs(job);
            free(job);
            vSemaphoreDelete(done);
        }
        if (err_out && err_len) {
            strlcpy(err_out, "proxy timeout", err_len);
        }
        if (job_released) {
            *job_released = true;
        }
        return -1;
    }
    if (err_out && err_len) {
        strlcpy(err_out, job->err, err_len);
    }
    vSemaphoreDelete(done);
    return job->err[0] ? -1 : 0;
}

#define PROXY_FETCH_MAX (768 * 1024)
#define PROXY_FETCH_CHUNK 4096

#define BODY_SEGS EPD_PROXY_SEGS
typedef struct {
    uint8_t *p;
    size_t len;
} body_seg_t;

static void body_segs_free(body_seg_t *seg)
{
    for (int i = 0; i < BODY_SEGS; i++) {
        free(seg[i].p);
        seg[i].p = NULL;
        seg[i].len = 0;
    }
}

/* Fill `seg` with up to BODY_SEGS blocks covering `need` bytes. Each piece
 * takes as much as the current largest free block allows (up to what is still
 * needed). Call only after HTTP headers are in — TLS already holds its
 * buffers, so do not hold URL_BODY_RESERVE back from the first piece. */
static size_t body_segs_alloc(body_seg_t *seg, size_t need)
{
    size_t got = 0;
    for (int i = 0; i < BODY_SEGS && got < need; i++) {
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        size_t want = need - got;
        if (want > largest) {
            want = largest;
        }
        if (want == 0) {
            break;
        }
        seg[i].p = heap_caps_malloc(want, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!seg[i].p) {
            break;
        }
        seg[i].len = want;
        got += want;
    }
    return got;
}

/* Byte `off` of the segmented body, and how many bytes are contiguous there. */
static const uint8_t *body_seg_at(const body_seg_t *seg, size_t off, size_t *room)
{
    for (int i = 0; i < BODY_SEGS; i++) {
        if (off < seg[i].len) {
            *room = seg[i].len - off;
            return seg[i].p + off;
        }
        off -= seg[i].len;
    }
    *room = 0;
    return NULL;
}

/**
 * esp_http_client follows redirects only inside esp_http_client_perform();
 * the open → fetch_headers → read sequence used here stopped at the 3xx
 * itself, and CDN, signed and short links all redirect. Follows up to
 * URL_MAX_REDIRECTS hops with IDF's own esp_http_client_set_redirection()
 * (relative or absolute targets, http → https; an https page cannot
 * downgrade to http). Each hop (initial URL and every redirect target) is
 * checked with url_guard_allow_lan before connect. Returns ESP_OK with the final
 * status and Content-Length; ESP_ERR_INVALID_ARG if a hop is blocked;
 * *status is the 3xx itself when it could not be followed, so the caller
 * reports it exactly as it did before.
 */
#define URL_MAX_REDIRECTS 5
static esp_err_t url_open_follow(esp_http_client_handle_t client, int *status, long *clen)
{
    int st = 0;
    long len = -1;
    for (int hop = 0;; hop++) {
        char cur[512];
        char why[40];
        if (esp_http_client_get_url(client, cur, sizeof(cur)) != ESP_OK) {
            cur[0] = '\0';
        }
        if (!url_guard_allow_lan(cur[0] ? cur : NULL, why, sizeof(why))) {
            ESP_LOGE(TAG, "url blocked at hop %d: %s", hop, why);
            return ESP_ERR_INVALID_ARG;
        }
        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            return err;
        }
        len = esp_http_client_fetch_headers(client);
        st = esp_http_client_get_status_code(client);
        const bool redirect =
            st == 301 || st == 302 || st == 303 || st == 307 || st == 308;
        if (!redirect || hop == URL_MAX_REDIRECTS ||
            esp_http_client_set_redirection(client) != ESP_OK) {
            break;
        }
        esp_http_client_close(client);
    }
    *status = st;
    *clen = len;
    return ESP_OK;
}

static void epd_proxy_download(epd_proxy_job_t *job)
{
    if (!job) {
        return;
    }
    ESP_LOGI(TAG, "proxy fetch %.96s%s", job->url, strlen(job->url) > 96 ? "…" : "");
    {
        char why[40];
        if (!url_guard_allow_lan(job->url, why, sizeof(why))) {
            snprintf(job->err, sizeof(job->err), "%s", why);
            return;
        }
    }
    /* Busy before TLS teardown so sleep_prepare cannot wifi_stop mid-prepare. */
    s_netFetchBusy = true;
    if (!s_acceptJobs) {
        s_netFetchBusy = false;
        snprintf(job->err, sizeof(job->err), "sleep pending");
        return;
    }
    url_tls_prepare();
    if (!s_acceptJobs) {
        url_tls_release();
        s_netFetchBusy = false;
        snprintf(job->err, sizeof(job->err), "sleep pending");
        return;
    }
    esp_http_client_config_t cfg = {
        .url = job->url,
        .timeout_ms = 25000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .max_redirection_count = 5,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        snprintf(job->err, sizeof(job->err), "http init fail");
        ESP_LOGE(TAG, "proxy http init fail — free %u int %u largest_int %u",
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        url_tls_release();
        s_netFetchBusy = false;
        return;
    }
    long clen = -1;
    int status = 0;
    esp_err_t open_err = url_open_follow(client, &status, &clen);
    if (open_err == ESP_ERR_INVALID_ARG) {
        snprintf(job->err, sizeof(job->err), "url host blocked");
        esp_http_client_cleanup(client);
        url_tls_release();
        s_netFetchBusy = false;
        return;
    }
    if (open_err != ESP_OK) {
        snprintf(job->err, sizeof(job->err), "http open/TLS fail");
        esp_http_client_cleanup(client);
        url_tls_release();
        s_netFetchBusy = false;
        return;
    }
    if (status > 0 && (status < 200 || status >= 300)) {
        snprintf(job->err, sizeof(job->err), "HTTP status %d", status);
        goto out_close;
    }
    const size_t raw_need = (size_t)EPD_HALF_BYTES * 2;
    if (clen > 0 && clen > (long)PROXY_FETCH_MAX && (size_t)clen != raw_need) {
        snprintf(job->err, sizeof(job->err), "file >768KB limit");
        goto out_close;
    }
    size_t cap = (clen > 0) ? (size_t)clen : raw_need;
    uint8_t *body = NULL;
    body_seg_t seg[BODY_SEGS] = { 0 };
    if (cap != raw_need) {
        body = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!body) {
            body = malloc(cap);
        }
    }
    if (!body) {
        size_t got = body_segs_alloc(seg, cap);
        if (got < cap) {
            body_segs_free(seg);
            snprintf(job->err, sizeof(job->err), "download OOM");
            goto out_close;
        }
    }
    size_t total = 0;
    while (total < cap) {
        if (!s_acceptJobs) {
            free(body);
            body_segs_free(seg);
            snprintf(job->err, sizeof(job->err), "sleep pending");
            goto out_close;
        }
        int want = (int)((cap - total) > PROXY_FETCH_CHUNK ? PROXY_FETCH_CHUNK : (cap - total));
        size_t room = 0;
        uint8_t *dst = body ? (body + total) : (uint8_t *)body_seg_at(seg, total, &room);
        if (!body && (size_t)want > room) {
            want = (int)room;
        }
        int got = esp_http_client_read(client, (char *)dst, want);
        if (got < 0) {
            free(body);
            body_segs_free(seg);
            snprintf(job->err, sizeof(job->err), "http read error");
            goto out_close;
        }
        if (got == 0) {
            break;
        }
        total += (size_t)got;
    }
    /* Unknown Content-Length: a full buffer may be a truncated oversize body
     * — never return that as a successful 200 preview. */
    if (total == cap && clen <= 0) {
        char probe[1];
        int extra = esp_http_client_read(client, probe, 1);
        if (extra > 0) {
            free(body);
            body_segs_free(seg);
            snprintf(job->err, sizeof(job->err), "file >768KB limit");
            goto out_close;
        }
    }
    if (total == 0) {
        free(body);
        body_segs_free(seg);
        snprintf(job->err, sizeof(job->err), "empty download");
        goto out_close;
    }
    size_t seg0_have = total < seg[0].len ? total : seg[0].len;
    img_fmt_t fmt = img_sniff_format(body ? body : seg[0].p, body ? total : seg0_have);
    if ((fmt == IMG_FMT_JPEG || fmt == IMG_FMT_PNG || fmt == IMG_FMT_WEBP) &&
        total > PROXY_FETCH_MAX) {
        free(body);
        body_segs_free(seg);
        snprintf(job->err, sizeof(job->err), "file >768KB limit");
        goto out_close;
    }
    if (fmt == IMG_FMT_JPEG) {
        snprintf(job->ctype, sizeof(job->ctype), "image/jpeg");
    } else if (fmt == IMG_FMT_PNG) {
        snprintf(job->ctype, sizeof(job->ctype), "image/png");
    } else if (fmt == IMG_FMT_WEBP) {
        snprintf(job->ctype, sizeof(job->ctype), "image/webp");
    } else if (fmt == IMG_FMT_RAW4BPP || (total == raw_need && fmt == IMG_FMT_UNKNOWN)) {
        snprintf(job->ctype, sizeof(job->ctype), "image/x-ek410-raw");
    } else {
        free(body);
        body_segs_free(seg);
        snprintf(job->err, sizeof(job->err), "not JPEG/PNG/WebP/raw");
        goto out_close;
    }
    if (body) {
        job->data = body;
    } else {
        size_t rem = total;
        for (int i = 0; i < BODY_SEGS; i++) {
            if (seg[i].p && rem > 0) {
                size_t take = rem < seg[i].len ? rem : seg[i].len;
                job->segs[i] = seg[i].p;
                job->seg_len[i] = take;
                rem -= take;
            } else {
                free(seg[i].p);
            }
        }
    }
    job->len = total;
    ESP_LOGI(TAG, "proxy fetch ok %u %s%s", (unsigned)total, job->ctype,
             body ? "" : " (segmented)");

out_close:
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    url_tls_release();
    s_netFetchBusy = false;
}

/* ---- raw frame upload streaming (http.c drives it chunk by chunk) ---- */

static unsigned long s_uploadCount;
static int s_uploadCsx = -1;

unsigned char *app_epd_dma_buf(void)
{
    return s_chunk;
}

int app_epd_dma_buf_size(void)
{
    return CHUNK_SIZE;
}

/* wait_ms: how long the panel may stay with another user. The panel's own
 * replays (boot paint, restore) wait one job out; a frame pushed over HTTP
 * must not — see display_upload_frame_handle(). */
int epd_upload_start_wait(int wait_ms)
{
    if (!s_acceptJobs) {
        ESP_LOGW(TAG, "upload rejected — sleep pending");
        return -1;
    }
    if (!s_panelLock || xSemaphoreTake(s_panelLock, pdMS_TO_TICKS(wait_ms)) != pdTRUE) {
        ESP_LOGW(TAG, "panel busy, upload rejected");
        return -1;
    }
    if (!s_acceptJobs) {
        xSemaphoreGive(s_panelLock);
        ESP_LOGW(TAG, "upload rejected — sleep pending after wait");
        return -1;
    }
    /* Anything still queued would run after we unlock and paint over this upload. */
    render_queue_drop_pending("upload start");
    s_uploadCount = 0;
    s_uploadCsx = 0;
    stream_begin(0);
    /* Default source; caller may restart capture with another label. */
    last_frame_capture_begin("upload");
    return 0;
}

int epd_upload_start(void)
{
    /* A full refresh holds the panel 20–40 s, and a GC alone ~60 s when it is
     * dirty: the panel's own replays wait one job out. */
    return epd_upload_start_wait(180000);
}

int epd_upload_write(const unsigned char *dmaChunk, int len)
{
    if (s_uploadCsx < 0 || !dmaChunk || len <= 0 || !s_chunk) {
        return -1;
    }
    /* CHUNK_SIZE (8192) does not divide EPD_HALF_BYTES (480000). A single
     * recv can straddle the CS0/CS1 boundary — must split or CS1 never starts
     * and the panel only shows one half.
     *
     * Always copy through s_chunk (MALLOC_CAP_DMA). lastfrm/stream buffers are
     * often non-DMA; after Wi-Fi/NimBLE, spi_master cannot alloc priv TX and
     * the panel gets a dirty/incomplete frame (no Display Done). */
    int off = 0;
    while (off < len) {
        unsigned long half_end = (unsigned long)(s_uploadCsx + 1) * EPD_HALF_BYTES;
        unsigned long room = half_end - s_uploadCount;
        if (room == 0) {
            return -1;
        }
        int n = len - off;
        if ((unsigned long)n > room) {
            n = (int)room;
        }
        if (n > CHUNK_SIZE) {
            n = CHUNK_SIZE;
        }
        if (dmaChunk + off != s_chunk) {
            memmove(s_chunk, dmaChunk + off, (size_t)n);
        }
        writeEpdData(s_chunk, (unsigned int)n);
        if (last_frame_capturing()) {
            last_frame_capture_write(s_chunk, (size_t)n);
        }
        s_uploadCount += n;
        off += n;
        if (s_uploadCsx == 0 && s_uploadCount == EPD_HALF_BYTES) {
            stream_end(0);
            s_uploadCsx = 1;
            stream_begin(1);
        }
    }
    return 0;
}

int epd_upload_finish(void)
{
    if (s_uploadCsx < 0) {
        return -1;
    }
    stream_end(s_uploadCsx);
    s_uploadCsx = -1;
    int rc = 0;
    if (s_uploadCount != EPD_HALF_BYTES * 2) {
        ESP_LOGW(TAG, "upload size mismatch: %lu", (unsigned long)s_uploadCount);
        last_frame_capture_abort();
        s_panelDirty = true;
        rc = -1;
    } else {
        /* Refresh while still holding the panel lock so nothing else can
         * interleave DTM/PON with this frame (avoids dirty corners).
         * Commit lastfrm inside the ~44 s DRF wait instead of adding +5 s after. */
        if (!epd_commit_display_with(last_frame_capturing() ? lf_commit_capture_cb : NULL, NULL)) {
            last_frame_capture_abort();
            rc = -1;
        }
    }
    /* Drop jobs queued during the long upload (MQTT render_text, etc.). */
    render_queue_drop_pending("upload finish");
    epd_unlock();
    if (rc == 0) {
        app_epd_note_user_content();
    }
    return rc;
}

void epd_upload_abort(void)
{
    if (s_uploadCsx >= 0) {
        stream_end(s_uploadCsx);
        s_uploadCsx = -1;
    }
    s_uploadCount = 0;
    s_panelDirty = true;
    last_frame_capture_abort();
    epd_unlock();
}

int app_epd_init(void)
{
    if (!s_panelLock) {
        s_panelLock = xSemaphoreCreateMutex();
    }
    if (!s_chunk) {
        s_chunk = heap_caps_malloc(CHUNK_SIZE, MALLOC_CAP_DMA);
        if (!s_chunk) {
            ESP_LOGE(TAG, "no DMA memory");
            return -1;
        }
    }
    if (!s_renderQueue) {
        s_renderQueue = xQueueCreate(2, sizeof(render_msg_t *));
        /* lwIP, MQTT and cJSON all prefer PSRAM on this unit, for the smallest
         * objects too. Allocated while MQTT holds the low end of the free
         * region — right after a display, when MQTT and the web server have
         * just restarted — a TCP control block or a DNS entry sat above
         * MQTT's buffers and split the free space in two once MQTT stopped
         * for the next download (826 KB beside 230 KB; a raw frame needs
         * 937 KB in one piece). TLSF serves a request from the smallest size
         * class that has a free block: a hole below the pool takes those
         * objects instead of the bottom of the big region above it. The hole
         * is carved first and released once the pool sits above it, so it can
         * never merge upwards. Same free memory, better place. */
        void *nursery = heap_caps_malloc(SMALL_OBJ_NURSERY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        /* Reserved before Wi-Fi, MQTT and the frame buffer exist, so it sits
         * at the bottom of PSRAM for good (see RENDER_MSG_SLOTS). */
        s_msgPool = heap_caps_calloc(RENDER_MSG_SLOTS, sizeof(render_msg_t),
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_msgPool) {
            ESP_LOGW(TAG, "render message pool: no PSRAM — messages from the heap");
        }
        free(nursery);
        /* display_url, SoftAP proxyImage and the URL OTA share this one TLS
         * stack. A second large task starves httpd on C61 internal RAM
         * (ESP_ERR_HTTPD_TASK). */
        xTaskCreate(render_task, "epd_render", RENDER_TASK_STACK, NULL, 4, NULL);
    }

    /* SPI_CTL early so SGM3699 stays on EPD while CS/RST come up. */
    spiCtlSelectEpd(1);

    /* VE071A bring-up: AW9523B panel power, then SPI to the EPD side. */
    if (board_ioext_init() != ESP_OK) {
        ESP_LOGE(TAG, "ioext init failed");
        return -1;
    }
    if (board_ioext_epad_power(true) != ESP_OK) {
        ESP_LOGE(TAG, "EPAD power on failed");
        return -1;
    }

    initialGpioDefault(); /* float bus until VDD / BUSY rise */
    vTaskDelay(pdMS_TO_TICKS(100)); /* EPAD_VDD settle (VE071A epd_7in09_e6) */
    for (int i = 0; i < 5; i++) {
        ESP_LOGI(TAG, "busy sample[%d/5] = %d", i, getGpioLevel(EPD_BUSY));
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    checkBusyHigh();
    initialGpio(); /* CS0/CS1/RST driven high */
    if (initialSpi() != DONE) {
        ESP_LOGE(TAG, "initialSpi failed");
        return -1;
    }
    epdHardwareReset();
    setPinCsAll(GPIO_HIGH);
    initEPD();
    spiCtlSelectEpd(1); /* ensure mux still on EPD after init traffic */
    s_panelDirty = true; /* power cycle — first paint is a full DRF of content */
    s_panelOk = (checkDriverICStatus() == DONE);
    for (int wait_ms = 50; !s_panelOk && wait_ms <= 300; wait_ms += 50) {
        /* The master IC can need a few hundred ms after initEPD(). Two tries
         * 50 ms apart left panelOk false for a whole boot (3 boots: once). */
        vTaskDelay(pdMS_TO_TICKS(wait_ms));
        s_panelOk = (checkDriverICStatus() == DONE);
    }
    if (!s_panelOk) {
        /* Keep streaming attempts (BUSY rose + SPI init), but report unhealthy. */
        ESP_LOGW(TAG, "driver IC status not ready — draws allowed, panel_ok=false");
    } else {
        ESP_LOGI(TAG, "panel ready");
    }
    return 0;
}

bool app_epd_jobs_accepted(void)
{
    return s_acceptJobs;
}

bool app_epd_wait_idle(int timeout_ms)
{
    if (!s_panelLock) {
        return true;
    }
    TickType_t ticks = (timeout_ms < 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    if (xSemaphoreTake(s_panelLock, ticks) != pdTRUE) {
        ESP_LOGW(TAG, "wait idle timeout (%d ms) — panel still busy", timeout_ms);
        return false;
    }
    xSemaphoreGive(s_panelLock);
    return true;
}

bool app_epd_sleep_prepare(int timeout_ms)
{
    if (!s_panelLock) {
        return true;
    }
    /* 1) Stop new work immediately so nothing queues during the wait. */
    s_acceptJobs = false;
    render_queue_drop_pending("sleep prepare");

    /* 2) Wait for URL/proxy download loops (they poll s_acceptJobs) to unwind
     * before wifi_stop — they do not hold s_panelLock during the transfer. */
    {
        const int64_t deadline_us =
            (timeout_ms < 0) ? INT64_MAX
                             : (esp_timer_get_time() + (int64_t)timeout_ms * 1000);
        while (s_netFetchBusy) {
            if (esp_timer_get_time() >= deadline_us) {
                ESP_LOGW(TAG, "sleep prepare: net fetch still busy — resume jobs");
                s_acceptJobs = true;
                s_sleepHoldsLock = false;
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }

    /* 3) Wait for in-flight render/upload to release the panel, then HOLD it
     * so mqtt_stop / wifi_stop / EPAD cut cannot race a new refresh. */
    TickType_t ticks = (timeout_ms < 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    if (xSemaphoreTake(s_panelLock, ticks) != pdTRUE) {
        ESP_LOGW(TAG, "sleep prepare timeout (%d ms) — resume jobs", timeout_ms);
        s_acceptJobs = true;
        s_sleepHoldsLock = false;
        return false;
    }
    /* Drop anything that slipped in before the gate closed. */
    render_queue_drop_pending("sleep prepare held");
    s_sleepHoldsLock = true;
    ESP_LOGI(TAG, "sleep prepare OK — panel lock held, jobs paused");
    return true;
}

void app_epd_sleep_abort(void)
{
    s_acceptJobs = true;
    if (s_sleepHoldsLock && s_panelLock) {
        s_sleepHoldsLock = false;
        xSemaphoreGive(s_panelLock);
        ESP_LOGI(TAG, "sleep abort — panel lock released, jobs resumed");
    } else {
        s_sleepHoldsLock = false;
    }
}

bool app_epd_panel_ok(void)
{
    return s_panelOk;
}

static void stream_begin(unsigned char csx)
{
    if (csx == 0) {
        executeTscCommand();
    }
    setPinCs(csx, GPIO_LOW);
    writeEpdCommand(DTM);
}

static void stream_end(unsigned char csx)
{
    setPinCs(csx, GPIO_HIGH);
}

void epd_fill_refresh(unsigned char color_code)
{
    epd_lock();
    bool do_cap = s_stream_cap_src[0] != '\0';
    if (do_cap) {
        if (last_frame_capture_begin(s_stream_cap_src) != 0) {
            do_cap = false;
        }
        s_stream_cap_src[0] = '\0';
    }
    memset(s_chunk, color_code, CHUNK_SIZE);
    for (int csx = 0; csx < 2; csx++) {
        stream_begin(csx);
        for (unsigned long sent = 0; sent < EPD_HALF_BYTES; sent += CHUNK_SIZE) {
            unsigned long n = EPD_HALF_BYTES - sent;
            if (n > CHUNK_SIZE) {
                n = CHUNK_SIZE;
            }
            writeEpdData(s_chunk, (unsigned int)n);
            if (do_cap) {
                last_frame_capture_write(s_chunk, (size_t)n);
            }
        }
        stream_end(csx);
    }
    if (!epd_commit_display_with(do_cap ? lf_commit_capture_cb : NULL, NULL) && do_cap) {
        last_frame_capture_abort();
    }
    epd_unlock();
}

/* ---- text rendering (virtual framebuffer, evaluated per pixel) ---- */

typedef struct {
    const char *title;             /* big line near the top (optional)  */
    int title_scale, title_top;
    const char *const *lines;      /* body lines                        */
    int line_count;
    unsigned char fg, bg;
    int scale;
    int line_h;                    /* FONT_H * scale + gap              */
    int total_h;
    int top;                       /* first body pixel row (logical y)  */
} text_layout_t;

static unsigned char glyph_bit(char c, int row, int col)
{
    if (c < FONT_FIRST || c > FONT_LAST) {
        c = '?';
    }
    const unsigned char *g = font8x16[c - FONT_FIRST];
    return (g[row] >> (FONT_W - 1 - col)) & 1;
}

static unsigned char centered_glyph_pixel(const char *line, int scale,
                                          unsigned char fg, unsigned char bg,
                                          int x, int y)
{
    int line_px = (int)strlen(line) * FONT_W * scale;
    int x0 = (EPD_PANEL_W - line_px) / 2;
    if (x < x0 || x >= x0 + line_px) {
        return bg;
    }
    int lx = x - x0;
    int ci = lx / (FONT_W * scale);
    int gx = (lx % (FONT_W * scale)) / scale;
    int gy = y / scale;
    if (ci >= (int)strlen(line)) {
        return bg;
    }
    return glyph_bit(line[ci], gy, gx) ? fg : bg;
}

static unsigned char text_pixel(const text_layout_t *tl, int x, int y)
{
    if (tl->title && y >= tl->title_top &&
        y < tl->title_top + FONT_H * tl->title_scale) {
        return centered_glyph_pixel(tl->title, tl->title_scale, tl->fg, tl->bg,
                                    x, y - tl->title_top);
    }
    if (y < tl->top || y >= tl->top + tl->total_h) {
        return tl->bg;
    }
    int ty = y - tl->top;
    int li = ty / tl->line_h;
    int gy = ty % tl->line_h;
    if (li >= tl->line_count || gy >= FONT_H * tl->scale || !tl->lines[li]) {
        return tl->bg;
    }
    return centered_glyph_pixel(tl->lines[li], tl->scale, tl->fg, tl->bg, x, gy);
}

static unsigned char layout_pixel_fn(int x, int y, void *ctx)
{
    return text_pixel((const text_layout_t *)ctx, x, y);
}

static void render_layout_locked(const text_layout_t *tl)
{
    stream_render_unlocked(layout_pixel_fn, (void *)tl);
}

void epd_text_screen(const char *const *lines, int line_count,
                     unsigned char fg_code, unsigned char bg_code, int scale)
{
    /* Route through canvas so UTF-8 CJK (GB2312) works — the old ASCII-only
     * glyph path showed '?' / garbage for remote Chinese render_text. */
    canvas_t *cv = calloc(1, sizeof(*cv));
    if (!cv) {
        ESP_LOGE(TAG, "text screen OOM");
        s_lastDisplayOk = false;
        return;
    }
    if (canvas_fill_text_screen(cv, lines, line_count, fg_code, bg_code, scale) != 0) {
        ESP_LOGE(TAG, "text screen fill failed");
        s_lastDisplayOk = false;
        free(cv);
        return;
    }
    canvas_render(cv);
    free(cv);
}

void epd_text_paragraph(const char *text, unsigned char fg_code,
                        unsigned char bg_code, int scale_req)
{
    if (!text || !text[0]) {
        return;
    }
    char (*lines)[CANVAS_TEXT_MAX] = calloc((size_t)EPD_TEXT_MAX_LINES, CANVAS_TEXT_MAX);
    if (!lines) {
        ESP_LOGE(TAG, "paragraph wrap OOM");
        s_lastDisplayOk = false;
        return;
    }
    int scale = scale_req;
    bool trunc = false;
    int n = canvas_wrap_text_fit(text, scale_req, lines, EPD_TEXT_MAX_LINES,
                                 &scale, &trunc);
    ESP_LOGI(TAG, "paragraph %u bytes -> %d lines scale %d→%d%s",
             (unsigned)strlen(text), n, scale_req, scale, trunc ? " (truncated)" : "");
    const char *ptrs[EPD_TEXT_MAX_LINES] = { 0 };
    for (int i = 0; i < n && i < EPD_TEXT_MAX_LINES; i++) {
        ptrs[i] = lines[i];
    }
    epd_text_screen(ptrs, n, fg_code, bg_code, scale);
    free(lines);
}

void epd_boot_screen(const char *title, const char *const *lines, int line_count)
{
    text_layout_t tl = {
        .title = title, .title_scale = 4, .title_top = 120,
        .lines = lines, .line_count = line_count,
        .fg = BLACK, .bg = WHITE, .scale = 2,
    };
    tl.line_h = FONT_H * 2 + 4;
    tl.total_h = tl.line_h * line_count;
    tl.top = 320;
    if (tl.top + tl.total_h > EPD_PANEL_H - 40) {
        tl.top = EPD_PANEL_H - 40 - tl.total_h;
    }
    epd_lock();
    render_layout_locked(&tl);
    epd_unlock();
}

/* ---- HTTP frame streaming ---- */

typedef struct {
    const uint8_t *codes;
    int sw, sh;
} codes_cover_ctx_t;

static unsigned char codes_cover_pixel(int lx, int ly, void *ctx)
{
    const codes_cover_ctx_t *c = (const codes_cover_ctx_t *)ctx;
    return img_codes_cover_pixel(c->codes, c->sw, c->sh, lx, ly);
}

static int stream_raw_native(body_seg_t *seg, size_t len)
{
    size_t room = 0;
    if (len != (size_t)EPD_HALF_BYTES * 2 || !body_seg_at(seg, len - 1, &room)) {
        return -1; /* the segments do not hold the whole frame */
    }
    const bool cap = last_frame_capturing();
    size_t off = 0;
    for (int csx = 0; csx < 2; csx++) {
        stream_begin(csx);
        for (unsigned long sent = 0; sent < EPD_HALF_BYTES;) {
            size_t n = ((EPD_HALF_BYTES - sent) > CHUNK_SIZE) ? CHUNK_SIZE
                                                              : (EPD_HALF_BYTES - sent);
            /* A chunk may straddle a segment boundary. */
            for (size_t done = 0; done < n;) {
                const uint8_t *src = body_seg_at(seg, off, &room);
                size_t take = (n - done) < room ? (n - done) : room;
                memcpy(s_chunk + done, src, take);
                done += take;
                off += take;
            }
            writeEpdData(s_chunk, (int)n);
            if (cap) {
                last_frame_capture_write(s_chunk, n);
            }
            sent += n;
        }
        stream_end(csx);
    }
    return epd_commit_display() ? 0 : -1;
}

/* Progress is UART/evtlog only — a full E6 refresh per stage costs ~40s and
 * used to make previously-working URLs fail under the job deadline. */
static void url_stage(int show, const char *stage)
{
    if (!stage) {
        return;
    }
    ESP_LOGI(TAG, "url stage%s: %s", show ? "" : " (quiet)", stage);
}

static void url_heap_log(const char *stage)
{
    ESP_LOGI(TAG,
             "url mem[%s] free=%u spiram=%u largest_s=%u int=%u largest_i=%u",
             stage ? stage : "?",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

int epd_url_frame(const char *url)
{
    s_url_err[0] = '\0';
    s_urlTouchedPanel = false;
    if (!s_acceptJobs) {
        url_fail("sleep pending");
        return -1;
    }
    {
        char why[40];
        if (!url_guard_allow_lan(url, why, sizeof(why))) {
            url_fail(why);
            return -1;
        }
    }
    ESP_LOGI(TAG, "url frame start: %.96s%s", url ? url : "",
             (url && strlen(url) > 96) ? "…" : "");
    evtlog_event("EPD", "display_url start %.80s", url ? url : "");
    url_heap_log("start");

    powerAttr_t pwr;
    cfg_get_power_attr(&pwr);
    const int quality = (pwr.imageQuality != IMG_QUALITY_SPEED);
    const img_proc_mode_t proc = quality ? IMG_PROC_QUALITY : IMG_PROC_SPEED;
    ESP_LOGI(TAG, "url image mode=%s", img_quality_str(pwr.imageQuality));

    /* Do not stage before download: raw path needs no progress page, and each
     * stage is a full-panel refresh (tens of seconds). JPEG/PNG stages below. */

    const size_t raw_need = (size_t)EPD_HALF_BYTES * 2;
    const int64_t t0 = esp_timer_get_time();
    const int64_t net_deadline = t0 + (int64_t)IMG_URL_NET_DEADLINE_MS * 1000;
    const int64_t decode_deadline = t0 + (int64_t)IMG_URL_DECODE_DEADLINE_MS * 1000;

    /* Busy before TLS teardown so sleep_prepare cannot wifi_stop mid-prepare. */
    s_netFetchBusy = true;
    if (!s_acceptJobs) {
        s_netFetchBusy = false;
        url_fail("sleep pending");
        return -1;
    }
    url_tls_prepare();
    if (!s_acceptJobs) {
        url_tls_release();
        s_netFetchBusy = false;
        url_fail("sleep pending");
        return -1;
    }
    /* A JPEG or PNG body needs one contiguous PSRAM block, and a large file is
     * already on the wire while the headers are read: what gets buffered on
     * the way splits the free block (an 857 KB JPEG failed next to 1.09 MB
     * free in two pieces). Reserve the block before the transfer starts — MQTT
     * and the frame preview are gone by now, so the free block is as large as
     * it gets — and hand the unused tail back once the size is known. */
    uint8_t *body = NULL;
    body_seg_t seg[BODY_SEGS] = { 0 }; /* raw frames: the body in up to 3 blocks */
    uint8_t *fb = NULL;
    int ret = -1;
    const size_t psram_largest =
        heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t body_cap = (psram_largest > URL_BODY_RESERVE) ? psram_largest - URL_BODY_RESERVE : 0;
    if (body_cap > IMG_URL_MAX_BYTES) {
        body_cap = IMG_URL_MAX_BYTES;
    }
    body = body_cap ? heap_caps_malloc(body_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
    if (!body) {
        url_fail("download OOM");
        url_tls_release();
        s_netFetchBusy = false;
        return -1;
    }
    url_heap_log("body_resvd");
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = IMG_URL_HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .max_redirection_count = 5,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGE(TAG, "url http init fail — free %u int %u largest_int %u",
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        url_fail("http init fail");
        free(body);
        url_tls_release();
        s_netFetchBusy = false;
        return -1;
    }

    long clen = -1;
    int status = 0;
    {
        esp_err_t open_err = url_open_follow(client, &status, &clen);
        if (open_err == ESP_ERR_INVALID_ARG) {
            url_fail("url host blocked");
            goto out;
        }
        if (open_err != ESP_OK) {
            url_fail("http open/TLS fail");
            goto out;
        }
    }
    if (esp_timer_get_time() > net_deadline) {
        url_fail("URL net timeout");
        goto out_close;
    }
    ESP_LOGI(TAG, "url headers status=%d clen=%ld (%.1fs)",
             status, clen,
             (esp_timer_get_time() - t0) / 1e6);
    if (status > 0 && (status < 200 || status >= 300)) {
        char buf[40];
        snprintf(buf, sizeof(buf), "HTTP status %d", status);
        url_fail(buf);
        goto out_close;
    }

    /* Reject oversized BEFORE allocating / buffering — keeps device alive. */
    size_t cap = IMG_URL_MAX_BYTES;
    if (clen > 0) {
        if ((size_t)clen > IMG_URL_MAX_BYTES && (size_t)clen != raw_need) {
            char buf[40];
            snprintf(buf, sizeof(buf), "file >%uKB limit",
                     (unsigned)(IMG_URL_MAX_BYTES / 1024));
            url_fail(buf);
            goto out_close;
        }
        /* Only a raw frame is exactly raw_need bytes: everything else this
         * large is an image, and is rejected before a byte is transferred. */
        if ((size_t)clen > IMG_URL_IMAGE_MAX_BYTES && (size_t)clen != raw_need) {
            char buf[40];
            snprintf(buf, sizeof(buf), "image >%uKB limit",
                     (unsigned)(IMG_URL_IMAGE_MAX_BYTES / 1024));
            url_fail(buf);
            goto out_close;
        }
        if ((size_t)clen == raw_need) {
            cap = raw_need;
        } else {
            cap = (size_t)clen;
        }
    }

    if (clen > 0 && (size_t)clen == raw_need) {
        /* Raw frame: give the reservation back and fill free blocks. */
        free(body);
        body = NULL;
        size_t got = body_segs_alloc(seg, cap);
        if (got < cap) {
            char buf[48];
            snprintf(buf, sizeof(buf), "need %uKB, got %uKB in pieces",
                     (unsigned)(cap / 1024), (unsigned)(got / 1024));
            url_fail(buf);
            goto out_close;
        }
        url_heap_log("body_segs");
    } else if (cap > body_cap) {
        if (clen <= 0) {
            cap = body_cap; /* unknown length: read what was reserved */
            url_heap_log("body_alloc");
        } else {
            /* Known size the reserved block cannot hold (often a poll left a
             * TCP control block that split PSRAM). Free the reservation and
             * take up to BODY_SEGS pieces — JPEG/PNG decode from them in order. */
            free(body);
            body = NULL;
            size_t got = body_segs_alloc(seg, cap);
            if (got < cap) {
                char buf[48];
                snprintf(buf, sizeof(buf), "need %uKB, got %uKB in pieces",
                         (unsigned)(cap / 1024), (unsigned)(got / 1024));
                url_fail(buf);
                goto out_close;
            }
            url_heap_log("body_segs");
        }
    } else {
        /* Keep only what this file needs: a small image hands everything above
         * it back before the body arrives, so TLS and the network keep their
         * PSRAM. A shrink never moves the block; if it fails it just stays. */
        {
            uint8_t *fit = heap_caps_realloc(body, cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (fit) {
                body = fit;
            }
        }
        url_heap_log("body_alloc");
    }

    size_t total = 0;
    size_t last_log = 0;
    while (total < cap) {
        if (!s_acceptJobs) {
            url_fail("sleep pending");
            goto out_close;
        }
        if (esp_timer_get_time() > net_deadline) {
            url_fail("URL net timeout");
            goto out_close;
        }
        int want = (int)((cap - total) > CHUNK_SIZE ? CHUNK_SIZE : (cap - total));
        size_t room = 0;
        uint8_t *dst = body ? body + total : (uint8_t *)body_seg_at(seg, total, &room);
        if (!body && (size_t)want > room) {
            want = (int)room; /* never read across a segment boundary */
        }
        int got = esp_http_client_read(client, (char *)dst, want);
        if (got < 0) {
            url_fail("http read error");
            goto out_close;
        }
        if (got == 0) {
            break;
        }
        total += (size_t)got;
        if (total - last_log >= (128 * 1024) || total == cap) {
            ESP_LOGI(TAG, "url download %u/%u (%.1fs)",
                     (unsigned)total, (unsigned)cap,
                     (esp_timer_get_time() - t0) / 1e6);
            last_log = total;
        }
    }
    /* Chunked / missing Content-Length: filled the cap and still more data → reject. */
    if (total == cap && (size_t)clen != raw_need) {
        char probe[1];
        int extra = esp_http_client_read(client, probe, 1);
        if (extra > 0) {
            char buf[40];
            snprintf(buf, sizeof(buf), "file >%uKB limit",
                     (unsigned)(IMG_URL_MAX_BYTES / 1024));
            url_fail(buf);
            goto out_close;
        }
    }
    ESP_LOGI(TAG, "downloaded %u bytes (clen=%ld)", (unsigned)total, clen);
    if (body && clen <= 0 && total < cap) {
        /* No Content-Length (chunked, HTTP/1.0): the whole reservation was
         * kept during the transfer. Hand back what the file did not need
         * before the decode — a 98 KB JPEG inside a 1280 KB block left a
         * 48 KB RGB budget, and the picture came out at 67x50 instead of
         * 400x300. A shrink never moves the block; if it fails it just stays. */
        uint8_t *fit = heap_caps_realloc(body, total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (fit) {
            body = fit;
        }
    }
    url_heap_log("downloaded");
    if (total == 0) {
        url_fail("empty download");
        goto out_close;
    }
    if (!s_acceptJobs) {
        url_fail("sleep pending");
        goto out_close;
    }
    if (esp_timer_get_time() > decode_deadline) {
        url_fail("URL decode timeout");
        goto out_close;
    }

    /* Drop TLS/HTTP buffers before decode+dither — they eat hundreds of KB
     * of PSRAM and were the main cause of dither OOM on 2MB C61. */
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    client = NULL;
    url_heap_log("tls_freed");

    /* When body is NULL the bytes live in seg[]; sniff only the bytes actually
     * received — total can be smaller or larger than seg[0].len. */
    size_t seg0_have = total < seg[0].len ? total : seg[0].len;
    img_fmt_t fmt = img_sniff_format(body ? body : seg[0].p,
                                     body ? total : seg0_have);
    if ((fmt == IMG_FMT_JPEG || fmt == IMG_FMT_PNG) && total > IMG_URL_IMAGE_MAX_BYTES) {
        /* No Content-Length, or an image that happens to be the raw frame
         * size: the limit also applies once the bytes are in. */
        char buf[40];
        snprintf(buf, sizeof(buf), "image >%uKB limit",
                 (unsigned)(IMG_URL_IMAGE_MAX_BYTES / 1024));
        url_fail(buf);
        goto out;
    }
    if (fmt == IMG_FMT_RAW4BPP || (total == raw_need && fmt != IMG_FMT_JPEG && fmt != IMG_FMT_PNG)) {
        if (!s_acceptJobs) {
            url_fail("sleep pending");
            goto out;
        }
        body_seg_t one = { body, total }; /* a raw frame that came in one block */
        epd_lock();
        last_frame_capture_begin("url");
        s_urlTouchedPanel = true;
        ret = stream_raw_native(body ? &one : seg, total);
        /* The panel and the capture buffer hold the frame now. Release the
         * body before the commit: the commit rebuilds the telemetry preview
         * (121 KB), and next to a 960 KB body there was no room for it —
         * every URL raw frame left telemetry without a preview. */
        free(body);
        body = NULL;
        body_segs_free(seg);
        if (ret == 0) {
            last_frame_capture_commit();
            ESP_LOGI(TAG, "raw 4bpp frame OK");
        } else {
            last_frame_capture_abort();
            url_fail("raw stream fail");
        }
        epd_unlock();
    } else if (fmt == IMG_FMT_JPEG || fmt == IMG_FMT_PNG) {
        if (esp_timer_get_time() > decode_deadline) {
            url_fail("URL decode timeout");
            goto out;
        }
        /* Prefer SPEED automatically when body is large — QUALITY decode+dither
         * can starve RAM and look like a hang on 2MB PSRAM. */
        img_proc_mode_t use_proc = proc;
        if (total > IMG_URL_FORCE_SPEED_BYTES && use_proc == IMG_PROC_QUALITY) {
            ESP_LOGW(TAG, "large body %u — force SPEED decode", (unsigned)total);
            use_proc = IMG_PROC_SPEED;
        }
        url_stage(use_proc == IMG_PROC_QUALITY, "Decoding...");
        url_heap_log("pre_decode");
        uint8_t *rgb = NULL;
        int rw = 0, rh = 0;
        int dec_ok;
        if (body) {
            dec_ok = img_decode_to_rgb(body, total, &rgb, &rw, &rh, use_proc);
        } else {
            const uint8_t *parts[BODY_SEGS];
            size_t plens[BODY_SEGS];
            int nparts = 0;
            for (int i = 0; i < BODY_SEGS; i++) {
                if (!seg[i].p || seg[i].len == 0) {
                    break;
                }
                parts[nparts] = seg[i].p;
                plens[nparts] = seg[i].len;
                nparts++;
            }
            dec_ok = img_decode_to_rgb_parts(parts, plens, nparts, total, &rgb, &rw, &rh,
                                             use_proc);
        }
        if (dec_ok != 0) {
            /* a format the chip cannot decode says so; anything else is a
             * failure of this picture */
            const char *why = img_decode_last_error();
            url_fail(why[0] ? why : (fmt == IMG_FMT_JPEG ? "JPEG decode fail"
                                                         : "PNG decode fail"));
        } else {
            free(body);
            body = NULL;
            body_segs_free(seg);
            url_heap_log("post_decode");
            if (esp_timer_get_time() > decode_deadline) {
                free(rgb);
                url_fail("URL decode timeout");
                goto out;
            }
            if (!s_acceptJobs) {
                free(rgb);
                url_fail("sleep pending");
                goto out;
            }
            url_stage(use_proc == IMG_PROC_QUALITY, "Dithering...");
            /* Preferred: smooth upscale + a dither at (nearly) panel resolution,
             * written straight into the capture buffer and streamed as it lies.
             * The cover sampling of the fallback below cost ~20 s a picture
             * and made every dither dot a 4×4 block on the panel. */
            epd_lock();
            uint8_t *fb = last_frame_buffer();
            bool shown = false;
            if (!fb) {
                ESP_LOGW(TAG, "no capture buffer — cover path");
            } else if (img_render_native_o(rgb, rw, rh, img_decode_last_orientation(),
                                          use_proc, fb) == 0) {
                rgb = NULL; /* consumed */
                url_heap_log("pre_stream");
                ESP_LOGI(TAG, "decode OK — native frame");
                if (!s_acceptJobs) {
                    url_fail("sleep pending");
                } else {
                    s_urlTouchedPanel = true;
                    if (stream_native_frame(fb, "url")) {
                        shown = true;
                    } else {
                        url_fail("display incomplete");
                    }
                }
            }
            epd_unlock();
            if (shown) {
                ret = 0;
                url_heap_log("done");
                ESP_LOGI(TAG, "decoded image frame OK (%s)", fmt == IMG_FMT_JPEG ? "JPEG" : "PNG");
            } else if (rgb) {
                /* Fallback (no capture buffer / no working memory): FS at the
                 * decoded resolution, then nearest cover into the panel. */
                uint8_t *codes = NULL;
                int cw = 0, ch = 0;
                /* img_rgb_dither_codes consumes rgb: `codes` may be realloc(rgb)
                 * in place (SPEED). Never free rgb after this call — only codes. */
                int drc = img_rgb_dither_codes(rgb, rw, rh, &codes, &cw, &ch, use_proc);
                rgb = NULL;
                if (drc != 0) {
                    url_fail("dither OOM/fail");
                } else {
                    codes_cover_ctx_t cctx = {.codes = codes, .sw = cw, .sh = ch};
                    url_heap_log("pre_stream");
                    ESP_LOGI(TAG, "decode OK — stream cover %dx%d", cw, ch);
                    if (!s_acceptJobs) {
                        free(codes);
                        url_fail("sleep pending");
                        goto out;
                    }
                    epd_lock();
                    last_frame_capture_begin("url");
                    s_urlTouchedPanel = true;
                    if (stream_render_unlocked(codes_cover_pixel, &cctx)) {
                        ret = 0;
                        url_heap_log("done");
                        ESP_LOGI(TAG, "decoded image frame OK (%s)",
                                 fmt == IMG_FMT_JPEG ? "JPEG" : "PNG");
                    } else {
                        last_frame_capture_abort();
                        url_fail("display incomplete");
                    }
                    epd_unlock();
                    free(codes);
                }
            }
        }
    } else if (fmt == IMG_FMT_WEBP) {
        url_fail("WebP: convert on cloud");
    } else {
        url_fail("not JPEG/PNG/raw");
    }

    goto out;

out_close:
    if (client) {
        esp_http_client_close(client);
    }
out:
    if (client) {
        esp_http_client_cleanup(client);
    }
    free(body);
    body_segs_free(seg);
    img_fb_release(fb);
    url_tls_release();
    s_netFetchBusy = false;
    return ret;
}

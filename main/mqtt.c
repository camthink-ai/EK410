/**
 * @file mqtt.c
 * @brief MQTT / MQTTS client — NeoMind device protocol.
 *
 * Transport comes from NVS (mqtt | mqtts), not from port number.
 * NeoMind standard topics (device_type = ek410_Eink):
 *   publish  device/ek410_Eink/{deviceId}/uplink
 *   sub      device/ek410_Eink/{deviceId}/downlink
 * Uplink JSON is flat: type=telemetry|status|cmd_ack; downlink uses cmd=.
 * LWT also goes to the uplink topic (type=status, retain).
 *
 * Keepalive 30s + lean heartbeat every 30s (~1 KB). Full frame preview
 * (~160 KB base64) is attached at most once after a panel frame change —
 * every-beat preview stalled MQTT/Wi-Fi/httpd on slow links (see serial
 * Writing didn't complete / bcn_timeout).
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_heap_caps.h"
#include "esp_crt_bundle.h"
#include "mqtt_client.h"
#include "cJSON.h"

#include "mqtt.h"
#include "mqtt_ack_q.h"
#include "json_guard.h"
#include "ota.h"
#include "config.h"
#include "wifi.h"
#include "http.h"
#include "app_epd.h"
#include "evtlog.h"
#include "canvas.h"
#include "battery.h"
#include "sleep.h"
#include "last_frame.h"

#define TAG "-->MQTT"
/* Must match NeoMind-DeviceTypes/types/ek410_Eink.json */
#define NM_DEVICE_TYPE "ek410_Eink"
/* Reassembly cap for fragmented downlink (HTTP canvas stays on HTTP). */
#define CMD_BUF_SIZE 8192
#define CMD_QUEUE_LEN 4
/* ESP32-C61 internal RAM is tight once Wi-Fi is up — 16KB MQTT buffers OOM+panic. */
#define MQTT_RX_BUF 4096
/* Telemetry JSON with preview stays ≤200KB; out buffer with margin. */
#define MQTT_TX_BUF (220 * 1024)
#define MQTT_KEEPALIVE_S 30
#define TELEMETRY_PERIOD_US (30ULL * 1000000ULL)

typedef struct {
    void *client;
    bool isConnected;
    bool started;
    SemaphoreHandle_t mutex;
    QueueHandle_t cmdQueue;
    char topicUp[96];
    char topicDown[96];
    /* reassembled downlink chunks */
    char *rxBuf;
    int rxLen;
    int rxTotal;
} mdMqtt_t;

static mdMqtt_t g_MQ = {0};
static esp_timer_handle_t s_telemetryTimer;
static esp_timer_handle_t s_startRetryTimer;
static esp_timer_handle_t s_reconnTimer;
static esp_timer_handle_t s_linkWatchTimer;
static int64_t s_nextAttemptUs;
static char s_lwtMsg[192];
/* Last broker/TLS failure for testMqtt — avoid generic "timeout" when CONNACK refused. */
static char s_lastFail[96];
static volatile bool s_connectRefused;
/* After a successful panel save: next telemetry may include frame_preview_b64. */
static volatile bool s_previewDue;
/* Telemetry publish runs on its own task — never block esp_timer. */
static volatile bool s_telemBusy;
static volatile bool s_stopping;
static mqtt_ack_q_t s_ackQ;
static portMUX_TYPE s_ackQMux = portMUX_INITIALIZER_UNLOCKED;

/* mqtt_stop() re-arms a 3 s start-retry on STA. URL image TLS and OTA stop
 * the client precisely to free internal RAM for a second TLS session, so
 * they hold the restart off until they release. */
static uint8_t s_holdCount;
static portMUX_TYPE s_holdMux = portMUX_INITIALIZER_UNLOCKED;

void mqtt_hold(void)
{
    portENTER_CRITICAL(&s_holdMux);
    s_holdCount++;
    portEXIT_CRITICAL(&s_holdMux);
}

void mqtt_release(void)
{
    portENTER_CRITICAL(&s_holdMux);
    if (s_holdCount) {
        s_holdCount--;
    }
    portEXIT_CRITICAL(&s_holdMux);
}

static bool mqtt_restart_blocked(void)
{
    portENTER_CRITICAL(&s_holdMux);
    bool held = s_holdCount > 0;
    portEXIT_CRITICAL(&s_holdMux);
    return held || ota_busy();
}

/* A dead broker retries every 5 s and every error used to cost an evtlog line
 * (a sector-0 erase per 8 events ≈ 2000/day). Log a changed failure at once,
 * an unchanged one at most every 5 min. */
static int32_t s_lastErrType = -1;
static int32_t s_lastErrTls = -1;
static int64_t s_lastErrLogUs;

/* "disconnected" was written on every attempt whose error was throttled —
 * again one line per 5 s, and the 48 KB log held nothing else after an hour. */
#define MQTT_DOWN_LOG_EVERY_US (5 * 60 * 1000000LL)
static int64_t s_lastDiscLogUs = -MQTT_DOWN_LOG_EVERY_US - 1;
static uint32_t s_discAttempts; /* since the broker was last reached */

static bool mqtt_down_should_log(void)
{
    int64_t now = esp_timer_get_time();
    if (s_discAttempts == 1 || now - s_lastDiscLogUs > MQTT_DOWN_LOG_EVERY_US) {
        s_lastDiscLogUs = now;
        return true;
    }
    return false;
}

static bool mqtt_err_should_log(int32_t type, int32_t tls)
{
    int64_t now = esp_timer_get_time();
    if (type != s_lastErrType || tls != s_lastErrTls ||
        now - s_lastErrLogUs > 300000000LL) {
        s_lastErrType = type;
        s_lastErrTls = tls;
        s_lastErrLogUs = now;
        return true;
    }
    return false;
}

static void mqtt_clear_fail(void)
{
    s_lastFail[0] = '\0';
    s_connectRefused = false;
}

static void mqtt_set_fail(const char *msg)
{
    if (!msg) {
        return;
    }
    strlcpy(s_lastFail, msg, sizeof(s_lastFail));
}

/* After subscribe/ACL failure, do not arm the 3 s reconnect loop until the
 * broker config is saved again (mqtt_forget_error). */
static bool s_subRefused;
static uint32_t s_heapDeferCount;
static uint32_t s_pauseDeferCount;

void mqtt_forget_error(void)
{
    /* Called when a new broker config is saved: the previous attempt's
     * failure is no longer a verdict on anything. */
    s_subRefused = false;
    s_heapDeferCount = 0;
    s_pauseDeferCount = 0;
    s_nextAttemptUs = 0;
    s_discAttempts = 0;
    mqtt_clear_fail();
    portENTER_CRITICAL(&s_ackQMux);
    mqtt_ack_q_clear(&s_ackQ);
    portEXIT_CRITICAL(&s_ackQMux);
}
#define MQTT_START_MIN_HEAP 48000
/* Task stacks must live in internal RAM on ESP32-C61 (PSRAM stacks break create). */
/* TCP client task stack. 2304 overflowed after CONNECTED (Stack protection
 * fault); 3072 left only ~170 bytes there, and a downlink command (ping →
 * preview telemetry publish) nests deeper still. SoftAP may defer start
 * until heap frees. */
#define MQTT_TASK_STACK_TCP 4096
#define MQTT_TASK_STACK_TLS 8192
#define MQTT_TASK_STACK_SLACK 256

static int64_t now_s(void)
{
    return esp_timer_get_time() / 1000000LL;
}

static void rebuild_topics(const char *device_id)
{
    const char *id = (device_id && device_id[0]) ? device_id : "unknown";
    snprintf(g_MQ.topicUp, sizeof(g_MQ.topicUp),
             "device/%s/%s/uplink", NM_DEVICE_TYPE, id);
    snprintf(g_MQ.topicDown, sizeof(g_MQ.topicDown),
             "device/%s/%s/downlink", NM_DEVICE_TYPE, id);
}

static int mqtt_task_stack_for(int transport)
{
    return (transport == MQTT_TRANSPORT_TLS) ? MQTT_TASK_STACK_TLS : MQTT_TASK_STACK_TCP;
}

static size_t mqtt_internal_need(int stack_bytes)
{
    /* Stack alone is not enough: after client_start, DNS/lwIP/phy need more
     * contiguous internal RAM. ~4KB historically aborted; ~8.7KB with httpd
     * up used to defer forever under a 10KB floor. 8KB is the practical floor. */
    size_t need = (size_t)stack_bytes + (size_t)MQTT_TASK_STACK_SLACK;
    if (need < 8192) {
        need = 8192;
    }
    return need;
}

static bool internal_heap_ready_for(int stack_bytes)
{
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    return largest >= mqtt_internal_need(stack_bytes);
}

/* Pause idle httpd to coalesce internal RAM before MQTT bring-up unless
 * enough contiguous headroom already exists to absorb mqtt_task + structs
 * and still leave >= 10 KB contiguous afterwards. */
static bool internal_heap_needs_coalesce(int stack_bytes)
{
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t want = (size_t)stack_bytes + 10240;
    if (want < mqtt_internal_need(stack_bytes)) {
        want = mqtt_internal_need(stack_bytes);
    }
    return largest < want;
}

static void build_broker_uri(char *uri, size_t uri_len, const mqttAttr_t *mqtt)
{
    int port = mqtt->port > 0 ? mqtt->port : mqtt_default_port(mqtt->transport);
    snprintf(uri, uri_len, "%s://%s:%d", mqtt_transport_str(mqtt->transport), mqtt->host, port);
}

/* Caller must hold g_MQ.mutex (or know client lifetime is stable). */
static bool publish_raw_unlocked(const char *topic, const char *json, int qos, int retain)
{
    if (!g_MQ.client || !topic || !json) {
        return false;
    }
    int len = (int)strlen(json);
    if (len > 16 * 1024) {
        /* 160 KB of preview: the ACKs must come at once, not one beacon each. */
        wifi_radio_awake_kick();
    }
    int msg_id = esp_mqtt_client_publish(g_MQ.client, topic, json, len, qos, retain);
    if (msg_id < 0) {
        ESP_LOGE(TAG, "publish fail topic=%s len=%d qos=%d", topic, len, qos);
        return false;
    }
    ESP_LOGI(TAG, "publish ok id=%d topic=%s len=%d", msg_id, topic, len);
    return true;
}

static bool publish_up_unlocked(const char *json, int retain)
{
    if (g_MQ.topicUp[0] == '\0' || !json) {
        return false;
    }
    mqttAttr_t mqtt;
    cfg_get_mqtt_attr(&mqtt);
    int qos = (mqtt.qos >= 0 && mqtt.qos <= 2) ? mqtt.qos : 1;
    /* Large telemetry (preview) — QoS0 avoids outbox doubling / publish fail. */
    int len = (int)strlen(json);
    if (len > 16 * 1024) {
        qos = 0;
    }
    return publish_raw_unlocked(g_MQ.topicUp, json, qos, retain);
}

/** Publish uplink under mutex so mqtt_stop cannot destroy the client mid-send.
 * Returns false if mutex busy or esp_mqtt_client_publish failed. */
static bool publish_up(const char *json, int retain)
{
    if (!g_MQ.mutex) {
        ESP_LOGW(TAG, "publish_up: no mutex — drop");
        return false;
    }
    /* cmd_ack / status need a longer wait than telemetry — stop contends here. */
    if (xSemaphoreTake(g_MQ.mutex, pdMS_TO_TICKS(800)) != pdTRUE) {
        ESP_LOGW(TAG, "publish_up: mutex busy — retry");
        if (xSemaphoreTake(g_MQ.mutex, pdMS_TO_TICKS(1200)) != pdTRUE) {
            ESP_LOGE(TAG, "publish_up: mutex busy — drop (%u bytes)",
                     json ? (unsigned)strlen(json) : 0);
            evtlog_event("MQTT", "publish drop (mutex busy)");
            return false;
        }
    }
    bool ok = publish_up_unlocked(json, retain);
    xSemaphoreGive(g_MQ.mutex);
    return ok;
}

static void publish_status(const char *state, int retain)
{
    if (g_MQ.topicUp[0] == '\0') {
        return;
    }
    /* Called from MQTT_EVENT_CONNECTED on the small mqtt_task stack: take the
     * two fields without building a devInfo_t + mqttAttr_t (380 bytes). */
    char deviceId[sizeof(((devInfo_t *)0)->deviceId)];
    char clientId[sizeof(((mqttAttr_t *)0)->clientId)];
    cfg_device_id(deviceId, sizeof(deviceId));
    cfg_mqtt_client_id(clientId, sizeof(clientId));
    /* cJSON escapes quotes (panel/devName/detail) — snprintf broke on 7.09". */
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return;
    }
    cJSON_AddStringToObject(root, "type", "status");
    cJSON_AddStringToObject(root, "state", state ? state : "offline");
    cJSON_AddStringToObject(root, "clientId", clientId);
    cJSON_AddStringToObject(root, "deviceId", deviceId);
    cJSON_AddNumberToObject(root, "ts", (double)now_s());
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json) {
        publish_up(json, retain);
        free(json);
    }
}

void mqtt_note_frame_changed(void)
{
    s_previewDue = true;
}

bool mqtt_preview_due_take(void)
{
    bool due = s_previewDue;
    s_previewDue = false;
    return due;
}

bool mqtt_publish_telemetry(void)
{
    if (!g_MQ.client || !g_MQ.isConnected) {
        return false;
    }
    /* A downlink "ping" reaches this from mqtt_task: no devInfo_t / mqttAttr_t
     * locals on that stack — take the published fields on their own. */
    char devName[sizeof(((devInfo_t *)0)->devName)];
    char deviceId[sizeof(((devInfo_t *)0)->deviceId)];
    char clientId[sizeof(((mqttAttr_t *)0)->clientId)];
    wifi_ap_record_t ap;
    int rssi = 0;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        rssi = ap.rssi;
    }
    cfg_dev_name(devName, sizeof(devName));
    cfg_device_id(deviceId, sizeof(deviceId));
    cfg_mqtt_client_id(clientId, sizeof(clientId));

    int bat_mv = battery_read_mv();
    int bat = (bat_mv >= 0) ? battery_soc_from_mv(bat_mv) : -1;
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return false;
    }
    char ip[48] = "";
    wifi_get_ip_str(ip, sizeof(ip));

    last_frame_meta_t frame = {0};
    (void)last_frame_get_meta(&frame);

    cJSON_AddStringToObject(root, "type", "telemetry");
    cJSON_AddStringToObject(root, "devName", devName);
    cJSON_AddStringToObject(root, "deviceId", deviceId);
    {
        factoryInfo_t fact;
        cfg_get_factory_info(&fact);
        if (fact.sn[0]) {
            cJSON_AddStringToObject(root, "sn", fact.sn);
        }
        if (fact.pn[0]) {
            cJSON_AddStringToObject(root, "pn", fact.pn);
        }
        if (fact.hwVer[0]) {
            cJSON_AddStringToObject(root, "hwVer", fact.hwVer);
        }
        if (fact.hwModel[0]) {
            cJSON_AddStringToObject(root, "hwModel", fact.hwModel);
        }
    }
    cJSON_AddStringToObject(root, "clientId", clientId);
    cJSON_AddStringToObject(root, "ip", ip);
    cJSON_AddNumberToObject(root, "rssi_dbm", rssi);
    cJSON_AddNumberToObject(root, "heap_free", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "uptime_s", (double)now_s());
    cJSON_AddStringToObject(root, "fwVersion", cfg_fw_version());
    cJSON_AddStringToObject(root, "panel", cfg_panel_name());
    if (bat >= 0 && bat_mv >= 0) {
        cJSON_AddNumberToObject(root, "battery_percent", bat);
        cJSON_AddNumberToObject(root, "battery_mv", bat_mv);
    }
    /* Last panel frame meta in cJSON; preview b64 appended manually — cJSON
     * Print would duplicate ~230KB and OOM on C61. Base64 needs no escaping. */
    cJSON_AddBoolToObject(root, "frame_present", frame.present);
    char *prev = NULL;
    if (frame.present) {
        cJSON_AddNumberToObject(root, "frame_seq", (double)frame.seq);
        cJSON_AddNumberToObject(root, "frame_crc32", (double)frame.crc32);
        cJSON_AddNumberToObject(root, "frame_saved_us", (double)frame.saved_us);
        cJSON_AddStringToObject(root, "frame_source",
                                frame.source[0] ? frame.source : "");
        cJSON_AddNumberToObject(root, "frame_bytes", (double)LAST_FRAME_BYTES);
        /* SoftAP: never attach preview. STA: only when a new frame is due and
         * no 960 KB HTTP bulk transfer (uploadFrame / lastFrame) is active —
         * a 160 KB telemetry publish colliding with 960 KB HTTP TX over 6
         * dynamic Wi-Fi TX buffers stalls both TCP streams. Deferring keeps
         * s_previewDue = true for the next telemetry tick. */
        const bool want_preview = s_previewDue && !wifi_softap_is_up() && !http_bulk_busy();
        if (want_preview) {
            last_frame_preview_snap_t snap = { 0 };
            (void)last_frame_preview_snapshot(&snap);
            prev = snap.b64;
            if (prev && prev[0]) {
                cJSON_AddStringToObject(root, "frame_preview_mime", "image/bmp");
                cJSON_AddNumberToObject(root, "frame_preview_w", snap.w);
                cJSON_AddNumberToObject(root, "frame_preview_h", snap.h);
            } else {
                free(prev);
                prev = NULL;
            }
        }
    }
    cJSON_AddNumberToObject(root, "hb", 1);
    /* online tracks Wi-Fi + MQTT — do not claim cloud-ready when STA is down. */
    cJSON_AddBoolToObject(root, "online", wifi_sta_is_connected());
    cJSON_AddBoolToObject(root, "httpServerUp", http_server_is_up());
    cJSON_AddBoolToObject(root, "lanHttpEnabled", cfg_lan_http_enabled());
    cJSON_AddBoolToObject(root, "authConfigured", cfg_auth_configured());
    cJSON_AddNumberToObject(root, "ts", (double)now_s());
    const bool preview_attached = (prev != NULL);
    ESP_LOGI(TAG, "telemetry build frame_present=%d preview_b64=%u due=%d",
             frame.present ? 1 : 0,
             (unsigned)(prev ? strlen(prev) : 0),
             s_previewDue ? 1 : 0);
    char *head = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!head) {
        ESP_LOGE(TAG, "telemetry JSON print OOM");
        free(prev);
        return false;
    }
    char *json = head;
    if (prev) {
        size_t hlen = strlen(head);
        while (hlen > 0 && (head[hlen - 1] == '}' || head[hlen - 1] == ' ' ||
                            head[hlen - 1] == '\n' || head[hlen - 1] == '\r')) {
            hlen--;
        }
        size_t plen = strlen(prev);
        const char *prefix = ",\"frame_preview_b64\":\"";
        const char *suffix = "\"}";
        size_t out_len = hlen + strlen(prefix) + plen + strlen(suffix) + 1;
        char *out = heap_caps_malloc(out_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!out) {
            out = malloc(out_len);
        }
        if (!out) {
            ESP_LOGE(TAG, "telemetry preview append OOM (need %u)", (unsigned)out_len);
            free(head);
            free(prev);
            return false;
        }
        memcpy(out, head, hlen);
        memcpy(out + hlen, prefix, strlen(prefix));
        memcpy(out + hlen + strlen(prefix), prev, plen);
        memcpy(out + hlen + strlen(prefix) + plen, suffix, strlen(suffix) + 1);
        free(head);
        free(prev);
        prev = NULL;
        json = out;
    }
    /* Hold client mutex across publish so mqtt_stop cannot destroy mid-send;
     * a contended stop returns busy and callers must not persist new broker. */
    bool ok = false;
    if (!g_MQ.mutex ||
        xSemaphoreTake(g_MQ.mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
        ESP_LOGW(TAG, "telemetry: mutex busy — drop");
        free(json);
        return false;
    }
    if (g_MQ.client && g_MQ.isConnected) {
        ok = publish_up_unlocked(json, 0);
    }
    xSemaphoreGive(g_MQ.mutex);
    free(json);
    if (ok && preview_attached) {
        s_previewDue = false;
    }
    return ok;
}

static bool publish_cmd_ack_now(const char *cmd, const char *status,
                                const char *detail, int64_t ts_s)
{
    if (!g_MQ.client || !g_MQ.isConnected) {
        return false;
    }
    /* Reached from the downlink handler / connect callback on mqtt_task: no devInfo_t local. */
    char devName[sizeof(((devInfo_t *)0)->devName)];
    char deviceId[sizeof(((devInfo_t *)0)->deviceId)];
    cfg_dev_name(devName, sizeof(devName));
    cfg_device_id(deviceId, sizeof(deviceId));
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return false;
    }
    cJSON_AddStringToObject(root, "type", "cmd_ack");
    cJSON_AddStringToObject(root, "devName", devName);
    cJSON_AddStringToObject(root, "deviceId", deviceId);
    cJSON_AddStringToObject(root, "last_cmd", cmd ? cmd : "");
    cJSON_AddStringToObject(root, "cmd_status", status ? status : "");
    cJSON_AddStringToObject(root, "detail", detail ? detail : "");
    cJSON_AddNumberToObject(root, "ts", (double)ts_s);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) {
        return false;
    }
    bool ok = publish_up(json, 0);
    free(json);
    return ok;
}

static void mqtt_flush_pending_acks(void)
{
    for (int i = 0; i < MQTT_ACK_Q_CAP; i++) {
        if (!g_MQ.client || !g_MQ.isConnected) {
            break;
        }
        mqtt_ack_item_t item;
        int64_t ts = now_s();
        portENTER_CRITICAL(&s_ackQMux);
        bool has = mqtt_ack_q_peek(&s_ackQ, ts, &item);
        portEXIT_CRITICAL(&s_ackQMux);
        if (!has) {
            break;
        }
        if (!publish_cmd_ack_now(item.cmd, item.status, item.detail, item.ts_s)) {
            ESP_LOGW(TAG, "pending cmd_ack flush failed (%s/%s)", item.cmd, item.status);
            break;
        }
        portENTER_CRITICAL(&s_ackQMux);
        mqtt_ack_item_t cur;
        if (mqtt_ack_q_peek(&s_ackQ, ts, &cur) &&
            cur.ts_s == item.ts_s &&
            strcmp(cur.cmd, item.cmd) == 0 &&
            strcmp(cur.status, item.status) == 0 &&
            strcmp(cur.detail, item.detail) == 0) {
            mqtt_ack_q_pop(&s_ackQ);
        }
        portEXIT_CRITICAL(&s_ackQMux);
    }
}

bool mqtt_has_pending_ack(void)
{
    if (cfg_mqtt_host_empty()) {
        return false;
    }
    int64_t ts = now_s();
    portENTER_CRITICAL(&s_ackQMux);
    bool pending = mqtt_ack_q_has_pending(&s_ackQ, ts);
    portEXIT_CRITICAL(&s_ackQMux);
    return pending;
}

void mqtt_publish_cmd_ack(const char *cmd, const char *status, const char *detail)
{
    int64_t ts = now_s();
    if (g_MQ.client && g_MQ.isConnected) {
        if (publish_cmd_ack_now(cmd, status, detail, ts)) {
            return;
        }
        ESP_LOGW(TAG, "cmd_ack not sent (%s/%s)",
                 cmd ? cmd : "", status ? status : "");
    }
    if (!cfg_mqtt_host_empty() && cmd && cmd[0]) {
        portENTER_CRITICAL(&s_ackQMux);
        bool queued = mqtt_ack_q_push(&s_ackQ, cmd, status, detail, ts);
        portEXIT_CRITICAL(&s_ackQMux);
        if (queued) {
            ESP_LOGI(TAG, "cmd_ack queued for reconnect (%s/%s)",
                     cmd, status ? status : "");
        }
    }
}

/* ---------- command execution ---------- */

static void handle_command(const char *raw, int len)
{
    cJSON *root = json_guard_parse_len(raw, (size_t)len);
    if (!root) {
        ESP_LOGW(TAG, "bad JSON on downlink");
        mqtt_publish_cmd_ack("parse", "error", "invalid JSON");
        return;
    }
    const char *cmd = "";
    cJSON *jcmd = cJSON_GetObjectItem(root, "cmd");
    if (cJSON_IsString(jcmd)) {
        cmd = jcmd->valuestring;
    }
    cJSON *p = cJSON_GetObjectItem(root, "params");
    if (!p) {
        p = root;
    }

    if (!strcasecmp(cmd, "ping") || !strcasecmp(cmd, "heartbeat")) {
        if (mqtt_publish_telemetry()) {
            mqtt_publish_cmd_ack(cmd, "ok", "pong");
        } else {
            mqtt_publish_cmd_ack(cmd, "error", "publish_failed");
        }
    } else if (!strcasecmp(cmd, "clear")) {
        cJSON *c = cJSON_GetObjectItem(p, "color");
        int rc = app_epd_fill_async(
            cJSON_IsString(c) ? canvas_color(c->valuestring) : 0x11, cmd);
        /* Match HTTP: accept → status "queued"; failure → "error"+token. */
        if (rc == 0) {
            mqtt_publish_cmd_ack(cmd, "queued", app_epd_queue_err(0));
        } else {
            mqtt_publish_cmd_ack(cmd, "error", app_epd_queue_err(rc));
        }
    } else if (!strcasecmp(cmd, "render_text")) {
        cJSON *t = cJSON_GetObjectItem(p, "text");
        cJSON *c = cJSON_GetObjectItem(p, "color");
        cJSON *bg = cJSON_GetObjectItem(p, "bg");
        cJSON *sc = cJSON_GetObjectItem(p, "scale");
        if (!cJSON_IsString(t)) {
            mqtt_publish_cmd_ack(cmd, "error", "missing text");
        } else {
            /* Heap — wrap runs on epd_render task; only copy raw paragraph here. */
            espd_render_t *render = calloc(1, sizeof(*render));
            if (!render) {
                mqtt_publish_cmd_ack(cmd, "error", "oom");
                cJSON_Delete(root);
                return;
            }
            size_t tlen = strlen(t->valuestring);
            canvas_utf8_strlcpy(render->text, t->valuestring, sizeof(render->text));
            render->fg = cJSON_IsString(c) ? canvas_color(c->valuestring) : 0x00;
            render->bg = cJSON_IsString(bg) ? canvas_color(bg->valuestring) : 0x11;
            render->scale = cJSON_IsNumber(sc) ? sc->valueint : 3;
            ESP_LOGI(TAG, "render_text queue %u bytes (raw cap %u) scale=%d",
                     (unsigned)tlen, (unsigned)sizeof(render->text) - 1, render->scale);
            if (tlen >= sizeof(render->text)) {
                ESP_LOGW(TAG, "render_text truncated to %u bytes",
                         (unsigned)sizeof(render->text) - 1);
            }
            int rc = app_epd_render_async(render, cmd);
            free(render);
            if (rc == 0) {
                mqtt_publish_cmd_ack(cmd, "queued", app_epd_queue_err(0));
            } else {
                mqtt_publish_cmd_ack(cmd, "error", app_epd_queue_err(rc));
            }
        }
    } else if (!strcasecmp(cmd, "render_canvas")) {
        canvas_t *cv = malloc(sizeof(canvas_t));
        char err[64];
        if (!cv) {
            mqtt_publish_cmd_ack(cmd, "error", "oom");
        } else if (canvas_parse_json(p, cv, err, sizeof(err)) != 0) {
            mqtt_publish_cmd_ack(cmd, "error", err);
            free(cv);
        } else {
            int rc = app_epd_canvas_async(cv, cmd);
            if (rc == 0) {
                mqtt_publish_cmd_ack(cmd, "queued", app_epd_queue_err(0));
            } else {
                mqtt_publish_cmd_ack(cmd, "error", app_epd_queue_err(rc));
            }
            free(cv);
        }
    } else if (!strcasecmp(cmd, "display_url")) {
        cJSON *u = cJSON_GetObjectItem(p, "url");
        if (!cJSON_IsString(u) || !u->valuestring[0]) {
            mqtt_publish_cmd_ack(cmd, "error", "missing url");
        } else if (strlen(u->valuestring) >= 512) {
            mqtt_publish_cmd_ack(cmd, "error", "url too long");
        } else {
            ESP_LOGI(TAG, "display_url queued: %.80s%s", u->valuestring,
                     strlen(u->valuestring) > 80 ? "…" : "");
            int rc = app_epd_url_async(u->valuestring, cmd);
            if (rc == 0) {
                mqtt_publish_cmd_ack(cmd, "queued", app_epd_queue_err(0));
            } else {
                mqtt_publish_cmd_ack(cmd, "error", app_epd_queue_err(rc));
            }
        }
    } else if (!strcasecmp(cmd, "reboot")) {
        mqtt_publish_cmd_ack(cmd, "ok", "rebooting");
        (void)app_epd_wait_idle(3000);
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    } else if (!strcasecmp(cmd, "sleep_now") || !strcasecmp(cmd, "sleep")) {
        if (wifi_softap_is_up()) {
            mqtt_publish_cmd_ack(cmd, "error", "softap_busy");
        } else {
            powerAttr_t cur;
            cfg_get_power_attr(&cur);
            if (cur.mode == POWER_MODE_HIBERNATE) {
                sleep_set_hibernate_pending(true);
            }
            if (!sleep_now_ack(cmd)) {
                sleep_arm_from_config();
                mqtt_publish_cmd_ack(cmd, "error", "sleep_failed");
            } else {
                /* Ack bound before sleep_go spawn; publish ok while MQTT still up. */
                mqtt_publish_cmd_ack(cmd, "ok", "sleeping");
            }
        }
    } else if (!strcasecmp(cmd, "set_power")) {
        powerAttr_t pwr;
        cfg_get_power_attr(&pwr);
        cJSON *m = cJSON_GetObjectItem(p, "mode");
        cJSON *sm = cJSON_GetObjectItem(p, "sleepMin");
        cJSON *ws = cJSON_GetObjectItem(p, "wakeSec");
        cJSON *wu = cJSON_GetObjectItem(p, "wakeUrl");
        cJSON *iq = cJSON_GetObjectItem(p, "imageQuality");
        /* Match HTTP setPowerParam: only re-apply sleep when mode/sleepMin given. */
        const bool policyGiven = cJSON_IsString(m) || cJSON_IsNumber(sm);
        if (cJSON_IsString(m)) {
            pwr.mode = power_mode_from_str(m->valuestring);
        } else if (cJSON_IsNumber(sm)) {
            /* Match HTTP setPowerParam: sleepMin>0 implies cycle, 0 implies always. */
            pwr.sleepMin = sm->valueint < 0 ? 0 : sm->valueint;
            pwr.mode = pwr.sleepMin > 0 ? POWER_MODE_CYCLE : POWER_MODE_ALWAYS;
        }
        if (cJSON_IsNumber(sm)) {
            pwr.sleepMin = sm->valueint < 0 ? 0 : sm->valueint;
        }
        if (cJSON_IsNumber(ws)) {
            pwr.wakeSec = ws->valueint;
        }
        if (cJSON_IsString(wu)) {
            if (strlen(wu->valuestring) >= sizeof(pwr.wakeUrl)) {
                mqtt_publish_cmd_ack(cmd, "error", "wakeUrl too long (max 191)");
                cJSON_Delete(root);
                return;
            }
            strlcpy(pwr.wakeUrl, wu->valuestring, sizeof(pwr.wakeUrl));
        }
        if (cJSON_IsString(iq)) {
            pwr.imageQuality = img_quality_from_str(iq->valuestring);
        } else if (cJSON_IsNumber(iq)) {
            pwr.imageQuality = (iq->valueint == 0) ? IMG_QUALITY_SPEED : IMG_QUALITY_QUALITY;
        }
        /* SoftAP + explicit hibernate: defer (pending) like HTTP — do not
         * persist a mode change that then errors as softap_busy. */
        if (policyGiven && pwr.mode == POWER_MODE_HIBERNATE && wifi_softap_is_up()) {
            if (cfg_set_power_attr(&pwr) != ESP_OK) {
                mqtt_publish_cmd_ack(cmd, "error", "power save failed");
                cJSON_Delete(root);
                return;
            }
            sleep_cancel();
            sleep_set_hibernate_pending(true);
            mqtt_publish_cmd_ack(cmd, "ok", "hibernate deferred");
            cJSON_Delete(root);
            return;
        }
        if (cfg_set_power_attr(&pwr) != ESP_OK) {
            mqtt_publish_cmd_ack(cmd, "error", "power save failed");
            cJSON_Delete(root);
            return;
        }
        wifi_ps_refresh();
        cfg_get_power_attr(&pwr);
        if (!policyGiven) {
            if (pwr.mode == POWER_MODE_CYCLE && sleep_is_armed()) {
                sleep_arm_from_config();
            }
            mqtt_publish_cmd_ack(cmd, "ok", power_mode_str(pwr.mode));
        } else if (pwr.mode == POWER_MODE_CYCLE) {
            sleep_clear_hibernate_return();
            if (!wifi_softap_is_up() && wifi_sta_is_connected()) {
                sleep_arm_from_config();
            } else {
                sleep_cancel();
            }
            mqtt_publish_cmd_ack(cmd, "ok", power_mode_str(pwr.mode));
        } else if (pwr.mode == POWER_MODE_HIBERNATE) {
            sleep_set_hibernate_pending(true);
            if (!sleep_now_ack(cmd)) {
                sleep_arm_from_config();
                mqtt_publish_cmd_ack(cmd, "error", "sleep_failed");
            } else {
                mqtt_publish_cmd_ack(cmd, "ok", "hibernating");
            }
        } else {
            sleep_clear_hibernate_return();
            sleep_cancel();
            mqtt_publish_cmd_ack(cmd, "ok", "always");
        }
    } else if (!strcasecmp(cmd, "set_security")) {
        cJSON *lh = cJSON_GetObjectItem(p, "lanHttpEnabled");
        if (!cJSON_IsBool(lh)) {
            mqtt_publish_cmd_ack(cmd, "error", "missing lanHttpEnabled");
        } else {
            bool en = cJSON_IsTrue(lh);
            if (cfg_set_lan_http_enabled(en) != ESP_OK) {
                mqtt_publish_cmd_ack(cmd, "error", "security save failed");
            } else {
                wifi_httpd_sync_bg();
                mqtt_publish_cmd_ack(cmd, "ok", en ? "lan_http_on" : "lan_http_off");
            }
        }
    } else {
        mqtt_publish_cmd_ack(cmd && cmd[0] ? cmd : "(empty)", "error", "unknown command");
    }
    cJSON_Delete(root);
}

static void cmd_task(void *arg)
{
    char *buf;
    while (xQueueReceive(g_MQ.cmdQueue, &buf, portMAX_DELAY)) {
        if (buf == NULL) {
            continue;
        }
        ESP_LOGI(TAG, "executing command (%d bytes): %.160s%s",
                 (int)strlen(buf), buf, strlen(buf) > 160 ? "…" : "");
        handle_command(buf, strlen(buf));
        free(buf);
    }
}

/* Take ownership of buf (NUL room at buf[len]). Worker frees after handle. */
static void enqueue_command_owned(char *buf, int len)
{
    if (!buf) {
        return;
    }
    if (len <= 0 || len >= CMD_BUF_SIZE) {
        ESP_LOGW(TAG, "command size %d rejected", len);
        mqtt_publish_cmd_ack("(queue)", "error", "command too large");
        free(buf);
        return;
    }
    buf[len] = '\0';
    if (xQueueSend(g_MQ.cmdQueue, &buf, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full — drop %d bytes", len);
        mqtt_publish_cmd_ack("(queue)", "error", "device busy");
        free(buf);
    }
}

static void enqueue_command_copy(const char *data, int len)
{
    if (len <= 0 || len >= CMD_BUF_SIZE) {
        ESP_LOGW(TAG, "command size %d rejected", len);
        mqtt_publish_cmd_ack("(queue)", "error", "command too large");
        return;
    }
    char *copy = malloc((size_t)len + 1);
    if (!copy) {
        ESP_LOGE(TAG, "command OOM (%d bytes)", len);
        mqtt_publish_cmd_ack("(queue)", "error", "out of memory");
        return;
    }
    memcpy(copy, data, (size_t)len);
    enqueue_command_owned(copy, len);
}

/* Caller must hold g_MQ.mutex (same lock as mqtt_stop → destroy). */
static void rx_reset_unlocked(void)
{
    free(g_MQ.rxBuf);
    g_MQ.rxBuf = NULL;
    g_MQ.rxLen = 0;
    g_MQ.rxTotal = 0;
}

static void rx_reset(void)
{
    if (!g_MQ.mutex) {
        rx_reset_unlocked();
        return;
    }
    if (xSemaphoreTake(g_MQ.mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        /* Never free rxBuf without the lock — mqtt_stop / fragment path own it. */
        ESP_LOGW(TAG, "rx_reset: mutex busy — skip (stop path will clear)");
        return;
    }
    rx_reset_unlocked();
    xSemaphoreGive(g_MQ.mutex);
}

static void handle_data_event(esp_mqtt_event_handle_t event)
{
    /* Single-chunk fast path — must copy; MQTT buffer is transient. */
    if (event->total_data_len > 0 &&
        event->current_data_offset == 0 &&
        event->data_len == event->total_data_len) {
        enqueue_command_copy(event->data, event->data_len);
        return;
    }

    /* Fragment reassembly under mutex — mqtt_stop must not free mid-memcpy. */
    if (!g_MQ.mutex ||
        xSemaphoreTake(g_MQ.mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
        ESP_LOGW(TAG, "fragment: mutex busy — drop chunk");
        mqtt_publish_cmd_ack("(queue)", "error", "fragment desync");
        return;
    }

    if (event->current_data_offset == 0) {
        rx_reset_unlocked();
        if (event->total_data_len <= 0 || event->total_data_len >= CMD_BUF_SIZE) {
            ESP_LOGW(TAG, "command too large (%d)", event->total_data_len);
            xSemaphoreGive(g_MQ.mutex);
            mqtt_publish_cmd_ack("(queue)", "error", "command too large");
            return;
        }
        g_MQ.rxBuf = malloc((size_t)event->total_data_len + 1);
        if (!g_MQ.rxBuf) {
            ESP_LOGE(TAG, "fragment OOM (%d)", event->total_data_len);
            xSemaphoreGive(g_MQ.mutex);
            mqtt_publish_cmd_ack("(queue)", "error", "out of memory");
            return;
        }
        g_MQ.rxTotal = event->total_data_len;
        g_MQ.rxLen = 0;
    }
    if (!g_MQ.rxBuf || g_MQ.rxTotal <= 0) {
        ESP_LOGW(TAG, "chunk with no reassembly (off=%d) — drop",
                 event->current_data_offset);
        xSemaphoreGive(g_MQ.mutex);
        mqtt_publish_cmd_ack("(queue)", "error", "fragment desync");
        return;
    }
    if (event->current_data_offset != g_MQ.rxLen) {
        ESP_LOGW(TAG, "chunk gap %d!=%d — drop", event->current_data_offset, g_MQ.rxLen);
        rx_reset_unlocked();
        xSemaphoreGive(g_MQ.mutex);
        mqtt_publish_cmd_ack("(queue)", "error", "fragment desync");
        return;
    }
    if (g_MQ.rxLen + event->data_len > g_MQ.rxTotal) {
        ESP_LOGW(TAG, "chunk overflow %d+%d>%d — drop",
                 g_MQ.rxLen, event->data_len, g_MQ.rxTotal);
        rx_reset_unlocked();
        xSemaphoreGive(g_MQ.mutex);
        mqtt_publish_cmd_ack("(queue)", "error", "fragment desync");
        return;
    }
    memcpy(g_MQ.rxBuf + g_MQ.rxLen, event->data, (size_t)event->data_len);
    g_MQ.rxLen += event->data_len;
    char *owned = NULL;
    int total = 0;
    if (g_MQ.rxLen >= g_MQ.rxTotal) {
        owned = g_MQ.rxBuf;
        total = g_MQ.rxTotal;
        g_MQ.rxBuf = NULL;
        g_MQ.rxLen = 0;
        g_MQ.rxTotal = 0;
    }
    xSemaphoreGive(g_MQ.mutex);
    if (owned) {
        enqueue_command_owned(owned, total);
    }
}

/* Destroy client outside the MQTT event callback (unsafe to destroy in-handler). */
static esp_timer_handle_t s_zombieStopTimer;

static void mqtt_zombie_stop_task(void *arg)
{
    (void)arg;
    ESP_LOGW(TAG, "tearing down MQTT session after subscribe failure");
    (void)mqtt_stop_wait(5000);
    vTaskDelete(NULL);
}

static void mqtt_zombie_stop_timer_cb(void *arg)
{
    (void)arg;
    /* Never block in esp_timer — only (re)spawn the stop task. */
    if (xTaskCreate(mqtt_zombie_stop_task, "mqtt_zomb", 3072, NULL, 5, NULL) == pdPASS) {
        return;
    }
    ESP_LOGW(TAG, "zombie stop task still unavailable — retry in 500 ms");
    if (s_zombieStopTimer) {
        (void)esp_timer_start_once(s_zombieStopTimer, 500000);
    }
}

static void mqtt_schedule_zombie_stop(void)
{
    if (xTaskCreate(mqtt_zombie_stop_task, "mqtt_zomb", 3072, NULL, 5, NULL) == pdPASS) {
        return;
    }
    ESP_LOGW(TAG, "zombie stop task create failed — timer fallback");
    if (!s_zombieStopTimer) {
        const esp_timer_create_args_t args = {
            .callback = mqtt_zombie_stop_timer_cb,
            .name = "mqtt_zomb",
        };
        if (esp_timer_create(&args, &s_zombieStopTimer) != ESP_OK) {
            ESP_LOGE(TAG, "zombie stop timer create failed — client may linger");
            return;
        }
    }
    esp_timer_stop(s_zombieStopTimer);
    if (esp_timer_start_once(s_zombieStopTimer, 100000) != ESP_OK) {
        ESP_LOGE(TAG, "zombie stop timer start failed — client may linger");
    }
}

static void mqtt_arm_reconn(uint64_t delay_us);
static void mqtt_link_ensure(uint64_t delay_us);

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t event = data;
    if (s_stopping || !g_MQ.client ||
        (event && event->client && (void *)event->client != g_MQ.client)) {
        return;
    }
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED: {
        int qos = cfg_mqtt_qos(); /* not a 270-byte mqttAttr_t on this stack */
        ESP_LOGI(TAG, "connected — sub %s (qos %d)", g_MQ.topicDown, qos);
        int sub = esp_mqtt_client_subscribe(g_MQ.client, g_MQ.topicDown, qos);
        if (sub < 0) {
            ESP_LOGE(TAG, "subscribe failed (down=%d) — destroy session", sub);
            evtlog_event("MQTT", "subscribe fail rc=%d", sub);
            mqtt_set_fail("subscribe failed");
            /* ACL / bad topic: stop the 3 s reconnect hammer until config changes. */
            s_subRefused = true;
            g_MQ.isConnected = false;
            /* Disconnect now; deferred stop clears client so mqtt_is_started is false. */
            if (g_MQ.client) {
                (void)esp_mqtt_client_disconnect(g_MQ.client);
            }
            mqtt_schedule_zombie_stop();
            break;
        }
        g_MQ.isConnected = true;
        s_discAttempts = 0;
        if (s_reconnTimer) {
            esp_timer_stop(s_reconnTimer);
        }
        mqtt_clear_fail();
        evtlog_event("MQTT", "connected sub=%s qos=%d", g_MQ.topicDown, qos);
        publish_status("online", 1);
        mqtt_flush_pending_acks();
        /* Do NOT publish full telemetry here — it races PAGE/BLE enter.
         * Preview is armed only by mqtt_note_frame_changed() after a panel
         * save; reconnecting must not queue another 160 KB uplink. */
        break;
    }
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "disconnected");
        s_discAttempts++;
        if (mqtt_down_should_log()) {
            evtlog_event("MQTT", s_discAttempts == 1 ? "disconnected"
                                                     : "still away after %u attempts",
                         (unsigned)s_discAttempts);
        }
        g_MQ.isConnected = false;
        rx_reset();
        /* Library auto-reconnect is off. Reconnect only while nothing else
         * needs the link, and back off so a dead broker does not hammer TCP. */
        {
            uint64_t delay = 5000000ULL;
            unsigned n = s_discAttempts;
            if (n > 6) {
                n = 6;
            }
            delay <<= (n > 0 ? n - 1 : 0);
            if (delay > 60000000ULL) {
                delay = 60000000ULL;
            }
            s_nextAttemptUs = esp_timer_get_time() + (int64_t)delay;
            mqtt_link_ensure(delay);
        }
        break;
    case MQTT_EVENT_DATA:
        ESP_LOGI(TAG, "downlink [%.*s] %d/%d", event->topic_len, event->topic,
                 event->current_data_offset + event->data_len, event->total_data_len);
        sleep_kick(); /* stay awake while platform is sending commands */
        wifi_radio_awake_kick(); /* and answer them at full speed */
        handle_data_event(event);
        break;
    case MQTT_EVENT_ERROR:
        if (event->error_handle) {
            ESP_LOGE(TAG, "error type=%d tls=0x%x sock=%d",
                     event->error_handle->error_type,
                     event->error_handle->esp_tls_last_esp_err,
                     event->error_handle->esp_tls_stack_err);
            if (mqtt_err_should_log(
                    (int32_t)event->error_handle->error_type,
                    (int32_t)event->error_handle->esp_tls_last_esp_err)) {
                evtlog_event("MQTT", "error type=%d tls=0x%x",
                             event->error_handle->error_type,
                             event->error_handle->esp_tls_last_esp_err);
            }
            if (event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
                s_connectRefused = true;
                switch (event->error_handle->connect_return_code) {
                case MQTT_CONNECTION_REFUSE_BAD_USERNAME:
                    mqtt_set_fail("bad username or password");
                    break;
                case MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED:
                    mqtt_set_fail("not authorized");
                    break;
                case MQTT_CONNECTION_REFUSE_ID_REJECTED:
                    mqtt_set_fail("client id rejected");
                    break;
                case MQTT_CONNECTION_REFUSE_SERVER_UNAVAILABLE:
                    mqtt_set_fail("broker unavailable");
                    break;
                case MQTT_CONNECTION_REFUSE_PROTOCOL:
                    mqtt_set_fail("protocol refused");
                    break;
                default:
                    mqtt_set_fail("connection refused by broker");
                    break;
                }
            } else if (event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
                mqtt_set_fail("TLS/TCP transport failed");
            }
        } else {
            ESP_LOGE(TAG, "error (no detail)");
            if (mqtt_err_should_log(-1, 0)) {
                evtlog_event("MQTT", "error (no detail)");
            }
        }
        break;
    default:
        break;
    }
}

static void telemetry_worker(void *arg)
{
    (void)arg;
    (void)mqtt_publish_telemetry();
    s_telemBusy = false;
    vTaskDelete(NULL);
}

static void telemetry_timer_cb(void *arg)
{
    (void)arg;
    /* Never publish from esp_timer — a stalled 160 KB write froze every
     * other timer (battery sample, one-shots) and wedged httpd. */
    if (s_telemBusy) {
        return;
    }
    if (!g_MQ.client || !g_MQ.isConnected) {
        return;
    }
    s_telemBusy = true;
    if (xTaskCreate(telemetry_worker, "mqtt_tel", 4096, NULL, 5, NULL) != pdPASS) {
        s_telemBusy = false;
        ESP_LOGW(TAG, "telemetry worker spawn failed — skip beat");
    }
}

static void mqtt_start_retry_cb(void *arg);
static void mqtt_reconn_cb(void *arg);
static void mqtt_arm_start_retry_us(uint64_t delay_us);
static void mqtt_arm_reconn(uint64_t delay_us);
static void mqtt_link_watch_cb(void *arg);
static bool mqtt_business_busy(void);
static void mqtt_bringup_task(void *arg);

static SemaphoreHandle_t s_bringupSem;
static volatile bool s_bringupPending;
static volatile bool s_bringupActive;
static volatile bool s_reconnPending;
static volatile bool s_testProbeActive;
static bool s_mqttInfraOk;

bool mqtt_infra_ok(void)
{
    return s_mqttInfraOk;
}

const char *mqtt_last_error(void)
{
    return s_lastFail;
}

static void mqtt_open_teardown(TaskHandle_t cmd_h, TaskHandle_t up_h)
{
    if (up_h) {
        vTaskDelete(up_h);
    }
    if (cmd_h) {
        vTaskDelete(cmd_h);
    }
    if (s_startRetryTimer) {
        esp_timer_stop(s_startRetryTimer);
        esp_timer_delete(s_startRetryTimer);
        s_startRetryTimer = NULL;
    }
    if (s_reconnTimer) {
        esp_timer_stop(s_reconnTimer);
        esp_timer_delete(s_reconnTimer);
        s_reconnTimer = NULL;
    }
    if (s_linkWatchTimer) {
        esp_timer_stop(s_linkWatchTimer);
        esp_timer_delete(s_linkWatchTimer);
        s_linkWatchTimer = NULL;
    }
    if (s_telemetryTimer) {
        esp_timer_stop(s_telemetryTimer);
        esp_timer_delete(s_telemetryTimer);
        s_telemetryTimer = NULL;
    }
    if (s_bringupSem) {
        vSemaphoreDelete(s_bringupSem);
        s_bringupSem = NULL;
    }
    if (g_MQ.cmdQueue) {
        vQueueDelete(g_MQ.cmdQueue);
        g_MQ.cmdQueue = NULL;
    }
    if (g_MQ.mutex) {
        vSemaphoreDelete(g_MQ.mutex);
        g_MQ.mutex = NULL;
    }
}

void mqtt_open(void)
{
    memset(&g_MQ, 0, sizeof(mdMqtt_t));
    portENTER_CRITICAL(&s_ackQMux);
    mqtt_ack_q_init(&s_ackQ);
    portEXIT_CRITICAL(&s_ackQMux);
    s_mqttInfraOk = false;
    s_telemetryTimer = NULL;
    s_startRetryTimer = NULL;
    s_reconnTimer = NULL;
    s_linkWatchTimer = NULL;
    s_bringupSem = NULL;

    g_MQ.mutex = xSemaphoreCreateMutex();
    g_MQ.cmdQueue = xQueueCreate(CMD_QUEUE_LEN, sizeof(char *));
    s_bringupSem = xSemaphoreCreateBinary();
    if (!g_MQ.mutex || !g_MQ.cmdQueue || !s_bringupSem) {
        ESP_LOGE(TAG, "mqtt_open: mutex/queue/sem alloc failed");
        mqtt_open_teardown(NULL, NULL);
        return;
    }
    /* Keep lean — created at boot while internal heap is whole.
     * Spawning 6KB mqtt_up later (SoftAP/test) hits NO_MEM and testMqtt hangs. */
    TaskHandle_t cmd_h = NULL;
    TaskHandle_t up_h = NULL;
    if (xTaskCreate(cmd_task, "mqtt_cmd", 4608, NULL, 5, &cmd_h) != pdPASS) {
        ESP_LOGE(TAG, "mqtt_open: mqtt_cmd task create failed");
        mqtt_open_teardown(NULL, NULL);
        return;
    }
    if (xTaskCreate(mqtt_bringup_task, "mqtt_up", 4096, NULL, 5, &up_h) != pdPASS) {
        ESP_LOGE(TAG, "mqtt_open: mqtt_up task create failed");
        mqtt_open_teardown(cmd_h, NULL);
        return;
    }

    const esp_timer_create_args_t timerArgs = {
        .name = "telemetry", .callback = telemetry_timer_cb,
    };
    const esp_timer_create_args_t retryArgs = {
        .name = "mqtt_start", .callback = mqtt_start_retry_cb,
    };
    if (esp_timer_create(&timerArgs, &s_telemetryTimer) != ESP_OK) {
        ESP_LOGE(TAG, "mqtt_open: telemetry timer create failed");
        mqtt_open_teardown(cmd_h, up_h);
        return;
    }
    if (esp_timer_create(&retryArgs, &s_startRetryTimer) != ESP_OK) {
        ESP_LOGE(TAG, "mqtt_open: start-retry timer create failed");
        mqtt_open_teardown(cmd_h, up_h);
        return;
    }
    const esp_timer_create_args_t reconnArgs = {
        .name = "mqtt_reconn", .callback = mqtt_reconn_cb,
    };
    if (esp_timer_create(&reconnArgs, &s_reconnTimer) != ESP_OK) {
        ESP_LOGE(TAG, "mqtt_open: reconnect timer create failed");
        mqtt_open_teardown(cmd_h, up_h);
        return;
    }
    const esp_timer_create_args_t watchArgs = {
        .name = "mqtt_watch", .callback = mqtt_link_watch_cb,
    };
    if (esp_timer_create(&watchArgs, &s_linkWatchTimer) != ESP_OK) {
        ESP_LOGE(TAG, "mqtt_open: link watch timer create failed");
        mqtt_open_teardown(cmd_h, up_h);
        return;
    }
    if (esp_timer_start_periodic(s_linkWatchTimer, 10000000ULL) != ESP_OK) {
        ESP_LOGE(TAG, "mqtt_open: link watch start failed");
        mqtt_open_teardown(cmd_h, up_h);
        return;
    }
    s_mqttInfraOk = true;
}

static bool mqtt_esp_start_locked(void)
{
    mqttAttr_t mqtt;
    cfg_get_mqtt_attr(&mqtt);
    if (mqtt.host[0] == '\0') {
        ESP_LOGW(TAG, "skip start — broker host empty");
        return false;
    }
    if (mqtt.clientId[0] == '\0') {
        ESP_LOGW(TAG, "skip start — clientId empty");
        return false;
    }

    {
        devInfo_t info;
        cfg_get_dev_info(&info);
        rebuild_topics(info.deviceId);
    }

    int port = mqtt.port > 0 ? mqtt.port : mqtt_default_port(mqtt.transport);
    mqtt.port = port;
    const bool use_tls = (mqtt.transport == MQTT_TRANSPORT_TLS);
    const int task_stack = mqtt_task_stack_for(mqtt.transport);

    char uri[144];
    build_broker_uri(uri, sizeof(uri), &mqtt);

    {
        devInfo_t info;
        cfg_get_dev_info(&info);
        /* LWT buffer is fixed; build via cJSON then copy (escape-safe). */
        cJSON *lwt = cJSON_CreateObject();
        if (lwt) {
            cJSON_AddStringToObject(lwt, "type", "status");
            cJSON_AddStringToObject(lwt, "state", "offline");
            cJSON_AddStringToObject(lwt, "clientId", mqtt.clientId);
            cJSON_AddStringToObject(lwt, "deviceId", info.deviceId);
            cJSON_AddStringToObject(lwt, "reason", "lwt");
            char *s = cJSON_PrintUnformatted(lwt);
            cJSON_Delete(lwt);
            if (s) {
                strlcpy(s_lwtMsg, s, sizeof(s_lwtMsg));
                free(s);
            }
        }
    }

    size_t largest_int = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    ESP_LOGI(TAG, "init %s (heap %u int %u largest_int %u stack %d)", uri,
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)largest_int, task_stack);
    if (!internal_heap_ready_for(task_stack)) {
        ESP_LOGW(TAG, "defer start — largest internal block %u < %u",
                 (unsigned)largest_int,
                 (unsigned)mqtt_internal_need(task_stack));
        return false;
    }

    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = uri,
        .credentials.client_id = mqtt.clientId,
        .session.keepalive = MQTT_KEEPALIVE_S,
        .session.disable_clean_session = false,
        .session.last_will.topic = g_MQ.topicUp,
        .session.last_will.msg = s_lwtMsg,
        .session.last_will.msg_len = 0,
        .session.last_will.qos = 1,
        .session.last_will.retain = true,
        .network.disable_auto_reconnect = true,
        .network.timeout_ms = use_tls ? 20000 : 15000,
        .buffer.size = MQTT_RX_BUF,
        .buffer.out_size = MQTT_TX_BUF,
        .task.stack_size = task_stack,
        .task.priority = 2, /* below httpd (5) and epd_render (4) */
    };
    if (use_tls) {
        if (!mqtt.tlsVerify) {
            /* Requires CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY — lab / self-signed. */
            cfg.broker.verification.skip_cert_common_name_check = true;
            ESP_LOGW(TAG, "MQTTS insecure — server certificate verify disabled");
        } else if (cfg_mqtt_ca_pem()[0] != '\0') {
            cfg.broker.verification.certificate = cfg_mqtt_ca_pem();
            ESP_LOGI(TAG, "MQTTS using custom CA PEM (%u bytes)",
                     (unsigned)strlen(cfg_mqtt_ca_pem()));
        } else {
            cfg.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
        }
    }
    if (mqtt.username[0] != '\0') {
        cfg.credentials.username = mqtt.username;
        cfg.credentials.authentication.password = mqtt.password;
    }

    g_MQ.client = esp_mqtt_client_init(&cfg);
    if (!g_MQ.client) {
        ESP_LOGE(TAG, "client init failed (%s) free_heap=%u",
                 uri, (unsigned)esp_get_free_heap_size());
        return false;
    }
    esp_err_t err = esp_mqtt_client_register_event(g_MQ.client, ESP_EVENT_ANY_ID,
                                                   mqtt_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register_event failed: %s", esp_err_to_name(err));
        esp_mqtt_client_destroy(g_MQ.client);
        g_MQ.client = NULL;
        return false;
    }
    err = esp_mqtt_client_start(g_MQ.client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "client start failed: %s (largest_int %u)",
                 esp_err_to_name(err),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        esp_mqtt_client_destroy(g_MQ.client);
        g_MQ.client = NULL;
        return false;
    }
    g_MQ.started = true;
    ESP_LOGI(TAG, "started %s up=%s down=%s", uri, g_MQ.topicUp, g_MQ.topicDown);
    return true;
}

/**
 * Heavy MQTT bring-up must NOT run on sys_evt (GOT_IP) — that task has ~2.8KB
 * stack and Stack-protection-fault reboots the device. SoftAP heap coalesce is
 * also too big for sys_evt. Worker is created once in mqtt_open().
 */
static void mqtt_bringup_step(void)
{
    if (s_reconnPending) {
        s_reconnPending = false;
        if (!s_stopping && !wifi_ble_prov_busy() && !mqtt_restart_blocked() &&
            !s_subRefused && !mqtt_business_busy()) {
            if (xSemaphoreTake(g_MQ.mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
                if (g_MQ.client && !g_MQ.isConnected) {
                    ESP_LOGI(TAG, "reconnect while idle");
                    (void)esp_mqtt_client_reconnect(g_MQ.client);
                }
                xSemaphoreGive(g_MQ.mutex);
            } else {
                mqtt_arm_reconn(1000000ULL);
            }
        } else if (g_MQ.client && !g_MQ.isConnected && !s_subRefused && !s_stopping) {
            mqtt_arm_reconn(3000000ULL);
        }
        if (!s_bringupPending) {
            return;
        }
    }
    s_bringupPending = false;

    if (s_stopping) {
        mqtt_arm_start_retry_us(500000ULL);
        return;
    }
    if (wifi_ble_prov_busy() || mqtt_restart_blocked() || s_subRefused) {
        /* Keep a safety retry armed if blocked only by a transient hold/OTA. */
        if (!s_subRefused && !wifi_ble_prov_busy() && wifi_sta_is_connected()) {
            mqtt_arm_start_retry_us(3000000ULL);
        }
        return;
    }

    mqttAttr_t peek;
    cfg_get_mqtt_attr(&peek);
    const int need_stack = mqtt_task_stack_for(peek.transport);
    const bool softap = wifi_softap_is_up();
    bool paused_httpd = false;

    /* Already running — never tear down LAN/SoftAP httpd for a no-op. */
    if (g_MQ.client) {
        return;
    }

    /*
     * SoftAP always pauses httpd before MQTT (radio+httpd leave the
     * largest internal block too small). STA/LAN only pauses when the
     * largest block is already under the MQTT floor — otherwise the web
     * stays up. Resume arms httpd retry if start fails, so LAN recovers.
     * Bench (1.3.12): STA deferred forever at largest_int=6400 with
     * freeInt≈20KB until this path also paused httpd.
     */
    /* Reconnect/start yields to any in-flight HTTP request, panel
     * refresh, upload, or OTA. Idle heap coalesce still runs later. */
    if (mqtt_business_busy()) {
        mqtt_link_ensure(2000000ULL);
        return;
    }
    const bool need_coalesce =
        !s_testProbeActive && internal_heap_needs_coalesce(need_stack);
    if (peek.host[0] &&
        (softap || !internal_heap_ready_for(need_stack) || need_coalesce)) {
        int pr = wifi_httpd_pause_for_mqtt();
        if (pr < 0) {
            ESP_LOGW(TAG, "defer start — httpd pause incomplete");
            s_pauseDeferCount++;
            if (s_pauseDeferCount == 1 || (s_pauseDeferCount % 10) == 0) {
                evtlog_event("MQTT", "defer httpd pause incomplete #%u",
                             (unsigned)s_pauseDeferCount);
            }
            /* Drop sticky pause claim so SoftAP/LAN httpd can self-heal. */
            wifi_httpd_resume_after_mqtt();
            mqtt_set_fail("httpd pause incomplete");
            mqtt_arm_start_retry_us(2000000ULL);
            return;
        }
        if (pr == 0 && wifi_ble_prov_busy()) {
            return;
        }
        paused_httpd = (pr == 1);
        for (int i = 0; i < 40 && !internal_heap_ready_for(need_stack); i++) {
            if (wifi_ble_prov_busy()) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }

    xSemaphoreTake(g_MQ.mutex, portMAX_DELAY);
    /*
     * BLE enter / OTA hold can win while we were coalescing heap outside
     * this lock — re-check before allocating a client.
     */
    if (wifi_ble_prov_busy() || mqtt_restart_blocked() || s_subRefused) {
        xSemaphoreGive(g_MQ.mutex);
        if (paused_httpd) {
            wifi_httpd_resume_after_mqtt();
        }
        ESP_LOGW(TAG, "skip start — BLE/hold/OTA/sub-refused after heap wait");
        mqtt_arm_start_retry_us(5000000ULL);
        return;
    }
    if (g_MQ.client) {
        xSemaphoreGive(g_MQ.mutex);
        if (paused_httpd) {
            wifi_httpd_resume_after_mqtt();
        }
        return;
    }
    size_t free_heap = esp_get_free_heap_size();
    if (free_heap < MQTT_START_MIN_HEAP ||
        (peek.host[0] && !internal_heap_ready_for(need_stack))) {
        size_t largest_int = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        ESP_LOGW(TAG, "defer start — free %u largest_int %u need_stack %d softap=%d",
                 (unsigned)free_heap,
                 (unsigned)largest_int,
                 need_stack, softap ? 1 : 0);
        s_heapDeferCount++;
        if (s_heapDeferCount == 1 || (s_heapDeferCount % 10) == 0) {
            evtlog_event("MQTT", "defer heap #%u free=%u largest_int=%u need=%d",
                         (unsigned)s_heapDeferCount, (unsigned)free_heap,
                         (unsigned)largest_int, need_stack);
        }
        mqtt_set_fail("deferred_heap");
        xSemaphoreGive(g_MQ.mutex);
        if (paused_httpd) {
            wifi_httpd_resume_after_mqtt();
        }
        /* Even pausing httpd could not coalesce enough internal RAM: leave
         * the web UI reachable instead of thrashing httpd every 2 s. */
        mqtt_arm_start_retry_us(paused_httpd ? (softap ? 5000000ULL : 10000000ULL)
                                             : 2000000ULL);
        return;
    }
    if (mqtt_esp_start_locked()) {
        s_heapDeferCount = 0;
        s_pauseDeferCount = 0;
        mqtt_clear_fail();
        esp_timer_stop(s_telemetryTimer);
        esp_timer_start_periodic(s_telemetryTimer, TELEMETRY_PERIOD_US);
    } else if (peek.host[0] == '\0') {
        /* Not a transient failure: retrying every 5 s would only spin
         * (and log) until config.set / setMqttParam calls mqtt_start(). */
        ESP_LOGI(TAG, "no broker host — MQTT idle until configured");
    } else {
        mqtt_arm_start_retry_us(5000000ULL);
    }
    xSemaphoreGive(g_MQ.mutex);
    if (paused_httpd) {
        wifi_httpd_resume_after_mqtt();
    }
}

static void mqtt_bringup_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (!s_bringupSem || xSemaphoreTake(s_bringupSem, portMAX_DELAY) != pdTRUE) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        s_bringupActive = true;
        mqtt_bringup_step();
        s_bringupActive = false;
    }
}

static bool mqtt_business_busy(void)
{
    return (!s_testProbeActive && http_session_busy()) ||
           http_bulk_busy() || app_epd_display_busy() || ota_busy();
}

static void mqtt_reconn_cb(void *arg)
{
    (void)arg;
    if (s_stopping || !g_MQ.client || g_MQ.isConnected || s_subRefused) {
        return;
    }
    if (mqtt_business_busy() || wifi_ble_prov_busy() || mqtt_restart_blocked()) {
        uint64_t defer = (http_bulk_busy() || app_epd_display_busy() || ota_busy() ||
                          wifi_ble_prov_busy() || mqtt_restart_blocked())
                             ? 3000000ULL
                             : 1000000ULL;
        mqtt_arm_reconn(defer);
        return;
    }
    s_reconnPending = true;
    if (s_bringupSem) {
        xSemaphoreGive(s_bringupSem);
    }
}

static void mqtt_arm_reconn(uint64_t delay_us)
{
    if (!s_reconnTimer || !g_MQ.client || g_MQ.isConnected || s_subRefused) {
        return;
    }
    if (delay_us < 1000000ULL) {
        delay_us = 1000000ULL;
    }
    esp_timer_stop(s_reconnTimer);
    if (esp_timer_start_once(s_reconnTimer, delay_us) != ESP_OK) {
        ESP_LOGW(TAG, "reconnect timer arm failed");
    }
}

/* One scheduler for "we still want the broker". Always leaves a timer unless
 * the session is up, subscribe was refused, or no host is configured. */
static void mqtt_link_ensure(uint64_t delay_us)
{
    if (!s_mqttInfraOk || s_subRefused || cfg_mqtt_host_empty()) {
        return;
    }
    if (g_MQ.client && g_MQ.isConnected) {
        return;
    }
    if (delay_us < 200000ULL) {
        delay_us = 200000ULL;
    }
    if (g_MQ.client) {
        mqtt_arm_reconn(delay_us);
    } else {
        mqtt_arm_start_retry_us(delay_us);
    }
}

static void mqtt_link_watch_cb(void *arg)
{
    (void)arg;
    if (!s_mqttInfraOk || s_subRefused || cfg_mqtt_host_empty() || s_bringupActive) {
        return;
    }
    if (g_MQ.client && g_MQ.isConnected) {
        return;
    }
    const bool start_armed = s_startRetryTimer && esp_timer_is_active(s_startRetryTimer);
    const bool reconn_armed = s_reconnTimer && esp_timer_is_active(s_reconnTimer);
    if (start_armed || reconn_armed) {
        return;
    }
    int64_t now = esp_timer_get_time();
    uint64_t delay = 1000000ULL;
    if (s_nextAttemptUs > now) {
        delay = (uint64_t)(s_nextAttemptUs - now);
    }
    ESP_LOGW(TAG, "link watch: no retry armed — schedule in %u ms",
             (unsigned)(delay / 1000ULL));
    mqtt_link_ensure(delay);
}

void mqtt_link_kick(void)
{
    if (!s_mqttInfraOk || s_subRefused || cfg_mqtt_host_empty() || s_bringupActive) {
        return;
    }
    if (g_MQ.client && g_MQ.isConnected) {
        return;
    }
    if ((s_startRetryTimer && esp_timer_is_active(s_startRetryTimer)) ||
        (s_reconnTimer && esp_timer_is_active(s_reconnTimer))) {
        return;
    }
    int64_t now = esp_timer_get_time();
    uint64_t delay = 1000000ULL;
    if (mqtt_business_busy() || wifi_ble_prov_busy() || mqtt_restart_blocked() ||
        !wifi_sta_is_connected()) {
        delay = 2000000ULL;
    } else if (s_nextAttemptUs > now) {
        delay = (uint64_t)(s_nextAttemptUs - now);
    }
    ESP_LOGI(TAG, "link kick — retry in %u ms", (unsigned)(delay / 1000ULL));
    mqtt_link_ensure(delay);
}

static void mqtt_start_retry_cb(void *arg)
{
    (void)arg;
    mqtt_start();
}

static void mqtt_arm_start_retry_us(uint64_t delay_us)
{
    if (s_subRefused) {
        return;
    }
    if (!s_startRetryTimer || !s_mqttInfraOk) {
        return;
    }
    if (g_MQ.client) {
        return;
    }
    if (delay_us < 200000ULL) {
        delay_us = 200000ULL;
    }
    esp_timer_stop(s_startRetryTimer);
    if (esp_timer_start_once(s_startRetryTimer, delay_us) != ESP_OK) {
        ESP_LOGW(TAG, "start-retry timer arm failed");
    }
}

void mqtt_kick_start_retry(int delay_ms)
{
    if (delay_ms < 0) {
        delay_ms = 0;
    }
    mqtt_arm_start_retry_us((uint64_t)delay_ms * 1000ULL);
}

void mqtt_restore_after_temp_stop(void)
{
    if (!wifi_sta_is_connected() || wifi_ble_prov_busy() || mqtt_restart_blocked()) {
        return;
    }
    if (!s_mqttInfraOk || mqtt_is_started()) {
        return;
    }
    /* No broker configured: there is nothing to bring back. */
    if (cfg_mqtt_host_empty()) {
        return;
    }
    /* Non-blocking: SoftAP MQTT bringup pauses httpd, and httpd_stop waits
     * for the current handler. Blocking here (uploadFrame → epd_commit) deadlocks
     * both sides for seconds. One start attempt + retry timer is enough. */
    mqtt_start();
    if (!mqtt_is_started() && !s_bringupPending && !s_bringupActive) {
        mqtt_kick_start_retry(200);
        ESP_LOGW(TAG, "restore after temp stop: deferred to start-retry");
    }
}

void mqtt_start(void)
{
    /* Do not create a client while HTTP, the panel, or OTA is using the link.
     * The retry stays armed so the session comes back when that work ends. */
    if (mqtt_business_busy()) {
        uint64_t defer = (http_bulk_busy() || app_epd_display_busy() || ota_busy())
                             ? 2000000ULL
                             : 300000ULL;
        mqtt_link_ensure(defer);
        return;
    }
    /* SoftAP XOR BLE: never recreate the client while NimBLE owns the radio. */
    if (wifi_ble_prov_busy() || !wifi_sta_is_connected()) {
        ESP_LOGW(TAG, "link wait — %s",
                 wifi_ble_prov_busy() ? "BLE" : "no STA");
        mqtt_link_ensure(5000000ULL);
        return;
    }
    if (s_subRefused) {
        ESP_LOGW(TAG, "skip start — subscribe previously refused (re-save mqtt to retry)");
        if (s_startRetryTimer) {
            esp_timer_stop(s_startRetryTimer);
        }
        if (s_reconnTimer) {
            esp_timer_stop(s_reconnTimer);
        }
        return;
    }
    if (s_stopping) {
        mqtt_arm_start_retry_us(500000ULL);
        return;
    }
    if (mqtt_restart_blocked()) {
        /* URL TLS / OTA owns the heap until it releases and restores MQTT. */
        mqtt_link_ensure(5000000ULL);
        return;
    }
    if (!s_mqttInfraOk || !s_bringupSem) {
        ESP_LOGW(TAG, "mqtt_start skipped — infra not ready");
        return;
    }
    if (g_MQ.client) {
        if (!g_MQ.isConnected) {
            mqtt_link_ensure(1000000ULL);
        }
        return;
    }
    if (s_bringupActive) {
        /* Never set s_bringupPending without giving s_bringupSem — an orphaned
         * s_bringupPending after mqtt_bringup_step() returns would deadlock
         * future mqtt_start() calls into re-arming 2 s retries forever. */
        mqtt_arm_start_retry_us(500000ULL);
        return;
    }
    if (s_bringupPending) {
        /* Coalesced kick — still arm retry so a cancelled timer cannot strand. */
        mqtt_arm_start_retry_us(2000000ULL);
        return;
    }
    s_bringupPending = true;
    xSemaphoreGive(s_bringupSem);
}

int mqtt_stop(void)
{
    if (!g_MQ.mutex) {
        return 0; /* mqtt_open not called yet */
    }
    /* Take the lock BEFORE cancelling retry — a busy return must not strand a
     * deferred_heap oneshot that was the only recovery path. */
    if (xSemaphoreTake(g_MQ.mutex, pdMS_TO_TICKS(1500)) != pdTRUE) {
        ESP_LOGW(TAG, "mqtt_stop: mutex busy — client may still be running");
        return -1;
    }
    if (s_stopping) {
        xSemaphoreGive(g_MQ.mutex);
        return -1;
    }
    s_stopping = true;
    s_reconnPending = false;
    /* Cancel deferred starts under the lock so bringup cannot recreate mid-stop. */
    if (s_startRetryTimer) {
        esp_timer_stop(s_startRetryTimer);
    }
    if (s_reconnTimer) {
        esp_timer_stop(s_reconnTimer);
    }
    if (s_telemetryTimer) {
        esp_timer_stop(s_telemetryTimer);
    }
    g_MQ.isConnected = false; /* prevent further telemetry while tearing down */
    /* Detach client under g_MQ.mutex, then stop/destroy OUTSIDE the mutex so
     * mqtt_task event callbacks (CONNECTED/DISCONNECTED/DATA) cannot AB-BA
     * deadlock while waiting on g_MQ.mutex during esp_mqtt_client_stop(). */
    void *client = g_MQ.client;
    g_MQ.client = NULL;
    g_MQ.started = false;
    xSemaphoreGive(g_MQ.mutex);

    if (client) {
        esp_mqtt_client_stop(client);
        esp_mqtt_client_destroy(client);
        ESP_LOGI(TAG, "mqtt stopped");
    }

    if (xSemaphoreTake(g_MQ.mutex, pdMS_TO_TICKS(1500)) == pdTRUE) {
        rx_reset_unlocked();
        s_stopping = false;
        xSemaphoreGive(g_MQ.mutex);
    } else {
        s_stopping = false;
    }
    /*
     * Temporary stops (URL TLS / OTA) cancel the retry timer above. Re-arm a
     * delayed bring-up on STA — SoftAP callers that need a quiet bind window
     * should use mqtt_restore_after_temp_stop / softap defer themselves.
     * SoftAP open / BLE enter call mqtt_start on their success paths.
     * Do not retry after subscribe/ACL refusal until mqtt_forget_error().
     */
    if (!s_subRefused && !wifi_ble_prov_busy() && !wifi_softap_is_up() &&
        wifi_sta_is_connected()) {
        mqtt_arm_start_retry_us(3000000ULL);
    }
    return 0;
}

int mqtt_stop_wait(int budget_ms)
{
    if (budget_ms < 0) {
        budget_ms = 0;
    }
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(budget_ms);
    int attempt = 0;
    for (;;) {
        if (mqtt_stop() == 0) {
            return 0;
        }
        attempt++;
        TickType_t now = xTaskGetTickCount();
        if ((int32_t)(deadline - now) <= 0) {
            ESP_LOGE(TAG, "mqtt_stop_wait: still busy after %d ms (%d tries)",
                     budget_ms, attempt);
            return -1;
        }
        ESP_LOGW(TAG, "mqtt_stop_wait: retry %d", attempt);
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

int mqtt_restart(void)
{
    if (mqtt_stop_wait(4000) != 0) {
        ESP_LOGE(TAG, "mqtt_restart aborted — stop busy; old client kept");
        return -1;
    }
    mqtt_start();
    return 0;
}

bool mqtt_is_connected(void)
{
    return g_MQ.isConnected;
}

bool mqtt_is_started(void)
{
    return g_MQ.client != NULL;
}

void mqtt_status_detail(char *buf, size_t len)
{
    if (!buf || len == 0) {
        return;
    }
    buf[0] = '\0';
    if (wifi_ble_prov_is_up()) {
        snprintf(buf, len, "ble_paused");
        return;
    }
    if (mqtt_is_connected() && wifi_sta_is_connected()) {
        snprintf(buf, len, "connected");
        return;
    }
    if (!wifi_sta_is_connected()) {
        /* SoftAP alone cannot reach the broker until home Wi‑Fi (APSTA) is up. */
        snprintf(buf, len, wifi_softap_is_up() ? "softap_need_sta" : "no_sta");
        return;
    }
    mqttAttr_t mqtt;
    cfg_get_mqtt_attr(&mqtt);
    if (mqtt.host[0] == '\0') {
        snprintf(buf, len, "no_host");
        return;
    }
    if (!s_mqttInfraOk) {
        snprintf(buf, len, "infra_fail");
        return;
    }
    if (g_MQ.client || s_bringupPending || s_bringupActive) {
        snprintf(buf, len, "connecting");
        return;
    }
    /* SoftAP intentionally delayed MQTT so 192.168.4.1 could bind first. */
    if (wifi_softap_mqtt_defer_pending()) {
        snprintf(buf, len, "softap_web_first");
        return;
    }
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if (largest < mqtt_internal_need(mqtt_task_stack_for(mqtt.transport))) {
        snprintf(buf, len, "deferred_heap");
        return;
    }
    if (s_startRetryTimer && esp_timer_is_active(s_startRetryTimer) && !s_lastFail[0]) {
        snprintf(buf, len, "connecting");
        return;
    }
    /* Heap OK but client not up — retry armed / in flight (do not sticky-fail). */
    if (s_lastFail[0] && strcmp(s_lastFail, "deferred_heap") == 0) {
        snprintf(buf, len, "connecting");
        return;
    }
    snprintf(buf, len, "disconnected");
}

int mqtt_test_ping(int timeout_ms, char *errBuf, int errLen)
{
    if (errBuf && errLen > 0) {
        errBuf[0] = '\0';
    }
    if (!wifi_sta_is_connected()) {
        if (errBuf) {
            snprintf(errBuf, errLen,
                     wifi_softap_is_up()
                         ? "need home Wi-Fi (STA) — SoftAP alone cannot reach broker"
                         : "Wi-Fi not connected");
        }
        return -1;
    }
    mqttAttr_t mqtt;
    cfg_get_mqtt_attr(&mqtt);
    if (mqtt.host[0] == '\0') {
        if (errBuf) {
            snprintf(errBuf, errLen, "MQTT host empty");
        }
        return -1;
    }
    /* Already up — session check only. Do NOT publish: telemetry may hold the
     * client lock for a large preview and would wedge the httpd worker. */
    if (g_MQ.isConnected && g_MQ.client) {
        if (errBuf) {
            snprintf(errBuf, errLen, "ok → %s (session up, no publish)", g_MQ.topicUp);
        }
        return 0;
    }

    /* Transport is explicit (mqtt | mqtts) — never infer from port. */
    const bool softap = wifi_softap_is_up();
    s_testProbeActive = true;
    mqtt_clear_fail();
    wifi_softap_mqtt_user_start(); /* SoftAP web-first defer must yield to test */
    if (g_MQ.client && !g_MQ.isConnected) {
        s_reconnPending = true;
        if (s_bringupSem) {
            xSemaphoreGive(s_bringupSem);
        }
    } else {
        mqtt_start();
    }
    int waited = 0;
    while (!g_MQ.isConnected && waited < timeout_ms) {
        if (s_connectRefused && s_lastFail[0]) {
            break; /* broker answered — no point waiting out the full budget */
        }
        vTaskDelay(pdMS_TO_TICKS(100));
        waited += 100;
        /* Start may have been deferred for heap — keep trying. */
        if (!g_MQ.client && (waited % 1000) == 0) {
            mqtt_start();
        }
    }
    int rc = 0;
    if (!g_MQ.isConnected || !g_MQ.client) {
        if (errBuf) {
            if (s_lastFail[0]) {
                snprintf(errBuf, errLen, "%s → %s://%s:%d",
                         s_lastFail, mqtt_transport_str(mqtt.transport),
                         mqtt.host, mqtt.port > 0 ? mqtt.port : mqtt_default_port(mqtt.transport));
            } else {
                snprintf(errBuf, errLen, "connect timeout (%d ms) → %s://%s:%d",
                         timeout_ms, mqtt_transport_str(mqtt.transport),
                         mqtt.host, mqtt.port > 0 ? mqtt.port : mqtt_default_port(mqtt.transport));
            }
        }
        rc = -1;
        /* SoftAP + failed probe: stop so TLS/auth retries do not freeze the UI.
         * STA-only: leave client running (same as old firmware). */
        if (softap) {
            (void)mqtt_stop_wait(3000);
        }
    } else {
        /* Leave client up (incl. SoftAP) — bringup already resumed lean httpd. */
        if (errBuf) {
            snprintf(errBuf, errLen, softap
                     ? "ok → %s (%d ms; SoftAP+STA)"
                     : "ok → %s (%d ms)",
                     g_MQ.topicUp, waited);
        }
        (void)softap;
    }
    s_testProbeActive = false;
    return rc;
}

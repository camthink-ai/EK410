/**
 * @file ct_prov.c
 * @brief CT-Prov/1 SoftAP HTTP dispatcher (NeoLink-compatible).
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "evtlog.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "cJSON.h"

#include "sdkconfig.h"
#include "ct_prov.h"
#include "ct_prov_ble.h"
#include "config.h"
#include "json_guard.h"
#include "wifi.h"
#include "mqtt.h"
#include "version.h"
#define TAG "-->CTPROV"
#define CTPROV_BODY_MAX 4096
#define SCAN_PAGE_SIZE 8
#define SCAN_CACHE_TTL_US (30LL * 1000LL * 1000LL)

static SemaphoreHandle_t s_busy;
static esp_timer_handle_t s_closeTimer;
static wifi_scan_ap_t *s_scanCache;
static int s_scanCacheCount;
static int64_t s_scanCacheUs;
static volatile uint32_t s_scanCacheGen;
static uint32_t s_scanCacheStoredGen;

static void scan_cache_clear(void)
{
    free(s_scanCache);
    s_scanCache = NULL;
    s_scanCacheCount = 0;
    s_scanCacheUs = 0;
}

static void softap_touch_safe(void)
{
    wifi_softap_touch();
}

void ct_prov_softap_ssid(char *buf, int buflen)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    /* NeoLink legacy SSID: <MODEL>_<MAC6> — exact STA / base MAC suffix (no +1). */
    snprintf(buf, buflen, "EK410_%02X%02X%02X", mac[3], mac[4], mac[5]);
}

void ct_prov_ble_name(char *buf, int buflen)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    /* BLE name charset: A-Z 0-9 - only (hyphen, not underscore). */
    snprintf(buf, buflen, "EK410-%02X%02X%02X", mac[3], mac[4], mac[5]);
}

static esp_err_t send_raw_json(httpd_req_t *req, const char *json)
{
    softap_touch_safe();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

static char *make_ok(int id, const char *op_result, cJSON *data)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        cJSON_Delete(data);
        return NULL;
    }
    cJSON_AddNumberToObject(root, "id", id);
    cJSON_AddStringToObject(root, "op", op_result);
    cJSON_AddBoolToObject(root, "ok", true);
    if (data) {
        cJSON_AddItemToObject(root, "data", data);
    } else {
        cJSON_AddItemToObject(root, "data", cJSON_CreateObject());
    }
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

static char *make_err(int id, const char *op_result, const char *code, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *err = cJSON_CreateObject();
    if (!root || !err) {
        cJSON_Delete(root);
        cJSON_Delete(err);
        return NULL;
    }
    cJSON_AddNumberToObject(root, "id", id);
    cJSON_AddStringToObject(root, "op", op_result);
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(err, "code", code);
    cJSON_AddStringToObject(err, "message", message ? message : "");
    cJSON_AddItemToObject(root, "error", err);
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

static char *op_device_info(int id)
{
    devInfo_t info;
    cfg_get_dev_info(&info);
    char name[40];
    if (info.devName[0]) {
        strlcpy(name, info.devName, sizeof(name));
    } else if (info.deviceId[0]) {
        snprintf(name, sizeof(name), "EK410-%s", info.deviceId);
    } else {
        strlcpy(name, "EK410", sizeof(name));
    }

    cJSON *data = cJSON_CreateObject();
    cJSON *power = cJSON_CreateArray();
    cJSON_AddItemToArray(power, cJSON_CreateString("battery"));
    cJSON_AddStringToObject(data, "device_name", name);
    {
        char sn[FACTORY_SN_MAX + 1] = {0};
        cfg_factory_sn(sn, sizeof(sn));
        const char *serial = sn[0] ? sn
                                   : (info.deviceId[0] ? info.deviceId : info.mac);
        cJSON_AddStringToObject(data, "serial_number", serial);
    }
    {
        factoryInfo_t fact;
        cfg_get_factory_info(&fact);
        cJSON_AddStringToObject(data, "model",
                                fact.hwModel[0] ? fact.hwModel : CT_PROV_MODEL_NAME);
    }
    cJSON_AddStringToObject(data, "firmware", "v" EK410_VERSION_STRING);
    cJSON_AddItemToObject(data, "power", power);
    cJSON_AddNumberToObject(data, "protocol_version", 1);
    return make_ok(id, "device.info.get.result", data);
}

static char *op_capabilities(int id)
{
    cJSON *data = cJSON_CreateObject();
    cJSON *sections = cJSON_CreateArray();

    cJSON *wifi = cJSON_CreateObject();
    cJSON *wifi_fields = cJSON_CreateArray();
    cJSON_AddItemToArray(wifi_fields, cJSON_CreateString("ssid"));
    cJSON_AddItemToArray(wifi_fields, cJSON_CreateString("password"));
    cJSON_AddStringToObject(wifi, "name", "wifi");
    cJSON_AddStringToObject(wifi, "kind", "network");
    cJSON_AddBoolToObject(wifi, "configurable", true);
    cJSON_AddBoolToObject(wifi, "scannable", true);
    cJSON_AddItemToObject(wifi, "fields", wifi_fields);
    cJSON_AddItemToArray(sections, wifi);

    cJSON *mqtt = cJSON_CreateObject();
    cJSON *mqtt_fields = cJSON_CreateArray();
    const char *mf[] = {"enable", "host", "port", "username", "password", "tls", "qos"};
    for (size_t i = 0; i < sizeof(mf) / sizeof(mf[0]); i++) {
        cJSON_AddItemToArray(mqtt_fields, cJSON_CreateString(mf[i]));
    }
    cJSON_AddStringToObject(mqtt, "name", "mqtt");
    cJSON_AddStringToObject(mqtt, "kind", "service");
    cJSON_AddBoolToObject(mqtt, "configurable", true);
    cJSON_AddBoolToObject(mqtt, "scannable", false);
    cJSON_AddItemToObject(mqtt, "fields", mqtt_fields);
    cJSON_AddItemToArray(sections, mqtt);

    cJSON *current = cJSON_CreateObject();
    if (config_has_wifi()) {
        cJSON_AddStringToObject(current, "network", "wifi");
    } else {
        cJSON_AddNullToObject(current, "network");
    }

    cJSON_AddItemToObject(data, "sections", sections);
    cJSON_AddItemToObject(data, "current", current);
    return make_ok(id, "communication.capabilities.get.result", data);
}

static char *op_scan(int id, cJSON *req_data)
{
    const char *section = "wifi";
    const char *cursor = "";
    if (cJSON_IsObject(req_data)) {
        cJSON *s = cJSON_GetObjectItem(req_data, "section");
        if (cJSON_IsString(s) && s->valuestring[0]) {
            section = s->valuestring;
        }
        cJSON *c = cJSON_GetObjectItem(req_data, "cursor");
        if (cJSON_IsString(c) && c->valuestring) {
            cursor = c->valuestring;
        }
    }
    if (strcmp(section, "wifi") != 0) {
        return make_err(id, "communication.scan.result", "SECTION_NOT_SUPPORTED",
                        "only wifi scan is supported");
    }

    int offset = 0;
    bool has_cursor = false;
    if (cursor[0] == 'o') {
        char *endp = NULL;
        long parsed = strtol(cursor + 1, &endp, 10);
        if (endp != cursor + 1 && *endp == '\0' && parsed >= 0) {
            offset = (parsed > WIFI_SCAN_MAX) ? WIFI_SCAN_MAX : (int)parsed;
            has_cursor = true;
        }
    }

    uint32_t gen = s_scanCacheGen;
    int64_t now_us = esp_timer_get_time();
    bool cache_fresh = has_cursor && s_scanCache != NULL &&
                       s_scanCacheStoredGen == gen &&
                       (now_us - s_scanCacheUs) < SCAN_CACHE_TTL_US;
    int n = 0;
    bool clear_after = false;
    if (cache_fresh) {
        n = s_scanCacheCount;
    } else {
        if (!s_scanCache) {
            s_scanCache = heap_caps_malloc_prefer(
                WIFI_SCAN_MAX * sizeof(*s_scanCache), 2,
                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
            if (!s_scanCache) {
                return make_err(id, "communication.scan.result", "INTERNAL_ERROR", "oom");
            }
        }
        memset(s_scanCache, 0, WIFI_SCAN_MAX * sizeof(*s_scanCache));
        char err[64] = "";
        n = wifi_scan(s_scanCache, WIFI_SCAN_MAX, err, sizeof(err));
        if (n < 0) {
            scan_cache_clear();
            return make_err(id, "communication.scan.result", "INTERNAL_ERROR",
                            err[0] ? err : "scan failed");
        }
        s_scanCacheCount = n;
        s_scanCacheUs = esp_timer_get_time();
        s_scanCacheStoredGen = gen;
        if (s_scanCacheGen != gen) {
            clear_after = true;
        }
    }

    if (offset > n) {
        offset = n;
    }
    int end = offset + SCAN_PAGE_SIZE;
    if (end > n) {
        end = n;
    }
    bool more = !clear_after && (end < n);
    char next_cursor[16] = "";
    if (more) {
        snprintf(next_cursor, sizeof(next_cursor), "o%d", end);
    }

    cJSON *data = cJSON_CreateObject();
    cJSON *items = cJSON_CreateArray();
    for (int i = offset; i < end; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "network_id", s_scanCache[i].ssid);
        cJSON_AddStringToObject(it, "display_name", s_scanCache[i].ssid);
        cJSON_AddNumberToObject(it, "signal", s_scanCache[i].rssi);
        cJSON_AddItemToArray(items, it);
    }
    if (clear_after) {
        scan_cache_clear();
    }
    cJSON_AddStringToObject(data, "section", "wifi");
    cJSON_AddItemToObject(data, "items", items);
    cJSON_AddBoolToObject(data, "more", more);
    cJSON_AddStringToObject(data, "cursor", next_cursor);
    return make_ok(id, "communication.scan.result", data);
}

static int validate_wifi_section(cJSON *wifi, wifiAttr_t *out, char *err, size_t errlen)
{
    if (!cJSON_IsObject(wifi)) {
        snprintf(err, errlen, "wifi must be object");
        return -1;
    }
    cJSON *ssid = cJSON_GetObjectItem(wifi, "ssid");
    cJSON *pass = cJSON_GetObjectItem(wifi, "password");
    cJSON *bssid = cJSON_GetObjectItem(wifi, "bssid");
    if (cJSON_IsString(bssid) && bssid->valuestring[0]) {
        snprintf(err, errlen, "bssid");
        return -2; /* FIELD_NOT_SUPPORTED */
    }
    /* IEEE 802.11 SSID is up to 32 bytes; wifiAttr_t.ssid[33] holds 32 + NUL. */
    if (!cJSON_IsString(ssid) || ssid->valuestring[0] == '\0' ||
        strlen(ssid->valuestring) > 32) {
        snprintf(err, errlen, "invalid ssid");
        return -1;
    }
    const char *password = "";
    if (cJSON_IsString(pass) && pass->valuestring) {
        password = pass->valuestring;
        size_t plen = strlen(password);
        if (plen != 0 && (plen < 8 || plen > 63)) {
            snprintf(err, errlen, "invalid password length");
            return -1;
        }
    }
    if (out) {
        memset(out, 0, sizeof(*out));
        strlcpy(out->ssid, ssid->valuestring, sizeof(out->ssid));
        strlcpy(out->password, password, sizeof(out->password));
    }
    return 0;
}

static int validate_mqtt_section(cJSON *mqtt, bool *out_disable, char *err, size_t errlen)
{
    if (!cJSON_IsObject(mqtt)) {
        snprintf(err, errlen, "mqtt must be object");
        return -1;
    }
    cJSON *enable = cJSON_GetObjectItem(mqtt, "enable");
    if (cJSON_IsBool(enable) && !cJSON_IsTrue(enable)) {
        if (out_disable) {
            *out_disable = true;
        }
        return 0;
    }
    if (out_disable) {
        *out_disable = false;
    }
    cJSON *host = cJSON_GetObjectItem(mqtt, "host");
    cJSON *port = cJSON_GetObjectItem(mqtt, "port");
    cJSON *user = cJSON_GetObjectItem(mqtt, "username");
    cJSON *pass = cJSON_GetObjectItem(mqtt, "password");
    if (!cJSON_IsString(host) || host->valuestring[0] == '\0' ||
        strlen(host->valuestring) >= 64) {
        snprintf(err, errlen, "invalid host");
        return -1;
    }
    if (port && !cJSON_IsNull(port)) {
        if (!cJSON_IsNumber(port) || port->valueint <= 0 || port->valueint >= 65536) {
            snprintf(err, errlen, "invalid port");
            return -1;
        }
    }
    if (cJSON_IsString(user) && strlen(user->valuestring) >= 65) {
        snprintf(err, errlen, "username too long");
        return -1;
    }
    if (cJSON_IsString(pass) && strlen(pass->valuestring) >= 65) {
        snprintf(err, errlen, "password too long");
        return -1;
    }
    return 0;
}

static int apply_wifi_section(const wifiAttr_t *w, char *err, size_t errlen)
{
#if CONFIG_BT_NIMBLE_ENABLED
    /*
     * During BLE window, WPA associate is best-effort (C61 coex with NimBLE).
     * Always persist credentials; STA reconnects after BLE exit if needed.
     */
    if (wifi_ble_prov_is_up() || ct_prov_ble_is_up()) {
        if (cfg_set_wifi_attr(w) != ESP_OK) {
            snprintf(err, errlen, "wifi save failed");
            return -1;
        }
        ESP_LOGI(TAG, "BLE window: saved wifi ssid=%s", w->ssid);
        if (!wifi_driver_is_up()) {
            ESP_LOGW(TAG, "BLE window: Wi-Fi driver not warmed — defer associate until BLE exit");
            evtlog_event("CTPROV", "wifi saved ssid=%s early_ok=0", w->ssid);
        } else if (wifi_sta_try_connect(w->ssid, w->password, 6000)) {
            ESP_LOGI(TAG, "BLE window: early associate ok");
            evtlog_event("CTPROV", "wifi saved ssid=%s early_ok=1", w->ssid);
        } else {
            ESP_LOGW(TAG, "BLE window: associate deferred until BLE exit");
            evtlog_event("CTPROV", "wifi saved ssid=%s early_ok=0", w->ssid);
        }
        return 1;
    }
#endif

    bool ok = wifi_sta_try_connect(w->ssid, w->password, 20000);
    if (!ok) {
        snprintf(err, errlen, "wifi associate failed");
        return -3;
    }
    if (cfg_set_wifi_attr(w) != ESP_OK) {
        snprintf(err, errlen, "wifi save failed");
        return -1;
    }
    return 0;
}

static int apply_mqtt_section(cJSON *mqtt, char *err, size_t errlen)
{
    if (!cJSON_IsObject(mqtt)) {
        snprintf(err, errlen, "mqtt must be object");
        return -1;
    }
    cJSON *enable = cJSON_GetObjectItem(mqtt, "enable");
    if (cJSON_IsBool(enable) && !cJSON_IsTrue(enable)) {
        /* Stop first — only clear host when the client is actually gone. */
        if (mqtt_stop_wait(4000) != 0) {
            snprintf(err, errlen, "mqtt stop busy");
            return -4;
        }
        mqttAttr_t m;
        cfg_get_mqtt_attr(&m);
        m.host[0] = '\0';
        if (cfg_set_mqtt_attr(&m) != ESP_OK) {
            /* NVS still has the old host — bring the session back. */
            mqtt_restore_after_temp_stop();
            snprintf(err, errlen, "mqtt config save failed");
            return -3;
        }
        return 0;
    }

    cJSON *host = cJSON_GetObjectItem(mqtt, "host");
    cJSON *port = cJSON_GetObjectItem(mqtt, "port");
    cJSON *user = cJSON_GetObjectItem(mqtt, "username");
    cJSON *pass = cJSON_GetObjectItem(mqtt, "password");
    cJSON *tls = cJSON_GetObjectItem(mqtt, "tls");
    cJSON *qos = cJSON_GetObjectItem(mqtt, "qos");
    /* NeoLink may send topic / client_id / clientId — device-bound, ignore. */
    (void)cJSON_GetObjectItem(mqtt, "topic");
    (void)cJSON_GetObjectItem(mqtt, "clientId");
    (void)cJSON_GetObjectItem(mqtt, "client_id");
    if (!cJSON_IsString(host) || host->valuestring[0] == '\0' ||
        strlen(host->valuestring) >= 64) {
        snprintf(err, errlen, "invalid host");
        return -1;
    }

    mqttAttr_t *m = calloc(1, sizeof(*m));
    if (!m) {
        snprintf(err, errlen, "out of memory");
        return -3;
    }
    cfg_get_mqtt_attr(m);
    /* Absent password keeps the stored secret only for the same account:
     * never send it to a different broker or username (same as setMqttParam).
     * Decided before m is rewritten — keep big structs off BLE/httpd stacks. */
    const bool new_host = strcmp(m->host, host->valuestring) != 0;
    const bool new_account = new_host ||
                             (cJSON_IsString(user) &&
                              strcmp(m->username, user->valuestring) != 0);
    strlcpy(m->host, host->valuestring, sizeof(m->host));
    if (cJSON_IsBool(tls)) {
        m->transport = cJSON_IsTrue(tls) ? MQTT_TRANSPORT_TLS : MQTT_TRANSPORT_TCP;
        m->tlsVerify = true; /* NeoLink tls flag selects transport; keep verify on */
    }
    if (cJSON_IsNumber(port) && port->valueint > 0 && port->valueint < 65536) {
        m->port = port->valueint;
    } else {
        m->port = mqtt_default_port(m->transport);
    }
    if (cJSON_IsNumber(qos) && qos->valueint >= 0 && qos->valueint <= 2) {
        m->qos = qos->valueint;
    }
    if (cJSON_IsString(user)) {
        strlcpy(m->username, user->valuestring, sizeof(m->username));
    } else if (new_host) {
        m->username[0] = '\0';
    }
    if (cJSON_IsString(pass)) {
        strlcpy(m->password, pass->valuestring, sizeof(m->password));
    } else if (new_account) {
        m->password[0] = '\0';
    }
    {
        devInfo_t info;
        cfg_get_dev_info(&info);
        snprintf(m->clientId, sizeof(m->clientId), "ek410-%s", info.deviceId);
    }
    /* Same order as enable:false — stop first, then persist, then start.
     * Busy stop keeps old broker in NVS and on the wire. */
    const bool stopped = mqtt_is_started();
    if (stopped) {
        if (mqtt_stop_wait(4000) != 0) {
            free(m);
            snprintf(err, errlen, "mqtt stop busy");
            return -4;
        }
    }
    if (cfg_set_mqtt_attr(m) != ESP_OK) {
        free(m);
        if (stopped && wifi_sta_is_connected()) {
            mqtt_restore_after_temp_stop(); /* prior NVS broker */
        }
        snprintf(err, errlen, "mqtt config save failed");
        return -3;
    }
    free(m);
    mqtt_forget_error(); /* clear subscribe-refused latch from a prior ACL fail */
    if (wifi_sta_is_connected()) {
        mqtt_restore_after_temp_stop();
    }
    return 0;
}

static char *op_config_set(int id, cJSON *req_data, ct_prov_post_action_t *out_action)
{
    if (!cJSON_IsObject(req_data)) {
        return make_err(id, "config.set.result", "INVALID_ARGUMENT", "data must be object");
    }

    char err[64] = "";
    const char *apply = "immediate";

    /* Reject unknown top-level sections BEFORE applying anything: a request
     * that fails must not leave half of it persisted. */
    for (cJSON *child = req_data->child; child; child = child->next) {
        if (strcmp(child->string, "wifi") != 0 && strcmp(child->string, "mqtt") != 0) {
            return make_err(id, "config.set.result", "SECTION_NOT_SUPPORTED", child->string);
        }
    }

    cJSON *wifi = cJSON_GetObjectItem(req_data, "wifi");
    cJSON *mqtt = cJSON_GetObjectItem(req_data, "mqtt");
    if (!wifi && !mqtt) {
        return make_err(id, "config.set.result", "INVALID_ARGUMENT", "no sections");
    }

    /* Validate ALL sections before mutating Wi-Fi or NVS so invalid mqtt
     * parameters never leave a half-applied request or trigger rollback. */
    wifiAttr_t wifi_cand = {0};
    if (wifi) {
        int rc = validate_wifi_section(wifi, &wifi_cand, err, sizeof(err));
        if (rc == -2) {
            return make_err(id, "config.set.result", "FIELD_NOT_SUPPORTED", err);
        }
        if (rc < 0) {
            return make_err(id, "config.set.result", "INVALID_ARGUMENT", err);
        }
    }
    bool mqtt_disable = false;
    if (mqtt) {
        if (validate_mqtt_section(mqtt, &mqtt_disable, err, sizeof(err)) != 0) {
            return make_err(id, "config.set.result", "INVALID_ARGUMENT", err);
        }
    }

    cJSON *stored = cJSON_CreateArray();
    /* wifi+mqtt in one request: snapshot Wi-Fi so a runtime mqtt failure can
     * roll NVS back — otherwise ok:false still left the new SSID persisted. */
    wifiAttr_t wifi_prev = {0};
    const bool both = (wifi != NULL && mqtt != NULL);
    bool wifi_applied = false;
    if (both) {
        cfg_get_wifi_attr(&wifi_prev);
    }

    if (wifi) {
        int rc = apply_wifi_section(&wifi_cand, err, sizeof(err));
        if (rc == -2) {
            cJSON_Delete(stored);
            return make_err(id, "config.set.result", "FIELD_NOT_SUPPORTED", err);
        }
        if (rc < 0) {
            cJSON_Delete(stored);
            return make_err(id, "config.set.result",
                            rc == -3 ? "STORAGE_FAILED" : "INVALID_ARGUMENT", err);
        }
        wifi_applied = true;
        cJSON_AddItemToArray(stored, cJSON_CreateString("wifi"));
        apply = "reconnect";
    }

    bool mqtt_stored = false;
    if (mqtt) {
        int rc = apply_mqtt_section(mqtt, err, sizeof(err));
        if (rc != 0) {
            if (both && wifi_applied) {
                ESP_LOGW(TAG, "mqtt failed after wifi — restoring previous wifi NVS");
                (void)cfg_set_wifi_attr(&wifi_prev);
                if (wifi_ble_prov_is_up() || ct_prov_ble_is_up()) {
                    wifi_sta_disconnect_and_clear();
                } else if (wifi_prev.ssid[0]) {
                    (void)wifi_sta_reconnect_saved(0);
                } else {
                    wifi_sta_disconnect_and_clear();
                }
            }
            cJSON_Delete(stored);
            const char *code = "INVALID_ARGUMENT";
            if (rc == -2) {
                code = "FIELD_NOT_SUPPORTED";
            } else if (rc == -4) {
                code = "RESOURCE_BUSY";
            } else if (rc == -3) {
                code = "STORAGE_FAILED";
            }
            return make_err(id, "config.set.result", code, err);
        }
        mqtt_stored = true;
        cJSON_AddItemToArray(stored, cJSON_CreateString("mqtt"));
    }

    if (cJSON_GetArraySize(stored) == 0) {
        cJSON_Delete(stored);
        return make_err(id, "config.set.result", "INVALID_ARGUMENT", "no sections");
    }

    cJSON *data = cJSON_CreateObject();
    cJSON_AddItemToObject(data, "stored", stored);
    cJSON_AddStringToObject(data, "apply", apply);

    /* Never close BLE here — report a post-action so ct_prov_ble closes only
     * AFTER the indication response has been transmitted. */
    if (out_action && (wifi_ble_prov_is_up() || ct_prov_ble_is_up())) {
        const bool mqtt_enabled_stored = mqtt_stored && !mqtt_disable;
        if (wifi_applied && mqtt_enabled_stored) {
            *out_action = CT_PROV_POST_PROVISION_COMPLETE;
        } else if (mqtt_enabled_stored) {
            *out_action = CT_PROV_POST_MQTT_SAVED;
        } else if (wifi_applied) {
            *out_action = CT_PROV_POST_WIFI_SAVED;
        }
    }

    return make_ok(id, "config.set.result", data);
}

static char *op_config_get(int id, cJSON *req_data)
{
    (void)req_data;
    wifiAttr_t w;
    mqttAttr_t m;
    cfg_get_wifi_attr(&w);
    cfg_get_mqtt_attr(&m);

    cJSON *data = cJSON_CreateObject();
    if (w.ssid[0]) {
        cJSON *wifi = cJSON_CreateObject();
        cJSON_AddStringToObject(wifi, "ssid", w.ssid);
        /* Password is write-only; omit on get. */
        cJSON_AddItemToObject(data, "wifi", wifi);
    }
    if (m.host[0]) {
        cJSON *mqtt = cJSON_CreateObject();
        cJSON_AddBoolToObject(mqtt, "enable", true);
        cJSON_AddStringToObject(mqtt, "host", m.host);
        cJSON_AddNumberToObject(mqtt, "port", m.port);
        cJSON_AddBoolToObject(mqtt, "tls", m.transport == MQTT_TRANSPORT_TLS);
        cJSON_AddNumberToObject(mqtt, "qos", m.qos);
        if (m.username[0]) {
            cJSON_AddStringToObject(mqtt, "username", m.username);
        }
        cJSON_AddItemToObject(data, "mqtt", mqtt);
    }
    return make_ok(id, "config.get.result", data);
}

static void ct_close_timer_cb(void *arg)
{
    (void)arg;
    wifi_softap_close_bg();
}

static bool schedule_prov_close(int delay_ms)
{
    if (delay_ms < 200) {
        delay_ms = 200;
    }
    if (!s_closeTimer) {
        const esp_timer_create_args_t args = {
            .callback = ct_close_timer_cb,
            .arg = NULL,
            .name = "ct_close",
        };
        if (esp_timer_create(&args, &s_closeTimer) != ESP_OK) {
            return false;
        }
    } else {
        (void)esp_timer_stop(s_closeTimer);
    }
    if (esp_timer_start_once(s_closeTimer, (uint64_t)delay_ms * 1000ULL) != ESP_OK) {
        return false;
    }
    return true;
}

void ct_prov_on_prov_closed(void)
{
    s_scanCacheGen++;
    if (s_closeTimer) {
        (void)esp_timer_stop(s_closeTimer);
    }
    if (s_busy && xSemaphoreTake(s_busy, pdMS_TO_TICKS(200)) == pdTRUE) {
        scan_cache_clear();
        xSemaphoreGive(s_busy);
    }
}

static char *op_session_close(int id, ct_prov_post_action_t *out_action)
{
    /* Transport closes BLE/SoftAP only AFTER transmitting this response. */
    if (out_action) {
        *out_action = CT_PROV_POST_CLOSE_SESSION;
    }
    return make_ok(id, "session.close.result", NULL);
}

static char *dispatch(int id, const char *op, cJSON *data, ct_prov_post_action_t *out_action)
{
    if (strcmp(op, "device.info.get") == 0) {
        return op_device_info(id);
    }
    if (strcmp(op, "communication.capabilities.get") == 0) {
        return op_capabilities(id);
    }
    if (strcmp(op, "communication.scan") == 0) {
        return op_scan(id, data);
    }
    if (strcmp(op, "config.set") == 0) {
        return op_config_set(id, data, out_action);
    }
    if (strcmp(op, "config.get") == 0) {
        return op_config_get(id, data);
    }
    if (strcmp(op, "session.close") == 0) {
        return op_session_close(id, out_action);
    }
    char result_op[96];
    snprintf(result_op, sizeof(result_op), "%s.result", op);
    return make_err(id, result_op, "UNSUPPORTED_OPERATION", op);
}

esp_err_t ct_prov_handle_json_ex(const char *body, int len, char **out_json,
                                 ct_prov_post_action_t *out_action)
{
    if (out_json) {
        *out_json = NULL;
    }
    if (out_action) {
        *out_action = CT_PROV_POST_NONE;
    }
    if (!body || len <= 0 || len > CTPROV_BODY_MAX || !out_json) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Reject UTF-8 BOM (NeoLink envelope rules). */
    if (len >= 3 && (uint8_t)body[0] == 0xEF && (uint8_t)body[1] == 0xBB &&
        (uint8_t)body[2] == 0xBF) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_busy) {
        s_busy = xSemaphoreCreateMutex();
    }
    if (!s_busy) {
        return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(s_busy, 0) != pdTRUE) {
        *out_json = make_err(0, "protocol.error.result", "BUSY",
                             "another request in flight");
        return ESP_ERR_INVALID_STATE;
    }

    softap_touch_safe();

    cJSON *root = json_guard_parse_len(body, (size_t)len);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        xSemaphoreGive(s_busy);
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *jid = cJSON_GetObjectItem(root, "id");
    cJSON *jop = cJSON_GetObjectItem(root, "op");
    cJSON *jdata = cJSON_GetObjectItem(root, "data");
    if (!cJSON_IsNumber(jid) || jid->valuedouble != (double)(int)jid->valuedouble ||
        jid->valueint < 0 || !cJSON_IsString(jop) || jop->valuestring[0] == '\0' ||
        !cJSON_IsObject(jdata)) {
        cJSON_Delete(root);
        xSemaphoreGive(s_busy);
        return ESP_ERR_INVALID_ARG;
    }

    int id = jid->valueint;
    const char *op = jop->valuestring;
    ct_prov_post_action_t action = CT_PROV_POST_NONE;
    char *resp = dispatch(id, op, jdata, &action);
    cJSON_Delete(root);
    xSemaphoreGive(s_busy);

    if (!resp) {
        return ESP_ERR_NO_MEM;
    }
    *out_json = resp;
    if (out_action) {
        *out_action = action;
    }
    return ESP_OK;
}

esp_err_t ct_prov_handle_json(const char *body, int len, char **out_json)
{
    return ct_prov_handle_json_ex(body, len, out_json, NULL);
}

esp_err_t ct_prov_http_handle(httpd_req_t *req)
{
    softap_touch_safe();

    int total = req->content_len;
    if (total <= 0 || total > CTPROV_BODY_MAX) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_send(req, NULL, 0);
    }

    char *body = malloc((size_t)total + 1);
    if (!body) {
        return ESP_FAIL;
    }
    int received = 0;
    while (received < total) {
        int got = httpd_req_recv(req, body + received, total - received);
        if (got <= 0) {
            free(body);
            return ESP_FAIL;
        }
        received += got;
    }
    body[total] = '\0';

    char *resp = NULL;
    ct_prov_post_action_t post_action = CT_PROV_POST_NONE;
    esp_err_t hr = ct_prov_handle_json_ex(body, total, &resp, &post_action);
    free(body);

    if (hr == ESP_ERR_INVALID_ARG) {
        free(resp);
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_send(req, NULL, 0);
    }
    if (hr == ESP_ERR_INVALID_STATE) {
        httpd_resp_set_status(req, "400 Bad Request");
        if (!resp) {
            return send_raw_json(req, "{\"id\":0,\"op\":\"error.result\",\"ok\":false,"
                                      "\"error\":{\"code\":\"BUSY\",\"message\":\"busy\"}}");
        }
        esp_err_t r = send_raw_json(req, resp);
        free(resp);
        return r;
    }
    if (hr != ESP_OK || !resp) {
        free(resp);
        return ESP_FAIL;
    }
    esp_err_t r = send_raw_json(req, resp);
    free(resp);
    if (post_action == CT_PROV_POST_CLOSE_SESSION && wifi_softap_is_up()) {
        if (!schedule_prov_close(600)) {
            wifi_softap_close_bg();
        }
    }
    return r;
}

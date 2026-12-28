/**
 * @file http.c
 * @brief Web config UI + REST API, CamThink /api/v1 conventions.
 *
 * GET  /                          embedded single-page config UI
 * GET  /api/v1/system/getDevInfo
 * POST /api/v1/system/setDevInfo          {devName}
 * POST /api/v1/system/setFactoryInfo      {sn,pn,hwVer,hwModel,country,mac,overwrite?}
 * POST /api/v1/system/setDevReset
 * POST /api/v1/system/setDevFactory
 * GET/POST /api/v1/network/getWifiParam | setWifiParam {ssid,password}
 * GET  /api/v1/network/scanWifi           {aps:[{ssid,rssi,secure,authmode}]}
 * GET/POST /api/v1/network/getMqttParam | setMqttParam
 *        {host,port,transport:"mqtt"|"mqtts",clientId,qos,username,password,
 *         tlsVerify,caPem}
 * POST /api/v1/display/renderText         {text,color,bg,scale}
 * POST /api/v1/display/testPattern
 * POST /api/v1/network/testMqtt           probe connect + publish ping
 * POST /api/v1/network/closeSoftAp        exit config / close SoftAP
 * POST /api/v1/display/renderCanvas       {bg,items[]}
 * POST /api/v1/display/displayUrl         {url}  device-side fetch + decode
 * POST /api/v1/display/proxyImage         {url}  STA fetch → raw image bytes (SoftAP preview)
 * GET  /api/v1/display/getLastFrameMeta   {present,seq,source,savedUs,bytes,crc32}
 * GET  /api/v1/display/lastFrame          raw 960000-byte native 4bpp frame
 * GET/POST /api/v1/system/getPowerParam | setPowerParam
 *        {mode:always|cycle|hibernate, sleepMin, wakeSec, wakeUrl,
 *         imageQuality:"quality"|"speed"}
 * POST /api/v1/system/sleepNow            deep sleep (MAIN wakes; cycle also timer)
 * GET  /api/v1/system/getEventLogMeta     {present,bytes,seq,capBytes,keepDays,timeOk}
 * GET  /api/v1/system/eventLog            text/plain download (critical events)
 * POST /api/v1/system/clearEventLog
 * POST /api/v1/system/setDevUpgrade          {url:"https://…"} HTTPS OTA
 * POST /api/v1/system/uploadFirmware         raw application/octet-stream .bin
 *
 * Handlers return the data JSON directly (no envelope), like lowpower_camera.
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <unistd.h>
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "cJSON.h"

#include "http.h"
#include "http_auth.h"
#include "json_guard.h"
#include "config.h"
#include "wifi.h"
#include "mqtt.h"
#include "app_epd.h"
#include "canvas.h"
#include "battery.h"
#include "ota.h"
#include "sleep.h"
#include "led.h"
#include "last_frame.h"
#include "evtlog.h"
#include "ct_prov.h"
#include "www_html.h"

#define TAG "-->HTTP"

static void softap_touch(void)
{
    wifi_softap_touch();
}

static esp_err_t send_json_opts(httpd_req_t *req, const char *str, bool touch)
{
    if (touch) {
        softap_touch();
    }
    /* cJSON_Print returns NULL on OOM — never strlen(NULL). */
    if (!str) {
        str = "{\"code\":1,\"msg\":\"out of memory\"}";
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, str);
}

static esp_err_t send_json(httpd_req_t *req, const char *str)
{
    return send_json_opts(req, str, true);
}

static esp_err_t send_err_opts(httpd_req_t *req, const char *msg, bool touch)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj) {
        return send_json_opts(req, "{\"code\":1,\"msg\":\"error\"}", touch);
    }
    cJSON_AddNumberToObject(obj, "code", 1);
    cJSON_AddStringToObject(obj, "msg", msg ? msg : "error");
    char *str = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    esp_err_t res = send_json_opts(req, str ? str : "{\"code\":1,\"msg\":\"error\"}", touch);
    cJSON_free(str);
    return res;
}

static esp_err_t send_err(httpd_req_t *req, const char *msg)
{
    return send_err_opts(req, msg, true);
}

static esp_err_t send_err_notouch(httpd_req_t *req, const char *msg)
{
    return send_err_opts(req, msg, false);
}

static char *read_body(httpd_req_t *req);

/* Smallest free stack ever seen (bytes) for the tasks this firmware runs on
 * its tightest budgets. Looked up by name through xTaskGetHandle(), so no
 * task-list buffer is needed on the httpd stack. */
static void add_stack_min(cJSON *obj)
{
    static const char *const kTasks[] = {
        "httpd",     "mqtt_task", "mqtt_cmd", "mqtt_up",  "sys_evt",
        "esp_timer", "epd_render", "button", "ct_ble",   "wifi",
        "nimble_host", "led",
    };
    cJSON *sm = cJSON_AddObjectToObject(obj, "stackMin");
    if (!sm) {
        return;
    }
    for (size_t i = 0; i < sizeof(kTasks) / sizeof(kTasks[0]); i++) {
        TaskHandle_t h = xTaskGetHandle(kTasks[i]);
        if (h) {
            cJSON_AddNumberToObject(sm, kTasks[i], uxTaskGetStackHighWaterMark(h));
        }
    }
}

static char *read_body(httpd_req_t *req)
{
    softap_touch();
    int total = req->content_len;
    /* Canvas JSON with many layers can exceed 4KB. */
    if (total <= 0 || total > 16384) {
        return NULL;
    }
    char *body = malloc(total + 1);
    if (!body) {
        return NULL;
    }
    int received = 0;
    while (received < total) {
        int got = httpd_req_recv(req, body + received, total - received);
        if (got <= 0) {
            free(body);
            return NULL;
        }
        received += got;
    }
    body[total] = 0;
    return body;
}

/* ---------- system ---------- */

static esp_err_t get_dev_info_handle(httpd_req_t *req)
{
    devInfo_t info;
    wifiAttr_t wifi;
    char ip[20] = "";
    cfg_get_dev_info(&info);
    cfg_get_wifi_attr(&wifi);
    wifi_get_ip_str(ip, sizeof(ip));

    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "devName", info.devName);
    cJSON_AddStringToObject(obj, "devMac", info.mac);
    cJSON_AddStringToObject(obj, "deviceId", info.deviceId);
    {
        factoryInfo_t fact;
        cfg_get_factory_info(&fact);
        cJSON_AddStringToObject(obj, "sn", fact.sn);
        cJSON_AddStringToObject(obj, "pn", fact.pn);
        cJSON_AddStringToObject(obj, "hwVer", fact.hwVer);
        cJSON_AddStringToObject(obj, "hwModel", fact.hwModel);
        cJSON_AddStringToObject(obj, "country", fact.country);
        cJSON_AddStringToObject(obj, "customMac", fact.mac);
    }
    {
        char apSsid[33] = {0};
        wifi_get_ap_ssid(apSsid, sizeof(apSsid));
        cJSON_AddStringToObject(obj, "softApSsid", apSsid);
    }
    cJSON_AddStringToObject(obj, "fwVersion", info.fwVersion);
    cJSON_AddStringToObject(obj, "panel", info.panel);
    cJSON_AddStringToObject(obj, "ip", ip);
    cJSON_AddBoolToObject(obj, "wifiConnected", wifi_sta_is_connected());
    cJSON_AddStringToObject(obj, "wifiState", wifi_sta_state_str());
    cJSON_AddStringToObject(obj, "wifiSsid", wifi.ssid);
    cJSON_AddBoolToObject(obj, "mqttConnected",
                          mqtt_is_connected() && wifi_sta_is_connected());
    cJSON_AddBoolToObject(obj, "mqttStarted", mqtt_is_started());
    cJSON_AddBoolToObject(obj, "mqttInfraOk", mqtt_infra_ok());
    {
        char mqReason[32];
        mqtt_status_detail(mqReason, sizeof(mqReason));
        cJSON_AddStringToObject(obj, "mqttReason", mqReason);
    }
    {
        const char *le = mqtt_last_error();
        if (le && le[0]) {
            cJSON_AddStringToObject(obj, "mqttLastError", le);
        }
    }
    cJSON_AddBoolToObject(obj, "httpServerUp", http_server_is_up());
    cJSON_AddBoolToObject(obj, "softapUp", wifi_softap_is_up());
    cJSON_AddBoolToObject(obj, "bleProvUp", wifi_ble_prov_is_up());
    cJSON_AddBoolToObject(obj, "authConfigured", cfg_auth_configured());
    cJSON_AddBoolToObject(obj, "lanHttpEnabled", cfg_lan_http_enabled());
    /* Single image always includes NimBLE CT-Prov (XOR with SoftAP). */
    cJSON_AddBoolToObject(obj, "bleSkuAvailable", true);
    {
        const char *pe = wifi_last_error();
        if (pe && pe[0]) {
            cJSON_AddStringToObject(obj, "provError", pe);
        }
    }
    cJSON_AddStringToObject(obj, "projectName", ota_running_project_name());
    cJSON_AddBoolToObject(obj, "provisioned", config_is_provisioned());
    cJSON_AddBoolToObject(obj, "panelOk", app_epd_panel_ok());
    cJSON_AddBoolToObject(obj, "displayBusy", app_epd_display_busy());
    cJSON_AddBoolToObject(obj, "lastDisplayOk", app_epd_last_display_ok());
    {
        evtlog_meta_t em;
        evtlog_get_meta(&em);
        cJSON_AddBoolToObject(obj, "evtLogPresent", em.present);
        cJSON_AddNumberToObject(obj, "evtLogBytes", em.bytes);
    }
    cJSON_AddBoolToObject(obj, "softApPassCustom", cfg_softap_pass_is_custom());
    if (wifi_softap_is_up()) {
        char ap_pass[CFG_SOFTAP_PASS_MAX + 2] = {0};
        cfg_get_softap_pass(ap_pass, sizeof(ap_pass));
        cJSON_AddStringToObject(obj, "softApPass", ap_pass);
        memset(ap_pass, 0, sizeof(ap_pass));
    }
    cJSON_AddNumberToObject(obj, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    int batMv = battery_read_mv();
    cJSON_AddBoolToObject(obj, "batterySense", batMv >= 0);
    if (batMv >= 0) {
        cJSON_AddNumberToObject(obj, "batteryMv", batMv);
        cJSON_AddNumberToObject(obj, "batteryPercent", battery_soc_from_mv(batMv));
    }
    char running[16];
    bool pendingRollback = false;
    ota_get_status(running, sizeof(running), &pendingRollback);
    cJSON_AddStringToObject(obj, "otaPartition", running);
    cJSON_AddBoolToObject(obj, "otaPendingVerify", pendingRollback);
    /* A URL OTA POST returns before its download: the web UI polls these. */
    cJSON_AddStringToObject(obj, "otaState", ota_state_str());
    if (ota_last_error()[0]) {
        cJSON_AddStringToObject(obj, "otaError", ota_last_error());
    }
    powerAttr_t p;
    cfg_get_power_attr(&p);
    cJSON_AddStringToObject(obj, "powerMode", power_mode_str(p.mode));
    cJSON_AddNumberToObject(obj, "sleepMin", p.sleepMin);
    cJSON_AddNumberToObject(obj, "wakeSec", p.wakeSec);
    char *str = cJSON_PrintUnformatted(obj);
    esp_err_t res = send_json(req, str);
    cJSON_free(str);
    cJSON_Delete(obj);
    return res;
}

/* Field diagnostics, polled on demand: heap headroom and, per long-lived
 * task, the smallest amount of stack ever left. Deliberately NOT part of
 * getDevInfo — the web UI polls that every few seconds. */
static esp_err_t get_diag_handle(httpd_req_t *req)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj) {
        return send_err(req, "oom");
    }
    cJSON *heap = cJSON_AddObjectToObject(obj, "heap");
    if (heap) {
        cJSON_AddNumberToObject(heap, "free", esp_get_free_heap_size());
        cJSON_AddNumberToObject(heap, "minFree", esp_get_minimum_free_heap_size());
        cJSON_AddNumberToObject(heap, "freeInt",
                                 heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        cJSON_AddNumberToObject(heap, "minFreeInt",
                                 heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
        cJSON_AddNumberToObject(heap, "largestInt",
                                 heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        cJSON_AddNumberToObject(heap, "freeSpiram",
                                 heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        cJSON_AddNumberToObject(heap, "largestSpiram",
                                 heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    }
    add_stack_min(obj);
    char *str = cJSON_PrintUnformatted(obj);
    esp_err_t res = send_json(req, str);
    cJSON_free(str);
    cJSON_Delete(obj);
    return res;
}

static esp_err_t set_dev_info_handle(httpd_req_t *req)
{
    char *body = read_body(req);
    if (!body) {
        return send_err(req, "bad body");
    }
    cJSON *root = json_guard_parse(body);
    free(body);
    cJSON *name = root ? cJSON_GetObjectItem(root, "devName") : NULL;
    if (!cJSON_IsString(name) || name->valuestring[0] == '\0') {
        cJSON_Delete(root);
        return send_err(req, "missing devName");
    }
    /* Stored in a 33-byte field: reject instead of saving an unreadable name. */
    esp_err_t err = cfg_set_dev_name(name->valuestring);
    cJSON_Delete(root);
    if (err != ESP_OK) {
        return send_err(req, err == ESP_ERR_INVALID_ARG ? "devName too long (max 32 bytes)"
                                                        : "devName save failed");
    }
    return send_json(req, "{\"code\":0,\"msg\":\"ok\"}");
}

/* Line burn-in: SN / hw fields in NVS "factory" (survives setDevFactory).
 * SN is write-once; overwrite=true is accepted only while SoftAP is up. */
static esp_err_t set_factory_info_handle(httpd_req_t *req)
{
    char *body = read_body(req);
    if (!body) {
        return send_err(req, "bad body");
    }
    cJSON *root = json_guard_parse(body);
    free(body);
    if (!root) {
        return send_err(req, "bad json");
    }

    factoryInfo_t fact = {0};
    bool any = false;
    bool bad_len = false;
    bool clear_mac = false;
    bool has_mac = false;
    cJSON *j;
    j = cJSON_GetObjectItem(root, "sn");
    if (cJSON_IsString(j) && j->valuestring && j->valuestring[0]) {
        if (strlen(j->valuestring) > FACTORY_SN_MAX) {
            bad_len = true;
        } else {
            strlcpy(fact.sn, j->valuestring, sizeof(fact.sn));
            any = true;
        }
    }
    j = cJSON_GetObjectItem(root, "pn");
    if (cJSON_IsString(j) && j->valuestring && j->valuestring[0]) {
        if (strlen(j->valuestring) > FACTORY_PN_MAX) {
            bad_len = true;
        } else {
            strlcpy(fact.pn, j->valuestring, sizeof(fact.pn));
            any = true;
        }
    }
    j = cJSON_GetObjectItem(root, "hwVer");
    if (cJSON_IsString(j) && j->valuestring && j->valuestring[0]) {
        if (strlen(j->valuestring) > FACTORY_HW_MAX) {
            bad_len = true;
        } else {
            strlcpy(fact.hwVer, j->valuestring, sizeof(fact.hwVer));
            any = true;
        }
    }
    j = cJSON_GetObjectItem(root, "hwModel");
    if (cJSON_IsString(j) && j->valuestring && j->valuestring[0]) {
        if (strlen(j->valuestring) > FACTORY_MODEL_MAX) {
            bad_len = true;
        } else {
            strlcpy(fact.hwModel, j->valuestring, sizeof(fact.hwModel));
            any = true;
        }
    }
    j = cJSON_GetObjectItem(root, "country");
    if (cJSON_IsString(j) && j->valuestring && j->valuestring[0]) {
        if (strlen(j->valuestring) > FACTORY_COUNTRY_MAX) {
            bad_len = true;
        } else {
            strlcpy(fact.country, j->valuestring, sizeof(fact.country));
            any = true;
        }
    }
    j = cJSON_GetObjectItem(root, "mac");
    if (cJSON_IsString(j) && j->valuestring) {
        has_mac = true;
        if (j->valuestring[0] == '\0') {
            clear_mac = true;
            any = true;
        } else if (!factory_parse_mac(j->valuestring, NULL, fact.mac)) {
            bad_len = true;
        } else {
            any = true;
        }
    }
    bool overwrite = cJSON_IsTrue(cJSON_GetObjectItem(root, "overwrite"));
    cJSON_Delete(root);

    if (bad_len) {
        return send_err(req, "bad factory field (printable ASCII, length, or unicast MAC)");
    }
    if (!any) {
        return send_err(req, "need sn, pn, hwVer, hwModel, country, or mac");
    }
    if ((overwrite || has_mac) && !wifi_softap_is_up()) {
        return send_err(req, "overwrite / mac update only while SoftAP is up");
    }

    if (fact.sn[0] || fact.pn[0] || fact.hwVer[0] || fact.hwModel[0] ||
        fact.country[0] || fact.mac[0]) {
        esp_err_t err = cfg_set_factory_info(&fact, overwrite);
        if (err == ESP_ERR_INVALID_ARG) {
            return send_err(req, "bad factory field (printable ASCII, length, or unicast MAC)");
        }
        if (err == ESP_ERR_INVALID_STATE) {
            return send_err(req, "sn already set (SoftAP + overwrite to replace)");
        }
        if (err != ESP_OK) {
            return send_err(req, "factory info save failed");
        }
    }
    if (clear_mac) {
        if (cfg_clear_factory_mac() != ESP_OK) {
            return send_err(req, "factory mac clear failed");
        }
    }
    return send_json(req, "{\"code\":0,\"msg\":\"ok\"}");
}

static esp_err_t set_dev_reset_handle(httpd_req_t *req)
{
    send_json(req, "{\"code\":0,\"msg\":\"rebooting\"}");
    (void)app_epd_wait_idle(3000);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
    return ESP_OK; /* unreachable */
}

static esp_err_t set_dev_factory_handle(httpd_req_t *req)
{
    esp_err_t err = cfg_factory_reset();
    if (err != ESP_OK) {
        return send_err(req, "factory reset failed");
    }
    send_json(req, "{\"code\":0,\"msg\":\"factory reset, rebooting\"}");
    (void)app_epd_wait_idle(3000);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
    return ESP_OK; /* unreachable */
}

/* ---------- network ---------- */

static esp_err_t get_wifi_param_handle(httpd_req_t *req)
{
    wifiAttr_t wifi;
    char ip[16] = { 0 };
    cfg_get_wifi_attr(&wifi);
    wifi_get_ip_str(ip, sizeof(ip));
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "ssid", wifi.ssid);
    cJSON_AddBoolToObject(obj, "hasPassword", wifi.password[0] != '\0');
    cJSON_AddBoolToObject(obj, "isConnected", wifi_sta_is_connected());
    cJSON_AddStringToObject(obj, "state", wifi_sta_state_str());
    cJSON_AddStringToObject(obj, "ip", ip);
    char *str = cJSON_PrintUnformatted(obj);
    esp_err_t res = send_json(req, str);
    cJSON_free(str);
    cJSON_Delete(obj);
    return res;
}

static esp_err_t scan_wifi_handle(httpd_req_t *req)
{
    softap_touch();
    wifi_scan_ap_t *aps = calloc(WIFI_SCAN_MAX, sizeof(*aps));
    if (!aps) {
        return send_err(req, "oom");
    }
    char err[64] = "";
    int n = wifi_scan(aps, WIFI_SCAN_MAX, err, sizeof(err));
    if (n < 0) {
        free(aps);
        return send_err(req, err[0] ? err : "scan failed");
    }
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "code", 0);
    cJSON *arr = cJSON_AddArrayToObject(obj, "aps");
    for (int i = 0; i < n; i++) {
        cJSON *ap = cJSON_CreateObject();
        cJSON_AddStringToObject(ap, "ssid", aps[i].ssid);
        cJSON_AddNumberToObject(ap, "rssi", aps[i].rssi);
        cJSON_AddBoolToObject(ap, "secure", aps[i].secure);
        cJSON_AddNumberToObject(ap, "authmode", aps[i].authmode);
        cJSON_AddItemToArray(arr, ap);
    }
    free(aps);
    cJSON_AddNumberToObject(obj, "count", n);
    char *str = cJSON_PrintUnformatted(obj);
    esp_err_t res = send_json(req, str);
    cJSON_free(str);
    cJSON_Delete(obj);
    return res;
}

static esp_err_t set_wifi_param_handle(httpd_req_t *req)
{
    char *body = read_body(req);
    if (!body) {
        return send_err(req, "bad body");
    }
    cJSON *root = json_guard_parse(body);
    free(body);
    cJSON *ssid = root ? cJSON_GetObjectItem(root, "ssid") : NULL;
    cJSON *pass = root ? cJSON_GetObjectItem(root, "password") : NULL;
    if (!cJSON_IsString(ssid) || ssid->valuestring[0] == '\0') {
        cJSON_Delete(root);
        return send_err(req, "missing ssid");
    }
    /* IEEE 802.11 SSID is ≤32 bytes; wifiAttr_t.ssid[33] holds 32 + NUL. */
    if (strlen(ssid->valuestring) > 32) {
        cJSON_Delete(root);
        return send_err(req, "ssid too long (max 32)");
    }

    wifiAttr_t candidate;
    memset(&candidate, 0, sizeof(candidate));
    strlcpy(candidate.ssid, ssid->valuestring, sizeof(candidate.ssid));
    if (cJSON_IsString(pass)) {
        /* Explicit password — empty string means open network (do not refill). */
        size_t plen = strlen(pass->valuestring);
        if (plen != 0 && (plen < 8 || plen > 63)) {
            cJSON_Delete(root);
            return send_err(req, "password must be 8-63 chars");
        }
        strlcpy(candidate.password, pass->valuestring, sizeof(candidate.password));
    } else {
        /* Omitted password → reuse NVS secret when SSID matches. */
        wifiAttr_t saved;
        cfg_get_wifi_attr(&saved);
        if (strcmp(saved.ssid, candidate.ssid) == 0 && saved.password[0] != '\0') {
            strlcpy(candidate.password, saved.password, sizeof(candidate.password));
        }
    }
    cJSON_Delete(root);

    wifi_softap_touch();
    bool ok = wifi_sta_try_connect(candidate.ssid, candidate.password, 20000);
    if (!ok) {
        /* try_connect already restored saved network or cleared unsaved STA. */
        return send_err(req, "connect failed");
    }

    if (cfg_set_wifi_attr(&candidate) != ESP_OK) {
        return send_err(req, "wifi save failed");
    }

    char ip[16] = { 0 };
    wifi_get_ip_str(ip, sizeof(ip));
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "code", 0);
    cJSON_AddBoolToObject(obj, "connected", true);
    cJSON_AddStringToObject(obj, "ssid", candidate.ssid);
    cJSON_AddStringToObject(obj, "ip", ip);
    cJSON_AddStringToObject(obj, "state", wifi_sta_state_str());
    cJSON_AddStringToObject(obj, "msg", "connected");
    char *str = cJSON_PrintUnformatted(obj);
    esp_err_t res = send_json(req, str);
    cJSON_free(str);
    cJSON_Delete(obj);
    return res;
}

static esp_err_t get_mqtt_param_handle(httpd_req_t *req)
{
    mqttAttr_t mqtt;
    cfg_get_mqtt_attr(&mqtt);
    devInfo_t info;
    cfg_get_dev_info(&info);
    char topicUp[96], topicDown[96];
    const char *did = info.deviceId[0] ? info.deviceId : "unknown";
    snprintf(topicUp, sizeof(topicUp), "device/ek410_Eink/%s/uplink", did);
    snprintf(topicDown, sizeof(topicDown), "device/ek410_Eink/%s/downlink", did);

    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "host", mqtt.host);
    cJSON_AddNumberToObject(obj, "port", mqtt.port);
    cJSON_AddStringToObject(obj, "transport", mqtt_transport_str(mqtt.transport));
    cJSON_AddBoolToObject(obj, "tls", mqtt.transport == MQTT_TRANSPORT_TLS);
    cJSON_AddBoolToObject(obj, "tlsVerify", mqtt.tlsVerify);
    cJSON_AddStringToObject(obj, "caPem", cfg_mqtt_ca_pem());
    cJSON_AddStringToObject(obj, "clientId", mqtt.clientId);
    cJSON_AddNumberToObject(obj, "qos", mqtt.qos);
    cJSON_AddStringToObject(obj, "username", mqtt.username);
    /* Secret is write-only like the Wi-Fi password: a blank field on save
     * means "unchanged" (see setMqttParam). */
    cJSON_AddBoolToObject(obj, "hasPassword", mqtt.password[0] != '\0');
    cJSON_AddStringToObject(obj, "topicUp", topicUp);
    cJSON_AddStringToObject(obj, "topicDown", topicDown);
    cJSON_AddNumberToObject(obj, "keepalive_s", 30);
    cJSON_AddNumberToObject(obj, "heartbeat_s", 30);
    /* Match getDevInfo: require STA so LAN UI cannot show MQTT up while Wi‑Fi is down. */
    cJSON_AddBoolToObject(obj, "connected",
                          mqtt_is_connected() && wifi_sta_is_connected());
    char *str = cJSON_PrintUnformatted(obj);
    esp_err_t res = send_json(req, str);
    cJSON_free(str);
    cJSON_Delete(obj);
    return res;
}

static esp_err_t set_mqtt_param_handle(httpd_req_t *req)
{
    char *body = read_body(req);
    if (!body) {
        return send_err(req, "bad body");
    }
    cJSON *root = json_guard_parse(body);
    free(body);
    cJSON *host = root ? cJSON_GetObjectItem(root, "host") : NULL;
    cJSON *port = root ? cJSON_GetObjectItem(root, "port") : NULL;
    cJSON *transport = root ? cJSON_GetObjectItem(root, "transport") : NULL;
    cJSON *tls = root ? cJSON_GetObjectItem(root, "tls") : NULL;
    cJSON *cid = root ? cJSON_GetObjectItem(root, "clientId") : NULL;
    cJSON *qos = root ? cJSON_GetObjectItem(root, "qos") : NULL;
    cJSON *user = root ? cJSON_GetObjectItem(root, "username") : NULL;
    cJSON *pass = root ? cJSON_GetObjectItem(root, "password") : NULL;
    cJSON *tlsVerify = root ? cJSON_GetObjectItem(root, "tlsVerify") : NULL;
    cJSON *caPem = root ? cJSON_GetObjectItem(root, "caPem") : NULL;
    if (!cJSON_IsString(host) || host->valuestring[0] == '\0' || strlen(host->valuestring) >= 64) {
        cJSON_Delete(root);
        return send_err(req, "invalid host");
    }
    if (cJSON_IsString(user) && strlen(user->valuestring) >= 65) {
        cJSON_Delete(root);
        return send_err(req, "username too long");
    }
    if (cJSON_IsString(pass) && strlen(pass->valuestring) >= 65) {
        cJSON_Delete(root);
        return send_err(req, "password too long");
    }
    if (cJSON_IsString(caPem) && strlen(caPem->valuestring) >= MQTT_CA_PEM_MAX) {
        cJSON_Delete(root);
        return send_err(req, "caPem too long");
    }
    (void)cid; /* clientId is device-bound; ignore client overrides */

    mqttAttr_t *pair = calloc(2, sizeof(*pair));
    if (!pair) {
        cJSON_Delete(root);
        return send_err(req, "oom");
    }
    mqttAttr_t *mqtt = &pair[0];
    mqttAttr_t *prev = &pair[1];
    cfg_get_mqtt_attr(mqtt);
    strlcpy(mqtt->host, host->valuestring, sizeof(mqtt->host));
    if (cJSON_IsString(transport)) {
        mqtt->transport = mqtt_transport_from_str(transport->valuestring);
    } else if (cJSON_IsBool(tls)) {
        mqtt->transport = cJSON_IsTrue(tls) ? MQTT_TRANSPORT_TLS : MQTT_TRANSPORT_TCP;
    }
    if (cJSON_IsNumber(port)) {
        if (port->valueint <= 0 || port->valueint >= 65536) {
            free(pair);
            cJSON_Delete(root);
            return send_err(req, "invalid port");
        }
        mqtt->port = port->valueint;
    } else {
        mqtt->port = mqtt_default_port(mqtt->transport);
    }
    {
        /* Keep SoftAP / NeoMind identity aligned: ek410-{deviceId}. */
        devInfo_t info;
        cfg_get_dev_info(&info);
        snprintf(mqtt->clientId, sizeof(mqtt->clientId), "ek410-%s", info.deviceId);
    }
    if (cJSON_IsNumber(qos) && qos->valueint >= 0 && qos->valueint <= 2) {
        mqtt->qos = qos->valueint;
    }
    if (cJSON_IsString(user)) {
        strlcpy(mqtt->username, user->valuestring, sizeof(mqtt->username));
    }
    /* Empty password in the form means "unchanged" — browsers often leave the
     * field blank; clearing NVS here broke auth and wedged Testing MQTT. */
    if (cJSON_IsString(pass) && pass->valuestring[0] != '\0') {
        strlcpy(mqtt->password, pass->valuestring, sizeof(mqtt->password));
    }
    if (cJSON_IsBool(tlsVerify)) {
        mqtt->tlsVerify = cJSON_IsTrue(tlsVerify);
    }

    cfg_get_mqtt_attr(prev);
    /* A blank password keeps the stored secret only for the same account:
     * never send it to a different broker or username. */
    const bool passwordCleared =
        !(cJSON_IsString(pass) && pass->valuestring[0] != '\0') &&
        mqtt->password[0] != '\0' &&
        (strcmp(prev->host, mqtt->host) != 0 || strcmp(prev->username, mqtt->username) != 0);
    if (passwordCleared) {
        mqtt->password[0] = '\0';
    }
    const bool same_broker =
        prev->transport == mqtt->transport &&
        prev->port == mqtt->port &&
        prev->qos == mqtt->qos &&
        prev->tlsVerify == mqtt->tlsVerify &&
        strcmp(prev->host, mqtt->host) == 0 &&
        strcmp(prev->username, mqtt->username) == 0 &&
        strcmp(prev->password, mqtt->password) == 0;
    /* Only treat caPem as modified when its content actually differs from NVS;
     * the web form always sends caPem:"" even when unchanged. */
    const bool ca_touch = cJSON_IsString(caPem) &&
                          strcmp(cfg_mqtt_ca_pem(), caPem->valuestring) != 0;
    /* Test button always POSTs setMqttParam first. If nothing changed and we
     * are already online, skip stop/restart. */
    const bool keep_live = same_broker && !ca_touch && mqtt_is_connected() &&
                           wifi_sta_is_connected();

    const bool stopped_for_save = wifi_sta_is_connected() && !keep_live;
    if (stopped_for_save) {
        /* Stop old client BEFORE persist — otherwise a busy restart leaves NVS
         * on the new broker while the live client still talks to the old one. */
        if (mqtt_stop_wait(4000) != 0) {
            free(pair);
            cJSON_Delete(root);
            return send_err(req, "mqtt stop busy");
        }
    }
    /* CA before broker attrs: if CA NVS fails, leave host/port unchanged. */
    if (ca_touch) {
        if (cfg_set_mqtt_ca_pem(caPem->valuestring) != ESP_OK) {
            free(pair);
            cJSON_Delete(root);
            if (stopped_for_save) {
                mqtt_restore_after_temp_stop(); /* NVS host unchanged */
            }
            return send_err(req, "mqtt CA save failed");
        }
    }
    if (cfg_set_mqtt_attr(mqtt) != ESP_OK) {
        free(pair);
        cJSON_Delete(root);
        if (stopped_for_save) {
            mqtt_restore_after_temp_stop(); /* prior NVS broker */
        }
        return send_err(req, "mqtt config save failed");
    }
    const int saved_transport = mqtt->transport;
    const int saved_port = mqtt->port;
    free(pair);
    cJSON_Delete(root);
    /* SoftAP+STA: mqtt_bringup may pause httpd — send HTTP response FIRST so
     * SoftAP clients do not lose the setMqttParam reply mid-pause. */
    const bool softap = wifi_softap_is_up();
    const bool will_start = wifi_sta_is_connected() && !keep_live;
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddNumberToObject(resp, "code", 0);
    if (softap && keep_live) {
        /* Already online — SoftAP UI must not fall through to blocking testMqtt. */
        cJSON_AddStringToObject(resp, "msg", "ok — MQTT session already up");
        cJSON_AddBoolToObject(resp, "mqttSoftApSession", true);
    } else if (softap && will_start) {
        cJSON_AddStringToObject(resp, "msg", "ok — connecting MQTT over SoftAP (brief web pause)");
        cJSON_AddBoolToObject(resp, "mqttSoftApConnect", true);
    } else if (softap && !wifi_sta_is_connected()) {
        cJSON_AddStringToObject(resp, "msg", "saved — join home Wi-Fi to connect MQTT");
        cJSON_AddBoolToObject(resp, "mqttDeferred", true);
    } else {
        cJSON_AddStringToObject(resp, "msg", "ok");
    }
    /* Fits the httpd task stack: both messages together stay under 90 chars. */
    char warn[96] = "";
    if (passwordCleared) {
        strlcpy(warn, "password cleared: broker or username changed", sizeof(warn));
    }
    if (saved_transport == MQTT_TRANSPORT_TCP && saved_port == 8883) {
        snprintf(warn + strlen(warn), sizeof(warn) - strlen(warn),
                 "%sport 8883 with mqtt (expected mqtts?)", warn[0] ? "; " : "");
    } else if (saved_transport == MQTT_TRANSPORT_TLS && saved_port == 1883) {
        snprintf(warn + strlen(warn), sizeof(warn) - strlen(warn),
                 "%sport 1883 with mqtts (expected mqtt?)", warn[0] ? "; " : "");
    }
    if (warn[0]) {
        cJSON_AddStringToObject(resp, "warn", warn);
    }
    char *str = cJSON_PrintUnformatted(resp);
    esp_err_t res = send_json(req, str);
    cJSON_free(str);
    cJSON_Delete(resp);
    /* Always clear subscribe/ACL latch on a successful save — including SoftAP
     * while STA is offline (will_start false); otherwise GOT_IP never reconnects. */
    mqtt_forget_error();
    if (will_start) {
        /* SoftAP web-first defer must not block an explicit save/test. */
        wifi_softap_mqtt_user_start();
        /* Arm start slightly after the HTTP response flushes and this handler
         * exits so mqtt_start() does not collide with s_httpActive. */
        mqtt_kick_start_retry(200);
    }
    return res;
}

typedef enum {
    HTTP_PROV_NONE = 0,
    HTTP_PROV_AP_CLOSE,
    HTTP_PROV_AP_OPEN,
    HTTP_PROV_BLE_OPEN,
    HTTP_PROV_BLE_CLOSE,
    HTTP_PROV_HTTPD_SYNC,
    HTTP_PROV_AP_RELOAD,
} http_prov_action_t;

static esp_timer_handle_t s_provActionTimer;
static portMUX_TYPE s_provActionMux = portMUX_INITIALIZER_UNLOCKED;
static volatile http_prov_action_t s_provActionKind;

static void http_prov_action_dispatch(http_prov_action_t kind)
{
    switch (kind) {
    case HTTP_PROV_AP_CLOSE:
        wifi_softap_close_bg();
        break;
    case HTTP_PROV_AP_OPEN:
        wifi_softap_open_bg();
        break;
    case HTTP_PROV_BLE_OPEN:
        wifi_ble_prov_open_bg();
        break;
    case HTTP_PROV_BLE_CLOSE:
        wifi_ble_prov_close_bg();
        break;
    case HTTP_PROV_HTTPD_SYNC:
        wifi_httpd_sync_bg();
        break;
    case HTTP_PROV_AP_RELOAD:
        wifi_softap_reload_bg();
        break;
    default:
        break;
    }
}

static void http_prov_action_cb(void *arg)
{
    (void)arg;
    portENTER_CRITICAL(&s_provActionMux);
    http_prov_action_t kind = s_provActionKind;
    s_provActionKind = HTTP_PROV_NONE;
    portEXIT_CRITICAL(&s_provActionMux);
    http_prov_action_dispatch(kind);
}

static void http_schedule_prov_action(http_prov_action_t kind, int delay_ms)
{
    if (!s_provActionTimer) {
        const esp_timer_create_args_t args = {
            .callback = http_prov_action_cb,
            .name = "http_prov",
        };
        if (esp_timer_create(&args, &s_provActionTimer) != ESP_OK) {
            http_prov_action_dispatch(kind);
            return;
        }
    }
    esp_timer_stop(s_provActionTimer);
    portENTER_CRITICAL(&s_provActionMux);
    http_prov_action_t prev = s_provActionKind;
    s_provActionKind = kind;
    portEXIT_CRITICAL(&s_provActionMux);
    if (prev != HTTP_PROV_NONE && prev != kind) {
        ESP_LOGW(TAG, "replacing pending prov action %d with %d", (int)prev, (int)kind);
    }
    uint64_t delay_us = (uint64_t)(delay_ms > 0 ? delay_ms : 1) * 1000ULL;
    if (esp_timer_start_once(s_provActionTimer, delay_us) != ESP_OK) {
        portENTER_CRITICAL(&s_provActionMux);
        if (s_provActionKind == kind) {
            s_provActionKind = HTTP_PROV_NONE;
        }
        portEXIT_CRITICAL(&s_provActionMux);
        http_prov_action_dispatch(kind);
    }
}

static esp_err_t close_softap_handle(httpd_req_t *req)
{
    (void)req;
    if (!wifi_softap_is_up()) {
        return send_json(req, "{\"code\":0,\"msg\":\"already off\",\"softapUp\":false}");
    }
    esp_err_t res = send_json(req, "{\"code\":0,\"msg\":\"SoftAP closing\",\"softapUp\":false}");
    http_schedule_prov_action(HTTP_PROV_AP_CLOSE, 600);
    return res;
}

static esp_err_t open_softap_handle(httpd_req_t *req)
{
    softap_touch();
    if (wifi_softap_is_up()) {
        wifi_softap_touch();
        return send_json(req, "{\"code\":0,\"msg\":\"already on\",\"softapUp\":true}");
    }
    esp_err_t res = send_json(req, "{\"code\":0,\"msg\":\"SoftAP opening\",\"softapUp\":true}");
    http_schedule_prov_action(HTTP_PROV_AP_OPEN, 50);
    return res;
}

static esp_err_t open_ble_handle(httpd_req_t *req)
{
    if (wifi_ble_prov_busy()) {
        wifi_ble_prov_touch();
        return send_json(req, "{\"code\":0,\"msg\":\"already on\",\"bleProvUp\":true}");
    }
    /* Optional {"idleSec":N} for CI auto-exit. */
    char *body = read_body(req);
    if (body) {
        cJSON *root = json_guard_parse(body);
        free(body);
        if (root) {
            cJSON *idle = cJSON_GetObjectItem(root, "idleSec");
            if (cJSON_IsNumber(idle) && idle->valuedouble > 0) {
                cfg_ble_idle_sec_set((int)idle->valuedouble);
            }
            cJSON_Delete(root);
        }
    }
    esp_err_t res = send_json(req, "{\"code\":0,\"msg\":\"BLE starting\",\"bleProvUp\":true}");
    http_schedule_prov_action(HTTP_PROV_BLE_OPEN, 600);
    return res;
}

static esp_err_t close_ble_handle(httpd_req_t *req)
{
    if (!wifi_ble_prov_is_up()) {
        return send_json(req, "{\"code\":0,\"msg\":\"already off\",\"bleProvUp\":false}");
    }
    esp_err_t res = send_json(req, "{\"code\":0,\"msg\":\"BLE closing\",\"bleProvUp\":false}");
    http_schedule_prov_action(HTTP_PROV_BLE_CLOSE, 300);
    return res;
}

/*
 * SoftAP + mqtt_test_ping must not run on an httpd worker: bringup pauses
 * httpd to free internal heap, but stop cannot finish while this handler
 * holds the worker → "httpd pause incomplete" deadlock. Respond first, then
 * probe from a deferred task after the TCP reply has flushed.
 */
static void softap_mqtt_test_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(120));
    char err[96];
    int rc = mqtt_test_ping(12000, err, sizeof(err));
    ESP_LOGI(TAG, "SoftAP deferred MQTT test rc=%d %s", rc, err[0] ? err : "");
    vTaskDelete(NULL);
}

static esp_err_t test_mqtt_handle(httpd_req_t *req)
{
    softap_touch();
    char err[96];
    err[0] = '\0';

    if (wifi_softap_is_up()) {
        if (!wifi_sta_is_connected()) {
            return send_json(req,
                "{\"code\":1,\"ok\":false,\"connected\":false,"
                "\"msg\":\"need home Wi-Fi (STA) — SoftAP alone cannot reach broker\"}");
        }
        if (mqtt_is_connected() && wifi_sta_is_connected()) {
            return send_json(req,
                "{\"code\":0,\"ok\":true,\"connected\":true,\"softapAsync\":false,"
                "\"msg\":\"ok — MQTT session already up\"}");
        }
        /* Kick bringup after the HTTP response leaves this worker. */
        esp_err_t res = send_json(req,
            "{\"code\":0,\"ok\":false,\"connected\":false,\"connecting\":true,"
            "\"softapAsync\":true,"
            "\"msg\":\"SoftAP MQTT starting — poll getDevInfo (httpd must release first)\"}");
        if (xTaskCreate(softap_mqtt_test_task, "ap_mqtt_t", 4096, NULL, 5, NULL) != pdPASS) {
            wifi_softap_mqtt_user_start();
            mqtt_start();
            ESP_LOGW(TAG, "SoftAP MQTT test task create failed — mqtt_start only");
        }
        return res;
    }

    /* LAN: short sync probe is safe (no SoftAP httpd pause). */
    int rc = mqtt_test_ping(5000, err, sizeof(err));
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "code", rc == 0 ? 0 : 1);
    cJSON_AddStringToObject(obj, "msg", err[0] ? err : (rc == 0 ? "ok" : "failed"));
    cJSON_AddBoolToObject(obj, "ok", rc == 0);
    cJSON_AddBoolToObject(obj, "connected",
                          mqtt_is_connected() && wifi_sta_is_connected());
    char *str = cJSON_PrintUnformatted(obj);
    esp_err_t res = send_json(req, str);
    cJSON_free(str);
    cJSON_Delete(obj);
    return res;
}

/* ---------- display ---------- */

static esp_err_t display_render_text_handle(httpd_req_t *req)
{
    char *body = read_body(req);
    if (!body) {
        return send_err(req, "bad body");
    }
    cJSON *root = json_guard_parse(body);
    free(body);
    cJSON *t = root ? cJSON_GetObjectItem(root, "text") : NULL;
    cJSON *c = root ? cJSON_GetObjectItem(root, "color") : NULL;
    cJSON *bg = root ? cJSON_GetObjectItem(root, "bg") : NULL;
    cJSON *sc = root ? cJSON_GetObjectItem(root, "scale") : NULL;
    if (!cJSON_IsString(t)) {
        cJSON_Delete(root);
        return send_err(req, "missing text");
    }
    espd_render_t *render = calloc(1, sizeof(*render));
    if (!render) {
        cJSON_Delete(root);
        return send_err(req, "oom");
    }
    size_t tlen = strlen(t->valuestring);
    canvas_utf8_strlcpy(render->text, t->valuestring, sizeof(render->text));
    render->fg = cJSON_IsString(c) ? canvas_color(c->valuestring) : 0x00;
    render->bg = cJSON_IsString(bg) ? canvas_color(bg->valuestring) : 0x11;
    render->scale = cJSON_IsNumber(sc) ? sc->valueint : 3;
    ESP_LOGI(TAG, "render_text queue %u bytes scale=%d",
             (unsigned)tlen, render->scale);
    int rc = app_epd_render_async(render, NULL);
    free(render);
    cJSON_Delete(root);
    if (rc != 0) {
        return send_err(req, app_epd_queue_err(rc));
    }
    return send_json(req, "{\"code\":0,\"msg\":\"queued\"}");
}

static esp_err_t display_test_pattern_handle(httpd_req_t *req)
{
    int rc = app_epd_test_pattern_async();
    if (rc != 0) {
        return send_err(req, app_epd_queue_err(rc));
    }
    return send_json(req, "{\"code\":0,\"msg\":\"queued\"}");
}

static esp_err_t display_render_canvas_handle(httpd_req_t *req)
{
    /* body is the canvas JSON itself ({"bg":..,"items":[..]}); allow it
     * wrapped in {"canvas":{...}} too. canvas_t is large — heap only. */
    char *body = read_body(req);
    if (!body) {
        return send_err(req, "bad body");
    }
    cJSON *root = json_guard_parse(body);
    free(body);
    if (!root) {
        return send_err(req, "invalid JSON");
    }
    cJSON *canvasRoot = root;
    cJSON *wrap = cJSON_GetObjectItem(root, "canvas");
    if (wrap) {
        canvasRoot = wrap;
    }
    canvas_t *cv = calloc(1, sizeof(*cv));
    if (!cv) {
        cJSON_Delete(root);
        return send_err(req, "oom");
    }
    char err[64];
    if (canvas_parse_json(canvasRoot, cv, err, sizeof(err)) != 0) {
        free(cv);
        cJSON_Delete(root);
        return send_err(req, err);
    }
    cJSON_Delete(root);
    int rc = app_epd_canvas_async(cv, NULL);
    free(cv);
    if (rc != 0) {
        return send_err(req, app_epd_queue_err(rc));
    }
    return send_json(req, "{\"code\":0,\"msg\":\"queued\"}");
}

static esp_err_t display_url_handle(httpd_req_t *req)
{
    char *body = read_body(req);
    if (!body) {
        return send_err(req, "bad body");
    }
    cJSON *root = json_guard_parse(body);
    free(body);
    cJSON *u = root ? cJSON_GetObjectItem(root, "url") : NULL;
    if (!cJSON_IsString(u) || !u->valuestring[0]) {
        cJSON_Delete(root);
        return send_err(req, "missing url");
    }
    if (strlen(u->valuestring) >= 512) {
        cJSON_Delete(root);
        return send_err(req, "url too long");
    }
    int rc = app_epd_url_async(u->valuestring, NULL);
    cJSON_Delete(root);
    if (rc != 0) {
        return send_err(req, app_epd_queue_err(rc));
    }
    /* Accepted onto the render queue — panel refresh finishes later. */
    return send_json(req, "{\"code\":0,\"msg\":\"queued\"}");
}

/* SoftAP SPA preview: STA fetch via boot-time img_proxy task (TLS stack). */
static volatile bool s_proxy_busy;

static esp_err_t display_proxy_image_handle(httpd_req_t *req)
{
    softap_touch();
    if (!wifi_sta_is_connected()) {
        return send_err(req, "need STA Wi-Fi");
    }
    if (s_proxy_busy) {
        ESP_LOGW(TAG, "proxyImage rejected: busy");
        return send_err(req, "proxy busy");
    }

    char *body = read_body(req);
    if (!body) {
        return send_err(req, "bad body");
    }
    cJSON *root = json_guard_parse(body);
    free(body);
    cJSON *u = root ? cJSON_GetObjectItem(root, "url") : NULL;
    if (!cJSON_IsString(u) || !u->valuestring[0]) {
        cJSON_Delete(root);
        return send_err(req, "missing url");
    }
    if (strlen(u->valuestring) >= 512) {
        cJSON_Delete(root);
        return send_err(req, "url too long");
    }
    if (strncmp(u->valuestring, "http://", 7) != 0 &&
        strncmp(u->valuestring, "https://", 8) != 0) {
        cJSON_Delete(root);
        return send_err(req, "url must be http(s)");
    }

    epd_proxy_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        cJSON_Delete(root);
        return send_err(req, "OOM");
    }
    strlcpy(job->url, u->valuestring, sizeof(job->url));
    cJSON_Delete(root);

    s_proxy_busy = true;
    http_bulk_begin();
    wifi_throughput_boost(true);
    ESP_LOGI(TAG, "proxyImage queue %.96s%s", job->url, strlen(job->url) > 96 ? "…" : "");
    /* May wait behind splash/panel refresh (20–40s) then TLS download. On
     * failure job may already be freed: use the out-params, not *job. */
    char perr[48] = "";
    bool proxy_released = false;
    int rc = app_epd_proxy_fetch(job, 90000, perr, sizeof(perr), &proxy_released);
    if (rc != 0) {
        char errcopy[48];
        strlcpy(errcopy, perr[0] ? perr : "proxy fail", sizeof(errcopy));
        ESP_LOGW(TAG, "proxyImage fail: %s", errcopy);
        if (!proxy_released) {
            epd_proxy_job_free_bufs(job);
            free(job);
            /* the fetch dropped the telemetry preview; nothing was committed */
            app_epd_preview_restore();
        }
        wifi_radio_awake_kick();
        wifi_throughput_boost(false);
        esp_err_t eresp = send_err(req, errcopy);
        http_bulk_end();
        mqtt_restore_after_temp_stop();
        s_proxy_busy = false;
        return eresp;
    }

    softap_touch();
    httpd_resp_set_type(req, job->ctype[0] ? job->ctype : "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t res = ESP_OK;
    if (job->data) {
        res = httpd_resp_send(req, (const char *)job->data, job->len);
    } else {
        for (int i = 0; i < EPD_PROXY_SEGS && res == ESP_OK; i++) {
            const uint8_t *p = job->segs[i];
            size_t rem = job->seg_len[i];
            while (rem > 0 && res == ESP_OK) {
                size_t n = rem > 8192 ? 8192 : rem;
                res = httpd_resp_send_chunk(req, (const char *)p, (ssize_t)n);
                p += n;
                rem -= n;
            }
        }
        if (res == ESP_OK) {
            res = httpd_resp_send_chunk(req, NULL, 0);
        }
    }
    epd_proxy_job_free_bufs(job);
    free(job);
    app_epd_preview_restore();
    wifi_radio_awake_kick();
    wifi_throughput_boost(false);
    http_bulk_end();
    mqtt_restore_after_temp_stop();
    s_proxy_busy = false;
    return res;
}

static volatile int s_httpBulk;
static volatile int s_httpActive;

void http_bulk_begin(void)
{
    s_httpBulk++;
}

void http_bulk_end(void)
{
    if (s_httpBulk > 0) {
        s_httpBulk--;
    }
}

bool http_bulk_busy(void)
{
    return s_httpBulk > 0;
}

bool http_session_busy(void)
{
    return s_httpActive > 0 || s_httpBulk > 0;
}

/* A disconnected MQTT client keeps opening TCP while the browser pushes a
 * 960 KB frame on the same STA link (3 http sockets). Park that client until
 * the body is in; mqtt_start stays deferred while http_bulk_busy(). */
static void mqtt_yield_for_bulk(void)
{
    if (mqtt_is_started() && !mqtt_is_connected()) {
        (void)mqtt_stop_wait(1500);
    }
}

static esp_err_t display_upload_frame_handle(httpd_req_t *req)
{
    if (req->content_len != 960000) {
        return send_err(req, "body must be a raw 960000-byte frame");
    }
    if (ota_busy()) {
        return send_err(req, "ota busy");
    }
    if (!app_epd_jobs_accepted()) {
        return send_err(req, "sleep pending");
    }
    /* Not while a display runs or is queued, and without waiting for the
     * panel. A request that waited here (180 s) kept its 960000-byte body
     * unread, and on hardware that took the unit off Wi-Fi every time:
     * beacon timeout ~17 s in, 45 s offline, the upload lost with it. The
     * console gets "panel busy"; the server discards the body that follows;
     * the frame is pushed again once the panel is idle. */
    if (app_epd_display_busy() || epd_upload_start_wait(0) != 0) {
        return send_err(req, "panel busy");
    }
    http_bulk_begin();
    wifi_throughput_boost(true);
    mqtt_yield_for_bulk();
    unsigned char *buf = app_epd_dma_buf();
    int bufSize = app_epd_dma_buf_size();
    int remaining = req->content_len;
    while (remaining > 0) {
        int want = remaining > bufSize ? bufSize : remaining;
        int got = httpd_req_recv(req, (char *)buf, want);
        if (got <= 0) {
            epd_upload_abort();
            wifi_radio_awake_kick();
            wifi_throughput_boost(false);
            esp_err_t res = send_err(req, "upload interrupted");
            http_bulk_end();
            mqtt_start();
            return res;
        }
        wifi_radio_awake_kick(); /* the browser's next chunks need prompt ACKs */
        if (epd_upload_write(buf, got) != 0) {
            epd_upload_abort();
            wifi_radio_awake_kick();
            wifi_throughput_boost(false);
            esp_err_t res = send_err(req, "panel write failed");
            http_bulk_end();
            mqtt_start();
            return res;
        }
        remaining -= got;
    }
    if (epd_upload_finish() != 0) { /* sync refresh + unlock */
        wifi_radio_awake_kick();
        wifi_throughput_boost(false);
        esp_err_t res = send_err(req, "upload finish failed");
        http_bulk_end();
        mqtt_start();
        return res;
    }
    wifi_radio_awake_kick(); /* hold awake before dropping boost — avoids 1→0 PS glitch */
    wifi_throughput_boost(false);
    esp_err_t res = send_json(req, "{\"code\":0,\"msg\":\"uploaded, refreshing\"}");
    http_bulk_end();
    mqtt_start();
    return res;
}

static esp_err_t display_last_frame_meta_handle(httpd_req_t *req)
{
    softap_touch();
    last_frame_meta_t m;
    cJSON *obj = cJSON_CreateObject();
    if (last_frame_get_meta(&m) != 0 || !m.present) {
        cJSON_AddBoolToObject(obj, "present", false);
        cJSON_AddNumberToObject(obj, "bytes", LAST_FRAME_BYTES);
    } else {
        cJSON_AddBoolToObject(obj, "present", true);
        cJSON_AddNumberToObject(obj, "seq", (double)m.seq);
        cJSON_AddNumberToObject(obj, "crc32", (double)m.crc32);
        cJSON_AddNumberToObject(obj, "savedUs", (double)m.saved_us);
        cJSON_AddNumberToObject(obj, "bytes", LAST_FRAME_BYTES);
        cJSON_AddStringToObject(obj, "source", m.source);
    }
    char *s = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!s) {
        return send_err(req, "OOM");
    }
    esp_err_t res = send_json(req, s);
    free(s);
    return res;
}

typedef struct {
    httpd_req_t *req;
    const last_frame_meta_t *meta;
    bool hdr_sent;
    char src_hdr[40];
} last_frame_http_ctx_t;

static int last_frame_http_writer(const uint8_t *data, size_t len, void *ctx)
{
    last_frame_http_ctx_t *c = (last_frame_http_ctx_t *)ctx;
    if (!c->hdr_sent) {
        httpd_resp_set_type(c->req, "application/octet-stream");
        httpd_resp_set_hdr(c->req, "Cache-Control", "no-store");
        httpd_resp_set_hdr(c->req, "X-EK410-Frame", "native-4bpp-960000");
        snprintf(c->src_hdr, sizeof(c->src_hdr), "%s",
                 (c->meta && c->meta->source[0]) ? c->meta->source : "panel");
        httpd_resp_set_hdr(c->req, "X-EK410-Source", c->src_hdr);
        c->hdr_sent = true;
    }
    if (httpd_resp_send_chunk(c->req, (const char *)data, len) != ESP_OK) {
        return -1;
    }
    return 0;
}

static esp_err_t display_last_frame_handle(httpd_req_t *req)
{
    softap_touch();
    last_frame_meta_t m;
    if (last_frame_get_meta(&m) != 0 || !m.present) {
        return send_err(req, "no last frame");
    }

    /* Stream from flash in 4KB chunks — a one-shot 960KB alloc+send stalls SoftAP
     * and causes browser "Failed to fetch" under concurrent page loads. */
    last_frame_http_ctx_t ctx = { .req = req, .meta = &m, .hdr_sent = false };
    http_bulk_begin();
    wifi_throughput_boost(true);
    int rc = last_frame_stream(last_frame_http_writer, &ctx);
    wifi_radio_awake_kick(); /* hold awake before dropping boost — avoids 1→0 PS glitch */
    wifi_throughput_boost(false);
    http_bulk_end();
    if (rc == -2) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return send_err(req, "last frame busy");
    }
    if (rc != 0) {
        if (ctx.hdr_sent) {
            httpd_resp_send_chunk(req, NULL, 0);
            return ESP_FAIL;
        }
        return send_err(req, "last frame corrupt");
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* ---------- OTA ---------- */

static esp_err_t set_dev_upgrade_handle(httpd_req_t *req)
{
    if (ota_busy()) {
        return send_err(req, "ota busy");
    }
    char *body = read_body(req);
    if (!body) {
        return send_err(req, "bad body");
    }
    cJSON *root = json_guard_parse(body);
    free(body);
    cJSON *url = root ? cJSON_GetObjectItem(root, "url") : NULL;
    if (!cJSON_IsString(url) || strncmp(url->valuestring, "https://", 8) != 0) {
        cJSON_Delete(root);
        return send_err(req, "url must be https://");
    }
    char *urlCopy = strdup(url->valuestring);
    cJSON_Delete(root);
    if (!urlCopy) {
        return send_err(req, "oom");
    }
    if (strlen(urlCopy) >= 512) {
        free(urlCopy);
        return send_err(req, "url too long");
    }
    /* Claim BEFORE stopping MQTT: that stop arms a start-retry, which must
     * already see the OTA and keep the client down until the download ends. */
    if (!ota_url_claim()) {
        free(urlCopy);
        return send_err(req, "ota busy");
    }
    /* Match local upload: free internal heap before HTTPS TLS + flash write. */
    if (mqtt_stop_wait(4000) != 0) {
        free(urlCopy);
        ota_url_release(NULL);
        return send_err(req, "mqtt stop busy");
    }
    sleep_cancel(); /* don't sleep mid-upgrade */
    /* The download runs on the render task: it owns the one deep TLS stack,
     * and a dedicated 12 KB task could not be created on a unit with Wi-Fi,
     * httpd and MQTT up (the request failed with "task spawn failed"). */
    int rc = app_epd_ota_async(urlCopy);
    free(urlCopy);
    if (rc != 0) {
        ota_url_release(NULL);
        ota_restore_runtime();
        return send_err(req, app_epd_queue_err(rc));
    }
    return send_json(req, "{\"code\":0,\"msg\":\"upgrading, device will reboot\"}");
}

/* Raw firmware body (application/octet-stream). Prefer LAN/STA; SoftAP works
 * but is slow. Success → JSON then reboot into pending-verify slot. */
static esp_err_t upload_firmware_handle(httpd_req_t *req)
{
    softap_touch();
    if (ota_busy()) {
        return send_err(req, "ota busy");
    }
    if (req->content_len <= 0) {
        return send_err(req, "Content-Length required");
    }
    /* Slot is 4MB; reject absurdly small stubs early (real app ≫ 200KB). */
    if (req->content_len < 200 * 1024) {
        return send_err(req, "image too small");
    }
    if (req->content_len > 4 * 1024 * 1024) {
        return send_err(req, "image too large");
    }

    /* Match setDevUpgrade: claim BEFORE mqtt_stop so start-retry sees OTA busy.
     * Cancel sleep only after mqtt_stop succeeds — a failed stop must not leave
     * CYCLE unarmed. */
    if (!ota_url_claim()) {
        return send_err(req, "ota busy");
    }
    if (mqtt_stop_wait(4000) != 0) {
        ota_url_release(NULL);
        ota_restore_runtime();
        return send_err(req, "mqtt stop busy");
    }
    sleep_cancel(); /* don't sleep mid-upgrade */

    char err[64] = "";
    if (ota_upload_begin((size_t)req->content_len, err, sizeof(err)) != 0) {
        ota_url_release(NULL);
        ota_restore_runtime();
        return send_err(req, err[0] ? err : "ota begin failed");
    }

    led_set(LEDC_OTA_R, LED_BLINK_FAST);
    ESP_LOGI(TAG, "firmware upload %d bytes (softap=%d)",
             req->content_len, wifi_softap_is_up() ? 1 : 0);

    uint8_t *buf = malloc(4096);
    if (!buf) {
        ota_upload_abort();
        led_pulse(LEDC_ERR_R, 2000);
        ota_restore_runtime();
        return send_err(req, "oom");
    }

    int remaining = req->content_len;
    while (remaining > 0) {
        int want = remaining > 4096 ? 4096 : remaining;
        int got = httpd_req_recv(req, (char *)buf, want);
        if (got <= 0) {
            free(buf);
            ota_upload_abort();
            led_pulse(LEDC_ERR_R, 2000);
            ota_restore_runtime();
            return send_err(req, "upload interrupted");
        }
        wifi_radio_awake_kick(); /* 2 MB from the browser: ACKs must not wait for beacons */
        if (ota_upload_write(buf, (size_t)got) != 0) {
            free(buf);
            ota_upload_abort();
            led_pulse(LEDC_ERR_R, 2000);
            ota_restore_runtime();
            return send_err(req, "ota write failed (bad magic or flash)");
        }
        remaining -= got;
        softap_touch();
    }
    free(buf);

    if (ota_upload_finish(err, sizeof(err)) != 0) {
        led_pulse(LEDC_ERR_R, 2000);
        ota_restore_runtime();
        return send_err(req, err[0] ? err : "ota validate failed");
    }

    esp_err_t res = send_json(req,
        "{\"code\":0,\"msg\":\"uploaded — rebooting into new image (pending verify)\"}");
    (void)app_epd_wait_idle(3000);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
    return res; /* not reached */
}

/* ---------- power ---------- */

static esp_err_t get_power_param_handle(httpd_req_t *req)
{
    powerAttr_t p;
    cfg_get_power_attr(&p);
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "mode", power_mode_str(p.mode));
    cJSON_AddNumberToObject(obj, "sleepMin", p.sleepMin);
    cJSON_AddNumberToObject(obj, "wakeSec", p.wakeSec);
    cJSON_AddStringToObject(obj, "wakeUrl", p.wakeUrl);
    cJSON_AddStringToObject(obj, "imageQuality", img_quality_str(p.imageQuality));
    /* batteryAdcGpio / batteryDivMv / ledGpio are dead legacy fields (fixed
     * board wiring). Still echoed so older SoftAP UIs do not break; writes
     * are ignored in setPowerParam. */
    cJSON_AddNumberToObject(obj, "batteryAdcGpio", p.batteryAdcGpio);
    cJSON_AddNumberToObject(obj, "batteryDivMv", p.batteryDivMv);
    cJSON_AddNumberToObject(obj, "ledGpio", p.ledGpio);
    cJSON_AddBoolToObject(obj, "sleepArmed", sleep_is_armed());
    char *str = cJSON_PrintUnformatted(obj);
    esp_err_t res = send_json(req, str);
    cJSON_free(str);
    cJSON_Delete(obj);
    return res;
}

static esp_err_t set_power_param_handle(httpd_req_t *req)
{
    char *body = read_body(req);
    if (!body) {
        return send_err(req, "bad body");
    }
    cJSON *root = json_guard_parse(body);
    free(body);
    if (!root) {
        return send_err(req, "invalid JSON");
    }
    powerAttr_t p;
    cfg_get_power_attr(&p);
    cJSON *v;
    if ((v = cJSON_GetObjectItem(root, "mode")) && cJSON_IsString(v)) {
        p.mode = power_mode_from_str(v->valuestring);
    } else if ((v = cJSON_GetObjectItem(root, "sleepMin")) && cJSON_IsNumber(v)) {
        /* Legacy: sleepMin>0 implies cycle, 0 implies always. */
        p.sleepMin = v->valueint < 0 ? 0 : v->valueint;
        p.mode = p.sleepMin > 0 ? POWER_MODE_CYCLE : POWER_MODE_ALWAYS;
    }
    if ((v = cJSON_GetObjectItem(root, "sleepMin")) && cJSON_IsNumber(v)) {
        p.sleepMin = v->valueint < 0 ? 0 : v->valueint;
    }
    if ((v = cJSON_GetObjectItem(root, "wakeSec")) && cJSON_IsNumber(v)) {
        p.wakeSec = v->valueint;
    }
    if ((v = cJSON_GetObjectItem(root, "wakeUrl")) && cJSON_IsString(v)) {
        /* wakeUrl[192] → max 191 usable chars; reject overflow (no silent truncate). */
        if (strlen(v->valuestring) >= sizeof(p.wakeUrl)) {
            cJSON_Delete(root);
            return send_err(req, "wakeUrl too long (max 191)");
        }
        strlcpy(p.wakeUrl, v->valuestring, sizeof(p.wakeUrl));
    }
    if ((v = cJSON_GetObjectItem(root, "imageQuality"))) {
        if (cJSON_IsString(v)) {
            p.imageQuality = img_quality_from_str(v->valuestring);
        } else if (cJSON_IsNumber(v)) {
            p.imageQuality = (v->valueint == 0) ? IMG_QUALITY_SPEED : IMG_QUALITY_QUALITY;
        }
    }
    /* Ignore dead legacy fields — board ADC/LED wiring is fixed. */
    if (cJSON_GetObjectItem(root, "batteryAdcGpio") ||
        cJSON_GetObjectItem(root, "batteryDivMv") ||
        cJSON_GetObjectItem(root, "ledGpio")) {
        ESP_LOGW(TAG, "ignoring dead power fields batteryAdcGpio/batteryDivMv/ledGpio");
    }
    /* A body that names no mode only tunes fields (quality, wakeUrl, wakeSec):
     * the stored sleep policy must not be re-applied as a fresh request. */
    const bool policyGiven =
        cJSON_IsString(cJSON_GetObjectItem(root, "mode")) ||
        cJSON_IsNumber(cJSON_GetObjectItem(root, "sleepMin"));
    cJSON_Delete(root);
    esp_err_t perr = cfg_set_power_attr(&p);
    cfg_get_power_attr(&p); /* re-read normalized values */
    if (perr != ESP_OK) {
        return send_err(req, "power save failed");
    }
    wifi_ps_refresh();
    evtlog_event("SYS", "power mode=%s sleepMin=%d wakeSec=%d img=%s",
                 power_mode_str(p.mode), p.sleepMin, p.wakeSec,
                 img_quality_str(p.imageQuality));

    bool sleepSoon = false;
    const char *sleepDeferred = NULL;
    if (!policyGiven) {
        /* Field-only edit: keep the current schedule as it is — at most
         * refresh an already armed window (wakeSec may have changed). */
        if (p.mode == POWER_MODE_CYCLE && sleep_is_armed()) {
            sleep_arm_from_config();
        }
    } else if (p.mode == POWER_MODE_CYCLE) {
        sleep_clear_hibernate_return();
        if (wifi_softap_is_up()) {
            ESP_LOGW(TAG, "SoftAP up — sleep schedule deferred until AP closes");
            sleep_cancel();
            sleepDeferred = "softap";
        } else if (wifi_sta_is_connected()) {
            sleep_arm_from_config();
        } else {
            ESP_LOGW(TAG, "not online — sleep schedule deferred until GOT_IP");
            sleep_cancel();
            sleepDeferred = "no_sta";
            /* Still bounded: sleep after the max window if STA never joins. */
            sleep_arm_offline_fallback();
        }
    } else if (p.mode == POWER_MODE_HIBERNATE) {
        sleep_cancel();
        if (wifi_softap_is_up()) {
            sleepDeferred = "softap";
            /* sleep_on_prov_closed() enters it when the hotspot closes. */
            sleep_set_hibernate_pending(true);
        } else {
            /* Latch before spawn. sleep_now() true is only "task exists";
             * a panel/OTA abort must still find this flag and retry. */
            sleep_set_hibernate_pending(true);
            sleepSoon = true;
        }
    } else {
        sleep_clear_hibernate_return();
        sleep_cancel();
    }
    if (sleepSoon) {
        /* sleep_go tears the radio down after this returns — respond while up. */
        if (!sleep_now()) {
            sleep_arm_from_config();
            return send_err(req, "sleep failed");
        }
        return send_json(req, "{\"code\":0,\"msg\":\"hibernating\"}");
    }
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddNumberToObject(resp, "code", 0);
    cJSON_AddStringToObject(resp, "msg", sleepDeferred ? "saved — sleep deferred" : "ok");
    cJSON_AddBoolToObject(resp, "sleepArmed", sleep_is_armed());
    if (sleepDeferred) {
        cJSON_AddStringToObject(resp, "sleepDeferred", sleepDeferred);
    }
    char *str = cJSON_PrintUnformatted(resp);
    esp_err_t res = send_json(req, str);
    cJSON_free(str);
    cJSON_Delete(resp);
    return res;
}

static esp_err_t sleep_now_handle(httpd_req_t *req)
{
    softap_touch();
    if (wifi_softap_is_up()) {
        return send_err(req, "softap busy — close hotspot first");
    }
    /* Hibernate must keep the retry latch. CYCLE/always stay one-shot. */
    {
        powerAttr_t cur;
        cfg_get_power_attr(&cur);
        if (cur.mode == POWER_MODE_HIBERNATE) {
            sleep_set_hibernate_pending(true);
        }
    }
    /* sleep_go tears the radio down after this returns — respond while up. */
    if (!sleep_now()) {
        sleep_arm_from_config();
        return send_err(req, "sleep failed");
    }
    return send_json(req, "{\"code\":0,\"msg\":\"sleeping\"}");
}

static esp_err_t get_event_log_meta_handle(httpd_req_t *req)
{
    softap_touch();
    evtlog_meta_t m;
    evtlog_get_meta(&m);
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "present", m.present);
    cJSON_AddNumberToObject(obj, "bytes", m.bytes);
    cJSON_AddNumberToObject(obj, "seq", m.seq);
    cJSON_AddNumberToObject(obj, "capBytes", m.cap_bytes);
    cJSON_AddNumberToObject(obj, "keepDays", m.keep_days);
    cJSON_AddBoolToObject(obj, "timeOk", m.time_ok);
    char *s = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!s) {
        return send_err(req, "OOM");
    }
    esp_err_t res = send_json(req, s);
    free(s);
    return res;
}

typedef struct {
    httpd_req_t *req;
    bool hdr_sent;
} evtlog_http_ctx_t;

static int evtlog_http_writer(const uint8_t *data, size_t len, void *ctx)
{
    evtlog_http_ctx_t *c = (evtlog_http_ctx_t *)ctx;
    if (!c->hdr_sent) {
        httpd_resp_set_type(c->req, "text/plain; charset=utf-8");
        httpd_resp_set_hdr(c->req, "Content-Disposition",
                           "attachment; filename=\"ek410-event.log\"");
        httpd_resp_set_hdr(c->req, "Cache-Control", "no-store");
        c->hdr_sent = true;
    }
    if (len == 0) {
        return 0;
    }
    return httpd_resp_send_chunk(c->req, (const char *)data, len) == ESP_OK ? 0 : -1;
}

static esp_err_t get_event_log_handle(httpd_req_t *req)
{
    softap_touch();
    evtlog_meta_t m;
    evtlog_get_meta(&m);
    if (!m.present) {
        return send_err(req, "event log unavailable");
    }
    evtlog_http_ctx_t ctx = { .req = req, .hdr_sent = false };
    int rc = evtlog_stream(evtlog_http_writer, &ctx);
    if (rc == -2) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return send_err(req, "event log busy");
    }
    if (!ctx.hdr_sent) {
        /* Empty log still returns a downloadable file. */
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_set_hdr(req, "Content-Disposition",
                           "attachment; filename=\"ek410-event.log\"");
        return httpd_resp_sendstr(req, "# EK410 event log (empty)\n");
    }
    if (rc != 0) {
        httpd_resp_send_chunk(req, NULL, 0);
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t clear_event_log_handle(httpd_req_t *req)
{
    softap_touch();
    evtlog_meta_t m;
    evtlog_get_meta(&m);
    if (!m.present) {
        return send_err(req, "event log unavailable");
    }
    if (evtlog_clear() != 0) {
        return send_err(req, "event log clear failed");
    }
    return send_json(req, "{\"code\":0,\"msg\":\"ok\"}");
}

/* ---------- static page ---------- */

static esp_err_t get_root_handler(httpd_req_t *req)
{
    softap_touch();
    httpd_resp_set_type(req, "text/html");
    /*
     * INDEX is ~212KB raw. Pushing that over STA while MQTT holds Wi-Fi buffers
     * causes wifi:mem fail → accept(113) → otadata NO_MEM → stack panic/reboot.
     * Serve pre-gzipped blob (~58KB) with Content-Encoding so wire traffic stays
     * small; still chunk + yield so TX rings can drain.
     */
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const size_t total = INDEX_HTML_GZ_LEN;
    const size_t chunk = 2048;
    for (size_t off = 0; off < total; off += chunk) {
        size_t n = total - off;
        if (n > chunk) {
            n = chunk;
        }
        if (httpd_resp_send_chunk(req, (const char *)(INDEX_HTML_GZ + off), n) != ESP_OK) {
            httpd_resp_send_chunk(req, NULL, 0);
            return ESP_FAIL;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* ---------- registration ---------- */

static http_auth_rl_t s_authRl;
static portMUX_TYPE s_authRlMux = portMUX_INITIALIZER_UNLOCKED;

static bool http_req_is_softap(httpd_req_t *req)
{
    if (!req || !wifi_softap_is_up()) {
        return false;
    }
    uint32_t ap_ip = wifi_get_ap_ip_u32();
    if (ap_ip == 0) {
        return false;
    }
    int fd = httpd_req_to_sockfd(req);
    if (fd < 0) {
        return false;
    }
    struct sockaddr_storage ss = { 0 };
    socklen_t slen = sizeof(ss);
    if (getsockname(fd, (struct sockaddr *)&ss, &slen) != 0) {
        return false;
    }
    uint32_t local_ip = 0;
    if (ss.ss_family == AF_INET) {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)&ss;
        local_ip = s4->sin_addr.s_addr;
    } else if (ss.ss_family == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)&ss;
        static const uint8_t v4mapped[12] = {
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff
        };
        if (memcmp(s6->sin6_addr.s6_addr, v4mapped, 12) == 0) {
            memcpy(&local_ip, s6->sin6_addr.s6_addr + 12, 4);
        }
    }
    return local_ip != 0 && local_ip == ap_ip;
}

static __attribute__((noinline)) bool http_verify_req_basic(httpd_req_t *req, bool *hdr_present_out)
{
    if (hdr_present_out) {
        *hdr_present_out = false;
    }
    size_t hlen = httpd_req_get_hdr_value_len(req, "Authorization");
    if (hlen == 0) {
        return false;
    }
    if (hdr_present_out) {
        *hdr_present_out = true;
    }
    char hdr[192];
    if (hlen >= sizeof(hdr)) {
        return false;
    }
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) != ESP_OK) {
        return false;
    }
    char u[HTTP_AUTH_USER_MAX + 2];
    char p[HTTP_AUTH_PASS_MAX + 2];
    bool parsed = http_auth_parse_basic(hdr, u, sizeof(u), p, sizeof(p));
    memset(hdr, 0, sizeof(hdr));
    if (!parsed) {
        return false;
    }
    securityAttr_t sec;
    cfg_get_security_attr(&sec);
    bool ok = sec.authConfigured &&
              http_auth_verify_credentials(sec.username, sec.salt, sec.hash, u, p);
    memset(u, 0, sizeof(u));
    memset(p, 0, sizeof(p));
    memset(&sec, 0, sizeof(sec));
    return ok;
}

static esp_err_t get_auth_status_handle(httpd_req_t *req)
{
    bool configured = cfg_auth_configured();
    bool softap = http_req_is_softap(req);
    bool lan_on = cfg_lan_http_enabled();
    int64_t now = esp_timer_get_time() / 1000000LL;
    portENTER_CRITICAL(&s_authRlMux);
    bool locked = configured && http_auth_rl_is_locked(&s_authRl, now);
    portEXIT_CRITICAL(&s_authRlMux);

    bool authed = false;
    if (configured && !locked && (softap || lan_on)) {
        authed = http_verify_req_basic(req, NULL);
    }

    cJSON *obj = cJSON_CreateObject();
    if (!obj) {
        return send_err_opts(req, "oom", softap);
    }
    cJSON_AddBoolToObject(obj, "configured", configured);
    cJSON_AddBoolToObject(obj, "authenticated", authed);
    cJSON_AddBoolToObject(obj, "softap", softap);
    cJSON_AddBoolToObject(obj, "lanHttpEnabled", lan_on);
    cJSON_AddBoolToObject(obj, "rateLimited", locked);
    if (configured && authed) {
        securityAttr_t sec;
        cfg_get_security_attr(&sec);
        cJSON_AddStringToObject(obj, "username", sec.username);
        memset(&sec, 0, sizeof(sec));
    }
    char *str = cJSON_PrintUnformatted(obj);
    esp_err_t res = send_json_opts(req, str, softap);
    cJSON_free(str);
    cJSON_Delete(obj);
    return res;
}

static __attribute__((noinline)) bool verify_current_auth_pass(const char *cand_pass)
{
    securityAttr_t sec;
    cfg_get_security_attr(&sec);
    bool ok = sec.authConfigured &&
              http_auth_verify_credentials(sec.username, sec.salt, sec.hash,
                                           sec.username, cand_pass);
    memset(&sec, 0, sizeof(sec));
    return ok;
}

static esp_err_t set_auth_handle(httpd_req_t *req)
{
    const bool configured = cfg_auth_configured();
    if (!configured && !http_req_is_softap(req)) {
        httpd_resp_set_status(req, "403 Forbidden");
        return send_err(req, "auth setup required on SoftAP");
    }
    char *body = read_body(req);
    if (!body) {
        return send_err(req, "bad body");
    }
    cJSON *root = json_guard_parse(body);
    free(body);
    if (!root) {
        return send_err(req, "bad json");
    }

    cJSON *ju = cJSON_GetObjectItem(root, "username");
    cJSON *jp = cJSON_GetObjectItem(root, "password");
    cJSON *jc = cJSON_GetObjectItem(root, "currentPassword");
    if (!cJSON_IsString(jp) || !http_auth_valid_password(jp->valuestring)) {
        cJSON_Delete(root);
        return send_err(req, "password must be 8-64 printable ASCII chars");
    }

    if (configured) {
        if (!cJSON_IsString(jc) || !jc->valuestring[0]) {
            cJSON_Delete(root);
            return send_err(req, "currentPassword required");
        }
        int64_t now = esp_timer_get_time() / 1000000LL;
        portENTER_CRITICAL(&s_authRlMux);
        bool locked = http_auth_rl_is_locked(&s_authRl, now);
        portEXIT_CRITICAL(&s_authRlMux);
        if (locked) {
            cJSON_Delete(root);
            httpd_resp_set_status(req, "429 Too Many Requests");
            return send_err(req, "too many auth failures, retry later");
        }
        if (!verify_current_auth_pass(jc->valuestring)) {
            portENTER_CRITICAL(&s_authRlMux);
            http_auth_rl_note_fail(&s_authRl, now);
            portEXIT_CRITICAL(&s_authRlMux);
            cJSON_Delete(root);
            httpd_resp_set_status(req, "403 Forbidden");
            return send_err(req, "invalid current password");
        }
    }

    char user[HTTP_AUTH_USER_MAX + 2];
    if (cJSON_IsString(ju) && ju->valuestring[0] != '\0') {
        if (!http_auth_valid_username(ju->valuestring)) {
            cJSON_Delete(root);
            return send_err(req, "invalid username (1-32 ASCII, no spaces or ':')");
        }
        strlcpy(user, ju->valuestring, sizeof(user));
    } else if (configured) {
        securityAttr_t sec;
        cfg_get_security_attr(&sec);
        strlcpy(user, sec.username, sizeof(user));
        memset(&sec, 0, sizeof(sec));
    } else {
        strlcpy(user, "admin", sizeof(user));
    }

    uint8_t salt[HTTP_AUTH_SALT_LEN];
    uint8_t hash[HTTP_AUTH_HASH_LEN];
    esp_fill_random(salt, sizeof(salt));
    http_auth_hash_password(salt, jp->valuestring, hash);
    cJSON_Delete(root);

    esp_err_t err = cfg_set_auth_credentials(user, salt, hash);
    memset(salt, 0, sizeof(salt));
    memset(hash, 0, sizeof(hash));
    if (err != ESP_OK) {
        return send_err(req, "auth save failed");
    }

    portENTER_CRITICAL(&s_authRlMux);
    http_auth_rl_reset(&s_authRl);
    portEXIT_CRITICAL(&s_authRlMux);
    evtlog_event("AUTH", "credentials updated user=%s", user);

    cJSON *resp = cJSON_CreateObject();
    if (!resp) {
        return send_json(req, "{\"code\":0,\"msg\":\"ok\"}");
    }
    cJSON_AddNumberToObject(resp, "code", 0);
    cJSON_AddStringToObject(resp, "msg", "ok");
    cJSON_AddStringToObject(resp, "username", user);
    char *str = cJSON_PrintUnformatted(resp);
    esp_err_t res = send_json(req, str);
    cJSON_free(str);
    cJSON_Delete(resp);
    return res;
}

static esp_err_t get_security_param_handle(httpd_req_t *req)
{
    securityAttr_t sec;
    cfg_get_security_attr(&sec);
    cJSON *obj = cJSON_CreateObject();
    if (!obj) {
        memset(&sec, 0, sizeof(sec));
        return send_err(req, "oom");
    }
    cJSON_AddBoolToObject(obj, "authConfigured", sec.authConfigured);
    cJSON_AddStringToObject(obj, "username", sec.authConfigured ? sec.username : "");
    cJSON_AddBoolToObject(obj, "lanHttpEnabled", sec.lanHttpEnabled);
    cJSON_AddBoolToObject(obj, "softApPassCustom", sec.softApPassCustom);
    {
        char ap_ssid[32] = {0};
        wifi_get_ap_ssid(ap_ssid, sizeof(ap_ssid));
        cJSON_AddStringToObject(obj, "softApSsid", ap_ssid);
    }
    cJSON_AddBoolToObject(obj, "softap", http_req_is_softap(req));
    memset(&sec, 0, sizeof(sec));
    char *str = cJSON_PrintUnformatted(obj);
    esp_err_t res = send_json(req, str);
    cJSON_free(str);
    cJSON_Delete(obj);
    return res;
}

static bool http_softap_pass_ascii_ok(const char *s, size_t *out_len)
{
    if (!s) {
        return false;
    }
    size_t len = strlen(s);
    if (len < CFG_SOFTAP_PASS_MIN || len > CFG_SOFTAP_PASS_MAX) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c > 0x7e) {
            return false;
        }
    }
    if (out_len) {
        *out_len = len;
    }
    return true;
}

static esp_err_t set_security_param_handle(httpd_req_t *req)
{
    char *body = read_body(req);
    if (!body) {
        return send_err(req, "bad body");
    }
    cJSON *root = json_guard_parse(body);
    free(body);
    if (!root) {
        return send_err(req, "bad json");
    }
    cJSON *jl = cJSON_GetObjectItem(root, "lanHttpEnabled");
    cJSON *jap = cJSON_GetObjectItem(root, "softApPass");
    cJSON *jrst = cJSON_GetObjectItem(root, "resetSoftApPass");

    bool has_lan = (jl != NULL);
    if (has_lan && !cJSON_IsBool(jl)) {
        cJSON_Delete(root);
        return send_err(req, "lanHttpEnabled must be bool");
    }
    bool has_ap_pass = (jap != NULL);
    if (has_ap_pass && !cJSON_IsString(jap)) {
        cJSON_Delete(root);
        return send_err(req, "softApPass must be string");
    }
    if (jrst != NULL && !cJSON_IsBool(jrst)) {
        cJSON_Delete(root);
        return send_err(req, "resetSoftApPass must be bool");
    }

    bool ap_reset = cJSON_IsTrue(jrst) || (has_ap_pass && jap->valuestring[0] == '\0');
    bool ap_changed = has_ap_pass || ap_reset;
    if (!has_lan && !ap_changed) {
        cJSON_Delete(root);
        return send_err(req, "missing security param");
    }

    char new_ap_pass[CFG_SOFTAP_PASS_MAX + 2] = {0};
    if (ap_changed && !ap_reset) {
        size_t plen = 0;
        if (!http_softap_pass_ascii_ok(jap->valuestring, &plen)) {
            cJSON_Delete(root);
            return send_err(req, "softApPass must be 8-63 printable ASCII chars");
        }
        strlcpy(new_ap_pass, jap->valuestring, sizeof(new_ap_pass));
    }
    bool en = has_lan ? cJSON_IsTrue(jl) : cfg_lan_http_enabled();
    cJSON_Delete(root);

    if (has_lan) {
        if (cfg_set_lan_http_enabled(en) != ESP_OK) {
            memset(new_ap_pass, 0, sizeof(new_ap_pass));
            return send_err(req, "security save failed");
        }
        evtlog_event("AUTH", "lanHttpEnabled=%d", en ? 1 : 0);
    }
    if (ap_changed) {
        esp_err_t perr = cfg_set_softap_pass(ap_reset ? "" : new_ap_pass);
        memset(new_ap_pass, 0, sizeof(new_ap_pass));
        if (perr != ESP_OK) {
            return send_err(req, "softap pass save failed");
        }
        evtlog_event("AUTH", "softApPass %s", cfg_softap_pass_is_custom() ? "updated" : "reset");
    }

    bool softap_up = wifi_softap_is_up();
    bool stop_now = has_lan && !en && !softap_up;
    bool reload_ap = ap_changed && softap_up;
    cJSON *resp = cJSON_CreateObject();
    if (!resp) {
        esp_err_t r = send_json(req, "{\"code\":0,\"msg\":\"ok\"}");
        if (stop_now) {
            http_schedule_prov_action(HTTP_PROV_HTTPD_SYNC, 300);
        } else if (reload_ap) {
            http_schedule_prov_action(HTTP_PROV_AP_RELOAD, 800);
        }
        return r;
    }
    cJSON_AddNumberToObject(resp, "code", 0);
    cJSON_AddStringToObject(resp, "msg", "ok");
    cJSON_AddBoolToObject(resp, "lanHttpEnabled", en);
    cJSON_AddBoolToObject(resp, "deferred", has_lan && !en && softap_up);
    cJSON_AddBoolToObject(resp, "softApPassCustom", cfg_softap_pass_is_custom());
    cJSON_AddBoolToObject(resp, "softApReloading", reload_ap);
    char *str = cJSON_PrintUnformatted(resp);
    esp_err_t res = send_json(req, str);
    cJSON_free(str);
    cJSON_Delete(resp);

    if (stop_now) {
        http_schedule_prov_action(HTTP_PROV_HTTPD_SYNC, 300);
    } else if (reload_ap) {
        http_schedule_prov_action(HTTP_PROV_AP_RELOAD, 800);
    }
    return res;
}

static const httpd_uri_t g_handlers[] = {
    { .uri = "/", .method = HTTP_GET, .handler = get_root_handler },
    { .uri = "/api/v1/system/authStatus", .method = HTTP_GET, .handler = get_auth_status_handle },
    { .uri = "/api/v1/system/setAuth", .method = HTTP_POST, .handler = set_auth_handle },
    { .uri = "/api/v1/system/getSecurityParam", .method = HTTP_GET, .handler = get_security_param_handle },
    { .uri = "/api/v1/system/setSecurityParam", .method = HTTP_POST, .handler = set_security_param_handle },
    { .uri = "/api/v1/system/getDevInfo", .method = HTTP_GET, .handler = get_dev_info_handle },
    { .uri = "/api/v1/system/getDiag", .method = HTTP_GET, .handler = get_diag_handle },
    { .uri = "/api/v1/system/setDevInfo", .method = HTTP_POST, .handler = set_dev_info_handle },
    { .uri = "/api/v1/system/setFactoryInfo", .method = HTTP_POST, .handler = set_factory_info_handle },
    { .uri = "/api/v1/system/setDevReset", .method = HTTP_POST, .handler = set_dev_reset_handle },
    { .uri = "/api/v1/system/setDevFactory", .method = HTTP_POST, .handler = set_dev_factory_handle },
    { .uri = "/api/v1/network/getWifiParam", .method = HTTP_GET, .handler = get_wifi_param_handle },
    { .uri = "/api/v1/network/setWifiParam", .method = HTTP_POST, .handler = set_wifi_param_handle },
    { .uri = "/api/v1/network/scanWifi", .method = HTTP_GET, .handler = scan_wifi_handle },
    { .uri = "/api/v1/network/getMqttParam", .method = HTTP_GET, .handler = get_mqtt_param_handle },
    { .uri = "/api/v1/network/setMqttParam", .method = HTTP_POST, .handler = set_mqtt_param_handle },
    { .uri = "/api/v1/network/testMqtt", .method = HTTP_POST, .handler = test_mqtt_handle },
    { .uri = "/api/v1/network/closeSoftAp", .method = HTTP_POST, .handler = close_softap_handle },
    { .uri = "/api/v1/network/openSoftAp", .method = HTTP_POST, .handler = open_softap_handle },
    { .uri = "/api/v1/network/openBleProv", .method = HTTP_POST, .handler = open_ble_handle },
    { .uri = "/api/v1/network/closeBleProv", .method = HTTP_POST, .handler = close_ble_handle },
    { .uri = "/api/v1/display/renderText", .method = HTTP_POST, .handler = display_render_text_handle },
    { .uri = "/api/v1/display/renderCanvas", .method = HTTP_POST, .handler = display_render_canvas_handle },
    { .uri = "/api/v1/display/uploadFrame", .method = HTTP_POST, .handler = display_upload_frame_handle },
    { .uri = "/api/v1/display/displayUrl", .method = HTTP_POST, .handler = display_url_handle },
    { .uri = "/api/v1/display/proxyImage", .method = HTTP_POST, .handler = display_proxy_image_handle },
    { .uri = "/api/v1/display/getLastFrameMeta", .method = HTTP_GET, .handler = display_last_frame_meta_handle },
    { .uri = "/api/v1/display/lastFrame", .method = HTTP_GET, .handler = display_last_frame_handle },
    { .uri = "/api/v1/display/testPattern", .method = HTTP_POST, .handler = display_test_pattern_handle },
    { .uri = "/api/v1/system/setDevUpgrade", .method = HTTP_POST, .handler = set_dev_upgrade_handle },
    { .uri = "/api/v1/system/uploadFirmware", .method = HTTP_POST, .handler = upload_firmware_handle },
    { .uri = "/api/v1/system/getPowerParam", .method = HTTP_GET, .handler = get_power_param_handle },
    { .uri = "/api/v1/system/setPowerParam", .method = HTTP_POST, .handler = set_power_param_handle },
    { .uri = "/api/v1/system/sleepNow", .method = HTTP_POST, .handler = sleep_now_handle },
    { .uri = "/api/v1/system/getEventLogMeta", .method = HTTP_GET, .handler = get_event_log_meta_handle },
    { .uri = "/api/v1/system/eventLog", .method = HTTP_GET, .handler = get_event_log_handle },
    { .uri = "/api/v1/system/clearEventLog", .method = HTTP_POST, .handler = clear_event_log_handle },
    /* NeoLink CT-Prov/1 SoftAP binding (§16) — also reachable on STA IP for tests. */
    { .uri = "/api/v1/ctprov", .method = HTTP_POST, .handler = ct_prov_http_handle },
};

static httpd_handle_t s_httpd;
static volatile bool s_httpdStopping;
static volatile bool s_httpdStopOk;
static SemaphoreHandle_t s_httpdStopDone;

bool http_server_is_up(void)
{
    return s_httpd != NULL;
}

bool http_server_is_stopping(void)
{
    return s_httpdStopping;
}

static void httpd_stop_done_ensure(void)
{
    if (!s_httpdStopDone) {
        s_httpdStopDone = xSemaphoreCreateBinary();
    }
}

static void httpd_stop_task(void *arg)
{
    (void)arg;
    /*
     * Keep s_httpd until httpd_stop() commits. IDF returns ESP_FAIL if the
     * shutdown ctrl msg fails — the server is still running; restore nothing,
     * just leave the handle so callers can retry.
     */
    httpd_handle_t h = s_httpd;
    if (!h) {
        s_httpdStopOk = true;
        s_httpdStopping = false;
        if (s_httpdStopDone) {
            xSemaphoreGive(s_httpdStopDone);
        }
        vTaskDelete(NULL);
        return;
    }
    esp_err_t err = httpd_stop(h);
    if (err == ESP_OK) {
        s_httpd = NULL;
        s_httpdStopOk = true;
        ESP_LOGI(TAG, "web server stopped");
    } else {
        s_httpdStopOk = false;
        ESP_LOGW(TAG, "httpd_stop: %s — handle kept", esp_err_to_name(err));
    }
    s_httpdStopping = false;
    if (s_httpdStopDone) {
        xSemaphoreGive(s_httpdStopDone);
    }
    vTaskDelete(NULL);
}

void http_server_stop(void)
{
    if (s_httpdStopping) {
        return;
    }
    if (!s_httpd) {
        return;
    }
    httpd_stop_done_ensure();
    if (s_httpdStopDone) {
        xSemaphoreTake(s_httpdStopDone, 0); /* clear stale */
    }
    s_httpdStopping = true;
    s_httpdStopOk = false;
    /*
     * httpd_stop() can block forever on lingering TCP sessions — never call it
     * synchronously. Do not clear s_httpd here; only httpd_stop_task may, and
     * only after a successful SDK stop.
     */
    for (int i = 0; i < 8; i++) {
        if (xTaskCreate(httpd_stop_task, "httpd_off", 2048, NULL, 6, NULL) == pdPASS) {
            ESP_LOGI(TAG, "web server stop armed");
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGW(TAG, "httpd_off task create failed — handle kept");
    s_httpdStopping = false;
    s_httpdStopOk = false;
    if (s_httpdStopDone) {
        xSemaphoreGive(s_httpdStopDone);
    }
}

int http_server_stop_wait(int budget_ms)
{
    /* Cleared handle + not stopping ⇒ a prior stop succeeded (or never started). */
    if (!s_httpd && !s_httpdStopping) {
        return 0;
    }
    if (s_httpd && !s_httpdStopping) {
        http_server_stop();
    }
    /* Create failed or SDK stop failed → handle still owned, not stopping. */
    if (s_httpd && !s_httpdStopping) {
        return -1;
    }
    if (!s_httpdStopping) {
        /* Stop finished before wait — only success clears the handle. */
        return (!s_httpd && s_httpdStopOk) ? 0 : -1;
    }
    httpd_stop_done_ensure();
    if (!s_httpdStopDone) {
        vTaskDelay(pdMS_TO_TICKS(budget_ms > 0 ? budget_ms : 200));
        if (s_httpdStopping) {
            return -1;
        }
        return (!s_httpd && s_httpdStopOk) ? 0 : -1;
    }
    TickType_t ticks = pdMS_TO_TICKS(budget_ms > 0 ? budget_ms : 1);
    if (xSemaphoreTake(s_httpdStopDone, ticks) == pdTRUE) {
        return (!s_httpd && s_httpdStopOk) ? 0 : -1;
    }
    return -1;
}

/* Browsers reuse HTTP/1.1 persistent sockets across idle periods even with
 * TCP keepalive disabled, so active requests are tracked in
 * http_dispatch_wrapper() instead of open sockets. Open/close hooks still
 * kick the radio awake on accept and close sockfd per esp_http_server API. */
static esp_err_t http_on_open(httpd_handle_t hd, int sockfd)
{
    (void)hd;
    (void)sockfd;
    wifi_radio_awake_kick();
    return ESP_OK;
}

static void http_on_close(httpd_handle_t hd, int sockfd)
{
    (void)hd;
    if (sockfd >= 0) {
        close(sockfd);
    }
}

static http_auth_decision_t enforce_http_auth(httpd_req_t *req, const char *uri)
{
    bool is_softap = http_req_is_softap(req);
    bool configured = cfg_auth_configured();
    bool lan_on = cfg_lan_http_enabled();
    bool is_root = uri && uri[0] == '/' && (uri[1] == '\0' || uri[1] == '?');
    bool skip_verify = is_root || (!is_softap && !lan_on);
    bool locked = false;
    bool creds_valid = false;
    bool hdr_present = false;
    int64_t now = esp_timer_get_time() / 1000000LL;

    if (configured && !skip_verify) {
        portENTER_CRITICAL(&s_authRlMux);
        locked = http_auth_rl_is_locked(&s_authRl, now);
        portEXIT_CRITICAL(&s_authRlMux);
        if (!locked) {
            creds_valid = http_verify_req_basic(req, &hdr_present);
            portENTER_CRITICAL(&s_authRlMux);
            if (creds_valid) {
                http_auth_rl_reset(&s_authRl);
            } else if (hdr_present) {
                http_auth_rl_note_fail(&s_authRl, now);
            }
            portEXIT_CRITICAL(&s_authRlMux);
        }
    }
    return http_auth_decide(uri, is_softap, configured, lan_on, creds_valid, locked);
}

static esp_err_t send_auth_denial(httpd_req_t *req, http_auth_decision_t decision)
{
    switch (decision) {
    case HTTP_AUTH_DENY_SETUP_REQUIRED:
        httpd_resp_set_status(req, "403 Forbidden");
        return send_err_notouch(req, "auth setup required on SoftAP");
    case HTTP_AUTH_DENY_LAN_DISABLED:
        httpd_resp_set_status(req, "403 Forbidden");
        return send_err_notouch(req, "LAN HTTP disabled");
    case HTTP_AUTH_DENY_RATE_LIMITED:
        httpd_resp_set_status(req, "429 Too Many Requests");
        return send_err_notouch(req, "too many auth failures, retry later");
    case HTTP_AUTH_DENY_UNAUTHORIZED:
    default:
        /* Omit WWW-Authenticate so browsers render our SPA login form instead of a native popup. */
        httpd_resp_set_status(req, "401 Unauthorized");
        return send_err_notouch(req, "unauthorized");
    }
}

static esp_err_t http_dispatch_wrapper(httpd_req_t *req)
{
    const httpd_uri_t *orig = (const httpd_uri_t *)req->user_ctx;
    s_httpActive++;
    wifi_radio_awake_kick();
    esp_err_t res = ESP_OK;
    http_auth_decision_t auth = enforce_http_auth(req, orig ? orig->uri : req->uri);
    if (auth != HTTP_AUTH_ALLOW) {
        res = send_auth_denial(req, auth);
    } else {
        res = (orig && orig->handler) ? orig->handler(req) : ESP_FAIL;
    }
    if (s_httpActive > 0) {
        s_httpActive--;
    }
    if (s_httpActive == 0 && s_httpBulk == 0) {
        /* HTTP handler finished: MQTT may have been waiting on this request. */
        mqtt_link_kick();
    }
    return res;
}

void http_server_start(void)
{
    if (s_httpd) {
        return;
    }
    /* Do not race a still-running httpd_stop (port still bound). */
    if (s_httpdStopping) {
        (void)http_server_stop_wait(1500);
        if (s_httpdStopping) {
            ESP_LOGW(TAG, "httpd_start deferred — previous stop still running");
            return;
        }
    }
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = sizeof(g_handlers) / sizeof(g_handlers[0]);
    /* Canvas/upload + ctprov Wi-Fi scan need headroom beyond 4KB default.
     * Do NOT raise to 32KB — each httpd worker would exhaust C61 internal RAM.
     * 5K + static prov 4K .bss leaves room for httpd_start after Wi-Fi. */
    /* Keep httpd stack at 4608 B in both STA and SoftAP: measured peak usage
     * across all handlers is ~2.65 KB (~1.95 KB headroom), and 4608 B fits the
     * secondary internal heap block alongside MQTT even after NimBLE's one-time
     * init (~728 B), keeping the 13 KB primary block intact after BLE exit. */
    const bool softap = wifi_softap_is_up();
    config.stack_size = 4608;
    config.max_open_sockets = softap ? 2 : 3;
    /* setWifiParam may block up to ~20s while trying STA association */
    config.recv_wait_timeout = 30;
    config.send_wait_timeout = 30;
    config.lru_purge_enable = true;
    config.keep_alive_enable = false;
    config.open_fn = http_on_open;
    config.close_fn = http_on_close;
    s_httpActive = 0;
    esp_err_t err = httpd_start(&s_httpd, &config);
    if (err != ESP_OK || !s_httpd) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        s_httpd = NULL;
        return;
    }
    for (size_t i = 0; i < sizeof(g_handlers) / sizeof(g_handlers[0]); i++) {
        httpd_uri_t wrapped = g_handlers[i];
        wrapped.handler = http_dispatch_wrapper;
        wrapped.user_ctx = (void *)&g_handlers[i];
        ESP_ERROR_CHECK(httpd_register_uri_handler(s_httpd, &wrapped));
    }
    ESP_LOGI(TAG, "web server up (%d endpoints, sockets=%d stack=%d softap=%d)",
             config.max_uri_handlers, config.max_open_sockets, config.stack_size,
             softap ? 1 : 0);
}

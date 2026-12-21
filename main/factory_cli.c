/**
 * @file factory_cli.c
 * @brief UART0 (115200 8N1) factory line provisioning listener.
 *
 * Reads newline-delimited commands (`AT+PING`, `AT+INFO`, `AT+FACTORY=...`,
 * `AT+FACTORY={...}`, `AT+FACTORY_RESET`, `AT+REBOOT`, `AT+HELP`) without
 * blocking ESP_LOG output, and replies on stdout as `@EKF <json>\n`.
 */
#include "factory_cli.h"
#include "factory_cli_parse.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "cJSON.h"

#include "app_epd.h"
#include "battery.h"
#include "config.h"
#include "ct_prov.h"
#include "evtlog.h"
#include "json_guard.h"
#include "version.h"
#include "wifi.h"

#define TAG "-->FCLI"
#define FCLI_STACK_BYTES 3072
#define FCLI_TASK_PRIO   3
#define FCLI_RX_BUF_SZ   512
#define FCLI_LINE_MAX    320

static bool s_started;
static char *s_rxLine;
static factory_cli_cmd_t *s_cmd;
static size_t s_rxLen;

static void send_json_obj(cJSON *obj)
{
    if (!obj) {
        printf("\n@EKF {\"code\":1,\"msg\":\"oom\"}\n");
        fflush(stdout);
        return;
    }
    char *s = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (s) {
        printf("\n@EKF %s\n", s);
        free(s);
    } else {
        printf("\n@EKF {\"code\":1,\"msg\":\"oom\"}\n");
    }
    fflush(stdout);
}

static void reply_err(const char *cmd_name, const char *msg)
{
    cJSON *obj = cJSON_CreateObject();
    if (obj) {
        cJSON_AddNumberToObject(obj, "code", 1);
        if (cmd_name && cmd_name[0]) {
            cJSON_AddStringToObject(obj, "cmd", cmd_name);
        }
        cJSON_AddStringToObject(obj, "msg", msg ? msg : "error");
    }
    send_json_obj(obj);
}

static void format_hex12_colon(const char *hex12, char out[18])
{
    uint8_t b[6];
    if (hex12 && hex12[0] && factory_parse_mac(hex12, b, NULL)) {
        factory_format_mac_colon(b, out);
    } else {
        out[0] = '\0';
    }
}

static void add_factory_fields(cJSON *obj, const factoryInfo_t *fact)
{
    char custom_colon[18] = {0};
    format_hex12_colon(fact->mac, custom_colon);
    cJSON_AddStringToObject(obj, "sn", fact->sn);
    cJSON_AddStringToObject(obj, "pn", fact->pn);
    cJSON_AddStringToObject(obj, "hwModel", fact->hwModel);
    cJSON_AddStringToObject(obj, "hwVer", fact->hwVer);
    cJSON_AddStringToObject(obj, "country", fact->country);
    cJSON_AddStringToObject(obj, "fwVersion", FW_VERSION);
    cJSON_AddStringToObject(obj, "customMac", custom_colon);
}

static void handle_info(void)
{
    devInfo_t dev;
    factoryInfo_t fact;
    cfg_get_dev_info(&dev);
    cfg_get_factory_info(&fact);

    uint8_t sta_bytes[6] = {0};
    uint8_t efuse_bytes[6] = {0};
    char sta_colon[18] = {0};
    char efuse_colon[18] = {0};
    if (esp_read_mac(sta_bytes, ESP_MAC_WIFI_STA) == ESP_OK) {
        factory_format_mac_colon(sta_bytes, sta_colon);
    }
    if (esp_efuse_mac_get_default(efuse_bytes) == ESP_OK) {
        factory_format_mac_colon(efuse_bytes, efuse_colon);
    }

    char ap_ssid[33] = {0};
    char ble_name[24] = {0};
    wifi_get_ap_ssid(ap_ssid, sizeof(ap_ssid));
    ct_prov_ble_name(ble_name, sizeof(ble_name));

    char cid[64] = {0};
    cfg_mqtt_client_id(cid, sizeof(cid));
    char ap_pass[CFG_SOFTAP_PASS_MAX + 2] = {0};
    cfg_get_softap_pass(ap_pass, sizeof(ap_pass));

    int bat_mv = battery_read_mv();
    int bat_pct = (bat_mv >= 0) ? battery_soc_from_mv(bat_mv) : -1;

    cJSON *obj = cJSON_CreateObject();
    if (obj) {
        cJSON_AddNumberToObject(obj, "code", 0);
        cJSON_AddStringToObject(obj, "cmd", "INFO");
        add_factory_fields(obj, &fact);
        cJSON_AddStringToObject(obj, "espIdf", esp_get_idf_version());
        cJSON_AddStringToObject(obj, "mac", sta_colon);
        cJSON_AddStringToObject(obj, "efuseMac", efuse_colon);
        cJSON_AddStringToObject(obj, "softApSsid", ap_ssid);
        cJSON_AddStringToObject(obj, "softApPass", ap_pass);
        cJSON_AddBoolToObject(obj, "softApPassCustom", cfg_softap_pass_is_custom());
        cJSON_AddStringToObject(obj, "bleName", ble_name);
        cJSON_AddStringToObject(obj, "deviceId", dev.deviceId);
        cJSON_AddStringToObject(obj, "clientId", cid);
        cJSON_AddBoolToObject(obj, "panelOk", app_epd_panel_ok());
        cJSON_AddNumberToObject(obj, "batteryMv", bat_mv);
        cJSON_AddNumberToObject(obj, "batteryPct", bat_pct);
    }
    memset(ap_pass, 0, sizeof(ap_pass));
    send_json_obj(obj);
}

static bool extract_json_set_cmd(const char *json_str, factory_cli_cmd_t *out)
{
    cJSON *root = json_guard_parse(json_str);
    if (!root) {
        snprintf(out->err, sizeof(out->err), "invalid json");
        return false;
    }
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        snprintf(out->err, sizeof(out->err), "json must be object");
        return false;
    }

    for (cJSON *it = root->child; it != NULL; it = it->next) {
        const char *k = it->string;
        if (!k) {
            continue;
        }
        if (strcasecmp(k, "fwVer") == 0 || strcasecmp(k, "fwVersion") == 0 ||
            strcasecmp(k, "swVer") == 0 || strcasecmp(k, "swVersion") == 0 ||
            strcasecmp(k, "fw") == 0) {
            cJSON_Delete(root);
            snprintf(out->err, sizeof(out->err), "fwVersion is read-only");
            return false;
        }
        if (!cJSON_IsString(it) || !it->valuestring) {
            cJSON_Delete(root);
            snprintf(out->err, sizeof(out->err), "field value must be string");
            return false;
        }
        const char *v = it->valuestring;
        if (strcasecmp(k, "sn") == 0) {
            if (!factory_field_valid(v, FACTORY_SN_MAX)) {
                cJSON_Delete(root);
                snprintf(out->err, sizeof(out->err), "invalid sn");
                return false;
            }
            strlcpy(out->sn, v, sizeof(out->sn));
            out->has_any = true;
        } else if (strcasecmp(k, "pn") == 0) {
            if (!factory_field_valid(v, FACTORY_PN_MAX)) {
                cJSON_Delete(root);
                snprintf(out->err, sizeof(out->err), "invalid pn");
                return false;
            }
            strlcpy(out->pn, v, sizeof(out->pn));
            out->has_any = true;
        } else if (strcasecmp(k, "hwVer") == 0 || strcasecmp(k, "hw") == 0) {
            if (!factory_field_valid(v, FACTORY_HW_MAX)) {
                cJSON_Delete(root);
                snprintf(out->err, sizeof(out->err), "invalid hwVer");
                return false;
            }
            strlcpy(out->hwVer, v, sizeof(out->hwVer));
            out->has_any = true;
        } else if (strcasecmp(k, "hwModel") == 0 || strcasecmp(k, "model") == 0) {
            if (!factory_field_valid(v, FACTORY_MODEL_MAX)) {
                cJSON_Delete(root);
                snprintf(out->err, sizeof(out->err), "invalid hwModel");
                return false;
            }
            strlcpy(out->hwModel, v, sizeof(out->hwModel));
            out->has_any = true;
        } else if (strcasecmp(k, "country") == 0) {
            if (!factory_field_valid(v, FACTORY_COUNTRY_MAX)) {
                cJSON_Delete(root);
                snprintf(out->err, sizeof(out->err), "invalid country");
                return false;
            }
            strlcpy(out->country, v, sizeof(out->country));
            out->has_any = true;
        } else if (strcasecmp(k, "mac") == 0) {
            if (v[0] == '\0' || strcasecmp(v, "clear") == 0) {
                out->clear_mac = true;
                out->mac[0] = '\0';
                out->has_any = true;
            } else if (!factory_parse_mac(v, NULL, out->mac)) {
                cJSON_Delete(root);
                snprintf(out->err, sizeof(out->err), "invalid unicast MAC");
                return false;
            } else {
                out->clear_mac = false;
                out->has_any = true;
            }
        } else {
            cJSON_Delete(root);
            snprintf(out->err, sizeof(out->err), "unknown key");
            return false;
        }
    }
    cJSON_Delete(root);
    if (!out->has_any) {
        snprintf(out->err, sizeof(out->err), "no fields specified");
        return false;
    }
    return true;
}

static void handle_set(factory_cli_cmd_t *cmd)
{
    if (cmd->kind == FACTORY_CMD_SET_JSON) {
        if (!extract_json_set_cmd(cmd->json_body, cmd)) {
            reply_err("SET", cmd->err);
            return;
        }
    }

    factoryInfo_t prev;
    cfg_get_factory_info(&prev);

    factoryInfo_t fi = {0};
    strlcpy(fi.sn, cmd->sn, sizeof(fi.sn));
    strlcpy(fi.pn, cmd->pn, sizeof(fi.pn));
    strlcpy(fi.hwVer, cmd->hwVer, sizeof(fi.hwVer));
    strlcpy(fi.hwModel, cmd->hwModel, sizeof(fi.hwModel));
    strlcpy(fi.country, cmd->country, sizeof(fi.country));
    strlcpy(fi.mac, cmd->mac, sizeof(fi.mac));

    bool mac_changed = false;
    if (fi.sn[0] || fi.pn[0] || fi.hwVer[0] || fi.hwModel[0] ||
        fi.country[0] || fi.mac[0]) {
        esp_err_t err = cfg_set_factory_info(&fi, true);
        if (err == ESP_ERR_INVALID_ARG) {
            reply_err("SET", "invalid field value");
            return;
        }
        if (err != ESP_OK) {
            reply_err("SET", "factory save failed");
            return;
        }
        if (fi.mac[0] != '\0' && strcmp(prev.mac, fi.mac) != 0) {
            mac_changed = true;
        }
    }

    if (cmd->clear_mac) {
        if (cfg_clear_factory_mac() != ESP_OK) {
            reply_err("SET", "factory mac clear failed");
            return;
        }
        if (prev.mac[0] != '\0') {
            mac_changed = true;
        }
    }

    factoryInfo_t cur;
    cfg_get_factory_info(&cur);
    evtlog_event("FACT", "uart set sn=%s pn=%s mac=%s",
                 cur.sn[0] ? cur.sn : "-",
                 cur.pn[0] ? cur.pn : "-",
                 cur.mac[0] ? cur.mac : "-");

    cJSON *obj = cJSON_CreateObject();
    if (obj) {
        cJSON_AddNumberToObject(obj, "code", 0);
        cJSON_AddStringToObject(obj, "cmd", "SET");
        add_factory_fields(obj, &cur);
        cJSON_AddBoolToObject(obj, "rebootRequired", mac_changed);
    }
    send_json_obj(obj);
}

static void dispatch_line(const char *line)
{
    if (!s_cmd) {
        return;
    }
    factory_cli_parse_line(line, s_cmd);

    switch (s_cmd->kind) {
    case FACTORY_CMD_IGNORE:
        return;
    case FACTORY_CMD_ERROR:
        reply_err(NULL, s_cmd->err);
        return;
    case FACTORY_CMD_PING: {
        cJSON *obj = cJSON_CreateObject();
        if (obj) {
            cJSON_AddNumberToObject(obj, "code", 0);
            cJSON_AddStringToObject(obj, "cmd", "PING");
            cJSON_AddStringToObject(obj, "fwVersion", FW_VERSION);
        }
        send_json_obj(obj);
        return;
    }
    case FACTORY_CMD_INFO:
        handle_info();
        return;
    case FACTORY_CMD_SET:
    case FACTORY_CMD_SET_JSON:
        handle_set(s_cmd);
        return;
    case FACTORY_CMD_FACTORY_RESET: {
        esp_err_t err = cfg_factory_reset();
        if (err != ESP_OK) {
            reply_err("FACTORY_RESET", "factory reset failed");
            return;
        }
        cJSON *obj = cJSON_CreateObject();
        if (obj) {
            cJSON_AddNumberToObject(obj, "code", 0);
            cJSON_AddStringToObject(obj, "cmd", "FACTORY_RESET");
            cJSON_AddStringToObject(obj, "msg", "rebooting");
        }
        send_json_obj(obj);
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
        return;
    }
    case FACTORY_CMD_REBOOT: {
        cJSON *obj = cJSON_CreateObject();
        if (obj) {
            cJSON_AddNumberToObject(obj, "code", 0);
            cJSON_AddStringToObject(obj, "cmd", "REBOOT");
            cJSON_AddStringToObject(obj, "msg", "rebooting");
        }
        send_json_obj(obj);
        vTaskDelay(pdMS_TO_TICKS(150));
        esp_restart();
        return;
    }
    case FACTORY_CMD_HELP: {
        static const char *const cmds[] = {
            "AT+PING",
            "AT+INFO",
            "AT+FACTORY=sn=...,pn=...,hwModel=...,hwVer=...,country=...,mac=...",
            "AT+FACTORY={...}",
            "AT+FACTORY_RESET",
            "AT+REBOOT",
        };
        cJSON *obj = cJSON_CreateObject();
        if (obj) {
            cJSON_AddNumberToObject(obj, "code", 0);
            cJSON_AddStringToObject(obj, "cmd", "HELP");
            cJSON *arr = cJSON_AddArrayToObject(obj, "commands");
            if (arr) {
                for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
                    cJSON_AddItemToArray(arr, cJSON_CreateString(cmds[i]));
                }
            }
        }
        send_json_obj(obj);
        return;
    }
    }
}

static void factory_cli_task(void *arg)
{
    (void)arg;
    uint8_t buf[64];
    bool overflow = false;

    for (;;) {
        int n = uart_read_bytes(UART_NUM_0, buf, sizeof(buf), pdMS_TO_TICKS(100));
        if (n <= 0) {
            continue;
        }
        for (int i = 0; i < n; i++) {
            uint8_t ch = buf[i];
            if (ch == '\r' || ch == '\n') {
                if (overflow) {
                    s_rxLen = 0;
                    overflow = false;
                    reply_err(NULL, "command line too long");
                } else if (s_rxLen > 0) {
                    s_rxLine[s_rxLen] = '\0';
                    dispatch_line(s_rxLine);
                    s_rxLen = 0;
                }
                continue;
            }
            if (overflow) {
                continue;
            }
            if (s_rxLen + 1 < FCLI_LINE_MAX) {
                s_rxLine[s_rxLen++] = (char)ch;
            } else {
                overflow = true;
            }
        }
    }
}

void factory_cli_start(void)
{
    if (s_started) {
        return;
    }
    if (!s_rxLine) {
        s_rxLine = heap_caps_calloc(1, FCLI_LINE_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_rxLine) {
            s_rxLine = calloc(1, FCLI_LINE_MAX);
        }
    }
    if (!s_cmd) {
        s_cmd = heap_caps_calloc(1, sizeof(*s_cmd), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_cmd) {
            s_cmd = calloc(1, sizeof(*s_cmd));
        }
    }
    if (!s_rxLine || !s_cmd) {
        free(s_rxLine);
        s_rxLine = NULL;
        free(s_cmd);
        s_cmd = NULL;
        ESP_LOGW(TAG, "factory_cli buffer alloc failed");
        return;
    }
    /* TX buffer size 0 keeps blocking ROM/VFS TX so ESP_LOG & printf stay synchronous. */
    esp_err_t err = uart_driver_install(UART_NUM_0, FCLI_RX_BUF_SZ, 0, 0, NULL, 0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "uart0 rx install failed: %s", esp_err_to_name(err));
        return;
    }
    if (xTaskCreate(factory_cli_task, "factory_cli", FCLI_STACK_BYTES, NULL,
                    FCLI_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGW(TAG, "factory_cli task create failed");
        return;
    }
    s_started = true;
    ESP_LOGI(TAG, "UART0 factory CLI ready (AT+PING / AT+INFO / AT+FACTORY=...)");
}

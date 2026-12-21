/**
 * @file config.c
 * @brief Device configuration persisted in NVS
 *
 * First boot (empty NVS) burns a random 8-hex deviceId used for:
 *   MQTT clientId = ek410-{deviceId}
 *   SoftAP SSID   = EK410_<MAC6> (last 3 bytes of STA / base MAC; see ct_prov_softap_ssid)
 *   display name  = EK410-{deviceId}
 * NeoMind topics: device/ek410_Eink/{deviceId}/uplink|downlink
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "evtlog.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_mac.h"
#include "esp_random.h"

#include "config.h"
#include "last_frame.h"
#include "version.h"

#define TAG "-->CFG"
#define NS "epcfg"
/* Survives cfg_factory_reset — line-burned SN / hw fields only. */
#define FACTORY_NS "factory"

static devInfo_t g_devInfo = {0};
static factoryInfo_t g_factory = {0};
static securityAttr_t s_sec = { .lanHttpEnabled = true };
static portMUX_TYPE s_cfgMux = portMUX_INITIALIZER_UNLOCKED;
static volatile int s_powerModeCache = POWER_MODE_ALWAYS;

static bool softap_pass_valid(const char *s)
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
    return true;
}

static void security_load_cache(void)
{
    securityAttr_t loaded = { .lanHttpEnabled = true };
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        int32_t v = 0;
        if (nvs_get_i32(h, "lanhttp", &v) == ESP_OK) {
            loaded.lanHttpEnabled = (v != 0);
        }
        v = 0;
        if (nvs_get_i32(h, "authcfg", &v) == ESP_OK && v != 0) {
            size_t ulen = sizeof(loaded.username);
            size_t slen = sizeof(loaded.salt);
            size_t hlen = sizeof(loaded.hash);
            if (nvs_get_str(h, "authusr", loaded.username, &ulen) == ESP_OK &&
                loaded.username[0] != '\0' &&
                nvs_get_blob(h, "authslt", loaded.salt, &slen) == ESP_OK &&
                slen == sizeof(loaded.salt) &&
                nvs_get_blob(h, "authhsh", loaded.hash, &hlen) == ESP_OK &&
                hlen == sizeof(loaded.hash)) {
                loaded.authConfigured = true;
            }
        }
        char ap_tmp[CFG_SOFTAP_PASS_MAX + 2] = {0};
        size_t aplen = sizeof(ap_tmp);
        if (nvs_get_str(h, "appass", ap_tmp, &aplen) == ESP_OK &&
            softap_pass_valid(ap_tmp) &&
            strcmp(ap_tmp, CFG_SOFTAP_PASS_DEFAULT) != 0) {
            loaded.softApPassCustom = true;
        }
        memset(ap_tmp, 0, sizeof(ap_tmp));
        nvs_close(h);
    }
    portENTER_CRITICAL(&s_cfgMux);
    s_sec = loaded;
    portEXIT_CRITICAL(&s_cfgMux);
}

static bool factory_field_ok(const char *s, size_t max_len)
{
    if (!s || s[0] == '\0' || strlen(s) > max_len) {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        /* Printable ASCII without space — barcode / label safe. */
        if (*p < 0x21 || *p > 0x7e) {
            return false;
        }
    }
    return true;
}

static void factory_load_cache(void)
{
    memset(&g_factory, 0, sizeof(g_factory));
    nvs_handle_t h;
    if (nvs_open(FACTORY_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(g_factory.sn);
    (void)nvs_get_str(h, "sn", g_factory.sn, &len);
    len = sizeof(g_factory.pn);
    (void)nvs_get_str(h, "pn", g_factory.pn, &len);
    len = sizeof(g_factory.hwVer);
    (void)nvs_get_str(h, "hwVer", g_factory.hwVer, &len);
    len = sizeof(g_factory.hwModel);
    (void)nvs_get_str(h, "hwModel", g_factory.hwModel, &len);
    len = sizeof(g_factory.country);
    (void)nvs_get_str(h, "country", g_factory.country, &len);
    {
        char raw_mac[24] = {0};
        len = sizeof(raw_mac);
        if (nvs_get_str(h, "mac", raw_mac, &len) == ESP_OK && raw_mac[0] != '\0') {
            if (!factory_parse_mac(raw_mac, NULL, g_factory.mac)) {
                g_factory.mac[0] = '\0';
                ESP_LOGW(TAG, "ignoring invalid factory mac in NVS");
            }
        }
    }
    nvs_close(h);
}

static void ensure_device_identity(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }

    char uid[17] = {0};
    size_t len = sizeof(uid);
    bool fresh = false;
    if (nvs_get_str(h, "uid", uid, &len) != ESP_OK || uid[0] == '\0') {
        uint8_t r[4];
        esp_fill_random(r, sizeof(r));
        snprintf(uid, sizeof(uid), "%02x%02x%02x%02x", r[0], r[1], r[2], r[3]);
        nvs_set_str(h, "uid", uid);
        fresh = true;
    }
    strlcpy(g_devInfo.deviceId, uid, sizeof(g_devInfo.deviceId));

    char name[33] = {0};
    len = sizeof(name);
    if (nvs_get_str(h, "name", name, &len) != ESP_OK || name[0] == '\0') {
        snprintf(name, sizeof(name), "EK410-%s", uid);
        nvs_set_str(h, "name", name);
        fresh = true;
    }

    char cid[64] = {0};
    len = sizeof(cid);
    if (nvs_get_str(h, "cid", cid, &len) != ESP_OK || cid[0] == '\0') {
        /* MQTT client id; NeoMind topics use deviceId, not clientId */
        snprintf(cid, sizeof(cid), "ek410-%s", uid);
        nvs_set_str(h, "cid", cid);
        fresh = true;
    }

    /* Default MQTT port/qos/transport; host left empty until broker is set. */
    int32_t port = 0;
    if (nvs_get_i32(h, "port", &port) != ESP_OK) {
        nvs_set_i32(h, "port", 1883);
        fresh = true;
    }
    int32_t qos = 0;
    if (nvs_get_i32(h, "qos", &qos) != ESP_OK) {
        nvs_set_i32(h, "qos", 1);
        fresh = true;
    }
    int32_t transport = 0;
    if (nvs_get_i32(h, "tls", &transport) != ESP_OK) {
        nvs_set_i32(h, "tls", MQTT_TRANSPORT_TCP);
        fresh = true;
    }

    if (fresh) {
        nvs_commit(h);
        ESP_LOGI(TAG, "device identity burned: uid=%s name=%s cid=%s", uid, name, cid);
    }
    nvs_close(h);
}

void config_open(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    factory_load_cache();

    if (g_factory.mac[0] != '\0') {
        uint8_t custom_mac[6];
        if (factory_parse_mac(g_factory.mac, custom_mac, NULL)) {
            esp_err_t merr = esp_base_mac_addr_set(custom_mac);
            if (merr == ESP_OK) {
                ESP_LOGI(TAG, "custom base MAC applied from factory NVS: %s", g_factory.mac);
            } else {
                ESP_LOGW(TAG, "esp_base_mac_addr_set failed: %s", esp_err_to_name(merr));
            }
        }
    }

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(g_devInfo.mac, sizeof(g_devInfo.mac), "%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    strlcpy(g_devInfo.fwVersion, FW_VERSION, sizeof(g_devInfo.fwVersion));
    strlcpy(g_devInfo.panel, "EK410 7.09\" 1600x1200 6c", sizeof(g_devInfo.panel));
    ensure_device_identity();
    security_load_cache();
    powerAttr_t p;
    cfg_get_power_attr(&p);
    s_powerModeCache = p.mode;
}

bool config_has_wifi(void)
{
    wifiAttr_t wifi;
    cfg_get_wifi_attr(&wifi);
    return wifi.ssid[0] != '\0';
}

bool config_is_provisioned(void)
{
    /* NeoMind-ready: home Wi-Fi + broker. STA starts on Wi-Fi alone. */
    mqttAttr_t mqtt;
    cfg_get_mqtt_attr(&mqtt);
    return config_has_wifi() && mqtt.host[0] != '\0';
}

void cfg_get_wifi_attr(wifiAttr_t *wifi)
{
    nvs_handle_t h;
    memset(wifi, 0, sizeof(*wifi));
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(wifi->ssid);
    nvs_get_str(h, "ssid", wifi->ssid, &len);
    len = sizeof(wifi->password);
    nvs_get_str(h, "pass", wifi->password, &len);
    nvs_close(h);
}

esp_err_t cfg_set_wifi_attr(const wifiAttr_t *wifi)
{
    if (!wifi) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi attr open failed: %s", esp_err_to_name(err));
        return err;
    }
    err = nvs_set_str(h, "ssid", wifi->ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, "pass", wifi->password);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi attr save failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "wifi attr saved (ssid=%s)", wifi->ssid);
    return ESP_OK;
}

const char *mqtt_transport_str(int transport)
{
    return (transport == MQTT_TRANSPORT_TLS) ? "mqtts" : "mqtt";
}

int mqtt_transport_from_str(const char *s)
{
    if (!s || !s[0]) {
        return MQTT_TRANSPORT_TCP;
    }
    if (!strcasecmp(s, "mqtts") || !strcasecmp(s, "tls") || !strcasecmp(s, "ssl")) {
        return MQTT_TRANSPORT_TLS;
    }
    return MQTT_TRANSPORT_TCP;
}

int mqtt_default_port(int transport)
{
    return (transport == MQTT_TRANSPORT_TLS) ? 8883 : 1883;
}

/* MQTTS custom CA — PSRAM-backed on demand (3 KB kept out of internal DRAM). */
static char *s_mqtt_ca;
static bool s_mqtt_ca_loaded;

static char *mqtt_ca_buf_ensure(void)
{
    portENTER_CRITICAL(&s_cfgMux);
    char *existing = s_mqtt_ca;
    portEXIT_CRITICAL(&s_cfgMux);
    if (existing) {
        return existing;
    }
    char *buf = heap_caps_calloc(1, MQTT_CA_PEM_MAX,
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        buf = calloc(1, MQTT_CA_PEM_MAX);
    }
    if (!buf) {
        return NULL;
    }
    portENTER_CRITICAL(&s_cfgMux);
    if (!s_mqtt_ca) {
        s_mqtt_ca = buf;
        buf = NULL;
    }
    existing = s_mqtt_ca;
    portEXIT_CRITICAL(&s_cfgMux);
    free(buf);
    return existing;
}

static void mqtt_ca_load_from_nvs(void)
{
    /* Heap — do not put MQTT_CA_PEM_MAX (3 KB) on httpd / sys_evt stack. */
    char *tmp = calloc(1, MQTT_CA_PEM_MAX);
    if (!tmp) {
        ESP_LOGW(TAG, "mqtt CA load skipped — OOM");
        return;
    }
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = MQTT_CA_PEM_MAX;
        nvs_get_str(h, "mqca", tmp, &len);
        nvs_close(h);
    }
    char *buf = (tmp[0] != '\0') ? mqtt_ca_buf_ensure() : NULL;
    portENTER_CRITICAL(&s_cfgMux);
    if (!s_mqtt_ca_loaded) {
        if (buf && tmp[0] != '\0') {
            strlcpy(buf, tmp, MQTT_CA_PEM_MAX);
            s_mqtt_ca_loaded = true;
        } else if (tmp[0] == '\0') {
            s_mqtt_ca_loaded = true;
        }
    }
    portEXIT_CRITICAL(&s_cfgMux);
    free(tmp);
}

const char *cfg_mqtt_ca_pem(void)
{
    portENTER_CRITICAL(&s_cfgMux);
    bool loaded = s_mqtt_ca_loaded;
    portEXIT_CRITICAL(&s_cfgMux);
    if (!loaded) {
        mqtt_ca_load_from_nvs();
    }
    portENTER_CRITICAL(&s_cfgMux);
    const char *ret = s_mqtt_ca ? s_mqtt_ca : "";
    portEXIT_CRITICAL(&s_cfgMux);
    return ret;
}

esp_err_t cfg_set_mqtt_ca_pem(const char *pem)
{
    portENTER_CRITICAL(&s_cfgMux);
    bool loaded = s_mqtt_ca_loaded;
    portEXIT_CRITICAL(&s_cfgMux);
    if (!loaded) {
        mqtt_ca_load_from_nvs();
    }
    if (!pem) {
        pem = "";
    }

    char *buf = (pem[0] != '\0') ? mqtt_ca_buf_ensure() : NULL;
    if (pem[0] != '\0' && !buf) {
        return ESP_ERR_NO_MEM;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mqtt CA nvs_open: %s", esp_err_to_name(err));
        return err;
    }
    err = nvs_set_str(h, "mqca", pem);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mqtt CA persist failed: %s", esp_err_to_name(err));
        return err;
    }
    portENTER_CRITICAL(&s_cfgMux);
    if (pem[0] != '\0' && buf) {
        strlcpy(buf, pem, MQTT_CA_PEM_MAX);
    } else if (s_mqtt_ca) {
        s_mqtt_ca[0] = '\0';
    }
    s_mqtt_ca_loaded = true;
    size_t saved_len = s_mqtt_ca ? strlen(s_mqtt_ca) : 0;
    portEXIT_CRITICAL(&s_cfgMux);
    ESP_LOGI(TAG, "mqtt CA PEM saved (%u bytes)", (unsigned)saved_len);
    return ESP_OK;
}

void cfg_get_mqtt_attr(mqttAttr_t *mqtt)
{
    nvs_handle_t h;
    memset(mqtt, 0, sizeof(*mqtt));
    mqtt->port = 1883;
    mqtt->qos = 1;
    mqtt->transport = MQTT_TRANSPORT_TCP;
    mqtt->tlsVerify = true;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(mqtt->host);
    nvs_get_str(h, "host", mqtt->host, &len);
    len = sizeof(mqtt->clientId);
    nvs_get_str(h, "cid", mqtt->clientId, &len);
    int32_t v = 0;
    if (nvs_get_i32(h, "port", &v) == ESP_OK) {
        mqtt->port = (int)v;
    }
    if (nvs_get_i32(h, "qos", &v) == ESP_OK) {
        mqtt->qos = (int)v;
    }
    if (nvs_get_i32(h, "tls", &v) == ESP_OK) {
        mqtt->transport = (v == MQTT_TRANSPORT_TLS) ? MQTT_TRANSPORT_TLS : MQTT_TRANSPORT_TCP;
    }
    if (nvs_get_i32(h, "mqverify", &v) == ESP_OK) {
        mqtt->tlsVerify = (v != 0);
    }
    len = sizeof(mqtt->username);
    nvs_get_str(h, "mquser", mqtt->username, &len);
    len = sizeof(mqtt->password);
    nvs_get_str(h, "mqpass", mqtt->password, &len);
    nvs_close(h);

    if (mqtt->clientId[0] == '\0') {
        if (g_devInfo.deviceId[0]) {
            snprintf(mqtt->clientId, sizeof(mqtt->clientId), "ek410-%s", g_devInfo.deviceId);
        } else {
            snprintf(mqtt->clientId, sizeof(mqtt->clientId), "ek410-%s", g_devInfo.mac);
        }
    }
    if (mqtt->port <= 0) {
        mqtt->port = mqtt_default_port(mqtt->transport);
    }
    if (mqtt->qos < 0 || mqtt->qos > 2) {
        mqtt->qos = 1;
    }
}

esp_err_t cfg_set_mqtt_attr(const mqttAttr_t *mqtt)
{
    if (!mqtt) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    int transport = (mqtt->transport == MQTT_TRANSPORT_TLS) ? MQTT_TRANSPORT_TLS : MQTT_TRANSPORT_TCP;
    int port = mqtt->port > 0 ? mqtt->port : mqtt_default_port(transport);
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mqtt attr nvs_open: %s", esp_err_to_name(err));
        return err;
    }
    do {
        if ((err = nvs_set_str(h, "host", mqtt->host)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_str(h, "cid", mqtt->clientId)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_i32(h, "port", (int32_t)port)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_i32(h, "qos", (int32_t)mqtt->qos)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_i32(h, "tls", (int32_t)transport)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_i32(h, "mqverify", mqtt->tlsVerify ? 1 : 0)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_str(h, "mquser", mqtt->username)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_str(h, "mqpass", mqtt->password)) != ESP_OK) {
            break;
        }
        err = nvs_commit(h);
    } while (0);
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mqtt attr persist failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "mqtt attr saved (%s://%s:%d verify=%d)",
             mqtt_transport_str(transport), mqtt->host, port,
             mqtt->tlsVerify ? 1 : 0);
    return ESP_OK;
}

void cfg_get_dev_info(devInfo_t *info)
{
    nvs_handle_t h;
    *info = g_devInfo;
    if (info->deviceId[0] == '\0') {
        /* Reload uid if config_open path skipped somehow. */
        if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
            size_t len = sizeof(info->deviceId);
            nvs_get_str(h, "uid", info->deviceId, &len);
            nvs_close(h);
        }
    }
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(info->devName);
        if (nvs_get_str(h, "name", info->devName, &len) != ESP_OK || info->devName[0] == '\0') {
            if (info->deviceId[0]) {
                snprintf(info->devName, sizeof(info->devName), "EK410-%s", info->deviceId);
            } else {
                snprintf(info->devName, sizeof(info->devName), "EK410-%s", info->mac + 6);
            }
        }
        nvs_close(h);
    } else if (info->devName[0] == '\0') {
        snprintf(info->devName, sizeof(info->devName), "EK410-%s",
                 info->deviceId[0] ? info->deviceId : info->mac + 6);
    }
}

esp_err_t cfg_set_dev_name(const char *name)
{
    /* Stored in the 33-byte devInfo_t.devName — NVS itself would take 4000,
     * but cfg_get_dev_info could then never read it back. */
    if (!name || name[0] == '\0' || strlen(name) >= sizeof(((devInfo_t *)0)->devName)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, "name", name);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "dev name saved (%s)", name);
    }
    return err;
}

const char *power_mode_str(int mode)
{
    switch (mode) {
    case POWER_MODE_CYCLE:
        return "cycle";
    case POWER_MODE_HIBERNATE:
        return "hibernate";
    default:
        return "always";
    }
}

int power_mode_from_str(const char *s)
{
    if (!s || !s[0]) {
        return POWER_MODE_ALWAYS;
    }
    if (!strcasecmp(s, "cycle") || !strcasecmp(s, "timed")) {
        return POWER_MODE_CYCLE;
    }
    if (!strcasecmp(s, "hibernate") || !strcasecmp(s, "sleep") || !strcasecmp(s, "off")) {
        return POWER_MODE_HIBERNATE;
    }
    return POWER_MODE_ALWAYS;
}

const char *img_quality_str(int q)
{
    return (q == IMG_QUALITY_SPEED) ? "speed" : "quality";
}

int img_quality_from_str(const char *s)
{
    if (s && (!strcasecmp(s, "speed") || !strcasecmp(s, "fast"))) {
        return IMG_QUALITY_SPEED;
    }
    return IMG_QUALITY_QUALITY;
}

static int clamp_wake_sec(int sec)
{
    if (sec <= 0) {
        return POWER_WAKE_SEC_DEFAULT;
    }
    if (sec < POWER_WAKE_SEC_MIN) {
        return POWER_WAKE_SEC_MIN;
    }
    if (sec > POWER_WAKE_SEC_MAX) {
        return POWER_WAKE_SEC_MAX;
    }
    return sec;
}

int cfg_power_mode(void)
{
    return s_powerModeCache;
}

void cfg_get_power_attr(powerAttr_t *p)
{
    nvs_handle_t h;
    memset(p, 0, sizeof(*p));
    p->mode = POWER_MODE_ALWAYS;
    p->sleepMin = 0;
    p->wakeSec = POWER_WAKE_SEC_DEFAULT;
    p->batteryAdcGpio = 0;
    p->batteryDivMv = 4200;
    p->ledGpio = 0;
    p->imageQuality = IMG_QUALITY_QUALITY;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    int32_t v = 0;
    if (nvs_get_i32(h, "sleepmin", &v) == ESP_OK) {
        p->sleepMin = (int)v;
        if (p->sleepMin < 0) {
            p->sleepMin = 0;
        } else if (p->sleepMin > POWER_SLEEP_MIN_MAX) {
            p->sleepMin = POWER_SLEEP_MIN_MAX;
        }
    }
    if (nvs_get_i32(h, "wakesec", &v) == ESP_OK) {
        p->wakeSec = clamp_wake_sec((int)v);
    }
    if (nvs_get_i32(h, "pwrmode", &v) == ESP_OK) {
        if (v == POWER_MODE_CYCLE || v == POWER_MODE_HIBERNATE) {
            p->mode = (int)v;
        } else {
            p->mode = POWER_MODE_ALWAYS;
        }
    } else if (p->sleepMin > 0) {
        /* Legacy NVS: sleepMin alone meant timed cycle. */
        p->mode = POWER_MODE_CYCLE;
    }
    if (nvs_get_i32(h, "batadc", &v) == ESP_OK) {
        p->batteryAdcGpio = (int)v;
    }
    if (nvs_get_i32(h, "batmv", &v) == ESP_OK && v > 0) {
        p->batteryDivMv = (int)v;
    }
    if (nvs_get_i32(h, "ledgpio", &v) == ESP_OK) {
        p->ledGpio = (int)v;
    }
    if (nvs_get_i32(h, "imgqual", &v) == ESP_OK) {
        p->imageQuality = (v == IMG_QUALITY_SPEED) ? IMG_QUALITY_SPEED : IMG_QUALITY_QUALITY;
    }
    size_t len = sizeof(p->wakeUrl);
    nvs_get_str(h, "wakeurl", p->wakeUrl, &len);
    nvs_close(h);
}

bool cfg_mqtt_host_empty(void)
{
    /* For callers on small stacks: answers without building a 270-byte
     * mqttAttr_t (cfg_get_mqtt_attr). */
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return true;
    }
    char head[4];
    size_t len = sizeof(head);
    esp_err_t err = nvs_get_str(h, "host", head, &len);
    nvs_close(h);
    if (err == ESP_OK) {
        return head[0] == '\0';
    }
    return err == ESP_ERR_NVS_NOT_FOUND;
}

int cfg_mqtt_qos(void)
{
    /* Same clamping as cfg_get_mqtt_attr(). */
    nvs_handle_t h;
    int32_t v = 1;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return 1;
    }
    if (nvs_get_i32(h, "qos", &v) != ESP_OK || v < 0 || v > 2) {
        v = 1;
    }
    nvs_close(h);
    return (int)v;
}

void cfg_mqtt_client_id(char *out, size_t len)
{
    /* Same resolution as cfg_get_mqtt_attr().clientId. */
    nvs_handle_t h;
    if (!out || len == 0) {
        return;
    }
    out[0] = '\0';
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        size_t n = len;
        nvs_get_str(h, "cid", out, &n);
        nvs_close(h);
    }
    if (out[0] == '\0') {
        snprintf(out, len, "ek410-%s",
                 g_devInfo.deviceId[0] ? g_devInfo.deviceId : g_devInfo.mac);
    }
}

void cfg_device_id(char *out, size_t len)
{
    if (out && len) {
        strlcpy(out, g_devInfo.deviceId, len);
    }
}

void cfg_dev_name(char *out, size_t len)
{
    /* Same fallbacks as cfg_get_dev_info(). */
    nvs_handle_t h;
    if (!out || len == 0) {
        return;
    }
    out[0] = '\0';
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        size_t n = len;
        esp_err_t err = nvs_get_str(h, "name", out, &n);
        nvs_close(h);
        if (err == ESP_OK && out[0] != '\0') {
            return;
        }
    } else if (g_devInfo.devName[0] != '\0') {
        strlcpy(out, g_devInfo.devName, len);
        return;
    }
    snprintf(out, len, "EK410-%s",
             g_devInfo.deviceId[0] ? g_devInfo.deviceId : g_devInfo.mac + 6);
}

const char *cfg_fw_version(void)
{
    return g_devInfo.fwVersion;
}

const char *cfg_panel_name(void)
{
    return g_devInfo.panel;
}

esp_err_t cfg_set_power_attr(const powerAttr_t *p)
{
    if (!p) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    int mode = p->mode;
    if (mode != POWER_MODE_CYCLE && mode != POWER_MODE_HIBERNATE) {
        mode = POWER_MODE_ALWAYS;
    }
    int sleepMin = p->sleepMin < 0 ? 0 : p->sleepMin;
    if (mode == POWER_MODE_CYCLE) {
        if (sleepMin < 1) {
            sleepMin = 60;
        }
        if (sleepMin > POWER_SLEEP_MIN_MAX) {
            sleepMin = POWER_SLEEP_MIN_MAX;
        }
    } else {
        sleepMin = 0;
    }
    int wakeSec = clamp_wake_sec(p->wakeSec);
    int imageQuality =
        (p->imageQuality == IMG_QUALITY_SPEED) ? IMG_QUALITY_SPEED : IMG_QUALITY_QUALITY;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "power attr nvs_open: %s", esp_err_to_name(err));
        return err;
    }
    do {
        if ((err = nvs_set_i32(h, "pwrmode", (int32_t)mode)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_i32(h, "sleepmin", (int32_t)sleepMin)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_i32(h, "wakesec", (int32_t)wakeSec)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_i32(h, "batadc", (int32_t)p->batteryAdcGpio)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_i32(h, "batmv", (int32_t)p->batteryDivMv)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_i32(h, "ledgpio", (int32_t)p->ledGpio)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_i32(h, "imgqual", (int32_t)imageQuality)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_str(h, "wakeurl", p->wakeUrl)) != ESP_OK) {
            break;
        }
        err = nvs_commit(h);
    } while (0);
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "power attr save failed: %s", esp_err_to_name(err));
        return err;
    }
    s_powerModeCache = mode;
    ESP_LOGI(TAG, "power attr saved (mode=%s, sleep=%dmin, wake=%ds, img=%s, wakeUrl=%s)",
             power_mode_str(mode), sleepMin, wakeSec, img_quality_str(imageQuality),
             p->wakeUrl[0] ? p->wakeUrl : "-");
    return ESP_OK;
}

bool cfg_ble_prov_boot_get(void)
{
    nvs_handle_t h;
    int32_t v = 0;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    nvs_get_i32(h, "bleboot", &v);
    nvs_close(h);
    return v != 0;
}

void cfg_ble_prov_boot_set(bool on)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_i32(h, "bleboot", on ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "bleboot=%d", on ? 1 : 0);
}

bool cfg_softap_pending_get(void)
{
    nvs_handle_t h;
    int32_t v = 0;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    nvs_get_i32(h, "apnding", &v);
    nvs_close(h);
    return v != 0;
}

void cfg_softap_pending_set(bool on)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_i32(h, "apnding", on ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

static int s_bleIdleSec;
static bool s_bleIdleLoaded;

int cfg_ble_idle_sec_get(void)
{
    portENTER_CRITICAL(&s_cfgMux);
    if (s_bleIdleLoaded) {
        int cached = s_bleIdleSec;
        portEXIT_CRITICAL(&s_cfgMux);
        return cached;
    }
    portEXIT_CRITICAL(&s_cfgMux);

    nvs_handle_t h;
    int32_t v = 0;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_i32(h, "bleidle", &v);
        nvs_close(h);
    }
    if (v < 0) {
        v = 0;
    }
    /* Match wifi.c PROV_WINDOW_MAX_MS (15 min) — longer values only delayed close. */
    if (v > 15 * 60) {
        v = 15 * 60;
    }
    portENTER_CRITICAL(&s_cfgMux);
    if (!s_bleIdleLoaded) {
        s_bleIdleSec = (int)v;
        s_bleIdleLoaded = true;
    }
    int out = s_bleIdleSec;
    portEXIT_CRITICAL(&s_cfgMux);
    return out;
}

void cfg_ble_idle_sec_set(int sec)
{
    if (sec < 0) {
        sec = 0;
    }
    if (sec > 15 * 60) {
        sec = 15 * 60;
    }
    portENTER_CRITICAL(&s_cfgMux);
    s_bleIdleSec = sec;
    s_bleIdleLoaded = true;
    portEXIT_CRITICAL(&s_cfgMux);

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_i32(h, "bleidle", sec);
    nvs_commit(h);
    nvs_close(h);
}

void cfg_get_factory_info(factoryInfo_t *out)
{
    if (!out) {
        return;
    }
    portENTER_CRITICAL(&s_cfgMux);
    *out = g_factory;
    portEXIT_CRITICAL(&s_cfgMux);
}

void cfg_factory_sn(char *out, size_t len)
{
    if (!out || len == 0) {
        return;
    }
    portENTER_CRITICAL(&s_cfgMux);
    strlcpy(out, g_factory.sn, len);
    portEXIT_CRITICAL(&s_cfgMux);
}

bool cfg_factory_sn_present(void)
{
    portENTER_CRITICAL(&s_cfgMux);
    bool present = (g_factory.sn[0] != '\0');
    portEXIT_CRITICAL(&s_cfgMux);
    return present;
}

esp_err_t cfg_set_factory_info(const factoryInfo_t *in, bool overwrite)
{
    if (!in) {
        return ESP_ERR_INVALID_ARG;
    }
    bool any = false;
    char norm_mac[FACTORY_MAC_HEX_LEN + 1] = {0};
    if (in->sn[0]) {
        if (!factory_field_valid(in->sn, FACTORY_SN_MAX)) {
            return ESP_ERR_INVALID_ARG;
        }
        any = true;
    }
    if (in->pn[0]) {
        if (!factory_field_valid(in->pn, FACTORY_PN_MAX)) {
            return ESP_ERR_INVALID_ARG;
        }
        any = true;
    }
    if (in->hwVer[0]) {
        if (!factory_field_valid(in->hwVer, FACTORY_HW_MAX)) {
            return ESP_ERR_INVALID_ARG;
        }
        any = true;
    }
    if (in->hwModel[0]) {
        if (!factory_field_valid(in->hwModel, FACTORY_MODEL_MAX)) {
            return ESP_ERR_INVALID_ARG;
        }
        any = true;
    }
    if (in->country[0]) {
        if (!factory_field_valid(in->country, FACTORY_COUNTRY_MAX)) {
            return ESP_ERR_INVALID_ARG;
        }
        any = true;
    }
    if (in->mac[0]) {
        if (!factory_parse_mac(in->mac, NULL, norm_mac)) {
            return ESP_ERR_INVALID_ARG;
        }
        any = true;
    }
    if (!any) {
        return ESP_ERR_INVALID_ARG;
    }

    if (in->sn[0] && g_factory.sn[0] && strcmp(g_factory.sn, in->sn) != 0 && !overwrite) {
        return ESP_ERR_INVALID_STATE;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(FACTORY_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    do {
        if (in->sn[0]) {
            if ((err = nvs_set_str(h, "sn", in->sn)) != ESP_OK) {
                break;
            }
        }
        if (in->pn[0]) {
            if ((err = nvs_set_str(h, "pn", in->pn)) != ESP_OK) {
                break;
            }
        }
        if (in->hwVer[0]) {
            if ((err = nvs_set_str(h, "hwVer", in->hwVer)) != ESP_OK) {
                break;
            }
        }
        if (in->hwModel[0]) {
            if ((err = nvs_set_str(h, "hwModel", in->hwModel)) != ESP_OK) {
                break;
            }
        }
        if (in->country[0]) {
            if ((err = nvs_set_str(h, "country", in->country)) != ESP_OK) {
                break;
            }
        }
        if (norm_mac[0]) {
            if ((err = nvs_set_str(h, "mac", norm_mac)) != ESP_OK) {
                break;
            }
        }
        err = nvs_commit(h);
    } while (0);
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "factory info persist failed: %s", esp_err_to_name(err));
        return err;
    }
    portENTER_CRITICAL(&s_cfgMux);
    if (in->sn[0]) {
        strlcpy(g_factory.sn, in->sn, sizeof(g_factory.sn));
    }
    if (in->pn[0]) {
        strlcpy(g_factory.pn, in->pn, sizeof(g_factory.pn));
    }
    if (in->hwVer[0]) {
        strlcpy(g_factory.hwVer, in->hwVer, sizeof(g_factory.hwVer));
    }
    if (in->hwModel[0]) {
        strlcpy(g_factory.hwModel, in->hwModel, sizeof(g_factory.hwModel));
    }
    if (in->country[0]) {
        strlcpy(g_factory.country, in->country, sizeof(g_factory.country));
    }
    if (norm_mac[0]) {
        strlcpy(g_factory.mac, norm_mac, sizeof(g_factory.mac));
    }
    factoryInfo_t log_copy = g_factory;
    portEXIT_CRITICAL(&s_cfgMux);
    ESP_LOGI(TAG, "factory info saved sn=%s pn=%s hwVer=%s hwModel=%s country=%s mac=%s",
             log_copy.sn[0] ? log_copy.sn : "-",
             log_copy.pn[0] ? log_copy.pn : "-",
             log_copy.hwVer[0] ? log_copy.hwVer : "-",
             log_copy.hwModel[0] ? log_copy.hwModel : "-",
             log_copy.country[0] ? log_copy.country : "-",
             log_copy.mac[0] ? log_copy.mac : "-");
    return ESP_OK;
}

esp_err_t cfg_clear_factory_mac(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(FACTORY_NS, NVS_READWRITE, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        portENTER_CRITICAL(&s_cfgMux);
        g_factory.mac[0] = '\0';
        portEXIT_CRITICAL(&s_cfgMux);
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_key(h, "mac");
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK) {
        portENTER_CRITICAL(&s_cfgMux);
        g_factory.mac[0] = '\0';
        portEXIT_CRITICAL(&s_cfgMux);
        ESP_LOGI(TAG, "factory custom MAC cleared (reboot to revert to eFuse MAC)");
    }
    return err;
}

esp_err_t cfg_factory_reset(void)
{
    /* Keep burned device identity so SoftAP / NeoMind deviceId stay stable.
     * Namespace "factory" (SN / hw) is not opened here — line data stays. */
    char uid[17] = {0};
    char cid[64] = {0};
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "factory reset nvs_open: %s", esp_err_to_name(err));
        return err;
    }
    size_t len = sizeof(uid);
    nvs_get_str(h, "uid", uid, &len);
    len = sizeof(cid);
    nvs_get_str(h, "cid", cid, &len);
    err = nvs_erase_all(h);
    if (err == ESP_OK && uid[0] != '\0') {
        err = nvs_set_str(h, "uid", uid);
    }
    if (err == ESP_OK) {
        if (cid[0] != '\0') {
            err = nvs_set_str(h, "cid", cid);
        } else if (uid[0] != '\0') {
            char rebuilt[64];
            snprintf(rebuilt, sizeof(rebuilt), "ek410-%s", uid);
            err = nvs_set_str(h, "cid", rebuilt);
        }
    }
    if (err == ESP_OK) {
        err = nvs_set_i32(h, "port", 1883);
    }
    if (err == ESP_OK) {
        err = nvs_set_i32(h, "qos", 1);
    }
    if (err == ESP_OK) {
        err = nvs_set_i32(h, "tls", MQTT_TRANSPORT_TCP);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "factory reset failed: %s", esp_err_to_name(err));
        return err;
    }
    /* NimBLE keeps its bonds in their own NVS namespace (IDF
     * ble_store_nvs.c): a reset unit must not still trust a phone that was
     * paired before the reset. */
    if (nvs_open("nimble_bond", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    portENTER_CRITICAL(&s_cfgMux);
    if (s_mqtt_ca) {
        s_mqtt_ca[0] = '\0';
    }
    s_mqtt_ca_loaded = true;
    s_bleIdleSec = 0;
    s_bleIdleLoaded = true;
    memset(&s_sec, 0, sizeof(s_sec));
    s_sec.lanHttpEnabled = true;
    portEXIT_CRITICAL(&s_cfgMux);
    s_powerModeCache = POWER_MODE_ALWAYS;
    evtlog_clear();
    last_frame_clear();
    evtlog_event("BOOT", "factory reset (uid+factory SN preserved)");
    ESP_LOGW(TAG, "factory reset done (uid + factory ns preserved)");
    return ESP_OK;
}

void cfg_get_security_attr(securityAttr_t *out)
{
    if (!out) {
        return;
    }
    portENTER_CRITICAL(&s_cfgMux);
    *out = s_sec;
    portEXIT_CRITICAL(&s_cfgMux);
}

bool cfg_auth_configured(void)
{
    portENTER_CRITICAL(&s_cfgMux);
    bool on = s_sec.authConfigured;
    portEXIT_CRITICAL(&s_cfgMux);
    return on;
}

bool cfg_lan_http_enabled(void)
{
    portENTER_CRITICAL(&s_cfgMux);
    bool on = s_sec.lanHttpEnabled;
    portEXIT_CRITICAL(&s_cfgMux);
    return on;
}

esp_err_t cfg_set_auth_credentials(const char *username,
                                   const uint8_t salt[16],
                                   const uint8_t hash[32])
{
    if (!username || !username[0] || strlen(username) >= sizeof(s_sec.username) ||
        !salt || !hash) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "auth nvs_open: %s", esp_err_to_name(err));
        return err;
    }
    do {
        if ((err = nvs_set_str(h, "authusr", username)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_blob(h, "authslt", salt, 16)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_blob(h, "authhsh", hash, 32)) != ESP_OK) {
            break;
        }
        if ((err = nvs_set_i32(h, "authcfg", 1)) != ESP_OK) {
            break;
        }
        err = nvs_commit(h);
    } while (0);
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "auth persist failed: %s", esp_err_to_name(err));
        return err;
    }
    portENTER_CRITICAL(&s_cfgMux);
    s_sec.authConfigured = true;
    strlcpy(s_sec.username, username, sizeof(s_sec.username));
    memcpy(s_sec.salt, salt, sizeof(s_sec.salt));
    memcpy(s_sec.hash, hash, sizeof(s_sec.hash));
    portEXIT_CRITICAL(&s_cfgMux);
    ESP_LOGI(TAG, "http auth credentials saved (user=%s)", username);
    return ESP_OK;
}

esp_err_t cfg_set_lan_http_enabled(bool enabled)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "lanhttp nvs_open: %s", esp_err_to_name(err));
        return err;
    }
    err = nvs_set_i32(h, "lanhttp", enabled ? 1 : 0);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "lanhttp persist failed: %s", esp_err_to_name(err));
        return err;
    }
    portENTER_CRITICAL(&s_cfgMux);
    s_sec.lanHttpEnabled = enabled;
    portEXIT_CRITICAL(&s_cfgMux);
    ESP_LOGI(TAG, "lanHttpEnabled=%d", enabled ? 1 : 0);
    return ESP_OK;
}

void cfg_get_softap_pass(char *out, size_t len)
{
    if (!out || len == 0) {
        return;
    }
    char tmp[CFG_SOFTAP_PASS_MAX + 2] = {0};
    bool ok = false;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof(tmp);
        if (nvs_get_str(h, "appass", tmp, &n) == ESP_OK && softap_pass_valid(tmp)) {
            ok = true;
        }
        nvs_close(h);
    }
    strlcpy(out, ok ? tmp : CFG_SOFTAP_PASS_DEFAULT, len);
    memset(tmp, 0, sizeof(tmp));
}

bool cfg_softap_pass_is_custom(void)
{
    portENTER_CRITICAL(&s_cfgMux);
    bool custom = s_sec.softApPassCustom;
    portEXIT_CRITICAL(&s_cfgMux);
    return custom;
}

esp_err_t cfg_set_softap_pass(const char *pass)
{
    bool reset = (!pass || pass[0] == '\0' || strcmp(pass, CFG_SOFTAP_PASS_DEFAULT) == 0);
    if (!reset && !softap_pass_valid(pass)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "appass nvs_open: %s", esp_err_to_name(err));
        return err;
    }
    if (reset) {
        err = nvs_erase_key(h, "appass");
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    } else {
        err = nvs_set_str(h, "appass", pass);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "appass persist failed: %s", esp_err_to_name(err));
        return err;
    }
    portENTER_CRITICAL(&s_cfgMux);
    s_sec.softApPassCustom = !reset;
    portEXIT_CRITICAL(&s_cfgMux);
    ESP_LOGI(TAG, "softap pass %s (len=%u)",
             reset ? "reset to default" : "updated",
             reset ? (unsigned)strlen(CFG_SOFTAP_PASS_DEFAULT) : (unsigned)strlen(pass));
    return ESP_OK;
}

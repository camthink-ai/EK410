/**
 * @file config.h
 * @brief Device configuration (NVS-backed), CamThink house style
 */
#ifndef __CONFIG_H__
#define __CONFIG_H__

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "factory_cli_parse.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char ssid[33];
    char password[65];
} wifiAttr_t;

/* Broker wire protocol — explicit, never inferred from port alone. */
typedef enum {
    MQTT_TRANSPORT_TCP = 0, /* mqtt://  plain TCP */
    MQTT_TRANSPORT_TLS = 1, /* mqtts:// TLS */
} mqtt_transport_t;

/* Optional custom CA PEM for MQTTS (NVS). Empty → system CRT bundle.
 * Kept out of mqttAttr_t — that struct is often stack-local on the small
 * sys_evt task (~2.8KB); a 3KB PEM there caused Stack protection fault. */
#define MQTT_CA_PEM_MAX 3072

typedef struct {
    char host[64];
    int port;
    int transport; /* mqtt_transport_t */
    char clientId[64];
    int qos;
    char username[65];
    char password[65];
    bool tlsVerify; /* MQTTS: verify server cert (default true) */
} mqttAttr_t;

typedef struct {
    char devName[33];
    char mac[13];             /* STA MAC, 12 hex lowercase, no separators */
    char deviceId[17];        /* 8 hex random uid, burned on first boot */
    char fwVersion[16];
    char panel[24];
} devInfo_t;

/* Line-burned identity in NVS namespace "factory" — survives cfg_factory_reset.
 * SoftAP / HTTP setFactoryInfo or UART factory CLI writes; empty means "unset". */
typedef struct {
    char sn[FACTORY_SN_MAX + 1];
    char pn[FACTORY_PN_MAX + 1];
    char hwVer[FACTORY_HW_MAX + 1];
    char hwModel[FACTORY_MODEL_MAX + 1];
    char country[FACTORY_COUNTRY_MAX + 1];
    char mac[FACTORY_MAC_HEX_LEN + 1]; /* normalized 12 lowercase hex chars when custom MAC is set */
} factoryInfo_t;

#define CFG_SOFTAP_PASS_DEFAULT "12345678"
#define CFG_SOFTAP_PASS_MIN     8
#define CFG_SOFTAP_PASS_MAX     63

/* Local HTTP authentication & LAN HTTP toggle (NVS namespace "epcfg"). */
typedef struct {
    bool authConfigured;
    bool lanHttpEnabled; /* default true */
    bool softApPassCustom; /* true when NVS epcfg/appass holds a custom 8..63 password */
    char username[33];
    uint8_t salt[16];
    uint8_t hash[32];
} securityAttr_t;

/* Power / sleep policy (NVS). Default = always-on. */
typedef enum {
    POWER_MODE_ALWAYS = 0,      /* stay awake; sleep_now = until MAIN */
    POWER_MODE_CYCLE = 1,       /* wake window then deep-sleep sleepMin minutes */
    POWER_MODE_HIBERNATE = 2,   /* sleep-until-MAIN (off semantics); no auto cycle */
} power_mode_t;

/* On-device URL image decode (display_url / wakeUrl). SoftAP uploadFrame is
 * unaffected — the browser already does full-panel dither. */
typedef enum {
    IMG_QUALITY_SPEED = 0,      /* smaller RGB budget, faster, more grain */
    IMG_QUALITY_QUALITY = 1,    /* larger budget, slower, cleaner (default) */
} img_quality_t;

typedef struct {
    int mode;                   /* power_mode_t */
    int sleepMin;               /* cycle period minutes (used when mode==CYCLE) */
    int wakeSec;                /* cycle online window seconds (default 120; 30–600) */
    char wakeUrl[192];          /* optional frame URL after wake (max 191 chars) */
    /* Legacy NVS/HTTP fields — not used by firmware (ADC/LED are fixed on VE071A).
     * Kept for NVS compatibility; HTTP may still echo them but ignores writes. */
    int batteryAdcGpio;         /* dead: was ADC1 GPIO; sense is GPIO4 fixed */
    int batteryDivMv;           /* dead: was divider full-scale mV */
    int ledGpio;                /* dead: RGB is on AW9523B, not a GPIO */
    int imageQuality;           /* img_quality_t — default QUALITY */
} powerAttr_t;

#define POWER_WAKE_SEC_DEFAULT 120
#define POWER_WAKE_SEC_MIN     30
#define POWER_WAKE_SEC_MAX     600
/* Cycle period bound (one year): esp_sleep's timer takes ~48 bits of us, and
 * a value past that must never reach ESP_ERROR_CHECK in the sleep path. */
#define POWER_SLEEP_MIN_MAX    525600

/* Mode helpers (string <-> enum for HTTP/MQTT). */
const char *power_mode_str(int mode);
int power_mode_from_str(const char *s); /* unknown -> ALWAYS */

const char *img_quality_str(int q);     /* "speed" | "quality" */
int img_quality_from_str(const char *s); /* unknown -> QUALITY */

const char *mqtt_transport_str(int transport);       /* "mqtt" | "mqtts" */
int mqtt_transport_from_str(const char *s);          /* unknown -> TCP */
int mqtt_default_port(int transport);                /* 1883 / 8883 */

/**
 * @brief Open configuration storage (NVS init + defaults).
 */
void config_open(void);

bool config_has_wifi(void);       /* NVS has home SSID — enough to start STA */
bool config_is_provisioned(void); /* Wi-Fi + MQTT host (NeoMind-ready) */

void cfg_get_wifi_attr(wifiAttr_t *wifi);
/** Persist Wi-Fi SSID/password. Returns ESP_OK or NVS error (no abort). */
esp_err_t cfg_set_wifi_attr(const wifiAttr_t *wifi);

void cfg_get_mqtt_attr(mqttAttr_t *mqtt);
/** True when no broker host is stored (cheap: no mqttAttr_t on the stack). */
bool cfg_mqtt_host_empty(void);
/** Single MQTT fields for callers on small stacks (no 270-byte mqttAttr_t). */
int cfg_mqtt_qos(void);
void cfg_mqtt_client_id(char *out, size_t len);
/** Persist MQTT broker attrs. Returns ESP_OK or NVS error (RAM unchanged on fail). */
esp_err_t cfg_set_mqtt_attr(const mqttAttr_t *mqtt);

/** MQTTS custom CA (static BSS). "" if unset. Valid until next set. */
const char *cfg_mqtt_ca_pem(void);
/**
 * Persist custom CA PEM. On NVS failure restores the previous in-RAM value
 * and returns the esp_err_t so callers can surface "save failed".
 */
esp_err_t cfg_set_mqtt_ca_pem(const char *pem);

void cfg_get_dev_info(devInfo_t *info);
/** Single device fields for callers on small stacks; same values as above. */
void cfg_device_id(char *out, size_t len);
void cfg_dev_name(char *out, size_t len);
/** Build-time fields of the RAM-cached device record (stable for the boot). */
const char *cfg_fw_version(void);
const char *cfg_panel_name(void);
/** Persist devName (1..32 bytes). Returns ESP_ERR_INVALID_ARG when it does
 * not fit devInfo_t.devName, or an NVS error. */
esp_err_t cfg_set_dev_name(const char *name);

void cfg_get_power_attr(powerAttr_t *p);
/** Lock-free cached power mode (power_mode_t) updated on boot/save/reset. */
int cfg_power_mode(void);
/** Persist power policy. sleepMin is clamped to 1..POWER_SLEEP_MIN_MAX
 * (cycle; 0 in other modes). Returns ESP_OK or an NVS error. */
esp_err_t cfg_set_power_attr(const powerAttr_t *p);

/** Wipe `epcfg` + the NimBLE bond store (device id preserved) and the event
 * log. Does **not** touch NVS namespace `factory` (SN / hw fields). Returns
 * ESP_OK or an NVS error (nothing is rebooted on failure). */
esp_err_t cfg_factory_reset(void);

/** Read line-burned factory fields (empty strings when unset). */
void cfg_get_factory_info(factoryInfo_t *out);
/** Copy SN only (empty if unset). */
void cfg_factory_sn(char *out, size_t len);
/** True when a non-empty SN is stored. */
bool cfg_factory_sn_present(void);
/**
 * Persist factory fields. Only non-empty `in` fields are written.
 * SN is write-once: a second different value needs `overwrite` (line rework;
 * HTTP allows overwrite only while SoftAP is up). Returns ESP_ERR_INVALID_ARG
 * on bad length/charset, ESP_ERR_INVALID_STATE when SN is locked.
 */
esp_err_t cfg_set_factory_info(const factoryInfo_t *in, bool overwrite);
/** Erase stored custom base MAC from NVS `factory` (reverts to eFuse MAC on reboot). */
esp_err_t cfg_clear_factory_mac(void);

/**
 * Legacy NVS flag from the dual-SKU era (reboot into BLE-only image).
 * Single image never boots from this flag; kept only to clear stale NVS.
 */
bool cfg_ble_prov_boot_get(void);
void cfg_ble_prov_boot_set(bool on);

/**
 * SoftAP requested while BLE is up: stop NimBLE, then open SoftAP in-process
 * (no reboot). Cleared when SoftAP starts or on non-SW reset.
 */
bool cfg_softap_pending_get(void);
void cfg_softap_pending_set(bool on);

/**
 * BLE window idle override (seconds). 0 = firmware default (2 min).
 * Test harness / openBleProv may set a short value for CI XOR exit.
 */
int cfg_ble_idle_sec_get(void);
void cfg_ble_idle_sec_set(int sec);

/** Security config: cached in RAM on config_open() so HTTP/Wi-Fi hot paths
 *  never touch NVS flash. */
void cfg_get_security_attr(securityAttr_t *out);
bool cfg_auth_configured(void);
bool cfg_lan_http_enabled(void);
esp_err_t cfg_set_auth_credentials(const char *username,
                                   const uint8_t salt[16],
                                   const uint8_t hash[32]);
esp_err_t cfg_set_lan_http_enabled(bool enabled);
void cfg_get_softap_pass(char *out, size_t len);
bool cfg_softap_pass_is_custom(void);
/** Persist custom SoftAP WPA2-PSK (8..63 printable ASCII) or reset when NULL/empty. */
esp_err_t cfg_set_softap_pass(const char *pass);

#ifdef __cplusplus
}
#endif

#endif /* __CONFIG_H__ */

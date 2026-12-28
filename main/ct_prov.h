/**
 * @file ct_prov.h
 * @brief CamThink CT-Prov/1 SoftAP + BLE dispatcher for NeoLink.
 *
 * SoftAP binding (protocol §16): POST /api/v1/ctprov with one whole JSON
 * envelope per HTTP round trip. BLE GATT uses the same JSON ops over the
 * fragment layer (§5). Ops: device.info.get, communication.*,
 * config.set / config.get, session.close.
 */
#ifndef CT_PROV_H_
#define CT_PROV_H_

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Model wire name used in device.info / discovery. */
#define CT_PROV_MODEL_NAME "EK410"

/** BLE advertising model_code (0x04 = EK410; 0x01=NE101, 0x02=NE301, 0x03=NE503). */
#define CT_PROV_MODEL_CODE 0x04

/** HTTP POST /api/v1/ctprov handler. */
esp_err_t ct_prov_http_handle(httpd_req_t *req);

/**
 * SoftAP SSID for NeoLink AP discovery (legacy form EK410_<MAC6>).
 * MAC6 = last 3 bytes of STA / base MAC, uppercase hex (no +1).
 */
void ct_prov_softap_ssid(char *buf, int buflen);

/**
 * BLE Complete Local Name / META name: EK410-<MAC6> (hyphen; A-Z0-9- only).
 * MAC6 = last 3 bytes of STA / base MAC, uppercase hex (no +1).
 */
void ct_prov_ble_name(char *buf, int buflen);

/**
 * Post-response lifecycle hint returned by ct_prov_handle_json_ex().
 * Transports (HTTP / BLE worker) MUST send the response BEFORE acting on it.
 */
typedef enum {
    CT_PROV_POST_NONE = 0,
    CT_PROV_POST_CLOSE_SESSION,      /* session.close: close BLE or SoftAP after tx */
    CT_PROV_POST_WIFI_SAVED,         /* BLE: wifi stored without mqtt */
    CT_PROV_POST_MQTT_SAVED,         /* BLE: enabled mqtt stored without wifi */
    CT_PROV_POST_PROVISION_COMPLETE, /* BLE: wifi + enabled mqtt stored together */
} ct_prov_post_action_t;

/**
 * Process one CT-Prov JSON request body (no BOM).
 * @param body       UTF-8 JSON request (not necessarily NUL-terminated if len set)
 * @param len        byte length of body
 * @param out_json   malloc'd response JSON on success / BUSY; caller frees
 * @param out_action optional post-response lifecycle hint (may be NULL)
 */
esp_err_t ct_prov_handle_json_ex(const char *body, int len, char **out_json,
                                 ct_prov_post_action_t *out_action);

/** Release cached scan pages and stop any pending close timer on prov exit. */
void ct_prov_on_prov_closed(void);

/**
 * Process one CT-Prov JSON request body (no BOM).
 * @param body UTF-8 JSON request (not necessarily NUL-terminated if len set)
 * @param len  byte length of body
 * @param out_json malloc'd response JSON on success / BUSY; caller frees
 * @return ESP_OK with *out_json set;
 *         ESP_ERR_INVALID_ARG for malformed envelope (*out_json NULL);
 *         ESP_ERR_NO_MEM on OOM;
 *         ESP_ERR_INVALID_STATE when another request holds the busy lock
 *         (still returns a BUSY JSON in *out_json when possible).
 */
esp_err_t ct_prov_handle_json(const char *body, int len, char **out_json);

#ifdef __cplusplus
}
#endif

#endif /* CT_PROV_H_ */

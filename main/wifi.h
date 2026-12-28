/**
 * @file wifi.h
 * @brief WiFi station (always-on when provisioned) + on-demand SoftAP.
 *
 * SoftAP is off by default. Long-press opens it; it stays up while the
 * config UI is active (HTTP touch / SoftAP clients). Closes after a long
 * idle or via wifi_softap_close(). STA stays connected (APSTA) while up.
 *
 * STA credentials live in NVS (config). Connect flow: try association
 * first; persist only on success. Disconnect uses exponential backoff.
 */
#ifndef __WIFI_H__
#define __WIFI_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_STA_CONNECTED_BIT BIT2
#define WIFI_STA_FAIL_BIT      BIT3
#define WIFI_SCAN_DONE_BIT     BIT4
#define WIFI_STA_ABORT_BIT     BIT5

typedef enum {
    WIFI_STA_IDLE = 0,
    WIFI_STA_CONNECTING,
    WIFI_STA_CONNECTED,
    WIFI_STA_RECONNECTING,
} wifi_sta_state_t;

void wifi_open(void);
bool wifi_driver_is_up(void);
bool wifi_sta_start(void);

/**
 * Apply credentials and wait for IP (or timeout). Does not write NVS.
 * Uses APSTA when SoftAP is up so the config session stays alive.
 */
bool wifi_sta_try_connect(const char *ssid, const char *password, int timeout_ms);

/* Re-apply credentials already stored in NVS (e.g. after a failed try). */
bool wifi_sta_reconnect_saved(int timeout_ms);
/** Interrupt an in-flight wifi_sta_try_connect() wait (e.g. BLE teardown). */
void wifi_sta_abort_wait(void);
/** Disconnect STA and clear active driver config (rollback when unprovisioned). */
void wifi_sta_disconnect_and_clear(void);

wifi_sta_state_t wifi_sta_get_state(void);
const char *wifi_sta_state_str(void);

/* On-demand SoftAP (idempotent). First-time (no saved Wi-Fi) paints a setup
 * guide; later SoftAP sessions leave the panel alone so customer art is kept.
 * Stays up while the config UI is active;
 * closes after a long idle with no HTTP traffic, or via wifi_softap_close(). */
void wifi_softap_open(void);
void wifi_softap_close(void);
bool wifi_softap_is_up(void);
/* Call from HTTP handlers while SoftAP is up to postpone idle auto-close. */
void wifi_softap_touch(void);
/** Queue SoftAP/BLE open/close on wifi_bg — never call the sync APIs from an
 *  httpd worker (stop waits for the handler → deadlock). */
void wifi_softap_open_bg(void);
void wifi_softap_close_bg(void);
void wifi_softap_reload_bg(void);
void wifi_ble_prov_open_bg(void);
void wifi_ble_prov_close_bg(void);
/** True when port 80 HTTP should be running (SoftAP active or LAN HTTP enabled). */
bool wifi_httpd_wanted(void);
/** Current SoftAP IPv4 address in network byte order (0 when SoftAP is down). */
uint32_t wifi_get_ap_ip_u32(void);
/** Sync running httpd state against wifi_httpd_wanted() on wifi_bg. */
void wifi_httpd_sync_bg(void);

/**
 * On-demand BLE CT-Prov window (PAGE hold). Mutually exclusive with SoftAP
 * in one image: open stops SoftAP/httpd/mqtt then starts NimBLE; SoftAP open
 * stops BLE then brings SoftAP up. No OTA SKU switch / reboot.
 * Exit: PAGE hold again, idle timeout, session.close, SoftAP open.
 */
void wifi_ble_prov_open(void);   /* start BLE CT-Prov in-process (or refresh idle) */
void wifi_ble_prov_enter(void);  /* same as open; kept for call-site clarity */
void wifi_ble_prov_close(void);  /* stop NimBLE; restore httpd/mqtt; SoftAP if pending */
bool wifi_ble_prov_is_up(void);
/** True while BLE CT-Prov is up or wifi_ble_prov_enter() teardown is in flight. */
bool wifi_ble_prov_busy(void);
void wifi_ble_prov_touch(void);

/* Back-compat names used by button/main. */
void wifi_ap_start(void);
void wifi_enter_ap_mode(void);

bool wifi_sta_is_connected(void);
void wifi_get_ip_str(char *buf, int buflen);
void wifi_get_ap_ssid(char *buf, int buflen);

/**
 * Recompute status LED from current SoftAP/BLE/STA/panel state.
 * Call after any transient fault (SoftAP/BLE/OTA fail) so red blink does not stick.
 */
void wifi_led_refresh(void);

/**
 * Restore LAN web + optional MQTT after SoftAP close / BLE exit / TLS pause.
 * Order: wait httpd stop → coalesce heap → httpd (with retry) → mqtt.
 * Safe to call when services are already up (idempotent).
 */
void wifi_network_services_restore(bool want_mqtt);

/**
 * Pause httpd so MQTT can take a contiguous internal block (SoftAP always;
 * STA when largest_int is under the MQTT floor). Radio stays up.
 * Caller MUST resume after the start attempt.
 *
 * wifi_httpd_pause_for_mqtt() return:
 *   1  — pause window owned (stopped httpd, or httpd already down);
 *        caller MUST resume after MQTT start so watchdog cannot steal heap
 *   0  — BLE owns radio / nothing to claim
 *  -1  — stop did not finish in time; do not start MQTT on this attempt
 */
int wifi_httpd_pause_for_mqtt(void);
void wifi_httpd_resume_after_mqtt(void);
void wifi_coalesce_for_mqtt(void);
/** SoftAP web-first: cancel deferred MQTT restore before user mqtt_start. */
void wifi_softap_mqtt_user_start(void);
/** True while SoftAP is holding MQTT off so 192.168.4.1 can bind. */
bool wifi_softap_mqtt_defer_pending(void);

/** Last SoftAP/BLE enter failure token for Web ("" when clear). */
const char *wifi_last_error(void);
void wifi_clear_last_error(void);

/**
 * Temporarily disable modem sleep for bulk HTTPS (display_url / wake image).
 * Call with true before the transfer, false when done. Nested calls are counted.
 */
void wifi_throughput_boost(bool enable);

/**
 * Something is talking to the unit (console request, upload chunk, large
 * uplink, downlink command): keep the radio out of power save for 30 s from
 * the latest call. In modem sleep each TCP round trip waits for the next
 * beacon and a lost one for the TCP timer. Cheap: call it per request.
 */
void wifi_radio_awake_kick(void);

/**
 * Re-evaluate modem sleep against the current power mode (e.g. after switching
 * between always-on and timed/hibernate sleep policy).
 */
void wifi_ps_refresh(void);

/**
 * Resync power-save state after an external esp_wifi_start() (e.g. sleep abort
 * that stopped the driver without going through wifi.c).
 */
void wifi_on_external_start(void);
/** Mark the driver stopped after an external esp_wifi_stop() (e.g. sleep_go). */
void wifi_on_external_stop(void);

#define WIFI_SCAN_MAX 24

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secure; /* false = open / OWE */
    uint8_t authmode;
} wifi_scan_ap_t;

/**
 * Blocking active scan. Dedupes by SSID (strongest RSSI kept).
 * SoftAP stays up via APSTA. Returns count written to out[], or -1 on error
 * (errBuf filled when provided).
 */
int wifi_scan(wifi_scan_ap_t *out, int max, char *errBuf, int errLen);

#ifdef __cplusplus
}
#endif

#endif /* __WIFI_H__ */

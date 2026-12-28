/**
 * @file wifi.c
 * @brief STA with try-then-persist + exponential reconnect; SoftAP + BLE windows.
 *
 * SoftAP (MAIN hold) and BLE CT-Prov (PAGE hold) are mutually exclusive.
 * SoftAP stays up while HTTP / SoftAP clients are active; BLE stays up while
 * a GATT client is linked or recent GATT traffic (wifi_ble_prov_touch).
 *
 * Credentials are applied via wifi_sta_try_connect(); NVS write is the
 * caller's job on success. STA disconnect uses backoff reconnect (1s→60s).
 */
#include <stdio.h>
#include <string.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "lwip/sockets.h"
#if CONFIG_BT_NIMBLE_ENABLED
#include "esp_coexist.h"
#endif

#include "wifi.h"
#include "ct_prov.h"
#include "ct_prov_ble.h"
#include "http.h"
#include "config.h"
#include "mqtt.h"
#include "led.h"
#include "sleep.h"
#include "app_epd.h"
#include "evtlog.h"
#include "ota.h"

#define TAG "-->WIFI"
#define STA_CONNECT_TIMEOUT_MS 20000
#define SOFTAP_IDLE_MS         (2 * 60 * 1000)
#define BLE_PROV_IDLE_MS       (2 * 60 * 1000) /* also PAGE / session.close / SoftAP */
/* Hard lifetime of a provisioning window. The idle timer is re-armed while a
 * station or GATT client stays linked, so without a cap a phone that never
 * leaves the hotspot keeps the unit in APSTA (CYCLE cancelled) until the
 * battery dies. */
#define PROV_WINDOW_MAX_MS     (15 * 60 * 1000)
/* SoftAP open stops MQTT then must bind httpd before mqtt_start (which pauses
 * httpd). Without this window phones join SoftAP into a dark 192.168.4.1. */
#define SOFTAP_MQTT_DEFER_US   (2000000ULL) /* SoftAP web bind, then restore MQTT */
#define SOFTAP_OPEN_KEEP_MQTT_INT 24576     /* skip mqtt_stop when largest_int already OK */
#define RECONNECT_MIN_MS       1000
#define RECONNECT_MAX_MS       60000
/* First STA join on some 11ax APs fails once with ASSOC_FAIL (203). During
 * wifi_sta_start() s_userConnectInFlight used to suppress reconnect_arm(), so
 * we waited the full 20s timeout before a second attempt. Quick in-flight
 * retries cut that to a few hundred ms. */
#define INFLIGHT_ASSOC_RETRY_MS   300
#define INFLIGHT_ASSOC_RETRY_MAX  3
#define STA_CONNECT_SETTLE_MS     250

static EventGroupHandle_t s_wifiEvent;
static esp_netif_t *s_staNetif;
static esp_netif_t *s_apNetif;
static esp_timer_handle_t s_apIdleTimer;
static esp_timer_handle_t s_bleIdleTimer;
static esp_timer_handle_t s_reconnectTimer;
static esp_timer_handle_t s_httpdRetryTimer;
static esp_timer_handle_t s_httpdWatchdogTimer;
static esp_timer_handle_t s_softapMqttDeferTimer;
static volatile bool s_softapMqttDeferPending;
static int s_httpdRetryLeft;
static bool s_staStarted;
static bool s_wifiStarted;
static bool s_wifiDriverUp; /* esp_wifi_init done */
/* C61 internal RAM is tight with httpd+MQTT. Default lean buffers on cold
 * boot too — full defaults left largest_int ≈4KB after GOT_IP and MQTT
 * start aborted in phy_track_pll_init (ESP_ERR_NO_MEM). After NimBLE
 * teardown this flag stays true for the same reason. */
static bool s_wifiLeanBuffers = true;
static char s_lastProvErr[96];

const char *wifi_last_error(void)
{
    return s_lastProvErr;
}

void wifi_clear_last_error(void)
{
    s_lastProvErr[0] = '\0';
}

static void wifi_set_last_error(const char *msg)
{
    if (!msg || !msg[0]) {
        s_lastProvErr[0] = '\0';
        return;
    }
    strlcpy(s_lastProvErr, msg, sizeof(s_lastProvErr));
}
static bool s_softapUp;
static bool s_softapOpening; /* STA→APSTA in progress — suppress reconnect thrash */
static bool s_softapClosing; /* suppress LED thrash while APSTA→STA tears down */
static bool s_softapPaintedGuide; /* restore CamThink logo when SoftAP closes */
static bool s_bleProvUp;
static bool s_bleEntering; /* teardown→NimBLE in progress — lock LED to cyan */
static bool s_bleProvClosing;
static bool s_bleCloseForSoftap;
static SemaphoreHandle_t s_provStateMu;
static portMUX_TYPE s_wifiOpMux = portMUX_INITIALIZER_UNLOCKED;
static int s_apClients;
static int64_t s_apWindowStartUs;  /* SoftAP open time — PROV_WINDOW_MAX_MS cap */
static int64_t s_bleWindowStartUs; /* BLE open time — PROV_WINDOW_MAX_MS cap */
static wifi_sta_state_t s_staState;
static int s_reconnectDelayMs = RECONNECT_MIN_MS;
static bool s_userConnectInFlight; /* suppress auto-reconnect during try */
static bool s_inflightQuickRetry;  /* allow reconnect_timer during try */
static volatile bool s_scanInFlight;
static int s_inflightRetryCount;

bool wifi_driver_is_up(void)
{
    return s_wifiDriverUp;
}

static bool wifi_connect_busy(void)
{
    return s_userConnectInFlight;
}

static void prov_state_lock(void)
{
    if (s_provStateMu) {
        xSemaphoreTakeRecursive(s_provStateMu, portMAX_DELAY);
    }
}

static void prov_state_unlock(void)
{
    if (s_provStateMu) {
        xSemaphoreGiveRecursive(s_provStateMu);
    }
}

static bool sta_reason_inflight_retryable(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_ASSOC_FAIL:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_NO_AP_FOUND:
        return true;
    default:
        return false;
    }
}

static void inflight_assoc_retry_arm(uint8_t reason)
{
    if (!s_reconnectTimer || !s_staStarted || !s_userConnectInFlight) {
        return;
    }
    if (s_inflightRetryCount >= INFLIGHT_ASSOC_RETRY_MAX) {
        ESP_LOGW(TAG, "in-flight assoc retries exhausted (reason=%u)",
                 (unsigned)reason);
        return;
    }
    s_inflightRetryCount++;
    s_inflightQuickRetry = true;
    esp_timer_stop(s_reconnectTimer);
    esp_timer_start_once(s_reconnectTimer,
                         (uint64_t)INFLIGHT_ASSOC_RETRY_MS * 1000ULL);
    ESP_LOGI(TAG, "in-flight assoc retry #%d in %d ms (reason=%u)",
             s_inflightRetryCount, INFLIGHT_ASSOC_RETRY_MS, (unsigned)reason);
}

static void httpd_arm_retry(int left);
static void httpd_wait_heap_for_start(void);
static void wifi_led_apply_idle_state(void);
static void softap_close_internal(void);
static esp_err_t softap_apply_config(void);

/* Heavy SoftAP/BLE/httpd work must not run inside esp_timer: it freezes every
 * other timer and risks overflowing the timer task stack. */
enum {
    WIFI_BG_AP_CLOSE = 1,
    WIFI_BG_BLE_CLOSE = 2,
    WIFI_BG_HTTPD_WD = 3,
    WIFI_BG_MQTT_DEFER = 4,
    WIFI_BG_HTTPD_RETRY = 5,
    WIFI_BG_AP_OPEN = 6,
    WIFI_BG_BLE_OPEN = 7,
    WIFI_BG_HTTPD_SYNC = 8,
    WIFI_BG_SOFTAP_RELOAD = 9,
};
#define WIFI_BG_STACK 6144
#define WIFI_BG_Q_LEN 8
static QueueHandle_t s_wifiBgQ;
static StaticQueue_t s_wifiBgQmem;
static uint8_t s_wifiBgQstorage[WIFI_BG_Q_LEN * sizeof(int)];
static StackType_t s_wifiBgStack[WIFI_BG_STACK / sizeof(StackType_t)];
static StaticTask_t s_wifiBgTcb;

static void wifi_bg_post(int cmd)
{
    if (!s_wifiBgQ) {
        return;
    }
    /* Close/open must not vanish under load — brief block; others stay async. */
    const bool critical = (cmd == WIFI_BG_AP_CLOSE || cmd == WIFI_BG_BLE_CLOSE ||
                           cmd == WIFI_BG_AP_OPEN || cmd == WIFI_BG_BLE_OPEN ||
                           cmd == WIFI_BG_SOFTAP_RELOAD);
    TickType_t wait = critical ? pdMS_TO_TICKS(100) : 0;
    if (xQueueSend(s_wifiBgQ, &cmd, wait) != pdTRUE) {
        ESP_LOGW(TAG, "wifi_bg queue full (cmd %d)", cmd);
    }
}

static void wifi_bg_run_httpd_watchdog(void);
static void wifi_bg_run_httpd_retry(void);
static void wifi_bg_run_httpd_sync(void);

static void wifi_bg_worker(void *arg)
{
    (void)arg;
    int cmd;
    while (1) {
        if (xQueueReceive(s_wifiBgQ, &cmd, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (cmd == WIFI_BG_AP_CLOSE) {
            softap_close_internal();
        } else if (cmd == WIFI_BG_AP_OPEN) {
            wifi_softap_open();
        } else if (cmd == WIFI_BG_BLE_CLOSE) {
            wifi_ble_prov_close();
        } else if (cmd == WIFI_BG_BLE_OPEN) {
            wifi_ble_prov_open();
        } else if (cmd == WIFI_BG_HTTPD_WD) {
            wifi_bg_run_httpd_watchdog();
        } else if (cmd == WIFI_BG_MQTT_DEFER) {
            s_softapMqttDeferPending = false;
            if (wifi_ble_prov_busy()) {
                continue;
            }
            if (!s_softapUp) {
                continue;
            }
            if (!wifi_sta_is_connected()) {
                ESP_LOGI(TAG, "SoftAP MQTT defer — STA offline, skip");
                continue;
            }
            if (!http_server_is_up()) {
                httpd_wait_heap_for_start();
                http_server_start();
                if (!http_server_is_up()) {
                    ESP_LOGW(TAG, "SoftAP MQTT defer — httpd still down");
                    httpd_arm_retry(20);
                    continue;
                }
            }
            ESP_LOGI(TAG, "SoftAP MQTT defer fired — start MQTT (web already bound)");
            mqtt_start();
        } else if (cmd == WIFI_BG_HTTPD_RETRY) {
            wifi_bg_run_httpd_retry();
        } else if (cmd == WIFI_BG_HTTPD_SYNC) {
            wifi_bg_run_httpd_sync();
        } else if (cmd == WIFI_BG_SOFTAP_RELOAD) {
            prov_state_lock();
            if (s_softapUp && !wifi_ble_prov_busy()) {
                esp_err_t err = softap_apply_config();
                if (err == ESP_OK) {
                    (void)esp_wifi_deauth_sta(0);
                }
                evtlog_event("WIFI", "SoftAP password reloaded (%s)",
                             err == ESP_OK ? "ok" : esp_err_to_name(err));
            }
            prov_state_unlock();
        }
    }
}

static void softap_mqtt_defer_cb(void *arg)
{
    (void)arg;
    wifi_bg_post(WIFI_BG_MQTT_DEFER);
}

static void softap_arm_mqtt_defer(void)
{
    if (!s_softapMqttDeferTimer) {
        return;
    }
    s_softapMqttDeferPending = true;
    esp_timer_stop(s_softapMqttDeferTimer);
    esp_timer_start_once(s_softapMqttDeferTimer, SOFTAP_MQTT_DEFER_US);
    ESP_LOGI(TAG, "SoftAP — MQTT deferred %u ms so SoftAP web can bind",
             (unsigned)(SOFTAP_MQTT_DEFER_US / 1000ULL));
}

static void softap_cancel_mqtt_defer(void)
{
    s_softapMqttDeferPending = false;
    if (s_softapMqttDeferTimer) {
        esp_timer_stop(s_softapMqttDeferTimer);
    }
}

void wifi_softap_mqtt_user_start(void)
{
    softap_cancel_mqtt_defer();
}

bool wifi_softap_mqtt_defer_pending(void)
{
    return s_softapMqttDeferPending && s_softapUp;
}

static void httpd_arm_retry(int left)
{
    if (!s_httpdRetryTimer) {
        return;
    }
    s_httpdRetryLeft = left > 0 ? left : 1;
    esp_timer_stop(s_httpdRetryTimer);
    esp_timer_start_once(s_httpdRetryTimer, 500000ULL);
}

static void httpd_wait_heap_for_start(void)
{
    for (int i = 0; i < 40; i++) {
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        if (largest >= 7168) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

static bool s_httpdPausedForMqtt;

static void wifi_bg_run_httpd_sync(void)
{
    if (wifi_ble_prov_busy() || s_softapOpening || s_softapClosing || s_httpdPausedForMqtt) {
        return;
    }
    if (wifi_httpd_wanted()) {
        if (!http_server_is_up() && (s_softapUp || wifi_sta_is_connected())) {
            httpd_wait_heap_for_start();
            http_server_start();
            if (!http_server_is_up()) {
                httpd_arm_retry(20);
            }
        }
    } else if (http_server_is_up() || http_server_is_stopping()) {
        http_server_stop();
    }
}

int wifi_httpd_pause_for_mqtt(void)
{
    if (wifi_ble_prov_busy()) {
        return 0;
    }
    /*
     * Claim the SoftAP MQTT window even when httpd is already down — otherwise
     * watchdog/retry can start the web UI while MQTT waits for internal heap.
     */
    if (!http_server_is_up() && !http_server_is_stopping()) {
        s_httpdPausedForMqtt = true;
        ESP_LOGI(TAG, "httpd already down — hold pause for MQTT (softap=%d largest_int=%u)",
                 s_softapUp ? 1 : 0,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        return 1;
    }
    ESP_LOGI(TAG, "pause httpd for MQTT (softap=%d largest_int=%u)",
             s_softapUp ? 1 : 0,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    /* Mark BEFORE arming stop so retry/watchdog cannot restart mid-pause. */
    s_httpdPausedForMqtt = true;
    http_server_stop();
    if (http_server_stop_wait(2000) != 0 || http_server_is_stopping() ||
        http_server_is_up()) {
        /* One more beat — SoftAP clients / lagging workers often release then. */
        vTaskDelay(pdMS_TO_TICKS(200));
        if (http_server_is_up() || http_server_is_stopping()) {
            http_server_stop();
        }
        if (http_server_stop_wait(2500) != 0 || http_server_is_stopping() ||
            http_server_is_up()) {
            /*
             * If httpd is still up we failed to pause — drop the claim so
             * SoftAP/LAN can keep serving. If it is already down, keep the
             * claim until mqtt bringup resumes (or aborts via resume).
             */
            if (http_server_is_up()) {
                s_httpdPausedForMqtt = false;
                ESP_LOGW(TAG, "httpd pause incomplete — httpd still up, drop claim");
            } else {
                ESP_LOGW(TAG, "httpd pause incomplete — keep pause claim for retry");
            }
            return -1;
        }
    }
    vTaskDelay(pdMS_TO_TICKS(150));
    ESP_LOGI(TAG, "httpd paused largest_int=%u",
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return 1;
}

void wifi_httpd_resume_after_mqtt(void)
{
    if (wifi_ble_prov_busy()) {
        s_httpdPausedForMqtt = false;
        return;
    }
    if (!wifi_httpd_wanted()) {
        s_httpdPausedForMqtt = false;
        wifi_led_apply_idle_state();
        return;
    }
    if (!s_httpdPausedForMqtt && http_server_is_up()) {
        wifi_led_apply_idle_state();
        return;
    }
    s_httpdPausedForMqtt = false;
    if (http_server_is_up()) {
        wifi_led_apply_idle_state();
        return;
    }
    httpd_wait_heap_for_start();
    ESP_LOGI(TAG, "resume httpd after MQTT (softap=%d largest_int=%u)",
             s_softapUp ? 1 : 0,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    http_server_start();
    if (!http_server_is_up()) {
        /* Pause claim already cleared — let retry/watchdog bring LAN web back. */
        ESP_LOGW(TAG, "resume httpd failed — arm retry (LAN must recover)");
        httpd_arm_retry(30);
    }
    /* Pause/resume must not leave the status LED stuck off. */
    wifi_led_apply_idle_state();
}

void wifi_coalesce_for_mqtt(void)
{
    if (wifi_httpd_pause_for_mqtt() == 1) {
        vTaskDelay(pdMS_TO_TICKS(50));
        wifi_httpd_resume_after_mqtt();
    }
}

void wifi_network_services_restore(bool want_mqtt)
{
    if (wifi_ble_prov_busy()) {
        ESP_LOGW(TAG, "services restore skip — BLE owns radio");
        return;
    }
    /* Caller may have armed async stop (SoftAP close); wait it out. Do not
     * bounce a healthy httpd — that races SoftAP UI and BLE exit. */
    if (http_server_is_stopping()) {
        (void)http_server_stop_wait(2000);
    }
    if (wifi_httpd_wanted()) {
        httpd_wait_heap_for_start();
        ESP_LOGI(TAG, "services restore heap free %u int %u largest_int %u",
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

        if (!http_server_is_up()) {
            size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
            if (largest >= 7168) {
                http_server_start();
            } else {
                ESP_LOGW(TAG, "services restore httpd deferred (largest_int=%u)",
                         (unsigned)largest);
            }
        }
        if (!http_server_is_up()) {
            httpd_arm_retry(30);
            ESP_LOGW(TAG, "services restore — httpd not up, retry armed");
        }
    }

    /* SoftAP+STA: mqtt_bringup pauses httpd briefly then resumes lean web. */
    if (want_mqtt && wifi_sta_is_connected()) {
        mqtt_start();
    }
}

/**
 * Single LED policy for "steady" state.
 * SoftAP/BLE/OTA failure paths must call this after a fault pulse — otherwise
 * red sticks when STA is already up (no second GOT_IP).
 *
 * Do NOT map panel_ok→red here: a flaky panel probe must not stick red after
 * a normal BLE idle exit.
 */
static void wifi_led_apply_idle_state(void)
{
    if (s_bleProvUp || s_bleEntering) {
        ESP_LOGI(TAG, "LED → cyan blink (BLE prov)");
        led_set(LEDC_BLE_R, LED_BLINK);
        return;
    }
    if (s_softapUp || s_softapOpening) {
        ESP_LOGI(TAG, "LED → blue blink (SoftAP)");
        led_set(LEDC_NET_R, LED_BLINK);
        return;
    }
    if (wifi_sta_is_connected()) {
        ESP_LOGI(TAG, "LED → green solid (STA up)");
        led_set(LEDC_OK_R, LED_ON);
        return;
    }
    /* Still have a home network to chase — orange, not SoftAP blue. */
    if (s_staStarted || config_has_wifi()) {
        ESP_LOGI(TAG, "LED → orange blink (joining/reconnect)");
        led_set(LEDC_JOIN_R, LED_BLINK);
        return;
    }
    ESP_LOGI(TAG, "LED → green solid (unprovisioned idle)");
    led_set(LEDC_OK_R, LED_ON); /* unprovisioned resting */
}

void wifi_led_refresh(void)
{
    wifi_led_apply_idle_state();
}

static int s_throughputBoostDepth;

/* Power save and LAN traffic do not get along on this cell. In
 * WIFI_PS_MIN_MODEM the station listens around each beacon only, so every
 * TCP round trip waits for the next one (ping == beacon interval, 102 ms on
 * Camthink_hi) and a frame lost meanwhile waits for the TCP timer: the 75 KB
 * console page took up to 78 s and a 960 KB upload stalled until the browser
 * gave up. Measured on the same unit within a minute: power save off → ping
 * 4–11 ms; back on → 30 ms after 100 s and rising. So the radio stays awake
 * while something talks to it: every console request, each chunk of an
 * upload, a URL fetch or OTA download, a large uplink, a downlink command.
 * WIFI_AWAKE_HOLD_US after the last of those, power save is back. (This is
 * not the unit's other fault — minutes in which it receives nothing at all,
 * beacons included, with power save off as well; that one is below this
 * layer and still open.) */
#define WIFI_AWAKE_HOLD_US (30 * 1000 * 1000ULL)

static portMUX_TYPE s_psMux = portMUX_INITIALIZER_UNLOCKED;
static bool s_awakeHold;        /* written under s_psMux */
static int64_t s_awakeUntilUs;  /* 0 = no hold */
static wifi_ps_type_t s_psCur = WIFI_PS_MIN_MODEM; /* what the driver was last told */
static esp_timer_handle_t s_awakeTimer;
/* Serializes decide → esp_wifi_set_ps → s_psCur. A spinlock alone is not
 * enough: set_ps cannot run under a critical section, and without this mutex
 * a timer expiry and a kick can interleave so the timer writes MIN_MODEM
 * after the kick already raised the hold — hold true, radio still in power
 * save, until the next kick. */
static SemaphoreHandle_t s_psApplyMu;

/* Power save off while always-on mode, a fetch, or an awake hold wants the
 * radio; back on in CYCLE/HIBERNATE once traffic stops. On ESP32-C61 Rev v1.0
 * + Camthink_hi 11ax, dropping into WIFI_PS_MIN_MODEM between console actions
 * causes idle deafness and beacon timeouts (reason=200), so always-on keeps
 * WIFI_PS_NONE while battery modes still re-enter MIN_MODEM after 30 s idle. */
static void wifi_ps_apply(void)
{
    if (!s_psApplyMu) {
        return;
    }
    if (xSemaphoreTake(s_psApplyMu, portMAX_DELAY) != pdTRUE) {
        return;
    }
    for (;;) {
        portENTER_CRITICAL(&s_psMux);
        const bool fetch = s_throughputBoostDepth > 0;
        const bool traffic = s_awakeHold;
        portEXIT_CRITICAL(&s_psMux);
        const bool always_on = (cfg_power_mode() == POWER_MODE_ALWAYS);
        const wifi_ps_type_t want =
            (always_on || fetch || traffic) ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM;
        if (want == s_psCur || !s_wifiStarted) {
            break;
        }
        esp_err_t e = esp_wifi_set_ps(want);
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "esp_wifi_set_ps: %s", esp_err_to_name(e));
            /* Not what the driver has — the next kick must try again. */
            s_psCur = (want == WIFI_PS_NONE) ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE;
            break;
        }
        s_psCur = want;
        ESP_LOGI(TAG, "power save %s", want == WIFI_PS_NONE
                                        ? (fetch && traffic ? "off (fetch + traffic)"
                                           : fetch             ? "off (fetch)"
                                           : traffic           ? "off (traffic)"
                                                               : "off (always)")
                                        : "on");
        /* Desire may have changed while set_ps ran (kick/boost under the
         * spinlock without holding this mutex) — re-evaluate. */
    }
    xSemaphoreGive(s_psApplyMu);
}

void wifi_ps_refresh(void)
{
    wifi_ps_apply();
}

static void awake_timer_cb(void *arg)
{
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_psMux);
    if (now < s_awakeUntilUs) {
        portEXIT_CRITICAL(&s_psMux);
        return; /* a newer kick moved the deadline and restarted the timer */
    }
    s_awakeUntilUs = 0;
    s_awakeHold = false;
    portEXIT_CRITICAL(&s_psMux);
    wifi_ps_apply();
}

void wifi_radio_awake_kick(void)
{
    /* SoftAP-only first-provision also benefits — gate on driver started, not STA. */
    if (!s_awakeTimer || !s_wifiStarted) {
        return;
    }
    const int64_t until = esp_timer_get_time() + WIFI_AWAKE_HOLD_US;
    portENTER_CRITICAL(&s_psMux);
    s_awakeHold = true;
    s_awakeUntilUs = until;
    portEXIT_CRITICAL(&s_psMux);
    (void)esp_timer_stop(s_awakeTimer);
    (void)esp_timer_start_once(s_awakeTimer, WIFI_AWAKE_HOLD_US);
    wifi_ps_apply();
}

void wifi_throughput_boost(bool enable)
{
    portENTER_CRITICAL(&s_psMux);
    if (enable) {
        s_throughputBoostDepth++;
    } else if (s_throughputBoostDepth > 0) {
        s_throughputBoostDepth--;
    }
    portEXIT_CRITICAL(&s_psMux);
    wifi_ps_apply();
}

/* Right after esp_wifi_start(): tell the driver again — whether a stop/start
 * round trip keeps the old setting is not documented. */
static void wifi_started_note(void)
{
    s_wifiStarted = true;
    /* A value no real state has, so wifi_ps_apply() cannot skip the call. */
    if (s_psApplyMu && xSemaphoreTake(s_psApplyMu, portMAX_DELAY) == pdTRUE) {
        s_psCur = WIFI_PS_MAX_MODEM;
        xSemaphoreGive(s_psApplyMu);
    } else {
        s_psCur = WIFI_PS_MAX_MODEM;
    }
    wifi_ps_apply();
}

void wifi_on_external_start(void)
{
    wifi_started_note();
}

void wifi_on_external_stop(void)
{
    if (s_awakeTimer) {
        esp_timer_stop(s_awakeTimer);
    }
    portENTER_CRITICAL(&s_psMux);
    s_awakeHold = false;
    s_awakeUntilUs = 0;
    portEXIT_CRITICAL(&s_psMux);
    if (s_psApplyMu && xSemaphoreTake(s_psApplyMu, portMAX_DELAY) == pdTRUE) {
        s_psCur = WIFI_PS_MIN_MODEM;
        xSemaphoreGive(s_psApplyMu);
    } else {
        s_psCur = WIFI_PS_MIN_MODEM;
    }
    s_wifiStarted = false;
}

static void softap_arm_idle(void);
static void ble_prov_arm_idle(void);
static void reconnect_arm(void);
static bool sta_apply_and_wait(const char *ssid, const char *password, int timeout_ms);

/* True while a provisioning window is under its hard lifetime cap. */
static bool prov_window_within_cap(int64_t start_us)
{
    return esp_timer_get_time() - start_us < (int64_t)PROV_WINDOW_MAX_MS * 1000;
}

/* Remaining ms under PROV_WINDOW_MAX_MS; 0 when the hard cap has elapsed. */
static uint32_t prov_window_remain_ms(int64_t start_us)
{
    const int64_t elapsed_ms =
        (esp_timer_get_time() - start_us) / 1000;
    if (elapsed_ms >= (int64_t)PROV_WINDOW_MAX_MS) {
        return 0;
    }
    return (uint32_t)((int64_t)PROV_WINDOW_MAX_MS - elapsed_ms);
}

/* Arm idle so HTTP/GATT touch cannot push past the 15 min hard cap. */
static uint32_t prov_clamp_idle_ms(uint32_t want_ms, int64_t start_us)
{
    const uint32_t remain = prov_window_remain_ms(start_us);
    if (remain == 0) {
        return 1; /* fire ASAP — callback closes even with clients linked */
    }
    return want_ms < remain ? want_ms : remain;
}

static void softap_arm_idle(void)
{
    if (!s_apIdleTimer || !s_softapUp) {
        return;
    }
    const uint32_t ms = prov_clamp_idle_ms((uint32_t)SOFTAP_IDLE_MS, s_apWindowStartUs);
    esp_timer_stop(s_apIdleTimer);
    esp_timer_start_once(s_apIdleTimer, (uint64_t)ms * 1000ULL);
}

static void ap_idle_timer_cb(void *arg)
{
    (void)arg;
    if (!s_softapUp) {
        return;
    }
    if (!prov_window_within_cap(s_apWindowStartUs)) {
        ESP_LOGI(TAG, "SoftAP hard cap %d ms — closing (clients=%d)",
                 PROV_WINDOW_MAX_MS, s_apClients);
        wifi_bg_post(WIFI_BG_AP_CLOSE);
        return;
    }
    if (s_apClients > 0) {
        ESP_LOGI(TAG, "SoftAP idle tick — %d client(s) still joined, extending", s_apClients);
        softap_arm_idle();
        return;
    }
    ESP_LOGI(TAG, "SoftAP idle %d ms — closing (clients=%d)", SOFTAP_IDLE_MS, s_apClients);
    wifi_bg_post(WIFI_BG_AP_CLOSE);
}

static uint32_t ble_idle_ms(void)
{
    int sec = cfg_ble_idle_sec_get();
    if (sec > 0) {
        /* Hard cap matches PROV_WINDOW_MAX_MS — NVS/HTTP must not arm 24 h. */
        if (sec > PROV_WINDOW_MAX_MS / 1000) {
            sec = PROV_WINDOW_MAX_MS / 1000;
        }
        return (uint32_t)sec * 1000u;
    }
    return (uint32_t)BLE_PROV_IDLE_MS;
}

static void ble_prov_arm_idle(void)
{
    if (!s_bleIdleTimer || !s_bleProvUp) {
        return;
    }
    const uint32_t ms = prov_clamp_idle_ms(ble_idle_ms(), s_bleWindowStartUs);
    esp_timer_stop(s_bleIdleTimer);
    esp_timer_start_once(s_bleIdleTimer, (uint64_t)ms * 1000ULL);
}

static void ble_idle_timer_cb(void *arg)
{
    (void)arg;
    if (!s_bleProvUp) {
        return;
    }
    if (!prov_window_within_cap(s_bleWindowStartUs)) {
        ESP_LOGI(TAG, "BLE hard cap %d ms — stop NimBLE", PROV_WINDOW_MAX_MS);
        wifi_bg_post(WIFI_BG_BLE_CLOSE);
        return;
    }
    if (ct_prov_ble_client_connected()) {
        ESP_LOGI(TAG, "BLE idle tick — GATT client linked, extending");
        ble_prov_arm_idle();
        return;
    }
    ESP_LOGI(TAG, "BLE idle %u ms — stop NimBLE (not a fault)",
             (unsigned)ble_idle_ms());
    /* LED comes from wifi_ble_prov_close → green / blue-joining — not sticky cyan. */
    wifi_bg_post(WIFI_BG_BLE_CLOSE);
}

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    if (!s_staStarted || s_scanInFlight) {
        return;
    }
    /* Normal backoff is suppressed while try_connect waits; the in-flight
     * quick-retry path sets s_inflightQuickRetry for ASSOC_FAIL etc. */
    if (s_userConnectInFlight && !s_inflightQuickRetry) {
        return;
    }
    const bool inflight = s_inflightQuickRetry;
    s_inflightQuickRetry = false;
#if CONFIG_BT_NIMBLE_ENABLED
    /* BLE CT-Prov owns the radio — do not steal airtime for STA join. */
    if (wifi_ble_prov_busy() || ct_prov_ble_is_up()) {
        return;
    }
#endif
    if (wifi_sta_is_connected()) {
        return;
    }
    if (inflight) {
        ESP_LOGI(TAG, "in-flight reconnect attempt");
    } else {
        ESP_LOGI(TAG, "reconnect attempt (backoff %d ms)", s_reconnectDelayMs);
        s_staState = WIFI_STA_RECONNECTING;
    }
    esp_wifi_connect();
}

static void reconnect_arm(void)
{
    if (!s_reconnectTimer || !s_staStarted || s_userConnectInFlight || s_scanInFlight) {
        return;
    }
#if CONFIG_BT_NIMBLE_ENABLED
    if (wifi_ble_prov_busy() || ct_prov_ble_is_up()) {
        return;
    }
#endif
    esp_timer_stop(s_reconnectTimer);
    esp_timer_start_once(s_reconnectTimer, (uint64_t)s_reconnectDelayMs * 1000ULL);
    int next = s_reconnectDelayMs * 2;
    if (next > RECONNECT_MAX_MS) {
        next = RECONNECT_MAX_MS;
    }
    s_reconnectDelayMs = next;
}

void wifi_softap_touch(void)
{
    if (s_softapUp) {
        softap_arm_idle();
    }
}

void wifi_softap_open_bg(void)
{
    wifi_bg_post(WIFI_BG_AP_OPEN);
}

void wifi_softap_close_bg(void)
{
    wifi_bg_post(WIFI_BG_AP_CLOSE);
}

void wifi_ble_prov_open_bg(void)
{
    wifi_bg_post(WIFI_BG_BLE_OPEN);
}

void wifi_ble_prov_close_bg(void)
{
    wifi_bg_post(WIFI_BG_BLE_CLOSE);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (!s_staStarted) {
            return;
        }
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)data;
        ESP_LOGW(TAG, "sta disconnected reason=%d", disc ? disc->reason : -1);
        evtlog_event("WIFI", "sta disconnect reason=%d", disc ? disc->reason : -1);
        /* Do not set FAIL_BIT here — association often disconnects once
         * before GOT_IP; try_connect waits on CONNECTED + timeout only. */
        xEventGroupClearBits(s_wifiEvent, WIFI_STA_CONNECTED_BIT);
        if (s_userConnectInFlight) {
            uint8_t reason = disc ? disc->reason : 0;
            if (!s_scanInFlight && sta_reason_inflight_retryable(reason)) {
                inflight_assoc_retry_arm(reason);
            }
        } else {
            s_staState = WIFI_STA_RECONNECTING;
            /* SoftAP open/close transitions own LED; once SoftAP is up, STA
             * must still reconnect or the unit stays offline until SoftAP
             * closes. BLE window owns cyan — do not flash blue over it. */
            if (s_bleProvUp || s_bleEntering || s_bleProvClosing) {
                led_set(LEDC_BLE_R, LED_BLINK);
            } else if (!s_softapOpening && !s_softapClosing) {
                if (!s_softapUp) {
                    led_set(LEDC_JOIN_R, LED_BLINK);
                }
                if (!s_scanInFlight) {
                    reconnect_arm();
                }
            }
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        if (!s_softapUp || s_softapClosing || wifi_ble_prov_busy()) {
            return;
        }
        s_apClients++;
        ESP_LOGI(TAG, "SoftAP client +1 (now %d)", s_apClients);
        softap_arm_idle();
        led_set(LEDC_NET_R, LED_BLINK);
        /* Phone joined SoftAP — ensure web is up; restore MQTT after bind. */
        if (!http_server_is_up()) {
            http_server_start();
            if (!http_server_is_up()) {
                httpd_arm_retry(20);
            }
        }
        if (wifi_sta_is_connected() && !mqtt_is_started()) {
            softap_arm_mqtt_defer();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        if (s_apClients > 0) {
            s_apClients--;
        }
        ESP_LOGI(TAG, "SoftAP client -1 (now %d)", s_apClients);
        softap_arm_idle();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
        ESP_LOGI(TAG, "WIFI_EVENT_AP_START");
        if (s_softapUp) {
            led_set(LEDC_NET_R, LED_BLINK);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        xEventGroupSetBits(s_wifiEvent, WIFI_SCAN_DONE_BIT);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        ESP_LOGW(TAG, "sta lost ip");
        xEventGroupClearBits(s_wifiEvent, WIFI_STA_CONNECTED_BIT);
        if (s_staStarted && !s_userConnectInFlight) {
            s_staState = WIFI_STA_RECONNECTING;
            if (!wifi_ble_prov_busy() && !s_softapOpening && !s_softapClosing) {
                if (!s_softapUp) {
                    led_set(LEDC_JOIN_R, LED_BLINK);
                }
                if (!s_scanInFlight) {
                    reconnect_arm();
                }
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "got ip " IPSTR, IP2STR(&e->ip_info.ip));
        evtlog_event("WIFI", "got_ip " IPSTR "%s", IP2STR(&e->ip_info.ip),
                     s_bleProvUp ? " (BLE window)" : "");
        evtlog_time_start();
        xEventGroupClearBits(s_wifiEvent, WIFI_STA_FAIL_BIT);
        xEventGroupSetBits(s_wifiEvent, WIFI_STA_CONNECTED_BIT);
        s_staState = WIFI_STA_CONNECTED;
        s_reconnectDelayMs = RECONNECT_MIN_MS;
        s_inflightRetryCount = 0;
        s_inflightQuickRetry = false;
        if (s_reconnectTimer) {
            esp_timer_stop(s_reconnectTimer);
        }
        if (wifi_ble_prov_busy()) {
            if (s_bleProvUp || s_bleEntering) {
                led_set(LEDC_BLE_R, LED_BLINK);
            }
            /* MQTT/httpd stay down across BLE enter/window/close teardown. */
        } else {
            wifi_led_apply_idle_state();
            if (!wifi_httpd_wanted()) {
                ota_selfcheck(false);
                mqtt_start();
            } else {
                /*
                 * Always httpd before mqtt on GOT_IP. mqtt has its own start-retry
                 * timer; httpd used to lose SoftAP-close / cold-boot races and leave
                 * LAN Web dead while the cloud still looked online.
                 */
                if (!http_server_is_up()) {
                    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
                    if (largest >= 7168) {
                        http_server_start();
                    } else {
                        ESP_LOGW(TAG, "GOT_IP httpd deferred (largest_int=%u)",
                                 (unsigned)largest);
                    }
                }
                if (http_server_is_up()) {
                    /* Confirm OTA once LAN web is up (covers headless / late IP). */
                    ota_selfcheck(true);
                }
                if (s_softapUp) {
                    /* SoftAP web first — mqtt_start pauses httpd; defer restore. */
                    if (!http_server_is_up()) {
                        httpd_arm_retry(20);
                    }
                    softap_arm_mqtt_defer();
                } else if (http_server_is_up()) {
                    mqtt_start();
                } else {
                    ESP_LOGW(TAG, "httpd not up after GOT_IP — retry, defer mqtt");
                    httpd_arm_retry(20);
                }
            }
        }
        sleep_on_sta_online();
    }
}

static void wifi_bg_run_httpd_retry(void)
{
    if (wifi_ble_prov_busy() || !wifi_httpd_wanted()) {
        return;
    }
    if (s_httpdPausedForMqtt) {
        /* MQTT owns the pause window — do not fight for port 80. */
        if (s_httpdRetryTimer && s_httpdRetryLeft > 0) {
            esp_timer_start_once(s_httpdRetryTimer, 500000ULL);
        }
        return;
    }
    if (http_server_is_stopping()) {
        if (s_httpdRetryTimer) {
            esp_timer_start_once(s_httpdRetryTimer, 300000ULL);
        }
        return;
    }
    if (!http_server_is_up()) {
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        if (largest < 7168) {
            ESP_LOGW(TAG, "httpd retry wait coalesce largest_int=%u left=%d",
                     (unsigned)largest, s_httpdRetryLeft);
        } else if (!s_httpdPausedForMqtt && !wifi_ble_prov_busy()) {
            http_server_start();
        }
    }
    if (http_server_is_up()) {
        ota_selfcheck(true);
        if (wifi_sta_is_connected()) {
            if (s_softapUp) {
                softap_arm_mqtt_defer();
            } else {
                mqtt_start();
            }
        }
        return;
    }
    if (s_httpdRetryLeft > 0 && s_httpdRetryTimer) {
        s_httpdRetryLeft--;
        esp_timer_start_once(s_httpdRetryTimer, 500000ULL);
    } else {
        /* Do not abandon forever — watchdog will re-arm. */
        ESP_LOGE(TAG, "httpd retry burst exhausted — watchdog will keep trying");
    }
}

static void httpd_retry_timer_cb(void *arg)
{
    (void)arg;
    wifi_bg_post(WIFI_BG_HTTPD_RETRY);
}

static void wifi_bg_run_httpd_watchdog(void)
{
    if (wifi_ble_prov_busy() || !wifi_httpd_wanted()) {
        return;
    }
    if (s_softapOpening || s_softapClosing) {
        return;
    }
    if (s_httpdPausedForMqtt) {
        return;
    }
    /* SoftAP UI and STA LAN Web both need port 80. */
    if (!s_softapUp && !wifi_sta_is_connected()) {
        return;
    }
    if (http_server_is_up() || http_server_is_stopping()) {
        return;
    }
    ESP_LOGW(TAG, "httpd watchdog — port 80 down (softap=%d sta=%d)",
             s_softapUp ? 1 : 0, wifi_sta_is_connected() ? 1 : 0);
    evtlog_event("HTTP", "watchdog restart softap=%d sta=%d",
                 s_softapUp ? 1 : 0, wifi_sta_is_connected() ? 1 : 0);
    httpd_wait_heap_for_start();
    /* Re-check after heap wait — MQTT pause / BLE may have claimed the window. */
    if (wifi_ble_prov_busy() ||
        s_httpdPausedForMqtt || http_server_is_up() || http_server_is_stopping()) {
        return;
    }
    http_server_start();
    if (!http_server_is_up()) {
        httpd_arm_retry(20);
    } else {
        ota_selfcheck(true);
        if (wifi_sta_is_connected() && !mqtt_is_started()) {
            if (s_softapUp) {
                softap_arm_mqtt_defer();
            } else {
                mqtt_start();
            }
        }
    }
}

static void httpd_watchdog_timer_cb(void *arg)
{
    (void)arg;
    wifi_bg_post(WIFI_BG_HTTPD_WD);
}

static esp_err_t wifi_driver_ensure(void)
{
    if (s_wifiDriverUp) {
        return ESP_OK;
    }
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    const bool lean = s_wifiLeanBuffers || s_bleProvUp || ct_prov_ble_is_up();
    /* After NimBLE re-init: trim static/dynamic buffers only. Do NOT disable
     * AMPDU/NVS or shrink wifi task stack — that caused STA reason=1 flaps
     * (assoc→run→init) before GOT_IP on Camthink_hi 11ax. */
    if (lean) {
        cfg.static_rx_buf_num = 3;
        cfg.dynamic_rx_buf_num = 6;
        cfg.tx_buf_type = 1;
        cfg.static_tx_buf_num = 0;
        cfg.dynamic_tx_buf_num = 6;
        cfg.cache_tx_buf_num = 4;
        cfg.rx_mgmt_buf_num = 4;
        cfg.mgmt_sbuf_num = 6;
        cfg.csi_enable = 0;
    }
    ESP_LOGI(TAG, "esp_wifi_init trying%s — free %u int %u largest_int %u",
             lean ? " (lean)" : "",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    esp_err_t err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init: %s (int %u largest_int %u)",
                 esp_err_to_name(err),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        return err;
    }
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    s_wifiDriverUp = true;
    ESP_LOGI(TAG, "Wi-Fi driver up — free %u int %u largest_int %u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return ESP_OK;
}

/** Full Wi-Fi teardown so NimBLE can claim contiguous internal RAM. */
static void wifi_driver_teardown(void)
{
    if (s_reconnectTimer) {
        esp_timer_stop(s_reconnectTimer);
    }
    bool have_ps_mu = (s_psApplyMu && xSemaphoreTake(s_psApplyMu, portMAX_DELAY) == pdTRUE);
    if (s_awakeTimer) {
        esp_timer_stop(s_awakeTimer);
    }
    portENTER_CRITICAL(&s_psMux);
    s_awakeHold = false;
    s_awakeUntilUs = 0;
    portEXIT_CRITICAL(&s_psMux);

    if (s_wifiDriverUp) {
        if (s_wifiStarted) {
            esp_wifi_stop();
            s_wifiStarted = false;
            vTaskDelay(pdMS_TO_TICKS(120));
        }
        if (s_awakeTimer) {
            esp_timer_stop(s_awakeTimer);
        }
        esp_err_t err = esp_wifi_deinit();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_wifi_deinit: %s", esp_err_to_name(err));
        }
        s_wifiDriverUp = false;
        s_wifiLeanBuffers = true; /* next esp_wifi_init must stay lean for httpd */
        s_staStarted = false;
        s_staState = WIFI_STA_IDLE;
        if (s_wifiEvent) {
            xEventGroupClearBits(s_wifiEvent,
                                 WIFI_STA_CONNECTED_BIT | WIFI_STA_FAIL_BIT | WIFI_SCAN_DONE_BIT);
        }
        vTaskDelay(pdMS_TO_TICKS(100));
        ESP_LOGI(TAG, "Wi-Fi torn down — free %u int %u largest_int %u",
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }
    /* A fresh driver starts with power save on — keep s_psCur synced under s_psApplyMu. */
    s_psCur = WIFI_PS_MIN_MODEM;
    if (have_ps_mu) {
        xSemaphoreGive(s_psApplyMu);
    }
}

void wifi_open(void)
{
    s_provStateMu = xSemaphoreCreateRecursiveMutex();
    s_wifiEvent = xEventGroupCreate();
    s_staState = WIFI_STA_IDLE;
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_staNetif = esp_netif_create_default_wifi_sta();
    s_apNetif = esp_netif_create_default_wifi_ap();

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, wifi_event_handler, NULL));

    s_wifiBgQ = xQueueCreateStatic(WIFI_BG_Q_LEN, sizeof(int), s_wifiBgQstorage, &s_wifiBgQmem);
    ESP_ERROR_CHECK(s_wifiBgQ ? ESP_OK : ESP_ERR_NO_MEM);
    TaskHandle_t bg = xTaskCreateStatic(wifi_bg_worker, "wifi_bg", WIFI_BG_STACK,
                                        NULL, 5, s_wifiBgStack, &s_wifiBgTcb);
    ESP_ERROR_CHECK(bg ? ESP_OK : ESP_ERR_NO_MEM);

    const esp_timer_create_args_t idle_args = {
        .callback = ap_idle_timer_cb,
        .name = "ap_idle",
    };
    ESP_ERROR_CHECK(esp_timer_create(&idle_args, &s_apIdleTimer));

    const esp_timer_create_args_t ble_idle_args = {
        .callback = ble_idle_timer_cb,
        .name = "ble_idle",
    };
    ESP_ERROR_CHECK(esp_timer_create(&ble_idle_args, &s_bleIdleTimer));

    const esp_timer_create_args_t recon_args = {
        .callback = reconnect_timer_cb,
        .name = "sta_recon",
    };
    ESP_ERROR_CHECK(esp_timer_create(&recon_args, &s_reconnectTimer));

    s_psApplyMu = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(s_psApplyMu ? ESP_OK : ESP_ERR_NO_MEM);

    const esp_timer_create_args_t awake_args = {
        .callback = awake_timer_cb,
        .name = "radio_awake",
    };
    ESP_ERROR_CHECK(esp_timer_create(&awake_args, &s_awakeTimer));

    const esp_timer_create_args_t httpd_retry_args = {
        .callback = httpd_retry_timer_cb,
        .name = "httpd_retry",
    };
    ESP_ERROR_CHECK(esp_timer_create(&httpd_retry_args, &s_httpdRetryTimer));

    const esp_timer_create_args_t httpd_wd_args = {
        .callback = httpd_watchdog_timer_cb,
        .name = "httpd_wd",
    };
    ESP_ERROR_CHECK(esp_timer_create(&httpd_wd_args, &s_httpdWatchdogTimer));
    /* 30s: catch SoftAP-close / OOM races that left port 80 down permanently. */
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_httpdWatchdogTimer, 30000000ULL));

    const esp_timer_create_args_t softap_mqtt_args = {
        .callback = softap_mqtt_defer_cb,
        .name = "ap_mqtt",
    };
    ESP_ERROR_CHECK(esp_timer_create(&softap_mqtt_args, &s_softapMqttDeferTimer));

    /* Init Wi-Fi before httpd so STA buffers allocate while largest_int is high. */
    ESP_ERROR_CHECK(wifi_driver_ensure());
}

/* wifi_config_t.sta.ssid is 32 raw bytes (NUL optional). wifiAttr_t.ssid[33]
 * holds 32 + NUL; strlcpy into sizeof==32 would truncate a full 32-byte SSID. */
static void sta_cfg_set_ssid(wifi_config_t *wc, const char *ssid)
{
    size_t n = ssid ? strnlen(ssid, 32) : 0;
    memset(wc->sta.ssid, 0, sizeof(wc->sta.ssid));
    if (n > 0) {
        memcpy(wc->sta.ssid, ssid, n);
    }
}

static bool sta_apply_and_wait(const char *ssid, const char *password, int timeout_ms)
{
    if (!ssid || ssid[0] == '\0') {
        return false;
    }
    if (wifi_driver_ensure() != ESP_OK) {
        return false;
    }
    if (timeout_ms <= 0) {
        timeout_ms = STA_CONNECT_TIMEOUT_MS;
    }

    portENTER_CRITICAL(&s_wifiOpMux);
    if (s_userConnectInFlight || s_scanInFlight) {
        portEXIT_CRITICAL(&s_wifiOpMux);
        ESP_LOGW(TAG, "sta_apply_and_wait skipped — radio op busy");
        return false;
    }
    s_userConnectInFlight = true;
    portEXIT_CRITICAL(&s_wifiOpMux);
    s_inflightRetryCount = 0;
    s_inflightQuickRetry = false;
    if (s_reconnectTimer) {
        esp_timer_stop(s_reconnectTimer);
    }
    s_staState = WIFI_STA_CONNECTING;

    wifi_mode_t mode = s_softapUp ? WIFI_MODE_APSTA : WIFI_MODE_STA;
    esp_err_t err = esp_wifi_set_mode(mode);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_mode failed: %s", esp_err_to_name(err));
        portENTER_CRITICAL(&s_wifiOpMux);
        s_userConnectInFlight = false;
        portEXIT_CRITICAL(&s_wifiOpMux);
        s_staState = WIFI_STA_IDLE;
        return false;
    }

    wifi_config_t wc = { 0 };
    sta_cfg_set_ssid(&wc, ssid);
    strlcpy((char *)wc.sta.password, password ? password : "", sizeof(wc.sta.password));
    /* Allow WPA2/WPA3 personal; open when no password. */
    wc.sta.threshold.authmode = password && password[0]
                                    ? WIFI_AUTH_WPA_WPA2_PSK
                                    : WIFI_AUTH_OPEN;
    err = esp_wifi_set_config(WIFI_IF_STA, &wc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "sta set_config failed: %s", esp_err_to_name(err));
        portENTER_CRITICAL(&s_wifiOpMux);
        s_userConnectInFlight = false;
        portEXIT_CRITICAL(&s_wifiOpMux);
        s_staState = WIFI_STA_IDLE;
        return false;
    }

    if (!s_wifiStarted) {
        err = esp_wifi_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "wifi_start failed: %s", esp_err_to_name(err));
            portENTER_CRITICAL(&s_wifiOpMux);
            s_userConnectInFlight = false;
            portEXIT_CRITICAL(&s_wifiOpMux);
            s_staState = WIFI_STA_IDLE;
            return false;
        }
        wifi_started_note();
    }

    s_staStarted = true;
#if CONFIG_BT_NIMBLE_ENABLED
    const bool ble_coex = s_bleProvUp || ct_prov_ble_is_up();
    if (ble_coex) {
        const esp_coex_prefer_t pref =
            ct_prov_ble_client_connected() ? ESP_COEX_PREFER_BALANCE : ESP_COEX_PREFER_WIFI;
        (void)esp_coex_preference_set(pref);
        ct_prov_ble_rf_quiet();
        vTaskDelay(pdMS_TO_TICKS(100));
        ESP_LOGI(TAG, "BLE coex: %s for associate ssid=%s timeout=%dms",
                 pref == ESP_COEX_PREFER_BALANCE ? "balance" : "prefer-wifi",
                 ssid, timeout_ms);
    }
#endif
    xEventGroupClearBits(s_wifiEvent, WIFI_STA_CONNECTED_BIT | WIFI_STA_FAIL_BIT | WIFI_STA_ABORT_BIT);
    esp_wifi_disconnect();
    /* Give the AP a beat after disconnect — 80ms was too tight on some 11ax. */
    vTaskDelay(pdMS_TO_TICKS(STA_CONNECT_SETTLE_MS));
    esp_wifi_connect();

    EventBits_t bits = xEventGroupWaitBits(s_wifiEvent,
                                           WIFI_STA_CONNECTED_BIT | WIFI_STA_ABORT_BIT,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
    portENTER_CRITICAL(&s_wifiOpMux);
    s_userConnectInFlight = false;
    portEXIT_CRITICAL(&s_wifiOpMux);
    s_inflightQuickRetry = false;
    if (s_reconnectTimer) {
        esp_timer_stop(s_reconnectTimer);
    }
#if CONFIG_BT_NIMBLE_ENABLED
    if (ble_coex) {
        (void)esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
        if (!(bits & WIFI_STA_ABORT_BIT)) {
            ct_prov_ble_rf_restore();
        }
    }
#endif

    if (bits & WIFI_STA_ABORT_BIT) {
        ESP_LOGW(TAG, "sta connect wait aborted (ssid=%s)", ssid);
        return false;
    }

    if (bits & WIFI_STA_CONNECTED_BIT) {
        s_staState = WIFI_STA_CONNECTED;
        s_reconnectDelayMs = RECONNECT_MIN_MS;
        ESP_LOGI(TAG, "sta associated ssid=%s", ssid);
        return true;
    }

    ESP_LOGW(TAG, "sta connect timeout/failed for ssid=%s", ssid);
#if CONFIG_BT_NIMBLE_ENABLED
    if (ble_coex) {
        /* Keep radio free for BLE; wifi_ble_prov_close() reconnects from NVS. */
        esp_wifi_disconnect();
        s_staStarted = false;
        s_staState = WIFI_STA_IDLE;
        return false;
    }
#endif
    /* Do not keep retrying an unsaved candidate; restore NVS network if any. */
    wifiAttr_t saved;
    cfg_get_wifi_attr(&saved);
    if (saved.ssid[0] != '\0') {
        esp_wifi_disconnect();
        wifi_config_t wc = { 0 };
        sta_cfg_set_ssid(&wc, saved.ssid);
        strlcpy((char *)wc.sta.password, saved.password, sizeof(wc.sta.password));
        wc.sta.threshold.authmode = saved.password[0] ? WIFI_AUTH_WPA_WPA2_PSK : WIFI_AUTH_OPEN;
        esp_wifi_set_config(WIFI_IF_STA, &wc);
        s_staStarted = true;
        s_staState = WIFI_STA_RECONNECTING;
        s_reconnectDelayMs = RECONNECT_MIN_MS;
        reconnect_arm();
    } else {
        if (s_reconnectTimer) {
            esp_timer_stop(s_reconnectTimer);
        }
        esp_wifi_disconnect();
        wifi_config_t clear = { 0 };
        esp_wifi_set_config(WIFI_IF_STA, &clear);
        s_staStarted = false;
        s_staState = WIFI_STA_IDLE;
    }
    return false;
}

void wifi_sta_abort_wait(void)
{
    if (s_wifiEvent) {
        xEventGroupSetBits(s_wifiEvent, WIFI_STA_ABORT_BIT);
    }
}

void wifi_sta_disconnect_and_clear(void)
{
    if (s_reconnectTimer) {
        esp_timer_stop(s_reconnectTimer);
    }
    if (s_wifiDriverUp) {
        esp_wifi_disconnect();
        wifi_config_t clear = { 0 };
        esp_wifi_set_config(WIFI_IF_STA, &clear);
    }
    s_staStarted = false;
    s_staState = WIFI_STA_IDLE;
    if (s_wifiEvent) {
        xEventGroupClearBits(s_wifiEvent, WIFI_STA_CONNECTED_BIT | WIFI_STA_FAIL_BIT);
    }
}

bool wifi_sta_try_connect(const char *ssid, const char *password, int timeout_ms)
{
    return sta_apply_and_wait(ssid, password, timeout_ms);
}

bool wifi_sta_reconnect_saved(int timeout_ms)
{
    wifiAttr_t wifi;
    cfg_get_wifi_attr(&wifi);
    if (wifi.ssid[0] == '\0') {
        if (s_reconnectTimer) {
            esp_timer_stop(s_reconnectTimer);
        }
        esp_wifi_disconnect();
        s_staStarted = false;
        s_staState = WIFI_STA_IDLE;
        return false;
    }
    /* timeout_ms == 0: restore config and kick connect without blocking. */
    if (timeout_ms == 0) {
        if (wifi_driver_ensure() != ESP_OK) {
            return false;
        }
        wifi_mode_t mode = s_softapUp ? WIFI_MODE_APSTA : WIFI_MODE_STA;
        if (esp_wifi_set_mode(mode) != ESP_OK) {
            return false;
        }
        wifi_config_t wc = { 0 };
        sta_cfg_set_ssid(&wc, wifi.ssid);
        strlcpy((char *)wc.sta.password, wifi.password, sizeof(wc.sta.password));
        wc.sta.threshold.authmode = wifi.password[0] ? WIFI_AUTH_WPA_WPA2_PSK
                                                       : WIFI_AUTH_OPEN;
        if (esp_wifi_set_config(WIFI_IF_STA, &wc) != ESP_OK) {
            return false;
        }
        /* After wifi_driver_teardown (BLE enter), s_wifiStarted is false —
         * connect without start never associates. */
        if (!s_wifiStarted) {
            if (esp_wifi_start() != ESP_OK) {
                ESP_LOGE(TAG, "reconnect_saved: wifi_start failed");
                return false;
            }
            wifi_started_note();
            vTaskDelay(pdMS_TO_TICKS(120));
        }
        s_staStarted = true;
        s_userConnectInFlight = false;
        s_staState = WIFI_STA_RECONNECTING;
        s_reconnectDelayMs = RECONNECT_MIN_MS;
        /* One connect only — arming reconnect here raced a second
         * esp_wifi_connect() while still associating ("sta is connecting"). */
        if (s_reconnectTimer) {
            esp_timer_stop(s_reconnectTimer);
        }
        esp_wifi_connect();
        return false;
    }
    return sta_apply_and_wait(wifi.ssid, wifi.password, timeout_ms);
}

bool wifi_sta_start(void)
{
    wifiAttr_t wifi;
    cfg_get_wifi_attr(&wifi);
    if (wifi.ssid[0] == '\0') {
        return false;
    }
    return sta_apply_and_wait(wifi.ssid, wifi.password, STA_CONNECT_TIMEOUT_MS);
}

wifi_sta_state_t wifi_sta_get_state(void)
{
    if (wifi_sta_is_connected()) {
        return WIFI_STA_CONNECTED;
    }
    return s_staState;
}

const char *wifi_sta_state_str(void)
{
    switch (wifi_sta_get_state()) {
    case WIFI_STA_CONNECTING: return "connecting";
    case WIFI_STA_CONNECTED: return "connected";
    case WIFI_STA_RECONNECTING: return "reconnecting";
    default: return "idle";
    }
}

static uint8_t softap_pick_channel(void)
{
    /* APSTA must share the STA home channel; a fixed SoftAP channel fights STA. */
    wifi_ap_record_t apinfo;
    if (wifi_sta_is_connected() && esp_wifi_sta_get_ap_info(&apinfo) == ESP_OK &&
        apinfo.primary >= 1 && apinfo.primary <= 14) {
        return apinfo.primary;
    }
    return 6;
}

static esp_err_t softap_apply_config(void)
{
    char ssid[32];
    char pass[CFG_SOFTAP_PASS_MAX + 2];
    wifi_get_ap_ssid(ssid, sizeof(ssid));
    cfg_get_softap_pass(pass, sizeof(pass));

    wifi_config_t ap = { 0 };
    strlcpy((char *)ap.ap.ssid, ssid, sizeof(ap.ap.ssid));
    strlcpy((char *)ap.ap.password, pass, sizeof(ap.ap.password));
    memset(pass, 0, sizeof(pass));
    ap.ap.ssid_len = strlen(ssid);
    ap.ap.channel = softap_pick_channel();
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap.ap.max_connection = 4;
    ap.ap.ssid_hidden = 0;
    ap.ap.beacon_interval = 100;
    /* Optional PMF — required=true breaks many phones on SoftAP. */
    ap.ap.pmf_cfg.capable = true;
    ap.ap.pmf_cfg.required = false;
    ESP_LOGI(TAG, "SoftAP config ssid=%s ch=%u", ssid, (unsigned)ap.ap.channel);
    esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (err != ESP_OK) {
        return err;
    }
    /* APSTA + HE STA often demotes SoftAP oddly; lock AP iface to 11bgn so
     * phones can associate (11ax-only SoftAP beacons are a common miss). */
    const uint8_t proto = WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N;
    err = esp_wifi_set_protocol(WIFI_IF_AP, proto);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SoftAP set_protocol BGN: %s (continue)", esp_err_to_name(err));
        return ESP_OK;
    }
    ESP_LOGI(TAG, "SoftAP protocol locked to 11bgn");
    return ESP_OK;
}

/**
 * First-time SoftAP only: paint SSID/pass/URL QR.
 * Later SoftAP sessions must NOT touch the panel — customers may already
 * have art on screen and only need the phone config UI at 192.168.4.1.
 */
static void softap_present_setup_guide_if_needed(void)
{
    if (config_has_wifi()) {
        ESP_LOGI(TAG, "SoftAP up — keep current panel (Wi-Fi already saved)");
        return;
    }
    char ap[32];
    wifi_get_ap_ssid(ap, sizeof(ap));
    if (app_epd_setup_screen_async(ap) != 0) {
        ESP_LOGW(TAG, "setup screen queue failed — fallback text");
        char line1[64];
        char line2[80];
        char pass[CFG_SOFTAP_PASS_MAX + 2];
        cfg_get_softap_pass(pass, sizeof(pass));
        snprintf(line1, sizeof(line1), "1. Join WiFi: %s", ap);
        snprintf(line2, sizeof(line2), "pass %s", pass);
        memset(pass, 0, sizeof(pass));
        const char *lines[] = { line1, line2, "2. Open http://192.168.4.1" };
        app_epd_boot_screen_async("EK410 SETUP", lines, 3);
    }
    /* SoftAP close restores logo only if user did not push new art. */
    s_softapPaintedGuide = true;
    app_epd_note_system_frame();
}

/* SoftAP open aborted: undo opening state / LED, restore STA mode if APSTA
 * was already applied, give MQTT back if the open stopped it, and restore
 * the CYCLE window the open cancelled. */
static void softap_open_abort(bool restart_mqtt)
{
    s_softapOpening = false;
    /* set_mode(APSTA) may have succeeded before a later step failed. */
    if (s_staStarted) {
        if (esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK) {
            if (!wifi_sta_is_connected() && config_has_wifi()) {
                s_reconnectDelayMs = RECONNECT_MIN_MS;
                (void)esp_wifi_connect();
                reconnect_arm();
            }
        }
    } else if (config_has_wifi()) {
        (void)wifi_sta_reconnect_saved(0);
    }
    wifi_led_apply_idle_state();
    if (restart_mqtt) {
        mqtt_start();
    }
    sleep_on_prov_closed();
}

void wifi_softap_open(void)
{
    prov_state_lock();
    if (s_softapUp) {
        ESP_LOGI(TAG, "SoftAP already up — refresh idle timer");
        softap_arm_idle();
        led_set(LEDC_NET_R, LED_BLINK);
        prov_state_unlock();
        return;
    }
    if (s_softapOpening) {
        ESP_LOGI(TAG, "SoftAP open already in progress — ignore");
        prov_state_unlock();
        return;
    }
    if (ota_busy()) {
        ESP_LOGW(TAG, "SoftAP open refused — OTA in progress");
        evtlog_event("WIFI", "SoftAP refused ota busy");
        wifi_set_last_error("ota_busy");
        led_pulse(LEDC_ERR_R, 1200);
        prov_state_unlock();
        return;
    }

    if (s_bleEntering) {
        /* BLE teardown/bring-up owns the radio right now: queue the request;
         * the BLE start (or its failure) delivers the SoftAP. */
        ESP_LOGI(TAG, "SoftAP requested during BLE enter — deferred");
        cfg_softap_pending_set(true);
        prov_state_unlock();
        return;
    }

    sleep_cancel(); /* provisioning must not be killed by sleep window */
    /* SoftAP XOR BLE: stop NimBLE in-process, then continue into SoftAP
     * bring-up iteratively (avoids recursive re-entry on prov_worker stack). */
    if (s_bleProvUp || s_bleProvClosing || ct_prov_ble_is_up()) {
        ESP_LOGI(TAG, "SoftAP open — stop BLE then SoftAP");
        cfg_softap_pending_set(false);
        s_bleCloseForSoftap = true;
        wifi_ble_prov_close();
        s_bleCloseForSoftap = false;
        if (s_softapUp || s_softapOpening || wifi_ble_prov_busy()) {
            prov_state_unlock();
            return;
        }
    }
    led_set(LEDC_NET_R, LED_BLINK);
    s_softapOpening = true;
    /* Stop STA backoff so APSTA bring-up is not racing esp_wifi_connect(). */
    if (s_reconnectTimer) {
        esp_timer_stop(s_reconnectTimer);
    }
    /*
     * SoftAP beacon needs contiguous internal RAM. Stop MQTT only when the
     * heap is already tight — SoftAP-first UX should not force "MQTT 未连接"
     * every time the hotspot opens if memory already allows APSTA.
     */
    size_t largest_before =
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    const bool stopped_mqtt =
        mqtt_is_started() && largest_before < SOFTAP_OPEN_KEEP_MQTT_INT;
    if (stopped_mqtt) {
        if (mqtt_stop_wait(5000) != 0) {
            ESP_LOGE(TAG, "SoftAP open aborted — mqtt_stop busy");
            evtlog_event("WIFI", "SoftAP open aborted mqtt busy");
            wifi_set_last_error("mqtt_busy");
            softap_open_abort(false);
            led_pulse(LEDC_ERR_R, 1200);
            prov_state_unlock();
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(150));
    } else if (mqtt_is_started()) {
        ESP_LOGI(TAG, "SoftAP open — keep MQTT (largest_int=%u)",
                 (unsigned)largest_before);
    }
    if (wifi_driver_ensure() != ESP_OK) {
        softap_open_abort(stopped_mqtt);
        prov_state_unlock();
        return;
    }
    ESP_LOGI(TAG, "SoftAP open — free heap %u int %u largest_int %u stopped_mqtt=%d",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             stopped_mqtt ? 1 : 0);

    wifi_mode_t mode = s_staStarted ? WIFI_MODE_APSTA : WIFI_MODE_AP;
    esp_err_t err = esp_wifi_set_mode(mode);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_mode failed: %s", esp_err_to_name(err));
        softap_open_abort(stopped_mqtt);
        led_pulse(LEDC_ERR_R, 1200);
        prov_state_unlock();
        return;
    }
    err = softap_apply_config();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ap set_config failed: %s", esp_err_to_name(err));
        softap_open_abort(stopped_mqtt);
        led_pulse(LEDC_ERR_R, 1200);
        prov_state_unlock();
        return;
    }
    if (!s_wifiStarted) {
        err = esp_wifi_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "wifi_start failed: %s", esp_err_to_name(err));
            softap_open_abort(stopped_mqtt);
            led_pulse(LEDC_ERR_R, 1200);
            prov_state_unlock();
            return;
        }
        wifi_started_note();
    }

    s_apWindowStartUs = esp_timer_get_time();
    s_softapUp = true;
    s_softapOpening = false;
    s_apClients = 0;
    wifi_clear_last_error();
    led_set(LEDC_NET_R, LED_BLINK);
    softap_arm_idle();

    /* mqtt_stop above frees internal RAM — SoftAP UI first, MQTT later. */
    if (!http_server_is_up()) {
        http_server_start();
        if (!http_server_is_up()) {
            ESP_LOGW(TAG, "SoftAP up but httpd failed — arm retry");
            httpd_arm_retry(20);
        }
    }

    /* If APSTA briefly dropped STA, kick one reconnect without backoff thrash. */
    if (s_staStarted && !wifi_sta_is_connected()) {
        ESP_LOGI(TAG, "SoftAP up — STA dropped during APSTA, reconnecting");
        s_reconnectDelayMs = RECONNECT_MIN_MS;
        esp_wifi_connect();
        reconnect_arm();
    } else if (wifi_sta_is_connected()) {
        /* Restore MQTT only if we stopped it; never pause SoftAP web first. */
        if (stopped_mqtt || !mqtt_is_started()) {
            softap_arm_mqtt_defer();
        }
    }

    char ssid[32];
    wifi_get_ap_ssid(ssid, sizeof(ssid));
    evtlog_event("WIFI", "SoftAP up ssid=%s", ssid);
    ESP_LOGI(TAG, "SoftAP up: %s / %s -> http://192.168.4.1/ (idle %ds)",
             ssid,
             cfg_softap_pass_is_custom() ? "(custom)" : CFG_SOFTAP_PASS_DEFAULT,
             SOFTAP_IDLE_MS / 1000);
    softap_present_setup_guide_if_needed();
    prov_state_unlock();
}

static void softap_close_internal(void)
{
    prov_state_lock();
    if (!s_softapUp) {
        prov_state_unlock();
        return;
    }
    esp_timer_stop(s_apIdleTimer);
    softap_cancel_mqtt_defer();
    s_softapClosing = true;
    s_softapUp = false;
    ct_prov_on_prov_closed();
    s_apClients = 0;

    if (s_staStarted) {
        esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "revert STA mode: %s", esp_err_to_name(err));
        }
        /* APSTA→STA can drop STA association while netif IP hasn't expired yet
         * (120s lost-IP timer): verify actual AP association before claiming up. */
        bool assoc_ok = false;
        if (s_staNetif) {
            esp_netif_ip_info_t ip = { 0 };
            wifi_ap_record_t ap = { 0 };
            if (esp_netif_get_ip_info(s_staNetif, &ip) == ESP_OK &&
                ip.ip.addr != 0 &&
                esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                assoc_ok = true;
            }
        }
        if (assoc_ok) {
            xEventGroupSetBits(s_wifiEvent, WIFI_STA_CONNECTED_BIT);
            s_staState = WIFI_STA_CONNECTED;
        } else {
            xEventGroupClearBits(s_wifiEvent, WIFI_STA_CONNECTED_BIT);
            s_staState = WIFI_STA_RECONNECTING;
        }
    } else if (config_has_wifi()) {
        /* E.g. BLE → SoftAP (AP-only) → SoftAP close: restore saved STA join. */
        ESP_LOGI(TAG, "SoftAP closed — restoring saved STA join");
        (void)wifi_sta_reconnect_saved(0);
    } else {
        esp_wifi_stop();
        s_wifiStarted = false;
    }

    if (s_softapPaintedGuide) {
        s_softapPaintedGuide = false;
        if (app_epd_has_user_content()) {
            ESP_LOGI(TAG, "SoftAP closed — keep user content (no logo)");
        } else if (app_epd_last_frame_async() == 0) {
            ESP_LOGI(TAG, "SoftAP closed — restore last frame");
        } else {
            ESP_LOGI(TAG, "SoftAP closed — restore CamThink logo");
            if (app_epd_splash_async() != 0) {
                ESP_LOGW(TAG, "logo restore queue failed");
            }
        }
    }

    s_softapClosing = false;
    wifi_led_apply_idle_state();
    /*
     * SoftAP APSTA leaves internal heap fragmented. Bounce httpd (wait for
     * real stop), bring LAN Web back with retry, then MQTT — never leave
     * port 80 dead while the cloud still looks online.
     */
    if (http_server_is_up() || http_server_is_stopping()) {
        http_server_stop();
    }
    wifi_network_services_restore(wifi_sta_is_connected());
    if (s_staStarted) {
        /* APSTA→STA can drop the link after the checks above (the DISCONNECTED
         * handler skips reconnect while closing): the backoff timer no-ops
         * when STA is really up and recovers it otherwise. */
        s_reconnectDelayMs = RECONNECT_MIN_MS;
        reconnect_arm();
    }
    /* Hibernate saved under the hotspot, or the CYCLE window its open
     * cancelled; with no IP yet this also bounds the join wait. */
    sleep_on_prov_closed();
    evtlog_event("WIFI", "SoftAP closed sta=%d httpd=%d",
                 wifi_sta_is_connected() ? 1 : 0, http_server_is_up() ? 1 : 0);
    ESP_LOGI(TAG, "SoftAP closed (led=%s httpd=%d)",
             wifi_sta_is_connected() ? "green" : (s_staStarted || config_has_wifi() ? "orange-blink" : "green-idle"),
             http_server_is_up() ? 1 : 0);
    prov_state_unlock();
}

void wifi_softap_close(void)
{
    softap_close_internal();
}

bool wifi_softap_is_up(void)
{
    return s_softapUp;
}

bool wifi_httpd_wanted(void)
{
    return s_softapUp || cfg_lan_http_enabled();
}

uint32_t wifi_get_ap_ip_u32(void)
{
    if (!s_softapUp) {
        return 0;
    }
    if (s_apNetif) {
        esp_netif_ip_info_t ip = { 0 };
        if (esp_netif_get_ip_info(s_apNetif, &ip) == ESP_OK && ip.ip.addr != 0) {
            return ip.ip.addr;
        }
    }
    return htonl(0xC0A80401U);
}

void wifi_httpd_sync_bg(void)
{
    wifi_bg_post(WIFI_BG_HTTPD_SYNC);
}

void wifi_softap_reload_bg(void)
{
    wifi_bg_post(WIFI_BG_SOFTAP_RELOAD);
}

/**
 * Start BLE CT-Prov in-process. Stops SoftAP/httpd/mqtt first (XOR).
 */
static void ble_enter_restore(bool was_softap)
{
    s_bleEntering = false;
    (void)wifi_driver_ensure();
    if (wifi_httpd_wanted() && !http_server_is_up()) {
        http_server_start();
    }
    if (was_softap || cfg_softap_pending_get()) {
        /* SoftAP was up before the enter, or was requested while BLE came up. */
        cfg_softap_pending_set(false);
        ESP_LOGW(TAG, "BLE enter aborted — restoring SoftAP");
        wifi_softap_open();
        if (wifi_softap_is_up()) {
            evtlog_event("BLE", "enter aborted → SoftAP restored");
            return;
        }
        ESP_LOGW(TAG, "SoftAP restore failed — leave STA/MQTT for retry");
        evtlog_event("BLE", "SoftAP restore failed; STA left up");
    }
    if (config_has_wifi()) {
        if (!wifi_sta_is_connected()) {
            wifi_sta_reconnect_saved(0);
        } else {
            mqtt_start();
        }
    }
    wifi_led_apply_idle_state();
    led_pulse(LEDC_ERR_R, 1200);
    sleep_on_prov_closed(); /* BLE enter cancelled the CYCLE window up front */
}

void wifi_ble_prov_enter(void)
{
    prov_state_lock();
    if (s_bleProvUp) {
        ble_prov_arm_idle();
        led_set(LEDC_BLE_R, LED_BLINK);
        prov_state_unlock();
        return;
    }
    if (s_bleEntering || s_bleProvClosing) {
        /* Two overlapping enters (or enter while closing) would tear Wi-Fi
         * down twice or double-init NimBLE. */
        ESP_LOGW(TAG, "BLE enter/close already in progress — ignore");
        prov_state_unlock();
        return;
    }
    if (ota_busy()) {
        ESP_LOGW(TAG, "BLE enter refused — OTA in progress");
        evtlog_event("BLE", "enter refused ota busy");
        wifi_set_last_error("ota_busy");
        led_pulse(LEDC_ERR_R, 1200);
        prov_state_unlock();
        return;
    }

    /* Lock cyan before teardown — STA_DISCONNECTED must not flash blue. */
    s_bleEntering = true;
    s_httpdPausedForMqtt = false; /* release MQTT pause so restore can restart httpd */
    led_set(LEDC_BLE_R, LED_BLINK);
    sleep_cancel();
    cfg_softap_pending_set(false);
    cfg_ble_prov_boot_set(false);
    const bool was_softap = s_softapUp;
    if (app_epd_net_fetch_busy()) {
        ESP_LOGI(TAG, "BLE enter: waiting for active URL/proxy fetch to unwind");
        if (!app_epd_wait_net_fetch_idle(8000)) {
            ESP_LOGE(TAG, "BLE enter aborted — net fetch still busy");
            evtlog_event("BLE", "enter aborted net fetch busy");
            wifi_set_last_error("net_fetch_busy");
            /* Nothing torn down yet — do not restart httpd/mqtt while TLS is active. */
            s_bleEntering = false;
            wifi_led_apply_idle_state();
            led_pulse(LEDC_ERR_R, 1200);
            sleep_on_prov_closed();
            prov_state_unlock();
            return;
        }
    }
    if (s_softapUp) {
        softap_close_internal();
    }
    if (s_reconnectTimer) {
        esp_timer_stop(s_reconnectTimer);
    }
    ESP_LOGI(TAG, "BLE enter: stop mqtt/wifi/httpd");
    /* Large preview telemetry can hold the MQTT mutex >1.5s — budget retries. */
    if (mqtt_stop_wait(5000) != 0) {
        ESP_LOGE(TAG, "BLE enter aborted — mqtt_stop busy (retry SoftAP/STA)");
        evtlog_event("BLE", "enter aborted mqtt busy");
        wifi_set_last_error("mqtt_busy");
        ble_enter_restore(was_softap);
        prov_state_unlock();
        return;
    }
    /* Stop httpd before tearing down Wi-Fi so in-flight HTTP handlers
     * (scanWifi / try_connect / ctprov) exit cleanly first. */
    http_server_stop();
    (void)http_server_stop_wait(2000);
    wifi_driver_teardown();
    /* Wait for heap coalesce after Wi-Fi + httpd teardown. */
    for (int i = 0; i < 60; i++) {
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        if (largest >= 20480 && !http_server_is_up() && !http_server_is_stopping()) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    led_set(LEDC_BLE_R, LED_BLINK);

    ESP_LOGI(TAG, "BLE enter — free heap %u int %u largest_int %u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    if (ct_prov_ble_start() != ESP_OK) {
        ESP_LOGE(TAG, "CT-Prov BLE start failed");
        wifi_set_last_error("ble_start_failed");
        ble_enter_restore(was_softap);
        prov_state_unlock();
        return;
    }

    s_bleWindowStartUs = esp_timer_get_time();
    s_bleProvUp = true;
    wifi_clear_last_error();
    ble_prov_arm_idle();
    led_set(LEDC_BLE_R, LED_BLINK);
    evtlog_event("BLE", "CT-Prov up idle=%us", (unsigned)(ble_idle_ms() / 1000u));
    ESP_LOGI(TAG, "BLE CT-Prov up (idle %us) — cyan; MAIN click / PAGE hold / "
             "idle / session.close / SoftAP to exit",
             (unsigned)(ble_idle_ms() / 1000u));

    /* Warm Wi-Fi STA for scan while NimBLE advertises (coex).
     * Do this BEFORE the CT-Prov worker so wifi_init gets the free block. */
    for (int i = 0; i < 40; i++) {
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        if (largest >= 12288) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    size_t warm_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if (warm_largest < 10240) {
        ESP_LOGW(TAG, "BLE warm skip — largest_int %u < 10KB (manual SSID ok)",
                 (unsigned)warm_largest);
        wifi_set_last_error("ble_scan_warm_skip");
    } else if (wifi_driver_ensure() == ESP_OK &&
               esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK) {
        if (!s_wifiStarted && esp_wifi_start() == ESP_OK) {
            wifi_started_note();
            ESP_LOGI(TAG, "BLE warm: Wi-Fi STA idle ready for scan");
        }
    } else {
        ESP_LOGW(TAG, "BLE warm: Wi-Fi unavailable — NeoLink may need manual SSID");
        wifi_set_last_error("ble_scan_warm_skip");
    }

    if (ct_prov_ble_start_worker() != ESP_OK) {
        ESP_LOGW(TAG, "CT-Prov worker deferred fail — GATT cmds unavailable");
        wifi_set_last_error("ble_gatt_unavailable");
    }
    s_bleEntering = false;
    if (cfg_softap_pending_get()) {
        /* SoftAP was requested while BLE was coming up: deliver it now. */
        ESP_LOGI(TAG, "SoftAP pending after BLE start — switching to SoftAP");
        wifi_ble_prov_close();
    }
    prov_state_unlock();
}

void wifi_ble_prov_open(void)
{
    wifi_ble_prov_enter();
}

void wifi_ble_prov_close(void)
{
    prov_state_lock();
    if (s_bleProvClosing) {
        ESP_LOGW(TAG, "BLE close already in progress — ignore re-entry");
        prov_state_unlock();
        return;
    }
    /* sleep_now/power_off closes BLE: never reopen SoftAP from a pending flag. */
    const bool open_ap =
        cfg_softap_pending_get() && !sleep_closing_for_entry();
    cfg_softap_pending_set(false);
    cfg_ble_prov_boot_set(false);
    cfg_ble_idle_sec_set(0); /* clear CI override */

    s_bleProvClosing = true;
    if (s_bleProvUp || ct_prov_ble_is_up()) {
        if (s_bleIdleTimer) {
            esp_timer_stop(s_bleIdleTimer);
        }
        s_bleProvUp = false;
        ct_prov_ble_stop();
        ct_prov_on_prov_closed();
        /* Do NOT esp_bt_controller_mem_release — PAGE may re-open BLE later. */
        /* NimBLE teardown often drops STA — wait before reading link state. */
        vTaskDelay(pdMS_TO_TICKS(500));
        evtlog_event("BLE", "CT-Prov stopped");
        ESP_LOGI(TAG, "BLE CT-Prov stopped — free heap %u int %u largest_int %u",
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        /* The STA driver above came up while NimBLE held its memory, so its
         * blocks sit between NimBLE's. With NimBLE gone, 30 KB of internal
         * RAM is left in pieces of 4–8 KB: MQTT needs 8 KB in one, so after
         * a phone had connected it never started again until a reboot (seen
         * twice on hardware: largest 7936, then 4096 behind httpd). Start the
         * driver over on the coalesced heap, in the order of every other
         * start: Wi-Fi first, then httpd. */
        if (s_wifiDriverUp) {
            wifi_driver_teardown();
        }
    }

    /* Wait for NimBLE teardown to settle before re-initializing Wi-Fi.
     * Start Wi-Fi (lean buffers) BEFORE starting httpd — matching cold
     * boot in app_main — so esp_wifi_init(lean) does not split the 15 KB
     * internal block around httpd (avoiding largestInt=8704 on exit) and
     * open_ap avoids an unnecessary STA httpd bounce. */
    for (int i = 0; i < 40; i++) {
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        if (largest >= 7168) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    s_wifiLeanBuffers = true;
    (void)wifi_driver_ensure();
    if (s_bleCloseForSoftap) {
        s_bleProvClosing = false;
        evtlog_event("BLE", "exit → SoftAP handoff");
        prov_state_unlock();
        return;
    }
    if (open_ap) {
        s_bleProvClosing = false;
        evtlog_event("BLE", "exit → SoftAP pending");
        ESP_LOGI(TAG, "BLE exit — opening SoftAP (pending)");
        wifi_softap_open();
        prov_state_unlock();
        return;
    }
    s_bleProvClosing = false;
    if (wifi_httpd_wanted() && !http_server_is_up()) {
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        ESP_LOGI(TAG, "BLE exit post-wifi httpd (largest_int=%u)",
                 (unsigned)largest);
        http_server_start();
        if (!http_server_is_up()) {
            httpd_arm_retry(20);
        }
    }
    if (config_has_wifi()) {
        if (!wifi_sta_is_connected()) {
            evtlog_event("BLE", "exit → STA join (orange until IP)");
            ESP_LOGI(TAG, "BLE exit — STA join with saved wifi");
            wifi_sta_reconnect_saved(0);
        } else {
            wifi_network_services_restore(true);
        }
    }
    wifi_led_apply_idle_state();
    /* Hibernate saved under the window, or the CYCLE window BLE enter
     * cancelled; with no IP yet this bounds the join wait. */
    sleep_on_prov_closed();
    prov_state_unlock();
}

bool wifi_ble_prov_is_up(void)
{
    return s_bleProvUp;
}

bool wifi_ble_prov_busy(void)
{
    return s_bleProvUp || s_bleEntering || s_bleProvClosing;
}

void wifi_ble_prov_touch(void)
{
    if (s_bleProvUp) {
        ble_prov_arm_idle();
    }
}

void wifi_ap_start(void)
{
    wifi_softap_open();
}

void wifi_enter_ap_mode(void)
{
    wifi_softap_open();
}

bool wifi_sta_is_connected(void)
{
    return s_staStarted && (xEventGroupGetBits(s_wifiEvent) & WIFI_STA_CONNECTED_BIT);
}

void wifi_get_ip_str(char *buf, int buflen)
{
    buf[0] = '\0';
    if (s_staStarted && s_staNetif) {
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(s_staNetif, &ip) == ESP_OK && ip.ip.addr != 0) {
            snprintf(buf, buflen, IPSTR, IP2STR(&ip.ip));
            return;
        }
    }
    if (s_softapUp) {
        strlcpy(buf, "192.168.4.1", buflen);
    }
}

void wifi_get_ap_ssid(char *buf, int buflen)
{
    /* NeoLink SoftAP discovery expects legacy `<MODEL>_<MAC6>` (CT-Prov §16).
     * Device display name remains EK410-{deviceId} via getDevInfo / MQTT. */
    ct_prov_softap_ssid(buf, buflen);
}

static bool auth_is_secure(wifi_auth_mode_t mode)
{
    return mode != WIFI_AUTH_OPEN
#if defined(WIFI_AUTH_OWE)
           && mode != WIFI_AUTH_OWE
#endif
        ;
}

int wifi_scan(wifi_scan_ap_t *out, int max, char *errBuf, int errLen)
{
    if (errBuf && errLen > 0) {
        errBuf[0] = '\0';
    }
    if (!out || max <= 0) {
        if (errBuf && errLen > 0) {
            strlcpy(errBuf, "bad args", errLen);
        }
        return -1;
    }
    if (max > WIFI_SCAN_MAX) {
        max = WIFI_SCAN_MAX;
    }

    /* Pause auto-reconnect while we own the radio for a scan. */
    portENTER_CRITICAL(&s_wifiOpMux);
    if (s_scanInFlight || wifi_connect_busy()) {
        portEXIT_CRITICAL(&s_wifiOpMux);
        if (errBuf && errLen > 0) {
            strlcpy(errBuf, "wifi busy", errLen);
        }
        return -1;
    }
    s_scanInFlight = true;
    portEXIT_CRITICAL(&s_wifiOpMux);
    if (s_reconnectTimer) {
        esp_timer_stop(s_reconnectTimer);
    }
    if (wifi_driver_ensure() != ESP_OK) {
        portENTER_CRITICAL(&s_wifiOpMux);
        s_scanInFlight = false;
        portEXIT_CRITICAL(&s_wifiOpMux);
        ESP_LOGE(TAG, "scan: wifi_init failed (heap %u int %u largest_int %u)",
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        if (errBuf && errLen > 0) {
            strlcpy(errBuf, "wifi_init failed", errLen);
        }
        if (s_staStarted && !wifi_sta_is_connected()) {
            reconnect_arm();
        }
        return -1;
    }

    wifi_mode_t want = s_softapUp ? WIFI_MODE_APSTA : WIFI_MODE_STA;
    esp_err_t err = esp_wifi_set_mode(want);
    if (err != ESP_OK) {
        portENTER_CRITICAL(&s_wifiOpMux);
        s_scanInFlight = false;
        portEXIT_CRITICAL(&s_wifiOpMux);
        if (errBuf && errLen > 0) {
            snprintf(errBuf, errLen, "set_mode: %s", esp_err_to_name(err));
        }
        if (s_staStarted && !wifi_sta_is_connected()) {
            reconnect_arm();
        }
        return -1;
    }
    if (!s_wifiStarted) {
        err = esp_wifi_start();
        if (err != ESP_OK) {
            portENTER_CRITICAL(&s_wifiOpMux);
            s_scanInFlight = false;
            portEXIT_CRITICAL(&s_wifiOpMux);
            if (errBuf && errLen > 0) {
                snprintf(errBuf, errLen, "wifi_start: %s", esp_err_to_name(err));
            }
            if (s_staStarted && !wifi_sta_is_connected()) {
                reconnect_arm();
            }
            return -1;
        }
        wifi_started_note();
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    wifi_scan_config_t sc = { 0 };
    sc.ssid = NULL;
    sc.bssid = NULL;
    sc.channel = 0;
    sc.show_hidden = false;
    sc.scan_type = WIFI_SCAN_TYPE_ACTIVE;
#if CONFIG_BT_NIMBLE_ENABLED
    const bool ble_win = s_bleProvUp || ct_prov_ble_is_up();
#else
    const bool ble_win = false;
#endif
    if (!ble_win) {
        sc.scan_time.active.min = 100;
        sc.scan_time.active.max = 300;
    } else {
        if (!ct_prov_ble_is_up()) {
            portENTER_CRITICAL(&s_wifiOpMux);
            s_scanInFlight = false;
            portEXIT_CRITICAL(&s_wifiOpMux);
            if (errBuf && errLen > 0) {
                strlcpy(errBuf, "scan aborted", errLen);
            }
            return -1;
        }
        /* Leave sc.scan_time.active at 0/0 (driver default) — ESP-IDF warns
         * when custom active scan times are set while Bluetooth is enabled. */
    }

#if CONFIG_BT_NIMBLE_ENABLED
    if (ble_win) {
        /* Balance BT/Wi-Fi so channels 6–13 are not starved during Rescan. */
        (void)esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
        wifi_ble_prov_touch();
    }
#endif

    xEventGroupClearBits(s_wifiEvent, WIFI_SCAN_DONE_BIT | (ble_win ? WIFI_STA_ABORT_BIT : 0));
#if CONFIG_BT_NIMBLE_ENABLED
    if (ble_win && !ct_prov_ble_is_up()) {
        portENTER_CRITICAL(&s_wifiOpMux);
        s_scanInFlight = false;
        portEXIT_CRITICAL(&s_wifiOpMux);
        (void)esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
        if (errBuf && errLen > 0) {
            strlcpy(errBuf, "scan aborted", errLen);
        }
        return -1;
    }
#endif
    err = esp_wifi_scan_start(&sc, false); /* async */
    if (err != ESP_OK) {
        portENTER_CRITICAL(&s_wifiOpMux);
        s_scanInFlight = false;
        portEXIT_CRITICAL(&s_wifiOpMux);
        if (errBuf && errLen > 0) {
            snprintf(errBuf, errLen, "scan: %s", esp_err_to_name(err));
        }
#if CONFIG_BT_NIMBLE_ENABLED
        if (ble_win) {
            (void)esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
            ct_prov_ble_rf_restore();
        } else
#endif
        if (s_staStarted && !wifi_sta_is_connected()) {
            reconnect_arm();
        }
        return -1;
    }

    {
        /* Slice the wait so idle timer / GATT keep alive during Rescan. */
        const int wait_ms = ble_win ? 5000 : 12000;
        const int slice_ms = ble_win ? 200 : wait_ms;
        const EventBits_t wait_bits = WIFI_SCAN_DONE_BIT | (ble_win ? WIFI_STA_ABORT_BIT : 0);
        int waited = 0;
        EventBits_t sb = 0;
        while (waited < wait_ms) {
            sb = xEventGroupWaitBits(s_wifiEvent, wait_bits, pdTRUE, pdFALSE,
                                     pdMS_TO_TICKS(slice_ms));
            if (sb & (WIFI_SCAN_DONE_BIT | (ble_win ? WIFI_STA_ABORT_BIT : 0))) {
                break;
            }
            waited += slice_ms;
#if CONFIG_BT_NIMBLE_ENABLED
            if (ble_win) {
                wifi_ble_prov_touch();
                if (!ct_prov_ble_is_up()) {
                    sb |= WIFI_STA_ABORT_BIT;
                    break;
                }
            }
#endif
        }
#if CONFIG_BT_NIMBLE_ENABLED
        if ((sb & WIFI_STA_ABORT_BIT) || (ble_win && !ct_prov_ble_is_up())) {
            ESP_LOGW(TAG, "scan aborted (BLE closing)");
            esp_wifi_scan_stop();
            (void)esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
            portENTER_CRITICAL(&s_wifiOpMux);
            s_scanInFlight = false;
            portEXIT_CRITICAL(&s_wifiOpMux);
            if (errBuf && errLen > 0) {
                strlcpy(errBuf, "scan aborted", errLen);
            }
            return -1;
        }
#endif
        if (!(sb & WIFI_SCAN_DONE_BIT)) {
            ESP_LOGW(TAG, "scan wait timeout (%d ms) — stop", wait_ms);
            esp_wifi_scan_stop();
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
#if CONFIG_BT_NIMBLE_ENABLED
    if (ble_win) {
        wifi_ble_prov_touch();
        (void)esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
        /* Scan often drops the phone link; restart adv so NeoLink can rebind. */
        ct_prov_ble_rf_restore();
        if (!ct_prov_ble_is_up()) {
            portENTER_CRITICAL(&s_wifiOpMux);
            s_scanInFlight = false;
            portEXIT_CRITICAL(&s_wifiOpMux);
            if (errBuf && errLen > 0) {
                strlcpy(errBuf, "scan aborted", errLen);
            }
            return -1;
        }
    }
#endif

    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num == 0) {
        portENTER_CRITICAL(&s_wifiOpMux);
        s_scanInFlight = false;
        portEXIT_CRITICAL(&s_wifiOpMux);
        if (!ble_win && s_staStarted && !wifi_sta_is_connected()) {
            reconnect_arm();
        }
        return 0;
    }
    if (ap_num > 48) {
        ap_num = 48;
    }

    wifi_ap_record_t *recs = calloc(ap_num, sizeof(*recs));
    if (!recs) {
        esp_wifi_clear_ap_list();
        portENTER_CRITICAL(&s_wifiOpMux);
        s_scanInFlight = false;
        portEXIT_CRITICAL(&s_wifiOpMux);
        if (errBuf && errLen > 0) {
            strlcpy(errBuf, "oom", errLen);
        }
        if (!ble_win && s_staStarted && !wifi_sta_is_connected()) {
            reconnect_arm();
        }
        return -1;
    }
    err = esp_wifi_scan_get_ap_records(&ap_num, recs);
    if (err != ESP_OK) {
        free(recs);
        portENTER_CRITICAL(&s_wifiOpMux);
        s_scanInFlight = false;
        portEXIT_CRITICAL(&s_wifiOpMux);
        if (errBuf && errLen > 0) {
            snprintf(errBuf, errLen, "records: %s", esp_err_to_name(err));
        }
        if (!ble_win && s_staStarted && !wifi_sta_is_connected()) {
            reconnect_arm();
        }
        return -1;
    }

    int n = 0;
    for (uint16_t i = 0; i < ap_num; i++) {
        if (recs[i].ssid[0] == '\0') {
            continue;
        }
        int found = -1;
        for (int j = 0; j < n; j++) {
            if (strncmp(out[j].ssid, (const char *)recs[i].ssid, sizeof(out[j].ssid)) == 0) {
                found = j;
                break;
            }
        }
        if (found >= 0) {
            if (recs[i].rssi > out[found].rssi) {
                out[found].rssi = recs[i].rssi;
                out[found].authmode = (uint8_t)recs[i].authmode;
                out[found].secure = auth_is_secure(recs[i].authmode);
            }
            continue;
        }
        if (n >= max) {
            /* Prefer stronger APs when truncated: replace weakest if stronger. */
            int weakest = 0;
            for (int j = 1; j < n; j++) {
                if (out[j].rssi < out[weakest].rssi) {
                    weakest = j;
                }
            }
            if (recs[i].rssi <= out[weakest].rssi) {
                continue;
            }
            found = weakest;
        } else {
            found = n++;
        }
        memset(&out[found], 0, sizeof(out[found]));
        strlcpy(out[found].ssid, (const char *)recs[i].ssid, sizeof(out[found].ssid));
        out[found].rssi = recs[i].rssi;
        out[found].authmode = (uint8_t)recs[i].authmode;
        out[found].secure = auth_is_secure(recs[i].authmode);
    }
    free(recs);

    /* Sort strongest first. */
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            if (out[j].rssi > out[i].rssi) {
                wifi_scan_ap_t tmp = out[i];
                out[i] = out[j];
                out[j] = tmp;
            }
        }
    }

    portENTER_CRITICAL(&s_wifiOpMux);
    s_scanInFlight = false;
    portEXIT_CRITICAL(&s_wifiOpMux);
    /* Never arm STA reconnect during BLE prov — it steals RF from GATT/adv. */
    if (!ble_win && s_staStarted && !wifi_sta_is_connected()) {
        reconnect_arm();
    }
#if CONFIG_BT_NIMBLE_ENABLED
    else {
        wifi_ble_prov_touch();
        ct_prov_ble_rf_restore();
    }
#endif
    ESP_LOGI(TAG, "scan found %d unique AP(s)%s", n, ble_win ? " (ble-win)" : "");
    return n;
}

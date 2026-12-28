/**
 * @file main.c
 * @brief CamThink EK410 E-Ink Display firmware
 *
 * Boot flow:
 *   config_open -> panel init -> last frame (or CamThink logo if empty)
 *   -> NVS has Wi-Fi ? STA connect (SoftAP off) : SoftAP off
 *   -> SoftAP via MAIN hold 2.5s (blue); BLE CT-Prov via PAGE hold 2.5s (cyan);
 *      SoftAP XOR BLE in one image (never both up)
 *   -> MAIN+PAGE release ~2.5s → power-off (MAIN wake only); hold 6s → factory
 *   -> Deep sleep wake: short MAIN/PAGE/timer → reconnect only;
 *      sustained PAGE hold >=2.5s → direct BLE CT-Prov (skip Wi-Fi/wakeUrl);
 *      sustained MAIN hold >=2.5s → direct SoftAP (skip Wi-Fi/wakeUrl)
 *   -> http_server_start; mqtt on got-ip; sleep cycle arms after online
 *
 * Hardware RESET / power-on: exit SoftAP/BLE provisioning, restore last frame.
 *
 * Hold CHIP BOOT (IO9) during reset = factory reset (uid preserved).
 */
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "driver/gpio.h"
#include "cJSON.h"

#include "config.h"
#include "wifi.h"
#include "mqtt.h"
#include "http.h"
#include "ota.h"
#include "sleep.h"
#include "led.h"
#include "button.h"
#include "button_gesture.h"
#include "app_epd.h"
#include "evtlog.h"
#include "factory_cli.h"
#include "battery.h"
#include "last_frame.h"
#include "pindefine.h"

#define TAG "-->MAIN"

static bool boot_button_held(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BTN_BOOT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);
    vTaskDelay(pdMS_TO_TICKS(50));
    return gpio_get_level(BTN_BOOT_GPIO) == 0;
}

typedef enum {
    BOOT_WAKE_HOLD_NONE = 0,
    BOOT_WAKE_HOLD_BLE,
    BOOT_WAKE_HOLD_SOFTAP,
} boot_wake_hold_t;

static boot_wake_hold_t boot_check_wake_hold(void)
{
    if (esp_reset_reason() != ESP_RST_DEEPSLEEP) {
        return BOOT_WAKE_HOLD_NONE;
    }
    sleep_wake_src_t w = sleep_get_wake_src();
    if (w != SLEEP_WAKE_PAGE && w != SLEEP_WAKE_MAIN) {
        return BOOT_WAKE_HOLD_NONE;
    }

    const int target_gpio = (w == SLEEP_WAKE_PAGE) ? BTN_PAGE_GPIO : BTN_MAIN_GPIO;
    const int other_gpio = (w == SLEEP_WAKE_PAGE) ? BTN_MAIN_GPIO : BTN_PAGE_GPIO;
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << BTN_MAIN_GPIO) | (1ULL << BTN_PAGE_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    vTaskDelay(pdMS_TO_TICKS(20));

    ESP_LOGI(TAG, "wake hold check: src=%d boot_ms=%u target=%d other=%d",
             (int)w, (unsigned)esp_log_timestamp(),
             gpio_get_level(target_gpio) == 0 ? 1 : 0,
             gpio_get_level(other_gpio) == 0 ? 1 : 0);

    const int poll_ms = 20;
    const int max_wait_ms = 3000;
    const int both_guard_ms = 400;
    const int min_hold_ms = 120;
    const int release_debounce_ms = 60;
    int held_ms = 0;
    int up_ms = 0;
    int other_ms = 0;

    for (int elapsed_ms = 0; elapsed_ms < max_wait_ms; elapsed_ms += poll_ms) {
        bool target_down = gpio_get_level(target_gpio) == 0;
        bool other_down = gpio_get_level(other_gpio) == 0;
        if (!target_down) {
            up_ms += poll_ms;
            if (up_ms >= release_debounce_ms) {
                ESP_LOGI(TAG, "wake hold released early: src=%d held_ms=%d boot_ms=%u",
                         (int)w, held_ms, (unsigned)esp_log_timestamp());
                return BOOT_WAKE_HOLD_NONE;
            }
        } else {
            up_ms = 0;
            held_ms += poll_ms;
        }
        if (other_down) {
            other_ms += poll_ms;
            if (other_ms >= both_guard_ms) {
                ESP_LOGI(TAG, "wake hold aborted (both keys)");
                return BOOT_WAKE_HOLD_NONE;
            }
        } else {
            other_ms = 0;
        }
        /* Use esp_log_timestamp() (wall ms since ROM boot), not esp_timer
         * (which lags by ~1.06s due to bootloader + PSRAM test). */
        if (target_down && held_ms >= min_hold_ms &&
            esp_log_timestamp() >= BTN_HOLD_SHUTDOWN_MS) {
            ESP_LOGI(TAG, "wake hold matched: src=%d held_ms=%d boot_ms=%u",
                     (int)w, held_ms, (unsigned)esp_log_timestamp());
            return (w == SLEEP_WAKE_PAGE) ? BOOT_WAKE_HOLD_BLE : BOOT_WAKE_HOLD_SOFTAP;
        }
        vTaskDelay(pdMS_TO_TICKS(poll_ms));
    }
    return BOOT_WAKE_HOLD_NONE;
}

static esp_timer_handle_t s_bootProvTimer;
static boot_wake_hold_t s_bootProvKind;

static void boot_direct_prov_cb(void *arg)
{
    (void)arg;
    /* Runs after app_main() returns and FreeRTOS frees main_task's 8 KB
     * internal stack, so NimBLE + BLE-warm Wi-Fi + ct_ble worker fit. */
    boot_wake_hold_t kind = s_bootProvKind;
    s_bootProvKind = BOOT_WAKE_HOLD_NONE;
    if (kind == BOOT_WAKE_HOLD_BLE) {
        wifi_ble_prov_open_bg();
    } else if (kind == BOOT_WAKE_HOLD_SOFTAP) {
        wifi_softap_open_bg();
    }
}

static bool boot_schedule_direct_prov(boot_wake_hold_t kind)
{
    s_bootProvKind = kind;
    if (!s_bootProvTimer) {
        const esp_timer_create_args_t args = {
            .callback = boot_direct_prov_cb,
            .name = "boot_prov",
        };
        if (esp_timer_create(&args, &s_bootProvTimer) != ESP_OK) {
            return false;
        }
    }
    esp_timer_stop(s_bootProvTimer);
    return esp_timer_start_once(s_bootProvTimer, 250000ULL) == ESP_OK;
}

static void boot_clear_sleep_wake_intent(bool direct_prov)
{
    /* Consume deep-sleep wake intent so later boot paths do not treat it as
     * pending provisioning. Only log reconnect-only when direct hold did not fire. */
    sleep_wake_src_t w = sleep_consume_wake_src();
    if (!direct_prov &&
        (w == SLEEP_WAKE_MAIN || w == SLEEP_WAKE_PAGE || w == SLEEP_WAKE_TIMER)) {
        ESP_LOGI(TAG, "deep-sleep wake src=%d — reconnect only (no auto SoftAP/BLE)",
                 (int)w);
    }
}

/**
 * cJSON nodes are ~64 bytes and, with CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=1024,
 * every one of them (and every short key string) comes from internal RAM. A
 * getDevInfo reply is ~60 nodes (~5 KB): with the internal heap this unit has
 * beside Wi-Fi, httpd and MQTT, a reply that carried diagnostics used to take
 * the free internal RAM down to single-digit bytes. Prefer PSRAM for
 * everything cJSON allocates; the call falls back to internal RAM when PSRAM
 * is exhausted.
 */
static void *json_alloc(size_t n)
{
    /* PSRAM first; internal RAM only once PSRAM is exhausted. */
    return n ? heap_caps_malloc_prefer(n, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                       MALLOC_CAP_8BIT)
             : NULL;
}

static void json_mem_init(void)
{
    /* Before the first cJSON user. IDF's cJSON has no realloc hook: with
     * custom hooks it grows its print buffers through allocate + memcpy. */
    cJSON_Hooks hooks = { .malloc_fn = json_alloc, .free_fn = free };
    cJSON_InitHooks(&hooks);
}

void app_main(void)
{
    json_mem_init();
    config_open();
    led_open();
    battery_open();
    sleep_capture_wake_cause();

    /* Drop stale provisioning flags (HW reset / leftover NVS).
     * Keep deep-sleep button wake intent (RAM only, not NVS). */
    ESP_LOGI(TAG, "reset reason %d", (int)esp_reset_reason());
    if (esp_reset_reason() != ESP_RST_SW) {
        cfg_softap_pending_set(false);
        cfg_ble_prov_boot_set(false);
        cfg_ble_idle_sec_set(0);
    }
    cfg_ble_idle_sec_set(0);

    boot_wake_hold_t wake_hold = BOOT_WAKE_HOLD_NONE;
    if (sleep_get_wake_src() != SLEEP_WAKE_NONE) {
        led_set(LEDC_JOIN_R, LED_BLINK);
        wake_hold = boot_check_wake_hold();
        if (wake_hold == BOOT_WAKE_HOLD_BLE) {
            led_set(LEDC_BLE_R, LED_BLINK);
        } else if (wake_hold == BOOT_WAKE_HOLD_SOFTAP) {
            led_set(LEDC_NET_R, LED_BLINK);
        }
    } else {
        led_set(0, 0, 0, LED_OFF);
    }

    last_frame_init();
    evtlog_init();
    factory_cli_start();
    evtlog_event("BOOT", "reset=%d wake=%d hold=%d", (int)esp_reset_reason(),
                 (int)sleep_get_wake_src(), (int)wake_hold);

    if (boot_button_held()) {
        ESP_LOGW(TAG, "BOOT held, factory reset");
        evtlog_event("BOOT", "factory via BOOT pin");
        cfg_factory_reset();
        cfg_ble_prov_boot_set(false);
        cfg_softap_pending_set(false);
        cfg_ble_idle_sec_set(0);
        /* Match button/HTTP factory paths — wipe RAM tasks/MQTT too. */
        esp_restart();
    }

    if (app_epd_init() != 0) {
        ESP_LOGE(TAG, "panel init failed; continuing headless");
    } else if (esp_reset_reason() == ESP_RST_DEEPSLEEP &&
               app_epd_boot_keep_bistable()) {
        ESP_LOGI(TAG, "deep-sleep wake — kept bistable panel image (skip boot repaint)");
    } else {
        /* Must paint before Wi-Fi: SPI DMA fails once NimBLE+Wi-Fi hold RAM
         * (dirty / incomplete lastfrm restore). */
        (void)app_epd_boot_paint_sync();
    }

    wifi_open();
    if (wake_hold != BOOT_WAKE_HOLD_NONE) {
        button_ignore_until_release();
    }
    /* Prov worker first while largest_int is still high. */
    button_open();
    /* mqtt_cmd stack before wifi_start — keep small (see mqtt_open). */
    mqtt_open();

    bool online = false;
    bool hasWifi = config_has_wifi();
    bool direct_prov = false;
    if (wake_hold == BOOT_WAKE_HOLD_BLE) {
        ESP_LOGW(TAG, "deep-sleep PAGE hold >=2.5s — entering BLE CT-Prov directly");
        evtlog_event("BOOT", "wake PAGE hold -> BLE");
        led_set(LEDC_BLE_R, LED_BLINK);
        if (boot_schedule_direct_prov(wake_hold)) {
            direct_prov = true;
            sleep_arm_hibernate_button_resleep();
        } else {
            ESP_LOGE(TAG, "direct wake BLE schedule failed — falling back to normal boot");
            led_pulse(LEDC_ERR_R, 800);
        }
    } else if (wake_hold == BOOT_WAKE_HOLD_SOFTAP) {
        ESP_LOGW(TAG, "deep-sleep MAIN hold >=2.5s — entering SoftAP directly");
        evtlog_event("BOOT", "wake MAIN hold -> SoftAP");
        led_set(LEDC_NET_R, LED_BLINK);
        if (boot_schedule_direct_prov(wake_hold)) {
            direct_prov = true;
            sleep_arm_hibernate_button_resleep();
        } else {
            ESP_LOGE(TAG, "direct wake SoftAP schedule failed — falling back to normal boot");
            led_pulse(LEDC_ERR_R, 800);
        }
    }

    if (!direct_prov) {
        if (hasWifi) {
            led_set(LEDC_JOIN_R, LED_BLINK);
            /* Start STA before httpd so esp_wifi_start can create PHY locks.
             * GOT_IP brings httpd then mqtt; we reinforce the same order here. */
            online = wifi_sta_start();
        }
        /* After a failed STA join, Wi-Fi already holds most internal RAM —
         * forcing httpd here yields ESP_ERR_HTTPD_TASK and leaves largest_int
         * too small for the later GOT_IP mqtt start (phy NO_MEM abort). Defer
         * to GOT_IP / httpd watchdog when STA is still joining. */
        if (!wifi_httpd_wanted()) {
            ESP_LOGI(TAG, "LAN HTTP disabled — skip boot httpd");
        } else if (online || !hasWifi) {
            http_server_start();
            if (!http_server_is_up()) {
                vTaskDelay(pdMS_TO_TICKS(300));
                http_server_start();
            }
        } else {
            ESP_LOGW(TAG, "STA not online yet — httpd deferred to GOT_IP/watchdog");
        }
        if (online) {
            mqtt_start();
        }

        wifi_led_refresh();

        /* Peek wake src first so cycle arm can skip MAIN/PAGE provisioning wakes. */
        if (online) {
            sleep_on_sta_online();
            if (!app_epd_panel_ok()) {
                ESP_LOGW(TAG, "panel probe unhealthy — LED stays green while STA up");
            }
        } else if (hasWifi) {
            ESP_LOGI(TAG, "Wi-Fi saved but not yet online — reconnect armed");
            /* CYCLE: bound this boot even if the AP never answers (router down,
             * wrong password) — GOT_IP later runs the normal wake path. */
            sleep_arm_offline_fallback();
            /* Hibernate button wake with no IP yet: still return to sleep. */
            sleep_arm_hibernate_button_resleep();
        } else {
            ESP_LOGI(TAG, "hold MAIN 2.5s=SoftAP, PAGE 2.5s=BLE (IO%d/IO%d); "
                     "MAIN+PAGE release 2.5s=power-off, 6s=factory; "
                     "deep-sleep wake reconnects only",
                     BTN_MAIN_GPIO, BTN_PAGE_GPIO);
            sleep_arm_offline_fallback();
            sleep_arm_hibernate_button_resleep();
        }
    }

    boot_clear_sleep_wake_intent(direct_prov);

    /* Rollback gate: the pending-verify image is confirmed once the panel
     * probe passed and the unit is reachable (web up or STA online). GOT_IP /
     * httpd watchdog repeat the check if it is deferred here. */
    const bool web_up = direct_prov ? false : http_server_is_up();
    ota_selfcheck(web_up);
    if (!web_up && !online) {
        ESP_LOGW(TAG, "deferring OTA confirm — no httpd/STA yet");
    }

    {
        int mv = battery_read_mv();
        if (mv >= 0) {
            ESP_LOGI(TAG, "battery %d mV (~%d%%)", mv, battery_soc_from_mv(mv));
        } else {
            ESP_LOGW(TAG, "battery sense unavailable");
        }
    }
    evtlog_event("BOOT", "running wifi=%d online=%d panel=%d",
                 hasWifi ? 1 : 0, online ? 1 : 0, app_epd_panel_ok() ? 1 : 0);
    ESP_LOGI(TAG, "running");
}

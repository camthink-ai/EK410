/**
 * @file ota.c
 * @brief HTTPS OTA + local upload into ota_0/ota_1 with anti-rollback.
 *
 * partitions.csv ships ota_0/ota_1 + otadata; sdkconfig enables
 * BOOTLOADER_APP_ROLLBACK. A freshly flashed image boots as "pending valid";
 * ota_confirm_running() is called once the system self-check passes (panel
 * OK and device reachable). If it never runs, the bootloader reverts to the
 * previous slot on next reset — a failed update can never brick the device.
 *
 * SoftAP and BLE CT-Prov share one firmware image (in-process XOR).
 */
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_ota_ops.h"
#include "esp_app_format.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"

#include "ota.h"
#include "wifi.h"
#include "app_epd.h"
#include "led.h"
#include "mqtt.h"
#include "sleep.h"
#include "url_guard.h"

#define TAG "-->OTA"
#define OTA_IMAGE_MAGIC 0xE9
/* Must match CMake project() name — refuse images built for other products. */
#define OTA_EXPECTED_PROJECT "ek410"
#define OTA_MAX_REDIRECTS 5
#define OTA_HTTP_TIMEOUT_MS 15000
#define OTA_READ_CHUNK 4096

static SemaphoreHandle_t s_otaMu;
static esp_ota_handle_t s_otaHandle;
static const esp_partition_t *s_otaPart;
static size_t s_otaWritten;
static bool s_otaActive;
static bool s_otaSawMagic;
/* URL OTA downloads for minutes while holding s_otaMu: tracked separately so
 * mqtt.c and the upload handler can ask "is flash being written" lock-free. */
static volatile bool s_urlOtaRunning;
static volatile bool s_otaRebooting;
static volatile ota_state_t s_otaState;
static char s_otaErr[64];

static void ota_mu_ensure(void);

static void ota_set_fail(const char *err)
{
    strlcpy(s_otaErr, (err && err[0]) ? err : "failed", sizeof(s_otaErr));
    s_otaState = OTA_STATE_FAILED;
}

static void ota_set_running(void)
{
    s_otaErr[0] = '\0';
    s_otaState = OTA_STATE_RUNNING;
}

bool ota_busy(void)
{
    return s_otaActive || s_urlOtaRunning || s_otaRebooting;
}

bool ota_url_claim(void)
{
    ota_mu_ensure();
    if (!s_otaMu || xSemaphoreTake(s_otaMu, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    if (s_otaActive || s_urlOtaRunning) {
        xSemaphoreGive(s_otaMu);
        return false;
    }
    s_urlOtaRunning = true;
    ota_set_running();
    xSemaphoreGive(s_otaMu);
    return true;
}

void ota_url_release(const char *err)
{
    ota_mu_ensure();
    if (s_otaMu) {
        (void)xSemaphoreTake(s_otaMu, portMAX_DELAY);
    }
    s_urlOtaRunning = false;
    if (err && err[0]) {
        ota_set_fail(err);
    } else {
        s_otaState = OTA_STATE_IDLE;
    }
    if (s_otaMu) {
        xSemaphoreGive(s_otaMu);
    }
}

void ota_restore_runtime(void)
{
    wifi_led_refresh();
    mqtt_restore_after_temp_stop();
    sleep_kick();
}

void ota_url_run(const char *url)
{
    char err[48] = "";
    if (!url || !url[0]) {
        ota_url_release("no url");
        ota_restore_runtime();
        return;
    }
    ESP_LOGW(TAG, "OTA start: %s", url);
    led_set(LEDC_OTA_R, LED_BLINK_FAST); /* purple: upgrading */
    int rc = ota_start(url, err, sizeof(err));
    if (rc == 0) {
        (void)app_epd_wait_idle(3000);
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    }
    ESP_LOGE(TAG, "OTA failed: %s", err);
    led_pulse(LEDC_ERR_R, 2000);
    /* Publish the failure before MQTT comes back: the web UI polls otaState. */
    ota_url_release(err[0] ? err : "download failed");
    ota_restore_runtime();
}

ota_state_t ota_state(void)
{
    return s_otaState;
}

const char *ota_state_str(void)
{
    return (s_otaState == OTA_STATE_RUNNING) ? "running"
           : (s_otaState == OTA_STATE_FAILED) ? "failed"
                                              : "idle";
}

const char *ota_last_error(void)
{
    return s_otaErr;
}

void ota_clear_error(void)
{
    if (s_otaState == OTA_STATE_FAILED) {
        s_otaState = OTA_STATE_IDLE;
        s_otaErr[0] = '\0';
    }
}

static void ota_mu_ensure(void)
{
    if (!s_otaMu) {
        s_otaMu = xSemaphoreCreateMutex();
    }
}

/**
 * Open URL and follow redirects with url_guard on every hop (same policy as
 * display_url). esp_https_ota has no per-hop hook — do the follow ourselves.
 */
static esp_err_t ota_http_open_follow(esp_http_client_handle_t client, int *status,
                                      long *clen)
{
    int st = 0;
    long len = -1;
    for (int hop = 0;; hop++) {
        char cur[512];
        char why[40];
        if (esp_http_client_get_url(client, cur, sizeof(cur)) != ESP_OK) {
            cur[0] = '\0';
        }
        if (!url_guard_allow(cur[0] ? cur : NULL, why, sizeof(why))) {
            ESP_LOGE(TAG, "URL OTA blocked at hop %d: %s", hop, why);
            return ESP_ERR_INVALID_ARG;
        }
        if (strncasecmp(cur, "https://", 8) != 0) {
            ESP_LOGE(TAG, "URL OTA requires https at hop %d", hop);
            return ESP_ERR_INVALID_ARG;
        }
        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            return err;
        }
        len = esp_http_client_fetch_headers(client);
        st = esp_http_client_get_status_code(client);
        const bool redirect =
            st == 301 || st == 302 || st == 303 || st == 307 || st == 308;
        if (!redirect || hop == OTA_MAX_REDIRECTS ||
            esp_http_client_set_redirection(client) != ESP_OK) {
            break;
        }
        esp_http_client_close(client);
    }
    *status = st;
    *clen = len;
    return ESP_OK;
}

int ota_start(const char *url, char *errBuf, int errLen)
{
    if (errBuf && errLen > 0) {
        errBuf[0] = '\0';
    }
    if (!url || strncasecmp(url, "https://", 8) != 0) {
        if (errBuf) {
            snprintf(errBuf, errLen, "url must be https://");
        }
        return -1;
    }
    {
        char why[40];
        if (!url_guard_allow(url, why, sizeof(why))) {
            ESP_LOGE(TAG, "URL OTA blocked: %s", why);
            if (errBuf) {
                snprintf(errBuf, errLen, "%s", why);
            }
            return -1;
        }
    }
    ota_mu_ensure();
    if (!s_otaMu || xSemaphoreTake(s_otaMu, pdMS_TO_TICKS(100)) != pdTRUE) {
        if (errBuf) {
            snprintf(errBuf, errLen, "ota busy");
        }
        return -1;
    }
    if (s_otaActive) {
        xSemaphoreGive(s_otaMu);
        if (errBuf) {
            snprintf(errBuf, errLen, "upload in progress");
        }
        return -1;
    }

    const esp_partition_t *update = esp_ota_get_next_update_partition(NULL);
    if (!update) {
        xSemaphoreGive(s_otaMu);
        if (errBuf) {
            snprintf(errBuf, errLen, "no OTA partition");
        }
        return -1;
    }

    esp_http_client_config_t httpCfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = OTA_HTTP_TIMEOUT_MS,
        .max_redirection_count = OTA_MAX_REDIRECTS,
    };

    /* A 2 MB image in modem sleep stalled on every lost segment. */
    wifi_throughput_boost(true);
    esp_http_client_handle_t client = esp_http_client_init(&httpCfg);
    if (!client) {
        wifi_throughput_boost(false);
        xSemaphoreGive(s_otaMu);
        if (errBuf) {
            snprintf(errBuf, errLen, "http init fail");
        }
        return -1;
    }

    int status = 0;
    long clen = -1;
    esp_err_t err = ota_http_open_follow(client, &status, &clen);
    if (err == ESP_ERR_INVALID_ARG) {
        esp_http_client_cleanup(client);
        wifi_throughput_boost(false);
        xSemaphoreGive(s_otaMu);
        if (errBuf) {
            snprintf(errBuf, errLen, "url host blocked");
        }
        return -1;
    }
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        wifi_throughput_boost(false);
        xSemaphoreGive(s_otaMu);
        ESP_LOGE(TAG, "URL OTA open: %s", esp_err_to_name(err));
        if (errBuf) {
            snprintf(errBuf, errLen, "%s", esp_err_to_name(err));
        }
        return -1;
    }
    if (status < 200 || status >= 300) {
        esp_http_client_cleanup(client);
        wifi_throughput_boost(false);
        xSemaphoreGive(s_otaMu);
        if (errBuf) {
            snprintf(errBuf, errLen, "HTTP %d", status);
        }
        return -1;
    }
    if (clen > 0 && (size_t)clen > update->size) {
        esp_http_client_cleanup(client);
        wifi_throughput_boost(false);
        xSemaphoreGive(s_otaMu);
        if (errBuf) {
            snprintf(errBuf, errLen, "image larger than OTA slot");
        }
        return -1;
    }

    size_t begin_size = (clen > 0) ? (size_t)clen : OTA_SIZE_UNKNOWN;
    err = esp_ota_begin(update, begin_size, &s_otaHandle);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        wifi_throughput_boost(false);
        xSemaphoreGive(s_otaMu);
        ESP_LOGE(TAG, "URL OTA esp_ota_begin: %s", esp_err_to_name(err));
        if (errBuf) {
            snprintf(errBuf, errLen, "%s", esp_err_to_name(err));
        }
        return -1;
    }
    s_otaPart = update;
    s_otaWritten = 0;
    s_otaSawMagic = false;
    s_otaActive = true;
    s_urlOtaRunning = false;
    ota_set_running();

    uint8_t *chunk = heap_caps_malloc(OTA_READ_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!chunk) {
        chunk = malloc(OTA_READ_CHUNK);
    }
    if (!chunk) {
        esp_ota_abort(s_otaHandle);
        s_otaActive = false;
        s_otaHandle = 0;
        s_otaPart = NULL;
        esp_http_client_cleanup(client);
        wifi_throughput_boost(false);
        xSemaphoreGive(s_otaMu);
        if (errBuf) {
            snprintf(errBuf, errLen, "OOM");
        }
        return -1;
    }

    while (1) {
        int n = esp_http_client_read(client, (char *)chunk, OTA_READ_CHUNK);
        if (n < 0) {
            err = ESP_FAIL;
            break;
        }
        if (n == 0) {
            err = ESP_OK;
            break;
        }
        if (!s_otaSawMagic) {
            if (chunk[0] != OTA_IMAGE_MAGIC) {
                ESP_LOGE(TAG, "URL OTA bad magic 0x%02x", chunk[0]);
                err = ESP_ERR_INVALID_ARG;
                if (errBuf) {
                    snprintf(errBuf, errLen, "bad image magic");
                }
                break;
            }
            s_otaSawMagic = true;
        }
        err = esp_ota_write(s_otaHandle, chunk, (size_t)n);
        if (err != ESP_OK) {
            break;
        }
        s_otaWritten += (size_t)n;
        if (s_otaWritten > update->size) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
    }
    free(chunk);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (err == ESP_OK && clen > 0 && s_otaWritten != (size_t)clen) {
        ESP_LOGE(TAG, "URL OTA short read: wrote %u want %ld",
                 (unsigned)s_otaWritten, clen);
        err = ESP_ERR_INVALID_SIZE;
        if (errBuf) {
            snprintf(errBuf, errLen, "short read");
        }
    }

    if (err != ESP_OK) {
        esp_ota_abort(s_otaHandle);
        s_otaActive = false;
        s_otaHandle = 0;
        s_otaPart = NULL;
        s_otaWritten = 0;
        s_otaSawMagic = false;
        wifi_throughput_boost(false);
        xSemaphoreGive(s_otaMu);
        ESP_LOGE(TAG, "URL OTA download/write fail: %s", esp_err_to_name(err));
        if (errBuf && errBuf[0] == '\0') {
            snprintf(errBuf, errLen, "%s", esp_err_to_name(err));
        }
        return -1;
    }

    err = esp_ota_end(s_otaHandle);
    if (err != ESP_OK) {
        s_otaActive = false;
        s_otaHandle = 0;
        s_otaPart = NULL;
        s_otaWritten = 0;
        s_otaSawMagic = false;
        wifi_throughput_boost(false);
        xSemaphoreGive(s_otaMu);
        ESP_LOGE(TAG, "URL OTA end: %s", esp_err_to_name(err));
        if (errBuf) {
            snprintf(errBuf, errLen, "%s", esp_err_to_name(err));
        }
        return -1;
    }

    esp_app_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    if (esp_ota_get_partition_description(update, &desc) != ESP_OK ||
        strcmp(desc.project_name, OTA_EXPECTED_PROJECT) != 0) {
        ESP_LOGE(TAG, "URL OTA project_name reject: got \"%s\" want \"%s\"",
                 desc.project_name, OTA_EXPECTED_PROJECT);
        s_otaActive = false;
        s_otaHandle = 0;
        s_otaPart = NULL;
        s_otaWritten = 0;
        s_otaSawMagic = false;
        wifi_throughput_boost(false);
        xSemaphoreGive(s_otaMu);
        if (errBuf) {
            snprintf(errBuf, errLen, "bad project_name");
        }
        return -1;
    }

    err = esp_ota_set_boot_partition(update);
    if (err == ESP_OK) {
        s_otaRebooting = true;
    }
    s_otaActive = false;
    s_otaHandle = 0;
    s_otaPart = NULL;
    s_otaWritten = 0;
    s_otaSawMagic = false;
    wifi_throughput_boost(false);
    xSemaphoreGive(s_otaMu);
    if (err == ESP_OK) {
        ESP_LOGW(TAG, "URL OTA OK, rebooting into new image");
        return 0;
    }
    ESP_LOGE(TAG, "URL OTA set_boot: %s", esp_err_to_name(err));
    if (errBuf) {
        snprintf(errBuf, errLen, "%s", esp_err_to_name(err));
    }
    return -1;
}

int ota_upload_begin(size_t image_len, char *errBuf, int errLen)
{
    if (errBuf && errLen > 0) {
        errBuf[0] = '\0';
    }
    ota_mu_ensure();
    if (!s_otaMu || xSemaphoreTake(s_otaMu, pdMS_TO_TICKS(500)) != pdTRUE) {
        if (errBuf) {
            snprintf(errBuf, errLen, "ota busy");
        }
        return -1;
    }
    if (s_otaActive) {
        xSemaphoreGive(s_otaMu);
        if (errBuf) {
            snprintf(errBuf, errLen, "upload already active");
        }
        return -1;
    }

    const esp_partition_t *update = esp_ota_get_next_update_partition(NULL);
    if (!update) {
        xSemaphoreGive(s_otaMu);
        if (errBuf) {
            snprintf(errBuf, errLen, "no OTA partition");
        }
        return -1;
    }
    if (image_len > 0 && image_len > update->size) {
        xSemaphoreGive(s_otaMu);
        if (errBuf) {
            snprintf(errBuf, errLen, "image larger than OTA slot (%u)",
                     (unsigned)update->size);
        }
        return -1;
    }

    size_t begin_size = image_len > 0 ? image_len : OTA_SIZE_UNKNOWN;
    esp_err_t err = esp_ota_begin(update, begin_size, &s_otaHandle);
    if (err != ESP_OK) {
        xSemaphoreGive(s_otaMu);
        ESP_LOGE(TAG, "esp_ota_begin: %s", esp_err_to_name(err));
        if (errBuf) {
            snprintf(errBuf, errLen, "begin %s", esp_err_to_name(err));
        }
        return -1;
    }

    s_otaPart = update;
    s_otaWritten = 0;
    s_otaSawMagic = false;
    s_otaActive = true;
    /* Handoff from ota_url_claim() used to block MQTT restart before stop. */
    s_urlOtaRunning = false;
    ota_set_running();
    ESP_LOGI(TAG, "upload begin → %s offset=0x%lx size=%u (expect %u)",
             update->label, (unsigned long)update->address,
             (unsigned)update->size, (unsigned)image_len);
    xSemaphoreGive(s_otaMu);
    return 0;
}

int ota_upload_write(const void *data, size_t len)
{
    if (!data || len == 0) {
        return -1;
    }
    ota_mu_ensure();
    if (!s_otaMu || xSemaphoreTake(s_otaMu, pdMS_TO_TICKS(5000)) != pdTRUE) {
        return -1;
    }
    if (!s_otaActive) {
        xSemaphoreGive(s_otaMu);
        return -1;
    }

    const uint8_t *p = (const uint8_t *)data;
    if (!s_otaSawMagic) {
        if (p[0] != OTA_IMAGE_MAGIC) {
            xSemaphoreGive(s_otaMu);
            ESP_LOGE(TAG, "bad image magic 0x%02x (want 0xE9)", p[0]);
            return -1;
        }
        s_otaSawMagic = true;
    }

    esp_err_t err = esp_ota_write(s_otaHandle, data, len);
    if (err != ESP_OK) {
        xSemaphoreGive(s_otaMu);
        ESP_LOGE(TAG, "esp_ota_write @%u: %s", (unsigned)s_otaWritten,
                 esp_err_to_name(err));
        return -1;
    }
    s_otaWritten += len;
    xSemaphoreGive(s_otaMu);
    return 0;
}

void ota_upload_abort(void)
{
    ota_mu_ensure();
    if (!s_otaMu) {
        return;
    }
    /* A stuck active flag would refuse every later OTA until reboot, so keep
     * trying: finish() holds the mutex for seconds while it validates. */
    if (xSemaphoreTake(s_otaMu, pdMS_TO_TICKS(10000)) != pdTRUE) {
        ESP_LOGE(TAG, "upload abort: mutex busy for 10 s — OTA stays busy until reboot");
        return;
    }
    if (s_otaActive) {
        esp_ota_abort(s_otaHandle);
        ESP_LOGW(TAG, "upload aborted after %u bytes", (unsigned)s_otaWritten);
        s_otaActive = false;
        s_otaHandle = 0;
        s_otaPart = NULL;
        s_otaWritten = 0;
        s_otaSawMagic = false;
        ota_set_fail("upload aborted");
    }
    xSemaphoreGive(s_otaMu);
}

int ota_upload_finish(char *errBuf, int errLen)
{
    if (errBuf && errLen > 0) {
        errBuf[0] = '\0';
    }
    ota_mu_ensure();
    if (!s_otaMu || xSemaphoreTake(s_otaMu, pdMS_TO_TICKS(10000)) != pdTRUE) {
        if (errBuf) {
            snprintf(errBuf, errLen, "ota busy");
        }
        return -1;
    }
    if (!s_otaActive || !s_otaPart) {
        xSemaphoreGive(s_otaMu);
        if (errBuf) {
            snprintf(errBuf, errLen, "no active upload");
        }
        return -1;
    }

    esp_err_t err = esp_ota_end(s_otaHandle);
    if (err != ESP_OK) {
        /* end() already aborts the handle on failure in IDF 5.x */
        s_otaActive = false;
        s_otaHandle = 0;
        ESP_LOGE(TAG, "esp_ota_end after %u bytes: %s",
                 (unsigned)s_otaWritten, esp_err_to_name(err));
        if (errBuf) {
            snprintf(errBuf, errLen, "validate %s", esp_err_to_name(err));
        }
        s_otaPart = NULL;
        s_otaWritten = 0;
        s_otaSawMagic = false;
        ota_set_fail(errBuf);
        xSemaphoreGive(s_otaMu);
        return -1;
    }

    /* Refuse foreign firmware before it becomes the next boot slot. */
    esp_app_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    err = esp_ota_get_partition_description(s_otaPart, &desc);
    if (err != ESP_OK || strcmp(desc.project_name, OTA_EXPECTED_PROJECT) != 0) {
        ESP_LOGE(TAG, "upload project_name reject: got \"%s\" want \"%s\" (%s)",
                 desc.project_name, OTA_EXPECTED_PROJECT, esp_err_to_name(err));
        s_otaActive = false;
        s_otaHandle = 0;
        if (errBuf) {
            snprintf(errBuf, errLen, "bad project_name");
        }
        s_otaPart = NULL;
        s_otaWritten = 0;
        s_otaSawMagic = false;
        ota_set_fail(errBuf);
        xSemaphoreGive(s_otaMu);
        return -1;
    }

    err = esp_ota_set_boot_partition(s_otaPart);
    if (err != ESP_OK) {
        s_otaActive = false;
        s_otaHandle = 0;
        ESP_LOGE(TAG, "set_boot_partition: %s", esp_err_to_name(err));
        if (errBuf) {
            snprintf(errBuf, errLen, "boot %s", esp_err_to_name(err));
        }
        s_otaPart = NULL;
        s_otaWritten = 0;
        s_otaSawMagic = false;
        ota_set_fail(errBuf);
        xSemaphoreGive(s_otaMu);
        return -1;
    }

    ESP_LOGW(TAG, "upload OK %u bytes → boot %s (pending-verify until confirm)",
             (unsigned)s_otaWritten, s_otaPart->label);
    s_otaRebooting = true;
    s_otaActive = false;
    s_otaHandle = 0;
    s_otaPart = NULL;
    s_otaWritten = 0;
    s_otaSawMagic = false;
    xSemaphoreGive(s_otaMu);
    return 0;
}

bool ota_upload_is_active(void)
{
    return s_otaActive;
}

void ota_confirm_running(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK) {
        if (state == ESP_OTA_IMG_PENDING_VERIFY) {
            esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
            ESP_LOGW(TAG, "pending-verify image confirmed (%s)",
                     err == ESP_OK ? "valid" : esp_err_to_name(err));
        }
    }
}

void ota_selfcheck(bool web_up)
{
    /* Prefer panel OK + reachable. If the panel probe flakes but the web UI
     * is reachable over an active network interface (or STA is up), confirm —
     * otherwise a headless unit without Wi-Fi/SoftAP and a dead panel rolls back. */
    const bool net_up = wifi_sta_is_connected() || wifi_softap_is_up();
    const bool reachable = (web_up && net_up) || wifi_sta_is_connected();
    if (!reachable) {
        return;
    }
    if (!app_epd_panel_ok()) {
        if (!(web_up && net_up)) {
            return;
        }
        ESP_LOGW(TAG, "panel self-check failed — confirming via web_up escape");
    }
    ota_confirm_running();
}

void ota_get_status(char *running, int runningLen, bool *pendingRollback)
{
    const esp_partition_t *part = esp_ota_get_running_partition();
    strlcpy(running, part ? part->label : "?", runningLen);
    *pendingRollback = false;
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (part && esp_ota_get_state_partition(part, &state) == ESP_OK) {
        *pendingRollback = (state == ESP_OTA_IMG_PENDING_VERIFY);
    }
}

const char *ota_running_project_name(void)
{
    const esp_app_desc_t *desc = esp_app_get_description();
    return desc ? desc->project_name : "?";
}

/**
 * @file ct_prov_ble.c
 * @brief CT-Prov/1 NimBLE peripheral for NeoLink (UUIDs 7B1E0001–4).
 */
#include "ct_prov_ble.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "nvs_flash.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "ct_prov.h"
#include "ct_prov_frag.h"
#include "wifi.h"

#define TAG "-->CTBLE"

/* 7B1E0001-9D5B-4B5B-8F6D-2A4C0B7E0100 (LE wire order) */
static const ble_uuid128_t UUID_SVC =
    BLE_UUID128_INIT(0x00, 0x01, 0x7E, 0x0B, 0x4C, 0x2A, 0x6D, 0x8F,
                     0x5B, 0x4B, 0x5B, 0x9D, 0x01, 0x00, 0x1E, 0x7B);
static const ble_uuid128_t UUID_C2D =
    BLE_UUID128_INIT(0x00, 0x01, 0x7E, 0x0B, 0x4C, 0x2A, 0x6D, 0x8F,
                     0x5B, 0x4B, 0x5B, 0x9D, 0x02, 0x00, 0x1E, 0x7B);
static const ble_uuid128_t UUID_D2C =
    BLE_UUID128_INIT(0x00, 0x01, 0x7E, 0x0B, 0x4C, 0x2A, 0x6D, 0x8F,
                     0x5B, 0x4B, 0x5B, 0x9D, 0x03, 0x00, 0x1E, 0x7B);
static const ble_uuid128_t UUID_META =
    BLE_UUID128_INIT(0x00, 0x01, 0x7E, 0x0B, 0x4C, 0x2A, 0x6D, 0x8F,
                     0x5B, 0x4B, 0x5B, 0x9D, 0x04, 0x00, 0x1E, 0x7B);

#define CT_BLE_RX_MAX     (CT_FRAG_MAX_LOGICAL + 8)
#define BLE_POST_CLOSE_SESSION_MS       200
#define BLE_POST_CLOSE_COMPLETE_MS      5000
#define BLE_POST_CLOSE_DISCONNECTED_MS  1000
#define BLE_POST_CLOSE_WIFI_DISC_MS     15000

typedef struct {
    uint16_t conn;
    ble_addr_t peer_addr;
    bool has_peer;
    uint8_t message_id;
    char *json;
    size_t json_len;
    bool ready_response; /* true = json is already a response; just indicate */
} ct_ble_job_t;

static volatile bool s_want_up;
static bool s_started;
static bool s_synced;
static uint8_t s_own_addr_type;
static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static ble_addr_t s_peer_addr;
static bool s_have_peer;
static bool s_enc_ok;
static uint16_t s_mtu = 23;
static uint16_t s_c2d_handle;
static uint16_t s_d2c_handle;
static uint16_t s_meta_handle;
static bool s_d2c_indicate;
static int s_ind_status;

static char s_name[20];
static uint8_t s_meta[20];
static uint8_t s_meta_len;

static ct_frag_assembler_t s_rx;
static QueueHandle_t s_job_q;
static SemaphoreHandle_t s_ind_done;
static volatile TaskHandle_t s_worker;   /* NULLed by the worker as it ends */
static bool s_worker_starting;
static portMUX_TYPE s_workerMux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_linkMux = portMUX_INITIALIZER_UNLOCKED;
static esp_timer_handle_t s_postCloseTimer;
static bool s_wifiSavedInSession;
static bool s_mqttSavedInSession;

static void ble_post_close_cb(void *arg)
{
    (void)arg;
    if (s_want_up) {
        ESP_LOGI(TAG, "BLE post-response close timer fired");
        wifi_ble_prov_close_bg();
    }
}

static void ble_cancel_post_close(void)
{
    if (s_postCloseTimer) {
        (void)esp_timer_stop(s_postCloseTimer);
    }
}

static void ble_arm_post_close(uint32_t delay_ms)
{
    if (!s_want_up) {
        return;
    }
    if (!s_postCloseTimer) {
        wifi_ble_prov_close_bg();
        return;
    }
    (void)esp_timer_stop(s_postCloseTimer);
    if (esp_timer_start_once(s_postCloseTimer, (uint64_t)delay_ms * 1000ULL) != ESP_OK) {
        wifi_ble_prov_close_bg();
    }
}

void ble_store_config_init(void);

static void build_identity(void)
{
    ct_prov_ble_name(s_name, sizeof(s_name));
    size_t nlen = strlen(s_name);
    if (nlen > 17) {
        nlen = 17;
        s_name[17] = '\0';
    }
    /* META: protocol_version | flags(provisionable) | name_len | name */
    s_meta[0] = 0x01;
    s_meta[1] = 0x02;
    s_meta[2] = (uint8_t)nlen;
    memcpy(s_meta + 3, s_name, nlen);
    s_meta_len = (uint8_t)(3 + nlen);
}

static int gap_event(struct ble_gap_event *event, void *arg);
/* Defined below; GATT RX may lazy-start the worker. */
esp_err_t ct_prov_ble_start_worker(void);

static void advertise(void)
{
    if (!s_want_up || !s_synced) {
        return;
    }
    portENTER_CRITICAL(&s_linkMux);
    uint16_t conn = s_conn;
    portEXIT_CRITICAL(&s_linkMux);
    if (conn != BLE_HS_CONN_HANDLE_NONE) {
        return;
    }

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);

    /* Adv: 02 01 06 | 17 21 | UUID LE | ver model mac3 flags — 27B */
    uint8_t adv[27];
    adv[0] = 0x02;
    adv[1] = 0x01;
    adv[2] = 0x06;
    adv[3] = 0x17;
    adv[4] = 0x21;
    static const uint8_t uuid_le[16] = {
        0x00, 0x01, 0x7E, 0x0B, 0x4C, 0x2A, 0x6D, 0x8F,
        0x5B, 0x4B, 0x5B, 0x9D, 0x01, 0x00, 0x1E, 0x7B};
    memcpy(adv + 5, uuid_le, 16);
    adv[21] = 0x01; /* format_version */
    adv[22] = CT_PROV_MODEL_CODE;
    adv[23] = mac[3];
    adv[24] = mac[4];
    adv[25] = mac[5];
    adv[26] = 0x02; /* provisionable */

    size_t nlen = strlen(s_name);
    uint8_t rsp[2 + 17];
    rsp[0] = (uint8_t)(1 + nlen);
    rsp[1] = 0x09;
    memcpy(rsp + 2, s_name, nlen);

    int rc = ble_gap_adv_set_data(adv, sizeof(adv));
    if (rc != 0) {
        ESP_LOGE(TAG, "adv set_data rc=%d", rc);
        return;
    }
    rc = ble_gap_adv_rsp_set_data(rsp, (int)(2 + nlen));
    if (rc != 0) {
        ESP_LOGE(TAG, "adv rsp rc=%d", rc);
        return;
    }

    struct ble_gap_adv_params ap;
    memset(&ap, 0, sizeof(ap));
    ap.conn_mode = BLE_GAP_CONN_MODE_UND;
    ap.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &ap, gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv start rc=%d", rc);
        return;
    }
    ESP_LOGI(TAG, "advertising as %s", s_name);
}

static int send_indicate(uint16_t conn, const uint8_t *data, size_t len)
{
    portENTER_CRITICAL(&s_linkMux);
    bool ready = s_want_up && s_started && s_d2c_indicate && s_enc_ok &&
                 conn != BLE_HS_CONN_HANDLE_NONE && s_conn == conn;
    portEXIT_CRITICAL(&s_linkMux);
    if (!ready) {
        return BLE_HS_ENOTCONN;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
    if (!om) {
        return BLE_HS_ENOMEM;
    }
    if (s_ind_done) {
        xSemaphoreTake(s_ind_done, 0); /* clear stale */
    }
    portENTER_CRITICAL(&s_linkMux);
    s_ind_status = 0;
    portEXIT_CRITICAL(&s_linkMux);
    int rc = ble_gatts_indicate_custom(conn, s_d2c_handle, om);
    if (rc != 0) {
        /* Indicate never started — unblock any waiter that might race. */
        if (s_ind_done) {
            xSemaphoreGive(s_ind_done);
        }
        return rc;
    }
    if (s_ind_done) {
        if (xSemaphoreTake(s_ind_done, pdMS_TO_TICKS(5000)) != pdTRUE) {
            ESP_LOGW(TAG, "indicate confirm timeout");
            return BLE_HS_ETIMEOUT;
        }
        portENTER_CRITICAL(&s_linkMux);
        int st = s_ind_status;
        portEXIT_CRITICAL(&s_linkMux);
        if (st != 0) {
            return st;
        }
    }
    return 0;
}

static void worker_task(void *arg)
{
    (void)arg;
    for (;;) {
        ct_ble_job_t job;
        /* Waits at most half a second at a time, and ends once provisioning
         * is over — after the job it may be running. */
        if (xQueueReceive(s_job_q, &job, pdMS_TO_TICKS(500)) != pdTRUE) {
            portENTER_CRITICAL(&s_workerMux);
            if (!s_want_up && uxQueueMessagesWaiting(s_job_q) == 0 && !s_worker_starting) {
                s_worker = NULL;
                portEXIT_CRITICAL(&s_workerMux);
                vTaskDelete(NULL);
                return;
            }
            portEXIT_CRITICAL(&s_workerMux);
            continue;
        }
        if (!s_want_up) {
            free(job.json);
            portENTER_CRITICAL(&s_workerMux);
            if (uxQueueMessagesWaiting(s_job_q) == 0 && !s_worker_starting) {
                s_worker = NULL;
                portEXIT_CRITICAL(&s_workerMux);
                vTaskDelete(NULL);
                return;
            }
            portEXIT_CRITICAL(&s_workerMux);
            continue;
        }
        ble_cancel_post_close();
        wifi_ble_prov_touch();

        char *resp = NULL;
        esp_err_t hr = ESP_OK;
        ct_prov_post_action_t post_action = CT_PROV_POST_NONE;
        if (job.ready_response) {
            resp = job.json;
            job.json = NULL;
        } else {
            hr = ct_prov_handle_json_ex(job.json, (int)job.json_len, &resp, &post_action);
            free(job.json);
            job.json = NULL;
        }

        /* Wi-Fi Rescan can drop the phone link; wait briefly for the same peer
         * to reconnect, pair (encrypt), and re-subscribe D2C indications. */
        uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
        bool d2c_ind = false;
        bool enc_ok = false;
        bool have_peer = false;
        ble_addr_t peer_addr = {0};
        uint16_t cur_mtu = 23;
        for (int i = 0; i < 50 && s_want_up; i++) {
            portENTER_CRITICAL(&s_linkMux);
            conn = s_conn;
            d2c_ind = s_d2c_indicate;
            enc_ok = s_enc_ok;
            have_peer = s_have_peer;
            peer_addr = s_peer_addr;
            cur_mtu = s_mtu;
            portEXIT_CRITICAL(&s_linkMux);
            if (conn != BLE_HS_CONN_HANDLE_NONE && d2c_ind && enc_ok) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(40));
        }
        portENTER_CRITICAL(&s_linkMux);
        conn = s_conn;
        d2c_ind = s_d2c_indicate;
        enc_ok = s_enc_ok;
        have_peer = s_have_peer;
        peer_addr = s_peer_addr;
        cur_mtu = s_mtu;
        portEXIT_CRITICAL(&s_linkMux);

        bool same_peer = !job.has_peer ||
                         (have_peer && memcmp(&peer_addr, &job.peer_addr, sizeof(ble_addr_t)) == 0);
        bool peer_ready = s_want_up && conn != BLE_HS_CONN_HANDLE_NONE &&
                          d2c_ind && enc_ok && same_peer;
        if (!peer_ready) {
            ESP_LOGW(TAG, "drop response — peer unavailable/unencrypted/changed");
        } else {
            const char *out = resp;
            size_t out_len = resp ? strlen(resp) : 0;
            char errbuf[160];
            if (!job.ready_response && (hr == ESP_ERR_INVALID_ARG || !resp)) {
                snprintf(errbuf, sizeof(errbuf),
                         "{\"id\":0,\"op\":\"protocol.error.result\",\"ok\":false,"
                         "\"error\":{\"code\":\"INVALID_MESSAGE\",\"message\":\"malformed\"}}");
                out = errbuf;
                out_len = strlen(errbuf);
            }

            uint8_t kind = job.ready_response ? CT_FRAG_KIND_PROTO_ERR : CT_FRAG_KIND_RESPONSE;
            int mtu = (int)cur_mtu;
            int n = ct_frag_frame_count(mtu, out_len);
            if (n < 1) {
                ESP_LOGE(TAG, "frame count failed mtu=%d len=%u", mtu, (unsigned)out_len);
            } else {
                int att_mtu = mtu > 23 ? mtu : 23;
                size_t fcap = CT_FRAG_HDR_SIZE + (size_t)(att_mtu - 3 - CT_FRAG_HDR_SIZE);
                uint8_t *fbuf = malloc(fcap);
                if (!fbuf) {
                    ESP_LOGE(TAG, "frame buf OOM (%u)", (unsigned)fcap);
                } else {
                    for (int i = 0; i < n; i++) {
                        portENTER_CRITICAL(&s_linkMux);
                        uint16_t live_conn = s_conn;
                        portEXIT_CRITICAL(&s_linkMux);
                        if (!s_want_up || live_conn != conn) {
                            break;
                        }
                        int flen = ct_frag_build_frame(mtu, kind, job.message_id, out, out_len,
                                                       i, n, fbuf, fcap);
                        if (flen < 0) {
                            ESP_LOGE(TAG, "build frame[%d/%d] fail", i, n);
                            break;
                        }
                        int rc = send_indicate(conn, fbuf, (size_t)flen);
                        if (rc != 0) {
                            ESP_LOGW(TAG, "indicate[%d/%d] rc=%d", i, n, rc);
                            break;
                        }
                    }
                    free(fbuf);
                }
            }
        }
        free(resp);

        if (s_want_up && post_action != CT_PROV_POST_NONE) {
            const bool queue_empty = !s_job_q || (uxQueueMessagesWaiting(s_job_q) == 0);
            portENTER_CRITICAL(&s_linkMux);
            bool linked = (s_conn != BLE_HS_CONN_HANDLE_NONE);
            bool arm = false;
            uint32_t delay_ms = 0;
            switch (post_action) {
            case CT_PROV_POST_CLOSE_SESSION:
                arm = true;
                delay_ms = linked ? BLE_POST_CLOSE_SESSION_MS : 50;
                break;
            case CT_PROV_POST_PROVISION_COMPLETE:
                s_wifiSavedInSession = true;
                s_mqttSavedInSession = true;
                if (queue_empty) {
                    arm = true;
                    delay_ms = linked ? BLE_POST_CLOSE_COMPLETE_MS : BLE_POST_CLOSE_DISCONNECTED_MS;
                }
                break;
            case CT_PROV_POST_MQTT_SAVED:
                s_mqttSavedInSession = true;
                if (queue_empty) {
                    arm = true;
                    delay_ms = linked ? BLE_POST_CLOSE_COMPLETE_MS : BLE_POST_CLOSE_DISCONNECTED_MS;
                }
                break;
            case CT_PROV_POST_WIFI_SAVED:
                s_wifiSavedInSession = true;
                if (queue_empty) {
                    if (s_mqttSavedInSession) {
                        arm = true;
                        delay_ms = linked ? BLE_POST_CLOSE_COMPLETE_MS : BLE_POST_CLOSE_DISCONNECTED_MS;
                    } else if (!linked) {
                        arm = true;
                        delay_ms = BLE_POST_CLOSE_WIFI_DISC_MS;
                    }
                }
                break;
            default:
                break;
            }
            portEXIT_CRITICAL(&s_linkMux);
            if (arm) {
                ble_arm_post_close(delay_ms);
            }
        }

        portENTER_CRITICAL(&s_workerMux);
        if (!s_want_up && uxQueueMessagesWaiting(s_job_q) == 0 && !s_worker_starting) {
            s_worker = NULL;
            portEXIT_CRITICAL(&s_workerMux);
            vTaskDelete(NULL);
            return;
        }
        portEXIT_CRITICAL(&s_workerMux);
    }
}

static int gatt_access(uint16_t conn_handle, uint16_t attr_handle,
                       struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)arg;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        if (attr_handle == s_meta_handle) {
            int rc = os_mbuf_append(ctxt->om, s_meta, s_meta_len);
            return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        if (attr_handle == s_d2c_handle) {
            return 0; /* empty encrypted read per GATT contract */
        }
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        if (attr_handle != s_c2d_handle) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        uint16_t om_len = OS_MBUF_PKTLEN(ctxt->om);
        if (om_len < CT_FRAG_HDR_SIZE || om_len > 512) {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        uint8_t tmp[512];
        int rc = ble_hs_mbuf_to_flat(ctxt->om, tmp, sizeof(tmp), NULL);
        if (rc != 0) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        ble_cancel_post_close();
        wifi_ble_prov_touch();
        ct_frag_feed_t st = ct_frag_feed(&s_rx, tmp, om_len);
        if (st == CT_FRAG_ASSEMBLING) {
            return 0;
        }
        if (st == CT_FRAG_REJECTED) {
            ESP_LOGW(TAG, "rx reject: %s", s_rx.reject_reason);
            /* Queue a PROTO_ERR indication so the peer is not left hanging.
             * message_id from the rejected frame (assembler was reset). */
            uint8_t mid = (om_len >= 3) ? tmp[2] : 0;
            portENTER_CRITICAL(&s_linkMux);
            bool d2c_ind = s_d2c_indicate;
            ble_addr_t peer_addr = s_peer_addr;
            bool have_peer = s_have_peer;
            portEXIT_CRITICAL(&s_linkMux);
            if (s_job_q && d2c_ind) {
                char *ej = malloc(192);
                if (ej) {
                    snprintf(ej, 192,
                             "{\"id\":0,\"op\":\"protocol.error.result\",\"ok\":false,"
                             "\"error\":{\"code\":\"FRAG_REJECTED\",\"message\":\"%s\"}}",
                             s_rx.reject_reason[0] ? s_rx.reject_reason : "rejected");
                    if (!s_worker) {
                        (void)ct_prov_ble_start_worker();
                    }
                    ct_ble_job_t job = {
                        .conn = conn_handle,
                        .peer_addr = peer_addr,
                        .has_peer = have_peer,
                        .message_id = mid,
                        .json = ej,
                        .json_len = strlen(ej),
                        .ready_response = true,
                    };
                    if (xQueueSend(s_job_q, &job, 0) != pdTRUE) {
                        free(ej);
                    } else {
                        (void)ct_prov_ble_start_worker();
                    }
                }
            }
            return 0;
        }
        /* ASSEMBLED */
        if (s_rx.packet.kind != CT_FRAG_KIND_REQUEST || !s_rx.packet.bytes) {
            free(s_rx.packet.bytes);
            s_rx.packet.bytes = NULL;
            return 0;
        }
        if (!s_job_q) {
            free(s_rx.packet.bytes);
            s_rx.packet.bytes = NULL;
            return BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        if (ct_prov_ble_start_worker() != ESP_OK) {
            free(s_rx.packet.bytes);
            s_rx.packet.bytes = NULL;
            return BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        portENTER_CRITICAL(&s_linkMux);
        ble_addr_t peer_addr = s_peer_addr;
        bool have_peer = s_have_peer;
        portEXIT_CRITICAL(&s_linkMux);
        ct_ble_job_t job = {
            .conn = conn_handle,
            .peer_addr = peer_addr,
            .has_peer = have_peer,
            .message_id = s_rx.packet.message_id,
            .json = (char *)s_rx.packet.bytes,
            .json_len = s_rx.packet.len,
            .ready_response = false,
        };
        s_rx.packet.bytes = NULL;
        s_rx.packet.len = 0;
        if (xQueueSend(s_job_q, &job, 0) != pdTRUE) {
            free(job.json);
            return BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        (void)ct_prov_ble_start_worker();
        return 0;
    }
    return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def s_gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &UUID_SVC.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = &UUID_C2D.u,
                .access_cb = gatt_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC,
                .val_handle = &s_c2d_handle,
            },
            {
                .uuid = &UUID_D2C.u,
                .access_cb = gatt_access,
                .flags = BLE_GATT_CHR_F_INDICATE | BLE_GATT_CHR_F_READ |
                         BLE_GATT_CHR_F_READ_ENC,
                .val_handle = &s_d2c_handle,
            },
            {
                .uuid = &UUID_META.u,
                .access_cb = gatt_access,
                .flags = BLE_GATT_CHR_F_READ,
                .val_handle = &s_meta_handle,
            },
            {0},
        },
    },
    {0},
};

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            uint16_t conn = event->connect.conn_handle;
            ble_cancel_post_close();
            ct_frag_assembler_reset(&s_rx);
            ct_frag_assembler_set_mtu(&s_rx, 23);
            struct ble_gap_conn_desc desc;
            bool found = (ble_gap_conn_find(conn, &desc) == 0);
            portENTER_CRITICAL(&s_linkMux);
            s_conn = conn;
            s_mtu = 23;
            s_d2c_indicate = false;
            if (found) {
                s_peer_addr = desc.peer_id_addr;
                s_have_peer = true;
                s_enc_ok = (desc.sec_state.encrypted != 0);
            } else {
                s_have_peer = false;
                s_enc_ok = false;
            }
            portEXIT_CRITICAL(&s_linkMux);
            wifi_ble_prov_touch();
            ESP_LOGI(TAG, "connected handle=%u", conn);
            ble_gap_security_initiate(conn);
        } else {
            ESP_LOGW(TAG, "connect fail status=%d", event->connect.status);
            advertise();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnect reason=%d", event->disconnect.reason);
        portENTER_CRITICAL(&s_linkMux);
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        s_d2c_indicate = false;
        s_enc_ok = false;
        s_have_peer = false;
        s_mtu = 23;
        s_ind_status = BLE_HS_ENOTCONN;
        bool saved_any = s_wifiSavedInSession || s_mqttSavedInSession;
        portEXIT_CRITICAL(&s_linkMux);
        if (s_ind_done) {
            xSemaphoreGive(s_ind_done);
        }
        ct_frag_assembler_reset(&s_rx);
        if (s_want_up) {
            advertise();
            if (saved_any && (!s_job_q || uxQueueMessagesWaiting(s_job_q) == 0)) {
                ble_arm_post_close(BLE_POST_CLOSE_WIFI_DISC_MS);
            }
        }
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_d2c_handle) {
            portENTER_CRITICAL(&s_linkMux);
            s_d2c_indicate = event->subscribe.cur_indicate;
            bool cur_ind = s_d2c_indicate;
            portEXIT_CRITICAL(&s_linkMux);
            ESP_LOGI(TAG, "D2C indicate=%d", (int)cur_ind);
        }
        return 0;

    case BLE_GAP_EVENT_MTU:
        portENTER_CRITICAL(&s_linkMux);
        s_mtu = event->mtu.value;
        uint16_t mtu = s_mtu;
        portEXIT_CRITICAL(&s_linkMux);
        ct_frag_assembler_set_mtu(&s_rx, (int)mtu);
        ESP_LOGI(TAG, "mtu=%u", mtu);
        return 0;

    case BLE_GAP_EVENT_NOTIFY_TX:
        if (event->notify_tx.indication && s_ind_done) {
            if (event->notify_tx.status == BLE_HS_EDONE) {
                portENTER_CRITICAL(&s_linkMux);
                s_ind_status = 0;
                portEXIT_CRITICAL(&s_linkMux);
                xSemaphoreGive(s_ind_done);
            } else if (event->notify_tx.status != 0) {
                /* Send failure — unblock the indicate waiter. */
                ESP_LOGW(TAG, "indicate tx fail status=%d",
                         event->notify_tx.status);
                portENTER_CRITICAL(&s_linkMux);
                s_ind_status = event->notify_tx.status;
                portEXIT_CRITICAL(&s_linkMux);
                xSemaphoreGive(s_ind_done);
            }
            /* status == 0: still in flight; wait for EDONE or error */
        }
        return 0;

    case BLE_GAP_EVENT_ENC_CHANGE: {
        struct ble_gap_conn_desc desc;
        bool enc_ok = false;
        if (event->enc_change.status == 0 &&
            ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0) {
            portENTER_CRITICAL(&s_linkMux);
            s_peer_addr = desc.peer_id_addr;
            s_have_peer = true;
            s_enc_ok = (desc.sec_state.encrypted != 0);
            enc_ok = s_enc_ok;
            portEXIT_CRITICAL(&s_linkMux);
        } else {
            portENTER_CRITICAL(&s_linkMux);
            s_enc_ok = false;
            portEXIT_CRITICAL(&s_linkMux);
        }
        ESP_LOGI(TAG, "enc_change status=%d enc=%d", event->enc_change.status, (int)enc_ok);
        if (event->enc_change.status != 0) {
            ESP_LOGW(TAG, "enc failed — terminating handle=%u",
                     event->enc_change.conn_handle);
            (void)ble_gap_terminate(event->enc_change.conn_handle, BLE_ERR_AUTH_FAIL);
        }
        return 0;
    }

    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }

    case BLE_GAP_EVENT_ADV_COMPLETE:
        if (s_want_up) {
            portENTER_CRITICAL(&s_linkMux);
            uint16_t conn = s_conn;
            portEXIT_CRITICAL(&s_linkMux);
            if (conn == BLE_HS_CONN_HANDLE_NONE) {
                advertise();
            }
        }
        return 0;

    default:
        return 0;
    }
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "nimble reset reason=%d", reason);
}

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "ensure_addr rc=%d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "infer addr rc=%d", rc);
        return;
    }
    s_synced = true;
    advertise();
}

static void host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t ct_prov_ble_start(void)
{
    if (s_started) {
        s_want_up = true;
        if (s_synced && s_conn == BLE_HS_CONN_HANDLE_NONE) {
            advertise();
        }
        return ESP_OK;
    }

    build_identity();
    ct_frag_assembler_init(&s_rx, 23);

    if (!s_job_q) {
        s_job_q = xQueueCreate(2, sizeof(ct_ble_job_t));
    }
    if (!s_ind_done) {
        s_ind_done = xSemaphoreCreateBinary();
    }
    if (!s_job_q || !s_ind_done) {
        return ESP_ERR_NO_MEM;
    }

    if (!s_postCloseTimer) {
        const esp_timer_create_args_t args = {
            .callback = ble_post_close_cb,
            .name = "ble_close",
        };
        (void)esp_timer_create(&args, &s_postCloseTimer);
    }

    ESP_LOGI(TAG, "nimble init — free %u int %u largest_int %u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    portENTER_CRITICAL(&s_linkMux);
    s_wifiSavedInSession = false;
    s_mqttSavedInSession = false;
    portEXIT_CRITICAL(&s_linkMux);
    s_want_up = true;
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        s_want_up = false;
        ESP_LOGE(TAG, "nimble_port_init: %s", esp_err_to_name(err));
        return err;
    }

    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_bonding = 0;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = 0;
    ble_hs_cfg.sm_their_key_dist = 0;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_gatts_count_cfg(s_gatt_svcs);
    if (rc != 0) {
        s_want_up = false;
        ESP_LOGE(TAG, "gatts count rc=%d", rc);
        nimble_port_deinit();
        return ESP_FAIL;
    }
    rc = ble_gatts_add_svcs(s_gatt_svcs);
    if (rc != 0) {
        s_want_up = false;
        ESP_LOGE(TAG, "gatts add rc=%d", rc);
        nimble_port_deinit();
        return ESP_FAIL;
    }
    ble_svc_gap_device_name_set(s_name);
    ble_store_config_init();
    (void)ble_store_clear();

    nimble_port_freertos_init(host_task);

    /* Worker is started later via ct_prov_ble_start_worker() AFTER BLE-warm
     * Wi-Fi init — C61 forbids PSRAM task stacks, so the 5KB worker must
     * not compete with esp_wifi_init for contiguous internal RAM. */

    s_started = true;
    ESP_LOGI(TAG, "NimBLE CT-Prov started (%s) — free %u int %u largest_int %u",
             s_name,
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return ESP_OK;
}

esp_err_t ct_prov_ble_start_worker(void)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    portENTER_CRITICAL(&s_workerMux);
    if (s_worker || s_worker_starting) {
        portEXIT_CRITICAL(&s_workerMux);
        return ESP_OK;
    }
    s_worker_starting = true;
    portEXIT_CRITICAL(&s_workerMux);

    /* 4K is enough for CT-Prov JSON; keep lean for post-NimBLE heap. */
    TaskHandle_t created = NULL;
    if (xTaskCreate(worker_task, "ct_ble", 4096, NULL, 5, &created) != pdPASS) {
        portENTER_CRITICAL(&s_workerMux);
        s_worker_starting = false;
        portEXIT_CRITICAL(&s_workerMux);
        ESP_LOGE(TAG, "ct_ble worker create failed (int=%u largest=%u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        return ESP_ERR_NO_MEM;
    }
    portENTER_CRITICAL(&s_workerMux);
    s_worker = created;
    s_worker_starting = false;
    portEXIT_CRITICAL(&s_workerMux);
    ESP_LOGI(TAG, "ct_ble worker up — free %u int %u largest_int %u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return ESP_OK;
}

void ct_prov_ble_stop(void)
{
    s_want_up = false;
    portENTER_CRITICAL(&s_linkMux);
    s_wifiSavedInSession = false;
    s_mqttSavedInSession = false;
    portEXIT_CRITICAL(&s_linkMux);
    ble_cancel_post_close();
    /* Drop pending jobs before waiting so s_worker never starts another op. */
    if (s_job_q) {
        ct_ble_job_t stale;
        while (xQueueReceive(s_job_q, &stale, 0) == pdTRUE) {
            free(stale.json);
        }
    }
    /* Interrupt any in-flight Wi-Fi STA association or scan wait promptly. */
    wifi_sta_abort_wait();
    if (!s_started) {
        return;
    }
    portENTER_CRITICAL(&s_linkMux);
    uint16_t conn = s_conn;
    s_conn = BLE_HS_CONN_HANDLE_NONE;
    s_d2c_indicate = false;
    s_enc_ok = false;
    s_have_peer = false;
    s_mtu = 23;
    s_ind_status = BLE_HS_ENOTCONN;
    portEXIT_CRITICAL(&s_linkMux);
    if (s_ind_done) {
        xSemaphoreGive(s_ind_done);
    }
    if (conn != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        vTaskDelay(pdMS_TO_TICKS(80));
    }
    ble_gap_adv_stop();
    s_synced = false;

    /* Worker may be blocked in wifi_sta_try_connect or a long indicate.
     * Wait for it to exit before tearing NimBLE down. */
    for (int i = 0; i < 200 && s_worker; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (s_worker) {
        ESP_LOGW(TAG, "ct_ble worker still busy after 10 s — tearing NimBLE down anyway");
    }

    /* Full host/controller teardown — required so SoftAP/httpd can reclaim RAM.
     * Silent "adv stop only" left BLE stuck and SoftAP starved. */
    int rc = nimble_port_stop();
    if (rc != 0) {
        ESP_LOGW(TAG, "nimble_port_stop rc=%d — deinit anyway", rc);
    }
    nimble_port_deinit();
    s_started = false;
    /* The host task is gone: release any half-received request buffer and
     * drain any unconsumed queued jobs so nothing leaks across sessions. */
    ct_frag_assembler_deinit(&s_rx);
    if (s_job_q) {
        ct_ble_job_t stale;
        while (xQueueReceive(s_job_q, &stale, 0) == pdTRUE) {
            free(stale.json);
        }
    }
    ESP_LOGI(TAG, "NimBLE fully stopped");
}

bool ct_prov_ble_is_up(void)
{
    return s_want_up && s_started;
}

bool ct_prov_ble_client_connected(void)
{
    portENTER_CRITICAL(&s_linkMux);
    bool linked = (s_conn != BLE_HS_CONN_HANDLE_NONE);
    portEXIT_CRITICAL(&s_linkMux);
    return linked;
}

void ct_prov_ble_rf_quiet(void)
{
    if (!s_started) {
        return;
    }
    ble_gap_adv_stop();
    ESP_LOGI(TAG, "RF quiet — adv stopped for Wi-Fi associate");
}

void ct_prov_ble_rf_restore(void)
{
    if (!s_started || !s_want_up) {
        return;
    }
    portENTER_CRITICAL(&s_linkMux);
    uint16_t conn = s_conn;
    portEXIT_CRITICAL(&s_linkMux);
    if (s_synced && conn == BLE_HS_CONN_HANDLE_NONE) {
        advertise();
    } else if (s_synced) {
        /* Keep link; advertising optional while connected. */
        ESP_LOGI(TAG, "RF restore — GATT still up, skip adv");
    }
}

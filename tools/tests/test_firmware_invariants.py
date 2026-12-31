#!/usr/bin/env python3
"""Regression checks for firmware concurrency, lifecycle, and memory-safety invariants.

Guards against reintroducing subtle C/FreeRTOS bugs that cannot be exercised
directly on the host without ESP-IDF hardware. Run by tools/run_host_tests.py.
"""
import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def read(rel):
    with open(os.path.join(ROOT, rel), encoding="utf-8") as f:
        return f.read()


def fn_body(src, sig_pattern):
    for m in re.finditer(sig_pattern, src):
        i = m.end() - 1
        pdepth = 0
        while i < len(src):
            if src[i] == "(":
                pdepth += 1
            elif src[i] == ")":
                pdepth -= 1
                if pdepth == 0:
                    i += 1
                    break
            i += 1
        while i < len(src) and src[i] in " \t\r\n":
            i += 1
        if i < len(src) and src[i] == "{":
            brace = i
            depth = 0
            for j in range(brace, len(src)):
                if src[j] == "{":
                    depth += 1
                elif src[j] == "}":
                    depth -= 1
                    if depth == 0:
                        return src[brace:j + 1]
    raise AssertionError(f"function not found: {sig_pattern}")


def main():
    failed = []
    checks = 0

    def check(name, cond):
        nonlocal checks
        checks += 1
        if not cond:
            failed.append(name)

    http_c = read("main/http.c")
    mqtt_c = read("main/mqtt.c")
    ota_c = read("main/ota.c")
    sleep_c = read("main/sleep.c")
    wifi_c = read("main/wifi.c")
    ct_ble_c = read("main/ct_prov_ble.c")
    ct_prov_c = read("main/ct_prov.c")
    evtlog_c = read("main/evtlog.c")
    lf_c = read("main/last_frame.c")
    epd_c = read("main/app_epd.c")
    dither_c = read("main/img_dither.c")
    decode_c = read("main/img_decode.c")
    comm_c = read("main/comm.c")
    button_c = read("main/button.c")
    led_c = read("main/led.c")

    # 1. LAN testMqtt must not self-deadlock on http_session_busy()
    check("mqtt_test_ping sets s_testProbeActive", "s_testProbeActive = true" in fn_body(mqtt_c, r"int\s+mqtt_test_ping\s*\("))
    check("mqtt_business_busy respects s_testProbeActive", "!s_testProbeActive && http_session_busy()" in fn_body(mqtt_c, r"static\s+bool\s+mqtt_business_busy\s*\("))

    # 2. mqtt_reconn_cb must not call esp_mqtt_client_reconnect in esp_timer
    reconn_cb = fn_body(mqtt_c, r"static\s+void\s+mqtt_reconn_cb\s*\(")
    check("mqtt_reconn_cb delegates instead of direct reconnect", "esp_mqtt_client_reconnect" not in reconn_cb and "s_reconnPending = true" in reconn_cb)

    # 3. mqtt_stop must not hold g_MQ.mutex across esp_mqtt_client_stop/destroy
    stop_fn = fn_body(mqtt_c, r"int\s+mqtt_stop\s*\(")
    idx_give = stop_fn.find("xSemaphoreGive(g_MQ.mutex)")
    idx_cstop = stop_fn.find("esp_mqtt_client_stop(")
    check("mqtt_stop releases g_MQ.mutex before esp_mqtt_client_stop", 0 < idx_give < idx_cstop)

    # 4. wifi_ble_prov_busy must include s_bleProvClosing + prov_state_lock used
    check("wifi_ble_prov_busy includes s_bleProvClosing", "s_bleProvClosing" in fn_body(wifi_c, r"bool\s+wifi_ble_prov_busy\s*\("))
    check("wifi_softap_open uses prov_state_lock", "prov_state_lock()" in fn_body(wifi_c, r"void\s+wifi_softap_open\s*\("))
    check("wifi_ble_prov_enter uses prov_state_lock", "prov_state_lock()" in fn_body(wifi_c, r"void\s+wifi_ble_prov_enter\s*\("))
    check("wifi_ble_prov_close uses prov_state_lock", "prov_state_lock()" in fn_body(wifi_c, r"void\s+wifi_ble_prov_close\s*\("))

    # 5. softap_close_internal verifies AP assoc instead of netif IP alone
    softap_close = fn_body(wifi_c, r"static\s+void\s+softap_close_internal\s*\(")
    check("softap_close_internal checks esp_wifi_sta_get_ap_info", "esp_wifi_sta_get_ap_info" in softap_close)
    check("softap_close_internal restores saved STA if !s_staStarted", "wifi_sta_reconnect_saved" in softap_close)

    # 6. wifi_scan uses s_scanInFlight, not s_userConnectInFlight
    scan_fn = fn_body(wifi_c, r"int\s+wifi_scan\s*\(")
    check("wifi_scan uses s_scanInFlight", "s_scanInFlight" in scan_fn and "s_userConnectInFlight" not in scan_fn)

    # 7. BLE sta_apply_and_wait can be aborted by ct_prov_ble_stop
    check("ct_prov_ble_stop calls wifi_sta_abort_wait", "wifi_sta_abort_wait()" in fn_body(ct_ble_c, r"void\s+ct_prov_ble_stop\s*\("))
    check("sta_apply_and_wait waits on WIFI_STA_ABORT_BIT", "WIFI_STA_ABORT_BIT" in fn_body(wifi_c, r"static\s+bool\s+sta_apply_and_wait\s*\("))

    # 8. ct_prov_ble.c checks encryption + peer identity + s_ind_status
    check("send_indicate returns s_ind_status", "s_ind_status" in fn_body(ct_ble_c, r"static\s+int\s+send_indicate\s*\("))
    check("worker_task checks s_enc_ok and s_peer_addr", "s_enc_ok" in fn_body(ct_ble_c, r"static\s+void\s+worker_task\s*\("))

    # 9. sleep.c invariants
    sched_fn = fn_body(sleep_c, r"static\s+void\s+sleep_schedule\s*\(")
    check("sleep_schedule has no ESP_ERROR_CHECK", "ESP_ERROR_CHECK" not in sched_fn and "s_sleepMu" in sched_fn)
    enter_fn = fn_body(sleep_c, r"static\s+bool\s+sleep_enter\s*\(")
    check("sleep_enter checks s_entering before stopping timer and sets s_inSleepNow",
          "if (s_entering)" in enter_fn and "s_inSleepNow = true" in enter_fn and "sleep_cancel()" not in enter_fn)
    go_fn = fn_body(sleep_c, r"static\s+void\s+sleep_go_task\s*\(")
    check("sleep_go_task restores MQTT if superseded after mqtt_stop",
          "mqtt_restore_after_temp_stop()" in go_fn and "board_ioext_vbat_dect_en(true)" not in go_fn)

    # 10. button.c routes power-off through prov_worker and bounds sampleMs
    btn_fn = fn_body(button_c, r"static\s+void\s+button_task\s*\(")
    check("button_task uses PROV_CMD_POWER_OFF", "PROV_CMD_POWER_OFF" in btn_fn and "sleep_power_off()" not in btn_fn)
    check("button_task bounds sampleMs < 90000", "if (sampleMs < 90000)" in btn_fn)

    # 11. led.c clears s_pulseTicks on LED_OFF
    check("led_set clears s_pulseTicks on LED_OFF", "s_pulseTicks = 0" in fn_body(led_c, r"void\s+led_set\s*\("))

    # 12. evtlog.c persist_hdr writes body BEFORE header
    ph_fn = fn_body(evtlog_c, r"static\s+int\s+persist_hdr\s*\(")
    idx_slice_wr = ph_fn.find("esp_partition_write(s_part, HDR_SIZE")
    idx_hdr_wr = ph_fn.find("esp_partition_write(s_part, 0")
    check("evtlog persist_hdr writes slice before header", 0 < idx_slice_wr < idx_hdr_wr)

    # 13. last_frame_init checks body crc32 and NUL-terminates hdr.source
    lf_init = fn_body(lf_c, r"void\s+last_frame_init\s*\(")
    check("last_frame_init checks crc32 and terminates hdr.source",
          "crc_frame(" in lf_init and "hdr.source[LAST_FRAME_SOURCE_MAX - 1] = '\\0'" in lf_init)
    lf_commit = fn_body(lf_c, r"static\s+int\s+commit_frame\s*\(")
    check("last_frame commit_frame uses chunked erase and write",
          "partition_erase_chunked(" in lf_commit and "partition_write_chunked(" in lf_commit and
          "esp_partition_erase_range(" not in lf_commit)

    # 14. http.c invariants
    check("last_frame_http_writer has no stack src_hdr", "char src_hdr" not in fn_body(http_c, r"static\s+int\s+last_frame_http_writer\s*\("))
    check("set_factory_info_handle checks FACTORY_SN_MAX before strlcpy", "FACTORY_SN_MAX" in fn_body(http_c, r"static\s+esp_err_t\s+set_factory_info_handle\s*\("))
    check("http_on_close closes sockfd", "close(sockfd)" in fn_body(http_c, r"static\s+void\s+http_on_close\s*\("))
    check("set_mqtt_param_handle defers start past response close", "mqtt_kick_start_retry(" in fn_body(http_c, r"static\s+esp_err_t\s+set_mqtt_param_handle\s*\("))
    check("mqtt_status_detail reports connecting during s_bringupPending", "s_bringupPending" in fn_body(mqtt_c, r"void\s+mqtt_status_detail\s*\("))
    check("mqtt_bringup_task sets s_bringupActive", "s_bringupActive" in fn_body(mqtt_c, r"static\s+void\s+mqtt_bringup_task\s*\("))
    check("mqtt_start and mqtt_link_kick skip while s_bringupActive",
          "s_bringupActive" in fn_body(mqtt_c, r"void\s+mqtt_start\s*\(") and
          "s_bringupActive" in fn_body(mqtt_c, r"void\s+mqtt_link_kick\s*\("))
    set_mqtt = fn_body(http_c, r"static\s+esp_err_t\s+set_mqtt_param_handle\s*\(")
    check("set_mqtt_param_handle avoids stack mqttAttr_t pair",
          "mqttAttr_t mqtt;" not in set_mqtt and "mqttAttr_t prev;" not in set_mqtt)
    check("set_mqtt_param_handle compares caPem against cfg_mqtt_ca_pem",
          "cfg_mqtt_ca_pem()" in set_mqtt)
    check("no nonportable EPD709.h include casing",
          all('"EPD709.h"' not in read(os.path.relpath(p, ROOT))
              for p in glob.glob(os.path.join(ROOT, "main", "*.c"))))

    # 15. app_epd.c / img_decode.c / comm.c / ota.c invariants
    check("epd_upload_write uses memmove", "memmove(" in fn_body(epd_c, r"int\s+epd_upload_write\s*\("))
    proxy_dl = fn_body(epd_c, r"static\s+void\s+epd_proxy_download\s*\(")
    check("epd_proxy_download calls url_tls_release before clearing s_netFetchBusy",
          0 < proxy_dl.rfind("url_tls_release()") < proxy_dl.rfind("s_netFetchBusy = false"))
    png_fn = fn_body(decode_c, r"static\s+int\s+decode_png_rgb_src\s*\(")
    check("PNG kick_wdt runs before y % step skip",
          0 < png_fn.find("kick_wdt()") < png_fn.find("y % step"))
    check("comm spiReceive separates tx and rx buffers",
          "spi_duplex(tx, rx" in fn_body(comm_c, r"unsigned\s+char\s+spiReceive\s*\("))
    check("ota_busy tracks s_otaRebooting",
          "s_otaRebooting" in fn_body(ota_c, r"bool\s+ota_busy\s*\("))
    check("ct_prov op_session_close uses timer instead of ephemeral tasks",
          "ct_ap_off" not in ct_prov_c and "ct_ble_off" not in ct_prov_c)
    check("http_session_busy tracks s_httpActive rather than open sockets",
          "s_httpActive" in fn_body(http_c, r"bool\s+http_session_busy\s*\(") and
          "s_httpSocks" not in http_c)
    check("http_server_start wraps handlers with http_dispatch_wrapper",
          "http_dispatch_wrapper" in fn_body(http_c, r"void\s+http_server_start\s*\("))
    check("http.c uses timer+wifi_bg instead of ephemeral BLE/SoftAP tasks",
          all(tag not in http_c for tag in ('"ble_on"', '"ble_off"', '"ap_on"', '"ap_off"')))
    up_fn = fn_body(http_c, r"static\s+esp_err_t\s+display_upload_frame_handle\s*\(")
    check("display_upload_frame_handle pairs wifi_throughput_boost",
          "wifi_throughput_boost(true)" in up_fn and "wifi_throughput_boost(false)" in up_fn)
    check("display_upload_frame_handle holds awake before unboost and flushes json before mqtt_start",
          0 < up_fn.rfind("wifi_radio_awake_kick()") < up_fn.rfind("wifi_throughput_boost(false)") and
          0 < up_fn.rfind("send_json(") < up_fn.rfind("http_bulk_end()"))
    lf_fn = fn_body(http_c, r"static\s+esp_err_t\s+display_last_frame_handle\s*\(")
    check("display_last_frame_handle wraps last_frame_stream with http_bulk and kicks awake before unboost",
          0 <= lf_fn.find("http_bulk_begin()") < lf_fn.find("last_frame_stream(") < lf_fn.find("http_bulk_end()") and
          0 < lf_fn.find("wifi_radio_awake_kick()") < lf_fn.find("wifi_throughput_boost(false)"))
    check("mqtt_publish_telemetry defers preview attachment while http_bulk_busy",
          "!http_bulk_busy()" in fn_body(mqtt_c, r"bool\s+mqtt_publish_telemetry\s*\("))
    ps_apply = fn_body(wifi_c, r"static\s+void\s+wifi_ps_apply\s*\(")
    check("wifi_ps_apply keeps WIFI_PS_NONE in POWER_MODE_ALWAYS",
          "cfg_power_mode() == POWER_MODE_ALWAYS" in ps_apply and "WIFI_PS_NONE" in ps_apply)
    check("mqtt_event_handler guards against s_stopping and NULL client",
          "s_stopping || !g_MQ.client" in fn_body(mqtt_c, r"static\s+void\s+mqtt_event_handler\s*\("))
    apply_mqtt = fn_body(ct_prov_c, r"static\s+int\s+apply_mqtt_section\s*\(")
    check("apply_mqtt_section restores MQTT whenever STA is connected",
          "if (wifi_sta_is_connected())" in apply_mqtt)
    up_fin = fn_body(epd_c, r"int\s+epd_upload_finish\s*\(")
    snf_fn = fn_body(epd_c, r"static\s+bool\s+stream_native_frame\s*\(")
    check("epd_upload_finish and stream_native_frame overlap lastfrm commit with DRF and batch SPI",
          "epd_commit_display_with(" in up_fin and "epd_commit_display_with(" in snf_fn and
          "CHUNK_SIZE" in snf_fn)
    check("img_dither uses 5-bit OKLab LUT",
          "LUT_BITS 5" in dither_c and "lin_to_oklab" in dither_c)
    ble_close = fn_body(wifi_c, r"void\s+wifi_ble_prov_close\s*\(")
    check("wifi_ble_prov_close starts Wi-Fi driver before httpd",
          0 < ble_close.find("wifi_driver_ensure()") < ble_close.find("http_server_start()"))
    bringup = fn_body(mqtt_c, r"static\s+void\s+mqtt_bringup_step\s*\(")
    check("mqtt_bringup_step coalesces fragmented heap when !s_testProbeActive",
          "internal_heap_needs_coalesce(" in bringup and "!s_testProbeActive" in bringup)
    check("display URL paths use url_guard_allow_lan while OTA stays strict",
          "url_guard_allow_lan(" in fn_body(epd_c, r"int\s+epd_url_frame\s*\(") and
          "url_guard_allow_lan(" in proxy_dl and
          "url_guard_allow_lan(" not in read("main/ota.c"))
    ca_load = fn_body(read("main/config.c"), r"static\s+void\s+mqtt_ca_load_from_nvs\s*\(")
    check("mqtt_ca_load_from_nvs allocates CA buffer on heap rather than stack",
          "tmp[MQTT_CA_PEM_MAX]" not in ca_load and ("calloc(" in ca_load or "malloc(" in ca_load))
    app_main_src = fn_body(read("main/main.c"), r"void\s+app_main\s*\(")
    check("app_main skips boot repaint on ESP_RST_DEEPSLEEP when bistable frame is valid",
          "ESP_RST_DEEPSLEEP" in app_main_src and "app_epd_boot_keep_bistable()" in app_main_src)
    render_src = fn_body(epd_c, r"static\s+void\s+render_task\s*\(")
    url_frame_src = fn_body(epd_c, r"int\s+epd_url_frame\s*\(")
    check("epd_url_frame failure skips last_frame replay when panel was untouched",
          "s_urlTouchedPanel = true" in url_frame_src and "!s_urlTouchedPanel" in render_src)

    # 16. v1.3.15 invariants: offline completion cmd_ack queue + HTTP auth & LAN HTTP gating
    check("mqtt_publish_cmd_ack queues offline completions",
          "mqtt_ack_q_push(" in fn_body(mqtt_c, r"void\s+mqtt_publish_cmd_ack\s*\("))
    check("mqtt_event_handler flushes pending ACKs on connect",
          "mqtt_flush_pending_acks()" in fn_body(mqtt_c, r"static\s+void\s+mqtt_event_handler\s*\("))
    check("render_task kicks/restores MQTT after clearing s_displayBusy",
          0 < render_src.find("s_displayBusy = false") < render_src.find("mqtt_restore_after_temp_stop"))
    check("sleep_go_task waits for mqtt_has_pending_ack before stopping Wi-Fi",
          0 < go_fn.find("mqtt_has_pending_ack()") < go_fn.find("esp_wifi_stop()"))
    check("http_dispatch_wrapper enforces http_auth_decide",
          "enforce_http_auth(" in fn_body(http_c, r"static\s+esp_err_t\s+http_dispatch_wrapper\s*\(") and
          "getsockname(" in fn_body(http_c, r"static\s+bool\s+http_req_is_softap\s*\("))
    check("wifi.c GOT_IP skips httpd and calls ota_selfcheck(false)+mqtt_start when !wifi_httpd_wanted",
          "wifi_httpd_wanted()" in fn_body(wifi_c, r"static\s+void\s+wifi_event_handler\s*\(") and
          "ota_selfcheck(false)" in fn_body(wifi_c, r"static\s+void\s+wifi_event_handler\s*\("))
    check("wake_window_sec gates 600s stretch on wifi_httpd_wanted",
          "wifi_httpd_wanted()" in fn_body(sleep_c, r"static\s+int\s+wake_window_sec\s*\("))

    # 17. BLE CT-Prov uses distinct model_code 0x04 and non-bonding LE Secure Connections
    check("ct_prov.h defines EK410 model_code 0x04",
          re.search(r"#define\s+CT_PROV_MODEL_CODE\s+0x04\b", read("main/ct_prov.h")) is not None)
    ble_start = fn_body(ct_ble_c, r"esp_err_t\s+ct_prov_ble_start\s*\(")
    check("ct_prov_ble_start uses non-bonding SC with zero key dist and clears legacy bonds",
          "sm_bonding = 0" in ble_start and
          "sm_sc = 1" in ble_start and
          "sm_our_key_dist = 0" in ble_start and
          "sm_their_key_dist = 0" in ble_start and
          "ble_store_clear()" in ble_start)

    # 18. SoftAP SSID, BLE name, and BLE adv mac3 use exact STA/base MAC (no +1)
    ap_ssid_fn = fn_body(ct_prov_c, r"void\s+ct_prov_softap_ssid\s*\(")
    ble_name_fn = fn_body(ct_prov_c, r"void\s+ct_prov_ble_name\s*\(")
    ble_adv_fn = fn_body(ct_ble_c, r"static\s+void\s+advertise\s*\(")
    check("SoftAP SSID & BLE identity derive from ESP_MAC_WIFI_STA without +1",
          "ESP_MAC_WIFI_STA" in ap_ssid_fn and "ESP_MAC_WIFI_SOFTAP" not in ap_ssid_fn and
          "ESP_MAC_WIFI_STA" in ble_name_fn and "ESP_MAC_WIFI_SOFTAP" not in ble_name_fn and
          "ESP_MAC_WIFI_STA" in ble_adv_fn and "ESP_MAC_WIFI_SOFTAP" not in ble_adv_fn)

    # 19. Internal DRAM headroom guards (prevent post-display_url deferred_heap)
    canvas_c = read("main/canvas.c")
    config_c = read("main/config.c")
    render_stack_m = re.search(r"#define\s+RENDER_TASK_STACK\s+(\d+)", epd_c)
    mqtt_start_fn = fn_body(mqtt_c, r"void\s+mqtt_start\s*\(")
    bringup_active_m = re.search(r"if\s*\(\s*s_bringupActive\s*\)\s*\{([^}]*)\}", mqtt_start_fn)
    check("QR scratch and MQTT CA buffers are not statically placed in internal DRAM",
          "static uint8_t s_qrTemp[" not in canvas_c and
          "static char s_mqtt_ca[" not in config_c)
    check("RENDER_TASK_STACK stays <= 12288 to preserve internal DRAM headroom",
          render_stack_m is not None and int(render_stack_m.group(1)) <= 12288)
    check("mqtt_start arms retry without orphaning s_bringupPending when s_bringupActive is true",
          bringup_active_m is not None and
          "mqtt_arm_start_retry_us" in bringup_active_m.group(1) and
          "s_bringupPending = true" not in bringup_active_m.group(1))

    # 20. Customizable SoftAP password (no hardcoded AP_PASS, safe logging, live reload)
    check("wifi.c uses cfg_get_softap_pass without hardcoded AP_PASS",
          re.search(r"\bAP_PASS\b", wifi_c) is None and "cfg_get_softap_pass(" in wifi_c)
    sec_fn = fn_body(http_c, r"static\s+esp_err_t\s+set_security_param_handle\s*\(")
    check("set_security_param_handle supports softApPass/resetSoftApPass and schedules HTTP_PROV_AP_RELOAD",
          "softApPass" in sec_fn and "resetSoftApPass" in sec_fn and
          "HTTP_PROV_AP_RELOAD" in sec_fn)
    set_ap_fn = fn_body(config_c, r"esp_err_t\s+cfg_set_softap_pass\s*\(")
    set_ap_logs = "\n".join(re.findall(r"ESP_LOG[A-Z]\s*\([^;]+;", set_ap_fn))
    set_ap_logs_safe = re.sub(r'"[^"]*"', '""', set_ap_logs)
    set_ap_logs_safe = re.sub(r"\bstrlen\s*\(\s*pass\s*\)", "", set_ap_logs_safe)
    check("cfg_set_softap_pass never logs plaintext password",
          "ESP_LOGI" in set_ap_fn and re.search(r"\bpass\b", set_ap_logs_safe) is None)
    bg_worker_fn = fn_body(wifi_c, r"static\s+void\s+wifi_bg_worker\s*\(")
    reload_m = re.search(r"WIFI_BG_SOFTAP_RELOAD\)\s*\{(.+?)\n\s*\}\s*\n\s*\}\s*\n\}", bg_worker_fn, re.S)
    check("WIFI_BG_SOFTAP_RELOAD locks prov_state and deauths stale clients",
          reload_m is not None and
          "prov_state_lock()" in reload_m.group(1) and
          "prov_state_unlock()" in reload_m.group(1) and
          "esp_wifi_deauth_sta(0)" in reload_m.group(1))
    check("cfg_set_softap_pass normalizes default password to reset",
          "CFG_SOFTAP_PASS_DEFAULT" in set_ap_fn and
          "strcmp(pass, CFG_SOFTAP_PASS_DEFAULT) == 0" in set_ap_fn)

    # 21. BLE CT-Prov & cross-chain provisioning hardening
    sta_apply_fn = fn_body(wifi_c, r"static\s+bool\s+sta_apply_and_wait\s*\(")
    check("sta_apply_and_wait respects caller timeout and balances BLE coex",
          "timeout_ms < 30000" not in sta_apply_fn and
          "ct_prov_ble_client_connected()" in sta_apply_fn and
          "s_wifiOpMux" in sta_apply_fn)
    check("wifi_scan aborts on WIFI_STA_ABORT_BIT and balances BLE dwell",
          "WIFI_STA_ABORT_BIT" in scan_fn and
          "ESP_COEX_PREFER_BT" not in scan_fn and
          "ble_win ? 1800" not in scan_fn and
          "s_wifiOpMux" in scan_fn)
    softap_open_fn = fn_body(wifi_c, r"void\s+wifi_softap_open\s*\(")
    check("wifi_softap_open uses iterative BLE handoff and close paths clear ct_prov state",
          "s_bleCloseForSoftap" in softap_open_fn and
          "s_bleCloseForSoftap" in ble_close and
          "ct_prov_on_prov_closed()" in ble_close and
          "ct_prov_on_prov_closed()" in softap_close)
    op_scan_fn = fn_body(ct_prov_c, r"static\s+char\s*\*op_scan\s*\(")
    cfg_set_fn = fn_body(ct_prov_c, r"static\s+char\s*\*op_config_set\s*\(")
    ct_http_fn = fn_body(ct_prov_c, r"esp_err_t\s+ct_prov_http_handle\s*\(")
    check("ct_prov op_scan caches pages in PSRAM-preferred buffer",
          "s_scanCache" in op_scan_fn and "heap_caps_malloc_prefer(" in op_scan_fn)
    idx_val_wifi = cfg_set_fn.find("validate_wifi_section(")
    idx_val_mqtt = cfg_set_fn.find("validate_mqtt_section(")
    idx_app_wifi = cfg_set_fn.find("apply_wifi_section(")
    check("ct_prov op_config_set validates all sections before mutating and avoids blocking rollback",
          0 < idx_val_wifi < idx_app_wifi and
          0 < idx_val_mqtt < idx_app_wifi and
          "wifi_sta_try_connect(" not in cfg_set_fn and
          "schedule_ble_close(" not in cfg_set_fn)
    check("ct_prov_http_handle sends response before scheduling SoftAP close",
          0 < ct_http_fn.find("send_raw_json(req, resp)") < ct_http_fn.find("schedule_prov_close("))
    gatt_fn = fn_body(ct_ble_c, r"static\s+int\s+gatt_access\s*\(")
    gap_fn = fn_body(ct_ble_c, r"static\s+int\s+gap_event\s*\(")
    worker_fn = fn_body(ct_ble_c, r"static\s+void\s+worker_task\s*\(")
    ble_stop_fn = fn_body(ct_ble_c, r"void\s+ct_prov_ble_stop\s*\(")
    check("ct_prov_ble gatt_access allows D2C read and cancels post-close timer on write",
          "attr_handle == s_d2c_handle" in gatt_fn and
          "ble_cancel_post_close()" in gatt_fn and
          "s_linkMux" in gatt_fn)
    check("ct_prov_ble gap_event unblocks indicate on disconnect and terminates failed enc",
          "xSemaphoreGive(s_ind_done)" in gap_fn and
          "BLE_ERR_AUTH_FAIL" in gap_fn and
          "ble_cancel_post_close()" in gap_fn and
          "s_linkMux" in gap_fn)
    check("ct_prov_ble worker_task uses ct_prov_handle_json_ex and closes after tx",
          "ct_prov_handle_json_ex(" in worker_fn and
          "ble_arm_post_close(" in worker_fn and
          "s_linkMux" in worker_fn)
    idx_drain = ble_stop_fn.find("xQueueReceive(s_job_q")
    idx_wait_worker = ble_stop_fn.find("for (int i = 0; i < 200 && s_worker")
    check("ct_prov_ble_stop drains jobs before waiting and start resets s_want_up on errors",
          0 < idx_drain < idx_wait_worker and
          "s_want_up = false;" in ble_start and
          "ble_cancel_post_close()" in ble_stop_fn)
    scan_http_fn = fn_body(http_c, r"static\s+esp_err_t\s+scan_wifi_handle\s*\(")
    set_wifi_http_fn = fn_body(http_c, r"static\s+esp_err_t\s+set_wifi_param_handle\s*\(")
    open_ble_http_fn = fn_body(http_c, r"static\s+esp_err_t\s+open_ble_handle\s*\(")
    check("http/sleep/epd/mqtt cross-chain provisioning guards",
          "wifi_scan_ap_t aps[" not in scan_http_fn and
          "calloc(WIFI_SCAN_MAX" in scan_http_fn and
          "plen < 8 || plen > 63" in set_wifi_http_fn and
          "wifi_ble_prov_busy()" in open_ble_http_fn and
          "!main_only && prov_window_busy()" in enter_fn and
          "wifi_ble_prov_busy()" in fn_body(mqtt_c, r"void\s+mqtt_status_detail\s*\(") and
          "wifi_ble_prov_busy()" in fn_body(epd_c, r"static\s+int\s+epd_commit_display_with\s*\("))
    ble_enter_fn = fn_body(wifi_c, r"void\s+wifi_ble_prov_enter\s*\(")
    check("wifi_ble_prov_enter refuses OTA and waits for active net fetch before wifi teardown",
          "ota_busy()" in ble_enter_fn and
          0 < ble_enter_fn.find("app_epd_wait_net_fetch_idle(") < ble_enter_fn.find("wifi_driver_teardown()"))
    check("epd_url_frame and epd_proxy_download abort cleanly on BLE enter",
          "net_fetch_aborted()" in url_frame_src and
          "net_fetch_aborted()" in proxy_dl and
          "wifi_ble_prov_busy()" in fn_body(epd_c, r"static\s+bool\s+net_fetch_aborted\s*\("))
    check("wifi_scan uses default active scan time when BLE is enabled",
          "sc.scan_time.active.min = 35" not in scan_fn)

    # Option 3: deep-sleep sustained PAGE/MAIN hold -> direct BLE/SoftAP
    main_c = read("main/main.c")
    wake_hold_fn = fn_body(main_c, r"static\s+boot_wake_hold_t\s+boot_check_wake_hold\s*\(")
    check("boot_check_wake_hold gates on deep-sleep, pull-ups, and BTN_HOLD_SHUTDOWN_MS",
          "ESP_RST_DEEPSLEEP" in wake_hold_fn and
          "BTN_HOLD_SHUTDOWN_MS" in wake_hold_fn and
          "GPIO_PULLUP_ENABLE" in wake_hold_fn and
          "esp_log_timestamp()" in wake_hold_fn and
          "esp_timer_get_time()" not in wake_hold_fn and
          "release_debounce_ms" in wake_hold_fn)
    check("app_main runs wake hold check, ignores release, and arms hibernate resleep before clearing wake src",
          0 < app_main_src.find("boot_check_wake_hold()") < app_main_src.find("last_frame_init()") < app_main_src.find("button_open()") and
          "button_ignore_until_release()" in app_main_src and
          0 < app_main_src.find("sleep_arm_hibernate_button_resleep()") < app_main_src.find("boot_clear_sleep_wake_intent("))
    check("button_task suppresses gestures until wake hold is released",
          "s_waitAllRelease" in btn_fn)
    boot_prov_cb = fn_body(main_c, r"static\s+void\s+boot_direct_prov_cb\s*\(")
    check("app_main defers direct wake provisioning past main_task exit",
          "boot_schedule_direct_prov(" in app_main_src and
          "wifi_ble_prov_open(" not in app_main_src and
          "wifi_softap_open(" not in app_main_src and
          "wifi_ble_prov_open_bg()" in boot_prov_cb and
          "wifi_softap_open_bg()" in boot_prov_cb)
    softap_abort_fn = fn_body(wifi_c, r"static\s+void\s+softap_open_abort\s*\(")
    check("wifi_softap_open checks ota_busy and softap_open_abort restores STA and sleep window",
          "ota_busy()" in softap_open_fn and
          "wifi_sta_reconnect_saved(" in softap_abort_fn and
          "sleep_on_prov_closed()" in softap_abort_fn)
    idx_wait_nf = ble_enter_fn.find("app_epd_wait_net_fetch_idle(")
    idx_softap_chk = ble_enter_fn.find("if (s_softapUp)")
    check("wifi_ble_prov_enter net_fetch timeout does not call ble_enter_restore",
          0 < idx_wait_nf < idx_softap_chk and
          "ble_enter_restore(" not in ble_enter_fn[idx_wait_nf:idx_softap_chk])
    arm_pc_fn = fn_body(ct_ble_c, r"static\s+void\s+ble_arm_post_close\s*\(")
    check("ct_prov_ble creates s_postCloseTimer upfront instead of lazily",
          "esp_timer_create(" in ble_start and
          "s_postCloseTimer" in ble_start and
          "esp_timer_create(" not in arm_pc_fn)
    check("ct_prov op_scan clamps cursor offset and guards stale cache with generation",
          "parsed > WIFI_SCAN_MAX" in op_scan_fn and
          "s_scanCacheGen" in op_scan_fn)

    # Unified 8MB Flash (N8/N16) layout and dead 960KB FRAME_TEST removal
    sdk_def = read("sdkconfig.defaults")
    part_csv = read("partitions.csv")
    flash_sh = read("tools/flash_release.sh")
    gpio_sdk_def = read("tools/gpio_scan/sdkconfig.defaults")
    check("sdkconfig.defaults targets unified 8MB flash",
          "CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y" in sdk_def and
          "CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y" not in sdk_def and
          "CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y" in gpio_sdk_def and
          "CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y" not in gpio_sdk_def)
    parts = {}
    for line in part_csv.splitlines():
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        cols = [c.strip() for c in s.split(",")]
        if len(cols) >= 5 and cols[3] and cols[4]:
            parts[cols[0]] = (int(cols[3], 0), int(cols[4], 0))
    expected_parts = {
        "ota_0": (0x20000, 0x370000),
        "ota_1": (0x390000, 0x370000),
        "lastfrm": (0x700000, 0x0F0000),
        "evtlog": (0x7F0000, 0x010000),
    }
    ordered = sorted(parts.items(), key=lambda kv: kv[1][0])
    non_overlap = all(
        ordered[i][1][0] + ordered[i][1][1] <= ordered[i + 1][1][0]
        for i in range(len(ordered) - 1)
    )
    fits_8mb = all(off + sz <= 0x800000 for off, sz in parts.values())
    check("partitions.csv fits 8MB non-overlapping with exact OTA/lastfrm/evtlog layout",
          all(parts.get(k) == v for k, v in expected_parts.items()) and
          parts["lastfrm"][1] >= 256 + 960000 and
          non_overlap and fits_8mb)
    check("tools/flash_release.sh uses 8MB flash size and ota_1 mirror at 0x390000",
          "--flash_size 8MB" in flash_sh and
          "0x390000" in flash_sh and
          "16MB" not in flash_sh and
          "0x420000" not in flash_sh)
    check("unused 960KB FRAME_TEST dead code is removed",
          not os.path.exists(os.path.join(ROOT, "main/frame_data.h")) and
          "FRAME_TEST" not in epd_c and
          "frame_data.h" not in epd_c and
          "app_epd_test_frame_async" not in epd_c and
          "app_epd_test_frame_async" not in read("main/app_epd.h"))

    if failed:
        print("FAIL " + ", ".join(failed))
        print(f"RESULT: fail - {len(failed)}/{checks} firmware invariants broken")
        return 1
    print(f"RESULT: pass - {checks} firmware invariants verified")
    return 0


if __name__ == "__main__":
    sys.exit(main())

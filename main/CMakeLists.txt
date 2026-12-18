set(srcs
    "ct_prov.c" "ct_prov_frag.c" "ct_prov_ble.c" "last_frame.c" "evtlog.c" "main.c" "config.c"
    "factory_cli_parse.c" "factory_cli.c"
    "wifi.c" "mqtt.c" "mqtt_ack_q.c" "http.c" "http_auth.c" "comm.c" "json_guard.c"
    "epd709.c" "app_epd.c" "canvas.c" "qrcodegen.c" "battery.c" "ota.c" "sleep.c"
    "url_guard.c"
    "led.c" "button.c" "button_gesture.c"
    "aw9523b.c" "board_ioext.c" "splash.c" "font_hz16.c" "font_latin.c" "img_decode.c" "img_dither.c"
)
set(reqs
    driver esp_wifi nvs_flash esp_event esp_netif esp_http_server esp_http_client
    mqtt json esp_timer esp_adc app_update mbedtls
    bt esp_coex
)

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "."
    REQUIRES ${reqs}
)

# One file at -O2, the rest of the firmware at -Og (sdkconfig.defaults): the
# dither kernel is self-contained numeric code with its own host test, and
# -Og keeps every intermediate in memory — 8.8 s for one picture on the C61.
set_source_files_properties(img_dither.c PROPERTIES COMPILE_OPTIONS "-O2")
set_source_files_properties(font_latin.c PROPERTIES COMPILE_OPTIONS "-O2")

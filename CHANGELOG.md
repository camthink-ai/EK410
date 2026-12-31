# Changelog

All notable changes to the CamThink **EK410** firmware are documented here.

Format follows [Keep a Changelog](https://keepachangelog.com/). Versioning follows [Semantic Versioning](https://semver.org/).

中文说明见各版本条目下的 **中文** 小节。

---

## [Unreleased]


## [1.3.20] — 2026-12-31

### Changed

- **Unified 8MB Flash configuration (`sdkconfig.defaults`, `partitions.csv`, `tools/flash_release.sh`, `tools/gpio_scan/sdkconfig.defaults`).**
  - Switched `CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y` to `CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y` so a single firmware image works on production **8MB (N8)** mainboards, **16MB (N16)** mainboards, and OTA upgrades from fielded 16MB devices (whose local bootloader still governs physical flash size).
  - Resized `partitions.csv` to fit strictly within `0x800000` (8MB): `ota_0` @ `0x20000` (`0x370000`), `ota_1` @ `0x390000` (`0x370000`), `lastfrm` @ `0x700000` (`0x0F0000`), `evtlog` @ `0x7F0000` (`0x010000`).
  - Updated `tools/flash_release.sh` to `--flash_size 8MB` with `ota_1` mirror at `0x390000`. **Factory flashing note:** when migrating from the old 16MB layout, perform a full 4-file flash (`bootloader.bin`, `partition-table.bin`, `ota_data_initial.bin`, `ek410.bin`); do not resume past old bootloader/partition-table images.
- **Removed unused 960 KB `FRAME_TEST` dead code (`main/frame_data.h`, `main/app_epd.h`, `main/app_epd.c`).**
  - Dropped the unreferenced `FRAME_TEST[960000]` array and `app_epd_test_frame_async()`, freeing ~960 KB per image while keeping `-Og` (`CONFIG_COMPILER_OPTIMIZATION_DEBUG=y`) untouched (>1 MB / >30% free headroom per 8MB OTA slot).

### Fixed

- **Fixed early-boot flash-size probe panic on 8MB (N8) production boards.**
  - Previously, `v1.3.18` / `v1.3.19` carried a 16MB image header and partitions past `0x800000`, causing `ESP_ERR_FLASH_SIZE_NOT_MATCH` (`Detected size(8192k) smaller than the size in the binary image header(16384k)`) and an assert reboot loop before `app_main()` / `AT+PING` CLI started.

#### 中文

- **统一 8MB Flash 配置（兼容 N8 / N16 主板）**
  - `sdkconfig.defaults` 由 `CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y` 改为 `CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y`；单一固件包同时支持正式量产 **8MB（N8）** 主板、早期 **16MB（N16）** 主板，以及已出厂 16MB 旧设备的 OTA 升级（旧机容量由本地 `bootloader.bin` 决定）。
  - `partitions.csv` 调整为精确 8MB（`0x800000`）布局：`ota_0` `0x20000`（`0x370000`）、`ota_1` `0x390000`（`0x370000`）、`lastfrm` `0x700000`（`0x0F0000`）、`evtlog` `0x7F0000`（`0x010000`）。
  - `tools/flash_release.sh` 同步改为 `--flash_size 8MB` 且 `ota_1` 镜像地址改为 `0x390000`。**产线烧录注意**：须全量烧录新包的 4 个文件，不可用断点续烧跳过旧版 `bootloader.bin` / `partition-table.bin`。
- **移除未使用的 960 KB `FRAME_TEST` 死代码（`main/frame_data.h`、`main/app_epd.h`、`main/app_epd.c`）**
  - 保留 `-Og` 编译优化等级不变，固件体积减少约 960 KB，每个 8MB OTA 槽余量超过 1 MB（>30%）。
- **修复 8MB（N8）量产主板开机断言重启问题**
  - 修复此前 16MB 镜像头在 N8 主板上触发 `ESP_ERR_FLASH_SIZE_NOT_MATCH` 导致卡死在身份绑定（`AT+PING` 无响应）的故障。


## [1.3.19] — 2026-12-28

### Added

- **Direct deep-sleep button hold provisioning (Option 3, `main/main.c`, `main/button.c`).**
  - On deep-sleep wake (`ESP_RST_DEEPSLEEP`), short **MAIN** / **PAGE** press or timer wake remains reconnect-only, and `MAIN+PAGE` power-off remains **MAIN**-wake-only.
  - Sustained **PAGE** hold `>= 2.5s` from wake jumps directly into BLE CT-Prov (cyan); sustained **MAIN** hold `>= 2.5s` jumps directly into SoftAP (blue), skipping STA join and `wakeUrl` fetch.
  - Uses `esp_log_timestamp()` (wall ms since ROM boot instead of `esp_timer`, which lags ~1.06s behind bootloader + PSRAM test), runs early before `last_frame_init()` / `app_epd_init()` / `wifi_open()`, includes 60ms release debounce + 400ms both-key guard, and suppresses gestures via `button_ignore_until_release()` until both keys release.
  - Defers direct wake provisioning via a 250ms one-shot `esp_timer` (`boot_prov`) to `wifi_bg_worker` so `main_task` exits and frees its 8 KB internal DRAM stack before NimBLE + BLE-warm Wi-Fi + `ct_ble` worker start (~8 KB contiguous internal RAM headroom).

### Fixed

- **BLE CT-Prov protocol, radio coex, and cross-chain provisioning hardening (`main/ct_prov.c`, `main/ct_prov_ble.c`, `main/wifi.c`, `main/http.c`, `main/sleep.c`, `main/mqtt.c`).**
  - Validated all Wi-Fi / MQTT sections upfront in `op_config_set()` before mutating Wi-Fi or NVS, with non-blocking rollback on runtime failure (`wifi_sta_disconnect_and_clear()` in BLE, `wifi_sta_reconnect_saved(0)` in SoftAP/LAN).
  - Added PSRAM-preferred `op_scan()` cache (30s TTL, generation invalidation on prov close via `s_scanCacheGen`, and clamped cursor offset preventing 64-bit negative truncation), aborted scans promptly on `WIFI_STA_ABORT_BIT`, and kept default active scan dwell when Bluetooth is enabled (eliminates ESP-IDF BT+Wi-Fi scan warning).
  - Deferred BLE/SoftAP session close until strictly after response transmission (`ct_prov_handle_json_ex()`, `s_postCloseTimer` created upfront in `ct_prov_ble_start()`, cancelled on new write / dequeued job, guarded with `s_linkMux` alongside `s_wifiSavedInSession` / `s_mqttSavedInSession`).
  - Allowed empty encrypted `D2C` GATT read, unblocked `s_ind_done` on disconnect, terminated failed encryption with `BLE_ERR_AUTH_FAIL`, drained `s_job_q` before waiting for `s_worker`, and reset `s_want_up` on start errors.
  - Broke recursive `wifi_softap_open() -> wifi_ble_prov_close() -> wifi_softap_open()` handoff with `s_bleCloseForSoftap`; balanced BT/Wi-Fi coex during BLE STA associate and honored caller timeout; added `ota_busy()` refusal to both `wifi_ble_prov_enter()` and `wifi_softap_open()`; fixed `softap_open_abort()` to restore saved STA and re-arm sleep window via `sleep_on_prov_closed()`.
  - Hardened `http.c` (`calloc` scan buffer, Wi-Fi password length validation, `wifi_ble_prov_busy()`, `s_provActionMux`), `sleep.c` (`prov_window_busy()`), and `mqtt.c` (`mqtt_status_detail()`).
- **Eliminated `ESP_RST_PANIC` when entering BLE during active `wakeUrl` / proxy HTTPS fetch (`main/app_epd.c`, `main/wifi.c`).**
  - Added `net_fetch_aborted()`, `app_epd_net_fetch_busy()`, and `app_epd_wait_net_fetch_idle(8000)` so BLE entry waits for live `esp_http_client`/mbedTLS transfers to unwind cleanly before Wi-Fi teardown (keeping the previous frame intact). On wait timeout (before teardown), `wifi_ble_prov_enter()` resets `s_bleEntering` without prematurely restarting `httpd`/`mqtt`.
- **Expanded `tools/tests/test_firmware_invariants.py` to 98 regression invariants** covering BLE, SoftAP, sleep, EPD, direct wake hold, and post-review fixes.

#### 中文

- **新增深睡长按直进配网（方案 3，`main/main.c`、`main/button.c`）**
  - 深睡唤醒（`ESP_RST_DEEPSLEEP`）下，短按 `MAIN` / `PAGE` 或定时唤醒仍仅重连不自动开配网，`MAIN+PAGE` 关机仍仅支持 `MAIN` 唤醒。
  - 从深睡起持续按住 **`PAGE` ≥ 2.5s** 直接进入 BLE CT-Prov（青灯），持续按住 **`MAIN` ≥ 2.5s** 直接进入 SoftAP（蓝灯），跳过 STA 联网与 `wakeUrl` 拉取。
  - 改用 `esp_log_timestamp()` 计算自 ROM 唤醒的真实耗时（规避 `esp_timer` 约 1.06s 的 bootloader + PSRAM 自检偏移），在 `last_frame_init()` / `app_epd_init()` / `wifi_open()` 之前检测，带 60ms 松手消抖、400ms 双键保护及 `button_ignore_until_release()` 松手前手势屏蔽。
  - 通过 `250ms` 单次定时器 `boot_prov` 投递至 `wifi_bg_worker`，等 `app_main()` 返回并释放 `main_task` 的 8 KB 内部 DRAM 栈后再启动 NimBLE、BLE-warm Wi-Fi 与 `ct_ble` worker（实测剩余约 8 KB 连续内部 RAM）。
- **BLE CT-Prov 与跨链路配网全面加固（`main/ct_prov.c`、`main/ct_prov_ble.c`、`main/wifi.c`、`main/http.c`、`main/sleep.c`、`main/mqtt.c`）**
  - `op_config_set()` 在修改 Wi-Fi / NVS 前完成 Wi-Fi 与 MQTT 全段预校验，失败时采用非阻塞回滚（BLE 下 `wifi_sta_disconnect_and_clear()`，SoftAP/LAN 下 `wifi_sta_reconnect_saved(0)`）。
  - `op_scan()` 增加 PSRAM 优先的分页缓存（30s TTL、`s_scanCacheGen` 代际失效与游标上限钳位防 64 位截断），支持 `WIFI_STA_ABORT_BIT` 快速中止，并保留蓝牙开启时的驱动默认主动扫描 dwell（消除 ESP-IDF 告警）。
  - `session.close` 与配置保存后的关窗严格延后至响应/indication 发送完成后执行；`s_postCloseTimer` 改为启动时一次性创建，会话保存标志统一纳入 `s_linkMux` 保护，新任务出队自动取消待触发定时器。
  - 支持加密空读 `D2C`、断连立即唤醒 `s_ind_done`、加密失败返回 `BLE_ERR_AUTH_FAIL` 断开、停止前排空 `s_job_q`；将 BLE → SoftAP 切换改为迭代 handoff，为 `wifi_ble_prov_enter()` 与 `wifi_softap_open()` 补齐 `ota_busy()` 拒绝保护，修复 `softap_open_abort()` 恢复 STA 与休眠窗口。
  - 同步加固 `http.c`、`sleep.c`、`mqtt.c` 相关跨链路保护。
- **修复 `wakeUrl` / 代理 HTTPS 拉图过程中长按进 BLE 触发 `ESP_RST_PANIC`**
  - 新增 `net_fetch_aborted()` 与 `app_epd_wait_net_fetch_idle(8000)`，确保 Wi-Fi 卸载前安全中止活跃 TLS 请求并保留当前画面；若等待超时（尚未拆 Wi-Fi），不再误调用 `ble_enter_restore()` 重起 `httpd`/`mqtt`。
- **自动化不变量检查扩展至 98 条**（`tools/tests/test_firmware_invariants.py`）。


## [1.3.18] — 2026-12-21

### Added

- **Customizable & resettable SoftAP Wi-Fi password** (SoftAP SSID stays fixed as `EK410_<MAC6>`).
  - Stored in `epcfg/appass` (`main/config.c`); defaults to `12345678` when unset and supports **8–63 printable ASCII** WPA2-PSK passphrases. Stored outside `factory` so physical/Web/UART factory reset always restores `12345678` to prevent lockout.
  - Added SoftAP password section to **System → Security** in the Web UI (`main/www/index.html`) with live status badge (`Default (12345678)` / `Custom`), **Save hotspot password**, and **Reset to 12345678** actions, plus confirmation warning when changing over an active SoftAP link.
  - Extended `POST /api/v1/system/setSecurityParam` & `GET /api/v1/system/getSecurityParam` (`main/http.c`) with `softApPass` / `resetSoftApPass` / `softApPassCustom` / `softApSsid`, scheduling `wifi_softap_reload_bg()` (`WIFI_BG_SOFTAP_RELOAD`) when SoftAP is active.
  - Synchronized e-paper SoftAP setup screen (`canvas_fill_setup_screen()` with dynamic scaling/2-line wrapping up to 63 chars), `getDevInfo`, and UART0 `AT+INFO` (`softApPass`, `softApPassCustom`), without logging plaintext passwords.

### Fixed

- **Post-`display_url` MQTT permanent disconnect (`deferred_heap`) & internal DRAM exhaustion.**
  - Reclaimed **~11.9 KB of contiguous internal DRAM** so `largest_int` stays well above the `8,192 B` MQTT bringup floor even after `display_url`, `proxyImage`, `render_*`, or SoftAP/BLE stop-and-restart cycles:
    - `main/canvas.c`: replaced static `s_qrTemp` + mutex (`4,002 B` internal BSS) with on-demand PSRAM scratch freed immediately after `qrcodegen_encodeText()`.
    - `main/config.c`: moved `s_mqtt_ca` (`3,072 B` internal BSS) to lazy PSRAM allocation (`mqtt_ca_buf_ensure()`).
    - `main/factory_cli.c`: moved `s_rxLine` and `s_cmd` (`776 B` internal BSS) to PSRAM in `factory_cli_start()`.
    - `main/app_epd.c`: tightened `RENDER_TASK_STACK` from `16384` to `12288` (`-4,096 B` contiguous internal RAM; measured hardware peak incl. HTTPS OTA is `3,728 B`, leaving `>8.5 KB` headroom).
- **MQTT bringup kick-drop race & deferral visibility (`main/mqtt.c`).**
  - Fixed a race where `mqtt_start()` dropped kicks when `s_bringupActive` was set, and `mqtt_bringup_step()` returned on `mqtt_restart_blocked()` without arming a safety retry.
  - Added throttled `evtlog` events (`MQTT defer heap ...`, `MQTT defer httpd pause incomplete ...`) so heap-related startup deferrals are visible in field logs.

#### 中文

- **新增配网热点（SoftAP）Wi-Fi 密码网页设置与重置**（热点 SSID 仍固定为 `EK410_<MAC6>`，与机身标签和 BLE 一致）。
  - 密码保存在 `epcfg/appass`（`main/config.c`）：未配置时默认 `12345678`，支持 **8–63 位可打印 ASCII 字符**；独立于 `factory` 命名空间存储，物理按键 / 网页 / 串口恢复出厂设置会自动重置回 `12345678`，避免遗忘密码导致锁死。
  - Web UI **系统 → 安全** 卡片新增配网热点密码设置区（[index.html](main/www/index.html)）：展示当前热点 SSID 与状态（默认 / 已自定义），支持**更新热点密码**与**恢复默认 (12345678)**；若在 SoftAP 连接状态下修改会自动弹窗提示重连并后台重载热点。
  - 扩展 `POST /api/v1/system/setSecurityParam` 与 `GET /api/v1/system/getSecurityParam`（`main/http.c`），同步墨水屏 `SETUP` 配网引导页（`canvas_fill_setup_screen()` 支持长密码自动缩字与两行换行、不与二维码重叠）、`getDevInfo` 与串口 `AT+INFO`，固件日志不打印明文密码。
- **修复 `display_url` 刷图后 MQTT 长期断连（`deferred_heap`）与内部 DRAM 吃紧问题**
  - 将 `canvas.c` 二维码临时缓冲（`4,002 B`）、`config.c` 自定义 CA 缓冲 `s_mqtt_ca`（`3,072 B`）与 `factory_cli.c` 串口行缓冲（`776 B`）移入 PSRAM 按需分配，并将 `RENDER_TASK_STACK` 由 `16384` 优化至 `12288`（`-4,096 B`），共释放约 **11.9 KB** 内部连续 DRAM。
  - 修复 `mqtt.c` 中 `s_bringupActive` 竞态丢踢及启动受阻时未重arm安全定时器的问题，并补充 `evtlog` 节流事件便于现场定位。


## [1.3.17] — 2026-12-18

### Changed

- **Exact STA/base MAC suffix for SoftAP SSID & BLE identity (no `+1`).**
  - Updated `ct_prov_softap_ssid()`, `ct_prov_ble_name()`, and `ct_prov_ble` advertisement `mac3` bytes (`main/ct_prov.c`, `main/ct_prov_ble.c`) to read `ESP_MAC_WIFI_STA` instead of `ESP_MAC_WIFI_SOFTAP`.
  - SoftAP SSID (`EK410_<MAC6>`), BLE advertising name (`EK410-<MAC6>`), and BLE CT-Prov payload now match the exact base / factory-programmed STA MAC suffix 1:1 (without the `+1` SoftAP interface offset). Added invariant check in `tools/tests/test_firmware_invariants.py`.

#### 中文

- **SoftAP SSID 与 BLE 广播名改用设备 STA / 出厂烧录 MAC 后 6 位（取消 `+1` 偏移）**
  - 将 `ct_prov_softap_ssid()`、`ct_prov_ble_name()` 及 BLE 广播载荷中的 `mac3`（`main/ct_prov.c`、`main/ct_prov_ble.c`）统一改为读取 `ESP_MAC_WIFI_STA`，不再加 1。
  - 机身背贴 `MAC`、串口自定义烧录 `mac` 与 `EK410_<MAC6>` / `EK410-<MAC6>` 保持严格 1:1 一致。


## [1.3.16] — 2026-12-18

### Added

- **UART0 factory serial provisioning CLI (`factory_cli` / `factory_cli_parse`).**
  - Added non-blocking `115200 8N1` UART0 listener started early in `app_main()` (before the initial e-paper refresh) replying on stdout with `@EKF <json>\n` without disturbing `ESP_LOG` output.
  - Supports `AT+PING`, `AT+INFO` (`AT+FACTORY?`, `EKF GET`), `AT+FACTORY=key=val,...` and `AT+FACTORY={...}` JSON payload, `AT+FACTORY_RESET` (clearing user config & `lastfrm` while preserving the `factory` NVS namespace), `AT+REBOOT`, and `AT+HELP`; rejects writes to read-only `fwVersion` and invalid/multicast/all-zero MACs.
  - Added host unit suite `tools/tests/test_factory_cli.c` (46 checks) and documented commands in `docs/api.md` / `docs/zh/api.md`.
- **Part number (`pn`), custom base `mac`, and end-to-end factory metadata surfacing.**
  - Extended `factoryInfo_t` (`factory` NVS namespace) and `getDevInfo` / `setFactoryInfo` with `pn` and `customMac` (`mac`, including `mac=CLEAR` reset). When `factory/mac` is set, `config_open()` calls `esp_base_mac_addr_set()` before reading MACs so STA MAC, SoftAP SSID (`EK410_<MAC6>`), and BLE advertising identity (`EK410-<MAC6>`) all derive from the programmed base MAC after reboot while keeping the `EK410` prefix fixed.
  - Displayed `PN` (`sysPnVal`) and `Hardware` (`sysHwVerVal`) in the Web UI System → Device info card (`main/www/index.html` → `main/www_html.h`) and emitted non-empty `sn`, `pn`, `hwVer`, and `hwModel` fields in MQTT telemetry (`main/mqtt.c`).

#### 中文

- **新增 UART0 出厂串口写参命令（`115200 8N1`）**
  - 在 `app_main()` 启动早期开启串口命令监听，回复 `@EKF <json>\n` 且不干扰 `ESP_LOG` 输出；支持 `AT+PING`、`AT+INFO`（`AT+FACTORY?` / `EKF GET`）、`AT+FACTORY=k=v,...` 与 JSON 写参、`AT+FACTORY_RESET`（保留 `factory` 分区）、`AT+REBOOT`、`AT+HELP`，拒绝写只读 `fwVersion` 及非法/全零/组播 MAC。
- **完善 `pn`、自定义 `mac` 与全链路信息展示**
  - `factory` 命名空间、`getDevInfo` / `setFactoryInfo` 新增 `pn` 与自定义 `mac`（支持 `mac=CLEAR`）；设置自定义 `mac` 并重启后，STA MAC、SoftAP SSID（`EK410_<MAC6>`）及 BLE 广播名（`EK410-<MAC6>`）均自动跟随新 MAC，同时保持 `EK410` 前缀不变。
  - Web 控制台「系统 → 设备信息」新增显示 `PN` 与 `硬件版本`，MQTT 遥测在非空时一并上报 `sn`、`pn`、`hwVer`、`hwModel`。


## [1.3.15] — 2026-12-17

### Added

- **First-time SoftAP credential initialization & HTTP Basic Auth (`http_auth`).**
  - No universal default password is shipped: before credentials are set, `POST /api/v1/system/setAuth` is restricted to the physical SoftAP interface (`192.168.4.1`, verified via dual-stack `getsockname()`), while STA/LAN business routes return `403`. SoftAP continues to permit `authStatus`, `setAuth`, `/api/v1/ctprov` (NeoLinker compatibility), `getDevInfo`, and line `setFactoryInfo`.
  - Credentials are stored in `epcfg` NVS as `username` + 16-byte random salt + SHA-256 hash and cached in RAM; once configured, HTTP routes (except `/`, `authStatus`, and SoftAP `ctprov`) require stateless `Authorization: Basic` with constant-time verification and a 10 s `429` lockout after 5 consecutive failures. Physical factory reset (`MAIN+PAGE` 6 s / `BOOT`) clears credentials.
- **Toggleable STA/LAN HTTP interface (`lanHttpEnabled`).**
  - Added `GET /api/v1/system/getSecurityParam`, `POST /api/v1/system/setSecurityParam`, MQTT downlink `set_security` (`{"lanHttpEnabled":bool}`), and `lanHttpEnabled` / `authConfigured` fields on `getDevInfo` and MQTT telemetry.
  - When `lanHttpEnabled` is `false`, port 80 `httpd` runs only during physical SoftAP windows; `wifi_httpd_wanted()` gates all `httpd` start/resume/retry/watchdog paths, `IP_EVENT_STA_GOT_IP` calls `ota_selfcheck(false)` + `mqtt_start()` directly, and `sleep.c` `wake_window_sec()` does not stretch the wake window to 600 s.
- **Web console auth gate, Security card & English-first defaults.**
  - Embedded SPA (`main/www/index.html`) probes `authStatus` on boot to guide SoftAP first-time setup, STA setup-required notice, LAN-disabled notice, or login; attaches `Authorization: Basic` across all fetch/XHR calls (including `fetch` + Blob `eventLog` download) and adds a System → Security card.
  - Replaced all static HTML Chinese defaults with `I18N.en`, put `English | 中文` selector order first, tightened `lang` fallback to `'en'`, ran `applyI18n()` before `checkAuthAndBoot()`, and added untranslated-CJK checks in `tools/tests/test_web.py`.
- **Host tests.** Added `mqtt_ack_q` (25 checks) and `http_auth` (46 checks) C unit suites, English-default checks in `test_web.py`, and 9 new checks (67 total) in `tools/tests/test_firmware_invariants.py`.

### Changed

- **Proportional Inter Medium Latin typography & Western European charset (`font_latin`).**
  - Replaced the 8×16 monospace ASCII bitmap (`font8x16.h` / `tools/gen_font.py`, Noto Sans Mono) with proportional **Inter Medium** (SIL OFL 1.1) via `tools/gen_font_latin.py` → `main/font_latin.{h,c}` (204 glyphs: ASCII `0x20..0x7E`, Latin-1 Supplement `0xA0..0xFF` excluding soft hyphen, plus `€ – — ‘ ’ “ ” • … ™ ← ↑ → ↓`).
  - Hybrid Flash-resident renderer (`0 B` RAM): 4 native hinted 1-bit bitmap tiers for `scale = 1..4` (16–64 px) and an 8-bit SDF bilinear tier for `scale = 5..13` (80–208 px), preserving `16 * scale` line height and mixed CJK (`font_hz16`) baseline alignment.
  - Updated `canvas.c` (`text_cell_t`, word-wrap, SoftAP setup layout) and `app_epd.c` (`epd_boot_screen` routed via `canvas_fill_boot_screen()`), synced the Web console canvas preview (`Inter`, 500 weight) and symbol preservation in `main/www/index.html` → `main/www_html.h`, and expanded `tools/tests/test_fonts.py` and `tools/tests/test_canvas.c`.

### Fixed

- **BLE CT-Prov model code collision & pairing out-of-sync errors.**
  - Changed `CT_PROV_MODEL_CODE` in `main/ct_prov.h` from `0x03` (colliding with NE503) to `0x04`.
  - Switched `ct_prov_ble_start()` to non-bonding ephemeral LE Secure Connections (`sm_bonding = 0`, `sm_sc = 1`, zero key distribution) and cleared legacy `nimble_bond` records via `ble_store_clear()` while keeping GATT read/write link encryption intact.
- **Deliver MQTT completion `cmd_ack` reliably after panel refresh (`display_url`, `clear`, `render_text`, `render_canvas`).**
  - Added bounded offline completion ACK buffer (`main/mqtt_ack_q.c`, 4 entries, 300 s TTL, drop-oldest on overflow; cleared on broker change) so `mqtt_publish_cmd_ack()` queues completions whenever MQTT is paused/disconnected during URL TLS fetch or panel refresh and `mqtt_flush_pending_acks()` flushes them immediately after `MQTT_EVENT_CONNECTED` subscribes and publishes `online`.
  - `render_task()` kicks/restores MQTT right after clearing `s_displayBusy = false`, and `sleep_go_task()` waits up to 10 s for `mqtt_has_pending_ack()` to drain before stopping Wi-Fi in `cycle` mode.
- **Web Console Overview partition & Editor E-ink 6 swatch preview.** Populated the Overview `Partition` field (`ovPartVal`) from `getDevInfo.otaPartition` and fixed swapped `red` / `yellow` palette indices in `layerInk()` under `E-ink 6` preview.

### 中文

- **新增首次 SoftAP 初始化设密与 HTTP Basic Auth 鉴权（`http_auth`）。**
  - 设备出厂不预置通用默认密码：未设密前仅允许在物理 SoftAP（`192.168.4.1`，经双栈 `getsockname()` 判定网卡）完成 `setAuth` 初始化，STA 局域网业务接口一律返回 `403`；SoftAP 同时保留 `authStatus`、`setAuth`、NeoLinker `ctprov`、`getDevInfo` 与产线 `setFactoryInfo` 放行。
  - 账号凭据以随机盐 + SHA-256 哈希存入 `epcfg` NVS 并缓存于 RAM；设密后除 `/`、`authStatus` 与 SoftAP 下 `ctprov` 外均校验无状态 `Authorization: Basic`，连续失败 5 次触发 10 秒 `429` 冷却，物理恢复出厂同步清除凭据。
- **支持关闭 STA 局域网 HTTP 入口（`lanHttpEnabled`）。**
  - 新增 `getSecurityParam` / `setSecurityParam`、MQTT 下行指令 `set_security`（`{"lanHttpEnabled":bool}`），并在 `getDevInfo` 与 MQTT 遥测暴露 `lanHttpEnabled` / `authConfigured`。
  - 关闭后仅物理开 SoftAP 期间启动 `httpd`，`wifi_httpd_wanted()` 统一门控 `httpd` 启停与看门狗，`GOT_IP` 直接执行 `ota_selfcheck(false)` + `mqtt_start()`，且 `wake_window_sec()` 不误拉长至 600 秒。
- **Web 控制台新增登录/初始化门禁、「安全」配置卡片并默认英文首屏**：静态 HTML 正文全量切为英文、`English` 优先展示、`applyI18n()` 提前至启动检测前执行；全量请求及日志下载自动携带认证头，新增 `mqtt_ack_q`、`http_auth` 主机单测、`test_web.py` 英文默认回归检查与 9 条固件不变量（共 67 项）。
- **升级英文字体为 Inter Medium 比例字体并扩展西欧字符集（`font_latin`）**：以 `tools/gen_font_latin.py` → `main/font_latin.{h,c}` 替换原 8×16 等宽 ASCII 字库（`font8x16.h`），内嵌 204 个 SIL OFL 1.1 Inter Medium 字模（标准 ASCII + Latin-1 西欧字母/符号 + `€ – — ‘ ’ “ ” • … ™ ← ↑ → ↓`）；`scale = 1..4` 采用 4 级原生点阵、`scale = 5..13` 采用 8-bit SDF 定点双线性插值（0 额外 RAM，保持与中文字库 `font_hz16` 基线对齐），同步 `epd_boot_screen` 走画布排版、更新 Web 控制台画布预览字体与符号保留，并补齐 `test_fonts.py` / `test_canvas.c` 回归用例。
- **修复 BLE CT-Prov 型号撞号与配对缓存不同步问题**：将 `CT_PROV_MODEL_CODE` 从 `0x03`（与 NE503 冲突）改为 `0x04`，并将 BLE 配网切换为无持久绑定的临时 LE Secure Connections 加密（`sm_bonding = 0` + 零密钥分发 + `ble_store_clear()`），保留 GATT 链路加密同时杜绝恢复出厂/换主机导致的配对密钥失步。
- **修复刷屏暂停 MQTT 后完成 `cmd_ack` 丢失的问题。**
  - 新增 `mqtt_ack_q` 4 槽位断线缓发队列（300 秒 TTL、满队列覆写最旧项、更换 Broker 清空），在 `MQTT_EVENT_CONNECTED` 订阅上线后立即补发；`render_task()` 清 `s_displayBusy` 后立刻触发 MQTT 恢复，`sleep_go_task()` 深睡前最多等待 10 秒待 `mqtt_has_pending_ack()` 发完再断网。
- **修复 Web 控制台 Overview 分区显示与 Editor 预览色序**：Overview 概览页补齐 `Partition` 字段填充（`ovPartVal`），修正 Editor `E-ink 6` 预览中 `layerInk()` 红/黄调色板索引写反的问题。


## [1.3.14] — 2026-12-04

### Fixed

- **Eliminate duplicate panel refresh on deep-sleep wake & pre-panel URL failures.**
  - On `ESP_RST_DEEPSLEEP` wake with a valid persisted `last_frame`, `app_main()` calls `app_epd_boot_keep_bistable()` instead of re-painting the previous frame synchronously before Wi-Fi (~46 s and half the wake power saved; cold power-on/reset and missing-frame fallback unchanged).
  - Track `s_urlTouchedPanel` in `epd_url_frame()` so failed `display_url` / `wakeUrl` fetches before any panel SPI transfer keep the intact bistable image without triggering a redundant `panel_replay_last_frame()` refresh.

### Changed

- **Standardized flat release bundle & expanded invariants.** `tools/build_release.sh` now outputs `dist/ek410-v<VERSION>.zip` containing flat `bootloader.bin`, `partition-table.bin`, `ota_data_initial.bin`, and `ek410.bin` alongside `dist/ek410.bin`; `tools/tests/test_firmware_invariants.py` expanded to 58 checks.

### 中文

- **消除深睡唤醒及 URL 下载失败后的冗余二次刷屏。**
  - 深睡唤醒（`ESP_RST_DEEPSLEEP`）且 Flash 存在有效 `last_frame` 时，`app_main()` 调用 `app_epd_boot_keep_bistable()` 保留墨水屏双稳态现有画面并恢复内容状态，跳过连 Wi-Fi 前约 46 秒的开机旧图重刷，直接联网拉取 `wakeUrl` 新图（冷上电/异常复位/无缓存时行为不变）。
  - 在 `epd_url_frame()` 中记录 `s_urlTouchedPanel`：若 `display_url` / `wakeUrl` 在写入屏幕前即因网络或解码失败退出且屏上有有效画面，则直接保留原图，不再冗余触发一次 ~46 秒的 `panel_replay_last_frame()` 重刷。
- **发布包格式标准化与测试扩展。** `tools/build_release.sh` 默认打出根目录扁平含 4 个镜像的 `dist/ek410-v<VERSION>.zip`；源码不变量检查扩展至 58 项。


## [1.3.13] — 2026-12-02

### Fixed

- **MQTT reconnect, bringup, and web UI state handoff.**
  - MQTT reconnect yields to active HTTP/panel/OTA work while keeping a retry queued via `s_reconnPending` moved off `esp_timer` onto `mqtt_bringup_task`. `mqtt_stop()` releases `g_MQ.mutex` before `esp_mqtt_client_stop()`/`destroy()` to eliminate AB-BA callback deadlocks, and `testMqtt` bypasses `http_session_busy()` while probing so LAN self-tests do not deadlock.
  - Added `s_bringupActive` serialization in `mqtt_bringup_task()` plus 5 s / 10 s backoff when paused `httpd` still leaves `largest_int` fragmented, preventing 11 ms `httpd` pause/resume thrash after BLE exit; `mqtt_bringup_step()` also pauses idle `httpd` when `largest_int < stack + 10240` (`internal_heap_needs_coalesce()`, bypassed during `testMqtt` probes) so MQTT bring-up after bulk uploads keeps `>= 10 KB` internal headroom, and `wifi_ble_prov_close()` starts lean `wifi_driver_ensure()` before `http_server_start()` (matching cold boot) so exiting BLE does not split internal RAM to `8704 B`.
  - `set_mqtt_param_handle()` schedules `mqtt_kick_start_retry(200)` after closing its response socket instead of colliding with `s_httpActive`, `http_session_busy()` tracks active in-flight HTTP handlers via `http_dispatch_wrapper()` instead of open TCP sockets (so idle HTTP/1.1 browser keep-alive sockets never starve MQTT startup/reconnect), `mqtt_status_detail()` reports `connecting` during `s_bringupPending`/`s_bringupActive`/armed startup, compares `caPem` content against `cfg_mqtt_ca_pem()` so submitting an unchanged empty `caPem` keeps a live MQTT connection instead of tearing it down, and moves its two `mqttAttr_t` structs to heap (~560 B `httpd` stack saved); the web UI's LAN MQTT test now uses the same clean-form fast path and LAN-specific busy copy.
  - `mqtt_event_handler()` now ignores events once `s_stopping` is set or `g_MQ.client` is cleared/stale, preventing `esp_mqtt_client_subscribe(NULL, ...)` from falsely latching `s_subRefused`, and `ct_prov.c` `apply_mqtt_section()` always calls `mqtt_restore_after_temp_stop()` when STA is connected so `enable: false -> true` re-arms MQTT (while heap-allocating `mqttAttr_t` and `mqtt_ca_load_from_nvs()`'s 3 KB CA scratch buffer, sizing `httpd` stack to `4608` B so `httpd` fits beside MQTT in secondary internal RAM after BLE exit, and tuning `mqtt_up`/`mqtt_cmd`/`led` stacks to `4096`/`4608`/`1536`).
- **Web console HTTP socket leak & overview preview dedup.** `http_on_close()` now calls `close(sockfd)` (matching ESP-IDF `close_fn` ownership so `CONFIG_LWIP_MAX_SOCKETS` never leaks out), `send_err()` escapes error strings with `cJSON`, oversized factory fields are rejected before `strlcpy`, `display_upload_frame_handle()` and `display_last_frame_handle()` mark `http_bulk_begin()`/`http_bulk_end()`, hold `wifi_throughput_boost(true)` across 960 KB transfers/refreshes, arm `wifi_radio_awake_kick()` before unboosting, and flush `send_json()` before `http_bulk_end()`/`mqtt_start()`, while `mqtt_publish_telemetry()` defers its 160 KB `frame_preview_b64` attachment while `http_bulk_busy()` (preventing MQTT TX from colliding with 960 KB HTTP transfers over the 6 Wi-Fi TX buffers), `wifi_ps_apply()` keeps `WIFI_PS_NONE` (modem sleep disabled) in `POWER_MODE_ALWAYS` so always-on units do not go deaf after 30 s idle while battery modes still re-enter `WIFI_PS_MIN_MODEM`, `uploadPanelCanvas()` aborts in-flight `lastFrame` downloads, pauses polling, and recovers/auto-retries on transient resets, and `scheduleOverviewPanelRefresh()` deduplicates background `lastFrame` fetches by `seq:crc32`.
- **Display, dither, decoder, and canvas hardening.**
  - Fixed EXIF `flip_x` Gray-code transform, bilinear `locate()` border clamping, and invalid `step_y` rejection in `img_dither.c`; upgraded both firmware `img_dither.c` and Web Console (`ditherE6Buffer` + `tools/frame_convert.py`) to a chroma-weighted (`wC=12`) 5-bit (32³) perceptual OKLab LUT with calibrated neutral-endpoint ink targets (`E6_QUANT`), grey-protected chroma boost, and luminance/chroma-damped error diffusion (eliminating green-tinted blue skies, rainbow confetti in mid-greys, and hard grey seam artifacts), added selectable **Floyd-Steinberg / Atkinson** dither and **Natural / Vivid / Crisp** tone presets in the Web Image panel as well as per-layer **Cover/Contain/Fill**, dither, and tone controls (with per-layer dithering that keeps overlaid text/QR/shapes crisp) in the Canvas Editor, fixed Overview ("Current panel") & Display stage horizontal/vertical aspect sizing + added a compact Overview orientation switcher backed by cached 960 KB frame data for instant rotation without re-downloading, and overlapped `last_frame` Flash persistence (~5 s) inside `epdDisplayWithWork()`'s 43.8 s `DRF` busy window while batching `stream_native_frame()` SPI transfers in 8 KB `CHUNK_SIZE` chunks (`uploadFrame` ~53 s → ~48 s); added `test_exif_pillow.py` against Pillow `ImageOps.exif_transpose()`.
  - Hardened `utf8_decode()` (continuation bytes, overlong, surrogates, `> 0x10FFFF`) and `qr_pixel()` negative-offset quiet-zone truncation in `canvas.c`; kicked WDT before PNG row skips, handled non-EXIF `APP1` segments and skipped `0xC4`/`0xC8`/`0xCC` markers in `img_decode.c`; skipped `DRF`/`waitBusyHigh` cascade on `PON`/`POF` timeouts in `epd709.c`; fixed DMA buffer separation and overflow/overlap guards in `comm.c` / `app_epd.c`.
- **Flash persistence, security, power, and Wi-Fi / BLE / CT-Prov state machines.**
  - Protected `last_frame` metadata/epoch synchronization, switched its 1 MB Flash erase/write to 64 KB/32 KB yielding chunks so single-core Wi-Fi services beacons without `reason=200`, and validated body CRC32 before publishing; fixed `evtlog` header/slice write ordering, non-0xFF power-loss tail recovery, and 7-day pruning with relative `T+0` lines; synchronized `config.c` factory/CA/power updates.
  - Blocked IPv6 unspecified (`::`), multicast (`ff00::/8`), site-local (`fec0::/10`), NAT64 (`64:ff9b::/96`), and IPv4-compatible (`::a.b.c.d`) addresses in `url_guard.c`; added `url_guard_allow_lan()` for intranet/self-hosted NeoMind display fetches (`displayUrl` / `wakeUrl` / `proxyImage` allow RFC1918 / CGNAT / IPv6 ULA while keeping loopback/link-local/metadata/OTA strictly blocked) and enabled segmented 960,000 B `image/x-ek410-raw` support in `proxyImage` and Web Console URL preview/lossless push; tracked `s_otaRebooting` in `ota_busy()`.
  - Hardened `sleep.c` timer/supersede/MQTT restore paths, routed `MAIN+PAGE` power-off through `prov_worker`, serialized `wifi.c` SoftAP/BLE state transitions (`s_provStateMu` / `WIFI_STA_ABORT_BIT` / scan vs connect isolation), and hardened `ct_prov_frag` / `ct_prov_ble` / `ct_prov` streaming fragmentation, overflow checks, and GATT indication/encryption verification.
- **Cross-platform builds & expanded host test suite.** Standardized `#include "epd709.h"` casing across `main/*.c`, replaced ephemeral HTTP SoftAP/BLE deferred tasks (`ble_on`/`ble_off`/`ap_on`/`ap_off`) in `main/http.c` with `esp_timer` + static `wifi_bg` dispatch to prevent internal RAM fragmentation across provisioning transitions, and expanded `tools/run_host_tests.py` to 18 suites (adding `ct_prov_frag`, `url_guard`, `canvas`, `test_exif_pillow.py`, and 56 checks in `test_firmware_invariants.py`).

### 中文

- **MQTT 重连调度、建连防抖与前后端状态衔接。**
  - MQTT 重连向 HTTP、刷屏与 OTA 让路，并借助 `s_reconnPending` 将阻塞重连从 `esp_timer` 迁回工作线程；`mqtt_stop()` 在释放 `g_MQ.mutex` 后再停止/销毁客户端消除互锁，`testMqtt` 探针绕过自身 HTTP 会话忙判避免自死锁。
  - 在 `mqtt_bringup_task()` 中增加 `s_bringupActive` 串行保护，并在暂停 `httpd` 后堆仍碎片化时拉长退避（STA 10 秒 / SoftAP 5 秒），彻底解决 BLE 退出后 `httpd` 频繁停机循环；`mqtt_bringup_step()` 在非 `testMqtt` 探针且 `largest_int < stack + 10240` 时短暂暂停空闲 `httpd` 合并碎片（确保推图重启 MQTT 后保留充足内部连续内存），同时 `wifi_ble_prov_close()` 改为先启动精简 Wi-Fi 驱动再起 `httpd` 避免离开 BLE 后内部最大块被切分至 `8704 B`；`setMqttParam` 改为响应发出后再触发连接（~0.24 秒起客户端），`http_session_busy()` 通过 `http_dispatch_wrapper()` 仅统计在途 HTTP 请求句柄（`s_httpActive`）而非 TCP 连接数，彻底消除浏览器 HTTP/1.1 Keep-Alive 空闲连接长期饿死 MQTT 启动/重连的问题；`mqttReason` 在建连窗口不再短暂闪回 `disconnected`，`caPem` 改为内容比对避免默认空串误触发 `keep_live` 断线重连，并将 `set_mqtt_param_handle()` 两个大结构体迁至堆上，释放约 560 字节 `httpd` 栈空间；网页端局域网测试新增未改动秒判通道并区分局域网提示文案；`mqtt_event_handler()` 在停止阶段屏蔽回调避免误置 `s_subRefused`，且 `ct_prov.c` 的 `apply_mqtt_section()` 在 STA 已连接时始终恢复 MQTT 启动。
- **Web 控制台 Socket 泄漏修复与概览预览去重。** 在 `http_on_close()` 补全 `close(sockfd)` 修复 ESP-IDF `close_fn` 委托关闭导致的 lwIP Socket 泄漏；`send_err()` 改用 `cJSON` 转义、校验 `setFactoryInfo` 字段长度；前端 `scheduleOverviewPanelRefresh()` 按页面可见性与 `seq:crc32` 去重避免重复拉取 960 KB 整帧。
- **显示、抖动、解码与画布加固。** 修复 `img_dither.c` EXIF 镜像格雷码与双线性边界、`canvas.c` UTF-8 续字节/越界及 QR 静默区负坐标截断、`img_decode.c` PNG 看门狗喂狗与非 EXIF `APP1`/Huffman 标记处理、`epd709.c` 超时级联卡顿及 `comm.c` / `app_epd.c` DMA/内存搬移防护；固件 `img_dither.c` 与网页端 `ditherE6Buffer`（含 `tools/frame_convert.py`）同步升级为色度加权（`wC=12`）5-bit（32³）OKLab 查找表、校准中性黑白端点的目标色板（`E6_QUANT`）与色度阻尼误差扩散（消除蓝天偏绿、中灰五彩噪点与灰度边界断层），网页端图像面板与画布编辑器图片图层均已支持 **铺满裁切 / 完整显示 / 拉伸**、**Floyd-Steinberg / Atkinson** 算法与 **自然 / 鲜艳 / 文档** 风格切换（编辑器按图片图层独立抖动并保持叠加文字、二维码与色块锐利）；同时修复概览页“当前画面”与显示页横竖屏容器尺寸/比例自适应并在“当前画面”标题栏加入横竖切换开关（复用本地已缓存 960 KB 帧零网络开销即时重绘）；并通过 `epdDisplayWithWork()` 将约 5 秒 `last_frame` Flash 擦写及预览生成与约 43.8 秒 `DRF` 物理刷屏并行隐藏、同时将 `stream_native_frame()` 改为 `8 KB` 批量 SPI 发送（`uploadFrame` 总耗时 ~53 s 降至 ~48 s）。
- **Flash 持久层、安全与低功耗/配网状态机加固。** `last_frame` 增加 CRC32 与 epoch 同步校验，并将 1 MB 分区擦写改为 64 KB/32 KB 分段让出 CPU 调度避免单核阻塞 Wi-Fi 信标引发 `reason=200`；`evtlog` 修正扇区写序、掉电尾检测恢复与 7 天日志清理；`url_guard.c` 补全 IPv6 `::` / 组播 / `fec0::/10` / NAT64 / IPv4 兼容地址拦截并新增 `url_guard_allow_lan()`，使 `displayUrl` / `wakeUrl` / `proxyImage` 支持内网私网地址（如局域网 NeoMind 快照 URL）同时继续封锁回环/链路本地/OTA 内网跳转，`proxyImage` 与网页控制台 URL 同步支持分段拉取、预览与无损直推 960 KB `image/x-ek410-raw` 原生帧；收口 `sleep.c`、`button.c`、`led.c`、`board_ioext.c`、`wifi.c` 与 `ct_prov*` 并发竞态、队列排空与分片溢出校验。
- **跨平台头文件与主机回归扩展。** 统一 `main/*.c` 中的 `#include "epd709.h"` 大小写，将 `main/http.c` 中临时创建的 4–10 KB 配网延时任务（`ble_on`/`ble_off`/`ap_on`/`ap_off`）替换为 `esp_timer` + 静态 `wifi_bg` 派发以消除 BLE/SoftAP 切换时的内部内存碎片，`display_upload_frame_handle()` 与 `display_last_frame_handle()` 在 960 KB 收发刷屏期间标记 `http_bulk_begin()`/`http_bulk_end()` 并全程持有 `wifi_throughput_boost(true)`，释放前先触发 `wifi_radio_awake_kick()` 并在响应 `send_json()` 发出后再恢复 `mqtt_start()`，`mqtt_publish_telemetry()` 在 `http_bulk_busy()` 期间顺延 160 KB 遥测缩略图避免与 960 KB HTTP 传输争抢 6 个 Wi-Fi 发送缓冲，`wifi_ps_apply()` 在常供电模式（`POWER_MODE_ALWAYS`）下保持 `WIFI_PS_NONE` 禁用调制解调器休眠以防闲置 30 秒后射频失联（电池周期/休眠模式仍保留 30 秒闲置后进入 `WIFI_PS_MIN_MODEM`），网页端上传前主动中止在途 `lastFrame` 流、暂停状态轮询并支持瞬断恢复/自动重试，`httpd` 任务栈优化至 `4608 B` 且将 `mqtt_ca_load_from_nvs()` 3 KB 临时缓冲由栈迁至堆以保障 BLE 退出后内部连续堆余量，主机测试脚本扩展至 18 项（含 `ct_prov_frag`、`url_guard`、`canvas`、`test_exif_pillow.py` 与 56 条源码不变量检查）。


## [1.3.12] — 2026-12-01

### Added

- **Line-burned factory identity (SN / hw).** NVS namespace `factory` holds `sn`, `hwVer`, `hwModel`, `country`. Survives `setDevFactory` / BOOT / MAIN+PAGE factory reset. `POST /api/v1/system/setFactoryInfo` writes them; `getDevInfo` and MQTT telemetry expose `sn` (and the hw fields on getDevInfo). SN is write-once; SoftAP + `overwrite:true` replaces it for rework. CT-Prov `serial_number` prefers factory SN when set.

### Fixed

- **Hibernate could stay awake after the return-to-sleep timer fired, a downlink arrived, or the first online "hibernate" entry aborted.** The one-shot left `s_armed` set; pending was cleared when the entry task was only spawned; `sleep_kick()` cancelled hibernate instead of restarting the window; an online hibernate/sleep command did not latch a retry. A mode change to CYCLE or always during the panel wait now supersedes an in-flight entry (power-off still proceeds).
- **Soft grey lock turned cream fur and muted foliage into grey blotches.** The 32–64 soft zone (meant for warm plastic shade) is removed. Grey is hard lock only: channels less than 32 apart → black/white. Plastic white shade may read orange again.
- **SoftAP console dither is back to 1.3.11 (no grey rule).** The page push path no longer applies spread-32 / paper-white 205; cream fur and light backgrounds dither with all six inks again. Device URL decode still uses `img_dither.c` grey lock.
- **Display content preview stretched in some browsers (esp. portrait).** The stage frame kept a fixed panel aspect and sizes from the limiting side of the bezel; canvas uses `object-fit: contain`. Overview panel preview follows the same rule.
- **The console took minutes, or never arrived, a few minutes into a boot**
  (found on hardware on 1.3.11, 2026-11-30: after a MAIN+PAGE power-off and a
  MAIN wake the page would load but a picture push never came through, while
  a Markdown push was quick). Two things, and only the first one is fixed
  here.
  1. *Power save made every round trip wait for a beacon.* In
     `WIFI_PS_MIN_MODEM` the station listens around each beacon only, and on
     the bench cell (AP `Camthink_hi`, 2.4 GHz channel 8, beacon interval
     102.4 ms, DTIM 1) that was exactly what the measurements showed: ping
     to the unit 105–120 ms on 8 of 8 packets (standard deviation 4.7 ms) —
     the beacon interval — where 5–25 ms right after a reconnect and 5–57 ms
     on a 1.3.10 unit on the same AP at the same moments; the 75 KB console
     page took 3–78 s (`httpd_sock_err: error in send : 11`, the socket full
     for 30 s); a 960000-byte `uploadFrame` from the browser stalled until
     the browser gave up (`recv : 11`, then `recv : 104`). A Markdown push is
     a few KB of `renderCanvas`, so it looked like "only pictures fail". Same
     unit, power save off for 100 s (a URL fetch the server kept trickling):
     ping min 3.7–10.9 ms, average 6.7–14.5 ms, page 0.26–0.69 s on 7
     samples; power save back on: good for 70 s, then minimum 26–37 ms and
     rising. Ruled out on the way: the broker (the same with it up), the
     Mac/AP leg, RF calibration after a deep-sleep wake (second power-off and
     wake without calibration storage: as slow; that change was reverted), a
     difference between 1.3.10 and 1.3.11 in the power-save setting (none —
     the same two `esp_wifi_set_ps` calls), a weak signal (RSSI −40…−52 dBm,
     SNR 43–52 dB at every association).
  2. *The bench unit has periods in which it receives nothing at all — not
     fixed, and not a firmware setting.* With power save off and a small
     request every 10 s (serial: `Set ps type: 0`), it was fine for 80 s
     (ping min 6–13 ms, requests 0.08 s), then stopped answering; 60 s later
     the driver logged `bcn_timeout` (no beacon for 25 s) and reconnected
     (`sta disconnected reason=200`), after which it was fine again for a
     while. The same happened all afternoon: good for 1–2 minutes after
     every (re)connect, then deaf for a minute or so, with or without power
     save. In such a period the first console request does not reach the
     unit at all (122 s, client timeout) — so the fix below makes the console
     quick **while the unit is reachable**; it does not make this unit
     reachable. A 1.3.10 unit on the same AP was fine throughout. Still open
     on the bench: antenna, position, the nine NE301 hotspots within a metre
     of it, the AP's handling of this station. In the evening, with the
     broker reachable and the log throttle below in (`b6129686a5b8`), two
     runs in which the unit was left alone — 17 and 16 minutes — stayed
     reachable throughout: the power-save pattern (ping minimum 50–65 ms)
     but no deaf minute and no beacon timeout. Whether the broker or the
     time of day made the difference is not known.

  *The fix.* The radio stays awake while something talks to the unit.
  `wifi_radio_awake_kick()` turns power save off and keeps it off for 30 s
  (`WIFI_AWAKE_HOLD_US`) after the latest call, then puts it back. Called
  for every console request (`httpd` `open_fn`; keep-alive is off, so that is
  before the first byte of each request is read), each chunk of an
  `uploadFrame` or a firmware upload, a URL fetch and an OTA download (the
  former `throughput boost`, now one state machine that re-applies the
  setting after every `esp_wifi_start()`), a telemetry publish over 16 KB
  (the 160 KB preview) and every downlink command. Idle behaviour is
  unchanged: power save is back 30 s after the last request.

  On hardware (image sha256 prefix `8df58de37634`, one bench unit): the serial
  log shows `power save off (traffic)` on every first request and `power
  save on` 30.0 s after the last one, as designed. With the console in use
  right after boot: page 2.51 s (the first one), then 0.90 and 0.78 s;
  `getDevInfo` 0.09 s. **Not shown on this unit:** a quick console after
  idle — the unit was deaf after the 5 idle minutes of the check and the
  first page timed out (see 2). `tools/fix_verification.py --radio-awake`
  (opt-in via `qa_gate.py --radio-awake`; not in the default candidate gate
  until it passes on a stable unit) idles for 120 s and then requires the
  first page in ≤ 8 s, the next three in ≤ 2 s each and a 960000-byte
  `uploadFrame` in ≤ 150 s including the refresh; unreachable-after-idle
  (no ICMP) is SKIPPED. It has **not** been seen to pass on any unit yet.
  `wifi_ps_apply()` serializes decide → `esp_wifi_set_ps` → `s_psCur` on a
  mutex so a timer expiry and a kick cannot leave the hold set while the
  driver is back in `MIN_MODEM`.

- **A broker that stays away wrote one event every 5 s.** Errors were
  already rate-limited (one line per 5 min for an unchanged error), but the
  `disconnected` line that followed each throttled error was not: with the
  broker down the 48 KB event log held nothing else after an hour, and
  sector 0 of the log partition was erased every 8 lines (about 2000 times a
  day). Now one `disconnected` per outage, then at most every five minutes,
  as `still away after N attempts`.

- **A full event log was erased and rewritten for every single event.**
  Compaction kept the last 48 KB, so at the cap the next line did not fit
  and the event after it compacted again — read 48 KB, erase all 64 KB,
  write 48 KB. Together with the flood above (one line every 5 s) that was
  17,280 full erases a day: one sector's 100,000 erase cycles in five days,
  with interrupts off each time. The bench unit was in this state from
  16:40 to 17:21 on 2026-11-30 (its log was full at boot). Now a compaction
  leaves a quarter of the cap free (205 lines of 60 bytes before the next
  one) and runs at most once in half an hour; events that arrive while the
  log is full again are counted, not written, and one line then says how
  many. The header sector is still rewritten every 8 events when events are
  rare, at most every five minutes under a flood; lines written in between
  are recovered at boot (`recover_length()`, as after a power loss). With
  the MQTT throttle above (one line every five minutes), a broker that stays
  away rewrites the header sector about once every eight lines (~36 times a
  day) and full-partition erases at most once per half hour when the log is
  already at the cap — not 17,280 full erases a day. A drop-note that leaves
  no room for the original line still honours the compact cooldown. The
  compaction path itself was not exercised on hardware — the bench unit's
  log was at 30 KB.

### 中文

- **休眠模式会一直醒着：返回睡眠的计时响过、来一条下行、或第一次在线切到休眠却没睡成。** 一次性定时器响过仍把 `s_armed` 留成真；推迟标志在入口任务刚创建时就被清掉；下行 `sleep_kick()` 直接取消休眠窗口；在线的休眠/立即睡没有留下重试标志。面板等待期间改成周期或常开，会取消这次尚未断电的进入（按键关机仍然继续）。
- **软灰锁把奶油色毛和虚化树叶打成灰斑。** 撤掉 32–64 软区（原先为了压塑料白阴影发橙）。灰只走硬锁：通道差小于 32 才黑白。塑料白阴影可能再次发橙。
- **SoftAP 控制台抖动回到 1.3.11（无灰规则）。** 网页推图不再用灰锁 32 / 纸白 205；奶油毛和浅背景重新走六色。设备 URL 解码仍用 `img_dither.c` 的灰锁。
- **显示页内容预览在部分浏览器会变形（竖屏尤甚）。** 预览框锁定面板比例，按外框限制边缩放；画布 `object-fit: contain`。概览当前屏预览同样处理。
- **产线出厂身份（SN / 硬件字段）。** NVS 命名空间 `factory` 存 `sn`、`hwVer`、`hwModel`、`country`；恢复出厂不清。`POST /api/v1/system/setFactoryInfo` 写入；`getDevInfo` 与 MQTT 遥测可读 `sn`。SN 只写一次；SoftAP 开启且 `overwrite:true` 可改写。CT-Prov 的 `serial_number` 优先用出厂 SN。
- **开机几分钟后，网页控制台要等几分钟、或者根本打不开/传不进**（1.3.11 真机发现，2026-11-30：MAIN+PAGE 关机、MAIN 唤醒后页面能打开但推图片到不了设备，而推 Markdown 很快）。是两件事叠在一起，这里只修了第一件。
  1. *省电模式让每个网络往返都等一个 beacon。* `WIFI_PS_MIN_MODEM` 下设备只在每个 beacon 前后收听，台架这个蜂窝（AP `Camthink_hi`，2.4 GHz 信道 8，beacon 间隔 102.4 ms，DTIM 1）上量到的正是这样：ping 台架机 8 次全在 105–120 ms（标准差 4.7 ms）——就是 beacon 间隔；而重连后的头一两分钟、以及同一 AP 旁 1.3.10 的那台，同时刻 ping 最小 5–57 ms。75 KB 的控制台首页要 3–78 秒（串口 `error in send : 11`，发送缓冲满 30 秒）；浏览器上传 960000 字节的 `uploadFrame` 卡到浏览器自己放弃（`recv : 11`，随后 `recv : 104`）。Markdown 推送只是几 KB 的 `renderCanvas`，所以看起来像「只有传图不行」。同一台设备，借一次取图把省电关掉 100 秒：7 次采样 ping 最小 3.7–10.9 ms、平均 6.7–14.5 ms，首页 0.26–0.69 秒；省电开回去：好 70 秒，然后最小 26–37 ms 并继续上升。过程中排除掉的：broker（在线时一样）、电脑到 AP 这一段、深睡唤醒后的射频校准（第二次关机唤醒、不带校准存储一样慢，那项改动已撤回）、1.3.10 与 1.3.11 省电设置的差异（没有差异，同样两处 `esp_wifi_set_ps`）、信号弱（每次关联 RSSI −40…−52 dBm，信噪比 43–52 dB）。
  2. *台架机有一段时间段什么都收不到——未修复，也不是固件设置能解决的。* 省电关着、每 10 秒给它一个小请求时（串口 `Set ps type: 0`），前 80 秒正常（ping 最小 6–13 ms，请求 0.08 秒），随后不再应答；60 秒后驱动报 `bcn_timeout`（25 秒收不到 beacon）并重连（`sta disconnected reason=200`），重连后又好一阵。整个下午都是这样：每次（重）连后好 1–2 分钟，然后「聋」一分钟左右，开不开省电都一样。这种时段里控制台的第一个请求根本到不了设备（等了 122 秒超时）——所以下面的修复让控制台**在设备能收到的时候**变快，但不能让这台设备变得能收到。同一 AP 旁 1.3.10 的那台全程正常。台架上还要查：天线、摆放位置、一米以内的 9 个 NE301 热点、AP 对这台设备的处理。

  *修复。* 有东西在和设备通信时，射频不睡。`wifi_radio_awake_kick()` 关掉省电，并在最后一次调用后保持 30 秒（`WIFI_AWAKE_HOLD_US`），然后恢复。调用点：控制台的每个请求（httpd 的 `open_fn`；keep-alive 是关的，所以这发生在每个请求的第一个字节被读之前）、`uploadFrame` 和固件上传的每个分片、URL 取图和 OTA 下载（原来的 `throughput boost`，现在是同一个状态机，并在每次 `esp_wifi_start()` 之后重新设置一次）、超过 16 KB 的遥测发布（160 KB 预览）、每条下行指令。闲置时行为不变：最后一个请求 30 秒后省电恢复。

  真机（镜像 sha256 前缀 `8df58de37634`，一台台架机）：串口在每个请求到来时打 `power save off (traffic)`，最后一个请求后 30.0 秒打 `power save on`，与设计一致。开机后立刻用控制台：首页第一次 2.51 秒，之后 0.90、0.78 秒；`getDevInfo` 0.09 秒。**这台设备上没能展示的：**闲置之后控制台变快——检查里闲置 5 分钟后设备正处于「聋」的状态，第一个页面请求超时（见第 2 点）。`tools/fix_verification.py --radio-awake`（`qa_gate.py --radio-awake` 可选；稳定设备通过前不进默认 candidate）闲置 120 秒后要求：第一个页面 ≤ 8 秒，随后三个各 ≤ 2 秒，一次 960000 字节的 `uploadFrame` 连刷屏 ≤ 150 秒；闲置后 ICMP 全无应答则 SKIPPED。**尚未在任何设备上看到它通过**。`wifi_ps_apply()` 用互斥串行化 decide → `esp_wifi_set_ps` → `s_psCur`，避免 timer 与 kick 交错后 hold 仍为 true 但驱动已回到 `MIN_MODEM`。傍晚 broker 可达、且带上了下面的事件日志限流（`b6129686a5b8`）时，两次让设备独自待着的 17 分钟和 16 分钟里它一直可达：有省电模式的特征（ping 最小 50–65 ms），但没有出现「聋」的分钟，也没有 beacon 超时。是 broker 还是时段带来的差别，不清楚。

- **broker 一直连不上时，事件日志每 5 秒多一条。** 错误本身早就限流了（同一种错误 5 分钟一条），但被限掉的那次错误之后的 `disconnected` 没有限：broker 不在线一小时，48 KB 的事件日志里就只剩这一种行，日志分区的第 0 扇区每 8 行擦一次（一天约 2000 次）。现在每次断线记一条，之后最多 5 分钟一条，内容为 `still away after N attempts`。
- **事件日志满了之后，每来一条事件就整区擦写一遍。** 压缩只保留最后 48 KB，所以到上限后下一行又放不下，再来的事件就再次压缩——读 48 KB、擦除整个 64 KB、写回 48 KB。和上面那条每 5 秒一行的洪流加在一起，就是一天 17,280 次整区擦除：一个扇区的 10 万次擦写寿命五天就用完，而且每次擦除期间中断都是关着的。台架机 2026-11-30 的 16:40–17:21 就处于这个状态（开机时日志就是满的）。现在压缩会腾出四分之一上限（60 字节一行能放 205 行才需要下一次压缩），并且半小时最多压缩一次；这期间日志又满了的话，事件只计数不写入，之后用一行说明丢了几条。头部扇区照旧是每 8 条事件重写一次，事件稀疏时行为不变，洪流下最多五分钟一次；这之间写入的行开机会由 `recover_length()` 找回（和断电后一样）。有了上面的 MQTT 限流（五分钟一行），broker 一直连不上时头部扇区大约每 8 行重写一次（一天约 36 次），整区擦除在已满时最多半小时一次——而不是一天 17,280 次。丢弃摘要写完后若原行仍放不下，同样遵守压缩冷却。压缩路径本身没有在真机上跑到——台架机的日志当时是 30 KB。
- **控制台「适应方式」默认改为「完整显示」**（原为「铺满裁切」；2026-11-30 按真机使用反馈修改：大多数图片被裁掉）。形状与面板不同的图片现在完整显示、两侧或上下留白；「铺满裁切」和「拉伸」仍是一键可选。这个选择不做记忆，每次打开都是「完整显示」。设备自己拉取的两条路（`displayUrl`、MQTT `display_url`）仍按铺满裁切适配：那是固件里的抖动，本次没有改。
- **全模块审计后续（稳定性/隐私/加固；API 鉴权仍未做）。** SoftAP/BLE 闲置触达无法越过 15 分钟硬上限；SoftAP 推图不再与 MQTT bringup 死锁；重型拆建改到 `wifi_bg`；恢复出厂清空 `lastfrm`；`proxyImage`/`displayUrl` 拦截回环与私网字面量 IP；OTA 校验 `project_name == "ek410"`；休眠/OTA/MQTT/按键等 P1 与配置并发等 P2 一并收口。另补：CT-Prov wifi+mqtt 原子回滚、BLE 仅在存完 mqtt 后关窗、httpd 开/关 SoftAP·BLE 失败走 `wifi_*_bg`、BLE stop 等 worker 至 10 s、`display_url` 仅 MQTT 任务回 ack、休眠等待 URL/proxy 传输结束、subscribe/ACL 失败不再 3 s 死循环重连。审查收口：URL http init 失败清 `s_netFetchBusy`、`sleep_now_ack` 绑定、`wifi_on_external_stop`、panel 后复测 OTA、kind-11 restore、OTA 长度对账、`s_netFetchBusy` 先于 TLS、uploadFirmware 与 setMqttParam 闩清除等。仍延后：HTTP 鉴权、每机 SoftAP 密码、Secure Boot / Flash 加密。

### Fixed (audit follow-ups)

- **Full-module audit follow-ups (stability / privacy / hardening; no API
  auth yet).** SoftAP/BLE idle touch can no longer push past the 15 min hard
  cap (`idleSec` capped too). SoftAP `uploadFrame` no longer deadlocks httpd
  against MQTT bringup (`mqtt_restore_after_temp_stop` is non-blocking).
  Heavy SoftAP/BLE/httpd work runs on a `wifi_bg` worker, not inside
  `esp_timer`. Factory reset clears `lastfrm`; stream/commit share a mutex.
  `proxyImage` / `displayUrl` block loopback and private literal IPs (and
  redirects); local/URL OTA requires `project_name == "ek410"`;
  `ota_selfcheck` needs reachability (panel OK preferred; web_up escape if
  panel probe flakes). Sleep: timer-wake failure restores radio/services;
  hibernate button wake re-arms `wakeSec`; power-off closes SoftAP first;
  CYCLE re-arms when a prov post is dropped. SoftAP STA disconnect
  reconnects; BLE close is reentrant-safe; MQTT `set_power` matches HTTP
  `policyGiven`; sleep/hibernate ACK only after `sleep_now()` accepts;
  uploadFirmware claims OTA before stopping MQTT; per-job MQTT ack. Plus P2
  polish (open Wi-Fi password clear, `caPem` clear reconnect, wakeUrl
  overflow error, 32-byte SSID via memcpy into `wifi_config_t`, QR/battery
  locks, LED I2C skip, BLE frag reject indication, restart waits for panel
  idle). Also: CT-Prov wifi+mqtt NVS rollback, BLE exit only after mqtt save
  (two-step wifi→mqtt stays open), httpd SoftAP/BLE fallbacks use
  `wifi_*_bg`, BLE stop waits up to 10 s for the worker, `display_url` acks
  only for MQTT-originated jobs, sleep waits for URL/proxy transfers,
  subscribe/ACL failure stops the 3 s reconnect loop until mqtt is re-saved.
  Review follow-ups: clear `s_netFetchBusy` on URL http-init fail; sleep ACK
  after accept; `last_frame_clear` under stream mutex; URL OTA follows
  redirects with per-hop `url_guard` (no `esp_https_ota`); SoftAP-only
  radio-awake; `wifi_bg` queue depth 8; timer-wake recover calls
  `wifi_on_external_start`; `url_guard` CGNAT/multicast + DNS fail-closed;
  power_off refuse re-arms CYCLE via `sleep_kick`. Re-review: `sleep_now_ack`
  binds before spawn; `wifi_on_external_stop` after sleep `esp_wifi_stop`;
  re-check `ota_busy` after panel wait; kind-11 OTA drop restores runtime;
  URL OTA Content-Length vs written; `s_netFetchBusy` before TLS prepare;
  uploadFirmware cancels sleep only after mqtt_stop. Still deferred: HTTP API
  auth, per-unit SoftAP password, Secure Boot / flash encryption.

### Changed

- **The console's Fit defaults to Contain** (was Cover; asked for on hardware
  on 2026-11-30: most pictures were cropped). A picture whose shape differs
  from the panel's is now shown whole, with white bands; Cover and Stretch
  stay one tap away. The choice is not remembered — every visit starts with
  Contain. The paths the device fetches itself (`displayUrl`, MQTT
  `display_url`) still fit by cover: that is the firmware's dither, not
  changed here.

### Added (tools)

- **`tools/frame_convert.py`: dithering, fit and portrait.** `--dither` is
  serpentine Floyd–Steinberg on the panel's six inks with the firmware's rule
  (a near-neutral pixel takes black or white only). `--dither console` is
  the web console's own pipeline, checked pixel for pixel against it in a
  JavaScript engine — with the result that the console's dither has no rule
  for grey: a mid-grey comes out as speckle of white, yellow, red, blue and
  green, because the panel's colour inks are dark. Also `--fit
  contain|cover|stretch`, `--portrait` (1200×1600, logical = native) and
  `unpack()`, the inverse, for previews and comparisons. The host test covers
  the grey rule, the tone of grey, both orientations and `unpack()`. Three
  knobs of the grey rule came out of a dashboard rendered by a server on
  2026-11-30: `--grey-spread` (the firmware's 8 calls a cream or grey-blue
  page background a colour, and black and yellow dots turned it dark and
  dirty — 32 keeps it grey), `--white-from` (a grey at least this light is
  plain white: shadows and light fills without dots) and `--pattern bayer`
  (regular dots instead of grain for the greys that keep dots). On that
  dashboard colour dots fell from 4.96 % to 1.43 % of the picture.

- **`tools/frame_convert.py`：抖动、适配方式、竖屏。** `--dither` 是在面板六种墨水上的蛇形 Floyd–Steinberg，带固件那条规则（近中性的像素只取黑白）。`--dither console` 是网页控制台自己的流程，在 JS 引擎里和它逐像素比对过——结果是控制台的抖动没有灰度规则：中灰会变成白、黄、红、蓝、绿的斑点，因为面板的彩色墨水偏暗。另有 `--fit contain|cover|stretch`、`--portrait`（1200×1600，逻辑即原生）和反向的 `unpack()`（做预览和比对用）。主机测试覆盖了灰度规则、灰阶保持、两个方向和 `unpack()`。灰度规则的三个参数来自 2026-11-30 一个服务端渲染的看板：`--grey-spread`（固件的 8 会把米色、灰蓝的页面底色当成彩色，用黑点和黄点去凑，整片变暗变脏；32 则按灰处理）、`--white-from`（亮到这个程度的灰直接是白：阴影和浅色填充不再有点）、`--pattern bayer`（剩下仍有点的灰用规则点阵而不是颗粒）。在那个看板上彩色点从 4.96% 降到 1.43%。

## [1.3.11] — 2026-11-27

Five firmware fixes, one feature and one button change — for what leaving
BLE provisioning did to a unit, for a telemetry preview that went missing, for
a frame upload that took the unit off Wi-Fi, for pictures that arrive without
a length and came out blurred, for the memory a BLE session cost for the rest
of the boot; for the EXIF orientation of a picture, so that a phone's portrait
shot comes out upright; and for a hotspot that could not be switched off by
hand. All found on hardware between the release of 1.3.10 and the next
morning — four of them by the extended soak. Release image `dist/ek410.bin`
from `tools/build_release.sh` and this `sdkconfig.defaults` (sha256 prefix
`6a8e21532007`; zero compiler warnings, host tests 11/11). The hardware
checks below were run on **one** ESP32-C61HR2 bench unit (STA + web server +
MQTT over TCP), on intermediate 1.3.11 images — one of them sha256 prefix
`bef2d97c6f01` — not all of them on this release binary. Portrait canvas,
lean telemetry, MQTT paused across a full refresh, and MAIN+PAGE power-off
are in this image and were exercised on that bench from later flashes.

**BLE provisioning, on hardware.** Leaving it was reproduced without a phone
— `POST /api/v1/network/openBleProv {"idleSec":20}`, the unit leaves by its
idle timeout — on 1.3.10 first, then on this image. The largest free internal
block right after leaving was 8192 on 1.3.10: exactly what MQTT needs, not a
byte more. On this image it is 12288–14336, as after a clean boot. MQTT was
connected 2 s after the web server came back, and the unit's telemetry was
back on its broker at once (seen from a second client on the broker).
`tools/fix_verification.py --ble-exit` passes on this image; the same
procedure left 8192 on 1.3.10, which its margin rule (≥ 10240) fails. With a
phone connected the failure was seen twice on 1.3.10 — PAGE held 2.5 s, the
app connects, pairs and scans, the unit leaves by itself and `mqttReason`
reads `deferred_heap` every few seconds until a reboot (six hours the second
time, until the unit was rebooted for a test) — and could not be repeated on
this image: the test computer has no Bluetooth central. **That path is not
validated.**

**What a BLE session cost for the rest of the boot, on hardware.** With the
fix above in, a unit that had been in BLE provisioning once still had its
largest free internal block cut to 8704 bytes after a picture — 512 above what
MQTT needs — against 12288–12800 after a clean boot. The provisioning worker
task was the cause: created at the first BLE session, never deleted, blocked
on its queue for the rest of the boot with NimBLE long gone, its 4 KB stack in
the middle of the heap. It now ends when provisioning is over. After leaving
BLE provisioning, twice in a row, the largest block is 14336 — after the exit
and after one more picture — and the second session works.

**Telemetry preview, on hardware.** On the image before the fix the
broker-side check of the soak saw the telemetry after a `proxyImage` round
without a preview, and the serial log of that run shows the extent: 9 of 20
telemetry builds went out with `preview_b64=0` — after an HTTP 404, after a
`proxyImage`, after a cut transfer — each time until the next successful
display. With the fix, a 12-round run with four failed fetches (HTTP 404, a
cut transfer, a stall, a self-signed certificate — all sent over the broker)
and two `proxyImage` rounds built 23 telemetries, every one with its
161440-byte preview.

**Frame upload behind a refresh, on hardware.** Reproduced five times in a
row on the image before the fix: a raw frame pushed with `uploadFrame` while
a picture was being displayed was neither refused nor uploaded — about 17 s
in, the unit lost Wi-Fi (`sta disconnected reason=200`, then `NO_AP_FOUND`
for 20 s), came back 45 s later, and MQTT reconnected. In about 430 displays
with no upload behind them the beacon timeout never occurred. With the fix
the same request is answered `panel busy` in 3 s, four times out of four,
and the unit stays on Wi-Fi.

**Pictures without a Content-Length, on hardware.** In the 72 h soak the same
98 KB JPEG that the tool serves three ways came out three ways: with a
Content-Length decoded to 400×300; chunked, or HTTP/1.0 without a length,
decoded to 1/8 and subsampled to 67×50 or 100×75 — on the panel the label
box of the test picture is a smear, the trees are blocks. Without a length
the whole 1280 KB reservation stayed taken during the transfer and after it,
so the decode had a 48 KB RGB budget. With the fix a length-less picture is
decoded to 400×300 too, and the frame it leaves on the unit is the one the
plain transfer leaves (the same CRC); seen six times more in a step-by-step
replay.

**EXIF orientation, on hardware and on the host.** The soak's test picture —
a landscape with a red marker top-left, stored on its side the way a phone
stores a portrait shot (1200×1600, tag 6) — came out with the marker in the
bottom half of the panel until now; it comes out in the top half. The
orientation is applied where the dither samples the picture, so it costs no
memory at any picture size. The host test turns one picture all eight ways:
dithered with its tag, each gives the frame of the upright picture byte for
byte, on both dither grids; without the tag none of the seven does.

**MAIN click, on hardware.** The hotspot could only be left by its two-minute
idle timeout or from the console, BLE also by holding PAGE again. A short
press on MAIN now leaves whichever is up. Pressed for both: the hotspot
closed 3 s after the click, BLE provisioning was left and the unit was back
on Wi-Fi with MQTT connected 5 s after it.

**Open — the uplink went bad once, for 23 minutes.** In one boot that had, by
button, a hotspot opened and closed, BLE provisioning opened and left, and
then six URL pictures, the unit stopped getting its telemetry through from
minute 12 on: every 162 KB telemetry took 39 s and ended with the broker
resetting the connection, and while one was being sent nothing else on the
unit ran — no HTTP answer, not even the serial log. Small publishes and LAN
downloads still worked (downloads at a third of the night's speed), and this
computer published 160 KB to the same broker in 0.3 s. A reboot cured it. The
steps were replayed one at a time — four length-less pictures, the hotspot
opened and closed, BLE opened and left, another picture — with the telemetry
timed after each (2–4 s, every one): not reproduced, not understood. The soak
checks that a telemetry arrives after every round and keeps the serial log,
so a recurrence will be caught. Whatever the trigger, two things in it are
wrong in their own right and are not changed here: a 162 KB telemetry every
30 s is more than a slow link can carry inside the broker's keepalive, and it
is published from the timer task, so one that stalls stops every timer.

**The extended soak, on this image.** Two smokes of the tool on earlier builds
(13 and 12 rounds) found the preview and the upload bugs; on the build before
the last three changes a 12-round run (six pictures, a canvas, a text screen,
the four server faults each sent over the broker and refused with its reason,
and all four concurrency patterns) and a 4-round run of the concurrency
patterns gave no unexpected result. Run 4 of the 72 h soak on the build before
the length-less fix stopped after 8.4 h for a newer image: 268 rounds, no
reboot, no outage, MQTT back after every display, 266 telemetries checked and
all truthful, 37 commands over the broker acknowledged `queued` then `ok` or
`error`, 10 pings answered, no fault or defect marker on serial. (It reads
NOT OK only for seven false verdicts of the tool, since corrected.) Run 5,
13 rounds on the build before the last three changes, gave the same. On this
build: `tools/fix_verification.py` 10 of 10 (JSON depth, `devName` limit, MQTT
password hidden, internal-heap headroom, failed URL OTA reported, URL display
soak, raw frames between images, BLE provisioning left again — with the
margin still there after one more picture); the EXIF picture upright; a
progressive and a grayscale JPEG refused by name over the broker. Run 6 started at 11:26 on 2026-11-26 on this build with the broker's side included, but without the serial port: the bench unit's USB cable is unplugged since 11:03, so until it is back the firmware's reasons are not checked, only the results. Its result is not in.

**Known on hardware, not fixed in this release** (the 1.3.10 list still
applies; details in `docs/c61_memory_allocation_report.md` §11.7–11.12):

- **The uplink episode above.** Not reproduced; watch for it.
- **Why an unread request body deafened the radio was not found.** The upload
  no longer waits, so the condition is gone; the mechanism is not.
- **Grayscale JPEG is not decodable**, now refused as
  `grayscale JPEG not supported`. The decoder in the C61's ROM takes
  three-component images only, and ESP-IDF 5.5 ships no other software
  decoder for this chip; supporting it means bringing one in and finding room
  for it.

**Not validated on hardware:** BLE provisioning on this image *with a phone
connected*, SoftAP with a client attached, MQTTS, CYCLE sleep and the wake
URL on battery, a broker or access-point outage (the soak talks to the real
broker and cannot switch it off), more than one unit, and the 72 h soak.

### Fixed

- **MQTT never came back after BLE provisioning** (found on hardware on
  1.3.10, twice the day it was released). Entering BLE provisioning tears the
  Wi-Fi driver down for NimBLE and then starts a lean one again for scanning
  — *while NimBLE holds its memory*. With NimBLE gone, its freed memory lies
  in pieces between that driver's blocks: 30 KB free internally, largest
  block 7936 (8192 when no phone had connected). The web server took what was
  left of it, MQTT needs 8192 in one block, and reported `deferred_heap` every
  few seconds until a reboot — while the unit had an IP and its web console
  worked. On leaving BLE provisioning the Wi-Fi driver is now torn down once
  more after NimBLE has stopped, and started again the way every other start
  does: web server, Wi-Fi, join, MQTT. Measured on the way: largest block
  8192 → 11264 → 12800 when MQTT starts.
- **A BLE session cost 4 KB of internal RAM for the rest of the boot** (found
  on hardware the day after; 1.3.10 has it too). The provisioning worker task
  was created at the first BLE session and never deleted: after NimBLE was
  torn down it went on blocking on its queue, its stack in the middle of the
  heap, and the largest free block after a picture was 8704 instead of
  12288. The task now ends once provisioning is over — after the command it
  may be running — and is created again by the next session.
- **Telemetry went out without a preview after any failed picture and after
  every `proxyImage`** (found on hardware by the soak's broker-side check;
  1.3.10 has it too). Before a URL fetch the 160 KB preview is dropped for
  the download's memory, and until now only a saved frame built it again. A
  fetch that ended without one — HTTP 404, a file over the limit, a transfer
  cut, a decode failure, the same picture shown again, or a `proxyImage`,
  which only fetches — left the unit reporting `frame_present=1` with no
  preview until its next successful display. 1.3.10 fixed this for URL raw
  frames alone. The preview is now rebuilt from the saved frame when a fetch
  ends without a commit, and from the frame in memory when the same frame is
  shown again — under the panel lock, never in the way of a render.
- **A raw frame pushed while a picture was being displayed was never
  uploaded, and took the unit off Wi-Fi** (found on hardware by the soak's
  fourth concurrency pattern; 1.3.10 has it too). `uploadFrame` waited up to
  180 s for the panel with its 960000-byte body unread. It is now refused at
  once with `panel busy` when a display is running or queued or the panel is
  held; the server discards the body, the console can push the frame again
  once the panel is idle. The panel's own replays (boot paint, restore) still
  wait a job out.
- **A picture that arrived without a Content-Length came out blurred** (found
  on hardware by the 72 h soak; 1.3.10 has it too). Chunked transfers and
  HTTP/1.0 responses carry no length, so the unit kept its whole 1280 KB
  reservation for the body while the file came in — and after it: a 98 KB
  JPEG then had 48 KB of PSRAM left for its RGB buffer, was decoded to 1/8
  and subsampled to 67×50, where the same file with a length is decoded to
  400×300. The reservation is now cut back to the number of bytes that
  arrived, before the decode, the way a known length is cut back at the
  headers.

### Added

- **The EXIF orientation of a JPEG is applied** (until 1.3.10 a picture was
  shown as stored: a portrait photo as a phone saves it came out sideways,
  scaled to cover the panel and cropped). The tag is read from the APP1
  segment, and the dither samples the picture turned — all eight
  orientations, at no cost in memory. PNG is not turned: libpng does not
  read its rare eXIf chunk here.
- **SoftAP web landscape / portrait canvas** (Display 横/竖): default
  1600×1200; portrait 1200×1600 for Image / Editor / Markdown and Overview.
  Preference in browser `localStorage`. Portrait push uses `uploadFrame`.

### Changed

- **A short press on MAIN leaves SoftAP or BLE provisioning.** Until now the
  hotspot could only be left by its idle timeout or from the console, and BLE
  also by holding PAGE again. MAIN held 2.5 s still opens the hotspot, PAGE
  held 2.5 s still opens and closes BLE; a short press does nothing else (it
  keeps cancelling and re-arming the CYCLE window). A press that was meant
  for something else now ends provisioning at once.
- **MAIN+PAGE hold ~2.5 s then release powers off** (deep sleep, MAIN GPIO
  wake only). Hold past ~6 s still factory-resets and overrides power-off.
  Deep-sleep wake (MAIN / PAGE / timer) reconnects only — it no longer
  auto-opens SoftAP or BLE.
- **MQTT telemetry is lean by default**: heartbeat without the ~160 KB
  preview except after a frame change (and once after boot when a last frame
  is restored). Full panel refresh pauses MQTT for the DRF window so
  keepalive pings do not drop the link mid-push.
- **A JPEG the chip cannot decode is refused by name**:
  `progressive JPEG not supported`, `grayscale JPEG not supported` — until
  1.3.10 both said `JPEG decode fail`.

### Added (tools)

- **The soak sees the broker's side** (`tools/soak_long.py --broker-secret`).
  A second client on the unit's own broker — the credentials are the unit's,
  see the next bullet — checks that a truthful telemetry follows every round
  (a frame means a usable preview, frame CRC as read back from the unit,
  uptime and firmware), sends every `--mqtt-every` rounds the command over
  the broker instead of HTTP (`queued`, then `ok` or `error` with the
  firmware's reason), and has every `--ping-every` rounds a ping answered.
  Three of the fixes above were caught by this check, by a concurrency
  pattern and by the decode scale the firmware logs; none of the three was
  visible to the soak before.
- **`tools/broker_secret.py`** takes the broker credentials a unit already
  holds out of its NVS partition over serial into a 0600 file outside the
  repository: the API reports `hasPassword` only, and the broker refuses a
  client without the password. Prints key names; resets the unit, writes
  nothing.
- **`tools/fix_verification.py --ble-exit`** opens BLE provisioning over
  HTTP with a 20 s idle time and requires that the unit is an MQTT client
  again with at least 2 KB more than MQTT needs in its largest internal
  block — after the exit, and with `--url` after one more picture.
  `qa_gate.py --tier candidate` passes it.
- **The soak covers what a unit's day holds.** More picture shapes (portrait,
  a banner, a tiny icon, a grayscale JPEG, a PNG with transparency, chunked
  and length-less transfers, one with an EXIF tag that has to come out
  upright); what a server can do wrong — HTTP 404, a transfer cut in half, a
  stall, a self-signed certificate on an HTTPS server of its own — each of
  which must fail with the reason the firmware logs; a dashboard canvas and a
  long text screen between the pictures; other requests while a picture
  refreshes (status polling and the console page, a `proxyImage`, a second
  `displayUrl`, an `uploadFrame`, which has to be refused at once); the frame
  read back after every round (uploads and raw frames byte-identical to what
  was sent, canvas and text as the first time, every display having saved a
  frame unless the saved one is already it); and the same firmware uploaded
  again every `--ota-every-hours`. BLE provisioning or the hotspot opened on
  the unit while it runs is not a failed round: the run waits — asking less
  often than the hotspot's idle timeout, since every status request keeps it
  up — and checks that the unit is a client again afterwards.
- **Host tests `soak_dryrun` and `img_dither_exif`.** The first runs the
  whole soak tool against a simulated unit and broker — every kind of round,
  then one fault at a time, each of which has to be found; the tool had
  crashed on the bench four times on its own bugs and given two false
  verdicts before it existed. The second turns one picture all eight ways
  and requires the upright frame each time.

### 中文

- **蓝牙配网退出后 MQTT 再也连不上**（1.3.10 发布当天真机两次发现）。进入配网时为 NimBLE 拆掉 Wi-Fi 驱动，随后为了扫描又起了一个精简配置的 Wi-Fi 驱动——而此时 **NimBLE 还占着内存**。NimBLE 退出后，它释放的内存被这个驱动的分配隔成碎片：内部空闲 30 KB，最大块 7936（没有手机连过时是 8192）。网页服务先占掉一块，MQTT 需要 8192 的整块，于是每几秒报一次 `deferred_heap`，直到重启——而设备有 IP、网页也能打开。现在退出配网时，在 NimBLE 完全停止之后再把 Wi-Fi 驱动拆一次，按其它启动路径同样的顺序重来：网页、Wi-Fi、入网、MQTT。实测 MQTT 启动时最大块 8192 → 11264 → 12800。
  - 真机核对：不带手机、用 `openBleProv` 自动复现，1.3.10 退出后最大块 8192（零余量），本版 12288–14336（与干净开机相同），网页恢复 2 秒后 MQTT 连上，broker 侧遥测立即恢复。**带手机连接的路径在本版上没有验证**（测试电脑没有蓝牙主机），请用 App 复测一次。
- **进过一次蓝牙配网，整次开机都少 4 KB 内部内存**（第二天真机发现；1.3.10 同样如此）。配网的工作任务第一次进蓝牙时创建，之后从不被删：协议栈拆掉以后它还在队列上无限等待，4 KB 的栈卡在堆中间，刷过一张图后内部最大块只有 8704（干净开机 12288）。现在配网结束时它自己退出（手上的命令先做完），下次进蓝牙再重建。实测连做两次进出蓝牙，退出后和再刷一张图之后最大块都是 14336，第二次配网照常可用。
- **刷图失败之后、以及每次 `proxyImage` 之后，遥测都没有预览图**（挂测新加的 broker 侧核对在真机上发现；1.3.10 同样如此）。每次 URL 抓取前，160 KB 的预览会让给下载用的内存，而此前只有「成功保存新帧」才会重建它。抓取没有以保存新帧结束——HTTP 404、文件超限、传输中断、解码失败、重复刷同一张图、或者只是取图的 `proxyImage`——设备之后上报的遥测就一直是 `frame_present=1` 却没有预览，直到下一次成功刷屏（冒烟里 20 条遥测有 9 条如此）。1.3.10 只修了 URL 原生帧那一种。现在抓取结束而没有保存新帧时，从已保存的帧重建预览；重复刷同一帧时直接用内存里的帧重建——都在面板锁下进行，不会和渲染抢帧缓冲。修复后 12 轮（含 4 次抓取失败、2 次 `proxyImage`）23 条遥测全部带预览。
- **刷屏期间上传原生帧：上传不会成功，还会让设备掉 Wi-Fi**（挂测的第四种并发模式第一次在真机上跑到就发现；1.3.10 同样如此）。`uploadFrame` 过去最多等面板 180 秒，期间 960 KB 的请求体一直没人读，约 17 秒后设备信标超时掉线，45 秒后才回来。现在有刷屏在进行或排队、或面板被占用时立刻回 `panel busy`（实测 3 秒内，设备不掉线），未读的正文由服务器丢弃；面板空闲后控制台再推一次即可。
- **分块传输 / 没有 Content-Length 的图片会糊**（72 小时长测发现；1.3.10 同样如此）。没有长度时，设备在传输期间和之后一直占着整块 1280 KB 的正文预留：一张 98 KB 的 JPEG 只剩 48 KB 的 RGB 预算，被解到 1/8 再抽样到 67×50；同一张图带长度时解到 400×300。现在传输一结束就按实际收到的字节数收缩预留。真机上分块和无长度两种传输都解到 400×300，留在设备上的帧与普通传输完全相同。
- **新功能：JPEG 的 EXIF 方向标签生效**（此前图片按存储的样子显示，手机竖拍的照片横着出来）。方向标签从 APP1 段读出，抖动在取样时把图转正——8 种方向都支持，不占额外内存。真机上测试图（左上角有红色标记、按手机竖拍的方式侧着存储）此前标记落在下半屏，现在落在上半屏。主机测试把同一张图转成 8 种方向，逐字节都与正立图的结果相同。
- **MAIN 短按退出热点或蓝牙配网**（新功能，按需求加）。此前热点只能等 2 分钟空闲超时或在网页里关，蓝牙还可以再长按 PAGE。现在配网模式开着时短按 MAIN 即退出。实测：热点在单击后 3 秒关闭；蓝牙退出后 5 秒重新联网、MQTT 连上。长按 MAIN 开热点、长按 PAGE 开关蓝牙不变。
- **MAIN+PAGE 按住约 2.5s 松手关机**（深睡，仅 MAIN 可唤醒）；按住超过约 6s 仍为恢复出厂。深睡唤醒（MAIN/PAGE/定时）只重新联网，不再自动开 SoftAP/BLE。
- **MQTT 遥测默认瘦身**：平时心跳不带约 160 KB 预览，仅在帧变更后带一张（开机若有 last frame 武装一次）。全刷期间暂停 MQTT，避免刷屏中 keepalive 掉线。
- **SoftAP 网页横/竖画布**：默认 1600×1200；竖屏 1200×1600（图片/编辑/Markdown 与 Overview 共用）；偏好存浏览器本地；竖屏推屏走 `uploadFrame`。
- **解不了的 JPEG 按原因拒绝**：`progressive JPEG not supported`（渐进式）、`grayscale JPEG not supported`（灰度），此前都只报 `JPEG decode fail`。灰度 JPEG 本版仍不支持解码——ROM 里的解码器只认三分量图，要支持得引入别的解码器。
- **未结问题：有一次上行变坏，持续 23 分钟**。某次开机里（按键开关过热点、进出过蓝牙、连刷了 6 张 URL 图），从第 12 分钟起设备每条 162 KB 的遥测都要发 39 秒然后被 broker 断开，发送期间整机不响应（接口不应答、串口无输出）；小消息和局域网下载正常（下载速度只有夜里的三分之一），同一时间这台电脑往同一个 broker 发 160 KB 只要 0.3 秒。重启即恢复。按同样顺序分步重放（4 张无长度图片、开关热点、进出蓝牙、再一张图），每一步之后的遥测都正常——没有复现，原因不明。挂测每轮都核对遥测是否到达并全程保存串口，再出现会被抓住。不论触发条件是什么，有两点本身就不对、本版没改：每 30 秒一条 162 KB 的遥测，慢链路在 broker 的保活时限内发不完；遥测是在定时器任务上发的，一条卡住就所有定时器都停。
- **挂测看到了 broker 那一侧**（`soak_long.py --broker-secret`，凭据由 `tools/broker_secret.py` 从设备自己的配置里取出，存在仓库之外的 0600 文件里）：每轮之后必须到达一条内容属实的遥测（有帧就必须有可用的预览图、帧行 CRC、运行时间和固件版本）；每隔若干轮把命令改从 broker 下发（先 `queued`，刷完 `ok` 或带原因的 `error`）；定期核对 ping。上面的缺陷里，三处是这个核对、一种新的并发模式和固件日志里的解码比例抓出来的。
- **挂测覆盖面**：更多图片形态（含必须正立显示的带 EXIF 标签的图）、服务器故障（404、传一半断开、卡住、自签名证书）、画布和长文本、刷屏期间的并发请求、每轮读回帧核对、计划内重新升级；运行期间有人在设备上开蓝牙配网或热点不再算失败，改为检查之后设备重新成为客户端。
- **新增 `fix_verification.py --ble-exit`**（candidate 档自动带上；带 `--url` 时再查「退出后刷一张图，余量仍在」）和两个主机测试：`soak_dryrun`（用模拟的设备和 broker 把整个挂测工具跑一遍；在它出现之前，这个工具在台架上因自身缺陷崩过 4 次、给出过 2 次错误判定）和 `img_dither_exif`（8 种方向逐字节一致）。
- **尚未上机验证**：带手机连接的蓝牙配网、带客户端连入的热点、MQTTS、CYCLE 休眠与电池下的唤醒图、broker 或路由器断线、多台设备、72 小时长测（第六轮已于 2026-11-26 11:26 在本构建上启动，含 broker 侧核对，但暂时没有串口：挂测机的 USB 线从 11:03 起不在，接回来之前只核对结果、不核对固件给出的原因；结果未出）。

## [1.3.10] — 2026-11-25

Release-readiness audit of 1.3.9, plus what the first on-device run exposed.
Validated on **one** ESP32-C61HR2 bench unit (STA + web server + MQTT over
TCP) with `dist/ek410.bin` built by `tools/build_release.sh` from this source
and this `sdkconfig.defaults` (sha256 prefix `44b0e0576535`; zero compiler
warnings, host tests 8/8): `tools/fix_verification.py` **10/10** (JSON depth,
`devName` limit, MQTT password hidden, internal-heap headroom, failed URL OTA
reported with MQTT back and `http://` refused, URL display soak, raw frames
between images, local-upload OTA round trip, `sleepMin` clamp); and six
screens — a long paragraph, a canvas with two QR codes and four pictures
pushed by URL — displayed on the previous image and on this one and read back
from the device (`GET /api/v1/display/lastFrame`): the text and canvas frames
are byte-identical (1,920,000 pixels, 0 differ), the grey logo went from
11.3 % to 1.8 % coloured pixels, and POST-to-panel-done fell from 83.7 s to
52.6 s for the paragraph and from 83–88 s to 61–66 s for the pictures. On this
image three URL raw frames in a row were each followed by a rebuilt telemetry
preview (54 of 54 were missing before), and `speed` mode was exercised with
the setting put back afterwards. The previous image `2c5ba1cc5801` — this
source without the dither, text, preview and probe changes — ran a 13-step
boundary soak (10 displayed, 3 rejected as intended, zero reboots) and the
first 13.2 h of the 72 h soak: 383 rounds, no unexpected result, no reboot;
its serial log is what surfaced the missing preview. Earlier still,
`f541da6db01e` ran a 27-step display soak (20 displayed, 7 rejected as
intended, zero reboots) and a real-HTTPS URL OTA **failure** path
(`otaState=failed`, `ESP_ERR_INVALID_VERSION`, MQTT restored, no reboot), and
`5fc910f9736a` had been built in a stale `build/` and still carried the
2304-byte event-task stack (640 bytes of headroom instead of 1408). All are
superseded. The 72 h soak (`tools/soak_long.py`) was restarted on this image
at 13:00 on the day of the release: when v1.3.10 was tagged it had run half
an hour (15 rounds, no unexpected result), and its result was not in.

**Known on hardware, not fixed in this release** (details in
`docs/c61_memory_allocation_report.md` §11.5):

- **The larger a JPEG or PNG, the softer it comes out.** The decoder takes
  its output buffer from what is left of the largest free PSRAM block beside
  the body (48 KB reserved for the decoder pool). With the web console polling
  — free PSRAM in two blocks, ~800 KB + ~230 KB — a 1600×1200 JPEG is decoded
  to 400×300 (¼) only up to about 400 KB and to 200×150 (⅛) from there to the
  limit (measured: 66 KB → 400×300, 624 KB → 200×150 while 432 KB were free,
  in blocks of 230 KB and 197 KB); a 2400×1800 JPEG is always 300×225. The
  picture is upsampled smoothly now, so this costs detail, no longer grain.
  Placing the body so that the largest block keeps room for the RGB buffer,
  or decoding to RGB565, would move the ¼ point to ~640 KB or up to the limit.
- **Saving the last frame takes about 5 s after every display** (erase and
  rewrite of the 1 MB `lastfrm` partition, then the preview). The panel shows
  the picture before that; the job is only reported done afterwards. Older
  than this release.
- **Progressive JPEG is not decodable** (`JPEG decode fail`): the ROM decoder
  only handles baseline JPEG, and many web images are progressive.
- **Internal RAM dips to 8 bytes free at some point of every boot**
  (`getDiag.heap.minFreeInt` reads 8 fifty seconds after a fresh boot; Wi-Fi
  init starts from 64 KB, MQTT starts from 19.4 KB, the steady state is 22 KB).
  Boot has never failed on it, and the step that takes it there is not
  located yet. A side effect: `minFreeInt` cannot show a low during a soak,
  only the per-round `freeInt` / `largestInt` can.
- PSRAM can still fragment after a successful display (largest free block
  often ~0.5–0.8 MB). URL bodies are now read in up to three pieces and
  JPEG/PNG decode from those pieces, so the fragmentation no longer rejects
  a ~0.9 MB baseline JPEG or a 960000-byte raw frame.

**Not validated on hardware:** MQTTS, SoftAP and BLE provisioning, CYCLE
sleep and the wake URL on battery, MQTT downlink commands, a *successful*
URL OTA (the failure path was checked with real HTTPS; the device accepts
`https://` only, so it needs an image on a host it trusts), more than one
unit, and the 72 h soak (restarted on this image; 13 h on the previous one
`2c5ba1cc5801` — 383 rounds, no unexpected result, no reboot — surfaced the
missing preview). Run `tools/qa_gate.py` candidate + soak before shipping.

### Fixed

- **Internal RAM ran out with Wi-Fi, the web server and MQTT up** (found on hardware; 1.3.9 behaves the same). The render task reserved a 32 KB stack while its deepest measured path needs 3.6 KB, which left 5.4 KB of internal RAM in blocks of at most 3.3 KB: the first stop of MQTT — every URL image display, OTA attempt or broker change — left no block ≥ 8 KB, so MQTT stayed down (`deferred_heap`) until reboot; an HTTPS image got down to 1.4 KB, failed to read and took the web server and the network with it; a URL OTA could not create its 12 KB task (`task spawn failed`). With a 16 KB render stack and cJSON nodes in PSRAM the largest block at MQTT start went from 8.7 KB to 19.4 KB and the steady state from 5.4 KB / 3.3 KB (free / largest) to 21.8 KB / 13.3 KB.
- **MQTT task stack had 168 bytes left after connecting**, and a downlink command (`ping` → preview telemetry) nests deeper still. Stack 3072 → 4096, and the status / telemetry / ack publishers no longer keep 380-byte config structs on it.
- **System event task had ~600 bytes of stack left** after the `GOT_IP` chain that runs on every (re)connect — web server start, MQTT start, sleep schedule, OTA self-check. Stack 2304 → 3072 (`sdkconfig.defaults`).
- **Large URL images failed with `download OOM`** (an 857 KB JPEG after a few displays): the whole-body buffer was allocated only after the headers, by which time the incoming data had split the free PSRAM block. It is now reserved before the transfer and cut back to `Content-Length` as soon as the headers are in. The splitting that appeared *after* a display is the next bullet.
- **A raw frame or large JPEG/PNG fetched by URL was rejected after a successful display** (`need 937KB, max block 832KB` / `need …KB, max block …KB`; found on hardware). Web UI polls leave a 208-byte TCP control block that splits free PSRAM for two minutes. URL bodies are now read into up to three blocks after the headers (no leftover 64 KB hold-back on the first piece — TLS already owns its buffers). JPEG/PNG decoders already read through callbacks, so they consume the pieces in order; a raw frame streams the same way.
- **Render-job messages and small objects split the free PSRAM** (found on hardware). The ~19 KB job message was taken from the heap on every job, and lwIP, MQTT and cJSON put their few-hundred-byte objects in PSRAM too; allocated right above MQTT's buffers they stayed there as splitters. Job messages now come from three slots reserved at init, and a 20 KB hole below them takes the small objects. The largest free block before a JPEG/PNG download is ~1.0 MB whenever no poll is in `TIME_WAIT` (it used to be 826 KB from the first display on); an image larger than the block at that moment is rejected as `need …KB, max block …KB`.
- **Decoding a large JPEG/PNG left almost no PSRAM** (found on hardware, once files that size could be fetched): an 857 KB JPEG kept its 857 KB body in PSRAM next to the decoder pool (48 KB) and the RGB buffer, and free PSRAM fell to about 2 KB for the seconds of the decode. A JPEG or PNG over 700 KB is now refused before the body is read (`image >700KB limit`; the previous frame stays). Raw frames are streamed, not decoded, and keep the 1280 KB cap.
- **URL pictures came out as coarse speckle** (seen on hardware). The picture was dithered at its decoded resolution — 400×300 for a 1600×1200 JPEG, less for a small one — and the ink dots were then blown up by nearest sampling: every dot a 4×4 block on the panel, 6×6 for a wide logo. And with six inks and no grey, per-channel error diffusion put red, yellow and blue into grey text: 11 % of a grey logo's pixels came out coloured. `main/img_dither.c` now upsamples the picture smoothly and dithers at panel resolution — one ink dot per panel pixel with `imageQuality: quality`, 800×600 with `speed` — straight into the native frame, and a near-neutral pixel only takes black or white (1.8 % coloured pixels in that logo). The nearest-ink metric, six float distances per pixel, is a table now; the dither takes 5.7 s a picture instead of ~29 s (dither plus cover sampling). The ink colours also go through the same tone curve as the picture: a pure-colour area used to leave a few levels of error on every pixel, which the diffusion carried along until the values saturated and pushed a stream of error into the neighbouring colour.
- **A screen of long text spent about 37 s evaluating pixels** — more than the panel's own refresh. Every panel pixel re-decoded the UTF-8 string to find its character cell and tested the box of every canvas item, read from PSRAM. Cells are listed once per render and each column gets a table of the items covering it: a long paragraph went from 83.7 s to 53.1 s, and the frame it produces is byte-identical.
- **Telemetry went out without a preview after every URL raw frame** (found by the 72 h soak: 54 of 54). The frame was committed to flash while its 960 KB body was still allocated, so the 121 KB preview could not be made. The body is released first.
- **The boot-time panel probe reported `panelOk=false` for a whole boot** about one boot in three: it tried twice, 50 ms apart, and the master driver IC can need longer. It now retries for up to about a second.
- **`displayUrl` and `proxyImage` did not follow redirects** (`HTTP status 302`), and CDN, signed and short links all redirect: `esp_http_client` only follows them inside `esp_http_client_perform()`. The open / read sequence now follows up to 5 hops with IDF's own `esp_http_client_set_redirection()` — relative or absolute targets, http → https; an https page still cannot downgrade to http.
- **Sleep or a frame upload could start while an OTA was writing flash.** Both are refused while an OTA is running.
- **URL image display corrupted the PSRAM heap on every JPEG/PNG** (HTTP `displayUrl`, MQTT `display_url`, CYCLE `wakeUrl`): `epd_url_frame()` freed the dithered ink buffer before streaming it and freed it again. Regression since 1.3.4.
- **Deeply nested JSON rebooted the device** on every HTTP route, CT-Prov (HTTP and BLE) and MQTT downlink (cJSON recursion vs. 4–5 KB task stacks). Input is depth-bounded before it is parsed.
- **`setDevInfo` with a `devName` of 4000+ bytes aborted** in NVS. Names are limited to 32 bytes and rejected with an error.
- **JPEG size arithmetic wrapped in 32 bits**: a crafted SOF could allocate a small buffer and overflow it. Sizes are 64-bit with dimension caps. Large JPEGs (> ~7.9 MP, forced SPEED) now display by integer subsampling after the 1/8 decode instead of failing.
- **PNG decode errors leaked the RGB and row buffers** (up to 720 KB PSRAM per failed URL).
- **CYCLE could stay awake for the rest of a boot** — battery drain: after a short button press, after a BLE/SoftAP window closed without STA, or when the boot never got an IP. The window is re-armed on key release and on the next `GOT_IP`; an offline boot falls back to the max window.
- `sleep_go` re-checks provisioning after the panel wait: SoftAP opened during a long refresh was cut by the sleep.
- Hibernate saved under SoftAP is entered when the hotspot closes (the UI already said so).
- MQTT `sleep` / `set_power` follow-up error acks carry the requesting command; timer-driven entries no longer ack.
- **MQTT was recreated 3 s into an OTA or URL image download** that had just stopped it for heap. Both hold the restart until they release.
- **URL OTA failure was invisible**: `getDevInfo` reports `otaState` / `otaError`; the web UI polls them instead of showing "success". A failed attempt restores MQTT and the sleep schedule by itself.
- **URL OTA downloads on the render task** — the one task with a deep enough stack for HTTPS — instead of spawning a dedicated 12 KB task.
- Web UI: the device-name field is no longer reverted by the status poll while typing; the image-quality toggle no longer saves an unsaved work mode (it could hibernate the unit); System → Save does not post power defaults when the power form failed to load; a unit in `always` mode with a leftover `sleepMin` is shown as `always` (it used to be shown as cycle, and System → Save then switched it to timed sleep); editor file names are HTML-escaped; undecodable image uploads and blocked `localStorage` report instead of failing silently; overview uptime is live.
- Factory gesture needs both keys held for the whole 6 s. `wifi_ble_prov_enter()` is re-entrancy safe. A failed SoftAP open restores the CYCLE window; SoftAP close always arms the reconnect backoff.
- `sleepMin` is clamped (≤ 1 year) and a timer-wake setup failure no longer aborts into a reboot loop.
- Power / devName / factory-reset NVS writes return errors instead of `ESP_ERROR_CHECK` aborts. `clearEventLog` and factory reset report real results.
- SoftAP / BLE provisioning windows close after 15 min even while a client is attached.
- `proxyImage` jobs dropped from the queue answer with an error instead of HTTP 200 + empty body; waiter/runner hand-off is race-free.
- MQTT error events are logged once per changed failure (5 min) — a dead broker used to erase event-log sector 0 ~2000×/day.
- `lastfrm` skips the 1 MB erase when the frame is unchanged.
- Factory reset also wipes the NimBLE bond store.
- Panel refresh BUSY timeout 40 s → 60 s; AW9523B I2C uses a 100 ms timeout; canvas text ignores `\r` and other control characters; CT-Prov `config.set` rejects unknown sections before applying anything; a busy wake-URL queue no longer runs HTTPS on the 2.3 KB event task.
- MQTT no longer retries every 5 s when no broker is configured. A saved broker config clears the previous attempt's error, so "Test connection" cannot report the old failure for the new config. `ota_upload_abort()` keeps retrying for its mutex instead of leaving OTA busy until reboot. CT-Prov's MQTT save adds no stack on the 4 KB BLE worker.
- Web UI: the "hotspot lost" banner needs three missed polls (the MQTT bring-up pause raised a false alarm); overview placeholders show "—" instead of mock values (including a hard-coded MAC).

### Changed

- **`wakeSec` default is 120 s again** (it had silently become 600 between 1.3.0 and 1.3.2); README, API docs and the web UI now agree.
- **`getMqttParam` no longer returns the MQTT password** (`hasPassword` instead, like the Wi-Fi password). A blank password keeps the stored one only for the same broker and username; changing either clears it and `setMqttParam` answers with a `warn`. QA tools take `--mqtt-password` for the cases that change the broker or publish downlink.
- `setPowerParam` with neither `mode` nor `sleepMin` leaves the sleep schedule untouched.
- Rollback gate: a pending-verify image is confirmed only once the panel probe passed and the unit is reachable (web up or STA online).
- Release build is explicitly `-Og` (see `sdkconfig.defaults`); the Wi-Fi buffer options were removed from `sdkconfig.defaults` — the runtime table in `wifi.c` is authoritative.
- `tools/build_release.sh` stops when the clean fails, deletes a leftover `build/sdkconfig` and prints the effective configuration. `sdkconfig.defaults` only sets options that are not in an existing sdkconfig: a release built in a stale `build/` silently kept the old values (the first 1.3.10 image, `5fc910f9736a`, was built that way and still had the 2304-byte event-task stack). Build releases with the script, never with a bare `idf.py build`.
- `main/img_dither.c` is compiled at `-O2`; every other file stays at `-Og`. The dither took 8.8 s a picture at `-Og` and 5.7 s at `-O2`. It is self-contained numeric code with its own host test, so nothing is lost in debugging.
- Font bitmaps come from **Noto Sans CJK SC** (16×16 CJK) and **Noto Sans Mono CJK SC** (8×16 ASCII), both SIL OFL 1.1, instead of macOS system fonts; `qrcodegen.min.js` carries its MIT notice again.

### Added

- `docs/security.md` / `docs/zh/security.md`: what the unauthenticated LAN/SoftAP API exposes, and the decisions to take before mass production.
- `GET /api/v1/system/getDiag`: `heap` (`free`, `minFree`, `freeInt`, `minFreeInt`, `largestInt`, `freeSpiram`, `largestSpiram`) and `stackMin` (smallest free stack ever seen, in bytes, per long-lived task) — the numbers to watch when validating a build on hardware. On demand, not in `getDevInfo`: the web UI polls that every few seconds, and the ~20 extra nodes per reply cost 5 KB of internal RAM in the first 1.3.10 candidate (it dropped to 8 bytes free during a poll).
- Host regression tests: `python3 tools/run_host_tests.py` (`tools/tests/`: JSON depth guard, the panel-frame dither — 39 checks on tone, grey and layout, plus a byte-for-byte match with `frame_convert.pack_native` on both grids — native frame layout, QA gate semantics, embedded page in sync / deterministic / i18n consistent, font tables, repo hygiene). `tools/build_release.sh` runs them before building.
- `tools/fix_verification.py`: checks every fix of this release on a real device over HTTP — JSON depth, `devName` limit, MQTT password hidden, failed URL OTA reported **with MQTT back afterwards**, MQTT back after every URL display, internal-heap headroom, local-upload OTA round trip, `sleepMin` clamp — and fails on 1.3.9 firmware. Part of `qa_gate.py --tier candidate` (`--verify-url`, `--verify-rounds`). `--ota-url` adds a URL OTA round trip with a real `https://` image URL.
- `tools/soak_long.py`: unattended business-rhythm soak of one unit (72 h by default) — serves a generated image set from the host (JPEG, three kinds of PNG, a raw frame, redirects, a file exactly on the 700 KB limit), cycles `displayUrl` with MQTT telemetry in between, mixes in `uploadFrame`, files the firmware must refuse, the web console and optionally a public HTTPS image; reads `getDiag` after every round, checks MQTT is back, keeps the serial log, appends `rounds.jsonl` and rewrites `summary.json` each round. Never touches the device's configuration.
- QA gate: `firmware_binding` case (device `fwVersion` must equal the image's version), an all-skipped run is not `ok`, `--mqtt-password` pass-through.
- `tools/frame_convert.py` now writes the real native layout (CS0/CS1 halves, 90° rotated) — its old output was scrambled on the panel.

### 中文

- **内部 RAM 在 Wi-Fi + 网页服务 + MQTT 下耗尽**（真机发现，1.3.9 同样如此）。刷屏任务配了 32 KB 栈，而真机上最深的路径只用 3.6 KB；省下来的空间本可以让整机稳态从 5.4 KB 空闲（最大块 3.3 KB）变成 21.8 KB（最大块 13.3 KB）。此前 MQTT 第一次停止（每次 URL 刷图、每次升级、每次改 broker 配置）之后就再也起不来（`deferred_heap`）直到重启；HTTPS 取图把内部 RAM 压到 1.4 KB、读取失败，并连带网页和局域网掉线；URL 升级建不出 12 KB 的任务（`task spawn failed`）。MQTT 启动前最大连续块从 8.7 KB 提高到 19.4 KB。
- **MQTT 任务连接成功后栈只剩 168 字节**，下行命令（`ping` 触发带预览的遥测）嵌套更深。栈 3072 → 4096，状态 / 遥测 / 应答发布不再把 380 字节的配置结构体放在该栈上。
- **系统事件任务栈只剩约 600 字节**：每次（重）联网都要在它上面跑完起网页、起 MQTT、休眠排程、OTA 自检这一串。栈 2304 → 3072（`sdkconfig.defaults`）。
- **大图 URL 刷图报 `download OOM`**（连刷几张后，857 KB 的 JPEG）：整块图片缓冲过去是在收到响应头之后才分配，那时传过来的数据已经把空闲块切碎。现在在传输开始前先预留、一读到 `Content-Length` 就收缩到实际大小；放不下的文件报 `need 857KB, max block …KB`。
- **URL 取原生帧或大 JPEG/PNG 在成功刷过一张图之后被拒**（`need 937KB, max block 832KB` 等，真机发现）。网页轮询留下的 TCP 控制块会把空闲 PSRAM 切开；现在响应头之后按空闲块分最多 3 段读入（第一段不再预留 64 KB——TLS 缓冲此时已分配），JPEG/PNG 经回调顺序读分段缓冲，原生帧同样流式刷屏。
- **渲染任务消息和小对象把空闲 PSRAM 切开**（真机发现）。约 19 KB 的任务消息每次都从堆上分配，lwIP、MQTT、cJSON 的几百字节对象也都在 PSRAM 里；它们一旦落在 MQTT 缓冲区上方，就成了分割空闲区的隔板。现在消息改用启动时预留的 3 个槽位，其下方留一个 20 KB 的空洞收留小对象。
- **大 JPEG/PNG 解码期间 PSRAM 几乎耗尽**（让这么大的图能取回之后才暴露）：857 KB 的 JPEG 解码时，本体 857 KB、解码器工作池 48 KB、RGB 缓冲同时驻留 PSRAM，那几秒内空闲一度只剩约 2 KB。现在超过 700 KB 的 JPEG / PNG 在读正文之前就拒绝（`image >700KB limit`，屏幕保留上一画面）；原生帧是流式刷屏、不解码，仍按 1280 KB 上限。
- **URL 刷图颗粒粗、灰字带彩点**（真机可见）。过去图片在解码分辨率上抖动——1600×1200 的 JPEG 是 400×300，小图更低——再把墨点最近邻放大，屏上每个抖动点是一块 4×4 像素，宽标志图是 6×6。再加上只有六种墨色、没有灰，按通道做的误差扩散会把红、黄、蓝混进灰色文字：一张灰色标志图里 11% 的像素是彩色的。新增 `main/img_dither.c`：先平滑放大，再按整屏分辨率抖动（`imageQuality: quality` 时屏上每个像素一个墨点，`speed` 时 800×600），直接写进原生帧；接近灰色的像素只取黑白（同一张标志图降到 1.8%）。最近墨色从每像素六次浮点距离计算改为查表，一张图的抖动从约 29 秒（抖动 + 放大采样）降到 5.7 秒。墨色的参考值也走和图片相同的阶调曲线：过去纯色区域每个像素都会留下几级“误差”被一路往后带，数值饱和后把一股误差推进相邻的颜色。
- **长文本一屏在逐像素求值上花约 37 秒**——比面板自己的刷新还久。每个像素都要重新解码一遍 UTF-8 找到字位，再把画布里每个图元的包围盒（在外部内存里）测一遍。现在每次渲染只列一次字位，每一列建一张“哪些图元覆盖该行”的表：一段长文从 83.7 秒降到 53.1 秒，输出的帧逐字节不变。
- **每次 URL 原生帧刷图之后，遥测都不带预览图**（72 小时长测发现，54 次全部如此）。提交上一帧时 960 KB 的正文还占着内存，121 KB 的预览生成不出来。现在先释放正文。
- **开机时的面板探测约每三次有一次让 `panelOk=false` 持续整个开机周期**：只试两次、间隔 50 毫秒，而主片驱动 IC 可能需要更久。现在最长重试约 1 秒。
- **`displayUrl` / `proxyImage` 不跟随跳转**（`HTTP status 302`）：CDN、签名地址、短链接都会跳转，而 `esp_http_client` 只在 `esp_http_client_perform()` 里处理。现在跟随最多 5 跳（复用 IDF 的 `esp_http_client_set_redirection()`，支持相对与绝对地址、http → https；https 页面仍不能降级到 http）。
- **升级写 Flash 期间可能进入休眠或被原图上传打断**：升级进行中两者都会被拒绝。
- URL 升级改为在刷屏任务上下载（整机唯一栈足够深的任务），不再新建 12 KB 专用任务；失败后自行恢复 MQTT 与休眠排程。
- **URL 刷图堆损坏**（HTTP / MQTT / CYCLE 唤醒图）：码流缓冲被提前释放又二次释放，1.3.4 起的回归。
- **深层嵌套 JSON 导致重启**：HTTP、CT-Prov（含 BLE）、MQTT 下行全部受影响，解析前限制嵌套深度。
- **`devName` 超 4000 字节触发 abort**：限制 32 字节并返回错误。
- **JPEG 尺寸计算 32 位回绕可堆溢出**：改 64 位并限制尺寸；大照片改为 1/8 解码后整数抽样，不再直接失败。
- **PNG 解码失败泄漏** RGB 缓冲。
- **CYCLE 多条路径永不休眠**（短按按键、配网关闭时未联网、开机拿不到 IP）：按键松开和联网时补布防，离线开机用最大窗口兜底。
- OTA / URL 下载期间 MQTT 不再被 3 秒自动重试拉起；URL 升级失败网页如实提示并轮询 `otaState`。
- 网页：设备名不再被轮询冲掉；画质开关不再连带保存未确认的工作模式；常开设备不再因残留的 `sleepMin` 被显示成定时刷新（此前点保存会把设备切到定时休眠）；上传不可解码图片、浏览器禁用存储不再静默失败；运行时长显示真实值。
- 出厂手势需双键持续按住；BLE 进入防重入；`sleepMin` 加上限且定时器失败不再重启循环；NVS 写入失败不再 abort；配网窗口 15 分钟硬上限；出厂重置同时清除蓝牙配对。
- **`wakeSec` 默认恢复为 120 秒**（此前被悄悄改成 600）。
- **`getMqttParam` 不再回传 MQTT 密码**（改为 `hasPassword`）；更换 broker 或用户名时空密码不再沿用旧密码，QA 工具新增 `--mqtt-password`。
- 汉字点阵改用 **Noto Sans CJK SC**、ASCII 点阵改用 **Noto Sans Mono CJK SC**（均为 OFL 1.1）；恢复 qrcodegen MIT 声明。
- 新增安全说明文档；QA gate 绑定设备实际固件版本、全跳过不算通过；`frame_convert.py` 改为真实的原生帧布局。
- 未配置 MQTT broker 时不再每 5 秒空转重试；保存新配置后清除上一次的错误，测试连接不会误报旧错误。
- 新增按需读取的诊断接口 `GET /api/v1/system/getDiag`：`heap`（堆余量）与 `stackMin`（各任务最小剩余栈）。不放进 `getDevInfo`——网页每隔几秒轮询它，1.3.10 首版把诊断塞进去后每次轮询多耗 5 KB 内部 RAM。
- 新增主机回归测试 `python3 tools/run_host_tests.py`（发布脚本会自动跑；含整屏抖动的 39 项检查，以及与 `frame_convert.pack_native` 的逐字节对比）。`main/img_dither.c` 单独按 `-O2` 编译，其余文件仍是 `-Og`：这个内核在 `-Og` 下一张图要 8.8 秒，`-O2` 下 5.7 秒，它是自成一体的数值代码并有主机测试，以及上机核对工具 `tools/fix_verification.py`（已接入 `qa_gate.py --tier candidate`，在 1.3.9 固件上会逐项报失败；同时核对每次 URL 刷图和升级失败后 MQTT 恢复、内部 RAM 余量）。；新增 72 小时业务节奏长测 `tools/soak_long.py`（本机起图片服务、可接串口、逐轮落盘，不改设备配置）。
- 上机验证范围：**一台** ESP32-C61HR2 台架机（STA + 网页服务 + TCP MQTT），镜像是用 `tools/build_release.sh` 从本源码和本 `sdkconfig.defaults` 构建的 `dist/ek410.bin`（sha256 前缀 `44b0e0576535`；编译零告警，主机测试 8/8）：`tools/fix_verification.py` **10/10**（深层 JSON、`devName` 长度、MQTT 密码不回传、内部 RAM 余量、URL 升级失败可见且 MQTT 恢复、`http://` 被拒、URL 刷图、原生帧夹在图片之间、本地上传 OTA 往返、`sleepMin` 上限）；另把六个画面——一段长文、带两个二维码的画布、四张 URL 图片——先在上一个镜像上、再在本镜像上刷出，并从设备读回它保存的帧（`GET /api/v1/display/lastFrame`）对比：长文与画布的帧逐字节相同（192 万像素 0 差异），灰色标志图的彩色像素从 11.3% 降到 1.8%，从发请求到刷完的时间长文由 83.7 秒降到 52.6 秒、图片由 83–88 秒降到 61–66 秒。在本镜像上连续三次 URL 原生帧之后遥测预览都重新生成（此前 54 次全部缺失）；“速度优先”模式也测过，设置已恢复。上一个镜像 `2c5ba1cc5801`（同一份源码，不含抖动、文本、预览、面板探测的改动）跑过 13 步边界 soak（10 步显示、3 步按预期拒绝、零重启）和 72 小时长测的前 13.2 小时：383 轮，无意外结果、无重启——它的串口日志暴露了预览缺失。更早的 `f541da6db01e` 跑过 27 步刷屏 soak（20 步显示、7 步按预期拒绝、零重启）和真实 HTTPS URL 升级**失败**路径（`otaState=failed`，`ESP_ERR_INVALID_VERSION`，MQTT 恢复，未重启）；`5fc910f9736a` 是在残留的 `build/` 目录里构建的，系统事件任务栈仍是 2304（余量 640 而不是 1408）。以上均已被取代。72 小时长测（`tools/soak_long.py`）在发布当天 13:00 于本镜像上重新开始：打 `v1.3.10` 标签时它跑了半小时（15 轮，无意外结果），结果尚未出来。
- **真机上发现、本版未修**（详见 `docs/c61_memory_allocation_report.md` 第 11.5 节）：**JPEG / PNG 越大，画面越软**（解码输出只能用最大空闲 PSRAM 块剩下的部分；网页轮询时空闲分成约 800 KB + 230 KB 两块）：1600×1200 的 JPEG 只在文件约 400 KB 以内才解到 400×300（¼），再大到上限都是 200×150（⅛）——实测 66 KB → 400×300、624 KB → 200×150（当时还空闲 432 KB，但分成 230 KB 与 197 KB 两块）；2400×1800 的 JPEG 始终是 300×225；PNG 是逐级变粗（420 KB 的 1600×1200 PNG → 320×240）；现在会经平滑放大，所以损失的是细节，不再是颗粒。让正文避开最大块，或改用 RGB565 解码输出，可把 ¼ 的分界点提到约 640 KB 乃至上限；**每次刷屏之后保存上一帧约需 5 秒**（擦除并重写 1 MB 的 `lastfrm` 分区，再生成预览）：此时面板已经显示新画面，只是任务要到这之后才报告完成，属原有逻辑；**渐进式 JPEG 无法解码**（报 `JPEG decode fail`）；**内部 RAM 在每次启动的某个时刻只剩 8 字节**（全新开机 50 秒时 `getDiag.heap.minFreeInt` 已是 8；Wi-Fi 初始化时还有 64 KB，MQTT 启动时 19.4 KB，稳态 22 KB——启动从未因此失败，但哪一步把水位压到这里还没定位；这也意味着长测里的 `minFreeInt` 反映不了运行期的低点，只能看每轮的 `freeInt` / `largestInt`）；刷图后 PSRAM 最大连续块仍可能变小，但 URL 正文已改为最多 3 段读入并由 JPEG/PNG 回调消费，业务上不再因此拒图。
- **尚未上机验证**：MQTTS、SoftAP 与 BLE 配网、CYCLE 休眠与电池下的唤醒图、MQTT 下行命令、URL 升级的**成功**路径（失败路径已用真实 HTTPS 验证；设备只接受 `https://` 地址，成功路径需要一台设备信任的公网主机上的正式镜像）、多台设备；72 小时长测已在本镜像上重新开始（上一个镜像 `2c5ba1cc5801` 跑了 13 小时：383 轮，无意外结果、无重启，正是它暴露了预览缺失）。

## [1.3.9] — 2026-11-23

### Fixed

- Add `mqtt_restore_after_temp_stop()` and use it for URL TLS (incl. SoftAP+STA), OTA fail restore, HTTP/CT-Prov MQTT save-fail after stop.
- `mqtt_stop` takes the mutex before cancelling the start-retry timer (busy return no longer strands deferred_heap recovery).

### 中文

- 统一临时 stop 后恢复；SoftAP 下 URL/OTA 也会拉回 MQTT；stop busy 不再误掐重试定时器。

## [1.3.8] — 2026-11-23

### Fixed

- MQTT `deferred_heap` no longer sticks forever: `mqtt_stop` re-arms start-retry on STA; coalesced `mqtt_start` arms retry; URL TLS release kicks retry after failed restore.
- `mqttReason` reports `deferred_heap` only while largest internal block is actually too small (else `connecting`).

### 中文

- 修复 MQTT deferred_heap 粘连：stop 后重武装重试、URL 刷屏失败强制 kick、状态不再假粘连。

## [1.3.7] — 2026-11-23

### Fixed

- Render queue supersede now publishes MQTT completion `error` ack (no stranded `queued`).
- CYCLE `sleep_timer` spawn failure clears `s_entering` and re-arms (no sticky sleep gate).
- SUBSCRIBE-fail teardown uses timer retry if stop-task create fails.
- `mqtt_publish_telemetry` / `publish_up` return broker publish success; `ping` acks honestly.
- SoftAP hibernate save toasts deferred sleep instead of false "sleeping".
- `setMqttParam` restores MQTT if NVS save fails after a preparatory stop.
- Proxy image HTTP open failure calls `url_tls_release`.
- Deep-sleep abort (panel busy / provisioning) sends follow-up MQTT `error` ack.
- Last-frame flash write failure invalidates meta and aborts capture.

### 中文

- 队列丢弃补完成 ack；sleep 定时器 spawn 回滚；zombie stop 定时器重试；telemetry/ping 诚实；SoftAP hibernate toast；NVS 失败恢复 MQTT；proxy TLS 释放；深睡推迟补 ack；lastfrm 写失败清 meta。

## [1.3.6] — 2026-11-23

### Fixed

- MQTT SUBSCRIBE failure tears down the client (no zombie `mqtt_is_started` session).
- `rx_reset` no longer frees `rxBuf` without the client mutex (DISCONNECT vs stop race).
- MQTT/HTTP `sleep_now` / hibernate report error when spawn fails (no false success ack).
- Deep-sleep waits longer for `mqtt_stop` before forcing Wi‑Fi off.
- `render_text` OOM / fill failure clears `lastDisplayOk` so completion `cmd_ack` is honest.
- SoftAP MQTT save reply-loss path no longer POSTs `testMqtt` (poll `getDevInfo` only).
- MQTT uplink publish retries mutex take and logs `evtlog` on final drop (no silent ack loss).

### 中文

- SUBSCRIBE 失败销毁会话；rx_reset 不再无锁释放；休眠/休眠 ack 诚实；深睡延长 mqtt_stop 等待；文本 OOM 刷新 lastDisplayOk；SoftAP 边缘禁止 testMqtt；publish 互斥重试并记日志。

## [1.3.5] — 2026-11-23

### Fixed

- MQTT fragment reassembly holds the client mutex so `mqtt_stop` cannot free `rxBuf` mid-copy.
- Panel stream/URL paths honor `epd_commit_display` failure (no false lastfrm / displayed).
- SoftAP open restores MQTT if Wi-Fi bringup fails after `mqtt_stop`.
- SoftAP/BLE close re-enters `sleep_on_sta_online` so CYCLE `wakeUrl` is not skipped.
- MQTT `clear` / `render_text` / `render_canvas` publish completion `cmd_ack` after the panel job.
- SPA editor no longer double-toasts success; Markdown push waits for `displayBusy` like the editor.
- `testMqtt` / SoftAP keep_live / session paths require STA for `connected`.

### Changed

- `CMakeLists.txt` sets `PROJECT_VER` from `VERSION` so `esp_app_desc` matches `fwVersion`.

### 中文

- 分片重组与 stop 互斥；刷屏 commit 失败如实上报；SoftAP 半开失败恢复 MQTT；配网关闭补跑 wakeUrl；MQTT 刷屏完成 ack；SPA 推屏 toast/等待修正；connected 统一要求 STA；镜像版本绑定 VERSION。

## [1.3.4] — 2026-11-23

### Fixed

- CYCLE sleep: button-wake provisioning no longer sets `s_cycleStarted` early, so GOT_IP after SoftAP/BLE close can arm the wake window again.
- MQTT uplink publish (`cmd_ack` / status) holds the client mutex so `mqtt_stop` cannot destroy the client mid-send.
- SoftAP httpd pause incomplete drops the sticky pause claim (resume) so SoftAP/LAN web can self-heal; if httpd is still up the claim is cleared immediately.
- BOOT (IO9) factory reset now `esp_restart()` like button/HTTP factory.
- URL Quality dither failure frees the RGB buffer (was leaking hundreds of KB PSRAM).
- `uploadFrame` finish returns error on size mismatch / commit failure (HTTP reports failure).
- `sleep_now` / hibernate refuse SoftAP with an explicit error instead of HTTP/MQTT success + silent no-op.
- Last-frame flash: write body before header; stream verifies CRC before painting the panel.
- `getMqttParam.connected` requires STA (aligned with `getDevInfo.mqttConnected`).

### Changed

- `tools/build_release.sh` runs `bump_version --check` + `gen_www.py` before build.
- `gen_www.py` uses gzip `mtime=0` for deterministic `www_html.h`.
- README SoftAP SSID docs use `EK410_<MAC6>` (matches firmware).

### 中文

- 修复按键唤醒后 CYCLE 睡眠可能永不布防、MQTT 发布与 stop 竞态、httpd pause 粘连、IO9 出厂不重启、Quality dither 泄漏、上传误报成功、SoftAP 下休眠假成功、lastfrm CRC/写序、MQTT connected 语义。
- 发布脚本增加版本/网页预检；gzip 确定性；README SoftAP SSID 文案对齐。

## [1.3.3] — 2026-11-23

### Changed

- LAN MQTT “Test connection” now saves then polls `getDevInfo` (same path as SoftAP); no longer blocks on sync `testMqtt`.

### Fixed

- MQTT display commands (`clear` / `render_text` / `render_canvas` / `display_url`) publish `cmd_ack` status `queued` on accept (was `ok` + detail `queued`), matching HTTP and CHANGELOG async semantics.
- Fragmented MQTT downlink chunk gap/overflow/orphan mid-chunk now returns `cmd_ack` error `fragment desync` instead of silent drop.

### 中文

- LAN「测试 MQTT」与 SoftAP 一致：保存后轮询状态，不再同步卡在 testMqtt。
- 刷屏类下行即时 ack 状态改为 `queued`；分片失步/溢出时上报 `fragment desync`。

## [1.3.2] — 2026-11-20

### Added

- Web local firmware upload (`POST /api/v1/system/uploadFirmware`) alongside HTTPS URL OTA; pending-verify reboot after success.
- Markdown mode: Spectra-6 background and text color controls (preview + push).

### Changed

- System page desktop layout: full-width 2-column cards (work mode / OTA stay wide).
- MQTT QoS option labels use standard QoS 0/1/2 wording; topic details copy cleaned up.

### Fixed

- STA/LAN MQTT start no longer pauses httpd (pause was leaving the device IP unreachable).
- Local OTA upload failure restores MQTT and re-arms cycle sleep; busy MQTT stop refuses the upload.
- HTTPS URL OTA now stops MQTT before download (same as local upload), refuses when upload is busy, and restores MQTT + sleep on failure / task spawn failure.
- SoftAP “Test connection” only reuses a live MQTT session when the form is unchanged since last load/save; dirty saves without an HTTP ack report unknown instead of trusting the old session; baseline is locked to the submitted payload so edits during the request stay dirty; post-save `loadCfg` keeps local MQTT edits; oversize CA errors re-enable Save/Test buttons.
- Cold-boot STA join: recoverable disconnects during `wifi_sta_start()` (ASSOC_FAIL 203 / AUTH_FAIL / handshake / no-AP) trigger up to 3 quick in-flight reconnects instead of waiting the full 20s timeout; settle delay after disconnect raised to 250ms.

### 中文

- 网页支持本地固件上传；Markdown 可调背景/文字六色。
- System 桌面端双列布局；QoS 文案规范化。
- 修复 STA 起 MQTT 误停局域网网页、OTA 失败后未恢复 MQTT/休眠、SoftAP 测试误报旧会话成功（含保存无应答与请求中再编辑）；保存后回填不覆盖本地新编辑；超长 CA 不再卡死按钮。
- HTTPS URL OTA 与本地上传对齐：先停 MQTT、busy 互斥、失败恢复 MQTT/休眠。
- 冷启动首次关联失败（如 reason=203）在连接等待窗口内快速重试，不再傻等 20 秒。

## [1.3.1] — 2026-11-19

### Changed

- Single firmware image: SoftAP XOR BLE CT-Prov in-process (no dual OTA SKU / reboot switch).
- NimBLE enabled in `sdkconfig.defaults`; PAGE/MAIN toggle NimBLE without changing boot slot.
- Release entry: `tools/build_release.sh` / `flash_release.sh` → one `dist/ek410.bin` (legacy `*_dual_sku.sh` are aliases). SoftAP↔BLE smoke: `ct_prov_xor_test.py`.
- Keep SoftAP-oriented Wi-Fi buffer defaults; do not merge old BLE-SKU tighter RX sizes into the single image.
- MQTT fragmented commands transfer the reassembly buffer to the cmd queue (no second full copy); OOM / size / queue-full return explicit acks.
- Event log: no full rewrite on download; HTTP stream snapshots then sends outside the mutex; header persist every 8 lines (sector 0 only); boot recovers incomplete tails; compact only when over capacity.
- Async display HTTP/MQTT accept replies use `queued` / `queue full` / `sleep pending`; SoftAP shows event-log unavailable on old partition tables.
- `mqtt_stop()` returns success/busy; BLE/SoftAP enter use `mqtt_stop_wait()` and abort+restore on timeout (no NimBLE start over a live MQTT client).
- Stop telemetry timer only after taking the MQTT mutex; `mqtt_restart()` / CT-Prov disable propagate stop failure so a busy client keeps periodic telemetry.
- BLE exit: coalesce heap, lean `wifi_init` after NimBLE, httpd before wifi_init + retry timer; `wifi_sta_reconnect_saved(0)` starts Wi‑Fi after teardown; `mqtt_stop` cancels start-retry so MQTT cannot restart mid-BLE.
- MQTT broker change (HTTP `setMqttParam` + CT-Prov `config.set`): stop old client first, then persist host/CA, then start — busy stop keeps old NVS and live connection.
- `cfg_set_mqtt_ca_pem` / `cfg_set_mqtt_attr` return NVS errors; CA write rolls back RAM on failure; Web reports `mqtt CA save failed` / `mqtt config save failed` instead of false OK.
- QA gate: `tools/qa_gate.py` + `qa_lib` (smoke/candidate/soak, JSON statuses); plan in `docs/qa_automation.md`.
- LAN Web: embed gzip `INDEX_HTML` (~63KB wire), chunked send, `max_open_sockets=3`; cold boot uses lean Wi‑Fi buffers; MQTT requires `largest_int≥10KB`; defer httpd until STA online so opening the device IP no longer triggers `wifi:mem fail` / `phy_track_pll` NO_MEM abort.
- Product loops: `mqttReason` / `provError` / `displayBusy` / `sleepDeferred` / batterySense; SoftAP+BLE Web entry; port↔transport warn; OTA confirm on GOT_IP/httpd; sleep/MQTT-busy/display completion surfaced in SPA.
- SoftAP+MQTT: pause SoftAP httpd → start MQTT → resume lean httpd (2 sockets); skip telemetry preview while SoftAP up so customers can join home Wi‑Fi and see `mqttConnected` before closing the hotspot.
- SoftAP MQTT test UX: reply `setMqttParam` before pause; UI polls `getDevInfo` (no racing `testMqtt`); pause API returns real stop status; `mqtt_open` checks task create; QoS change forces reconnect; expose `mqttLastError` / `mqttInfraOk`.

### 中文

- 单镜像：SoftAP 与 BLE CT-Prov 进程内互斥启停，不再切换 OTA SKU。
- 发布入口改为 `build_release.sh` / `flash_release.sh`，只产出一份 `ek410.bin`；旧双 SKU 脚本名保留为别名。
- MQTT 分片所有权转交队列；事件日志下载不再全分区擦写；旧分区表上 Web 明确显示日志不可用。
- 更换 MQTT broker：先停旧客户端再写 NVS；停止忙时保留旧配置与旧连接。
- MQTT CA / broker 持久化失败会返回错误；CA 写失败时回滚内存中的 PEM。
- 自动化验收入口 `qa_gate.py`（smoke / candidate / soak）与方案文档。
- 局域网打开设备 IP 不再因首页过大 / 内部堆过紧而重启：gzip 首页、lean Wi‑Fi、MQTT 堆门槛、STA 未上线时推迟 httpd。
- 产品闭环：MQTT/配网失败原因、刷屏忙闲、睡眠推迟、端口协议告警、SPA 开 BLE。
- SoftAP 下可连 MQTT：短停网页腾堆 → 起 MQTT → 瘦身 httpd 恢复；遥测在 SoftAP 期跳过预览图。
- SoftAP「测试 MQTT」不再与停 httpd 竞态：先回保存响应再启动；前端轮询状态；QoS 变更会重连。

---

## [1.3.0] — 2026-11-17

### Added

- Dual OTA SKU: SoftAP (`ek410`) + BLE CT-Prov (`ek410_ble`); `tools/build_dual_sku.sh` / `flash_dual_sku.sh` / `ct_prov_dual_test.py`.
- NeoLink CT-Prov SoftAP + BLE provisioning (`docs/ct_prov.md`).
- Cycle power mode: configurable online window `wakeSec` (30–600, default 120) via SoftAP / HTTP / MQTT; DeviceTypes `ek410_Eink` updated.
- Hardware RESET / power-on: exit SoftAP/BLE handoff and restore flash `lastfrm` (CamThink logo if empty).
- Deep sleep: turn off status LED, panel rail, and battery sense before `esp_deep_sleep_start`.

### Changed

- SoftAP / BLE idle auto-close default **2 minutes**.
- BLE SKU warms Wi-Fi STA for scan after NimBLE (reduced RX buffers / BA win).

### Fixed

- SoftAP web: desktop first paint no longer flashes the mobile dock layout (FOUC).
- Wi-Fi `esp_wifi_init` `NO_MEM` after NimBLE blocking NeoLink scan.

### 中文

- SoftAP / BLE 双 OTA 镜像与 NeoLink CT-Prov；cycle 在线窗 `wakeSec` 可配。
- 硬件 RESET 退出配网并恢复上次画面；深睡前关灯与面板供电。
- SoftAP 网页桌面端首屏不再闪手机布局；修复 BLE 后 Wi‑Fi 扫描初始化失败。

---

## [1.2.2] — 2026-11-16

### Added

- Persist last successful panel frame in flash (`lastfrm` partition, 960000B native 4bpp).
- HTTP `GET /api/v1/display/getLastFrameMeta` and `GET /api/v1/display/lastFrame`.
- SoftAP: auto-load current panel into content preview; "Load from panel" button.

### 中文

- 成功刷屏后把当前画面写入 Flash；Web/API 可读取并预览。

---

## [1.2.1] — 2026-11-16

### Added

- SoftAP `POST /api/v1/display/proxyImage` — device STA fetches a remote image so the Web UI can preview same-origin (no browser CORS / SoftAP WAN dependency).
- Image mode: preview-first gate — push to panel only after URL/local preview is ready; push uses browser Spectra-6 dither + `uploadFrame`.
- Repo formalization: bilingual README, `docs/`, `VERSION` / `main/version.h`, `tools/bump_version.py`.

### Changed

- Centralized firmware version string (`EK410_VERSION_STRING`) via `main/version.h`.
- Asset layout: `assets/brand/`, `assets/splash/`; UI design preview under `docs/design/`.

### 中文

- 新增设备代拉图片预览接口；网页先预览再推屏。
- 版本号统一由根目录 `VERSION` + `main/version.h` 管理。
- 仓库目录与双语 README 整理为正式工程结构。

---

## [1.2.0] — 2026-11-13

### Added

- Image quality mode (Quality / Speed) persisted in NVS; SoftAP + power API.
- URL image stage progress text on panel (Quality path).
- SoftAP image URL / local upload / Markdown / canvas editor paths.

### Fixed

- SoftAP sheet / editor layout on phone; MQTT auto-connect after STA.
- English on-panel error strings for URL decode failures.

### 中文

- 图片质量档位、URL 刷屏阶段提示、SoftAP 显示与配网体验完善。

---

## [1.1.0] — 2026-11-12

### Added

- SoftAP config SPA (`main/www`), NeoMind MQTT topics, OTA dual-partition rollback.
- Panel bring-up on VE071A / EK410 pin map (`pindefine.h`).

### 中文

- SoftAP 配置页、NeoMind MQTT、OTA 回滚；面板引脚定稿。

---

## [1.0.0] — 2026-11-11

### Added

- Initial ESP32-C61 firmware skeleton: Wi-Fi, config NVS, EPD709 driver path.

### 中文

- 首个可构建固件骨架。

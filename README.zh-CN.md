# EK410

<p align="center">
  <img src="assets/readme/EK410-Front-01-Alpine-Lake.jpg" alt="EK410 Spectra 6 — 高山湖" width="48%" />
  &nbsp;
  <img src="assets/readme/EK410-Front-05-Tiger.jpg" alt="EK410 Spectra 6 — 老虎" width="48%" />
</p>

[![Platform](https://img.shields.io/badge/platform-ESP32--C61-blue)]()
[![ESP-IDF](https://img.shields.io/badge/ESP--IDF-5.5-orange)]()
[![Version](https://img.shields.io/badge/version-1.3.20-blue)](VERSION)
[![License](https://img.shields.io/badge/license-Dual--License-red)](LICENSE)

**CamThink** 7.09″ Spectra 6 电子墨水屏固件。

[English](README.md) · [变更记录](CHANGELOG.md) · [文档](docs/) · [CamThink Wiki](https://wiki.camthink.ai/zh-Hans/docs/epaper-ek410-series/ek410-overview) · [许可](LICENSE) · [GitHub](https://github.com/camthink-ai/EK410)

| | |
|---|---|
| **产品** | EK410 · CamThink 电子墨水屏 |
| **主控** | ESP32-C61HR2 · 8MB Flash（兼容 N8 / N16）· 2MB PSRAM |
| **面板** | Spectra 6 · 逻辑 1600×1200（网页亦可 1200×1600）· 六色 |
| **固件** | [`VERSION`](VERSION) → **1.3.20** |
| **平台** | [NeoMind](https://wiki.camthink.ai) · 设备类型 `ek410_Eink` |
| **源码** | [github.com/camthink-ai/EK410](https://github.com/camthink-ai/EK410) |

---

## 概览

EK410 是偏电池场景的墨水屏终端：SoftAP / BLE 配网、内嵌 Web、NeoMind MQTT；双 OTA 槽用于升级回滚。SoftAP 与 BLE CT-Prov 共用 **同一固件**（进程内互斥）。断电后面板保持最后一帧；在线时 Wi‑Fi / MQTT 会自动重连。

```
┌────────────────────────────────────────────────────────────┐
│  SoftAP 网页  ·  NeoLinker CT-Prov  ·  NeoMind MQTT / HTTP │
├────────────────────────────────────────────────────────────┤
│  单镜像 ek410 — MAIN SoftAP（蓝）XOR PAGE BLE（青）        │
│  ota_0 / ota_1 = 升级回滚（同一二进制）                     │
├────────────────────────────────────────────────────────────┤
│  Spectra 6 面板 · lastfrm · AW9523B RGB / 电源             │
└────────────────────────────────────────────────────────────┘
```

详见 [docs/ct_prov.md](docs/ct_prov.md)。

---

## 功能

- **SoftAP + Web** — Wi‑Fi / MQTT / 图片 / 画布 / Markdown / 电源 / OTA；Display **横 / 竖**画布（默认 1600×1200；竖屏 1200×1600）
- **[NeoLinker](https://github.com/camthink-ai/NeoLinker) CT-Prov** — SoftAP HTTP + BLE GATT（单镜像，SoftAP XOR BLE）
- **显示** — 整帧上传、URL 拉取、画布、Markdown；JPEG EXIF 方向；上次画面存 `lastfrm`
- **NeoMind MQTT** — `device/ek410_Eink/{deviceId}/uplink|downlink`；平时瘦心跳（仅帧变更后带预览）；全刷期间暂停 MQTT
- **电源** — 常开 / 定时刷新（`sleepMin` + `wakeSec`）/ 休眠；MAIN+PAGE 关机；深睡关灯与面板供电
- **可靠性** — Wi‑Fi 指数退避重连；退出 BLE 后恢复 MQTT；刷屏中 `uploadFrame` 立刻回 `panel busy`；硬件 RESET 退出配网并恢复上次画面（无内容则 CamThink logo）

### SoftAP 推图

1. 本地上传 **或** URL → 设备 `proxyImage`（STA）→ 内容预览  
2. 适应方式 / 六色预览 → **推屏** → 浏览器量化 → `uploadFrame`  
3. 模式 Tab 旁可选 **横 / 竖**（浏览器 `localStorage`）；Overview 同步  

MQTT / 唤醒 URL 仍走设备侧 `displayUrl`（固件逻辑坐标仍为横屏）。

---

## 按键与指示灯

| 操作 | 行为 |
|------|------|
| **MAIN** 长按约 2.5s | 开 SoftAP（`EK410_<MAC6>` / 默认 `12345678`，可在「系统 → 安全」修改与重置 → `http://192.168.4.1`）· 蓝 |
| **MAIN** 短按 | 热点或 BLE 开着时退出；否则只重新布防 CYCLE 在线窗 |
| **PAGE** 长按约 2.5s | 进入 / 退出 BLE CT-Prov · 青 |
| **MAIN+PAGE** 按住约 2.5s 松手 | 关机（深睡；**仅 MAIN** 可唤醒） |
| **MAIN+PAGE** 按住 ≥ 约 6s | 恢复出厂（覆盖关机；保留 device id） |
| 深睡 **MAIN** / **PAGE** / 定时器 | 短按 / 定时唤醒仅重新联网；持续长按 **PAGE** ≥ 2.5s 直进 BLE CT-Prov，持续长按 **MAIN** ≥ 2.5s 直进 SoftAP |
| 硬件 **RESET** | 退出 SoftAP/BLE handoff · 恢复上次画面 |
| 芯片 **BOOT**（IO9） | 开机约 50 ms 时读到低电平则恢复出厂（检修用）。IO9 是启动模式选择脚：复位全程按住会进入 ROM 下载模式 |

| 灯色 | 含义 |
|------|------|
| 蓝闪 | SoftAP 配网 |
| 橙闪 | 正在连接 / 重连 Wi‑Fi（深睡唤醒后开机刷屏期间也是橙闪） |
| 青闪 | BLE 配网 |
| 绿灯常亮 | 正常运行（STA 已连接）或未配网待机 |
| 红色短闪 | 故障（配网 / OTA / 面板），不会常亮 |
| 紫色快闪 | OTA 进行中 |
| 深睡灭灯 | LED 与面板供电已关闭 |

SoftAP / BLE 空闲自动关闭：**2 分钟**（有操作会续期）；即使仍有客户端连着，最长 **15 分钟**也会关闭。

---

## 电源模式

| 模式 | 行为 |
|------|------|
| `always` | 常醒；`sleepNow` 或 MAIN+PAGE 关机 → 深睡，直到按键 / 定时器唤醒 |
| `cycle` | 醒来后在线 `wakeSec` 秒（30–600，默认 **120**），再睡 `sleepMin` 分钟。开机后一直连不上网络也会在最长窗口（600 秒）后休眠，路由器不在也不会耗尽电池 |
| `hibernate` | 睡到 MAIN/PAGE（保存参数时可能立刻睡；SoftAP 下保存则在热点关闭时睡） |

深睡唤醒只重新连 Wi‑Fi / MQTT。要再开 SoftAP 或 BLE，醒着后长按即可。

---

## 快速开始

**环境：** ESP-IDF **5.5.x**，目标 `esp32c61`。

```bash
. $HOME/esp/esp-idf-5.5/export.sh
cd /path/to/EK410

idf.py set-target esp32c61          # 仅首次
idf.py build
idf.py -p PORT flash monitor
```

### 便捷脚本

```bash
bash tools/build_release.sh        # 发布用：从 sdkconfig.defaults 重新生成配置 → dist/ek410.bin 与 dist/ek410-v<VERSION>.zip
bash tools/flash_release.sh PORT    # 烧 bootloader + 分区表 + 镜像（双槽同镜像）
```

更多：[docs/zh/development.md](docs/zh/development.md) · [tools/README.md](tools/README.md)。

---

## 仓库结构

```
EK410/
├── VERSION · LICENSE · CHANGELOG.md
├── CMakeLists.txt · partitions.csv · sdkconfig.defaults
├── main/                 # 固件（wifi / mqtt / http / ct_prov / app_epd / www/…）
├── tools/                # gen_www、bump_version、构建/烧录辅助
├── assets/               # 品牌与开机资源
└── docs/                 # 硬件、API、CT-Prov、开发
```

`build/`、`dist/`、`sdkconfig`、`managed_components/` 已加入 `.gitignore`。

---

## 版本管理

| 文件 | 作用 |
|------|------|
| [`VERSION`](VERSION) | 权威版本号 |
| [`main/version.h`](main/version.h) | 固件内嵌 |
| [`CHANGELOG.md`](CHANGELOG.md) | 发布说明 |
| Git tag | `v1.3.20` |

```bash
python3 tools/bump_version.py --check
python3 tools/bump_version.py 1.3.20
git tag -a v1.3.20 -m "EK410 v1.3.20"
```

---

## 文档索引

仓库 `docs/` 侧重固件侧说明（引脚、HTTP API、CT-Prov、编译）。完整产品文档（快速入门、Web 控制台、显示三模式、电源模式、MQTT）见正式发布的 **[CamThink Wiki · E-Paper EK410 系列](https://wiki.camthink.ai/zh-Hans/docs/epaper-ek410-series/ek410-overview)**（[English](https://wiki.camthink.ai/docs/epaper-ek410-series/ek410-overview)）。

| 内容 | 仓库（中文） | 仓库（EN） | CamThink Wiki |
|------|--------------|------------|---------------|
| 产品概述 | — | — | [Wiki](https://wiki.camthink.ai/zh-Hans/docs/epaper-ek410-series/ek410-overview) |
| 快速入门 | — | — | [Wiki](https://wiki.camthink.ai/zh-Hans/docs/epaper-ek410-series/ek410-quick-start) |
| SoftAP / BLE / Wi‑Fi / MQTT 界面 | — | — | [Wiki](https://wiki.camthink.ai/zh-Hans/docs/epaper-ek410-series/user-guide/ek410-softap-provisioning) |
| 内容显示（图片 / 编辑器 / Markdown） | — | — | [Wiki](https://wiki.camthink.ai/zh-Hans/docs/epaper-ek410-series/user-guide/ek410-display-content) |
| 电源管理 | — | — | [Wiki](https://wiki.camthink.ai/zh-Hans/docs/epaper-ek410-series/user-guide/ek410-power-management) |
| 硬件 | [docs/zh/hardware.md](docs/zh/hardware.md) | [docs/hardware.md](docs/hardware.md) | [Wiki 规格](https://wiki.camthink.ai/zh-Hans/docs/epaper-ek410-series/hardware-guide/ek410-specifications) |
| HTTP API | [docs/zh/api.md](docs/zh/api.md) | [docs/api.md](docs/api.md) | [Wiki](https://wiki.camthink.ai/zh-Hans/docs/epaper-ek410-series/software-guide/ek410-http-api) |
| MQTT 协议 | — | — | [Wiki](https://wiki.camthink.ai/zh-Hans/docs/epaper-ek410-series/software-guide/ek410-mqtt-protocol) |
| CT-Prov / [NeoLinker](https://github.com/camthink-ai/NeoLinker) | — | [docs/ct_prov.md](docs/ct_prov.md) | [Wiki 配网](https://wiki.camthink.ai/zh-Hans/docs/epaper-ek410-series/user-guide/ek410-softap-provisioning) |
| 开发 | [docs/zh/development.md](docs/zh/development.md) | [docs/development.md](docs/development.md) | [Wiki](https://wiki.camthink.ai/zh-Hans/docs/epaper-ek410-series/software-guide/ek410-development-environment) |
| 安全说明 | [docs/zh/security.md](docs/zh/security.md) | [docs/security.md](docs/security.md) | — |
| 工具 | [tools/README.md](tools/README.md) | — | — |

---

## NeoMind

配好 Wi‑Fi + MQTT 后，设备出现在 NeoMind → 设备（待审批）。设备类型：**NeoMind-DeviceTypes** / `ek410_Eink`。平台文档：[wiki.camthink.ai](https://wiki.camthink.ai)。

---

## 许可

**双许可证**（社区版 + 商业版），与 [camthink-ai/ne301](https://github.com/camthink-ai/ne301) 同模式。见 [`LICENSE`](LICENSE)。

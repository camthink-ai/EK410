# EK410

<p align="center">
  <img src="assets/readme/EK410-Front-01-Alpine-Lake.jpg" alt="EK410 Spectra 6 — Alpine Lake" width="48%" />
  &nbsp;
  <img src="assets/readme/EK410-Front-05-Tiger.jpg" alt="EK410 Spectra 6 — Tiger" width="48%" />
</p>

[![Platform](https://img.shields.io/badge/platform-ESP32--C61-blue)]()
[![ESP-IDF](https://img.shields.io/badge/ESP--IDF-5.5-orange)]()
[![Version](https://img.shields.io/badge/version-1.3.20-blue)](VERSION)
[![License](https://img.shields.io/badge/license-Dual--License-red)](LICENSE)

**CamThink** 7.09″ Spectra 6 e-ink display firmware.

[中文文档](README.zh-CN.md) · [Changelog](CHANGELOG.md) · [Docs](docs/) · [CamThink Wiki](https://wiki.camthink.ai/docs/epaper-ek410-series/ek410-overview) · [License](LICENSE) · [GitHub](https://github.com/camthink-ai/EK410)

| | |
|---|---|
| **Product** | EK410 · CamThink E-Ink Display |
| **SoC** | ESP32-C61HR2 · 8MB flash (N8/N16 compatible) · 2MB PSRAM |
| **Panel** | E Ink Spectra 6 · logical 1600×1200 (web also 1200×1600) · 6 colors |
| **Firmware** | [`VERSION`](VERSION) → **1.3.20** |
| **Platform** | [NeoMind](https://wiki.camthink.ai) · device type `ek410_Eink` |
| **Source** | [github.com/camthink-ai/EK410](https://github.com/camthink-ai/EK410) |

---

## Overview

EK410 is a battery-friendly e-ink endpoint: SoftAP / BLE provisioning, embedded web console, NeoMind MQTT, and dual OTA slots for upgrade rollback. SoftAP and BLE CT-Prov share **one firmware** (mutually exclusive in-process). The panel keeps the last image when powered down; Wi‑Fi and MQTT reconnect automatically while online.

```
┌────────────────────────────────────────────────────────────┐
│  SoftAP web  ·  NeoLinker CT-Prov  ·  NeoMind MQTT / HTTP  │
├────────────────────────────────────────────────────────────┤
│  One image ek410 — MAIN SoftAP (blue) XOR PAGE BLE (cyan)  │
│  ota_0 / ota_1 = firmware upgrade rollback (same binary)   │
├────────────────────────────────────────────────────────────┤
│  Spectra 6 panel · lastfrm flash · AW9523B RGB + power     │
└────────────────────────────────────────────────────────────┘
```

Details: [docs/ct_prov.md](docs/ct_prov.md).

---

## Features

- **SoftAP + web console** — Wi‑Fi / MQTT / image / canvas / Markdown / power / OTA; Display **Land / Port** canvas (default 1600×1200; portrait 1200×1600)
- **[NeoLinker](https://github.com/camthink-ai/NeoLinker) CT-Prov** — SoftAP HTTP + BLE GATT (one image, SoftAP XOR BLE)
- **Display** — upload frame, URL fetch, canvas, Markdown; JPEG EXIF orientation; last frame in `lastfrm`
- **NeoMind MQTT** — `device/ek410_Eink/{deviceId}/uplink|downlink`; lean heartbeat (preview only after a frame change); MQTT paused during a full refresh
- **Power** — always / cycle (`sleepMin` + `wakeSec`) / hibernate; MAIN+PAGE power-off; deep sleep cuts LED & panel rail
- **Resilience** — Wi‑Fi exponential reconnect; MQTT restored after BLE exit; `uploadFrame` refused with `panel busy` during refresh; HW RESET leaves provisioning and restores last frame (or CamThink logo)

### SoftAP push flow

1. Upload **or** URL → device `proxyImage` (STA) → content preview  
2. Fit / Spectra-6 preview → **Push** → browser dither → `uploadFrame`  
3. Optional **Land / Port** beside the mode tabs (browser `localStorage`); Overview follows the same orientation  

MQTT / wake URL still use on-device `displayUrl` (landscape logical coordinates).

---

## Buttons & LEDs

| Control | Action |
|---------|--------|
| **MAIN** hold ~2.5s | SoftAP on (`EK410_<MAC6>` / default `12345678`, customizable in **System → Security** → `http://192.168.4.1`) · blue |
| **MAIN** short press | Leave SoftAP or BLE if either is up; otherwise re-arms the cycle online window only |
| **PAGE** hold ~2.5s | Enter / exit BLE CT-Prov · cyan |
| **MAIN+PAGE** hold ~2.5s then release | Power off (deep sleep; **MAIN** wake only) |
| **MAIN+PAGE** hold ≥ ~6s | Factory reset (overrides power-off; device id preserved) |
| Deep sleep **MAIN** / **PAGE** / timer | Short press / timer wakes and reconnects only; sustained **PAGE** hold ≥ 2.5s enters BLE CT-Prov directly; sustained **MAIN** hold ≥ 2.5s enters SoftAP directly |
| Hardware **RESET** | Exit SoftAP/BLE handoff · restore last frame |
| Chip **BOOT** (IO9) | Factory reset when it reads low ~50 ms after boot (service function). IO9 is the boot-mode strap: holding it across reset enters the ROM download mode instead |

| LED | Meaning |
|-----|---------|
| Blue blink | SoftAP provisioning |
| Orange blink | Wi‑Fi joining / reconnecting (also during boot paint after a deep-sleep wake) |
| Cyan blink | BLE provisioning |
| Green solid | Running OK (STA up) or unprovisioned idle |
| Red pulse | Fault (provisioning / OTA / panel) — never sticky |
| Purple fast blink | OTA in progress |
| Off in deep sleep | LED + panel rail powered down |

SoftAP / BLE idle auto-close: **2 minutes** (activity extends), with a **15 minute** hard cap even while a client is still attached.

---

## Power modes

| Mode | Behavior |
|------|----------|
| `always` | Stay awake; `sleepNow` or MAIN+PAGE power-off → deep sleep until a wake key / timer |
| `cycle` | After wake, stay online `wakeSec` (30–600, default **120**), then sleep `sleepMin` minutes. A boot that never gets an IP still sleeps after the max window (600 s), so a missing router cannot drain the battery |
| `hibernate` | Sleep until MAIN/PAGE (save param may sleep immediately; saved under SoftAP it sleeps when the hotspot closes) |

Deep-sleep wake reconnects Wi‑Fi / MQTT only. Open SoftAP or BLE again with a long-press after the unit is awake.

---

## Quick start

**Requirements:** ESP-IDF **5.5.x**, target `esp32c61`.

```bash
. $HOME/esp/esp-idf-5.5/export.sh
cd /path/to/EK410

idf.py set-target esp32c61          # first time only
idf.py build
idf.py -p PORT flash monitor
```

### Convenience scripts

```bash
bash tools/build_release.sh        # releases: fresh config from sdkconfig.defaults → dist/ek410.bin & dist/ek410-v<VERSION>.zip
bash tools/flash_release.sh PORT    # flash bootloader + table + image (both OTA slots)
```

More: [docs/development.md](docs/development.md) · [tools/README.md](tools/README.md).

---

## Repository layout

```
EK410/
├── VERSION · LICENSE · CHANGELOG.md
├── CMakeLists.txt · partitions.csv · sdkconfig.defaults
├── main/                 # firmware (wifi, mqtt, http, ct_prov, app_epd, www/…)
├── tools/                # gen_www, bump_version, build/flash helpers
├── assets/               # brand & splash sources
└── docs/                 # hardware, API, CT-Prov, development
```

`build/`, `dist/`, `sdkconfig`, `managed_components/` are gitignored.

---

## Versioning

| Artifact | Role |
|----------|------|
| [`VERSION`](VERSION) | Canonical SemVer |
| [`main/version.h`](main/version.h) | Embedded string |
| [`CHANGELOG.md`](CHANGELOG.md) | Release notes |
| Git tag | `v1.3.20` |

```bash
python3 tools/bump_version.py --check
python3 tools/bump_version.py 1.3.20
git tag -a v1.3.20 -m "EK410 v1.3.20"
```

---

## Documentation

Repo `docs/` covers firmware-facing details (pins, HTTP API, CT-Prov, build). For the full product guide (Quick Guide, Web console walkthrough, Display modes, power modes, MQTT), use the published **[CamThink Wiki · E-Paper EK410 Series](https://wiki.camthink.ai/docs/epaper-ek410-series/ek410-overview)** ([中文](https://wiki.camthink.ai/zh-Hans/docs/epaper-ek410-series/ek410-overview)).

| Topic | Repo (EN) | Repo (中文) | CamThink Wiki |
|-------|-----------|-------------|---------------|
| Product overview | — | — | [Wiki](https://wiki.camthink.ai/docs/epaper-ek410-series/ek410-overview) |
| Quick start | — | — | [Wiki](https://wiki.camthink.ai/docs/epaper-ek410-series/ek410-quick-start) |
| SoftAP / BLE / Wi‑Fi / MQTT UI | — | — | [Wiki](https://wiki.camthink.ai/docs/epaper-ek410-series/user-guide/ek410-softap-provisioning) |
| Display (Image / Editor / Markdown) | — | — | [Wiki](https://wiki.camthink.ai/docs/epaper-ek410-series/user-guide/ek410-display-content) |
| Power modes | — | — | [Wiki](https://wiki.camthink.ai/docs/epaper-ek410-series/user-guide/ek410-power-management) |
| Hardware | [docs/hardware.md](docs/hardware.md) | [docs/zh/hardware.md](docs/zh/hardware.md) | [Wiki specs](https://wiki.camthink.ai/docs/epaper-ek410-series/hardware-guide/ek410-specifications) |
| HTTP API | [docs/api.md](docs/api.md) | [docs/zh/api.md](docs/zh/api.md) | [Wiki](https://wiki.camthink.ai/docs/epaper-ek410-series/software-guide/ek410-http-api) |
| MQTT protocol | — | — | [Wiki](https://wiki.camthink.ai/docs/epaper-ek410-series/software-guide/ek410-mqtt-protocol) |
| CT-Prov / [NeoLinker](https://github.com/camthink-ai/NeoLinker) | [docs/ct_prov.md](docs/ct_prov.md) | — | [Wiki SoftAP / BLE](https://wiki.camthink.ai/docs/epaper-ek410-series/user-guide/ek410-softap-provisioning) |
| Development | [docs/development.md](docs/development.md) | [docs/zh/development.md](docs/zh/development.md) | [Wiki](https://wiki.camthink.ai/docs/epaper-ek410-series/software-guide/ek410-development-environment) |
| Security | [docs/security.md](docs/security.md) | [docs/zh/security.md](docs/zh/security.md) | — |
| Tools | [tools/README.md](tools/README.md) | — | — |

---

## NeoMind

Configure Wi‑Fi + MQTT → device appears under NeoMind → Devices (Pending). Device type: **NeoMind-DeviceTypes** / `ek410_Eink`. Platform docs: [wiki.camthink.ai](https://wiki.camthink.ai).

---

## License

**Dual-License** (Community + Commercial), same model as [camthink-ai/ne301](https://github.com/camthink-ai/ne301). See [`LICENSE`](LICENSE).

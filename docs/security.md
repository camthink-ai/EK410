# Security notes

Source: [github.com/camthink-ai/EK410](https://github.com/camthink-ai/EK410)

Status as of firmware 1.3.15. Read this before deploying units outside a lab
or before the first production flash.

## What is protected

- **HTTP API authentication & LAN HTTP disable (v1.3.15+).** No universal default
  password is shipped. First-time admin username/password initialization
  (`setAuth`) is restricted to the physical SoftAP interface (`192.168.4.1`)
  and stored as a salted SHA-256 hash (`epcfg` NVS); unconfigured STA/LAN
  business requests are rejected with `403`. Once configured, HTTP routes
  (except `/`, `authStatus`, and SoftAP `ctprov`) require HTTP Basic Auth,
  with a 10 s `429` lockout after 5 consecutive failures. Units managed purely
  over MQTT can also set `lanHttpEnabled=false` (via Web UI or MQTT
  `set_security`) so port 80 is only served during physical SoftAP sessions.
- **HTTPS OTA** verifies the server certificate against the bundled CA list,
  accepts `https://` only, refuses a redirect down to `http://`, and runs
  `url_guard_allow` on the initial URL and every redirect hop (blocking
  loopback / RFC1918 / CGNAT / link-local / multicast / reserved IPs).
- **HTTPS image fetch** (`displayUrl`, `wakeUrl`, `proxyImage`) verifies the
  server certificate too. Plain `http://` image URLs are allowed; their
  content has no integrity protection, but decoding is bounds- and
  size-checked. Since v1.3.13, `url_guard_allow_lan` permits RFC1918 / CGNAT /
  IPv6 ULA hosts for intranet deployments while blocking loopback,
  link-local (`169.254/16`, `fe80::/10`), unspecified (`::`), multicast,
  NAT64, and reserved ranges across initial URLs and redirect hops; DNS
  failure is fail-closed.
- **Local and URL OTA** require the new image's `esp_app_desc_t.project_name`
  to be `ek410` before the boot partition is switched.
- **MQTTS** verifies by default (`tlsVerify`: bundled CAs, or a custom CA PEM).
  "Verify off" disables verification and is labelled insecure in the web UI.
- **BLE CT-Prov** uses ephemeral non-bonding LE Secure Connections
  encryption (no persistent LTK stored across sessions) before its GATT
  characteristics can be read or written.
- **Secrets are write-only over the API**: `getWifiParam` and `getMqttParam`
  return `hasPassword`, never the password.
- **Input limits**: HTTP bodies ≤ 16 KB, CT-Prov bodies ≤ 4 KB, JSON nesting
  ≤ 8 levels, image dimensions and allocation sizes bounded.

## What is not protected (current design)

- **Local HTTP is plaintext** (no TLS server on ESP32-C61 due to internal RAM
  limits): HTTP Basic Auth protects against casual/unauthorized LAN access,
  but traffic on the local subnet is unencrypted. Disable `lanHttpEnabled`
  after provisioning on untrusted/shared networks and manage units over MQTTS.
- **The SoftAP password is the fixed `12345678`** on every unit.
- **Firmware images are not signed** (no Secure Boot) and **flash / NVS are
  not encrypted**: credentials at rest are readable with physical access, and
  OTA trust rests on TLS server authentication plus on nobody untrusted
  reaching the upload route.
- **BLE pairing is Just-Works** (no MITM protection): any nearby phone can
  provision a device whose BLE window is open.
- **MQTT downlink commands run as-is.** Whoever can publish to the device's
  downlink topic controls it (`reboot`, `sleep_now`, `set_power`,
  `display_url`, …).

## Decisions to take before mass production

1. **A per-unit SoftAP password** (derived from the device id, shown on the
   setup screen) instead of `12345678`.
2. **Secure Boot V2 with signed app images, flash encryption and NVS
   encryption.** These burn eFuses, need key management and a factory flashing
   step, and cannot be added to units already in the field without physical
   access — they have to be decided before the first production flash.
3. **Lock the UART download mode** (eFuse) once 2 is in place.
4. On untrusted/shared Wi-Fi networks, initialize admin credentials via SoftAP
   and disable `lanHttpEnabled` so units are controlled exclusively over MQTTS.

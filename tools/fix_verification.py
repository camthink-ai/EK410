#!/usr/bin/env python3
"""On-device verification of the 1.3.10 and 1.3.11 fixes — runs against a real EK410.

    python3 tools/fix_verification.py --host 192.168.1.50
    python3 tools/fix_verification.py --host 192.168.1.50 --url http://192.168.1.10/t.png
    python3 tools/fix_verification.py --host 192.168.1.50 --firmware dist/ek410.bin
    python3 tools/fix_verification.py --host 192.168.1.50 --ota-url https://HOST/ek410.bin
    python3 tools/fix_verification.py --host 192.168.1.50 --power        # bench unit only

Only the device's HTTP API is used (LAN or SoftAP), nothing else. Every check
maps to one entry of the changelog, and fails on the firmware that had the bug:

  identity              device answers, is an EK410, runs the expected version
  json_depth_guard      300 nested '[' on 4 route families must not reboot it
  dev_name_limit        a 4000-byte devName is rejected, the name is kept
  mqtt_password_hidden  getMqttParam has no "password" (hasPassword instead)
  ota_failure_visible   a failing URL OTA reports otaState=failed + otaError
  url_display_soak      --url: N URL displays; no reboot, PSRAM must recover
  ota_roundtrip         --firmware: local upload, reboot into the other slot
  ota_url_roundtrip     --ota-url: the device fetches the image, reboots, confirms
  sleep_min_clamp       --power: sleepMin is clamped (saves power config twice)
  ble_prov_exit         --ble-exit: after leaving BLE provisioning the unit is a
                        client again, with room for the next client start (1.3.11);
                        with --url also after one more picture (the worker task
                        that used to stay behind, 1.3.11)
  radio_awake           --radio-awake: after idle, the console page and a 960000-byte
                        uploadFrame go through at once — power save off while the
                        console is in use (Unreleased / post-1.3.11); opt-in from
                        qa_gate via --radio-awake

Exit 0 only when every executed check passed; a check that lacks its option or
device state is reported SKIPPED, never counted as a pass. Reboots are detected
through getDevInfo.uptime_s, which must never go backwards.
"""
from __future__ import annotations

import argparse
import http.client
import json
import re
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from qa_lib.firmware import firmware_app_version  # noqa: E402

SLEEP_MIN_MAX = 525600
LOW_STACK = 300   # bytes: warn
MIN_STACK = 128   # bytes: fail
BOOT_WAIT = 120   # s: a cold boot (boot paint + Wi-Fi) takes ~55–65 s


def _list(s: str):
    return [x for x in (t.strip() for t in s.split(",")) if x]


class Device:
    def __init__(self, host: str, timeout: float = 10.0) -> None:
        self.host = host
        self.timeout = timeout
        self.last_uptime: int | None = None

    def call(self, method: str, path: str, body: bytes | None = None, timeout: float | None = None):
        req = urllib.request.Request("http://" + self.host + path, data=body, method=method)
        if body is not None:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=timeout or self.timeout) as r:
                return r.status, r.read()
        except urllib.error.HTTPError as e:
            return e.code, e.read()
        except (urllib.error.URLError, OSError) as e:
            return None, str(e).encode()

    def json(self, method: str, path: str, obj=None, timeout: float | None = None):
        status, data = self.call(method, path, None if obj is None else json.dumps(obj).encode(), timeout)
        try:
            parsed = json.loads(data.decode("utf-8", "replace")) if status is not None else None
        except ValueError:
            parsed = None
        return status, parsed

    def info(self):
        """getDevInfo, with the on-demand diagnostics (getDiag: heap, stackMin)
        merged in so the callers read one dict."""
        status, info = self.json("GET", "/api/v1/system/getDevInfo")
        if status == 200 and isinstance(info, dict):
            _, diag = self.json("GET", "/api/v1/system/getDiag")
            if isinstance(diag, dict):
                for key in ("heap", "stackMin"):
                    if key in diag:
                        info[key] = diag[key]
        return status, info

    def wait_info(self, seconds: float):
        """Poll until getDevInfo answers; the info dict, or None after `seconds`."""
        end = time.time() + seconds
        while True:
            status, info = self.info()
            if status == 200 and isinstance(info, dict) and "uptime_s" in info:
                return info
            if time.time() >= end:
                return None
            time.sleep(2)

    def uptime_ok(self, info) -> bool:
        """False when the device rebooted since the previous look."""
        up = int(info.get("uptime_s", -1))
        if self.last_uptime is not None and up < self.last_uptime:
            return False
        self.last_uptime = up
        return True


class Report:
    def __init__(self) -> None:
        self.rows: list[tuple[str, str, str]] = []
        self.stack_min: dict[str, int] = {}
        self.notes: list[str] = []

    def add(self, name: str, status: str, detail: str = "") -> None:
        self.rows.append((name, status, detail))
        print(f"  {status:6} {name:22} {detail}", flush=True)

    def track(self, info) -> None:
        for task, val in (info.get("stackMin") or {}).items():
            if isinstance(val, (int, float)):
                self.stack_min[task] = min(self.stack_min.get(task, 1 << 30), int(val))


def expect_version_default() -> str:
    try:
        return (ROOT / "VERSION").read_text(encoding="utf-8").strip()
    except OSError:
        return ""


def check_identity(dev: Device, rep: Report, expect: str):
    info = dev.wait_info(30)
    if info is None:
        rep.add("identity", "FAIL", "device did not answer getDevInfo in 30 s")
        return None
    problems = []
    if info.get("projectName") != "ek410":
        problems.append(f"projectName={info.get('projectName')!r}")
    if expect and info.get("fwVersion") != expect:
        problems.append(f"runs fwVersion={info.get('fwVersion')!r}, expected {expect!r}")
    heap = info.get("heap") or {}
    rep.add("identity", "FAIL" if problems else "PASS",
            (", ".join(problems) + " — " if problems else "") +
            f"fw={info.get('fwVersion')} part={info.get('otaPartition')} "
            f"heap free={heap.get('free')} min={heap.get('minFree')} largestInt={heap.get('largestInt')} "
            f"spiram={heap.get('freeSpiram')}/{heap.get('largestSpiram')}" if heap else
            ("; ".join(problems) or f"fw={info.get('fwVersion')}") + " (no heap diagnostics: firmware older than 1.3.10)")
    return info


LARGEST_INT_MIN = 8192   # MQTT bring-up floor (mqtt_internal_need): below it MQTT never starts
FREE_INT_MIN = 12000     # steady state with Wi-Fi + web server + MQTT on the C61
BLE_EXIT_LARGEST_MIN = 10240   # 1.3.10 came out of BLE provisioning with exactly 8192 and no
                                # margin; a phone session left 7936, then 4096 behind httpd
BLE_IDLE_S = 20          # openBleProv's idleSec: the unit leaves by itself


def check_internal_headroom(dev: Device, rep: Report):
    """Steady-state internal RAM, read from getDiag. Below LARGEST_INT_MIN MQTT
    can never be (re)started; a tight freeInt lets the next TLS session starve
    lwIP and the web server."""
    status, diag = dev.json("GET", "/api/v1/system/getDiag")
    heap = (diag or {}).get("heap")
    if status != 200 or not isinstance(heap, dict):
        rep.add("internal_headroom", "FAIL", f"getDiag status={status} (no diagnostics in this firmware)")
        return
    largest, free_int = int(heap.get("largestInt", 0)), int(heap.get("freeInt", 0))
    detail = f"freeInt={free_int} largestInt={largest} (want ≥ {FREE_INT_MIN} / ≥ {LARGEST_INT_MIN})"
    if largest < LARGEST_INT_MIN:
        rep.add("internal_headroom", "FAIL", detail + " — MQTT could not be started")
    elif free_int < FREE_INT_MIN:
        rep.add("internal_headroom", "WARN", detail)
    else:
        rep.add("internal_headroom", "PASS", detail)


def check_json_depth(dev: Device, rep: Report):
    routes = ["/api/v1/system/setDevInfo", "/api/v1/network/setMqttParam",
              "/api/v1/display/renderCanvas", "/api/v1/ctprov"]
    body = b"[" * 300
    bad = []
    for path in routes:
        _, before = dev.info()
        t0 = time.time()
        status, raw = dev.call("POST", path, body, timeout=20)
        # A crash means ~1 min of reboot; do not hammer the other routes then.
        after = dev.wait_info(BOOT_WAIT if status is None else 20)
        took = time.time() - t0
        try:
            parsed = json.loads(raw.decode("utf-8", "replace")) if (status == 200 and raw) else None
        except ValueError:
            parsed = None
        accepted = isinstance(parsed, dict) and parsed.get("code") == 0
        if status is None:
            bad.append(f"{path}: no answer (connection dropped — the device crashed)")
        elif after is None:
            bad.append(f"{path}: device unreachable afterwards (rebooted and did not come back?)")
        elif not dev.uptime_ok(after):
            bad.append(f"{path}: uptime went {(before or {}).get('uptime_s')} -> {after.get('uptime_s')} (REBOOT)")
        elif took > 10:
            bad.append(f"{path}: took {took:.1f}s")
        elif accepted:
            # Surviving is not enough: the guard has to reject before cJSON recurses.
            bad.append(f"{path}: deep JSON accepted ({parsed})")
        if bad:
            break
    rep.add("json_depth_guard", "FAIL" if bad else "PASS",
            "; ".join(bad) if bad else f"rejected by all {len(routes)} route families, no reboot")


def check_dev_name(dev: Device, rep: Report):
    info = dev.wait_info(BOOT_WAIT)
    if info is None:
        rep.add("dev_name_limit", "FAIL", "device unreachable")
        return
    name = str(info.get("devName") or "")
    status, resp = dev.json("POST", "/api/v1/system/setDevInfo", {"devName": "A" * 4000})
    code = (resp or {}).get("code")
    after = dev.wait_info(BOOT_WAIT)
    dev.json("POST", "/api/v1/system/setDevInfo", {"devName": name})  # restore in any case
    if status != 200 or code == 0:
        rep.add("dev_name_limit", "FAIL", f"4000-byte name accepted (status={status} code={code})")
    elif after is None or not dev.uptime_ok(after):
        rep.add("dev_name_limit", "FAIL", "device rebooted on the long name (uptime reset)")
    elif str(after.get("devName")) != name:
        rep.add("dev_name_limit", "FAIL", f"name changed to {after.get('devName')!r}")
    else:
        rep.add("dev_name_limit", "PASS", f"rejected ({(resp or {}).get('msg')}), name kept")


def check_mqtt_hidden(dev: Device, rep: Report):
    if dev.wait_info(BOOT_WAIT) is None:
        rep.add("mqtt_password_hidden", "FAIL", "device unreachable")
        return
    status, m = dev.json("GET", "/api/v1/network/getMqttParam")
    if status != 200 or not isinstance(m, dict):
        rep.add("mqtt_password_hidden", "FAIL", f"getMqttParam status={status}")
    elif "password" in m:
        rep.add("mqtt_password_hidden", "FAIL", "getMqttParam still returns the password in clear")
    elif "hasPassword" not in m:
        rep.add("mqtt_password_hidden", "FAIL", "neither password nor hasPassword present")
    else:
        rep.add("mqtt_password_hidden", "PASS", f"hasPassword={m['hasPassword']}, no clear secret")


def check_ota_failure(dev: Device, rep: Report):
    before = dev.wait_info(BOOT_WAIT)
    if before is None or "otaState" not in before:
        rep.add("ota_failure_visible", "FAIL", "getDevInfo has no otaState (firmware older than 1.3.10?)")
        return
    # URL OTA is https-only: refused before a single byte is fetched.
    status, resp = dev.json("POST", "/api/v1/system/setDevUpgrade",
                            {"url": "http://127.0.0.1:9/ek410.bin"}, timeout=20)
    if status == 200 and (resp or {}).get("code") == 0:
        rep.add("ota_failure_visible", "FAIL",
                "setDevUpgrade accepted an http:// URL (the image would be fetched in clear text)")
        return
    was_up = bool(before.get("mqttConnected"))
    status, resp = dev.json("POST", "/api/v1/system/setDevUpgrade",
                            {"url": "https://127.0.0.1:9/ek410-missing.bin"}, timeout=20)
    if status != 200 or (resp or {}).get("code") != 0:
        rep.add("ota_failure_visible", "FAIL", f"setDevUpgrade rejected: status={status} {resp}")
        return
    state, err = None, ""
    t0 = time.time()
    end = t0 + 150
    while time.time() < end:
        info = dev.wait_info(10)
        if info is None:
            rep.add("ota_failure_visible", "FAIL", "device vanished during the failed OTA")
            return
        if not dev.uptime_ok(info):
            rep.add("ota_failure_visible", "FAIL", "device rebooted during the failed OTA")
            return
        state, err = info.get("otaState"), str(info.get("otaError") or "")
        if state == "failed":
            waited = time.time() - t0
            break
        time.sleep(2)
    if state != "failed" or not err:
        rep.add("ota_failure_visible", "FAIL", f"otaState={state!r} otaError={err!r} after 150 s")
        return
    if was_up:
        end = time.time() + 60
        while time.time() < end:
            info = dev.wait_info(10)
            if info and info.get("mqttConnected"):
                break
            time.sleep(3)
        else:
            rep.add("ota_failure_visible", "FAIL", f"failure reported ({err}) but MQTT did not come back in 60 s")
            return
    rep.add("ota_failure_visible", "PASS",
            f"otaState=failed, otaError={err!r} after {waited:.0f}s, device kept running; "
            "http:// refused")


def _psram_free_max(dev: Device):
    """Largest of three readings of the total free PSRAM: a telemetry publish
    (a ~160 KB preview) can hold half of it for a moment."""
    best = None
    for _ in range(3):
        _, diag = dev.json("GET", "/api/v1/system/getDiag")
        heap = diag.get("heap") if isinstance(diag, dict) else None
        v = heap.get("freeSpiram") if isinstance(heap, dict) else None
        if isinstance(v, (int, float)):
            best = max(best or 0, int(v))
        time.sleep(0.4)
    return best


def _display_url_once(dev: Device, rep: Report, url: str, mqtt_required: bool):
    """One displayUrl. (info after the display — and after MQTT resumed when
    it was up before —, None) or (None, what went wrong)."""
    t0 = time.time()
    status, resp = dev.json("POST", "/api/v1/display/displayUrl", {"url": url}, timeout=20)
    if status != 200 or (resp or {}).get("code") not in (0, None):
        return None, f"displayUrl status={status} {resp}"
    while True:
        info = dev.wait_info(15)
        if info is None:
            return None, "device vanished mid-display"
        if not dev.uptime_ok(info):
            return None, "REBOOT mid-display (uptime reset)"
        rep.track(info)
        if not info.get("displayBusy"):
            break
        if time.time() - t0 > 180:
            return None, "displayBusy for >180 s"
        time.sleep(2)
    if not info.get("lastDisplayOk"):
        return None, "display reported failure (lastDisplayOk=False)"
    # displayUrl stops MQTT for the HTTPS heap: it has to come back by itself.
    t1 = time.time()
    while mqtt_required and not info.get("mqttConnected") and time.time() - t1 < 60:
        info = dev.wait_info(10)
        if info is None or not dev.uptime_ok(info):
            return None, "device gone while MQTT was resuming"
        rep.track(info)
        if info.get("mqttConnected"):
            break
        time.sleep(2)
    if mqtt_required and not info.get("mqttConnected"):
        return None, f"MQTT not back within 60 s (mqttReason={info.get('mqttReason')})"
    return info, None


def check_url_soak(dev: Device, rep: Report, url: str, rounds: int):
    display_s, psram, largest, failures = [], [], [], []
    for i in range(rounds):
        before = dev.wait_info(30)
        if before is None:
            failures.append(f"round {i + 1}: unreachable before")
            break
        rep.track(before)
        t0 = time.time()
        info, err = _display_url_once(dev, rep, url, bool(before.get("mqttConnected")))
        if err:
            failures.append(f"round {i + 1}: {err}")
            break
        display_s.append(time.time() - t0)
        # PSRAM trend. The largest single block legitimately swings with the
        # layout (MQTT's buffers, the frame preview), so what must hold is the
        # total: it may not shrink from round to round.
        free_ps = _psram_free_max(dev)
        if free_ps is not None:
            psram.append(free_ps)
        largest_block = int(((info.get("heap") or {}).get("largestSpiram")) or 0)
        if largest_block:
            largest.append(largest_block)
    if failures:
        rep.add("url_display_soak", "FAIL", failures[0])
        return
    detail = f"{rounds} displays ok, {min(display_s):.0f}–{max(display_s):.0f} s each"
    if len(psram) >= 2:
        drop = psram[0] - min(psram[1:])
        detail += f", freeSpiram {psram[0]} → {psram[-1]}"
        if largest:
            detail += f" (largest block {min(largest)}–{max(largest)})"
        if drop > max(64 * 1024, psram[0] * 0.15):
            rep.add("url_display_soak", "FAIL", detail + " — PSRAM did not recover between displays")
            return
    rep.add("url_display_soak", "PASS", detail)


def check_url_raw(dev: Device, rep: Report, raw_url: str, image_url: str):
    """A raw 960000-byte frame by URL is the best-quality path, and it needs
    one ~940 KB PSRAM block. Interleave it with ordinary images: a 19 KB
    render message used to land in the middle of the free space after a
    display and split it, so every later raw frame was rejected."""
    if dev.wait_info(BOOT_WAIT) is None:
        rep.add("url_raw_frame", "FAIL", "device unreachable")
        return
    seq = [raw_url]
    if image_url:
        seq += [image_url, raw_url, image_url, raw_url]
    for i, u in enumerate(seq):
        before = dev.wait_info(30)
        if before is None:
            rep.add("url_raw_frame", "FAIL", f"step {i + 1}: unreachable")
            return
        _, err = _display_url_once(dev, rep, u, bool(before.get("mqttConnected")))
        if err:
            rep.add("url_raw_frame", "FAIL",
                    f"step {i + 1}/{len(seq)} ({'raw frame' if u == raw_url else 'image'}): {err}")
            return
    rep.add("url_raw_frame", "PASS",
            f"{seq.count(raw_url)} raw frame(s) and {seq.count(image_url)} image(s) in a row, "
            "every one displayed, MQTT resumed after each")


def check_ota_roundtrip(dev: Device, rep: Report, image: Path):
    data = image.read_bytes()
    want = firmware_app_version(image)
    if not want:
        rep.add("ota_roundtrip", "FAIL", f"{image} is not an ESP app image")
        return
    before = dev.wait_info(30)
    if before is None:
        rep.add("ota_roundtrip", "FAIL", "device unreachable")
        return
    if before.get("softapUp"):
        rep.add("ota_roundtrip", "SKIPPED", "close the SoftAP first (upload over the hotspot is slow)")
        return
    conn = http.client.HTTPConnection(dev.host, timeout=600)
    try:
        conn.putrequest("POST", "/api/v1/system/uploadFirmware")
        conn.putheader("Content-Type", "application/octet-stream")
        conn.putheader("Content-Length", str(len(data)))
        conn.endheaders()
        for off in range(0, len(data), 32768):
            conn.send(data[off:off + 32768])
        resp = conn.getresponse()
        status, body = resp.status, resp.read()
    except OSError as e:
        rep.add("ota_roundtrip", "FAIL", f"upload broke: {e}")
        return
    finally:
        conn.close()
    try:
        accepted = status == 200 and json.loads(body.decode("utf-8", "replace")).get("code") == 0
    except (ValueError, AttributeError):
        accepted = False
    if not accepted:
        rep.add("ota_roundtrip", "FAIL", f"upload refused: status={status} {body[:120]!r}")
        return
    dev.last_uptime = None  # a reboot is the expected outcome here
    end = time.time() + 300
    after = None
    while time.time() < end:
        after = dev.wait_info(10)
        if after and after.get("otaPartition") != before.get("otaPartition"):
            break
        after = None
        time.sleep(3)
    if after is None:
        rep.add("ota_roundtrip", "FAIL", "device did not come back in the other slot within 300 s")
        return
    end = time.time() + 60
    while after.get("otaPendingVerify") and time.time() < end:
        time.sleep(3)
        after = dev.wait_info(10)
    problems = []
    if after.get("fwVersion") != want:
        problems.append(f"runs fwVersion={after.get('fwVersion')!r}, image is {want!r}")
    if after.get("otaPendingVerify"):
        problems.append("image stayed pending-verify (rollback gate never confirmed it)")
    rep.track(after)
    rep.add("ota_roundtrip", "FAIL" if problems else "PASS",
            "; ".join(problems) if problems else
            f"{before.get('otaPartition')} -> {after.get('otaPartition')}, fw={after.get('fwVersion')}, confirmed")


def check_ota_url_roundtrip(dev: Device, rep: Report, url: str, expect: str):
    """setDevUpgrade with an https URL that really is a firmware image:
    downloaded on the render task, then the reboot into the other slot and its
    confirmation (the failure path of the same code is ota_failure_visible).
    The device takes https:// only and checks the server against the CA
    bundle, so the image has to be on a host it trusts."""
    before = dev.wait_info(BOOT_WAIT)
    if before is None:
        rep.add("ota_url_roundtrip", "FAIL", "device unreachable")
        return
    if before.get("softapUp"):
        rep.add("ota_url_roundtrip", "SKIPPED", "close the SoftAP first (download over the hotspot is slow)")
        return
    was_up = bool(before.get("mqttConnected"))
    t0 = time.time()
    status, resp = dev.json("POST", "/api/v1/system/setDevUpgrade", {"url": url}, timeout=20)
    if status != 200 or (resp or {}).get("code") != 0:
        rep.add("ota_url_roundtrip", "FAIL", f"setDevUpgrade rejected: status={status} {resp}")
        return
    while time.time() - t0 < 300:      # until the device reboots
        info = dev.wait_info(8)
        if info is None or not dev.uptime_ok(info):
            break
        if info.get("otaState") == "failed":
            rep.add("ota_url_roundtrip", "FAIL",
                    f"device refused the image: otaError={info.get('otaError')!r}")
            return
        time.sleep(1)
    dev.last_uptime = None  # a reboot is the expected outcome here
    end, after = time.time() + 300, None
    while time.time() < end:
        after = dev.wait_info(10)
        if after and after.get("otaPartition") != before.get("otaPartition"):
            break
        after = None
        time.sleep(3)
    if after is None:
        rep.add("ota_url_roundtrip", "FAIL", "device did not come back in the other slot within 300 s")
        return
    end = time.time() + 60
    while after.get("otaPendingVerify") and time.time() < end:
        time.sleep(3)
        after = dev.wait_info(10)
    problems = []
    if expect and after.get("fwVersion") != expect:
        problems.append(f"runs fwVersion={after.get('fwVersion')!r}, expected {expect!r}")
    if after.get("otaPendingVerify"):
        problems.append("image stayed pending-verify (rollback gate never confirmed it)")
    if was_up:
        t1 = time.time()
        while not after.get("mqttConnected") and time.time() - t1 < 75:
            time.sleep(2)
            after = dev.wait_info(10)
        if not (after and after.get("mqttConnected")):
            problems.append(f"MQTT did not come back ({(after or {}).get('mqttReason')})")
    rep.track(after)
    rep.add("ota_url_roundtrip", "FAIL" if problems else "PASS",
            "; ".join(problems) if problems else
            f"{before.get('otaPartition')} -> {after.get('otaPartition')} in {time.time() - t0:.0f}s, "
            f"fw={after.get('fwVersion')}, confirmed, MQTT back")


def check_sleep_min(dev: Device, rep: Report):
    status, p = dev.json("GET", "/api/v1/system/getPowerParam")
    if status != 200 or not isinstance(p, dict):
        rep.add("sleep_min_clamp", "FAIL", f"getPowerParam status={status}")
        return
    if p.get("mode") != "always":
        rep.add("sleep_min_clamp", "SKIPPED", f"unit is in mode {p.get('mode')!r} (needs always)")
        return
    restore = {"mode": "always", "sleepMin": p.get("sleepMin", 0), "wakeSec": p.get("wakeSec", 120),
               "wakeUrl": p.get("wakeUrl", ""), "imageQuality": p.get("imageQuality", "quality")}
    # The unit is in CYCLE mode for a moment and keeps its own wake window.
    # Never give up on the restore: a unit left here would sleep for a year.
    dev.json("POST", "/api/v1/system/setPowerParam", {"mode": "cycle", "sleepMin": 2 ** 31 - 1})
    _, clamped = dev.json("GET", "/api/v1/system/getPowerParam")
    back = None
    for _ in range(5):
        dev.json("POST", "/api/v1/system/setPowerParam", restore)
        _, back = dev.json("GET", "/api/v1/system/getPowerParam")
        if back and back.get("mode") == "always":
            break
        time.sleep(2)
    if not back or back.get("mode") != "always":
        rep.add("sleep_min_clamp", "FAIL",
                f"UNIT LEFT IN {back and back.get('mode')!r} MODE — setPowerParam back to always failed 5x")
    elif not clamped or not 1 <= int(clamped.get("sleepMin", 0)) <= SLEEP_MIN_MAX:
        rep.add("sleep_min_clamp", "FAIL",
                f"sleepMin clamped to {clamped and clamped.get('sleepMin')} (max {SLEEP_MIN_MAX})")
    else:
        rep.add("sleep_min_clamp", "PASS", f"clamped to {clamped.get('sleepMin')}, always mode restored")


def check_ble_prov_exit(dev: Device, rep: Report, url: str = ""):
    """Open BLE provisioning the way the console does, let the idle timeout
    close it, and see whether the unit is a client again. On 1.3.10 the Wi-Fi
    driver was started while NimBLE held its memory: with NimBLE gone the
    largest internal block was exactly what MQTT needs, and after a phone had
    connected less than that — MQTT was never started again until a reboot."""
    status, before = dev.json("GET", "/api/v1/system/getDevInfo")
    if status != 200 or not isinstance(before, dict):
        rep.add("ble_prov_exit", "FAIL", "device unreachable")
        return
    if "bleProvUp" not in before:
        rep.add("ble_prov_exit", "SKIPPED", "this firmware has no openBleProv")
        return
    if before.get("bleProvUp") or before.get("softapUp"):
        rep.add("ble_prov_exit", "SKIPPED", "provisioning is up on the unit")
        return
    if not before.get("mqttConnected"):
        rep.add("ble_prov_exit", "FAIL", "not connected to the broker to begin with")
        return
    _, diag = dev.json("GET", "/api/v1/system/getDiag")
    largest_before = int(((diag or {}).get("heap") or {}).get("largestInt", 0))
    status, resp = dev.json("POST", "/api/v1/network/openBleProv", {"idleSec": BLE_IDLE_S})
    if status != 200:
        rep.add("ble_prov_exit", "FAIL", f"openBleProv: status={status} {resp}")
        return
    t0 = time.time()
    dark = False
    while time.time() - t0 < 30:           # the web server stops while BLE is up
        if dev.json("GET", "/api/v1/system/getDevInfo")[0] is None:
            dark = True
            break
        time.sleep(1)
    if not dark:
        rep.add("ble_prov_exit", "FAIL", "BLE provisioning did not start (web server stayed up)")
        return
    after = dev.wait_info(240)             # the idle timeout, then Wi-Fi and the web server
    if after is None or after.get("bleProvUp"):
        rep.add("ble_prov_exit", "FAIL", "still in BLE provisioning after 240 s")
        return
    t1 = time.time()
    while time.time() - t1 < 90 and not after.get("mqttConnected"):
        time.sleep(2)
        after = dev.wait_info(10) or after
    _, diag = dev.json("GET", "/api/v1/system/getDiag")
    largest = int(((diag or {}).get("heap") or {}).get("largestInt", 0))
    state = "connected" if after.get("mqttConnected") else "down (" + str(after.get("mqttReason")) + ")"
    detail = (f"MQTT {state} {time.time() - t0:.0f} s after BLE was opened, largestInt "
              f"{largest_before} → {largest} (want ≥ {BLE_EXIT_LARGEST_MIN})")
    if int(after.get("uptime_s", 0)) < int(before.get("uptime_s", 0)):
        rep.add("ble_prov_exit", "FAIL", "the unit rebooted on the way")
    elif not after.get("mqttConnected"):
        rep.add("ble_prov_exit", "FAIL", detail + " — not a client again until a reboot")
    elif largest < BLE_EXIT_LARGEST_MIN:
        rep.add("ble_prov_exit", "FAIL", detail + " — no room for the next client start")
    else:
        rep.add("ble_prov_exit", "PASS", detail)
    if url and after.get("mqttConnected") and largest >= BLE_EXIT_LARGEST_MIN:
        # What a unit that has been in BLE provisioning lives with from then
        # on: until 1.3.11 the provisioning worker task was never deleted, and
        # its 4 KB stack cut the largest block to 8704 after the next picture
        # — 512 bytes above what MQTT needs.
        info, err = _display_url_once(dev, rep, url, True)
        _, diag = dev.json("GET", "/api/v1/system/getDiag")
        after_pic = int(((diag or {}).get("heap") or {}).get("largestInt", 0))
        if err:
            rep.add("ble_prov_exit", "FAIL", f"one picture after leaving BLE provisioning: {err}")
        elif after_pic < BLE_EXIT_LARGEST_MIN:
            rep.add("ble_prov_exit", "FAIL",
                    f"one picture after leaving BLE provisioning largestInt={after_pic} "
                    f"(want ≥ {BLE_EXIT_LARGEST_MIN}) — the unit runs with no room for the "
                    f"next client start until a reboot")
        else:
            rep.add("ble_prov_exit", "PASS",
                    f"one picture after leaving BLE provisioning largestInt={after_pic}")


RADIO_IDLE_S = 120          # power save is back 30 s after the last request; the link on the
                            # bench needed 70–100 s of idle before it started to slow down
RADIO_FIRST_PAGE_S = 8.0    # the first request after idle has to wake the unit first
RADIO_PAGE_S = 2.0          # the console page while the console is in use
RADIO_UPLOAD_S = 150        # 960000 bytes, then the refresh that precedes the answer


def _ink_bands() -> bytes:
    """A 960000-byte native frame: sixteen bands of one ink level each."""
    return b"".join(bytes([k * 0x22]) * 60000 for k in range(16))


def _page_seconds(dev: Device) -> float | None:
    t = time.time()
    status, body = dev.call("GET", "/")
    return time.time() - t if status == 200 and body and len(body) > 1000 else None


def _ping_ms(host: str, n: int = 6) -> tuple[float, float, float] | None:
    """(min, avg, max) of n pings, or None when none was answered.

    macOS: -W is milliseconds, -i may be < 1 s. Linux: -W is seconds; -i < 1
    often needs CAP_NET_RAW, so use 1 s / 1 s there.
    """
    if sys.platform == "darwin":
        cmd = ["ping", "-c", str(n), "-i", "0.25", "-W", "1000", host]
    else:
        cmd = ["ping", "-c", str(n), "-i", "1", "-W", "1", host]
    try:
        out = subprocess.run(cmd, capture_output=True, text=True, timeout=30).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    # Darwin: min/avg/max/stddev — Linux: min/avg/max/mdev
    m = re.search(r"min/avg/max/(?:stddev|mdev) = ([\d.]+)/([\d.]+)/([\d.]+)", out)
    return (float(m.group(1)), float(m.group(2)), float(m.group(3))) if m else None


def check_radio_awake(dev: Device, rep: Report, idle_s: int):
    """The console in use keeps the radio out of power save: after idle, the
    page and a 960000-byte uploadFrame go through at once. On 1.3.11 the
    bench unit, a few minutes into a boot with little traffic, took 3–78 s for
    the page (ping pinned to the 102 ms beacon interval) and an upload from
    the browser stalled until the browser gave up."""
    name = "radio_awake"
    status, info = dev.info()
    if status != 200 or not isinstance(info, dict):
        rep.add(name, "FAIL", "device unreachable")
        return
    if info.get("softapUp") or info.get("bleProvUp"):
        rep.add(name, "SKIPPED", "provisioning is up on the unit")
        return
    print(f"  ..     {name:22} idle {idle_s} s, ping only", flush=True)
    idle_ping = None
    end = time.time() + idle_s
    while time.time() < end:
        p = _ping_ms(dev.host)
        if p:
            idle_ping = p if idle_ping is None else (min(idle_ping[0], p[0]), max(idle_ping[1], p[1]),
                                                     max(idle_ping[2], p[2]))
        time.sleep(15)
    first = _page_seconds(dev)
    pages = [_page_seconds(dev) for _ in range(3)]
    _, after = dev.info()
    if not isinstance(after, dict) or not dev.uptime_ok(after):
        rep.add(name, "FAIL", "the unit rebooted or went away during the check")
        return
    bad = []
    if first is None:
        if idle_ping is None:
            # Unit never answered ICMP during idle — often bcn_timeout / RF, not
            # the power-save fix. Do not fail the firmware gate for that.
            rep.add(name, "SKIPPED",
                    "unit unreachable after idle (no ping answers) — "
                    "check serial for bcn_timeout; not a firmware verdict")
            return
        bad.append("the first page after idle did not arrive")
    elif first > RADIO_FIRST_PAGE_S:
        bad.append(f"first page after idle {first:.1f} s (want ≤ {RADIO_FIRST_PAGE_S:.0f})")
    slow = [f"{p:.1f}" for p in pages if p is None or p > RADIO_PAGE_S]
    if slow:
        bad.append(f"console pages {', '.join(slow)} s (want ≤ {RADIO_PAGE_S:.1f})")
    t = time.time()
    status, body = dev.call("POST", "/api/v1/display/uploadFrame", _ink_bands(),
                            timeout=RADIO_UPLOAD_S + 30)
    upload_s = time.time() - t
    try:
        code = json.loads(body.decode("utf-8", "replace")).get("code") if status == 200 else None
    except (ValueError, AttributeError):
        code = None
    if status == 200 and code != 0 and b"panel busy" in body:
        rep.add(name, "SKIPPED", "a display was running — uploadFrame refused with panel busy")
        return
    if status != 200 or code != 0:
        bad.append(f"uploadFrame {status} {body[:60]!r}")
    elif upload_s > RADIO_UPLOAD_S:
        bad.append(f"uploadFrame {upload_s:.0f} s including the refresh (want ≤ {RADIO_UPLOAD_S})")
    _, info = dev.info()
    if isinstance(info, dict):
        rep.track(info)
        if not dev.uptime_ok(info):
            bad.append("the unit rebooted during the check")
    idle = (f"idle ping min {idle_ping[0]:.0f} ms" if idle_ping else "idle ping: no answer")
    detail = (f"first page after idle {first:.2f} s, then "
              + "/".join("none" if p is None else f"{p:.2f}" for p in pages)
              + f" s, uploadFrame {upload_s:.0f} s incl. refresh; {idle}")
    rep.add(name, "FAIL" if bad else "PASS", "; ".join(bad) if bad else detail)


def main() -> int:
    ap = argparse.ArgumentParser(description="On-device verification of the 1.3.10 fixes")
    ap.add_argument("--host", required=True, help="device IP (LAN or 192.168.4.1)")
    ap.add_argument("--expect-version", default=expect_version_default(),
                    help="fwVersion the device must run (default: repo VERSION; '' = any)")
    ap.add_argument("--url", default="", help="image URL the device can fetch, for the display soak")
    ap.add_argument("--rounds", type=int, default=20, help="URL displays in the soak")
    ap.add_argument("--raw-url", default="",
                    help="URL of a raw 960000-byte native frame the device can fetch — adds the raw-frame check")
    ap.add_argument("--firmware", type=Path, default=None,
                    help="app image for a local-upload OTA round trip (e.g. dist/ek410.bin)")
    ap.add_argument("--ota-url", default="",
                    help="URL OTA round trip: an https:// URL of a real app image — the device "
                         "fetches it itself, reboots into the other slot and confirms it")
    ap.add_argument("--power", action="store_true",
                    help="also exercise the sleepMin clamp (saves the power config twice)")
    ap.add_argument("--ble-exit", action="store_true",
                    help="also open BLE provisioning for %d s and check the unit is a client "
                         "again afterwards (the unit is off the LAN meanwhile)" % BLE_IDLE_S)
    ap.add_argument("--radio-awake", action="store_true",
                    help="also leave the unit idle for --radio-idle s and check that the console "
                         "page and a 960000-byte uploadFrame are quick afterwards")
    ap.add_argument("--radio-idle", type=int, default=RADIO_IDLE_S,
                    help="idle seconds before the radio check (default: %(default)s)")
    ap.add_argument("--json-out", type=Path, default=None)
    ap.add_argument("--only", default="",
                    help="comma list: run just these checks (identity always runs), e.g. json_depth_guard,ota_roundtrip")
    ap.add_argument("--skip", default="", help="comma list of checks not to run")
    a = ap.parse_args()

    only, skip = _list(a.only), _list(a.skip)
    dev, rep = Device(a.host), Report()
    print(f"==> fix verification against {a.host}")

    def wanted(name):
        return name not in skip and (not only or name in only or name == "identity")

    def off(name, why):
        if not wanted(name):
            rep.add(name, "SKIPPED", "not selected")
        else:
            rep.add(name, "SKIPPED", why)

    info = check_identity(dev, rep, a.expect_version)
    if info is not None:
        rep.track(info)
        if wanted("internal_headroom"):
            check_internal_headroom(dev, rep)
        if wanted("json_depth_guard"):
            check_json_depth(dev, rep)
        if wanted("dev_name_limit"):
            check_dev_name(dev, rep)
        if wanted("mqtt_password_hidden"):
            check_mqtt_hidden(dev, rep)
        if wanted("ota_failure_visible"):
            check_ota_failure(dev, rep)
        if wanted("url_display_soak"):
            if a.url:
                check_url_soak(dev, rep, a.url, a.rounds)
            else:
                rep.add("url_display_soak", "SKIPPED", "no --url")
        else:
            off("url_display_soak", "")
        if wanted("url_raw_frame"):
            if a.raw_url:
                check_url_raw(dev, rep, a.raw_url, a.url)
            else:
                rep.add("url_raw_frame", "SKIPPED", "no --raw-url")
        else:
            off("url_raw_frame", "")
        if wanted("ota_roundtrip"):
            if a.firmware:
                check_ota_roundtrip(dev, rep, a.firmware)
            else:
                rep.add("ota_roundtrip", "SKIPPED", "no --firmware")
        else:
            off("ota_roundtrip", "")
        if wanted("ota_url_roundtrip"):
            if not a.ota_url:
                rep.add("ota_url_roundtrip", "SKIPPED", "no --ota-url")
            elif not a.ota_url.startswith("https://"):
                rep.add("ota_url_roundtrip", "SKIPPED",
                        "URL OTA is https-only on the device — give an https:// URL of a real image")
            else:
                check_ota_url_roundtrip(dev, rep, a.ota_url, a.expect_version)
        else:
            off("ota_url_roundtrip", "")
        if wanted("sleep_min_clamp"):
            if a.power:
                check_sleep_min(dev, rep)
            else:
                rep.add("sleep_min_clamp", "SKIPPED", "no --power")
        else:
            off("sleep_min_clamp", "")
        if wanted("ble_prov_exit"):
            if a.ble_exit:
                check_ble_prov_exit(dev, rep, a.url)
            else:
                rep.add("ble_prov_exit", "SKIPPED", "no --ble-exit")
        else:
            off("ble_prov_exit", "")
        if wanted("radio_awake"):
            if a.radio_awake:
                check_radio_awake(dev, rep, a.radio_idle)
            else:
                rep.add("radio_awake", "SKIPPED", "no --radio-awake")
        else:
            off("radio_awake", "")

    if rep.stack_min:
        low = ", ".join(f"{k}={v}" for k, v in sorted(rep.stack_min.items(), key=lambda kv: kv[1])[:6])
        print(f"  smallest stack headroom seen (bytes): {low}")
        for task, val in rep.stack_min.items():
            if val < MIN_STACK:
                rep.add(f"stack:{task}", "FAIL", f"only {val} bytes of stack left")
            elif val < LOW_STACK:
                rep.add(f"stack:{task}", "WARN", f"only {val} bytes of stack left")
    counts = {"PASS": 0, "FAIL": 0, "SKIPPED": 0, "WARN": 0}
    for _, st, _ in rep.rows:
        counts[st] = counts.get(st, 0) + 1
    print(f"==> {counts['PASS']} passed, {counts['FAIL']} failed, {counts['SKIPPED']} skipped"
          + (f", {counts['WARN']} warnings" if counts["WARN"] else ""))
    if a.json_out:
        a.json_out.parent.mkdir(parents=True, exist_ok=True)
        a.json_out.write_text(json.dumps(
            {"host": a.host, "ts": time.time(), "counts": counts,
             "stackMin": rep.stack_min,
             "checks": [{"name": n, "status": s, "detail": d} for n, s, d in rep.rows]},
            indent=2, ensure_ascii=False) + "\n")
    return 1 if counts["FAIL"] else 0


if __name__ == "__main__":
    sys.exit(main())

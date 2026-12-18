#!/usr/bin/env python3
"""Factory identity surface is wired (host-side contract check).

Does not talk to a device — greps sources for the NVS namespace, HTTP route,
and getDevInfo fields the line / platform bind against.

Run by tools/run_host_tests.py.
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def main():
    failed = []

    def check(name, ok, detail=""):
        if not ok:
            failed.append(name + ((" (" + detail + ")") if detail else ""))

    cfg_h = open(os.path.join(ROOT, "main", "config.h"), encoding="utf-8").read()
    cfg_c = open(os.path.join(ROOT, "main", "config.c"), encoding="utf-8").read()
    http_c = open(os.path.join(ROOT, "main", "http.c"), encoding="utf-8").read()
    ct = open(os.path.join(ROOT, "main", "ct_prov.c"), encoding="utf-8").read()

    check("factoryInfo_t declared", "factoryInfo_t" in cfg_h)
    check("factoryInfo_t has pn and mac", "pn[" in cfg_h and "mac[" in cfg_h)
    check("FACTORY_NS is factory", 'FACTORY_NS "factory"' in cfg_c or
          re.search(r'#define\s+FACTORY_NS\s+"factory"', cfg_c))
    check("cfg_factory_reset leaves factory ns", "factory ns preserved" in cfg_c or
          "Namespace \"factory\"" in cfg_c)
    check("config_open applies custom base MAC", "esp_base_mac_addr_set" in cfg_c)
    check("setFactoryInfo route", "/api/v1/system/setFactoryInfo" in http_c)
    check("getDevInfo exposes sn and pn",
          'cJSON_AddStringToObject(obj, "sn"' in http_c and
          'cJSON_AddStringToObject(obj, "pn"' in http_c)
    check("CT-Prov prefers factory SN", "cfg_factory_sn" in ct)
    main_c = open(os.path.join(ROOT, "main", "main.c"), encoding="utf-8").read()
    fcli_c = open(os.path.join(ROOT, "main", "factory_cli.c"), encoding="utf-8").read()
    mqtt_c = open(os.path.join(ROOT, "main", "mqtt.c"), encoding="utf-8").read()
    index_html = open(os.path.join(ROOT, "main", "www", "index.html"), encoding="utf-8").read()
    check("app_main starts UART0 factory CLI", "factory_cli_start()" in main_c)
    check("UART0 factory CLI exposes AT+INFO & AT+FACTORY",
          "AT+INFO" in fcli_c and "AT+FACTORY=" in fcli_c)
    check("MQTT telemetry emits pn and hwVer from factory info",
          "fact.pn" in mqtt_c and "fact.hwVer" in mqtt_c and
          'cJSON_AddStringToObject(root, "pn", fact.pn)' in mqtt_c and
          'cJSON_AddStringToObject(root, "hwVer", fact.hwVer)' in mqtt_c)
    check("Web UI Device info shows PN and Hardware version",
          "sysPnVal" in index_html and "sysHwVerVal" in index_html)

    if failed:
        print("RESULT: fail - " + "; ".join(failed))
        return 1
    print("RESULT: pass - factory SN storage + HTTP/CT-Prov surfaces present")
    return 0


if __name__ == "__main__":
    sys.exit(main())

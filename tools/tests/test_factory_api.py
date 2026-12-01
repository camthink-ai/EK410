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
    check("FACTORY_NS is factory", 'FACTORY_NS "factory"' in cfg_c or
          re.search(r'#define\s+FACTORY_NS\s+"factory"', cfg_c))
    check("cfg_factory_reset leaves factory ns", "factory ns preserved" in cfg_c or
          "Namespace \"factory\"" in cfg_c)
    check("setFactoryInfo route", "/api/v1/system/setFactoryInfo" in http_c)
    check("getDevInfo exposes sn", 'cJSON_AddStringToObject(obj, "sn"' in http_c)
    check("CT-Prov prefers factory SN", "cfg_factory_sn" in ct)

    if failed:
        print("RESULT: fail - " + "; ".join(failed))
        return 1
    print("RESULT: pass - factory SN storage + HTTP/CT-Prov surfaces present")
    return 0


if __name__ == "__main__":
    sys.exit(main())

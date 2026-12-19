#!/usr/bin/env python3
"""
hub_client.py — example client for the zbhub HTTP API (chip B, Zbhub_wifi).

This is a REFERENCE example of how a LAN consumer (a Raspberry Pi voice
assistant, a dashboard, a cron job) talks to the hub. It mirrors the layout of
the production `soilctl.py` dashboard that runs on the Pi, but is self-contained
and stdlib-only (no pip installs) so it can be read as documentation.

The hub serves JSON at http://zbhub.local/ (or the chip's LAN IP):
    GET  /conditions   -> { "<name>": { soil_moisture, temperature, humidity,
                            battery, moisture_warning, age_s, lqi, ieee,
                            label, kind } }
    GET  /health       -> { uptime_s, wifi_rssi, sensors, link_age_s, permit_s }
    POST /name         -> { ieee, name, kind, label, humidity_scale }
    POST /pair         -> opens the Zigbee pairing window (180 s) on chip A

Usage:
    python3 hub_client.py list                 # fleet table (default host zbhub.local)
    python3 hub_client.py list --host 10.0.0.42
    python3 hub_client.py health
    python3 hub_client.py name a4c138... porch --kind climate --humidity-scale 10
    python3 hub_client.py pair                 # open pairing window for 180 s

Interpreting the columns:
  AGE  is the authoritative freshness signal (seconds since last reading).
  LQI  is advisory link quality (0-255) of the last report:
         low LQI + high AGE  -> marginal link
         high LQI + high AGE -> a drop
  A sensor with AGE but MOIST 0 and WARN 1 is a probe out of soil (e.g. bench).
"""

import argparse
import json
import sys
import urllib.request
import urllib.error

DEFAULT_HOST = "zbhub.local"
TIMEOUT = 4  # seconds


def _get(host, path):
    url = f"http://{host}{path}"
    with urllib.request.urlopen(url, timeout=TIMEOUT) as r:
        return json.loads(r.read().decode("utf-8"))


def _post(host, path, payload):
    url = f"http://{host}{path}"
    data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(url, data=data,
                                 headers={"Content-Type": "application/json"},
                                 method="POST")
    with urllib.request.urlopen(req, timeout=TIMEOUT) as r:
        return json.loads(r.read().decode("utf-8"))


def _fmt_age(age_s):
    if age_s is None:
        return "-"
    if age_s < 60:
        return f"{age_s}s"
    if age_s < 3600:
        return f"{age_s // 60}m"
    return f"{age_s // 3600}h{(age_s % 3600) // 60}m"


def _f(v, suffix="", pct=False):
    if v is None:
        return "-"
    if pct:
        return f"{v}%"
    return f"{v}{suffix}"


def _c_to_f(c):
    return "-" if c is None else f"{c * 9 / 5 + 32:.1f}F"


def cmd_list(host):
    data = _get(host, "/conditions")
    hdr = ["NAME", "KIND", "LABEL", "MOIST", "TEMP", "HUMID", "BATT", "WARN", "LQI", "AGE", "IEEE"]
    rows = [hdr]
    for name in sorted(data):
        s = data[name]
        rows.append([
            name,
            s.get("kind") or "-",
            str(s.get("label") or "-"),
            _f(s.get("soil_moisture")),
            _c_to_f(s.get("temperature")),
            _f(s.get("humidity"), suffix="%"),
            _f(s.get("battery"), pct=True),
            _f(s.get("moisture_warning")),
            _f(s.get("lqi")),
            _fmt_age(s.get("age_s")),
            s.get("ieee") or "-",
        ])
    widths = [max(len(r[i]) for r in rows) for i in range(len(hdr))]
    for r in rows:
        print("  ".join(c.ljust(widths[i]) for i, c in enumerate(r)))


def cmd_health(host):
    print(json.dumps(_get(host, "/health"), indent=2))


def cmd_name(host, ieee, name, kind, label, humidity_scale):
    payload = {"ieee": ieee, "name": name}
    if kind:
        payload["kind"] = kind
    if label:
        payload["label"] = label
    if humidity_scale is not None:
        payload["humidity_scale"] = humidity_scale
    print(json.dumps(_post(host, "/name", payload), indent=2))


def cmd_pair(host):
    print(json.dumps(_post(host, "/pair", {}), indent=2))


def main():
    p = argparse.ArgumentParser(description="Example client for the zbhub HTTP API.")
    p.add_argument("--host", default=DEFAULT_HOST, help="hub host (default zbhub.local)")
    sub = p.add_subparsers(dest="cmd", required=True)

    sub.add_parser("list", help="print the fleet table")
    sub.add_parser("health", help="print hub health")
    sub.add_parser("pair", help="open the Zigbee pairing window (180 s)")

    pn = sub.add_parser("name", help="set a sensor's name/kind/label/humidity_scale")
    pn.add_argument("ieee")
    pn.add_argument("name")
    pn.add_argument("--kind", choices=["plant", "climate"])
    pn.add_argument("--label")
    pn.add_argument("--humidity-scale", type=float, dest="humidity_scale")

    args = p.parse_args()
    try:
        if args.cmd == "list":
            cmd_list(args.host)
        elif args.cmd == "health":
            cmd_health(args.host)
        elif args.cmd == "pair":
            cmd_pair(args.host)
        elif args.cmd == "name":
            cmd_name(args.host, args.ieee, args.name, args.kind,
                     args.label, args.humidity_scale)
    except (urllib.error.URLError, urllib.error.HTTPError) as e:
        print(f"error: cannot reach hub at {args.host}: {e}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()

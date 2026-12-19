"""Manage soil + climate sensors from the command line.

    python3 soilctl.py list                      # sensors, readings, age
    python3 soilctl.py health                    # is the coordinator alive?
    python3 soilctl.py name <ieee> basil         # name a plant sensor
    python3 soilctl.py name <ieee> basil --label 2
    python3 soilctl.py name <ieee> porch --climate   # tag as a climate sensor
    python3 soilctl.py dry-below basil 25        # per-plant dry threshold
    python3 soilctl.py watch                     # live view, for identifying sensors

Plant sensors are physically identical, so to work out which is which:
run "watch", wet the probe of the one in your hand, and see whose
soil_moisture climbs. Then name that IEEE.

Climate sensors (porch, basement) report temperature and humidity, not
moisture. Tag them with --climate when naming so they aren't treated as
plants (no dry-soil alarm; conditions phrased as temp/humidity).

Adding a sensor: reset the ESP32-C6 (180s join window opens). Plant
sensors: insert batteries within that window. Climate sensors: hold the
button until the LED flashes. Wait for the LED to settle. It auto-enrolls
as plant N; name it as above.

Temperatures are shown in Fahrenheit. LQI (0-255, higher is better) is the
link quality of each sensor's last report: it only refreshes when the
sensor transmits, so a low LQI with a high AGE is a marginal link, while a
once-good LQI with a high AGE is a sensor that dropped.
"""
import argparse
import json
import os
import sys
import time

import requests

BASE = os.environ.get("SOIL_URL", "http://127.0.0.1:8200")


def _get(path):
    try:
        r = requests.get(f"{BASE}{path}", timeout=3)
        r.raise_for_status()
        return r.json()
    except requests.exceptions.RequestException as e:
        sys.exit(f"cannot reach the soil reader at {BASE} ({e})\n"
                 f"is soil-reader running?  systemctl status soil-reader")


def _age(a):
    if a is None:
        return "never"
    if a < 90:
        return f"{a}s"
    if a < 3600:
        return f"{a // 60}m"
    return f"{a // 3600}h{(a % 3600) // 60:02d}"


def _ctof(c):
    """Celsius -> Fahrenheit for display; sensors report in Celsius."""
    return None if c is None else round(c * 9 / 5 + 32, 1)


def cmd_list(args):
    cond = _get("/conditions")
    if not cond:
        print("(no sensors enrolled yet - power the coordinator and wait 30s for the roster)")
        return
    print(f"{'NAME':<14}{'KIND':<8}{'LABEL':<7}{'MOIST':>6}{'TEMP':>7}{'HUMID':>7}"
          f"{'BATT':>6}{'WARN':>6}{'LQI':>5}{'AGE':>7}  IEEE")
    for name, c in sorted(cond.items()):
        fmt = lambda v, s="": "-" if v is None else f"{v}{s}"
        print(f"{name:<14}{str(c.get('kind') or '-'):<8}{str(c.get('label') or '-'):<7}"
              f"{fmt(c['soil_moisture']):>6}{fmt(_ctof(c['temperature']),'F'):>7}"
              f"{fmt(c.get('humidity'),'%'):>7}{fmt(c['battery'],'%'):>6}"
              f"{fmt(c['moisture_warning']):>6}{fmt(c.get('lqi')):>5}"
              f"{_age(c['age_s']):>7}  {c['ieee']}")


def cmd_health(args):
    h = _get("/health")
    print(json.dumps(h, indent=2))
    if not h["serial_connected"]:
        print("\nserial NOT connected - check the USB cable and the udev symlink")
    elif h["mapped_shorts"] == 0:
        print("\nconnected but no roster yet - the heartbeat arrives within 30s")


def cmd_name(args):
    body = {"ieee": args.ieee, "name": args.name}
    if args.label:
        body["label"] = args.label
    if args.climate:
        body["kind"] = "climate"
    elif args.plant:
        body["kind"] = "plant"
    try:
        r = requests.post(f"{BASE}/name", json=body, timeout=3)
    except requests.exceptions.RequestException as e:
        sys.exit(f"cannot reach the soil reader ({e})")
    if r.status_code != 200:
        sys.exit(f"failed: {r.status_code} {r.text}")
    kind = body.get("kind")
    print(f"named {args.ieee} -> {args.name}" + (f" ({kind})" if kind else ""))


def cmd_dry_below(args):
    """Per-plant dry threshold, stored alongside the name. Only consulted
    when the sensor's own moisture_warning flag is absent."""
    path = os.path.join(os.environ.get("SOIL_DIR", os.path.expanduser("~/soil")), "sensors.json")
    with open(path) as f:
        sensors = json.load(f)
    for ieee, meta in sensors.items():
        if meta.get("name") == args.name:
            meta["dry_below"] = args.value
            with open(path, "w") as f:
                json.dump(sensors, f, indent=2)
            print(f"{args.name}: dry below {args.value}")
            print("restart soil-reader to apply:  sudo systemctl restart soil-reader")
            return
    sys.exit(f"no sensor named {args.name!r}")


def cmd_humidity_scale(args):
    """Per-sensor humidity multiplier, stored alongside the name. Corrects a
    climate sensor that reports RH in deci-% (lands 10x low) - set it to 10."""
    path = os.path.join(os.environ.get("SOIL_DIR", os.path.expanduser("~/soil")), "sensors.json")
    with open(path) as f:
        sensors = json.load(f)
    for ieee, meta in sensors.items():
        if meta.get("name") == args.name:
            meta["humidity_scale"] = args.factor
            with open(path, "w") as f:
                json.dump(sensors, f, indent=2)
            print(f"{args.name}: humidity_scale {args.factor}")
            print("restart soil-reader to apply:  sudo systemctl restart soil-reader")
            return
    sys.exit(f"no sensor named {args.name!r}")


def cmd_offline_after(args):
    """Minutes of silence before this sensor is flagged offline (0 = don't
    watch). Set it once you've seen the sensor's normal check-in cadence."""
    path = os.path.join(os.environ.get("SOIL_DIR", os.path.expanduser("~/soil")), "sensors.json")
    with open(path) as f:
        sensors = json.load(f)
    for ieee, meta in sensors.items():
        if meta.get("name") == args.name:
            if args.minutes <= 0:
                meta.pop("offline_after_s", None)
                print(f"{args.name}: offline watch disabled")
            else:
                meta["offline_after_s"] = args.minutes * 60
                print(f"{args.name}: flag offline after {args.minutes} min")
            with open(path, "w") as f:
                json.dump(sensors, f, indent=2)
            print("restart soil-reader to apply:  sudo systemctl restart soil-reader")
            return
    sys.exit(f"no sensor named {args.name!r}")


def cmd_watch(args):
    print("watching - wet a probe to identify it. Ctrl+C to stop.\n")
    try:
        while True:
            cond = _get("/conditions")
            line = "  ".join(f"{n}={c['soil_moisture'] if c['soil_moisture'] is not None else '-'}"
                             f"({_age(c['age_s'])})" for n, c in sorted(cond.items()))
            print(f"\r{time.strftime('%H:%M:%S')}  {line}   ", end="", flush=True)
            time.sleep(args.interval)
    except KeyboardInterrupt:
        print()


def cmd_gaps(args):
    """Delivery reliability per sensor. Climate sensors have a fixed
    cadence so miss% is meaningful; soil probes are event-driven and show
    gaps only. The window resets when soil-reader restarts."""
    links = _get("/links")
    print(f"{'NAME':<14}{'KIND':<9}{'N':>4}{'WINDOW':>8}{'LAST':>7}"
          f"{'MED':>7}{'MAX':>8}{'MISS%':>7}{'ROSTER':>8}")
    for name, l in sorted(links.items()):
        f = lambda v, s="": "-" if v is None else f"{v}{s}"
        print(f"{name:<14}{l['kind']:<9}{l['samples']:>4}{_age(l['window_s']):>8}"
              f"{_age(l['last_gap_s'] and int(l['last_gap_s'])):>7}"
              f"{_age(l['median_gap_s'] and int(l['median_gap_s'])):>7}"
              f"{_age(l['longest_gap_s'] and int(l['longest_gap_s'])):>8}"
              f"{f(l['miss_pct']):>7}{_age(l['roster_age_s']):>8}")


ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
sub = ap.add_subparsers(dest="cmd", required=True)
sub.add_parser("list", help="show sensors and latest readings").set_defaults(func=cmd_list)
sub.add_parser("health", help="coordinator/serial status").set_defaults(func=cmd_health)
p = sub.add_parser("name", help="assign a friendly name to an IEEE")
p.add_argument("ieee"); p.add_argument("name"); p.add_argument("--label")
g = p.add_mutually_exclusive_group()
g.add_argument("--climate", action="store_true", help="tag as a temp/humidity sensor")
g.add_argument("--plant", action="store_true", help="tag as a soil sensor (default)")
p.set_defaults(func=cmd_name)
p = sub.add_parser("dry-below", help="set a per-plant dry threshold")
p.add_argument("name"); p.add_argument("value", type=int)
p.set_defaults(func=cmd_dry_below)
p = sub.add_parser("humidity-scale", help="per-sensor humidity multiplier (e.g. 10 for a deci-% sensor)")
p.add_argument("name"); p.add_argument("factor", type=float)
p.set_defaults(func=cmd_humidity_scale)
p = sub.add_parser("offline-after", help="minutes of silence before a sensor is flagged offline (0=off)")
p.add_argument("name"); p.add_argument("minutes", type=int)
p.set_defaults(func=cmd_offline_after)
sub.add_parser("gaps", help="delivery reliability per sensor").set_defaults(func=cmd_gaps)
p = sub.add_parser("watch", help="live readings, for identifying which sensor is which")
p.add_argument("--interval", type=float, default=2.0)
p.set_defaults(func=cmd_watch)

if __name__ == "__main__":
    a = ap.parse_args()
    a.func(a)

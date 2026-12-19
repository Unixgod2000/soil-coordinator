# Zigbee Soil + Climate Hub — Interface Contract (v4)

**Status: DEPLOYED & operational.** Updated 2026-12-19. Running continuously since late October 2026; a 10-sensor soil + climate fleet. **Architecture changed since v3:** the single-chip "C6 → Pi over USB serial" design is retired. The hub is now **two ESP32 chips** — a Zigbee coordinator (chip A) and a WiFi/HTTP server (chip B) joined by a UART link — and it serves readings over HTTP on the LAN. LAN consumers (the Pi voice-assistant, dashboards) are HTTP clients; the Pi is no longer in the data path.

---

## 1. Why two chips

A single ESP32-C6 cannot run a Zigbee coordinator **and** WiFi at once — the shared 2.4 GHz radio starves WiFi RX (vendor-confirmed; the board stays associated but goes unreachable within ~1 min). The hub therefore splits the roles across two ESP32s (the vendor-recommended dual-SoC approach), joined by a 3-wire UART link.

```
Zigbee sensors --Zigbee--> [Chip A: ESP32-C6, Zbhub_coord]  Zigbee only, no WiFi
                                      |  UART NDJSON 115200 (A GPIO5 TX -> B RX, A GPIO4 RX <- B TX, GND)
                                      v
                           [Chip B: ESP32-C3*, Zbhub_wifi]  WiFi + HTTP, no Zigbee
                                      |  HTTP, mDNS zbhub.local
                                      v
                           LAN consumers (Pi assistant, dashboards)
```
<sub>*any WiFi ESP32; UART pins per board.</sub>

| Chip | Owns |
|---|---|
| A — `Zbhub_coord` (C6) | Zigbee radio, network formation, Tuya `0xEF00` + ZCL decode, climate bind/configure/poll, per-sensor LQI, UART out; accepts `permit_join`/`ping` in. Stateless beyond the live roster. |
| B — `Zbhub_wifi` (C3) | UART ingest, latest-reading-per-sensor state, naming + plant/climate classification + per-sensor humidity scaling, LittleFS persistence, HTTP API, mDNS. |

---

## 2. Internal UART wire protocol (A ↔ B)

Newline-delimited JSON, 115200 8N1 on `Serial1`. Compact keys (`t` = type).

**A → B:**
| Type | Shape | Meaning |
|---|---|---|
| reading | `{"t":"r","ieee":"<16hex>","short":N,"lqi":int,<fields>}` | `fields` = any of `"soil":int "temp":float "hum":float "batt":int "warn":int`. `lqi` 0–255 (last non-zero per-frame; `-1`/null if none yet). **`hum` is RAW** (ZCL raw/100) — scaling applied on B. |
| join | `{"t":"j","ieee":"<16hex>","short":N}` | roster learned/changed (re-announced every 15 s so B resyncs after a restart) |
| status | `{"t":"s","net":1,"permit":SECS}` | network up / pairing-window seconds |

**B → A (commands):**
| Shape | Effect |
|---|---|
| `{"cmd":"permit_join","dur":180}` | open the pairing window on A |
| `{"cmd":"ping"}` | status request |

A `join` line is **presence only** — only a `reading` line stamps freshness (otherwise the 15 s re-announce would make every sensor look perpetually fresh and hide one that stopped reporting).

---

## 3. HTTP API (chip B) — the consumer contract

Base: `http://zbhub.local/` (mDNS) or the chip's LAN IP.

| Route | Returns / does |
|---|---|
| `GET /conditions` | object keyed by friendly name (shape below) |
| `GET /health` | `{ uptime_s, wifi_rssi, sensors, link_age_s, permit_s }` — `link_age_s` = seconds since A was last heard (`-1` = never) |
| `POST /name` | body `{ieee, name, kind:"plant"\|"climate", label, humidity_scale}` — persists to LittleFS |
| `POST /pair` | relays `permit_join` (180 s) to chip A |

`/conditions` per-sensor record:

| Field | Type | Notes |
|---|---|---|
| `soil_moisture` | int \| null | higher = wetter |
| `temperature` | float \| null | °C (consumers may display °F) |
| `humidity` | float \| null | RAW × per-sensor `humidity_scale`; **null for plants** (soil firmware mirrors soil onto the humidity cluster) |
| `battery` | int \| null | percent |
| `moisture_warning` | int (0/1) \| null | soil low-moisture flag |
| `age_s` | int \| null | **authoritative freshness** — seconds since last reading |
| `lqi` | int (0–255) \| null | advisory link quality of last report |
| `ieee` / `label` / `kind` | string | identity |

**Three states a consumer must distinguish:** no reading yet (null metrics) → "no reading yet", not zero; stale (large `age_s`) → answer with a caveat; hub/link down (`/health` `link_age_s` high or request fails) → "can't reach the sensor".

### Pi consumer layer — `soil-reader` + `soilctl.py`

The deployment also runs a Pi-side aggregator, `soil-reader` (a systemd service on `http://127.0.0.1:8200`), with `soilctl.py` (`pi/soilctl.py`) as its CLI. It consumes the hub and adds management + alerting on top:

- **Endpoints:** `/conditions`, `/health` (plus `serial_connected` / `mapped_shorts` fields carried over from its single-chip lineage), and **`/links`** — per-sensor delivery stats: `samples`, `window_s`, `last_gap_s`, `median_gap_s`, `longest_gap_s`, `miss_pct`, `roster_age_s`. This is the report-gap link-health tracker: climate sensors (fixed cadence) give a meaningful `miss_pct`; soil probes (event-driven) show gaps only.
- **Per-sensor config** in the Pi's `~/soil/sensors.json`, set via `soilctl.py` and applied on `systemctl restart soil-reader`: `dry_below` (per-plant dry threshold, consulted when the sensor's own `moisture_warning` is absent), `humidity_scale` (per-sensor RH multiplier — 10 for the deci-% climate sensors), `offline_after_s` (silence before a sensor is flagged offline).
- **`soilctl.py` commands:** `list`, `health`, `name <ieee> <name> [--label] [--climate|--plant]`, `dry-below`, `humidity-scale`, `offline-after`, `gaps`, `watch`. Base URL overridable via `SOIL_URL`.

`humidity_scale` therefore exists in two places — chip B (for direct `zbhub.local` consumers) and `soil-reader` (for its `:8200` consumers); set it wherever your consumer reads from (10 for the climate sensors). Note: with the USB-attached coordinator retired and the hub now reached over the network, `soilctl.py`'s serial/USB references in its help text are historical.

---

## 4. Identity, naming & classification

Identity chain: **friendly name → IEEE → short → readings.** Bind everything to IEEE (permanent, per-chip); the short address changes on rejoin and is resolved via the latest `join`.

- **Naming lives on chip B** in LittleFS (`/sensors.json`), keyed by IEEE — `{name, label, kind, humidity_scale}`. Set via `POST /name`.
- **Auto-enroll:** an unknown IEEE is added as `plant N` on first sight; rename later.
- **Classification:** `kind` is explicit if set, else inferred — soil present → `plant` (soil wins; Tuya mirrors onto humidity), else humidity present → `climate`.
- **Humidity scaling** is per-sensor: these ZCL sensors report deci-percent (10× low vs the ZCL standard); set `humidity_scale: 10` for them. Default 1.0. (This replaces v3's "Pi owns the ×10" — it now lives on chip B, configurable per device.)

---

## 5. Link health

Direct RF metrics are only partially exposed by the esp-zigbee stack on C6: per-frame `ind.lqi` arrives as 0 on some healthy frames, and the neighbor table doesn't maintain LQI for sleepy end devices. Chip A works around this by keeping the **last non-zero per-frame LQI** per sensor and sending it with each reading. Read it as advisory: **`age_s` is the real health signal.** low `lqi` + high `age_s` = marginal link; high `lqi` + high `age_s` = a drop. The antenna/router question resolved to *no action* — the two-chip split plus normal delivery left every sensor reporting.

For hard delivery numbers over time, the Pi `soil-reader`'s **`/links`** endpoint (via `soilctl.py gaps`) tracks per-sensor `samples`, `median`/`longest` gap, `miss_pct`, and `roster_age_s` across a window — the quantitative version of the same question.

---

## 6. Live fleet (2026-12-18)

10 devices; names/labels in chip B's `sensors.json`, keyed by IEEE. All share the `a4c138…` Tuya OUI — only the full IEEE is unique.

| Name | Kind | IEEE |
|---|---|---|
| shamrock | soil | `a4c13815952fbfdc` |
| pink princess | soil | `a4c138505b4ece6a` |
| ricardo | soil | `a4c138f03debeaad` |
| dragon tree | soil | `a4c13858b6f8bd14` |
| mistletoe | soil | `a4c138d78dc0e6ba` |
| monster | soil | `a4c1380a1c1e319a` |
| r2 m2 | soil | `a4c138c9be7f3bd6` |
| spidey | soil | `a4c138af9caae176` |
| undead | soil | `a4c138f278f50b7f` (plant died; sensor off-soil on the bench — reads 0 / warn 1, expected) |
| porch | climate | `a4c138306925ffff` (`humidity_scale` = 10) |

---

## 7. Operational notes

- **Off-soil probe reads `soil_moisture` 0 with `moisture_warning` 1** — correct, not a fault.
- **Reseated probe lags** — moisture won't update until the sensor's next report (minutes; needs a moisture delta to wake it). Watch `age_s` fall to confirm it reported.
- **A `-`/null field** = that datapoint hasn't been reported since the device joined; fills in later. Battery is rare.
- **Max children** raised to 32 (coordinator default 10) to fit the fleet.
- **Reflashing chip A:** keep Erase-All-Flash disabled so the formed network survives (no re-pairing). Status LED: red = forming, magenta blink = pairing window open, green = running.
- **Roster = direct children only.** If a Zigbee router is added later, devices joining through it leave the coordinator's neighbor table; discovery would then need routing-table resolution (chip A change).

---

## 8. Key design decisions

- **Two chips, not one** — Zigbee-coordinator + WiFi coexistence on a single C6 is unstable.
- **Bind to IEEE, not short** — short changes on rejoin.
- **Atomic per-metric emission, assembled on B** — sensors send each datapoint in its own frame.
- **Naming + humidity scale + classification on chip B** — config/presentation state; chip A stays a decode/relay plane.
- **`age_s` for health, LQI advisory** — stack doesn't expose reliable per-link RF metrics.
- **Join line ≠ freshness** — only readings stamp `age_s`, so the 15 s roster re-announce can't mask a dead sensor.

---

## 9. Status & remaining work

**Done / in production:** dual-chip hub (both sketches); UART protocol; HTTP API; naming/enrollment/persistence; humidity scaling; LQI; on-demand pairing (`/pair`); mDNS; 10-sensor fleet; coexistence and antenna/router questions resolved.

**Remaining (consumer-side):** voice-assistant soil/climate intent (HTTP `GET /conditions`, sibling of the weather handler); push/wet→dry alerts with hysteresis.

---

*Both firmware sketches are in the repo (`Zbhub_coord/`, `Zbhub_wifi/`); WiFi credentials live in a gitignored `secrets.h` (see `secrets.h.example`). This document is the full interface contract — the internal UART protocol and the external HTTP API.*

# Zigbee Soil + Climate Sensing — Raspberry Pi Integration (v3)

**Status: DEPLOYED & operational.** Updated 2026-12-18. Running continuously since late October 2026. Fleet of 10 Zigbee sensors (soil + climate) feeding a Raspberry Pi over USB serial; the Pi reader/CLI (`soilctl.py`) is live and surfaced as a `watch`-refreshed dashboard. Supersedes v2 (handoff/to-be-built). This remains the full interface contract between the ESP32-C6 coordinator and the Pi.

---

## 1. Purpose & Scope

Read Zigbee soil-moisture and climate sensors into a local smart-home / voice-assistant stack with **no cloud and no proprietary hub**. An ESP32-C6 runs from-scratch coordinator firmware: it forms the Zigbee network, decodes both the proprietary Tuya protocol (soil) and standard ZCL (climate), and emits normalized JSON over USB serial. **The ESP is a stateless relay.** Identity, naming, persistence, unit conversion, API, and health tracking all live on the Pi.

---

## 2. System Architecture

```
[Tuya soil probes]  --Zigbee (0xEF00)--\
[ZCL climate sensors] --Zigbee (0x0402/0x0405/0x0001)--> [ESP32-C6 coordinator]
                                                               |
                                                               | USB serial, newline JSON, 115200
                                                               v
                                                        [Raspberry Pi]
                              soilctl.py reader -> state -> sensors.json -> CLI / conditions -> assistant
```

| Component | Owns |
|---|---|
| ESP32-C6 | Zigbee radio, network formation, both decode paths, climate bind/configure/poll control-plane, JSON emit. Stateless. |
| Raspberry Pi | `soilctl.py`: serial reader, per-sensor state, identity (IEEE↔name), persistence, unit conversion (°C→°F for display), freshness/health, CLI + conditions, assistant tie-in. |

**Why serial, not Wi-Fi on the ESP:** Zigbee-coordinator + Wi-Fi on one C6 is unstable (single 2.4 GHz radio; ~80% Wi-Fi loss observed). C6 does Zigbee only; the Pi owns the network side.

**Deployment path:** `/home/campbell/soil/` on the Pi. Keep it on a plain local path (not a cloud-synced folder).

---

## 3. Physical & Serial Interface

- **Board:** Waveshare ESP32-C6-LCD-1.47, headless (display damaged, unused). Native USB-Serial-JTAG. Core: arduino-esp32 3.3.x, Zigbee ZCZR, USB CDC On Boot = Enabled, Core Debug Level = None.
- **Connection:** one USB-C cable to a Pi USB port (power + data). Enumerates as `/dev/ttyACMx` (unstable number).
- **Pin a stable path** via a udev rule → `/dev/soil-coordinator`. Code against the symlink.
- **Native USB does not reset the C6 when the port opens** — a reader connecting mid-run won't see the boot roster, but the 30 s roster heartbeat covers it (§6).
- **One owner** of the serial port. The reader holds it open persistently; stop it before reflashing the ESP.

| Property | Value |
|---|---|
| Baud | 115200 |
| Framing | UTF-8, newline-delimited, one JSON object per line |
| Parse rule | Skip any line not starting with `{` or failing `json.loads()` |
| Direction | ESP → Pi only (no commands to ESP in current firmware) |

---

## 4. Line Protocol / Event Contract

Every line is a JSON object with an `event` field. The Pi consumes a small set; the rest are diagnostic/control and ignored.

### Events the Pi consumes

| Event | Shape | Meaning / Pi action |
|---|---|---|
| `boot` | `{"event":"boot","build":...}` | ESP reset → clear short→IEEE map |
| `ready` | `{"event":"ready","build":...}` | Coordinator up |
| `join_window` | `{"event":"join_window","state":"open"\|"closed","seconds":180}` | Pairing window state → new sensors can only join while open |
| `join` | `{"event":"join","ieee":"<16hex>","short":"0x****"}` | short→IEEE mapping. On discovery, on short change, and **every 30 s per child** (roster heartbeat). Record `short2ieee[short]=ieee`; track roster presence (§7) |
| `data` | `{"event":"data","short":"0x****","<metric>":<value>}` | One reading, **atomic — one metric per line**, uniform across both sensor classes. Resolve short→IEEE, merge, timestamp |

### Events the Pi ignores (diagnostic / ESP-internal control)

| Event | Why ignore |
|---|---|
| `raw` | Hex frame dump (only present when ESP `DIAG=1`) |
| `tuya_cmd` | Tuya command-byte debug |
| `bound`, `configured`, `poll` | ESP-side climate control-plane bookkeeping |
| `therm_temp`, `therm_humidity` | Debug echo of climate values that **also** arrive as `data` — ignore to avoid double-counting |
| `error` | Log/alert only |

**Critical:** `data` carries only the ephemeral `short`; resolve to IEEE via the latest `join`. Unmapped short → buffer/drop; the next 30 s roster supplies the mapping. Metrics are **atomic per line** — the Pi accumulates them into a per-sensor record; there is no single "full reading" line.

---

## 5. Sensor Classes & Metrics

Both classes land as the **same uniform `data` lines** — device class is an ESP-side decode detail the Pi need not branch on.

| Metric (JSON key) | Wire type / unit | Notes |
|---|---|---|
| `soil_moisture` | int, relative | Higher = wetter | 
| `temperature` | float, **°C** | Pi converts to °F for display |
| `humidity` | float, %RH | **See scaling note below** — climate only |
| `battery` | int, percent | Reports infrequently; long stale stretches are normal |
| `moisture_warning` | int (0/1) | Soil low-moisture alarm flag |
| `dp<N>` | int | Unmapped Tuya datapoint (calibration/config) — ignore |

**Humidity scaling — RESOLVED, correction owned by the Pi.** The climate sensor reports RH on ZCL cluster 0x0405 at **10× smaller** than the ZCL standard (it uses deci-percent; the standard is centi-percent, RH% = value/100). The ESP emits the raw-standard interpretation (e.g. raw 409 → `4.09`); **the Pi applies the ×10 correction** and displays the correct value (confirmed: porch reads ~39% RH in production). This is a scaling-convention mismatch, not a decode bug — temperature, soil_moisture, and battery are all correct as emitted.
**Do NOT also "fix" this on the ESP** — the correction lives in exactly one place (the Pi). Changing the ESP too would double-correct (409 → 4090%).

**Behavioral notes (confirmed in production):**
- Sensors are **silent when idle** — absence of data is normal. Judge freshness by `age_s`, not "did a line arrive."
- A probe **out of soil reads `soil_moisture` 0 with `moisture_warning` 1** — correct behavior, not a fault (e.g. a pulled sensor sitting on a table).
- After reseating a probe, moisture won't update until the sensor's next report cycle (can take minutes + a real moisture delta to wake it). Watch `age_s` tick down to confirm it reported post-reseat before judging contact.
- A `-` / null in a column means that datapoint hasn't been reported since the device joined (e.g. battery/warn on a freshly-rejoined sensor) — it fills in later.

---

## 6. Sensor Identity Model

Identity chain: **friendly name → IEEE → short → readings.**

- **IEEE (64-bit, 16 hex)** — burned per-chip, permanent. The durable key for naming, state, and health. Bind everything to IEEE.
- **Short address (`0x****`)** — network-assigned, **changes on rejoin**. Ephemeral; resolve via the latest `join`.
- **Roster heartbeat** — every 30 s the ESP re-emits a `join` for every current child, so the Pi rebuilds its short→IEEE map on any mid-run connect without resetting the ESP. The roster reflects *currently-joined direct children only*.

---

## 7. Link Health — Resolved

**Direct RF metrics (LQI/RSSI) are NOT reliably available on this hardware.** Verified across all three access paths on arduino-esp32 3.3.x / esp-zigbee-lib for C6: neighbor-table `lqi`/`rssi` read 0, APS `ind.lqi` reads 0, `ind.rssi` doesn't exist in the APS struct. In the deployed fleet the dashboard carries an **LQI column, but treat it as advisory only** — the Tuya soil probes report near-zero/zero LQI even on healthy links (one may read LQI 0 with `age_s` 0, i.e. it just delivered a frame); the climate sensor reports more plausible values. **`age_s` is the authoritative health signal**, not LQI.

**Antenna/router decision — outcome: no action needed.** Report-gap tracking in production shows every sensor delivering; nothing goes stale beyond normal event-driven idle (soil probes commonly 20–30 min between reports when moisture is steady). No external-antenna C6 or router node was required. The decision tree below stands if the fleet grows or a sensor moves to a genuinely marginal location:

| Symptom | Fix |
|---|---|
| Line-of-sight *distance* sensor dropping reports | External-antenna C6 (helps the direct link) |
| *Through-structure* sensor dropping reports (e.g. through a floor) | Mains-powered Zigbee **router** as a closer parent |
| All sensors delivering (current state) | No action |

**Future caveat:** `scan_children` reports **direct** children only. Adding a router means devices join *through* it and leave the coordinator's neighbor table/roster; discovery would then need address-map / routing-table resolution (ESP firmware change). Not needed while all devices are direct children (current state).

---

## 8. Live Fleet (as of 2026-12-18)

Naming/labels live in the Pi's `sensors.json`, keyed by IEEE. Current deployed devices:

| Name | Class | IEEE | Notes |
|---|---|---|---|
| shamrock | soil | `a4c13815952fbfdc` | original test sensor "1" |
| pink princess | soil | `a4c138505b4ece6a` | original "2" |
| ricardo | soil | `a4c138f03debeaad` | original "3" |
| dragon tree | soil | `a4c13858b6f8bd14` | |
| mistletoe | soil | `a4c138d78dc0e6ba` | |
| monster | soil | `a4c1380a1c1e319a` | |
| r2 m2 | soil | `a4c138c9be7f3bd6` | |
| spidey | soil | `a4c138af9caae176` | |
| undead | soil | `a4c138f278f50b7f` | plant died; sensor pulled, currently off-soil on the bench (reads 0 / warn 1, expected) |
| porch | climate | `a4c138306925ffff` | ZTH11, self-reporting ZCL; humidity ×10-corrected on Pi |

All share the `a4c138…` Tuya OUI — only the full IEEE is unique. Bind by IEEE, never short. (The basement TH09Z `a4c1386cb651ab12`, present in v2 testing, is not in the current live fleet.)

---

## 9. Naming & Enrollment

Naming lives on the Pi, keyed by IEEE — the ESP never knows plant names (would require reflashing to rename). `sensors.json`, loaded at startup, rewritten on change:

```json
{
  "a4c13815952fbfdc": { "name": "shamrock", "label": "1", "class": "soil" },
  "a4c138306925ffff": { "name": "porch", "label": "porch", "class": "climate" }
}
```

**Adding a sensor:**
1. **Pair** — a new device joins only while the join window is open (ESP opens 180 s on every boot; `join_window` event signals it). Reset the ESP, pair within 180 s.
2. **Auto-detect** — reader sees a `join`/`data` for an unknown IEEE → auto-add a placeholder; it logs under its IEEE immediately.
3. **Disambiguate identical hardware** — provoke the device (wet a soil probe; breathe on / warm a climate sensor) and watch which unnamed IEEE reacts.
4. **Name it** — via `soilctl.py` / `sensors.json`.

---

## 10. Conditions Output Contract

Per-sensor record the CLI/assistant consumes, keyed by friendly name:

| Field | Type | Notes |
|---|---|---|
| `soil_moisture` / `temperature` / `humidity` / `battery` / `moisture_warning` | number \| null | `null`/`-` if not reported since reader start. `humidity` is ×10-corrected on the Pi (§5). `temperature` displayed °F, stored °C. |
| `age_s` | int \| null | Seconds since last `data` — the authoritative freshness/health signal (Pi-derived; ESP has no RTC) |
| `lqi` | int \| null | Advisory only — unreliable for soil probes (§7) |
| `ieee` | string | Durable ID |

**Three states for the assistant to distinguish:**
1. **No reading yet** — null metrics → "no reading yet," not zero.
2. **Stale** — large `age_s` → answer but caveat ("measured ~N minutes ago").
3. **Coordinator/link down** — serial dead → "I can't reach that sensor right now."

---

## 11. Production Implementation

The deployed Pi-side tool is **`/home/campbell/soil/soilctl.py`** (CLI; `soilctl.py list` renders the fleet table, run under `watch -n 30` as a live dashboard). It implements the reader/state/identity/health model in §4–§10. The v2 reference reader remains a correct minimal statement of the same contract; see repo history or v2 of this doc if a from-scratch restatement is needed.

Dashboard columns: `NAME KIND LABEL MOIST TEMP(°F) HUMID BATT WARN LQI AGE IEEE`.

---

## 12. Key Design Decisions

- **Serial, not Wi-Fi on the ESP** — coexistence instability.
- **Bind to IEEE, not short** — short changes on rejoin.
- **Atomic per-metric `data` lines** — sensors send each datapoint in its own frame; the Pi assembles.
- **Uniform `data` stream across classes** — ESP normalizes Tuya and ZCL into one line shape; the Pi is class-agnostic.
- **Naming + unit conversion + humidity correction on the Pi** — all config/presentation state; the ESP stays a stateless relay.
- **`age_s` for health, LQI advisory only** — direct RF metrics aren't reliably exposed by this stack; delivery reliability is the real signal.

---

## 13. Operational Notes & Gotchas

- **One serial owner.** Stop the reader before reflashing the ESP.
- **Reader survives restarts** via the 30 s roster — don't rely on catching the boot roster.
- **Idle = silent.** Judge freshness by `age_s`, not line arrival.
- **Humidity correction lives on the Pi only** (§5) — never double-correct on the ESP.
- **Battery is rare** — long `null` stretches are normal.
- **Off-soil probe = 0 + warn 1**, reseated probe lags to next report cycle (§5).
- **Roster = direct children only** — revisit discovery if/when a router is added (§7).

---

## 14. Status & Remaining Roadmap

**Done / in production:** coordinator firmware (both sensor classes + climate control-plane); serial reader + state; `sensors.json` naming + enrollment; unit conversion; humidity correction; `age_s` health tracking; `soilctl.py` CLI + `watch` dashboard; multi-sensor fleet (10 devices); antenna/router decision (no action needed).

**Remaining / optional:**
1. Assistant soil/climate intent (local lookup, sibling of the weather handler).
2. Push/notifications (wet→dry alerts with hysteresis).
3. Robustness — serial reconnect, systemd service, watchdog.

**Optional ESP-side (not required):** a Pi-triggered "open join window" serial command, so new hardware can be paired without power-cycling the coordinator. (Humidity is intentionally NOT an ESP item — it's correctly owned by the Pi.)

---

*Coordinator firmware handles both sensor classes and the climate control-plane and is frozen. This document is the full interface contract; the only items that would touch the ESP are called out explicitly (optional on-demand join window, router-mode discovery).*

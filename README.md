# soil-coordinator

Local, cloud-free Zigbee sensing for houseplants and rooms — built from scratch on repurposed ESP32 hardware, with no proprietary hub and no vendor cloud.

A **dual-chip Zigbee hub** forms a Zigbee network, decodes two sensor protocols, and serves the readings over HTTP on your LAN. Deployed and running since October 2026 with a 10-sensor fleet (soil + climate). Named devices are reachable at `http://zbhub.local/conditions`.

## Why two chips

A single ESP32-C6 cannot be both a Zigbee coordinator and a WiFi server — the shared 2.4 GHz radio starves WiFi RX (the board stays associated but goes unreachable within ~1 minute). So the hub splits the roles across two ESP32s joined by a 3-wire UART link — the vendor-recommended dual-SoC approach:

```
[Tuya soil probes]   --Zigbee 0xEF00----\
[ZCL climate sensors] --Zigbee 0x0402/0x0405/0x0001--> [Chip A: ESP32-C6]
                                                         Zbhub_coord
                                                         Zigbee only, no WiFi
                                                               |
                                                               |  UART NDJSON, 115200, GPIO4/5
                                                               v
                                                        [Chip B: ESP32-C3*]
                                                         Zbhub_wifi
                                                         WiFi + HTTP, no Zigbee
                                                               |
                                                               |  HTTP (mDNS zbhub.local)
                                                               v
                                             LAN consumers (Pi voice-assistant, dashboards)
```
<sub>*Chip B is any WiFi-capable ESP32; UART pins are per-board (see the sketch header).</sub>

- **Chip A — `Zbhub_coord/`** (ESP32-C6): owns all Zigbee. Forms the network, decodes Tuya `0xEF00` soil datapoints and standard ZCL climate reports, binds + configures + polls the climate sensors, tracks per-sensor link quality, and streams each reading as a line of compact JSON over UART to chip B. Takes `permit_join`/`ping` commands back over the same link.
- **Chip B — `Zbhub_wifi/`** (ESP32-C3 or any WiFi ESP32): no Zigbee. Ingests the UART stream, holds the latest reading per sensor, applies naming / plant-vs-climate classification / per-sensor humidity scaling, persists identities to LittleFS, and serves HTTP.

## HTTP API (chip B)

| Route | Returns / does |
|---|---|
| `GET /conditions` | `{ "<name>": { soil_moisture, temperature, humidity, battery, moisture_warning, age_s, lqi, ieee, label, kind } }` |
| `GET /health` | `{ uptime_s, wifi_rssi, sensors, link_age_s, permit_s }` |
| `POST /name` | body `{ieee, name, kind:"plant"\|"climate", label, humidity_scale}` — persists identity/config |
| `POST /pair` | opens the Zigbee pairing window on chip A for 180 s |

`age_s` is the authoritative freshness signal; `lqi` (0–255, or null) is advisory link quality of the last report — low `lqi` + high `age_s` = marginal link, high `lqi` + high `age_s` = a drop.

A ready-to-run consumer is in [`examples/hub_client.py`](examples/hub_client.py) (stdlib only):

```bash
python3 examples/hub_client.py list                 # fleet table
python3 examples/hub_client.py pair                 # open pairing window 180 s
python3 examples/hub_client.py name <ieee> porch --kind climate --humidity-scale 10
```

### Pi consumer layer (`soil-reader` + `soilctl.py`)

The deployment runs a Pi-side aggregator, `soil-reader` (systemd, `http://127.0.0.1:8200`), with `pi/soilctl.py` as its CLI. On top of the hub it adds per-sensor config in `~/soil/sensors.json` (`dry_below`, `humidity_scale`, `offline_after_s`; `systemctl restart soil-reader` to apply) and a `/links` delivery-stats endpoint (`soilctl.py gaps`). See the handoff doc for details. `soilctl.py` reads `SOIL_URL` (default `http://127.0.0.1:8200`); with the USB coordinator retired, its serial-era help text is historical.

## Repo contents

| Path | What |
|---|---|
| `Zbhub_coord/Zbhub_coord.ino` | Chip A — Zigbee coordinator, decode, UART out |
| `Zbhub_wifi/Zbhub_wifi.ino` | Chip B — UART in, state, HTTP API |
| `Zbhub_wifi/secrets.h.example` | Template for WiFi credentials (copy to `secrets.h`, gitignored) |
| `pi/soilctl.py` | Production Pi management CLI — talks to the `soil-reader` service (`:8200`): naming, per-sensor dry/humidity/offline thresholds, `/links` gap stats, live `watch` |
| `examples/hub_client.py` | Minimal stdlib client that talks to the hub's HTTP **directly** (`zbhub.local`) — reference for wiring a new consumer |
| `docs/soil-sensor-rpi-handoff.md` | Full interface contract — UART wire protocol, HTTP API, identity model |
| `soil_coordinator/soil_coordinator.ino` | **Legacy** — the original single-chip (USB-serial) coordinator, superseded by the dual-chip hub; kept for history |

## Hardware

- **Chip A:** Waveshare / generic ESP32-C6 (headless; onboard WS2812 status LED — red=forming, magenta blink=pairing window open, green=running).
- **Chip B:** ESP32-C3 SuperMini (or any WiFi ESP32).
- **Link:** 3 wires, both 3.3 V, no level shifter — A GPIO5(TX)→B RX, A GPIO4(RX)←B TX, common GND.
- **Soil sensors:** Tuya AY-303Z (`_TZE284_` family), `0xEF00` datapoint protocol.
- **Climate sensors:** Tuya ZCL temp/humidity.

## Build

**Chip A (`Zbhub_coord`), Arduino IDE:** ESP32 core 3.3.x → **ESP32C6 Dev Module**, Zigbee Mode **ZCZR (coordinator/router)**, a **Zigbee ZCZR partition scheme**, **USB CDC On Boot = Enabled**, **Erase All Flash = DISABLED** (preserves the formed network across reflashes).

**Chip B (`Zbhub_wifi`):** match your board; **USB CDC On Boot = Enabled**, a partition scheme with a LittleFS/SPIFFS region. Library Manager: **ArduinoJson** (bblanchon) v7.x. Copy `secrets.h.example` → `secrets.h` and fill in WiFi credentials. Set `LINK_RX`/`LINK_TX` for your board (table in the sketch header).

## Sensor protocol notes

- **Bind by IEEE, never short address** — the 16-bit short changes on rejoin; the 64-bit IEEE is permanent.
- **Tuya soil datapoints** (this batch): `3`=soil_moisture, `5`=temperature÷10, `15`=battery%, `106`=moisture_warning, `109`=fixed threshold (ignored). Other DPs are calibration/config.
- **Humidity scaling:** these ZCL climate sensors report RH in deci-percent (10× smaller than the ZCL standard). Chip A forwards the raw value; **chip B applies a per-sensor `humidity_scale`** (set it to `10` for these sensors via `POST /name`). Plants have humidity suppressed (the Tuya soil firmware mirrors soil onto the humidity cluster).
- **LQI:** the stack delivers per-frame `ind.lqi` as 0 on some healthy frames and the neighbor table doesn't maintain LQI for sleepy end devices — so chip A keeps the **last non-zero per-frame LQI** per sensor.
- **Max children:** coordinator default is 10; raised to 32 to fit the fleet with headroom.

## Status

Deployed, 10 sensors, stable. Firmware functionally frozen. Remaining work is consumer-side (voice-assistant intent, push alerts).

## License

GPL-3.0

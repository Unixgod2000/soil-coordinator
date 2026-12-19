# soil-coordinator

Local, cloud-free Zigbee sensing for houseplants and rooms — built from scratch on a repurposed ESP32-C6, with no proprietary hub and no vendor cloud.

A damaged-display **Waveshare ESP32-C6-LCD-1.47** runs custom coordinator firmware that forms a Zigbee network, decodes two sensor protocols, and streams normalized JSON over USB to a Raspberry Pi. The Pi owns identity, naming, units, and presentation. Deployed and running since October 2026 with a 10-sensor fleet (soil + climate).

## Why

Cheap Tuya Zigbee soil/climate sensors normally phone home to the Tuya cloud through a vendor hub. This project keeps everything on hardware you own: the ESP32-C6 is the coordinator (no SmartThings/Tuya hub, no Zigbee2MQTT bridge required), and all data stays on the local network.

## What it does

- **Forms a Zigbee network** as a coordinator on the ESP32-C6's native 802.15.4 radio (arduino-esp32 core, `Zigbee ZCZR`).
- **Decodes Tuya soil probes** — the proprietary `0xEF00` datapoint protocol (`soil_moisture`, `temperature`, `battery`, `moisture_warning`), reverse-engineered per the sensor's actual datapoint map.
- **Decodes standard-ZCL climate sensors** — temperature / humidity / battery, including binding + configure-reporting + polling for sleepy devices that won't self-report.
- **Emits one uniform newline-JSON stream** over USB serial — the ESP is a stateless relay.
- **Pi-side tool (`soilctl.py`)** resolves each reading to a named plant, converts units, corrects a vendor humidity-scaling quirk, tracks freshness, and renders a live dashboard.

## Architecture

```
[Tuya soil probes]   --Zigbee 0xEF00----\
[ZCL climate sensors] --Zigbee 0x0402/0x0405/0x0001--> [ESP32-C6 coordinator] --USB serial JSON--> [Raspberry Pi: soilctl.py]
```

The ESP does radio + decode only. Identity (IEEE↔name), persistence, unit conversion, and health all live on the Pi. Full interface contract: [`docs/soil-sensor-rpi-handoff.md`](docs/soil-sensor-rpi-handoff.md).

**Design note:** the ESP does *not* run Wi-Fi — Zigbee-coordinator + Wi-Fi coexistence on a single-radio C6 is unstable. USB serial to the Pi is the transport; the Pi provides the network side.

## Repo contents

| Path | What | State |
|---|---|---|
| `README.md` | This overview | current |
| `docs/soil-sensor-rpi-handoff.md` | Full ESP↔Pi interface contract (v3, deployed) | current |
| `soil_coordinator/soil_coordinator.ino` | Coordinator firmware | **soil-only; predates the climate support and the phantom-IEEE filter fix** — see below |

> **Firmware note:** the sketch in this repo is the original soil-only coordinator. The deployed firmware has since added the ZCL climate decode path, the climate bind/configure/poll control-plane, the `join_window` events, and the `relationship == CHILD` neighbor filter (which fixed phantom/stale IEEEs leaking into the roster). The current flashed sketch (`soil_coordinator_therm`) and the Pi tool (`soilctl.py`) have not yet been committed here. See the handoff doc for the full current behavior and protocol.

## Hardware

- **Coordinator:** Waveshare ESP32-C6-LCD-1.47 (display optional/unused — runs headless).
- **Soil sensors:** Tuya AY-303Z (`_TZE284_` family), `0xEF00` datapoint protocol.
- **Climate sensors:** Tuya ZCL temp/humidity (e.g. ZTH11).
- **Host:** Raspberry Pi, USB-connected.

## Build & run

**Firmware (Arduino IDE):** ESP32 board package 3.3.x → board **ESP32C6 Dev Module**, Zigbee Mode **ZCZR (coordinator/router)**, a **Zigbee partition scheme**, **USB CDC On Boot = Enabled**, **Core Debug Level = None**. Flash the sketch; on boot it opens a 180 s join window and emits JSON.

**Pi:**
```bash
# stable device path (udev rule → /dev/soil-coordinator recommended)
pip install pyserial
python3 soilctl.py list              # one-shot fleet table
watch -n 30 python3 soilctl.py list  # live dashboard
```

## Sensor protocol notes

- **Bind by IEEE, never short address** — the 16-bit short address changes on rejoin; the 64-bit IEEE is permanent.
- **Tuya soil datapoints** (this batch): `3`=soil_moisture, `5`=temperature÷10, `15`=battery%, `106`=moisture_warning, `109`=fixed threshold (ignored). Other `dp<N>` are calibration/config.
- **Humidity scaling:** these ZCL climate sensors report RH in deci-percent (10× smaller than the ZCL standard); the Pi applies the ×10 correction. Do not also correct on the ESP (double-correction).
- **LQI/RSSI:** not reliably exposed by the esp-zigbee stack on C6 — use report-freshness (`age_s`), not LQI, as the health signal.

## Status

Deployed, 10 sensors, stable. Remaining work is Pi-side polish (assistant intent, push alerts, systemd service). Firmware is functionally frozen.

## License

GPL-3.0

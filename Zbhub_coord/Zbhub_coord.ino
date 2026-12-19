/* ============================================================
 * zbhub_coord — Zigbee COORDINATOR half of the dual-chip hub (ESP32-C6)
 * ------------------------------------------------------------
 * No WiFi. This chip owns all Zigbee: it forms the network, decodes sensor
 * reports, polls the climate sensors, and streams each decoded reading as a
 * line of JSON over UART (Serial1) to the WiFi chip ("chip B"). It also takes
 * simple commands back from chip B over the same UART (open the pairing
 * window, ping).
 *
 * WHY SPLIT: a single C6 cannot be both a Zigbee coordinator and a WiFi server
 * — the shared 2.4 GHz radio starves WiFi RX (vendor-confirmed; the board stays
 * associated but goes unreachable within ~1 min). So Zigbee lives here, alone,
 * and WiFi/HTTP lives on chip B. See project doc soil/zbhub-coexistence.md.
 *
 * TOOLS (Arduino IDE):
 *   Zigbee Mode       = Zigbee ZCZR (coordinator/router)
 *   USB CDC On Boot   = Enabled      (USB Serial is the debug console only)
 *   Partition Scheme  = a Zigbee ZCZR scheme, e.g. "Zigbee ZCZR 4MB with spiffs".
 *                       No WiFi now, so the app is much smaller — the stock
 *                       Zigbee partition fits; you do NOT need the custom
 *                       partitions.csv from the single-chip attempt. (If it ever
 *                       overflows, fall back to that csv.)
 *   Erase All Flash   = DISABLED (survive the formed network across reflashes).
 *
 * UART LINK (3 wires, both 3.3 V, NO level shifter):
 *   A GPIO5 (TX1) ───────> B RX
 *   A GPIO4 (RX1) <─────── B TX
 *   A GND        <──────> B GND
 *
 * WIRE PROTOCOL — newline-delimited JSON, 115200 8N1 on Serial1:
 *   A -> B  reading : {"t":"r","ieee":"<16hex>","short":N,"lqi":int, <fields>}
 *              lqi    = 0–255 link quality of the frame that carried this reading
 *                       (per-frame LQI from the APSDE indication; -1 = unknown).
 *              fields = any of  "soil":int  "temp":float  "hum":float
 *                               "batt":int  "warn":int
 *              NOTE: hum is the RAW standard-ZCL value (raw/100). Chip B applies
 *              the per-sensor humidity_scale and the plant-vs-climate rules.
 *   A -> B  join    : {"t":"j","ieee":"<16hex>","short":N}   (roster learned/changed)
 *   A -> B  status  : {"t":"s","net":1,"permit":SECS}
 *   B -> A  command : {"cmd":"permit_join","dur":180}        (open pairing window)
 *                     {"cmd":"ping"}
 *
 * During bring-up (before chip B exists) set LINK_ECHO 1 to mirror every
 * outgoing line to the USB console so you can watch readings on the Serial
 * Monitor directly.
 * ============================================================ */

#ifndef ZIGBEE_MODE_ZCZR
#error "Set Tools > Zigbee Mode > Zigbee ZCZR (coordinator/router)"
#endif

#include "Zigbee.h"
#include <map>
#include <list>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

// ---- Config ------------------------------------------------------------
#define THERM_EP            10        // local endpoint climate sensors bind to
#define POLL_MS             300000    // poll bound climate sensors every 5 min
#define INITIAL_POLL_MS     30000
#define CFG_CHECK_MS        5000
#define ROSTER_MS           2000
#define REANNOUNCE_MS       15000     // re-emit roster join lines so B resyncs even if it booted
                                      // at the same instant as A and missed the one-time join
#define REP_MIN_S          60
#define REP_MAX_S          600
#define REP_DELTA_TEMP     0.3f
#define REP_DELTA_HUMID    1.0f
#define OPEN_ON_BOOT_S     180        // network open for pairing on each boot

// UART link to chip B
#define LINK        Serial1
#define LINK_TX     5
#define LINK_RX     4
#define LINK_BAUD   115200
#define LINK_ECHO   1                 // 1 = also print outgoing lines to USB console

bool zb_apsde_data_indication_handler(esp_zb_apsde_data_ind_t ind);   // library's, for chaining

// ---- Shared state ------------------------------------------------------
static std::map<uint16_t, String> g_short;   // short -> IEEE (live roster)
static SemaphoreHandle_t g_mtx;
static ZigbeeThermostat zbTherm(THERM_EP);
static uint32_t g_boot_ms = 0;
static uint32_t g_permit_until = 0;    // millis() when the pairing window closes (drives the LED)
static uint32_t last_roster = 0, last_cfg = 0, last_poll = 0, last_hb = 0, last_announce = 0;
static bool did_initial_poll = false;
static std::map<String, bool> g_configured;   // IEEE -> reporting pushed

// Last good (non-zero) link quality per device, keyed by short address, taken
// from the per-frame APSDE indication (ind.lqi). Two raw sources are each
// unusable alone: the stack delivers ind.lqi as 0 on some frames even for a
// healthy link, and the neighbor table doesn't maintain LQI for sleepy end
// devices (it reads 0). So we keep the most recent NON-ZERO per-frame value per
// sensor — a zero frame leaves the stored value untouched. -1 (sent as null)
// until a sensor has produced one non-zero frame. Guarded by g_short's lock.
static std::map<uint16_t, int> g_lqi;         // short -> last good LQI (0-255)

#define LOCK()   xSemaphoreTakeRecursive(g_mtx, portMAX_DELAY)
#define UNLOCK() xSemaphoreGiveRecursive(g_mtx)

// ---- Status LED (onboard WS2812) --------------------------------------
// Onboard WS2812 RGB LED on this generic "WiFi6 ESP32-C6 RE:1.0" board is on
// GPIO15 (NOT the usual GPIO8 / RGB_BUILTIN — confirmed by pin sweep 2026-11-28).
// GPIO15 is a boot strapping pin, but it's only read at reset; driving it as the
// LED afterward is fine.
#define LED_PIN  15
#define LED_DIM  24
static inline void led(uint8_t r, uint8_t g, uint8_t b) { rgbLedWrite(LED_PIN, r, g, b); }
static inline bool led_phase() { return (millis() / 400) & 1; }
static void led_tick() {
  // forming (<8 s): solid red; pairing window open: blink magenta; else green.
  // The window is tracked by g_permit_until, so a /pair (permit_join) command
  // mid-run lights the LED too — not just the boot-time window.
  if (millis() - g_boot_ms < 8000)              { led(LED_DIM, 0, 0); return; }
  if ((int32_t)(g_permit_until - millis()) > 0) { led_phase() ? led(LED_DIM,0,LED_DIM) : led(0,0,0); return; }
  led(0, LED_DIM, 0);
}

// ---- Helpers -----------------------------------------------------------
static String ieee_to_string(const esp_zb_ieee_addr_t ieee) {
  char s[17];
  sprintf(s, "%02x%02x%02x%02x%02x%02x%02x%02x",
          ieee[7], ieee[6], ieee[5], ieee[4], ieee[3], ieee[2], ieee[1], ieee[0]);
  return String(s);
}

// Emit one reading line for the sensor at short address `src`. `fields` is the
// comma-joined JSON body (no braces), e.g.  "soil":55,"temp":21.4
// LQI is the last good per-frame value for this sensor (g_lqi), -1 if none yet.
static void emit_reading(uint16_t src, const char *fields) {
  LOCK();
  auto it = g_short.find(src);
  String ieee = (it != g_short.end()) ? it->second : String();
  UNLOCK();
  if (!ieee.length()) return;                 // unknown short -> drop; next report repeats
  LOCK();
  auto lq = g_lqi.find(src);
  int lqi = (lq != g_lqi.end()) ? lq->second : -1;   // -1 -> null until a non-zero frame seen
  UNLOCK();
  LINK.printf("{\"t\":\"r\",\"ieee\":\"%s\",\"short\":%u,\"lqi\":%d,%s}\n", ieee.c_str(), src, lqi, fields);
#if LINK_ECHO
  Serial.printf("{\"t\":\"r\",\"ieee\":\"%s\",\"short\":%u,\"lqi\":%d,%s}\n", ieee.c_str(), src, lqi, fields);
#endif
}
static void emit_join(uint16_t src, const String &ieee) {
  LINK.printf("{\"t\":\"j\",\"ieee\":\"%s\",\"short\":%u}\n", ieee.c_str(), src);
#if LINK_ECHO
  Serial.printf("{\"t\":\"j\",\"ieee\":\"%s\",\"short\":%u}\n", ieee.c_str(), src);
#endif
}

// ---- Roster (short -> IEEE) via the neighbor table ---------------------
static void poll_devices() {
  esp_zb_nwk_info_iterator_t it = ESP_ZB_NWK_INFO_ITERATOR_INIT;
  esp_zb_nwk_neighbor_info_t nb;
  if (!esp_zb_lock_acquire(pdMS_TO_TICKS(200))) return;   // timed, never block loop forever
  while (esp_zb_nwk_get_next_neighbor(&it, &nb) == ESP_OK) {
    if (nb.short_addr == 0x0000) continue;
    String ieee = ieee_to_string(nb.ieee_addr);
    LOCK();
    bool changed = (!g_short.count(nb.short_addr) || g_short[nb.short_addr] != ieee);
    // Drop any stale short for this IEEE (rejoin gives a new one), and its LQI.
    for (auto i2 = g_short.begin(); i2 != g_short.end(); ) {
      if (i2->second == ieee && i2->first != nb.short_addr) { g_lqi.erase(i2->first); i2 = g_short.erase(i2); }
      else ++i2;
    }
    g_short[nb.short_addr] = ieee;
    UNLOCK();
    if (changed) emit_join(nb.short_addr, ieee);
  }
  esp_zb_lock_release();
}

// ---- Tuya 0xEF00 (soil probes) ----------------------------------------
static void decode_tuya(uint16_t src, const uint8_t *a, uint8_t len) {
  if (len < 3) return;
  uint8_t cmd = a[2];
  if (cmd != 0x01 && cmd != 0x02) return;
  char f[160]; int fl = 0;
  uint16_t i = 5;
  while (i + 4 <= len) {
    uint8_t dp = a[i]; uint16_t dlen = (a[i + 2] << 8) | a[i + 3]; i += 4;
    if (i + dlen > len) break;
    int32_t val = 0; for (uint16_t k = 0; k < dlen; k++) val = (val << 8) | a[i + k]; i += dlen;
    const char *sep = fl ? "," : "";
    switch (dp) {
      case 3:   fl += snprintf(f + fl, sizeof(f) - fl, "%s\"soil\":%ld", sep, (long)val); break;
      case 5:   fl += snprintf(f + fl, sizeof(f) - fl, "%s\"temp\":%.1f", sep, val / 10.0); break;
      case 15:  fl += snprintf(f + fl, sizeof(f) - fl, "%s\"batt\":%ld", sep, (long)val); break;
      case 106: fl += snprintf(f + fl, sizeof(f) - fl, "%s\"warn\":%ld", sep, (long)val); break;
      default:  break;   // 109 threshold + calibration DPs ignored
    }
    if (fl < 0 || fl > (int)sizeof(f) - 20) break;
  }
  if (fl > 0) emit_reading(src, f);
}

// ---- Standard ZCL (climate sensors) -----------------------------------
static uint8_t zcl_type_len(uint8_t t) {
  switch (t) {
    case 0x10: case 0x18: case 0x20: case 0x28: case 0x30: return 1;
    case 0x19: case 0x21: case 0x29: case 0x31: return 2;
    case 0x22: case 0x2a: return 3;
    case 0x23: case 0x2b: case 0x39: return 4;
    default: return 0;
  }
}
static void decode_zcl(uint16_t src, uint16_t cluster, const uint8_t *a, uint8_t len) {
  if (len < 3) return;
  uint8_t fc = a[0]; uint16_t i = 1;
  if (fc & 0x04) i += 2;
  if (i + 1 >= len) return;
  uint8_t cmd = a[i + 1]; i += 2;
  bool isReadResp = (cmd == 0x01);
  if (cmd != 0x0a && cmd != 0x01) return;
  char f[96]; int fl = 0;
  while (i + 3 <= len) {
    uint16_t attr = a[i] | (a[i + 1] << 8); i += 2;
    if (isReadResp) { if (i >= len) break; uint8_t st = a[i++]; if (st != 0x00) continue; }
    if (i >= len) break;
    uint8_t type = a[i++]; uint8_t vlen = zcl_type_len(type);
    if (vlen == 0 || i + vlen > len) break;
    uint32_t raw = 0; for (uint8_t k = 0; k < vlen; k++) raw |= (uint32_t)a[i + k] << (8 * k); i += vlen;
    const char *sep = fl ? "," : "";
    if (cluster == 0x0402 && attr == 0x0000) {
      int16_t t = (int16_t)raw; if (t != (int16_t)0x8000)
        fl += snprintf(f + fl, sizeof(f) - fl, "%s\"temp\":%.2f", sep, t / 100.0);
    } else if (cluster == 0x0405 && attr == 0x0000) {
      if ((uint16_t)raw != 0xFFFF)
        fl += snprintf(f + fl, sizeof(f) - fl, "%s\"hum\":%.2f", sep, (uint16_t)raw / 100.0);
    } else if (cluster == 0x0001 && attr == 0x0021) {
      if ((uint8_t)raw != 0xFF)
        fl += snprintf(f + fl, sizeof(f) - fl, "%s\"batt\":%d", sep, (uint8_t)raw / 2);
    }
    if (fl < 0 || fl > (int)sizeof(f) - 20) break;
  }
  if (fl > 0) emit_reading(src, f);
}

bool my_apsde_handler(esp_zb_apsde_data_ind_t ind) {
  if (ind.status == 0x00) {
    if (ind.lqi > 0) {                          // keep last good LQI per sensor; ignore 0 frames
      LOCK(); g_lqi[ind.src_short_addr] = ind.lqi; UNLOCK();
    }
    switch (ind.cluster_id) {
      case 0xEF00: decode_tuya(ind.src_short_addr, ind.asdu, ind.asdu_length); break;
      case 0x0402: case 0x0405: case 0x0001:
        decode_zcl(ind.src_short_addr, ind.cluster_id, ind.asdu, ind.asdu_length); break;
      default: break;
    }
  }
  return zb_apsde_data_indication_handler(ind);
}

// ---- Thermostat control plane: bind + configure + poll climate sensors
static void configure_bound() {
  std::list<zb_device_params_t *> bound = zbTherm.getBoundDevices();
  for (auto *d : bound) {
    String ieee = ieee_to_string(d->ieee_addr);
    if (g_configured.count(ieee)) continue;
    zbTherm.setTemperatureReporting(d->endpoint, d->ieee_addr, REP_MIN_S, REP_MAX_S, REP_DELTA_TEMP);
    delay(100);
    zbTherm.setHumidityReporting(d->endpoint, d->ieee_addr, REP_MIN_S, REP_MAX_S, REP_DELTA_HUMID);
    delay(100);
    zbTherm.getTemperature(d->endpoint, d->ieee_addr);
    delay(100);
    zbTherm.getHumidity(d->endpoint, d->ieee_addr);
    g_configured[ieee] = true;
  }
}
static void poll_bound() {   // climate sensors ACK configure-reporting but ignore it -> poll
  std::list<zb_device_params_t *> bound = zbTherm.getBoundDevices();
  for (auto *d : bound) {
    zbTherm.getTemperature(d->endpoint, d->ieee_addr); delay(150);
    zbTherm.getHumidity(d->endpoint, d->ieee_addr);    delay(150);
  }
}

// ---- Command channel from chip B --------------------------------------
static void open_network(uint8_t dur) {
  esp_zb_lock_acquire(portMAX_DELAY);
  esp_zb_bdb_open_network(dur);        // if this symbol is missing in your core, use Zigbee.openNetwork(dur)
  esp_zb_lock_release();
  g_permit_until = millis() + (uint32_t)dur * 1000UL;   // light the magenta blink for the window
  LINK.printf("{\"t\":\"s\",\"net\":1,\"permit\":%u}\n", dur);
}
static void process_cmd(const char *s) {
  if (strstr(s, "permit_join")) {
    int dur = OPEN_ON_BOOT_S;
    const char *d = strstr(s, "dur");
    if (d) { while (*d && (*d < '0' || *d > '9')) d++; int v = atoi(d); if (v > 0 && v <= 254) dur = v; }
    open_network((uint8_t)dur);
  } else if (strstr(s, "ping")) {
    LINK.printf("{\"t\":\"s\",\"net\":1,\"permit\":0}\n");
  }
}
static void handle_link_rx() {
  static char buf[160]; static int bl = 0;
  while (LINK.available()) {
    char c = LINK.read();
    if (c == '\n' || c == '\r') { if (bl > 0) { buf[bl] = 0; process_cmd(buf); bl = 0; } }
    else if (bl < (int)sizeof(buf) - 1) { buf[bl++] = c; }
  }
}

// ---- Arduino entry points ---------------------------------------------
// Default coordinator config allows only 10 direct children, and you have
// exactly 10 sensors - the 11th is refused at join, not lost to range.
// Raised here; keep in step with the physical sensor count plus headroom.
#define HUB_MAX_CHILDREN 32

void setup() {
  Serial.begin(115200);                            // USB console (debug)
  LINK.begin(LINK_BAUD, SERIAL_8N1, LINK_RX, LINK_TX);   // link to chip B
  delay(300);
  Serial.println("{\"event\":\"boot\",\"build\":\"zbhub_coord-lqi3\"}");
  g_boot_ms = millis();
  led(LED_DIM, 0, 0);
  g_mtx = xSemaphoreCreateRecursiveMutex();

  zbTherm.setManufacturerAndModel("zbhub", "ZigbeeSensorHub");
  Zigbee.addEndpoint(&zbTherm);
  Zigbee.setRebootOpenNetwork(OPEN_ON_BOOT_S);     // open for pairing on each boot

  // Same as Zigbee.begin(ZIGBEE_COORDINATOR) but with a raised child limit.
  // erase_nvs MUST stay false: true calls esp_zb_nvram_erase_at_start(), which
  // wipes the formed network and would mean re-pairing every sensor.
  esp_zb_cfg_t zb_cfg = ZIGBEE_DEFAULT_COORDINATOR_CONFIG();
  zb_cfg.nwk_cfg.zczr_cfg.max_children = HUB_MAX_CHILDREN;
  if (!Zigbee.begin(&zb_cfg, false)) {
    Serial.println("{\"event\":\"error\",\"msg\":\"zigbee begin failed\"}");
    while (true) delay(1000);
  }
  esp_zb_aps_data_indication_handler_register(my_apsde_handler);
  g_permit_until = millis() + (uint32_t)OPEN_ON_BOOT_S * 1000UL;   // boot pairing window (matches setRebootOpenNetwork)
  Serial.printf("{\"event\":\"ready\",\"max_children\":%d}\n", HUB_MAX_CHILDREN);
}

void loop() {
  uint32_t now = millis();
  if (now - last_roster > ROSTER_MS)   { last_roster = now; poll_devices(); }
  if (now - last_cfg    > CFG_CHECK_MS) { last_cfg = now; configure_bound(); }
  if (!did_initial_poll && now > INITIAL_POLL_MS) { did_initial_poll = true; last_poll = now; poll_bound(); }
  else if (now - last_poll > POLL_MS)  { last_poll = now; poll_bound(); }
  if (now - last_announce > REANNOUNCE_MS) {   // re-announce the roster so B stays in sync
    last_announce = now;
    LOCK();
    for (auto &kv : g_short) emit_join(kv.first, kv.second);
    UNLOCK();
  }
  handle_link_rx();
  if (now - last_hb > 10000) {                      // console heartbeat (USB)
    last_hb = now;
    LOCK(); int ns = (int)g_short.size(); UNLOCK();
    Serial.printf("{\"event\":\"hb\",\"up_s\":%lu,\"roster\":%d}\n",
                  (unsigned long)((now - g_boot_ms) / 1000), ns);
  }
  led_tick();
  delay(20);
}

/* ============================================================
 * zbhub_wifi — WiFi/HTTP half of the dual-chip hub (any ESP32 with WiFi)
 * ------------------------------------------------------------
 * No Zigbee. Reads newline-delimited JSON readings from the coordinator chip
 * ("chip A", zbhub_coord) over UART, holds the latest reading per sensor,
 * applies the naming / plant-vs-climate / humidity-scale rules, persists the
 * names, and serves it all over HTTP. This is the stable WiFi half proven by
 * the wifi_soak soak test, plus the state layer from the single-chip attempt.
 *
 * ENDPOINTS
 *   GET  /conditions -> { "<name>": {soil_moisture,temperature,humidity,battery,
 *                          moisture_warning,age_s,ieee,label,kind,lqi} }
 *                       (same shape the Pi's soil_client.py already expects;
 *                        lqi 0-255 is the link quality of the last report, or
 *                        null if none yet — a low lqi with a high age_s is a
 *                        marginal link, a high lqi with high age_s is a drop.)
 *   GET  /health     -> { uptime_s, wifi_rssi, sensors, link_age_s, permit_s }
 *   POST /name       -> body {"ieee":"..","name":"..","kind":"plant|climate",
 *                             "label":"..","humidity_scale":10}   (persists)
 *   POST /pair       -> opens the Zigbee pairing window on chip A for 180 s
 *
 * DEPENDENCIES
 *   - esp32 Arduino core (WiFi.h, WebServer.h, ESPmDNS.h, LittleFS.h — all bundled)
 *   - ArduinoJson (bblanchon) v7.x        <-- the only Library Manager install
 *
 * TOOLS: match your board; USB CDC On Boot = Enabled (console); a partition
 *        scheme with a SPIFFS/LittleFS region (most "default 4MB with spiffs").
 *
 * UART LINK TO CHIP A — set LINK_RX / LINK_TX for YOUR board:
 *   Classic ESP32 (WROOM/WROVER):  LINK_RX 16   LINK_TX 17
 *   ESP32-C3:                      LINK_RX 6    LINK_TX 7
 *   ESP32-S3:                      LINK_RX 17   LINK_TX 18
 * Wiring (3 wires, both 3.3 V, NO level shifter):
 *   A GPIO5 (TX1) ──> B LINK_RX
 *   A GPIO4 (RX1) <── B LINK_TX
 *   A GND        <─> B GND
 * ============================================================ */

#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <map>

#include "secrets.h"      // WIFI_SSID / WIFI_PASS (copy of chip-A-less secrets), out of git
#if !defined(WIFI_SSID) || !defined(WIFI_PASS)
#error "Add a secrets.h tab with #define WIFI_SSID \"...\" and #define WIFI_PASS \"...\""
#endif

// ---- Board UART pins (EDIT THESE for your board, see table above) ------
// Set for ESP32-C3 mini/SuperMini: GPIO6/7 are broken out and clear of the
// strapping pins (2,8,9), BOOT (9), onboard LED (8) and native USB (18/19).
#define LINK_RX   6
#define LINK_TX   7
#define LINK      Serial1
#define LINK_BAUD 115200

#ifndef HUB_HOSTNAME
#define HUB_HOSTNAME "zbhub"        // -> http://zbhub.local/
#endif
static const char *HOSTNAME = HUB_HOSTNAME;
#define SENSORS_FILE "/sensors.json"

// ---- State -------------------------------------------------------------
struct Reading {
  bool has_soil = false;  int   soil_moisture = 0;
  bool has_temp = false;  float temperature   = 0;   // deg C
  bool has_hum  = false;  float humidity_raw  = 0;    // RAW from A (raw/100); scale applied at output
  bool has_batt = false;  int   battery       = 0;
  bool has_warn = false;  int   moisture_warning = 0;
  int  lqi = -1;          // last link quality (0-255) reported by chip A; -1 = none yet
  uint32_t last_ms = 0;
  uint16_t short_addr = 0;
};
struct Meta {
  String name;            // friendly name; empty -> auto "plant N"
  String label;
  String kind;            // "plant" | "climate" | "" (infer)
  float  humidity_scale = 1.0f;
};
static std::map<String, Reading> g_table;   // IEEE -> reading
static std::map<String, Meta>    g_names;   // IEEE -> identity/config
static WebServer http(80);
static uint32_t g_boot_ms = 0, last_link_ms = 0, last_hb = 0;
static int g_permit_s = 0;

// ---- Classification ----------------------------------------------------
static String kind_of(const String &ieee) {
  auto m = g_names.find(ieee);
  if (m != g_names.end() && (m->second.kind == "plant" || m->second.kind == "climate"))
    return m->second.kind;
  auto r = g_table.find(ieee);
  if (r != g_table.end()) {
    if (r->second.has_soil) return "plant";     // soil wins (Tuya mirrors onto humidity)
    if (r->second.has_hum)  return "climate";
  }
  return "plant";
}
static void auto_enroll(const String &ieee) {
  if (g_names.count(ieee)) return;
  int n = 1; bool taken = true;
  while (taken) {
    taken = false; String cand = "plant " + String(n);
    for (auto &kv : g_names) if (kv.second.name == cand) { taken = true; n++; break; }
  }
  g_names[ieee].name = "plant " + String(n);
}

// ---- Persistence -------------------------------------------------------
static void load_names() {
  if (!LittleFS.begin(true)) { Serial.println("{\"event\":\"error\",\"msg\":\"littlefs\"}"); return; }
  File f = LittleFS.open(SENSORS_FILE, "r");
  if (!f) return;
  JsonDocument doc;
  if (deserializeJson(doc, f) == DeserializationError::Ok) {
    for (JsonPair kv : doc.as<JsonObject>()) {
      Meta &m = g_names[String(kv.key().c_str())];
      JsonObject o = kv.value().as<JsonObject>();
      m.name  = o["name"]  | "";
      m.label = o["label"] | "";
      m.kind  = o["kind"]  | "";
      m.humidity_scale = o["humidity_scale"] | 1.0f;
    }
  }
  f.close();
}
static void save_names() {
  JsonDocument doc;
  for (auto &kv : g_names) {
    JsonObject o = doc[kv.first].to<JsonObject>();
    o["name"] = kv.second.name;
    if (kv.second.label.length()) o["label"] = kv.second.label;
    if (kv.second.kind.length())  o["kind"]  = kv.second.kind;
    if (kv.second.humidity_scale != 1.0f) o["humidity_scale"] = kv.second.humidity_scale;
  }
  File f = LittleFS.open(SENSORS_FILE, "w");
  if (f) { serializeJson(doc, f); f.close(); }
}

// ---- UART ingest: parse NDJSON lines from chip A -----------------------
static void ingest(const char *line) {
  JsonDocument d;
  if (deserializeJson(d, line)) return;              // ignore malformed
  const char *t = d["t"] | "";
  if (!strcmp(t, "s")) { g_permit_s = d["permit"] | 0; last_link_ms = millis(); return; }
  String ieee = d["ieee"] | "";
  if (!ieee.length()) return;
  last_link_ms = millis();
  if (!g_names.count(ieee)) auto_enroll(ieee);
  Reading &r = g_table[ieee];
  r.short_addr = d["short"] | 0;
  if (!strcmp(t, "j")) return;       // join line: presence only, NOT a reading
  // Only a reading line stamps last_ms. The roster re-announces a join line
  // for every device every 15 s, so stamping above made every sensor look
  // 0-15 s fresh forever and hid one that had stopped reporting entirely.
  r.last_ms = millis();
  // reading line: merge whatever fields are present
  if (d["soil"].is<int>())   { r.has_soil = true; r.soil_moisture = d["soil"]; }
  if (d["temp"].is<float>() || d["temp"].is<int>()) { r.has_temp = true; r.temperature = d["temp"].as<float>(); }
  if (d["hum"].is<float>()  || d["hum"].is<int>())  { r.has_hum  = true; r.humidity_raw = d["hum"].as<float>(); }
  if (d["batt"].is<int>())   { r.has_batt = true; r.battery = d["batt"]; }
  if (d["warn"].is<int>())   { r.has_warn = true; r.moisture_warning = d["warn"]; }
  if (d["lqi"].is<int>())    r.lqi = d["lqi"];       // per-report link quality from chip A
}
static void link_rx() {
  static char buf[200]; static int bl = 0;
  while (LINK.available()) {
    char c = LINK.read();
    if (c == '\n' || c == '\r') { if (bl > 0) { buf[bl] = 0; ingest(buf); bl = 0; } }
    else if (bl < (int)sizeof(buf) - 1) { buf[bl++] = c; }
  }
}

// ---- HTTP --------------------------------------------------------------
static void build_conditions(JsonDocument &doc) {
  uint32_t now = millis();
  for (auto &kv : g_names) {
    const String &ieee = kv.first;
    String name = kv.second.name.length() ? kv.second.name : ieee;
    JsonObject o = doc[name].to<JsonObject>();
    auto r = g_table.find(ieee);
    String kind = kind_of(ieee);
    if (r != g_table.end() && r->second.last_ms) {
      Reading &x = r->second;
      if (x.has_soil) o["soil_moisture"] = x.soil_moisture;                       else o["soil_moisture"] = (char*)nullptr;
      if (x.has_temp) o["temperature"]   = roundf(x.temperature * 10) / 10.0f;     else o["temperature"]   = (char*)nullptr;
      // humidity: suppressed for plants; else raw * per-sensor scale
      if (x.has_hum && kind != "plant")
        o["humidity"] = roundf(x.humidity_raw * kv.second.humidity_scale * 10) / 10.0f;
      else
        o["humidity"] = (char*)nullptr;
      if (x.has_batt) o["battery"]          = x.battery;          else o["battery"]          = (char*)nullptr;
      if (x.has_warn) o["moisture_warning"] = x.moisture_warning; else o["moisture_warning"] = (char*)nullptr;
      o["age_s"] = (int)((now - x.last_ms) / 1000);
      if (x.lqi >= 0) o["lqi"] = x.lqi; else o["lqi"] = (char*)nullptr;
    } else {
      o["soil_moisture"] = (char*)nullptr; o["temperature"] = (char*)nullptr;
      o["humidity"] = (char*)nullptr; o["battery"] = (char*)nullptr;
      o["moisture_warning"] = (char*)nullptr; o["age_s"] = (char*)nullptr;
      o["lqi"] = (char*)nullptr;
    }
    o["ieee"]  = ieee;
    if (kv.second.label.length()) o["label"] = kv.second.label; else o["label"] = (char*)nullptr;
    o["kind"]  = kind;
  }
}
static void h_conditions() {
  JsonDocument doc; build_conditions(doc);
  String out; serializeJson(doc, out);
  http.send(200, "application/json", out);
}
static void h_health() {
  JsonDocument doc;
  doc["uptime_s"]   = (millis() - g_boot_ms) / 1000;
  doc["wifi_rssi"]  = WiFi.RSSI();
  doc["sensors"]    = (int)g_names.size();
  doc["link_age_s"] = last_link_ms ? (int)((millis() - last_link_ms) / 1000) : -1;  // -1 = never heard A
  doc["permit_s"]   = g_permit_s;
  String out; serializeJson(doc, out);
  http.send(200, "application/json", out);
}
static void h_name() {
  if (!http.hasArg("plain")) { http.send(400, "application/json", "{\"error\":\"body required\"}"); return; }
  JsonDocument b;
  if (deserializeJson(b, http.arg("plain"))) { http.send(400, "application/json", "{\"error\":\"bad json\"}"); return; }
  String ieee = b["ieee"] | "", name = b["name"] | "";
  if (!ieee.length() || !name.length()) { http.send(400, "application/json", "{\"error\":\"ieee+name required\"}"); return; }
  Meta &m = g_names[ieee];
  m.name = name;
  if (b["label"].is<const char*>() || b["label"].is<int>()) m.label = b["label"].as<String>();
  String k = b["kind"] | "";
  if (k == "plant" || k == "climate") m.kind = k;
  if (b["humidity_scale"].is<float>() || b["humidity_scale"].is<int>()) m.humidity_scale = b["humidity_scale"].as<float>();
  save_names();
  http.send(200, "application/json", "{\"ok\":true}");
}
static void h_pair() {
  LINK.println("{\"cmd\":\"permit_join\",\"dur\":180}");   // tell chip A to open the network
  http.send(200, "application/json", "{\"ok\":true,\"permit\":180}");
}

// ---- Setup / loop ------------------------------------------------------
void setup() {
  Serial.begin(115200);                                     // USB console
  delay(1500);                                              // let USB-CDC enumerate so early prints survive
  Serial.println("M0 start");             Serial.flush();
  g_boot_ms = millis();

  Serial.println("M1 pre-LINK");          Serial.flush();
  LINK.begin(LINK_BAUD, SERIAL_8N1, LINK_RX, LINK_TX);      // link from chip A
  Serial.println("M2 post-LINK");         Serial.flush();

  load_names();
  Serial.println("M3 post-LittleFS");     Serial.flush();

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.println("M4 post-WiFi.begin");   Serial.flush();
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(500); Serial.printf("{\"event\":\"wifi\",\"status\":%d}\n", WiFi.status());
  }
  WiFi.setSleep(false);                                     // stay reachable (no Zigbee here, but keep it)
  Serial.printf("{\"event\":\"net\",\"ip\":\"%s\",\"rssi\":%d}\n",
                WiFi.localIP().toString().c_str(), WiFi.RSSI());
  if (MDNS.begin(HOSTNAME)) MDNS.addService("http", "tcp", 80);
  Serial.println("M5 post-mDNS");         Serial.flush();

  http.on("/conditions", HTTP_GET, h_conditions);
  http.on("/health",     HTTP_GET, h_health);
  http.on("/name",       HTTP_POST, h_name);
  http.on("/pair",       HTTP_POST, h_pair);
  http.onNotFound([]() { http.send(404, "application/json", "{\"error\":\"not found\"}"); });
  http.begin();
  Serial.println("M6 ready");             Serial.flush();
}

void loop() {
  link_rx();
  http.handleClient();
  if (millis() - last_hb > 10000) {
    last_hb = millis();
    Serial.printf("{\"event\":\"hb\",\"up_s\":%lu,\"wifi\":%d,\"rssi\":%d,\"heap\":%lu,\"sensors\":%d,\"link_age_s\":%d}\n",
                  (unsigned long)((millis() - g_boot_ms) / 1000),
                  WiFi.status() == WL_CONNECTED ? 1 : 0, (int)WiFi.RSSI(),
                  (unsigned long)ESP.getFreeHeap(), (int)g_names.size(),
                  last_link_ms ? (int)((millis() - last_link_ms) / 1000) : -1);
  }
  delay(2);
}

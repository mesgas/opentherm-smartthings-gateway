#pragma once
// Link diagnostics: which side do the failed exchanges come from? Served at GET /api/diag.
//  - thermostat side: frames received, corrupted / truncated ones, pauses longer than DIAG_GAP_MS (the protocol
//    wants a message about every second);
//  - boiler side: answers, timeouts and corrupted frames, for relayed and for gateway requests;
//  - gateway itself: parts of loop() that blocked for more than DIAG_STALL_MS.
#include <Arduino.h>
#include <ArduinoJson.h>
#include <OpenTherm.h>

constexpr uint32_t DIAG_GAP_MS   = 2000;
constexpr uint32_t DIAG_STALL_MS = 300;

enum DiagType : uint8_t { DIAG_TH_PAUSE, DIAG_TH_CORRUPT, DIAG_BOILER_TIMEOUT, DIAG_BOILER_CORRUPT, DIAG_STALL };
struct DiagEvent { uint32_t atMs; uint8_t type; uint8_t id; uint16_t ms; uint16_t stall; };
struct DiagSide { uint32_t ok = 0, timeout = 0, corrupt = 0; };

static struct {
  DiagSide thermostat, relay, own;       // own = requests made by the gateway itself
  uint32_t pauses = 0, maxPauseMs = 0, maxRelayMs = 0, maxStallMs = 0;
  uint32_t lastThMs = 0;
  uint16_t stallSinceTh = 0;             // longest stall since the last thermostat frame
  DiagEvent log[64];
  uint8_t head = 0, count = 0;
} diag;

static void diagEvent(DiagType type, uint8_t id, uint32_t ms) {
  diag.log[diag.head] = { millis(), type, id, (uint16_t)min(ms, 65535UL), diag.stallSinceTh };
  diag.head = (diag.head + 1) % 64;
  if (diag.count < 64) diag.count++;
}

static void diagThermostat(OpenThermResponseStatus status) {
  if (status != OpenThermResponseStatus::SUCCESS) {
    if (status == OpenThermResponseStatus::TIMEOUT) diag.thermostat.timeout++; else diag.thermostat.corrupt++;
    diagEvent(DIAG_TH_CORRUPT, 0, 0);
    return;
  }
  const uint32_t now = millis();
  const uint32_t pause = diag.lastThMs ? now - diag.lastThMs : 0;
  if (pause > DIAG_GAP_MS) {
    diag.pauses++;
    if (pause > diag.maxPauseMs) diag.maxPauseMs = pause;
    diagEvent(DIAG_TH_PAUSE, 0, pause);
  }
  diag.thermostat.ok++;
  diag.lastThMs = now;
  diag.stallSinceTh = 0;
}

// DATA_INVALID / UNKNOWN_DATA_ID are valid answers that the library reports as INVALID
static void diagBoiler(DiagSide &side, uint8_t id, OpenThermResponseStatus status, unsigned long resp, uint32_t ms) {
  const uint8_t type = (resp >> 28) & 0x7;
  if (status == OpenThermResponseStatus::SUCCESS ||
      (status == OpenThermResponseStatus::INVALID && (type == 6 || type == 7) && !OpenTherm::parity(resp))) {
    side.ok++;
  } else if (status == OpenThermResponseStatus::INVALID) {
    side.corrupt++;
    diagEvent(DIAG_BOILER_CORRUPT, id, ms);
  } else {
    side.timeout++;
    diagEvent(DIAG_BOILER_TIMEOUT, id, ms);
  }
}

// part: 1 outdoor probe, 2 statistics, 3 regulator, 4 gateway requests, 5 web server, 6 network
static void diagStall(uint8_t part, uint32_t ms) {
  if (ms < DIAG_STALL_MS) return;
  if (ms > diag.maxStallMs) diag.maxStallMs = ms;
  if (ms > diag.stallSinceTh) diag.stallSinceTh = (uint16_t)min(ms, 65535UL);
  diagEvent(DIAG_STALL, part, ms);
}

static void diagSide(JsonObject o, const DiagSide &s) {
  o["ok"] = s.ok;
  o["timeout"] = s.timeout;
  o["corrupt"] = s.corrupt;
}

static void diagJson(JsonDocument &doc) {
  static const char *const names[] = { "thermostatPause", "thermostatCorrupt", "boilerTimeout", "boilerCorrupt", "gatewayStall" };
  doc["uptime"] = millis() / 1000;
  diagSide(doc["fromThermostat"].to<JsonObject>(), diag.thermostat);
  diagSide(doc["boilerRelayed"].to<JsonObject>(), diag.relay);
  diagSide(doc["boilerOwn"].to<JsonObject>(), diag.own);
  doc["pauses"] = diag.pauses;
  doc["maxPauseMs"] = diag.maxPauseMs;
  doc["maxRelayMs"] = diag.maxRelayMs;
  doc["maxStallMs"] = diag.maxStallMs;
  JsonArray ev = doc["events"].to<JsonArray>();
  for (uint8_t i = 0; i < diag.count; i++) {          // oldest first
    const DiagEvent &e = diag.log[(diag.head + 64 - diag.count + i) % 64];
    JsonObject o = ev.add<JsonObject>();
    o["at"] = e.atMs;
    o["type"] = names[e.type];
    o["id"] = e.id;
    o["ms"] = e.ms;
    o["stall"] = e.stall;
  }
}

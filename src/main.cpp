// OpenTherm gateway with an HTTP API (for the SmartThings Edge driver in driver/)
//
//   original thermostat <-> [slave shield] C3 mini [master shield] <-> boiler
//
// The gateway relays every message transparently. In addition it:
//  - reads all the data that passes through and exposes the state as JSON;
//  - can switch heating / domestic hot water off (clears the bits in the status message);
//  - can cap the flow temperature requested by the thermostat;
//  - can force the domestic hot water setpoint;
//  - in the gaps between thermostat cycles, asks the boiler for data the thermostat does not request.
//
// OpenTherm relaying works even when Wi-Fi is not connected.
//
// API:
//   GET  /api/state      full state
//   POST /api/settings   JSON with one or more of: chEnable, dhwEnable, chMax, dhwSetpoint,
//                        roomControl, roomTarget, flowAuto, outdoorEnabled
//   GET  /api/ids        OpenTherm IDs seen (debug)
//   GET  /api/diag       link errors and pauses, per side (see diag.h)
//   POST /api/diag/quiet 15 min test: errors with Wi-Fi on, then off (5 min), then on again
//   GET  /api/probe?id=N read-only test request of one ID
//   GET  /                statistics page (24 h charts)
//   GET  /api/stats      24 h summary (burner minutes, starts, condensing share...); ?range=30d for 30 days
//   GET  /api/history    24 h history (?step=N minutes) or ?range=30d (?step=N half-hours)

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <OpenTherm.h>
#include <math.h>
#include "secrets.h"   // first: it may override HOSTNAME
#include "config.h"
#include "webpage.h"
#include "diag.h"

// ===========================================================================
// OpenTherm
// ===========================================================================
OpenTherm mOT(PIN_M_IN, PIN_M_OUT);         // talks to the boiler (acts as the thermostat)
OpenTherm sOT(PIN_S_IN, PIN_S_OUT, true);   // talks to the thermostat (acts as the boiler)

void IRAM_ATTR mIsr() { mOT.handleInterrupt(); }
void IRAM_ATTR sIsr() { sOT.handleInterrupt(); }

// message types (bits 28-30)
constexpr uint8_t T_READ_DATA = 0, T_WRITE_DATA = 1, T_READ_ACK = 4, T_WRITE_ACK = 5, T_UNKNOWN_ID = 7;

// ===========================================================================
// Settings changeable from SmartThings (stored in flash)
// ===========================================================================
struct Settings {
  bool  chEnable    = true;              // heating allowed
  bool  dhwEnable   = true;              // domestic hot water allowed
  float chMax       = CH_MAX_NO_LIMIT;   // flow temperature cap (CH_MAX_NO_LIMIT = no cap)
  bool  dhwOverride = false;             // hot water setpoint forced from SmartThings
  float dhwSetpoint = 50;                // forced value (or last known)
  bool  roomControl = false;             // true = the gateway regulates the room towards the SmartThings target
  float roomTarget  = 20;                // desired room temperature
  bool  flowAuto    = false;             // automatic (eco) flow temperature while the original thermostat is in command
  bool  outdoorEnabled = false;          // outdoor probe connected (enable only after wiring the probe)
} cfg;

Preferences prefs;
bool dhwWriteNow = false;

static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// room regulator state (updated by controlStep)
bool  ctrlActive = false;   // true = actually in command (mode on and room temperature fresh)
bool  ctrlHeat = false;     // computed heating request
bool  ctrlFlowActive = false;   // automatic flow active (the original thermostat decides when to heat)
float ctrlTSet = 0;         // computed flow temperature
float ctrlI = 0;            // integral term (learned, stored in flash)
float ctrlCeil = 0;         // current flow temperature ceiling
bool  ctrlBoost = false;    // recovery: the house has been well below target for too long
unsigned long highErrSince = 0;
float ctrlCreep = 0;        // extra ceiling above the heating curve (see CTRL_CREEP_*)
unsigned long lowErrSince = 0;
unsigned long lastRoomMs = 0;    // last room temperature update
unsigned long lastCtrlWrite = 0;

// ===========================================================================
// Last values read (NAN = not known yet / not supported by the boiler)
// ===========================================================================
float vFlow = NAN, vRet = NAN, vDhw = NAN, vOut = NAN, vRoom = NAN, vChSet = NAN;
float vPress = NAN, vMod = NAN, vDhwFlow = NAN, vExhaust = NAN, vFaultCode = NAN;
float vDhwSetBoiler = NAN;     // hot water setpoint read from the boiler
float vRoomSet = NAN;          // room setpoint of the original thermostat (ID 16)
float outdoorMv = NAN;         // raw voltage read from the outdoor probe (diagnostics)
float outdoorOhm = NAN;        // computed probe resistance (diagnostics)
float lastThermoDhw = NAN;     // last hot water setpoint written by the thermostat
int8_t bFlame = -1, bCh = -1, bDhw = -1, bFault = -1;   // -1 = unknown
int8_t tCh = -1, tDhw = -1;    // what the thermostat asks for (enable bits)

uint32_t seenIds[4] = {0, 0, 0, 0};     // IDs requested by the thermostat (bitmap 0-127)
bool     unsupported[128] = {false};    // IDs rejected by the boiler
uint8_t  failCount[128] = {0};          // consecutive timeouts per ID (extra requests only)
unsigned long lastForwardMs = 0;
bool     pollPending = false;
uint16_t boilerFails = 0;
uint32_t framesOk = 0;
bool netUp = false;
uint32_t thermostatGaps = 0;   // times the thermostat went silent for IDLE_AFTER_MS

static uint16_t dataOf(unsigned long frame) { return frame & 0xFFFF; }

// The library times each half bit (500 us) with a busy wait. On the single-core C3 the Wi-Fi task preempts loop() and
// stretches them, and the other side drops the frame (measured: 13-18 % of the requests unanswered with the radio on,
// under 1 % with it off). So each frame (34 ms) is sent above the Wi-Fi task's priority; waiting for the answer is not.
struct TxPriority {
  const UBaseType_t before = uxTaskPriorityGet(nullptr);
  TxPriority()  { vTaskPrioritySet(nullptr, configMAX_PRIORITIES - 1); }
  ~TxPriority() { vTaskPrioritySet(nullptr, before); }
};

static unsigned long otRequest(unsigned long request) {     // as mOT.sendRequest()
  bool sent;
  { TxPriority p; sent = mOT.sendRequestAync(request); }
  if (!sent) return 0;
  while (!mOT.isReady()) { mOT.process(); yield(); }
  return mOT.getLastResponse();
}

static void otRespond(unsigned long response) {             // as sOT.sendResponse()
  TxPriority p;
  sOT.sendResponse(response);
}

static unsigned long withData(unsigned long frame, uint16_t data) {
  unsigned long f = (frame & 0x7FFF0000UL) | data;
  if (OpenTherm::parity(f)) f |= 0x80000000UL;
  return f;
}

static void saveSettings() {
  prefs.putBool("ch", cfg.chEnable);
  prefs.putBool("dhw", cfg.dhwEnable);
  prefs.putFloat("chMax", cfg.chMax);
  prefs.putBool("dhwOv", cfg.dhwOverride);
  prefs.putFloat("dhwSet", cfg.dhwSetpoint);
  prefs.putBool("rc", cfg.roomControl);
  prefs.putFloat("rt", cfg.roomTarget);
  prefs.putBool("fa", cfg.flowAuto);
  prefs.putBool("oe", cfg.outdoorEnabled);
}

// update the values from a valid frame (write request or read response)
static void ingest(uint8_t id, unsigned long frame) {
  const float f = OpenTherm::getFloat(frame);
  switch (id) {
    case 0: {
      const uint8_t lb = dataOf(frame) & 0xFF;   // boiler status: from the response only
      bFault = lb & 0x01;
      bCh    = (lb >> 1) & 1;
      bDhw   = (lb >> 2) & 1;
      bFlame = (lb >> 3) & 1;
      break;
    }
    case 1:  vChSet = f;                          break;
    case 5:  vFaultCode = dataOf(frame) & 0xFF;   break;   // OEM fault code = low byte
    case 16: vRoomSet = f;                        break;
    case 17: vMod = f;                            break;
    case 18: vPress = f;                          break;
    case 19: vDhwFlow = f;                        break;
    case 24: vRoom = f; lastRoomMs = millis();    break;
    case 25: vFlow = f;                           break;
    case 26: vDhw = f;                            break;
    case 27: vOut = f;                            break;
    case 28: vRet = f;                            break;
    case 33: vExhaust = (int16_t)dataOf(frame);   break;   // signed integer, not f8.8
    case 56: vDhwSetBoiler = f;                   break;
    default: break;
  }
}

// NTC outdoor probe: average of 32 readings, exponential filter on the result
static void readOutdoor() {
  static unsigned long last = 0;
  const unsigned long now = millis();
  if (!cfg.outdoorEnabled) { vOut = NAN; return; }
  if (last != 0 && now - last < OUTDOOR_READ_MS) return;
  last = now;

  uint32_t sum = 0;
  for (int i = 0; i < 32; i++) { sum += analogReadMilliVolts(PIN_NTC); delayMicroseconds(300); }
  const float mv = sum / 32.0f;
  outdoorMv = mv;
  if (mv < 80 || mv > 3050) { vOut = NAN; outdoorOhm = NAN; return; }   // short circuit or probe disconnected

  const float r = NTC_R_FIXED * mv / (NTC_VCC_MV - mv);
  outdoorOhm = r;
  const float tK = 1.0f / (1.0f / (NTC_T0 + 273.15f) + logf(r / NTC_R0) / NTC_B);
  const float t = tK - 273.15f + NTC_OFFSET_C;
  vOut = isnan(vOut) ? t : vOut + 0.2f * (t - vOut);
}

// Room temperature regulator: on/off hysteresis + PI on the flow temperature
static void controlStep() {
  static unsigned long last = 0;
  const unsigned long now = millis();
  if (now - last < CTRL_STEP_MS) return;
  last = now;

  const bool fresh = !isnan(vRoom) && lastRoomMs != 0 && (now - lastRoomMs) < ROOM_STALE_MS;
  const bool active = cfg.roomControl && fresh;
  if (active != ctrlActive) {
    Serial.printf("Room regulation %s\n", active ? "ACTIVE" : (cfg.roomControl ? "suspended: no room temperature" : "off"));
  }
  ctrlActive = active;

  // "Auto flow": the thermostat still decides (when it asks for heat, with its own target),
  // the gateway only computes the most efficient flow temperature instead of the thermostat's.
  const bool flowAuto = !ctrlActive && cfg.flowAuto && fresh && !isnan(vRoomSet) && vRoomSet >= 10 && tCh == 1;
  if (flowAuto != ctrlFlowActive) {
    Serial.printf("Auto flow %s\n", flowAuto ? "RUNNING" : (cfg.flowAuto ? "waiting (thermostat is not asking for heat)" : "off"));
  }
  ctrlFlowActive = flowAuto;
  if (!ctrlActive && !ctrlFlowActive) { ctrlHeat = false; highErrSince = 0; lowErrSince = 0; return; }   // the learned integral is kept

  const float target = ctrlActive ? cfg.roomTarget : vRoomSet;
  const float err = target - vRoom;
  if (ctrlFlowActive) {
    ctrlHeat = true;                        // the thermostat has already decided heat is needed
  } else if (ctrlHeat) {
    if (err <= -CTRL_OFF_ABOVE) ctrlHeat = false;
  } else if (err >= CTRL_ON_BELOW) {
    ctrlHeat = true;
  }

  // "recovery": if the house stays far below target for long, allow a higher flow temperature
  if (err > CTRL_BOOST_ERR) { if (!highErrSince) highErrSince = now; } else { highErrSince = 0; }
  ctrlBoost = highErrSince != 0 && (now - highErrSince) > CTRL_BOOST_AFTER_MS;

  // slow creep of the ceiling when the target is not reached for a long time
  const float dtMin = CTRL_STEP_MS / 60000.0f;
  if (ctrlHeat && err >= CTRL_CREEP_ERR) {
    if (!lowErrSince) lowErrSince = now;
    if (now - lowErrSince > CTRL_CREEP_AFTER_MS) ctrlCreep = fminf(CTRL_CREEP_MAX, ctrlCreep + CTRL_CREEP_RATE * dtMin);
  } else {
    lowErrSince = 0;
    if (!ctrlHeat || err <= -0.1f) ctrlCreep = fmaxf(0.0f, ctrlCreep - CTRL_CREEP_DECAY * dtMin);
  }

  // flow ceiling: "eco" (condensing) or the configured cap when recovering
  // with the outdoor probe the ceiling follows the heating curve, otherwise it is fixed
  const float ecoMax = (cfg.outdoorEnabled && !isnan(vOut))
      ? fmaxf(CTRL_FLOW_MIN, CTRL_CURVE_BASE + CTRL_CURVE_SLOPE * (CTRL_CURVE_REF - vOut))
      : CTRL_ECO_FLOW_MAX;
  float ceil = ctrlBoost ? cfg.chMax : fminf(cfg.chMax, ecoMax + ctrlCreep);
  // far below target: do not wait for the boost. The ceiling follows the real flow temperature plus a margin,
  // so the requested flow is always above the actual one and the burner fires (it climbs step by step)
  if (ctrlHeat && err > CTRL_BOOST_ERR && !isnan(vFlow)) {
    ceil = fmaxf(ceil, fminf(vFlow + CTRL_FIRE_MARGIN, cfg.chMax));
  }
  if (!isnan(vRet) && vRet > CTRL_RETURN_MAX) {
    ceil = fmaxf(CTRL_FLOW_MIN, ceil - 2.0f * (vRet - CTRL_RETURN_MAX));   // return too hot: not condensing
  }
  ctrlCeil = ceil;

  if (ctrlHeat) {
    const float dI = err * CTRL_KI * (CTRL_STEP_MS / 60000.0f);
    float I = clampf(ctrlI + dI, 0, CTRL_I_MAX);
    const float t = CTRL_FLOW_MIN + CTRL_KP * err + I;
    if (t > ceil && err > 0) I = ctrlI;      // at the ceiling: the integral does not grow (anti-windup)
    ctrlI = I;
    ctrlTSet = clampf(CTRL_FLOW_MIN + CTRL_KP * err + ctrlI, CTRL_FLOW_MIN, ceil);
  }

  // the integral is what the regulator has "learned" about the house: saved every 10 minutes if changed
  static unsigned long lastSave = 0;
  static float savedI = -1;
  if (now - lastSave > 600000 && fabsf(ctrlI - savedI) > 0.5f) {
    lastSave = now;
    savedI = ctrlI;
    prefs.putFloat("ctrlI", ctrlI);
  }
  Serial.printf("Regulation: room=%.1f target=%.1f err=%+.1f heating=%s flow=%.0f ceiling=%.0f%s I=%.1f return=%.1f\n",
                vRoom, target, err, ctrlHeat ? "YES" : "no", ctrlHeat ? ctrlTSet : 0.0f, ceil,
                ctrlBoost ? " (recovery)" : "", ctrlI, ctrlCreep, vRet);
}

// called by sOT.process() when a request arrives from the thermostat
static void processRequest(unsigned long request, OpenThermResponseStatus status) {
  diagThermostat(status);
  if (status != OpenThermResponseStatus::SUCCESS) return;   // corrupted frame: the thermostat retries

  const uint8_t  type = (request >> 28) & 0x7;
  const uint8_t  id   = (request >> 16) & 0xFF;
  const uint16_t data = dataOf(request);
  if (id < 128) seenIds[id >> 5] |= 1UL << (id & 31);

  // The boiler has no outdoor probe: if the gateway has one, it answers the thermostat itself (ID 27)
  if (id == 27 && type == T_READ_DATA && cfg.outdoorEnabled && !isnan(vOut)) {
    const int16_t raw = (int16_t)roundf(vOut * 256.0f);   // signed f8.8 (the library would clamp negatives)
    otRespond(OpenTherm::buildResponse(OpenThermMessageType::READ_ACK, (OpenThermMessageID)27, (uint16_t)raw));
    framesOk++;
    lastForwardMs = millis();
    pollPending = POLL_ENABLED;
    return;
  }

  unsigned long fwd = request;
  bool modified = false;

  if (id == 0 && type == T_READ_DATA) {                       // status: enable bits
    tCh  = (data >> 8) & 1;
    tDhw = (data >> 9) & 1;
    uint16_t d = data;
    if (ctrlActive) {                       // SmartThings regulates: the gateway decides
      if (ctrlHeat) d |= (1u << 8); else d &= ~(1u << 8);
    }
    if (!cfg.chEnable)  d &= ~(1u << 8);    // master switch: wins over everything
    if (!cfg.dhwEnable) d &= ~(1u << 9);
    if (d != data) { fwd = withData(request, d); modified = true; }
  } else if (id == 1 && type == T_WRITE_DATA) {               // flow temperature setpoint
    if (ctrlActive) {
      fwd = withData(request, OpenTherm::temperatureToData(ctrlHeat ? ctrlTSet : 0));
      modified = true;
    } else {
      float t = OpenTherm::getFloat(request);
      if (ctrlFlowActive && t > 0) t = fminf(t, ctrlTSet);        // auto flow: downwards only
      if (cfg.chMax < CH_MAX_NO_LIMIT && t > cfg.chMax) t = cfg.chMax;
      if (t != OpenTherm::getFloat(request)) {
        fwd = withData(request, OpenTherm::temperatureToData(t));
        modified = true;
      }
    }
  } else if (id == 56 && type == T_WRITE_DATA) {              // hot water setpoint
    const float t = OpenTherm::getFloat(request);
    // With the app in command (roomControl) the value set from the app stays. Otherwise the thermostat is in command:
    // if it changes its value, it wins and the SmartThings override is dropped.
    if (cfg.dhwOverride && !cfg.roomControl && !isnan(lastThermoDhw) && fabsf(t - lastThermoDhw) > 0.05f) {
      cfg.dhwOverride = false;
      saveSettings();
    }
    lastThermoDhw = t;
    if (cfg.dhwOverride) {
      fwd = withData(request, OpenTherm::temperatureToData(cfg.dhwSetpoint));
      modified = true;
    }
  }

  const unsigned long sentAt = millis();
  unsigned long resp = otRequest(fwd);
  const OpenThermResponseStatus rStatus = mOT.getLastResponseStatus();
  const uint32_t relayMs = millis() - sentAt;
  if (relayMs > diag.maxRelayMs) diag.maxRelayMs = relayMs;
  diagBoiler(diag.relay, id, rStatus, resp, relayMs);
  const uint8_t rawType = (resp >> 28) & 0x7;
  // The library marks the valid "DATA_INVALID" / "UNKNOWN_DATA_ID" responses as INVALID too:
  // they must be relayed to the thermostat as they are (parity OK), otherwise it times out.
  const bool relayable = rStatus == OpenThermResponseStatus::SUCCESS ||
                         (rStatus == OpenThermResponseStatus::INVALID && (rawType == 6 || rawType == 7) &&
                          !OpenTherm::parity(resp));
  if (!relayable) {
    boilerFails++;
    return;   // no response: the thermostat times out as if the boiler were off
  }
  boilerFails = 0;
  framesOk++;
  if (rStatus == OpenThermResponseStatus::INVALID && rawType == 7 && id < 128 && !unsupported[id]) {
    unsupported[id] = true;
    Serial.printf("Boiler: ID %u not supported\n", id);
  }

  // Transparent response: the thermostat must see the data as it sent it
  unsigned long out = resp;
  if (modified) {
    if (id == 0) out = (resp & 0x7FFF00FFUL) | (data & 0xFF00);
    else         out = (resp & 0x7FFF0000UL) | data;
    if (OpenTherm::parity(out & 0x7FFFFFFFUL)) out |= 0x80000000UL; else out &= 0x7FFFFFFFUL;
  }
  otRespond(out);

  const uint8_t rType = (resp >> 28) & 0x7;
  if (rType == T_READ_ACK || rType == T_WRITE_ACK) {
    ingest(id, type == T_WRITE_DATA ? fwd : resp);
  } else if (type == T_WRITE_DATA && (id == 24 || id == 16)) {
    // room temperature and room setpoint: the boiler does not support them but the thermostat sends them,
    // the value is in the request
    ingest(id, request);
  }
  if (LOG_FRAMES) Serial.printf("T%08lX > B%08lX\n", fwd, resp);

  lastForwardMs = millis();
  pollPending = POLL_ENABLED;
}

// ---------------------------------------------------------------------------
// Extra requests to the boiler (one per cycle, in the thermostat's pause)
// ---------------------------------------------------------------------------
// Without a thermostat nobody asks for the status (ID 0): the gateway does.
// The enable bits must be the ones the relay would send, otherwise a few seconds of thermostat silence switch the
// burner off in the middle of a cycle: heating follows the room regulator when it is active, else the last thermostat
// request for THERMOSTAT_HOLD_MS (then off); hot water follows the switch.
static void pollStatusIdle() {
  const bool heat = cfg.chEnable &&
      (ctrlActive ? ctrlHeat : (tCh == 1 && millis() - lastForwardMs < THERMOSTAT_HOLD_MS));
  uint16_t flags = cfg.dhwEnable ? (1u << 9) : 0;
  if (heat) flags |= (1u << 8);
  const unsigned long resp = otRequest(
      OpenTherm::buildRequest(OpenThermMessageType::READ_DATA, (OpenThermMessageID)0, flags));
  diagBoiler(diag.own, 0, mOT.getLastResponseStatus(), resp, 0);
  if (mOT.getLastResponseStatus() == OpenThermResponseStatus::SUCCESS && ((resp >> 28) & 0x7) == T_READ_ACK) {
    ingest(0, resp);
  }
}

static void pollExtra() {
  const unsigned long now = millis();
  bool idleTurn = false;
  if (!pollPending) {
    // no thermostat active (or disconnected): query the boiler alone, one value at a time
    static unsigned long lastIdle = 0;
    if (!(POLL_ENABLED && now - lastForwardMs > IDLE_AFTER_MS && now - lastIdle > IDLE_POLL_MS)) return;
    lastIdle = now;
    idleTurn = true;
    static unsigned long gapFor = 0;            // count each silence of the thermostat once
    if (lastForwardMs != gapFor) { gapFor = lastForwardMs; thermostatGaps++; }
    static bool statusTurn = false;
    statusTurn = !statusTurn;                 // every other turn: status (flame, heating, hot water)
    if (statusTurn) { pollStatusIdle(); return; }
  } else {
    const unsigned long since = now - lastForwardMs;
    if (since < POLL_AFTER_MS) return;
    pollPending = false;
    if (since > POLL_WINDOW_MS) return;   // too late: skip this turn
  }

  static unsigned long lastDhwWrite = 0;
  static uint8_t idx = 0;

  (void)idleTurn;

  // priority: rewrite the forced hot water setpoint
  if (cfg.dhwOverride && (dhwWriteNow || lastDhwWrite == 0 || millis() - lastDhwWrite > DHW_REWRITE_MS)) {
    dhwWriteNow = false;
    lastDhwWrite = millis();
    const unsigned long r = otRequest(OpenTherm::buildRequest(OpenThermMessageType::WRITE_DATA, (OpenThermMessageID)56,
                                                                    OpenTherm::temperatureToData(cfg.dhwSetpoint)));
    diagBoiler(diag.own, 56, mOT.getLastResponseStatus(), r, 0);
    return;
  }
  if (!cfg.dhwOverride) lastDhwWrite = 0;

  // room regulation active: write the flow temperature even if the thermostat does not
  if (ctrlActive && millis() - lastCtrlWrite > CTRL_WRITE_MS) {
    lastCtrlWrite = millis();
    const unsigned long r = otRequest(OpenTherm::buildRequest(OpenThermMessageType::WRITE_DATA, (OpenThermMessageID)1,
                                                                    OpenTherm::temperatureToData(ctrlHeat ? ctrlTSet : 0)));
    diagBoiler(diag.own, 1, mOT.getLastResponseStatus(), r, 0);
    vChSet = ctrlHeat ? ctrlTSet : 0;   // keep the reported flow setpoint in sync with what was sent
    return;
  }

  for (uint8_t n = 0; n < sizeof(POLL_IDS); n++) {
    const uint8_t id = POLL_IDS[idx];
    idx = (idx + 1) % sizeof(POLL_IDS);
    if (unsupported[id]) continue;
    const unsigned long resp = otRequest(
        OpenTherm::buildRequest(OpenThermMessageType::READ_DATA, (OpenThermMessageID)id, 0));
    const OpenThermResponseStatus st = mOT.getLastResponseStatus();
    diagBoiler(diag.own, id, st, resp, 0);
    const uint8_t rType = (resp >> 28) & 0x7;
    if (st == OpenThermResponseStatus::SUCCESS) {
      failCount[id] = 0;
      if (rType == T_READ_ACK) ingest(id, resp);
    } else if (st == OpenThermResponseStatus::INVALID && (rType == 6 || rType == 7)) {
      unsupported[id] = true;                  // the boiler answers "not supported / invalid data"
      Serial.printf("Boiler: ID %u not supported\n", id);
    } else if (st == OpenThermResponseStatus::TIMEOUT && ++failCount[id] >= POLL_TIMEOUTS_MAX) {
      unsupported[id] = true;                  // repeated silence: stop trying (every timeout costs 1 s)
      Serial.printf("Boiler: ID %u gives no answer, excluded\n", id);
    }
    return;   // only one request per cycle
  }
}

// ===========================================================================
// Statistics
//   fine tier : last 24 h, one bucket per minute (RAM only)
//   month tier: last 30 days, one bucket per 30 minutes (RAM, saved to flash every hour and before OTA)
// ===========================================================================
struct Bucket {                        // one minute
  int16_t flow, ret, room, out, req;   // tenths of a degree C at the end of the minute, INT16_MIN = unknown
  uint16_t modSec;                     // sum of (modulation % x seconds) within the minute
  uint8_t flameSec, chSec, dhwSec, condSec, starts;   // seconds (0-60) / count within the minute
};
constexpr int HIST_N = 1440;           // 24 hours
static Bucket hist[HIST_N];
static int histHead = 0;               // current (incomplete) bucket
static int histFilled = 0;             // completed buckets

struct MBucket {                       // 30 minutes
  int16_t flow, ret, room, out, req;   // average, tenths of a degree C, INT16_MIN = unknown
  uint8_t starts, pad;
  uint16_t flameSec, chSec, dhwSec, condSec;           // seconds (0-1800)
  uint32_t modSec;                     // sum of (modulation % x seconds)
};
constexpr int MH_N = 1440;             // 30 days
static MBucket mhist[MH_N];
static int mhNext = 0;                 // next slot to write
static int mhCount = 0;                // completed buckets

struct MAcc {                          // accumulator of the current 30 minutes
  int32_t s[5]; uint8_t n[5];          // flow, ret, room, out, req
  uint32_t modSec;
  uint16_t flame, ch, dhw, cond, starts;
  uint8_t minutes;
};
static MAcc macc;
static uint8_t saveCounter = 0;

static uint32_t totalFlameSec = 0, totalStarts = 0;   // lifetime counters, saved to flash every 30 min
static bool fsOk = false;

struct HistHeader { uint32_t magic; uint16_t version, bucketSize, n, count, next, pad; };
constexpr uint32_t HIST_MAGIC = 0x4F544731;           // "OTG1"

static void saveHistory() {
  if (!fsOk) return;
  File f = LittleFS.open("/hist.tmp", "w");
  if (!f) return;
  HistHeader h = {HIST_MAGIC, 1, (uint16_t)sizeof(MBucket), MH_N, (uint16_t)mhCount, (uint16_t)mhNext, 0};
  f.write((const uint8_t *)&h, sizeof(h));
  f.write((const uint8_t *)mhist, sizeof(mhist));
  f.close();
  LittleFS.remove("/hist.bin");
  LittleFS.rename("/hist.tmp", "/hist.bin");
}

static void loadHistory() {
  if (!fsOk || !LittleFS.exists("/hist.bin")) return;
  File f = LittleFS.open("/hist.bin", "r");
  if (!f) return;
  HistHeader h;
  if (f.read((uint8_t *)&h, sizeof(h)) == sizeof(h) && h.magic == HIST_MAGIC && h.version == 1 &&
      h.bucketSize == sizeof(MBucket) && h.n == MH_N && h.count <= MH_N && h.next < MH_N &&
      f.read((uint8_t *)mhist, sizeof(mhist)) == sizeof(mhist)) {
    mhCount = h.count;
    mhNext = h.next;
    Serial.printf("History restored: %d half-hour buckets\n", mhCount);
  }
  f.close();
}

static void clearBucket(Bucket &b) {
  b.flow = b.ret = b.room = b.out = b.req = INT16_MIN;
  b.modSec = 0;
  b.flameSec = b.chSec = b.dhwSec = b.condSec = b.starts = 0;
}

static int16_t deci(float v) { return isnan(v) ? INT16_MIN : (int16_t)lroundf(v * 10.0f); }
static void addSat(uint8_t &v, uint8_t d) { const uint16_t s = v + d; v = s > 255 ? 255 : (uint8_t)s; }
static int16_t avgDeci(int32_t sum, uint8_t n) { return n ? (int16_t)lroundf((float)sum / n) : INT16_MIN; }

static void statsInit() {
  for (int i = 0; i < HIST_N; i++) clearBucket(hist[i]);
  memset(mhist, 0, sizeof(mhist));
  memset(&macc, 0, sizeof(macc));
  totalFlameSec = prefs.getUInt("tFlame", 0);
  totalStarts   = prefs.getUInt("tStarts", 0);
  fsOk = LittleFS.begin(true);   // formats the file system on the very first boot
  if (!fsOk) Serial.println("LittleFS not available: the 30-day history will not survive restarts");
  loadHistory();
}

// folds a completed minute into the 30-minute accumulator; closes a half-hour bucket every 30 minutes
static void foldMinute(const Bucket &b) {
  const int16_t v[5] = {b.flow, b.ret, b.room, b.out, b.req};
  for (int i = 0; i < 5; i++) if (v[i] != INT16_MIN) { macc.s[i] += v[i]; macc.n[i]++; }
  macc.modSec += b.modSec;
  macc.flame += b.flameSec; macc.ch += b.chSec; macc.dhw += b.dhwSec; macc.cond += b.condSec; macc.starts += b.starts;
  if (++macc.minutes >= 30) {
    MBucket &m = mhist[mhNext];
    m.flow = avgDeci(macc.s[0], macc.n[0]);
    m.ret  = avgDeci(macc.s[1], macc.n[1]);
    m.room = avgDeci(macc.s[2], macc.n[2]);
    m.out  = avgDeci(macc.s[3], macc.n[3]);
    m.req  = avgDeci(macc.s[4], macc.n[4]);
    m.starts = macc.starts > 255 ? 255 : (uint8_t)macc.starts;
    m.pad = 0;
    m.flameSec = macc.flame; m.chSec = macc.ch; m.dhwSec = macc.dhw; m.condSec = macc.cond;
    m.modSec = macc.modSec;
    mhNext = (mhNext + 1) % MH_N;
    if (mhCount < MH_N) mhCount++;
    memset(&macc, 0, sizeof(macc));
    if (++saveCounter >= 2) { saveCounter = 0; saveHistory(); }   // every hour
  }
}

// called from loop(): accumulates seconds once per second and closes a bucket every minute
static void statsTick() {
  static unsigned long lastSec = 0, lastMin = 0, lastSave = 0;
  static bool prevFlameKnown = false, prevFlame = false;
  static uint32_t savedFlame = 0, savedStarts = 0;
  const unsigned long now = millis();
  if (lastSec == 0) { lastSec = lastMin = lastSave = now; return; }
  const unsigned long elapsed = now - lastSec;
  if (elapsed < 1000) return;
  lastSec = now;
  const uint8_t dt = elapsed > 5000 ? 5 : (uint8_t)(elapsed / 1000);

  Bucket &c = hist[histHead];
  if (!isnan(vMod)) {
    const uint32_t m = (uint32_t)c.modSec + (uint32_t)lroundf(clampf(vMod, 0, 100) * dt);
    c.modSec = m > 65535 ? 65535 : (uint16_t)m;
  }
  if (bFlame == 1) {
    addSat(c.flameSec, dt);
    totalFlameSec += dt;
    if (!isnan(vRet) && vRet < CTRL_RETURN_MAX) addSat(c.condSec, dt);   // return below the dew point: condensing
  }
  if (bCh == 1)  addSat(c.chSec, dt);
  if (bDhw == 1) addSat(c.dhwSec, dt);
  if (bFlame >= 0) {
    const bool on = bFlame == 1;
    if (prevFlameKnown && on && !prevFlame) { addSat(c.starts, 1); totalStarts++; }
    prevFlame = on;
    prevFlameKnown = true;
  }

  if (now - lastMin >= 60000) {
    lastMin = now;
    c.flow = deci(vFlow);
    c.ret  = deci(vRet);
    c.room = deci(vRoom);
    c.out  = deci(vOut);
    c.req  = deci(vChSet);
    foldMinute(c);
    histHead = (histHead + 1) % HIST_N;
    if (histFilled < HIST_N - 1) histFilled++;
    clearBucket(hist[histHead]);
  }
  if (now - lastSave >= 1800000UL && (totalFlameSec != savedFlame || totalStarts != savedStarts)) {
    lastSave = now;
    savedFlame = totalFlameSec;
    savedStarts = totalStarts;
    prefs.putUInt("tFlame", totalFlameSec);
    prefs.putUInt("tStarts", totalStarts);
  }
}

// ===========================================================================
// HTTP API
// ===========================================================================
WebServer server(HTTP_PORT);

static void putF(JsonObject o, const char *key, float v, int decimals = 1) {
  if (isnan(v)) { o[key] = nullptr; return; }
  const float p = powf(10.0f, decimals);
  o[key] = roundf(v * p) / p;
}

static void putB(JsonObject o, const char *key, int8_t v) {
  if (v < 0) o[key] = nullptr; else o[key] = (v != 0);
}

// "effective" hot water setpoint: forced, otherwise the one read from the boiler or written by the thermostat
static float effectiveDhwSetpoint() {
  if (cfg.dhwOverride) return cfg.dhwSetpoint;
  if (!isnan(vDhwSetBoiler)) return vDhwSetBoiler;
  if (!isnan(lastThermoDhw)) return lastThermoDhw;
  return cfg.dhwSetpoint;   // still unknown: starting value, so the SmartThings slider is usable
}

static void sendState(int code = 200) {
  JsonDocument doc;
  doc["uptime"] = millis() / 1000;
  doc["frames"] = framesOk;
  doc["boilerFails"] = boilerFails;
  doc["thermostatGaps"] = thermostatGaps;

  JsonObject s = doc["settings"].to<JsonObject>();
  s["chEnable"] = cfg.chEnable;
  s["dhwEnable"] = cfg.dhwEnable;
  s["chMax"] = cfg.chMax;
  s["chMaxLimited"] = cfg.chMax < CH_MAX_NO_LIMIT;
  s["dhwOverride"] = cfg.dhwOverride;
  putF(s, "dhwSetpoint", effectiveDhwSetpoint());
  s["roomControl"] = cfg.roomControl;
  s["flowAuto"] = cfg.flowAuto;
  s["outdoorEnabled"] = cfg.outdoorEnabled;
  putF(s, "roomTarget", cfg.roomTarget);

  JsonObject c = doc["control"].to<JsonObject>();
  c["active"] = ctrlActive;                        // false = mode on but no room temperature
  c["flowAutoActive"] = ctrlFlowActive;            // the flow temperature is computed by the gateway (the thermostat asks for heat)
  c["heating"] = ctrlActive && ctrlHeat;
  putF(c, "flowSetpoint", (ctrlActive || ctrlFlowActive) && ctrlHeat ? ctrlTSet : NAN);
  c["roomTempAgeSeconds"] = lastRoomMs ? (int)((millis() - lastRoomMs) / 1000) : -1;
  putF(c, "integral", ctrlI);
  putF(c, "ceiling", ctrlCeil, 0);
  c["boost"] = ctrlBoost;
  putF(c, "creep", ctrlCreep, 1);
  doc["wifiRssi"] = WiFi.RSSI();
  doc["heapFree"] = ESP.getFreeHeap();
  doc["heapMin"] = ESP.getMinFreeHeap();

  JsonObject b = doc["boiler"].to<JsonObject>();
  putF(b, "flow", vFlow);
  putF(b, "return", vRet);
  putF(b, "dhw", vDhw);
  putF(b, "outside", vOut);
  putF(b, "room", vRoom);
  putF(b, "exhaust", vExhaust, 0);
  putF(b, "modulation", vMod, 0);
  putF(b, "pressure", vPress, 2);
  putF(b, "dhwFlow", vDhwFlow);
  putF(b, "chSetpointSent", vChSet);
  putB(b, "flame", bFlame);
  putB(b, "chActive", bCh);
  putB(b, "dhwActive", bDhw);
  putB(b, "fault", bFault);
  putF(b, "faultCode", vFaultCode, 0);

  JsonObject o = doc["outdoorSensor"].to<JsonObject>();   // outdoor probe diagnostics/calibration
  o["enabled"] = cfg.outdoorEnabled;
  putF(o, "millivolt", outdoorMv, 0);
  putF(o, "ohm", outdoorOhm, 0);

  JsonObject t = doc["thermostat"].to<JsonObject>();
  putB(t, "chRequest", tCh);
  putB(t, "dhwRequest", tDhw);
  putF(t, "roomSetpoint", vRoomSet);

  String out;
  serializeJson(doc, out);
  server.send(code, "application/json", out);
}

static void sendError(int code, const char *msg) {
  String out = String("{\"error\":\"") + msg + "\"}";
  server.send(code, "application/json", out);
}

static void handleSettings() {
  if (strlen(API_TOKEN) > 0 && server.header("X-Token") != API_TOKEN) {
    sendError(401, "invalid token");
    return;
  }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain"))) {
    sendError(400, "invalid JSON");
    return;
  }
  bool changed = false;
  if (doc["chEnable"].is<bool>()) {
    cfg.chEnable = doc["chEnable"].as<bool>();
    Serial.printf("Heating %s\n", cfg.chEnable ? "allowed" : "OFF");
    changed = true;
  }
  if (doc["dhwEnable"].is<bool>()) {
    cfg.dhwEnable = doc["dhwEnable"].as<bool>();
    Serial.printf("Hot water %s\n", cfg.dhwEnable ? "allowed" : "OFF");
    changed = true;
  }
  if (doc["chMax"].is<float>()) {
    cfg.chMax = clampf(doc["chMax"].as<float>(), CH_MAX_MIN, CH_MAX_NO_LIMIT);
    Serial.printf("Flow cap: %.0f C%s\n", cfg.chMax, cfg.chMax >= CH_MAX_NO_LIMIT ? " (no cap)" : "");
    changed = true;
  }
  if (doc["roomTarget"].is<float>()) {
    cfg.roomTarget = clampf(doc["roomTarget"].as<float>(), ROOM_TARGET_MIN, ROOM_TARGET_MAX);
    Serial.printf("Room target: %.1f C\n", cfg.roomTarget);
    changed = true;
  }
  if (doc["outdoorEnabled"].is<bool>()) {
    cfg.outdoorEnabled = doc["outdoorEnabled"].as<bool>();
    Serial.printf("Outdoor probe: %s\n", cfg.outdoorEnabled ? "enabled" : "disabled");
    changed = true;
  }
  if (doc["flowAuto"].is<bool>()) {
    cfg.flowAuto = doc["flowAuto"].as<bool>();
    if (!cfg.flowAuto) ctrlFlowActive = false;
    Serial.printf("Auto flow (eco): %s\n", cfg.flowAuto ? "on" : "off");
    changed = true;
  }
  if (doc["roomControl"].is<bool>()) {
    cfg.roomControl = doc["roomControl"].as<bool>();
    if (!cfg.roomControl) { ctrlActive = false; ctrlHeat = false; }
    Serial.printf("Room regulation from SmartThings: %s\n", cfg.roomControl ? "requested" : "off (follows the thermostat)");
    changed = true;
  }
  if (doc["dhwSetpoint"].is<float>()) {
    cfg.dhwSetpoint = clampf(doc["dhwSetpoint"].as<float>(), DHW_SET_MIN, DHW_SET_MAX);
    cfg.dhwOverride = true;
    dhwWriteNow = true;
    Serial.printf("Hot water setpoint forced: %.0f C\n", cfg.dhwSetpoint);
    changed = true;
  }
  if (changed) saveSettings();
  sendState();
}

// Heavy requests (stats, history) are limited to one every 2 seconds: with a single core,
// a flood of Wi-Fi traffic disturbs the OpenTherm bit timing and the thermostat loses messages.
static bool heavyAllowed() {
  static unsigned long last = 0;
  const unsigned long now = millis();
  if (last != 0 && now - last < 2000) {
    server.send(429, "application/json", "{\"error\":\"too many requests, retry in 2 seconds\"}");
    return false;
  }
  last = now;
  return true;
}

struct Summary {
  uint32_t flame = 0, ch = 0, dhw = 0, cond = 0, starts = 0;
  uint64_t modSec = 0;
  double rSum = 0, oSum = 0;
  int rN = 0, oN = 0;
  float rMin = 1e9f, rMax = -1e9f, oMin = 1e9f, oMax = -1e9f, fMax = -1e9f;
  void temps(int16_t flow, int16_t room, int16_t out) {
    if (room != INT16_MIN) { const float v = room / 10.0f; rSum += v; rN++; if (v < rMin) rMin = v; if (v > rMax) rMax = v; }
    if (out != INT16_MIN)  { const float v = out / 10.0f;  oSum += v; oN++; if (v < oMin) oMin = v; if (v > oMax) oMax = v; }
    if (flow != INT16_MIN && flow / 10.0f > fMax) fMax = flow / 10.0f;
  }
};

// GET /api/stats[?range=30d]: summary of the last 24 hours (default) or of the last 30 days
static void handleStats() {
  if (!heavyAllowed()) return;
  const bool month = server.arg("range") == "30d";
  Summary S;
  int windowMinutes;
  if (!month) {
    const int n = histFilled + 1;                     // completed buckets + the current one
    windowMinutes = n;
    for (int i = 0; i < n; i++) {
      const Bucket &b = hist[(histHead - i + HIST_N) % HIST_N];
      S.flame += b.flameSec; S.ch += b.chSec; S.dhw += b.dhwSec; S.cond += b.condSec; S.starts += b.starts;
      S.modSec += b.modSec;
      S.temps(b.flow, b.room, b.out);
    }
  } else {
    windowMinutes = mhCount * 30 + macc.minutes;
    for (int i = 0; i < mhCount; i++) {
      const MBucket &b = mhist[(mhNext - 1 - i + MH_N) % MH_N];
      S.flame += b.flameSec; S.ch += b.chSec; S.dhw += b.dhwSec; S.cond += b.condSec; S.starts += b.starts;
      S.modSec += b.modSec;
      S.temps(b.flow, b.room, b.out);
    }
    S.flame += macc.flame; S.ch += macc.ch; S.dhw += macc.dhw; S.cond += macc.cond; S.starts += macc.starts;
    S.modSec += macc.modSec;
  }
  JsonDocument doc;
  doc["range"] = month ? "30d" : "24h";
  doc["windowMinutes"] = windowMinutes;
  doc["flameMinutes"] = roundf(S.flame / 6.0f) / 10.0f;
  doc["heatingMinutes"] = roundf(S.ch / 6.0f) / 10.0f;
  doc["hotWaterMinutes"] = roundf(S.dhw / 6.0f) / 10.0f;
  doc["burnerStarts"] = S.starts;
  if (S.flame) doc["avgModulation"] = roundf((float)((double)S.modSec / S.flame)); else doc["avgModulation"] = nullptr;
  if (S.flame) doc["condensingPercent"] = roundf(100.0f * S.cond / S.flame); else doc["condensingPercent"] = nullptr;
  JsonObject r = doc["room"].to<JsonObject>();
  if (S.rN) { r["min"] = S.rMin; r["avg"] = roundf((float)(S.rSum / S.rN) * 10) / 10; r["max"] = S.rMax; }
  JsonObject o = doc["outdoor"].to<JsonObject>();
  if (S.oN) { o["min"] = S.oMin; o["avg"] = roundf((float)(S.oSum / S.oN) * 10) / 10; o["max"] = S.oMax; }
  if (S.fMax > -1e8f) doc["flowMax"] = S.fMax; else doc["flowMax"] = nullptr;
  doc["totalFlameHours"] = roundf(totalFlameSec / 360.0f) / 10.0f;
  doc["totalBurnerStarts"] = totalStarts;
  doc["uptimeSeconds"] = millis() / 1000;
  doc["heapFree"] = ESP.getFreeHeap();
  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}

// One channel of GET /api/history. Points aggregate `step` buckets (average for temperatures and
// modulation, sum for seconds and starts). `month` selects the 30-minute tier.
static void appendChannel(String &s, const char *name, bool month, int n, int step, int points, int field) {
  s += '"'; s += name; s += "\":[";
  for (int pt = 0; pt < points; pt++) {
    const int k0 = pt * step, k1 = (k0 + step < n) ? k0 + step : n;
    double acc = 0, secs = 0;
    int cnt = 0;
    for (int k = k0; k < k1; k++) {
      int16_t v[5]; uint32_t modSec, flame, ch, dhw, starts;
      if (!month) {
        const Bucket &b = hist[(histHead - n + k + HIST_N * 2) % HIST_N];
        v[0] = b.flow; v[1] = b.ret; v[2] = b.room; v[3] = b.out; v[4] = b.req;
        modSec = b.modSec; flame = b.flameSec; ch = b.chSec; dhw = b.dhwSec; starts = b.starts; secs += 60;
      } else {
        const MBucket &b = mhist[(mhNext - n + k + MH_N * 2) % MH_N];
        v[0] = b.flow; v[1] = b.ret; v[2] = b.room; v[3] = b.out; v[4] = b.req;
        modSec = b.modSec; flame = b.flameSec; ch = b.chSec; dhw = b.dhwSec; starts = b.starts; secs += 1800;
      }
      if (field <= 4) { if (v[field] != INT16_MIN) { acc += v[field]; cnt++; } }
      else if (field == 5) { acc += modSec; cnt = 1; }
      else if (field == 6) { acc += flame; cnt = 1; }
      else if (field == 7) { acc += ch; cnt = 1; }
      else if (field == 8) { acc += dhw; cnt = 1; }
      else { acc += starts; cnt = 1; }
    }
    if (pt) s += ',';
    if (!cnt) s += "null";
    else if (field <= 4) s += String((float)(acc / cnt) / 10.0f, 1);
    else if (field == 5) s += String((int)lroundf((float)(acc / secs)));      // average modulation %
    else s += String((int)lroundf((float)acc));
  }
  s += ']';
}

// GET /api/history[?range=30d][&step=N]: 24 h history in points of N minutes (N >= 5, default 5), or
// 30 days in points of N half-hours (N from 1 to 48, default 6 = 3 hours). One buffer, one write: many
// small writes stall on TCP delayed ACKs and block the OpenTherm relay.
static void handleHistory() {
  if (!heavyAllowed()) return;
  const bool month = server.arg("range") == "30d";
  int step = server.hasArg("step") ? server.arg("step").toInt() : (month ? 6 : 5);
  if (!month) { if (step < 5) step = 5; if (step > 60) step = 60; }
  else        { if (step < 1) step = 1; if (step > 48) step = 48; }
  const int n = month ? mhCount : histFilled;            // completed buckets only
  const int points = (n + step - 1) / step;
  String s;
  s.reserve(points * 60 + 240);
  s += "{\"range\":\""; s += month ? "30d" : "24h"; s += "\",\"stepMinutes\":"; s += step * (month ? 30 : 1);
  s += ",\"points\":"; s += points; s += ',';
  const char *names[] = {"flow", "ret", "room", "out", "req", "mod", "flame", "ch", "dhw", "starts"};
  for (int i = 0; i < 10; i++) {
    appendChannel(s, names[i], month, n, step, points, i);
    s += (i < 9) ? ',' : '}';
  }
  server.send(200, "application/json", s);
}

static void handleIds() {
  JsonDocument doc;
  JsonArray seen = doc["requestedByThermostat"].to<JsonArray>();
  for (int i = 0; i < 128; i++)
    if (seenIds[i >> 5] & (1UL << (i & 31))) seen.add(i);
  JsonArray unsup = doc["unsupportedByBoiler"].to<JsonArray>();
  for (int i = 0; i < 128; i++)
    if (unsupported[i]) unsup.add(i);
  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}

// Diagnostics: sends ONE read request to the boiler (ID 1-127, not the status) and shows the raw response.
// Wi-Fi on / off / on test (POST /api/diag/quiet): does the radio disturb the OpenTherm transmission?
// Three phases of QUIET_PHASE_MS; in the second one the radio is off. The relay keeps working throughout.
constexpr uint32_t QUIET_PHASE_MS = 300000;
static uint8_t  quietPhase = 0;          // 0 idle, 1 before (on), 2 off, 3 after (on)
static uint8_t  quietMarks = 0;          // snapshots taken so far (0..4)
static uint32_t quietSince = 0;
static DiagSide quietBoiler[4], quietThermostat[4];

static void quietSnapshot(uint8_t i) {
  quietBoiler[i].ok      = diag.relay.ok + diag.own.ok;
  quietBoiler[i].timeout = diag.relay.timeout + diag.own.timeout;
  quietBoiler[i].corrupt = diag.relay.corrupt + diag.own.corrupt;
  quietThermostat[i] = diag.thermostat;
  quietMarks = i + 1;
}

static void quietTestStep() {
  if (!quietPhase || millis() - quietSince < QUIET_PHASE_MS) return;
  quietSnapshot(quietPhase);
  quietSince = millis();
  if (quietPhase == 1) {
    server.close();
    ArduinoOTA.end();
    MDNS.end();
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    netUp = false;
  } else if (quietPhase == 2) {
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.setHostname(HOSTNAME);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    server.begin();
  }
  quietPhase = quietPhase == 3 ? 0 : quietPhase + 1;
}

static void handleQuiet() {
  if (strlen(API_TOKEN) > 0 && server.header("X-Token") != API_TOKEN) { sendError(401, "invalid token"); return; }
  if (quietPhase) { sendError(409, "test already running"); return; }
  quietSnapshot(0);
  quietPhase = 1;
  quietSince = millis();
  server.send(200, "application/json", "{\"started\":true}");
}

static void handleDiag() {
  JsonDocument doc;
  diagJson(doc);
  JsonObject q = doc["quietTest"].to<JsonObject>();
  q["phase"] = quietPhase;
  static const char *const phases[] = { "wifiOnBefore", "wifiOff", "wifiOnAfter" };
  for (uint8_t i = 1; i < quietMarks; i++) {
    JsonObject p = q[phases[i - 1]].to<JsonObject>();
    p["boilerOk"]          = quietBoiler[i].ok - quietBoiler[i - 1].ok;
    p["boilerFailed"]      = quietBoiler[i].timeout + quietBoiler[i].corrupt
                           - quietBoiler[i - 1].timeout - quietBoiler[i - 1].corrupt;
    p["thermostatOk"]      = quietThermostat[i].ok - quietThermostat[i - 1].ok;
    p["thermostatFailed"]  = quietThermostat[i].timeout + quietThermostat[i].corrupt
                           - quietThermostat[i - 1].timeout - quietThermostat[i - 1].corrupt;
  }
  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}
static void handleProbe() {
  const int id = server.hasArg("id") ? server.arg("id").toInt() : 25;
  if (id < 1 || id > 127) { sendError(400, "invalid id (1-127)"); return; }

  const unsigned long resp = otRequest(
      OpenTherm::buildRequest(OpenThermMessageType::READ_DATA, (OpenThermMessageID)id, 0));
  const OpenThermResponseStatus st = mOT.getLastResponseStatus();

  JsonDocument doc;
  doc["id"] = id;
  doc["status"] = st == OpenThermResponseStatus::SUCCESS ? "SUCCESS"
                : st == OpenThermResponseStatus::TIMEOUT ? "TIMEOUT"
                : st == OpenThermResponseStatus::INVALID ? "INVALID" : "NONE";
  if (st == OpenThermResponseStatus::SUCCESS || st == OpenThermResponseStatus::INVALID) {
    char hex[9];
    snprintf(hex, sizeof(hex), "%08lX", resp);
    doc["frame"] = hex;
    doc["type"] = (resp >> 28) & 0x7;      // 4 = READ_ACK, 6 = DATA_INVALID, 7 = UNKNOWN_DATA_ID
    doc["data"] = dataOf(resp);
    putF(doc.as<JsonObject>(), "asFloat", OpenTherm::getFloat(resp), 2);
  }
  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}

// ===========================================================================
// Network
// ===========================================================================
bool otaBusy = false;

static void handleNetwork() {
  static unsigned long lastTry = 0;
  const bool connected = WiFi.status() == WL_CONNECTED;

  if (!connected) {
    if (netUp) { netUp = false; Serial.println("Wi-Fi lost"); }
    if (millis() - lastTry > 15000) {
      lastTry = millis();
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    }
    return;
  }
  if (!netUp) {
    netUp = true;
    Serial.printf("Wi-Fi connected: %s\n", WiFi.localIP().toString().c_str());
    MDNS.begin(HOSTNAME);
    ArduinoOTA.setHostname(HOSTNAME);
    // during the update the gateway stops relaying (the thermostat times out for a few
    // seconds): without the relaying stalls the firmware is received much faster
    ArduinoOTA.onStart([]() { otaBusy = true; Serial.println("OTA update..."); saveHistory(); });
    ArduinoOTA.onEnd([]() { otaBusy = false; });
    ArduinoOTA.onError([](ota_error_t) { otaBusy = false; });
    if (strlen(OTA_PASSWORD) > 0) ArduinoOTA.setPassword(OTA_PASSWORD);
    ArduinoOTA.begin();
  }
  ArduinoOTA.handle();
}

// ===========================================================================
static void statusLine() {
  static unsigned long last = 0;
  if (millis() - last < 30000) return;
  last = millis();
  Serial.printf("[%lus] frames ok=%lu, consecutive boiler errors=%u, heap=%u | flow=%.1f return=%.1f dhw=%.1f mod=%.0f%% press=%.2f | flame=%d ch=%d dhw=%d fault=%d\n",
                millis() / 1000, framesOk, boilerFails, ESP.getFreeHeap(),
                vFlow, vRet, vDhw, vMod, vPress, bFlame, bCh, bDhw, bFault);
  Serial.print("IDs requested by the thermostat:");
  for (int i = 0; i < 128; i++)
    if (seenIds[i >> 5] & (1UL << (i & 31))) Serial.printf(" %d", i);
  Serial.println();
}

void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.println("\nOpenTherm gateway");

  prefs.begin("otgw", false);
  cfg.chEnable    = prefs.getBool("ch", true);
  cfg.dhwEnable   = prefs.getBool("dhw", true);
  cfg.chMax       = prefs.getFloat("chMax", CH_MAX_NO_LIMIT);
  cfg.dhwOverride = prefs.getBool("dhwOv", false);
  cfg.dhwSetpoint = prefs.getFloat("dhwSet", 50);
  cfg.roomControl = prefs.getBool("rc", false);
  cfg.roomTarget  = prefs.getFloat("rt", 20);
  cfg.flowAuto    = prefs.getBool("fa", false);
  cfg.outdoorEnabled = prefs.getBool("oe", false);
  statsInit();
  analogSetAttenuation(ADC_11db);   // outdoor probe input up to ~3.1 V
  ctrlI           = prefs.getFloat("ctrlI", 0);

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);   // always-powered gateway: Wi-Fi power saving slows the responses
  WiFi.setHostname(HOSTNAME);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  const char *headers[] = {"X-Token"};
  server.collectHeaders(headers, 1);
  server.on("/api/state", HTTP_GET, []() { sendState(); });
  server.on("/api/settings", HTTP_POST, handleSettings);
  server.on("/api/ids", HTTP_GET, handleIds);
  server.on("/api/diag", HTTP_GET, handleDiag);
  server.on("/api/diag/quiet", HTTP_POST, handleQuiet);
  server.on("/api/probe", HTTP_GET, handleProbe);
  server.on("/", HTTP_GET, []() { server.send_P(200, "text/html", STATS_PAGE); });
  server.on("/api/stats", HTTP_GET, handleStats);
  server.on("/api/history", HTTP_GET, handleHistory);
  server.onNotFound([]() { sendError(404, "not found"); });
  server.begin();

  mOT.begin(mIsr);
  sOT.begin(sIsr, processRequest);
  Serial.println("OpenTherm gateway running");
}

void loop() {
  if (otaBusy) { ArduinoOTA.handle(); return; }   // update in progress: receive only
  sOT.process();
#define TIMED(part, call) { const unsigned long t = millis(); call; diagStall(part, millis() - t); }
  TIMED(1, readOutdoor());
  TIMED(2, statsTick());
  TIMED(3, controlStep());
  TIMED(4, pollExtra());
  quietTestStep();
  if (quietPhase != 2) {                 // radio off during the middle phase of the Wi-Fi test
    TIMED(5, server.handleClient());
    TIMED(6, handleNetwork());
  }
  statusLine();
  delay(1);
}

#include "watchdog.h"
#include "monotonic_time.h"
#include "ecu_startup_retry.h"
#include "ble_auto_session.h"
#include "engine_voltage_classification.h"
#include "dtc_monitor.h"
#include <map>
#include <cstring>
#include <LittleFS.h>
#include "poller.h"
#include <WiFi.h>
#include <vector>
#include <utility>
#include "config.h"
#include "elm_ble.h"
#include "log.h"
#include "mqtt_ha.h"
#include "obd_parse.h"
#include "i18n.h"

namespace Poller {

static std::mutex mtx;
std::mutex& mutex() { return mtx; }

struct PidState {
  double value = NAN;
  Mono::Stamp lastOk;      // last valid value
  Mono::Stamp lastPoll;    // last attempted read
  String err, raw;
};
static std::vector<PidState> states;

static String currentHeader;
static Mono::SharedDeadline nextConnectTry;
static EcuStartupRetry startupRetry;  // Arduino loop task only
static BleAutoSession bleAuto;
static bool autoExecuting = false;
static bool autoFirstVoltagePublished = false;
static EngineVoltage::PrestartCandidate autoPrestart;
static bool autoDtcAttempted = false;
static bool autoRunningConfirmed = false; // fresh positive RPM in this attempt only
static const char* autoWaitingReason = "waiting_rpm";
static const char* autoStopReason = nullptr;
static String autoStatus = "ready";  // protected by mtx
static float readVoltage();
static void invalidateAuto();
static bool elmReady = false;         // Init-Sequenz ausgeführt
static float lastVoltage = NAN;
static bool carAsleep = false;          // 12V unter sleepVoltage → Auto schläft, kein CAN-Verkehr
static Mono::Stamp lastSleepPoll;
static bool forcePoll = false;          // "Jetzt abfragen" übergeht den Schlafmodus einmal
static ObdParse::ErrKind lastQueryKind = ObdParse::ERR_NONE;   // Fehlerart der letzten query()
static String lastError;
static Mono::Stamp lastConnectOk;  // protected by mtx
static bool needWarmup = false;          // nach Verbinden/Init: einmal 3E00 vor der ersten langen Abfrage
static bool unreachLogged = false;       // „Dongle schläft mit dem Auto“ nur einmal loggen
static uint32_t pollCycles = 0;
static String elmVersion, cacheName, cacheKind, cacheUuids;
static bool cacheBle = false, cacheMqtt = false;   // für den Web-Task (keine BLE-Aufrufe dort)
static int cacheRssi = 0;

// Flags aus dem Web-Task
static volatile bool flagProfileReload = false;
static volatile bool flagPollNow = false;
// M2a: at most one explicit MQTT request for the currently configured adapter.
static String pendingMqttRequestId;
static String pendingMqttAdapterId;
static ObdAdapterConfig pendingMqttAdapter;
static String activeMqttProfileId;
static bool mqttVoltageUnavailable = false; // fresh ATRV must succeed before MQTT forced PID reads
static String pendingConfig;          // unter mtx

// Job
struct Job {
  JobType type;
  String header, cmd, formula;
  float cap = 0, cons = 0;
  String state = "idle";
  String resultJson;
  String progress;
};
static Job job;
static Mono::Stamp lastJobMs;      // nach Test/Terminal Verbindung noch 60 s halten

// ---------------------------------------------------------------

static void setError(const String& e) {
  logf(T("Fehler: %s", "Error: %s"), e.c_str());
  {
    std::lock_guard<std::mutex> lk(mtx);
    lastError = e;
  }
  MqttHa::publishText("last_error", e);
}

static void resetStates() {
  std::lock_guard<std::mutex> lk(mtx);
  states.assign(profile.pids.size(), PidState());
}

static void reloadProfile() {
  invalidateAuto();
  startupRetry.cancel();  // do not carry a vehicle-specific startup window across profiles
  Profile old = profile;
  bool ok;
  {
    std::lock_guard<std::mutex> lk(mtx);
    ok = loadProfile(cfg.profile);
    if (!ok) profile = old;
  }
  if (!ok) setError(String(T("Profil '", "Profile '")) + cfg.profile + T("' konnte nicht geladen werden", "' could not be loaded"));
  else logf(T("Profil '%s' geladen (%u PIDs)", "Profile '%s' loaded (%u PIDs)"), cfg.profile.c_str(), (unsigned)profile.pids.size());
  resetStates();
  elmReady = false;           // Init-Befehle könnten sich geändert haben
  MqttHa::requestDiscovery();
}

static bool elmCmd(const String& c, String& resp, uint32_t timeout = 0) {
  uint32_t limit = timeout ? timeout : cfg.cmdTimeoutMs;
  if (autoExecuting) {
    const auto left = bleAuto.remaining(Mono::now());
    if (left <= 500) { autoStopReason = "timeout"; return false; }
    if (left - 500 < limit) limit = static_cast<uint32_t>(left - 500);
  }
  bool ok = ElmBle::command(c, resp, limit);
  resp.trim();
  return ok;
}

// ---------- Diagnose ----------
static Mono::SharedDeadline debugUntil;
static bool debugOn() { return Mono::remaining(Mono::now(), debugUntil.get()) > 0; }
void setDebug(uint32_t minutes) {
  debugUntil.set(minutes ? Mono::now() + Mono::minutes(minutes) : 0);
  if (minutes) logf(T("Diagnose-Log an (%lu min)", "Diagnostic log on (%lu min)"), (unsigned long)minutes);
  else logf("%s", T("Diagnose-Log aus", "Diagnostic log off"));
}
static String oneLine(const String& s, size_t maxLen = 300) {
  String r = s;
  r.replace("\r", "|");
  r.replace("\n", "");
  while (r.endsWith("|")) r.remove(r.length() - 1);
  if (r.length() > maxLen) r = r.substring(0, maxLen) + "…";
  return r;
}
static bool rejected(const String& r) { return r.indexOf('?') >= 0 || r.indexOf("ERROR") >= 0; }

static void publishEngineVoltage(const char* topic, float voltage, const char* quality,
                                 double rpm = NAN, uint64_t ageMs = 0) {
  if (isnan(voltage)) return;
  JsonDocument d;
  d["voltage"] = serialized(String(voltage, 1));
  d["classification"] = quality;
  if (!isnan(rpm)) d["rpm"] = rpm;
  d["voltage_age_ms"] = ageMs;
  d["sample_uptime_ms"] = Mono::now();
  if (timeValid()) d["sample_epoch"] = (uint32_t)time(nullptr);
  d["profile_id"] = cfg.profile;
  String payload; serializeJson(d, payload);
  MqttHa::publishText(topic, payload);
}
static bool isStandardCommand(const String& command, const char* expected) {
  String c = command; c.replace(" ", ""); c.toUpperCase();
  return c == expected;
}
static bool isRpmCommand(const String& command) {
  return isStandardCommand(command, "010C");
}

// Publish only a retrospective inference, preserving the original ATRV
// sample time. No RPM=0 is fabricated, and no new CAN command is sent.
static void publishPrestartVoltage(uint64_t evidenceMs, uint32_t evidenceEpoch, uint16_t runtime) {
  JsonDocument d;
  d["voltage"] = serialized(String(autoPrestart.voltage, 1));
  d["classification"] = "prestart_runtime_inferred";
  d["sample_uptime_ms"] = autoPrestart.sampleMs;
  if (autoPrestart.sampleEpoch) d["sample_epoch"] = autoPrestart.sampleEpoch;
  d["voltage_age_ms"] = evidenceMs - autoPrestart.sampleMs;
  d["evidence_uptime_ms"] = evidenceMs;
  if (evidenceEpoch) d["evidence_epoch"] = evidenceEpoch;
  d["engine_runtime_s"] = runtime;
  d["profile_id"] = cfg.profile;
  String payload; serializeJson(d, payload);
  if (MqttHa::publishText("voltage_engine_off", payload)) {
    logf("12V pre-start inferred: %.1f V (runtime %u s)", autoPrestart.voltage,
         (unsigned)runtime);
    autoPrestart.clear();
  }
}

static bool autoVoltageOK(float v) {
  if (autoStopReason) return false;
  if (isnan(v)) autoStopReason = "blocked_voltage_unknown";
  else if (v < cfg.minVoltage) autoStopReason = "blocked_low_voltage";
  else if (cfg.sleepVoltage > 0 && v < cfg.sleepVoltage) autoStopReason = "blocked_sleep_voltage";
  if (!autoStopReason) return true;
  setError(autoStopReason);
  return false;
}

static bool ensureReady(String& err) {
  if (!ElmBle::connected()) {
    elmReady = false;
    if (autoExecuting && bleAuto.remaining(Mono::now()) <= Mono::seconds(20)) {
      autoStopReason = "timeout"; err = autoStopReason; return false;
    }
    if (!ElmBle::connect(err)) return false;
    std::lock_guard<std::mutex> lk(mtx);
    lastConnectOk.set(Mono::now());
  }
  if (!elmReady) {
    String r;
    // Before profile initialization or CAN traffic, require fresh guarded voltage.
    if (autoExecuting) {
      const bool echoOff = elmCmd("ATE0", r) && r.indexOf("OK") >= 0;
      const float v = echoOff ? readVoltage() : NAN;
      const auto sampleMs = Mono::now();
      const uint32_t sampleEpoch = timeValid() ? (uint32_t)time(nullptr) : 0;
      const bool firstContact = !autoFirstVoltagePublished && !isnan(v);
      { std::lock_guard<std::mutex> lk(mtx); lastVoltage = v; }
      if (!isnan(v)) {
        MqttHa::publishValue("voltage_12v", v, 1);
        if (firstContact) {
          publishEngineVoltage("voltage_first_contact", v, "engine_state_unknown");
          autoFirstVoltagePublished = true;
        }
      }
      // Preserve the guard: a valid blocked first-contact ATRV is only a
      // candidate, never a reason to run profile init or a CAN request.
      if (firstContact && (v < cfg.minVoltage ||
          (cfg.sleepVoltage > 0 && v < cfg.sleepVoltage)))
        autoPrestart.remember(v, sampleMs, sampleEpoch);
      if (!autoVoltageOK(v)) { err = autoStopReason; return false; }
    }
    // Im Schlafmodus wird jede Minute nur zum Spannungslesen verbunden → dann keine [diag]-Zeilen
    bool dbg = debugOn() && !ElmBle::quiet;
    Watchdog::step("ELM init");
    for (auto& c : profile.init) {
      bool ok = elmCmd(c, r, c.startsWith("ATZ") || c.startsWith("AT Z") ? 4000 : 0);
      if (!ElmBle::connected()) {   // Verbindung weg → Init sofort abbrechen statt jede Zeile „ohne Prompt“
        err = String(T("Verbindung während der Initialisierung abgerissen (bei ", "Connection dropped during initialisation (at ")) + c + ")";
        return false;
      }
      if (!ok) logf(T("Init '%s' ohne Prompt (Antwort: %s)", "Init '%s' without prompt (response: %s)"), c.c_str(), oneLine(r).c_str());
      else if (rejected(r)) logf(T("Init '%s' vom Dongle abgelehnt (Antwort: %s)", "Init '%s' rejected by the dongle (response: %s)"), c.c_str(), oneLine(r).c_str());
      else if (dbg) logf("[diag] %s → %s", c.c_str(), oneLine(r, 60).c_str());
      // An explicit per-adapter ATSP setting is mandatory: never silently
      // continue on a previous/auto-selected protocol if ELM rejected it.
      if (activeMqttProfileId.length() && pendingMqttAdapter.protocol != "profile") {
        String cmd = c; cmd.trim(); cmd.toUpperCase();
        if (cmd.startsWith("ATSP") && (!ok || rejected(r) || r.indexOf("OK") < 0)) {
          err = "ELM rejected configured protocol " + pendingMqttAdapter.protocol;
          return false;
        }
      }
      if (c.startsWith("ATZ")) delay(300);
    }
    currentHeader = "";
    // Aufwärmen: viele ELM-Clones liefern direkt nach dem Reset beim ersten
    // CAN-Telegramm "CAN ERROR" bzw. abgeschnittene Antworten.
    delay(300);
    elmCmd("ATRV", r);
    if (dbg) {
      String dp;
      elmCmd("ATDPN", dp);
      logf("[diag] ATRV → %s, ATDPN → %s, MTU %u", oneLine(r, 20).c_str(), oneLine(dp, 20).c_str(), (unsigned)ElmBle::mtu());
    }
    if (elmCmd("ATI", r) && r.length() && r.length() < 40) {   // z.B. "ELM327 v1.5"
      r.replace("\r", " "); r.trim();
      std::lock_guard<std::mutex> lk(mtx);
      elmVersion = r;
    }
    if (!ElmBle::connected()) { err = T("Verbindung während der Initialisierung abgerissen", "Connection dropped during initialisation"); return false; }
    elmReady = true;
    needWarmup = true;
    Watchdog::step("Poller");
    MqttHa::publishText("car", "online");
    MqttHa::publishValue("ble_rssi", ElmBle::rssi(), 0);
  }
  return true;
}

// Eigene Flow-Control (ATFCSM1) im Profil? Dann muss die Flow-Control-Adresse bei jedem
// Adresswechsel mitwandern (z. B. IONIQ: 7E4 für das BMS, 7C6 für den Kilometerstand).
static bool userFlowControl() {
  for (auto& c : profile.init) {
    String u = c;
    u.toUpperCase();
    u.replace(" ", "");
    if (u == "ATFCSM1") return true;
  }
  return false;
}

static bool setHeader(const String& h) {
  if (h.isEmpty() || h == currentHeader) return true;
  String r;
  if (!elmCmd("ATSH" + h, r) || r.indexOf("OK") < 0) {
    currentHeader = "";
    return false;
  }
  if (userFlowControl() && (!elmCmd("ATFCSH" + h, r) || r.indexOf("OK") < 0)) {
    currentHeader = "";
    return false;
  }
  currentHeader = h;
  return true;
}

static float readVoltage() {
  String r;
  if (!elmCmd("ATRV", r)) return NAN;
  if (autoExecuting) {
    if (!r.endsWith("V")) return NAN;
    r.remove(r.length() - 1); r.trim();
    bool digit = false, dot = false;
    for (size_t i = 0; i < r.length(); ++i) {
      const char c = r[i];
      if (c >= '0' && c <= '9') digit = true;
      else if (c == '.' && !dot) dot = true;
      else return NAN;
    }
    if (!digit) return NAN;
  }
  float v = r.toFloat();   // "12.4V"
  return (v > 5 && v < 20) ? v : NAN;
}

// Only called immediately after a valid positive RPM in the bounded BLE session.
static void pollDtc() {
  if (!autoExecuting || autoDtcAttempted || autoStopReason || !DtcMonitor::enabled() ||
      !ElmBle::connected() || bleAuto.remaining(Mono::now()) < Mono::seconds(15)) return;
  Watchdog::step("DTC voltage");
  const float v=readVoltage();
  { std::lock_guard<std::mutex> lk(mtx); lastVoltage=v; }
  if (!isnan(v)) MqttHa::publishValue("voltage_12v",v,1);
  if (!autoVoltageOK(v)) return;
  autoDtcAttempted=true;
  // Do not change protocol/header or attempt legacy DTC framing.
  String raw;
  Watchdog::step("DTC protocol");
  if (!elmCmd("ATDPN",raw,1500) || !DtcCan::canProtocol(raw.c_str())) {
    for (size_t i=0;i<3;++i) DtcMonitor::status(DtcMonitor::categories()[i],"protocol_unconfirmed");
    return;
  }
  const char* commands[]={"03","07","0A"};
  const uint8_t modes[]={3,7,10};
  for (size_t i=0;i<3;++i) {
    const char* category=DtcMonitor::categories()[i];
    if (autoStopReason || !ElmBle::connected() || bleAuto.remaining(Mono::now())<3000) {
      DtcMonitor::status(category,"not_attempted");
      continue;
    }
    Watchdog::step("DTC read");
    if (!elmCmd(commands[i],raw,2500)) {
      DtcMonitor::status(category,"timeout");
      // A late response could belong to the previous request: never continue this DTC pass.
      for (size_t j=i+1;j<3;++j) DtcMonitor::status(DtcMonitor::categories()[j],"not_attempted");
      break;
    }
    const auto result=DtcCan::parse(raw.c_str(),modes[i]);
    DtcMonitor::report(category,result);
    logf("DTC %s: %s (%u codes)",category,DtcCan::statusName(result.status),(unsigned)result.codes.size());
  }
  Watchdog::step("Poller");
}

// Führt header+cmd aus und liefert Bytes
static bool query(const String& header, const String& cmd, std::vector<uint8_t>& bytes,
                  String& raw, String& err) {
  lastQueryKind = ObdParse::ERR_OTHER; // a header failure is not an ECU NO DATA reply
  if (!setHeader(header)) {
    err = ElmBle::connected() ? "ATSH" + header + T(" fehlgeschlagen", " failed") : String(T("BLE getrennt", "BLE disconnected"));
    return false;
  }
  for (int attempt = 0; attempt < (autoExecuting && !autoRunningConfirmed ? 1 : 3); attempt++) {   // no retries before positive RPM
    if (attempt) {
      String r = raw.substring(0, 80);
      r.replace("\r", "|");
      logf(T("%s: %s – wiederhole (roh: %s)", "%s: %s – retrying (raw: %s)"), cmd.c_str(), err.c_str(), r.c_str());
      delay(500);
    }
    lastQueryKind = ObdParse::ERR_OTHER;
    if (!elmCmd(cmd, raw)) {
      err = ElmBle::connected() ? T("Timeout (kein Prompt)", "Timeout (no prompt)") : T("BLE getrennt", "BLE disconnected");
      if (!ElmBle::connected()) return false;
      continue;
    }
    std::string e;
    bool ok = ObdParse::parseResponse(raw.c_str(), cmd.c_str(), bytes, e);
    err = e.c_str();
    lastQueryKind = ok ? ObdParse::ERR_NONE : ObdParse::lastErrKind;
    if (debugOn()) logf("[diag] %s %s → %s%s", header.c_str(), cmd.c_str(), oneLine(raw, 400).c_str(), ok ? "" : (String(" [") + err + "]").c_str());
    if (ok) return true;
    // Wiederholen nur bei unvollständiger Antwort bzw. CAN-Fehler (typisch kurz nach dem Verbinden),
    // nicht bei NO DATA / negativer Antwort
    bool retry = ObdParse::lastErrKind == ObdParse::ERR_INCOMPLETE ||
                 (ObdParse::lastErrKind == ObdParse::ERR_CAN && attempt == 0);
    if (!retry) return false;
  }
  return false;
}

// Letzte Werte aller PIDs an die Formel-Auswertung geben (Formeln dürfen andere PIDs per ID nutzen)
static void syncValues() {
  std::vector<std::pair<std::string, double>> v;
  std::lock_guard<std::mutex> lk(mtx);
  for (size_t i = 0; i < profile.pids.size() && i < states.size(); i++)
    v.push_back({profile.pids[i].id.c_str(), profile.pids[i].enabled ? states[i].value : NAN});
  ObdParse::setValues(v);
}

static bool isDue(size_t i, Mono::Tick now) {
  const PidDef& p = profile.pids[i];
  if (!p.enabled) return false;
  const PidState& s = states[i];
  if (autoExecuting) return isRpmCommand(p.cmd) || !s.lastOk.within(bleAuto.started(), now);
  return s.lastPoll.due(now, Mono::seconds(p.interval));
}

static Mono::Tick msUntilNextDue(Mono::Tick now) {
  Mono::Tick best = UINT64_MAX;
  for (size_t i = 0; i < profile.pids.size(); i++) {
    const PidDef& p = profile.pids[i];
    if (!p.enabled) continue;
    const PidState& s = states[i];
    best = min(best, s.lastPoll.remaining(now, Mono::seconds(p.interval)));
  }
  return best;
}

// Alle aktuellen Werte inkl. Profil als ein JSON: <base>/state
static void publishStateJson() {
  JsonDocument d;
  d["profile"] = profile.name.length() ? profile.name : cfg.profile;
  d["profile_id"] = activeMqttProfileId.length() ? activeMqttProfileId : cfg.profile;
  if (timeValid()) {
    time_t tnow = time(nullptr);
    struct tm tmv;
    localtime_r(&tnow, &tmv);
    char tb[32];
    strftime(tb, sizeof(tb), "%Y-%m-%dT%H:%M:%S%z", &tmv);
    d["time"] = tb;
  }
  JsonObject v = d["values"].to<JsonObject>();
  {
    std::lock_guard<std::mutex> lk(mtx);
    for (size_t i = 0; i < profile.pids.size() && i < states.size(); i++) {
      if (!profile.pids[i].enabled || isnan(states[i].value)) continue;
      v[profile.pids[i].id] = serialized(String(states[i].value, profile.pids[i].precision));
    }
    if (!isnan(lastVoltage)) d["voltage_12v"] = serialized(String(lastVoltage, 1));
  }
  String s;
  serializeJson(d, s);
  MqttHa::publishText("state", s);
}

static void pollDue() {
  Mono::Tick now = Mono::now();
  String err;
  const uint32_t drops0 = ElmBle::dropCount();
  if (!ensureReady(err)) {
    MqttHa::publishText("car", "offline");
    if (autoExecuting) { if (!autoStopReason) { autoWaitingReason = "waiting_connection"; setError(err); } return; }
    if (!cfg.keepConnected || !ElmBle::connected()) { ElmBle::disconnect(); elmReady = false; }
    nextConnectTry.set(Mono::now() + Mono::seconds(cfg.retrySec));
    // Schläft das Auto, schläft der Dongle (z. B. WiCAN) oft mit → nicht jede Minute dieselbe Meldung
    if (carAsleep && cfg.sleepVoltage > 0) {
      if (!unreachLogged)
        logf(T("BLE: %s – Dongle schläft vermutlich mit dem Auto, prüfe weiter jede Minute (wird nicht erneut gemeldet)",
               "BLE: %s – dongle probably sleeps with the car, checking every minute (not reported again)"), err.c_str());
      unreachLogged = true;
    } else
      logf(T("BLE: %s – neuer Versuch in %lus", "BLE: %s – retry in %lus"), err.c_str(), (unsigned long)cfg.retrySec);
    std::lock_guard<std::mutex> lk(mtx);
    lastError = err;
    return;
  }
  if (unreachLogged) {
    unreachLogged = false;
    logf("%s", T("Dongle wieder erreichbar", "Dongle reachable again"));
  }

  // For a registered unreliable dongle, do not request ATRV at all. Never
  // infer battery health, ignition, sleep, or safe/unsafe from its voltage.
  const bool ignoreVoltage = activeMqttProfileId.length() &&
                             pendingMqttAdapter.voltageMode == "ignore";
  float v = ignoreVoltage ? NAN : readVoltage();
  {
    std::lock_guard<std::mutex> lk(mtx);
    lastVoltage = v;
  }
  if (!isnan(v)) MqttHa::publishValue("voltage_12v", v, 1);
  if (autoExecuting && !autoVoltageOK(v)) return;
  // A deliberately forced MQTT read requires a fresh known battery voltage.
  // Legacy Web Poll now remains unchanged.
  if (pendingMqttRequestId.length() && !ignoreVoltage && isnan(v)) {
    mqttVoltageUnavailable = true;
    setError("MQTT poll blocked: fresh ATRV battery voltage unavailable");
    if (!cfg.keepConnected) { ElmBle::disconnect(); elmReady = false; }
    nextConnectTry.set(Mono::now() + 60000UL);
    return;
  }
  if (!ignoreVoltage && cfg.minVoltage > 0 && !isnan(v) && v < cfg.minVoltage) {
    setError(String(T("12V zu niedrig (", "12V too low (")) + String(v, 1) + T(" V) – Abfrage pausiert", " V) – polling paused"));
    std::lock_guard<std::mutex> lk(mtx);
    for (size_t i = 0; i < states.size(); i++) if (isDue(i, now)) states[i].lastPoll.set(now);
    ElmBle::disconnect();
    elmReady = false;
    nextConnectTry.set(now + Mono::seconds(max(cfg.backoffSec, (uint32_t)900)));
    return;
  }

  // Schlafmodus: Liegt die 12V-Spannung unter der Schwelle, ist das Auto aus und lädt nicht (kein DC/DC-Wandler).
  // Jede CAN-Anfrage würde es wecken – dann nur die Spannung beobachten und nichts abfragen.
  bool force = forcePoll;
  forcePoll = false;
  // Spannung nicht lesbar: letzten Zustand beibehalten (lieber nicht abfragen, als das Auto zu wecken)
  if (!ignoreVoltage && cfg.sleepVoltage > 0 && isnan(v) && carAsleep && !force) {
    if (!cfg.keepConnected) { ElmBle::disconnect(); elmReady = false; }
    nextConnectTry.set(now + 60000UL);
    return;
  }
  // 12V-Warnung (mit 0,2 V Hysterese), unabhängig vom Schlafmodus
  if (!ignoreVoltage && cfg.lowBattVoltage > 0 && !isnan(v)) {
    static int lowState = -1;
    int ls = lowState;
    if (v < cfg.lowBattVoltage) ls = 1;
    else if (v >= cfg.lowBattVoltage + 0.2f) ls = 0;
    else if (ls < 0) ls = 0;
    if (ls != lowState) {
      lowState = ls;
      MqttHa::publishText("battery_low", ls ? "ON" : "OFF");
      if (ls) logf(T("WARNUNG: 12-V-Batterie niedrig (%.1f V < %.1f V)", "WARNING: 12 V battery low (%.1f V < %.1f V)"), v, cfg.lowBattVoltage);
    }
  }
  if (!ignoreVoltage && cfg.sleepVoltage > 0 && !isnan(v)) {
    // Hysterese wie WiCAN: schlafen unter der Schwelle, wach erst ab Schwelle + 0,1 V
    bool asleep = carAsleep ? (v < cfg.sleepVoltage + 0.1f) : (v < cfg.sleepVoltage);
    if (asleep != carAsleep) {
      carAsleep = asleep;
      ElmBle::quiet = asleep;   // im Schlaf jede Minute verbinden → nicht jedes Mal loggen
      MqttHa::publishText("car_awake", asleep ? "OFF" : "ON");
      if (asleep) {
        logf(T("Auto schläft (12V %.1f V < %.1f V) – keine Abfragen, damit es schlafen kann", "Car asleep (12V %.1f V < %.1f V) – no queries so it can sleep"), v, cfg.sleepVoltage);
        // Ein schlafendes Auto lädt nicht: Lade-Werte auf 0, sonst bliebe in HA der letzte Wert stehen
        bool any = false;
        for (size_t i = 0; i < profile.pids.size() && i < states.size(); i++) {
          const PidDef& p = profile.pids[i];
          if (!p.enabled || !p.sleepZero) continue;
          {
            std::lock_guard<std::mutex> lk(mtx);
            states[i].value = 0;
          }
          MqttHa::publishValue(p.id, 0, p.precision);
          any = true;
        }
        if (any) publishStateJson();
      }
      else
        logf(T("Auto wach (12V %.1f V) – normale Abfrage", "Car awake (12V %.1f V) – normal polling"), v);
    }
    if (asleep && autoExecuting) { autoStopReason = "blocked_sleep_voltage"; return; }
    if (asleep && !force) {
      // Periodisch wecken nur, wenn die 12-V-Batterie das verträgt (wie WiCAN: über 11,9 V)
      bool sleepPollDue = cfg.sleepPollMin > 0 && v > 11.9f &&
                          (lastSleepPoll.due(now, Mono::minutes(cfg.sleepPollMin)));
      if (!sleepPollDue) {
        if (!cfg.keepConnected) { ElmBle::disconnect(); elmReady = false; }
        nextConnectTry.set(now + 60000UL);   // in 1 min wieder nur die Spannung prüfen (weckt das Auto nicht)
        return;
      }
      lastSleepPoll.set(now);
      logf(T("Abfrage trotz Schlaf (alle %lu min)", "Polling while asleep (every %lu min)"), (unsigned long)cfg.sleepPollMin);
    } else if (asleep && force) {
      logf("%s", T("„Jetzt abfragen“ – Auto schläft, wird dafür geweckt", "“Poll now” – car is asleep and will be woken up"));
    }
  }

  Mono::Tick autoVoltageChecked = Mono::now();
  float autoPairedVoltage = v;
  // Aufwärmen (nur wenn das Auto wach ist bzw. geweckt werden darf): Das erste lange Telegramm nach dem
  // Verbinden kommt oft abgeschnitten (IONIQ-Gateway). Ein kurzes „Tester Present“ (3E00) an das
  // Steuergerät der ersten Abfrage weckt den Weg vorher auf – die Antwort wird ignoriert.
  if (autoExecuting) needWarmup = false; // no unsolicited Tester Present
  if (needWarmup) {
    needWarmup = false;
    for (size_t i = 0; i < profile.pids.size(); i++) {
      if (!isDue(i, now) || profile.pids[i].header.isEmpty()) continue;
      Watchdog::step("warm-up 3E00");
      if (setHeader(profile.pids[i].header)) {
        String r;
        elmCmd("3E00", r, 1500);
        if (debugOn()) logf("[diag] %s 3E00 → %s", profile.pids[i].header.c_str(), oneLine(r, 60).c_str());
        delay(100);
      }
      Watchdog::step("Poller");
      break;
    }
  }

  // Fällige PIDs abfragen; gleiche header+cmd nur einmal senden
  // Antworten pro Zyklus merken: gleiche header+cmd nur einmal senden, auch wenn die PIDs nicht hintereinander stehen
  struct QRes { bool ok; std::vector<uint8_t> bytes; String raw, err; ObdParse::ErrKind kind; uint64_t responseMs; uint32_t responseEpoch; };
  std::map<String, QRes> cache;
  std::vector<uint8_t> bytes;
  String raw, qerr;
  bool qok = false, anyOk = false, anyTried = false, anyReply = false, anyErr = false;
  // Reuse the enabled profile RPM PID, first in the local auto cycle, without adding a CAN query.
  size_t rpmIndex = profile.pids.size();
  bool rpmClassified = false;
  if (autoExecuting) for (size_t i = 0; i < profile.pids.size(); ++i)
    if (isDue(i, now) && isRpmCommand(profile.pids[i].cmd)) { rpmIndex = i; break; }
  for (size_t order = 0; order < profile.pids.size(); ++order) {
    size_t i = order;
    if (rpmIndex < profile.pids.size()) {
      if (order == 0) i = rpmIndex;
      else if (order <= rpmIndex) i = order - 1;
    }
    if (autoExecuting && !bleAuto.remaining(Mono::now())) { autoStopReason = "timeout"; break; }
    if (!isDue(i, now)) continue;
    if (autoExecuting && Mono::now() - autoVoltageChecked >= Mono::seconds(30)) {
      const float freshV = readVoltage();
      { std::lock_guard<std::mutex> lk(mtx); lastVoltage = freshV; }
      if (!isnan(freshV)) MqttHa::publishValue("voltage_12v", freshV, 1);
      if (!autoVoltageOK(freshV)) break;
      autoVoltageChecked = Mono::now();
      autoPairedVoltage = freshV;
    }
    const PidDef& p = profile.pids[i];
    String key = p.header + "|" + p.cmd;
    auto it = cache.find(key);
    ObdParse::ErrKind replyKind = ObdParse::ERR_OTHER;
    uint64_t responseMs = 0;
    uint32_t responseEpoch = 0;
    if (it == cache.end()) {
      Watchdog::step(("query " + p.cmd).c_str());
      qok = query(p.header, p.cmd, bytes, raw, qerr);
      responseMs = Mono::now();
      responseEpoch = timeValid() ? (uint32_t)time(nullptr) : 0;
      Watchdog::step("Poller");
      // Auto hat geantwortet (auch wenn unvollständig/negativ) → es ist wach, keine Schlaf-Pause
      if (qok || lastQueryKind == ObdParse::ERR_INCOMPLETE || lastQueryKind == ObdParse::ERR_NRC) anyReply = true;
      replyKind = lastQueryKind;
      cache[key] = QRes{qok, bytes, raw, qerr, replyKind, responseMs, responseEpoch};
    } else {
      qok = it->second.ok; bytes = it->second.bytes; raw = it->second.raw; qerr = it->second.err;
      replyKind = it->second.kind;
      responseMs = it->second.responseMs;
      responseEpoch = it->second.responseEpoch;
    }
    bool dtcAfterRpm = false;
    if (autoExecuting && !rpmClassified && isRpmCommand(p.cmd)) {
      rpmClassified = true;
      const auto age = Mono::now() - autoVoltageChecked;
      const auto result = EngineVoltage::classify(autoPairedVoltage, age, qok,
                               replyKind == ObdParse::ERR_NO_DATA, bytes.data(), bytes.size());
      switch (result.kind) {
        case EngineVoltage::Kind::RpmZero:
          autoPrestart.clear(); // newer directly classified off sample wins
          publishEngineVoltage("voltage_engine_off", autoPairedVoltage, "rpm_zero", 0, age);
          autoWaitingReason = "waiting_rpm_zero"; break;
        case EngineVoltage::Kind::RpmNoData:
          autoPrestart.clear(); // newer explicit NO DATA observation wins
          publishEngineVoltage("voltage_engine_off", autoPairedVoltage, "rpm_no_data_inferred", NAN, age);
          autoWaitingReason = "waiting_rpm_no_data"; break;
        case EngineVoltage::Kind::RpmPositive:
          publishEngineVoltage("voltage_engine_running", autoPairedVoltage, "rpm_positive", result.rpm, age);
          autoRunningConfirmed = true; dtcAfterRpm = true; break;
        default: break; // timeout, malformed, missing or stale observation is not NO DATA
      }
    }
    double val = NAN;
    String perr = qerr;
    bool ok = qok;
    if (ok) {
      std::string e;
      syncValues();
      ok = ObdParse::evalFormula(p.formula.c_str(), bytes, val, e);
      perr = e.c_str();
      if (ok && ((!isnan(p.minVal) && val < p.minVal) || (!isnan(p.maxVal) && val > p.maxVal))) {
        ok = false;
        perr = String(T("Wert ", "Value ")) + String(val, 2) + T(" außerhalb Bereich – verworfen", " out of range – discarded");
      }
    }
    {
      std::lock_guard<std::mutex> lk(mtx);
      PidState& s = states[i];
      s.lastPoll.set(now);
      s.raw = raw.substring(0, 300);
      s.err = ok ? "" : perr;
      if (ok) { s.value = val; s.lastOk.set(now); }
    }
    anyTried = true;
    anyOk |= ok;
    if (ok) {
      MqttHa::publishValue(p.id, val, p.precision);
      logf("%s = %s %s", p.id.c_str(), String(val, p.precision).c_str(), p.unit.c_str());
      // The runtime response is already part of the enabled profile. Only
      // an actual fresh 011F response in this positive-RPM attempt is evidence.
      if (autoExecuting && autoRunningConfirmed && autoPrestart.valid &&
          !autoStopReason && isStandardCommand(p.cmd, "011F")) {
        uint16_t runtime = 0;
        if (bleAuto.remaining(Mono::now()) &&
            autoPrestart.infer(responseMs, autoRunningConfirmed, qok,
                               bytes.data(), bytes.size(), runtime))
          publishPrestartVoltage(responseMs, responseEpoch, runtime);
      }
    } else {
      setError(p.id + ": " + perr);
      anyErr = true;
    }
    if (dtcAfterRpm) pollDtc();
    // While waiting for ignition, only the standard RPM PID may be sent (after guarded ATRV).
    if (autoExecuting && (!autoRunningConfirmed || autoStopReason)) break;
    if (!ElmBle::connected()) { elmReady = false; break; }
  }
  pollCycles++;
  // Zyklus ohne Fehler → „Letzter Fehler“ zurücksetzen (sonst stünde ein alter Fehler ewig da)
  // Zyklus ohne Fehler → „Letzter Fehler“ zurücksetzen und immer veröffentlichen
  // (MQTT ist retained: nach einem Neustart stünde sonst der alte Fehler weiter im Broker)
  if (anyTried && !anyErr && (!autoExecuting || !autoStopReason)) {
    {
      std::lock_guard<std::mutex> lk(mtx);
      lastError = "";
    }
    MqttHa::publishText("last_error", T("keiner", "none"));
  }
  publishStateJson();
  if (autoExecuting) return; // no legacy timer or startup retry
  // A fresh decoded PID ends accelerated retries, even if the BLE link subsequently drops.
  const bool automatic = cfg.pollEnabled && pendingMqttRequestId.isEmpty();
  const bool linkDropped = ElmBle::dropCount() != drops0;
  const Mono::Tick quickRetry = startupRetry.afterCycle(
      Mono::now(), automatic, anyTried, anyOk,
      !force && !linkDropped && ElmBle::connected() &&
      (cfg.sleepVoltage <= 0 || !carAsleep) &&
      (!(cfg.minVoltage > 0 || cfg.sleepVoltage > 0) || !isnan(v)));
  // Verbindung während der Abfrage abgerissen: kein Zeichen für ein schlafendes Auto → nach 60 s neu versuchen
  if (linkDropped) {
    elmReady = false;
    nextConnectTry.set(Mono::now() + 60000UL);
    logf("%s", T("BLE-Verbindung während der Abfrage abgerissen – neuer Versuch in 60s", "BLE connection dropped during polling – retry in 60s"));
    {
      // fehlgeschlagene PIDs beim nächsten Versuch wieder fällig (nicht abgefragte sind es ohnehin noch)
      std::lock_guard<std::mutex> lk(mtx);
      for (size_t i = 0; i < states.size(); i++) if (states[i].lastPoll.valid && states[i].lastPoll.at == now && !states[i].err.isEmpty()) states[i].lastPoll.clear();
    }
    return;
  }
  // While waiting for ignition, even negative/incomplete ECU responses are not
  // successful samples. Re-arm only attempted failed PIDs; otherwise their
  // ordinary PID intervals can silently defeat the shorter retry deadline.
  if (quickRetry) {
    {
      std::lock_guard<std::mutex> lk(mtx);
      for (auto& s : states)
        if (s.lastPoll.valid && s.lastPoll.at == now && !s.err.isEmpty()) s.lastPoll.clear();
    }
    nextConnectTry.set(quickRetry);
    logf("Startup ECU retry in 10s (no valid PID; bounded 180s window)");
    if (!cfg.keepConnected) { ElmBle::disconnect(); elmReady = false; }
    return;
  }
  // Keine Antwort (Auto schläft) → länger warten, damit nichts wachgehalten wird
  if (anyTried && !anyOk && !anyReply && cfg.backoffSec > 0) {
    nextConnectTry.set(Mono::now() + Mono::seconds(cfg.backoffSec));
    logf(T("Keine gültige Antwort – nächster Versuch in %lus", "No valid response – next attempt in %lus"), (unsigned long)cfg.backoffSec);
    if (!cfg.keepConnected) { ElmBle::disconnect(); elmReady = false; }
  }
}

// ---------------------------------------------------------------

static String diagText;   // letzter Diagnose-Bericht – über /api/diag abrufbar statt im Job-JSON (spart RAM)
size_t diagChunk(size_t offset, uint8_t* buf, size_t maxLen) {
  std::lock_guard<std::mutex> lk(mtx);
  if (offset >= diagText.length()) return 0;
  size_t n = min(min(maxLen, (size_t)1024), diagText.length() - offset);
  memcpy(buf, diagText.c_str() + offset, n);
  return n;
}

static void setProgress(const String& p) {
  std::lock_guard<std::mutex> lk(mtx);
  job.progress = p;
}

// Diagnose-Bericht: frische Verbindung, jede Init-Antwort, jede Abfrage mit Rohdaten und Bytes.
// Enthält bewusst keine WLAN-/IP-/Passwortdaten, damit er öffentlich gepostet werden kann.
static String diagReport() {
  String o;
  o.reserve(8000);
  auto ln = [&](const String& s) { o += s; o += '\n'; };
  ln("=== OBD2MQTT " + String(T("Diagnose-Bericht", "diagnostic report")) + " ===");
  ln("Firmware: " FW_VERSION);
  if (timeValid()) {
    time_t tn = time(nullptr); struct tm tmv; localtime_r(&tn, &tmv);
    char tb[32]; strftime(tb, sizeof(tb), "%Y-%m-%d %H:%M:%S", &tmv);
    ln(String(T("Zeit: ", "Time: ")) + tb);
  }
  ln(String(T("Profil: ", "Profile: ")) + cfg.profile + " – " + profile.name + " (" + profile.model + ")");
  String mac = cfg.bleMac.length() == 17 ? cfg.bleMac.substring(0, 8) + ":xx:xx:xx" : cfg.bleMac;
  ln("Dongle: " + ElmBle::deviceName() + " / " + ElmBle::dongleKind() + " / " + mac);
  ln(String(T("Letzter Neustart: ", "Last restart: ")) + Watchdog::resetReason() +
     (strlen(Watchdog::hangStep()) ? String(T(" – hing bei: ", " – hung at: ")) + Watchdog::hangStep() : String("")));
  ln(String(T("BLE-Verbindungsparameter: ", "BLE connection parameters: ")) +
     (ElmBle::relaxedParams() ? T("langsam (nach wiederholtem 0x208)", "slow (after repeated 0x208)") : T("schnell (7,5–15 ms)", "fast (7.5–15 ms)")) +
     ", " + T("Abbrüche seit Start: ", "drops since boot: ") + String(ElmBle::dropCount()));
  if (!isnan(lastVoltage)) ln(String(T("12V (letzte Messung): ", "12V (last reading): ")) + String(lastVoltage, 1) + " V");

  setProgress("BLE");
  Watchdog::step("diag report");
  ElmBle::disconnect();
  elmReady = false;
  currentHeader = "";
  String err;
  // bis zu 3 Versuche – ein einzelner Aussetzer soll nicht den ganzen Bericht wertlos machen
  bool con = false;
  for (int a = 0; a < 3 && !con; a++) {
    Watchdog::feed();
    if (a) { ln(String(T("BLE-Versuch ", "BLE attempt ")) + a + T(" fehlgeschlagen: ", " failed: ") + err); delay(2000); }
    err = "";
    con = ElmBle::connect(err);
  }
  if (!con) { ln(String(T("BLE-Verbindung fehlgeschlagen: ", "BLE connection failed: ")) + err); Watchdog::step("Poller"); return o; }
  ln("BLE: RSSI " + String(ElmBle::rssi()) + " dBm, MTU " + String(ElmBle::mtu()) + ", UUIDs " + ElmBle::detectedUuids());

  ln("");
  ln("--- Init ---");
  int initBad = 0;
  for (auto& c : profile.init) {
    Watchdog::feed();
    String r;
    bool ok = elmCmd(c, r, c.startsWith("ATZ") || c.startsWith("AT Z") ? 4000 : 0);
    if (c.startsWith("ATZ")) delay(300);
    String flag = !ok ? T("   <-- KEIN PROMPT", "   <-- NO PROMPT") : rejected(r) ? T("   <-- ABGELEHNT", "   <-- REJECTED") : "";
    if (flag.length()) initBad++;
    ln(c + " → " + oneLine(r, 80) + flag);
    if (!ElmBle::connected()) { ln(T("!!! BLE-Verbindung abgerissen – Bericht unvollständig", "!!! BLE connection dropped – report incomplete")); Watchdog::step("Poller"); return o; }
  }
  delay(300);
  for (const char* c : {"ATI", "AT@1", "ATRV", "ATDPN"}) {
    Watchdog::feed();
    String r;
    elmCmd(c, r);
    ln(String(c) + " → " + oneLine(r, 80));
  }
  elmReady = true;
  {
    std::lock_guard<std::mutex> lk(mtx);
    lastConnectOk.set(Mono::now());
  }

  ln("");
  ln(String("--- ") + T("Abfragen", "Queries") + " ---");
  std::vector<String> keys;
  for (auto& p : profile.pids) {
    String k = p.header + "|" + p.cmd;
    bool dup = false;
    for (auto& x : keys) if (x == k) dup = true;
    if (!dup) keys.push_back(k);
  }
  int nOk = 0, nInc = 0, nFail = 0, idx = 0;
  for (auto& k : keys) {
    Watchdog::feed();
    idx++;
    if (!ElmBle::connected()) { ln(""); ln(T("!!! BLE-Verbindung abgerissen – restliche Abfragen übersprungen", "!!! BLE connection dropped – remaining queries skipped")); break; }
    setProgress(String(idx) + "/" + String(keys.size()));
    String header = k.substring(0, k.indexOf('|')), cmd = k.substring(k.indexOf('|') + 1);
    ln("");
    ln("[" + header + " " + cmd + "]");
    if (!setHeader(header)) { ln(T("  ATSH fehlgeschlagen", "  ATSH failed")); nFail++; continue; }
    std::vector<uint8_t> bytes;
    bool ok = false;
    ObdParse::ErrKind kind = ObdParse::ERR_OTHER;
    for (int a = 0; a < 3 && !ok; a++) {
      Watchdog::feed();
      if (a) delay(500);
      String raw;
      uint32_t t0 = millis();
      bool prompt = elmCmd(cmd, raw);
      uint32_t dt = millis() - t0;
      std::string e;
      ok = prompt && ObdParse::parseResponse(raw.c_str(), cmd.c_str(), bytes, e);
      kind = prompt ? (ok ? ObdParse::ERR_NONE : ObdParse::lastErrKind) : ObdParse::ERR_OTHER;
      ln("  " + String(T("Versuch ", "attempt ")) + String(a + 1) + " (" + String(dt) + " ms): " + oneLine(raw, 600) +
         (ok ? "" : String("  [") + (prompt ? e.c_str() : T("kein Prompt", "no prompt")) + "]"));
      if (!ok && !(kind == ObdParse::ERR_INCOMPLETE || kind == ObdParse::ERR_CAN)) break;
    }
    if (ok) {
      nOk++;
      String bl = "  Bytes (" + String(bytes.size()) + "):";
      for (size_t i = 0; i < bytes.size(); i++) {
        if (i % 8 == 0) { ln(bl); bl = "   "; }
        char b[12]; snprintf(b, sizeof(b), " B%u=%02X", (unsigned)i, bytes[i]);
        bl += b;
      }
      ln(bl);
    } else if (kind == ObdParse::ERR_INCOMPLETE) nInc++;
    else nFail++;
    for (auto& p : profile.pids) {
      if (p.header + "|" + p.cmd != k) continue;
      String line = "  -> " + p.id + (p.enabled ? "" : T(" (aus)", " (off)")) + ": " + p.formula + " = ";
      if (ok) {
        double v; std::string e;
        syncValues();
        if (ObdParse::evalFormula(p.formula.c_str(), bytes, v, e)) line += String(v, p.precision) + " " + p.unit;
        else line += String("[") + e.c_str() + "]";
      } else line += "–";
      ln(line);
    }
  }
  ln("");
  ln(String("--- ") + T("Zusammenfassung", "Summary") + " ---");
  Watchdog::step("Poller");
  ln(String("BLE: ") + (ElmBle::connected() ? String("RSSI ") + ElmBle::rssi() + " dBm" : String(T("Verbindung am Ende getrennt", "connection lost at the end"))) +
     ", " + T("Abbrüche seit Start: ", "drops since boot: ") + String(ElmBle::dropCount()));
  ln(String(T("Init-Probleme: ", "Init problems: ")) + initBad);
  ln(String(T("Abfragen OK: ", "Queries OK: ")) + nOk + " / " + keys.size() + ", " + T("unvollständig: ", "incomplete: ") + nInc +
     ", " + T("ohne Antwort/Fehler: ", "no answer/error: ") + nFail);
  return o;
}

static void runJob() {
  Job j;
  {
    std::lock_guard<std::mutex> lk(mtx);
    if (job.state != "pending") return;
    job.state = "running";
    j = job;
  }
  JsonDocument r;
  if (j.type == JOB_DIAG) {
    logf("%s", T("Diagnose-Bericht wird erstellt…", "Creating diagnostic report…"));
    String rep = diagReport();
    r["len"] = rep.length();
    {
      std::lock_guard<std::mutex> lk(mtx);
      diagText = "";          // alten Bericht zuerst freigeben
      diagText = std::move(rep);
    }
    r["ok"] = true;
    logf("%s", T("Diagnose-Bericht fertig", "Diagnostic report done"));
  } else if (j.type == JOB_SCAN) {
    Watchdog::step("BLE scan");
    ElmBle::disconnect();
    elmReady = false;
    auto list = ElmBle::scan(6000);
    Watchdog::step("Poller");
    JsonArray arr = r["devices"].to<JsonArray>();
    for (auto& e : list) {
      JsonObject o = arr.add<JsonObject>();
      o["mac"] = e.mac; o["name"] = e.name; o["rssi"] = e.rssi;
      o["random"] = e.addrRandom; o["obd"] = e.likelyObd;
    }
    r["ok"] = true;
  } else {
    String err;
    if (!ensureReady(err)) {
      r["ok"] = false;
      r["error"] = err;
    } else if (j.type == JOB_RAW) {
      String resp;
      bool ok = elmCmd(j.cmd, resp, 6000);
      String up = j.cmd; up.toUpperCase();
      if (up.startsWith("AT")) currentHeader = "";   // Header evtl. manuell geändert
      r["ok"] = ok;
      r["raw"] = resp;
      if (!ok) r["error"] = T("Kein Prompt (Timeout)", "No prompt (timeout)");
    } else {  // JOB_TEST
      std::vector<uint8_t> bytes;
      String raw;
      bool ok = query(j.header, j.cmd, bytes, raw, err);
      r["raw"] = raw;
      if (ok) {
        r["bytes"] = ObdParse::toHex(bytes).c_str();
        r["count"] = bytes.size();
        if (j.formula.length()) {
          double v, c0, k0;
          std::string e;
          ObdParse::getBattery(c0, k0);
          if (j.cap > 0 || j.cons > 0) ObdParse::setBattery(j.cap > 0 ? j.cap : c0, j.cons > 0 ? j.cons : k0);
          syncValues();
          bool fo = ObdParse::evalFormula(j.formula.c_str(), bytes, v, e);
          ObdParse::setBattery(c0, k0);
          if (fo) r["value"] = v;
          else { ok = false; err = e.c_str(); }
        }
      }
      r["ok"] = ok;
      if (!ok) r["error"] = err;
    }
  }
  String out;
  serializeJson(r, out);
  lastJobMs.set(Mono::now());
  std::lock_guard<std::mutex> lk(mtx);
  job.resultJson = out;
  job.state = "done";
}

bool submitJob(JobType t, const String& header, const String& cmd, const String& formula, float cap, float cons) {
  std::lock_guard<std::mutex> lk(mtx);
  if (job.state == "pending" || job.state == "running") return false;
  job.type = t;
  job.header = header; job.header.toUpperCase();
  job.cmd = cmd; job.cmd.trim();
  if (t != JOB_RAW) job.cmd.toUpperCase();
  job.formula = formula;
  job.cap = cap;
  job.cons = cons;
  job.state = "pending";
  job.resultJson = "";
  job.progress = "";
  return true;
}

void jobJson(JsonDocument& d) {
  std::lock_guard<std::mutex> lk(mtx);
  d["state"] = job.state;
  if (job.progress.length() && job.state == "running") d["progress"] = job.progress;
  if (job.resultJson.length()) {
    JsonDocument r;
    deserializeJson(r, job.resultJson);
    d["result"] = r;
  }
}

// ---------------------------------------------------------------

void requestConfigApply(const String& json) {
  std::lock_guard<std::mutex> lk(mtx);
  pendingConfig = json;
}
void requestProfileReload() { flagProfileReload = true; }
String lastErrorText() {
  std::lock_guard<std::mutex> lk(mtx);
  return lastError;
}

void requestPollNow() { flagPollNow = true; forcePoll = true; }

String requestMqttPoll(const String& requestId, const String& adapterId) {
  if (isPaused()) return "busy_or_unsafe";
  std::lock_guard<std::mutex> lk(mtx);
  if (cfg.pollEnabled || pendingMqttRequestId.length() ||
      job.state == "pending" || job.state == "running") return "busy_or_unsafe";

  ObdAdapterConfig target;
  if (adapterId == "current") {
    if (cfg.bleMac.isEmpty()) return "unknown_adapter";
  } else {
    bool found = false;
    for (const auto& a : cfg.obdAdapters) {
      if (a.id == adapterId && a.enabled) { target = a; found = true; break; }
    }
    if (!found) return "unknown_adapter";
  }

  // ATRV cannot be trusted for adapters explicitly configured as "ignore".
  // Default/current legacy mode retains the voltage guard and requires >=12 V.
  if ((adapterId == "current" || target.voltageMode != "ignore") && cfg.minVoltage < 12.0f)
    return "busy_or_unsafe";

  Profile selected;
  if (adapterId == "current") selected = profile;
  else if (!loadProfileInto(target.profileId, selected)) return "invalid_profile";
  bool hasEnabledPid = false;
  for (const auto& p : selected.pids) if (p.enabled) { hasEnabledPid = true; break; }
  if (!hasEnabledPid) return "empty_profile";

  pendingMqttRequestId = requestId;
  pendingMqttAdapterId = adapterId;
  pendingMqttAdapter = target;
  flagPollNow = true;
  forcePoll = true; // Intentional manual command, but fresh ATRV and voltage guard still apply.
  return "accepted";
}

// A registry adapter temporarily uses its own profile/ELM protocol and BLE target.
// Move the legacy vectors rather than copying them: ESP32 heap is limited.
struct MqttAdapterSession {
  Profile savedProfile;
  std::vector<PidState> savedStates;
  float savedVoltage = NAN;
  String savedError;
  Mono::Tick savedNextConnectTry = 0;
  Mono::Stamp savedLastSleepPoll;
  bool savedCarAsleep = false;
  bool savedElmQuiet = false;
  bool active = false;
};

static void applyAdapterProtocol(Profile& selected, const String& protocol) {
  if (protocol == "profile") return;  // keep profile-specific initialization unchanged
  const String desired = protocol == "auto" ? "ATSP0" : "ATSP" + protocol;
  bool replaced = false;
  for (auto& c : selected.init) {
    String normalized = c;
    normalized.trim();
    normalized.toUpperCase();
    if (normalized.startsWith("ATSP")) {
      c = desired;
      replaced = true;
    }
  }
  if (!replaced) selected.init.push_back(desired);
}

static bool beginAdapterSession(const ObdAdapterConfig& target, MqttAdapterSession& saved) {
  Profile selected;
  if (!loadProfileInto(target.profileId, selected)) return false;
  applyAdapterProtocol(selected, target.protocol);
  ElmBle::setSessionTarget(target.mac, target.addrType); // disconnect old ELM; do not mutate cfg
  {
    std::lock_guard<std::mutex> lk(mtx);
    saved.savedProfile = std::move(profile);
    profile = std::move(selected);
    saved.savedStates.swap(states);
    states.assign(profile.pids.size(), PidState());
    saved.savedVoltage = lastVoltage;
    saved.savedError = lastError;
  }
  saved.savedNextConnectTry = nextConnectTry.get();
  saved.savedLastSleepPoll = lastSleepPoll;
  saved.savedCarAsleep = carAsleep;
  saved.savedElmQuiet = ElmBle::quiet;
  ElmBle::quiet = false;
  lastVoltage = NAN;
  lastError = "";
  nextConnectTry.set(0);
  lastSleepPoll.clear();
  carAsleep = false;
  elmReady = false;
  currentHeader = "";
  needWarmup = false;
  ObdParse::setBattery(profile.batteryKwh, profile.consumption);
  activeMqttProfileId = target.profileId;
  MqttHa::setVehicleContext(target.id);
  saved.active = true;
  return true;
}

static void endAdapterSession(MqttAdapterSession& saved) {
  if (!saved.active) return;
  ElmBle::clearSessionTarget(); // always disconnect and clear any ELM/CAN state
  MqttHa::publishText("car", "offline");  // scoped retained connectivity must not remain ON
  MqttHa::setVehicleContext("");
  {
    std::lock_guard<std::mutex> lk(mtx);
    profile = std::move(saved.savedProfile);
    states.swap(saved.savedStates);
    lastVoltage = saved.savedVoltage;
    lastError = saved.savedError;
  }
  activeMqttProfileId = "";
  nextConnectTry.set(saved.savedNextConnectTry);
  lastSleepPoll = saved.savedLastSleepPoll;
  carAsleep = saved.savedCarAsleep;
  ElmBle::quiet = saved.savedElmQuiet;
  elmReady = false;
  currentHeader = "";
  needWarmup = false;
  ObdParse::setBattery(profile.batteryKwh, profile.consumption);
  syncValues();
  saved.active = false;
}

static bool currentAdapterIgnoresVoltage() {
  for (const auto& a : cfg.obdAdapters) {
    if (a.enabled && a.mac == cfg.bleMac && a.voltageMode == "ignore") return true;
  }
  return false;
}

// Restrict accelerated retries to the explicitly tracked BLE dongle. Normal
// boot-time/continuous polling and untracked legacy devices retain old behavior.
static bool startupRetryEligible() {
  if (!cfg.blePresenceEnabled || cfg.bleMac.isEmpty()) return false;
  for (const auto& device : cfg.blePresenceDevices)
    if (device.mac.equalsIgnoreCase(cfg.bleMac)) return true;
  return false;
}

static bool legacyBlocked() {
  return cfg.bleAutoPollEnabled || startupRetryEligible() || currentAdapterIgnoresVoltage();
}
static const char* autoConfigBlock() {
  if (!cfg.bleAutoPollEnabled) return "disabled";
  if (!startupRetryEligible()) return "blocked_config_not_tracked";
  if (cfg.pollEnabled) return "blocked_config_legacy_poll";
  if (currentAdapterIgnoresVoltage()) return "blocked_config_voltage_unreliable";
  if (!(cfg.minVoltage >= 12.0f && cfg.minVoltage < 20.0f)) return "blocked_config_min_voltage";
  return nullptr;
}
static void setAutoStatus(const char* status) {
  { std::lock_guard<std::mutex> lk(mtx); if (autoStatus == status) return; autoStatus = status; }
  MqttHa::publishText("ble/autopoll/status", status);
  logf("BLE auto: %s", status);
}
static void finishAuto(const char* status) {
  bleAuto.finish(Mono::now());
  autoPrestart.clear();
  if (ElmBle::connected()) ElmBle::disconnect();
  elmReady = false;
  nextConnectTry.set(0);
  setAutoStatus(status);
}
void publishBleAutoStatus() {
  String status;
  { std::lock_guard<std::mutex> lk(mtx); status = autoStatus; }
  MqttHa::publishText("ble/autopoll/status", status);
}
static void invalidateAuto() {
  if (bleAuto.active()) finishAuto("cancelled");
  bleAuto.invalidate(Mono::now());
  autoPrestart.clear();
}
static bool manualPending() {
  std::lock_guard<std::mutex> lk(mtx);
  return flagPollNow || pendingMqttRequestId.length() ||
         job.state == "pending" || job.state == "running";
}
void observeBleWindow(const String& mac, bool seen, uint64_t now) {
  if (!mac.equalsIgnoreCase(cfg.bleMac) || isPaused()) return;
  if (const char* blocked=autoConfigBlock()) { invalidateAuto(); setAutoStatus(blocked); return; }
  if (manualPending()) { invalidateAuto(); setAutoStatus("manual_busy"); return; }
  if (bleAuto.active() && !bleAuto.remaining(now)) { finishAuto("timeout"); return; }
  if (bleAuto.observe(seen, now)) {
    autoFirstVoltagePublished = false;
    autoPrestart.clear();
    autoDtcAttempted = false;
    setAutoStatus("running");
  }
}
static void runBleAuto() {
  const auto now = Mono::now();
  if (const char* blocked=autoConfigBlock()) { finishAuto(blocked); return; }
  if (!bleAuto.remaining(now)) { finishAuto("timeout"); return; }
  if (!bleAuto.takeGrant(now)) return; // each attempt needs a new positive scan
  size_t enabled = 0;
  bool hasRpm=false;
  for (const auto& p : profile.pids) if (p.enabled) { ++enabled; hasRpm |= isRpmCommand(p.cmd); }
  if (!enabled) { finishAuto("empty_profile"); return; }
  if (!hasRpm) { finishAuto("blocked_config_no_rpm"); return; }
  setAutoStatus("reading");
  if (ElmBle::connected()) ElmBle::disconnect();
  elmReady = false;
  autoStopReason = nullptr;
  autoRunningConfirmed = false;
  autoWaitingReason = "waiting_rpm";
  autoExecuting = true;
  forcePoll = false;
  { std::lock_guard<std::mutex> lk(mtx); lastVoltage = NAN; }
  pollDue();
  autoExecuting = false;
  ElmBle::disconnect(); // even if keep_connected=true
  elmReady = false;
  nextConnectTry.set(0);
  const auto finished = Mono::now();
  size_t fresh = 0;
  for (size_t i = 0; i < profile.pids.size() && i < states.size(); ++i)
    if (profile.pids[i].enabled && states[i].lastOk.within(bleAuto.started(), finished)) ++fresh;
  if (!bleAuto.remaining(finished) || (autoStopReason && strcmp(autoStopReason,"timeout")==0)) finishAuto("timeout");
  else if (!autoStopReason && autoRunningConfirmed && fresh == enabled) finishAuto("success");
  else if (bleAuto.attemptsExhausted())
    finishAuto(autoStopReason ? autoStopReason : (autoRunningConfirmed ? "partial" : "no_engine_running"));
  else if (autoStopReason) {
    // Voltage guards abort this attempt, never the entire ignition window.
    if (strcmp(autoStopReason,"blocked_low_voltage")==0) setAutoStatus("waiting_voltage_low");
    else if (strcmp(autoStopReason,"blocked_sleep_voltage")==0) setAutoStatus("waiting_voltage_sleep");
    else if (strcmp(autoStopReason,"blocked_voltage_unknown")==0) setAutoStatus("waiting_voltage_unknown");
    else finishAuto(autoStopReason);
  } else setAutoStatus(autoRunningConfirmed ? "waiting_data" : autoWaitingReason);
}

static void pollingTransition(bool enabled) {
  startupRetry.cancel();
  if (!enabled) return;
  nextConnectTry.set(0);
  if (!startupRetryEligible()) return;
  startupRetry.arm(Mono::now());
  {
    std::lock_guard<std::mutex> lk(mtx);
    for (auto& state : states) state.lastPoll.clear();  // fresh session, even for long-interval PIDs
  }
  logf("Startup ECU retry window armed (180s, 10s between failed cycles)");
}

static volatile int pendingEnable = -1;
void requestEnabled(bool on) { pendingEnable = on ? 1 : 0; }

static void applyEnable() {
  int pe = pendingEnable;
  if (pe < 0) return;
  pendingEnable = -1;
  bool on = pe == 1;
  // Legacy auto-poll would still use ATRV. Do not allow it on the same
  // unreliable adapter registered in explicit no-ATRV mode.
  if (on && legacyBlocked()) {
    MqttHa::publishText("polling", "OFF");
    logf("Legacy polling refused for tracked/guarded adapter; use BLE auto or manual OBD button");
    return;
  }
  MqttHa::publishText("polling", on ? "ON" : "OFF");
  if (cfg.pollEnabled == on) return;
  cfg.pollEnabled = on;
  saveConfig();
  logf("%s", on ? T("Abfrage eingeschaltet", "Polling switched on") : T("Abfrage ausgeschaltet – keine Verbindung zum Auto", "Polling switched off – no connection to the car"));
  pollingTransition(on);
}

static void applyPendingConfig() {
  String js;
  {
    std::lock_guard<std::mutex> lk(mtx);
    if (pendingConfig.isEmpty()) return;
    js = pendingConfig;
    pendingConfig = "";
  }
  AppConfig before = cfg;
  JsonDocument d;
  if (deserializeJson(d, js) || !validMqttIdentityField(d.as<JsonVariantConst>())) return;
  {
    std::lock_guard<std::mutex> lk(mtx);
    configFromJson(d.as<JsonVariantConst>());
  }
  invalidateAuto();
  if (cfg.pollEnabled && legacyBlocked()) {
    cfg.pollEnabled = false;
    MqttHa::publishText("polling", "OFF");
    logf("Disabled legacy polling for tracked/guarded adapter");
  }
  saveConfig();
  logSetPersist(cfg.logPersist);
  logf("%s", T("Konfiguration gespeichert", "Configuration saved"));
  if (before.bleMac != cfg.bleMac || before.bleService != cfg.bleService ||
      before.bleNotify != cfg.bleNotify || before.bleWrite != cfg.bleWrite ||
      before.bleAddrType != cfg.bleAddrType) {
    ElmBle::disconnect();
    elmReady = false;
    nextConnectTry.set(0);
    startupRetry.cancel();
  }
  if (before.profile != cfg.profile) reloadProfile();
  if (before.pollEnabled != cfg.pollEnabled) pollingTransition(cfg.pollEnabled);
  else if (!startupRetryEligible()) startupRetry.cancel();
  if (before.deviceName != cfg.deviceName || before.lang != cfg.lang ||
      d["obd_adapters"].is<JsonArrayConst>()) MqttHa::requestDiscovery();
  // WLAN/MQTT-Änderungen werden durch Neustart aus der Web-UI wirksam
}

static bool bleOn = true;
void begin(bool bleEnabled) {
  if (cfg.pollEnabled && legacyBlocked()) {
    cfg.pollEnabled = false;
    saveConfig();
    logf("Boot safeguard: legacy polling disabled for tracked/guarded adapter");
  }
  bleOn = bleEnabled;
  if (bleOn) ElmBle::begin();
  reloadProfile();
  // reloadProfile invalidates an old session. Arm the one-time boot opportunity
  // only here, after the startup profile has actually been loaded.
  bleAuto = BleAutoSession{};
}

static void updateCache() {
  bool b = ElmBle::connected();
  int r = b ? ElmBle::rssi() : 0;
  bool m = MqttHa::connected();
  static uint32_t lastInfo = 0;
  bool info = millis() - lastInfo > 2000;   // Texte nur gelegentlich kopieren
  String nm, kd, uu;
  if (info) { lastInfo = millis(); nm = ElmBle::deviceName(); kd = ElmBle::dongleKind(); uu = ElmBle::detectedUuids(); }
  std::lock_guard<std::mutex> lk(mtx);
  cacheBle = b; cacheRssi = r; cacheMqtt = m;
  if (info) { cacheName = nm; cacheKind = kd; cacheUuids = uu; }
}

static volatile bool paused = false;
bool isPaused() { return paused || !bleOn; }
void setPausedQuiet(bool p) { paused = p; }
void setPaused(bool p) {
  paused = p;
  if (p) logf("%s", T("Abfragen pausiert (Firmware-Update)", "Polling paused (firmware update)"));
}

void loop() {
  applyEnable();
  if (!bleOn) { applyPendingConfig(); if (flagProfileReload) { flagProfileReload = false; reloadProfile(); } updateCache(); return; }
  if (paused) { invalidateAuto(); if (ElmBle::connected()) { ElmBle::disconnect(); elmReady = false; } updateCache(); return; }
  applyPendingConfig();
  if (flagProfileReload) { flagProfileReload = false; reloadProfile(); }
  const bool manual = manualPending();
  if (manual) invalidateAuto();
  runJob();
  if (!manual && bleAuto.active()) { runBleAuto(); updateCache(); return; }

  // Hauptschalter aus: keine automatische Abfrage, Dongle trennen (Test/Terminal/„Jetzt abfragen“ gehen weiter)
  if (!cfg.pollEnabled && !flagPollNow) {
    if (ElmBle::connected() && (!cfg.keepConnected || cfg.bleAutoPollEnabled)) {
      bool jobBusy;
      {
        std::lock_guard<std::mutex> lk(mtx);
        jobBusy = job.state == "pending" || job.state == "running";
      }
      if (!jobBusy && (!lastJobMs.valid || lastJobMs.elapsed(Mono::now()) > 60000)) { ElmBle::disconnect(); elmReady = false; }
    }
    updateCache();
    return;
  }

  String requestId, adapterId;
  ObdAdapterConfig target;
  {
    std::lock_guard<std::mutex> lk(mtx);
    requestId = pendingMqttRequestId;
    adapterId = pendingMqttAdapterId;
    target = pendingMqttAdapter;
  }
  const bool requested = requestId.length() > 0;
  const bool alternate = requested && adapterId != "current";
  if (flagPollNow) {
    flagPollNow = false;
    // Explicit alternate-vehicle polls must not erase the legacy profile's PID state.
    if (!alternate) {
      std::lock_guard<std::mutex> lk(mtx);
      for (auto& state : states) state.lastPoll.clear();
      nextConnectTry.set(0);
    }
  }

  MqttAdapterSession previous;
  bool targetReady = true;
  if (requested && cfg.pollEnabled) targetReady = false;
  else if (alternate) targetReady = beginAdapterSession(target, previous);

  if (requested && !targetReady) {
    forcePoll = false;
    {
      std::lock_guard<std::mutex> lk(mtx);
      pendingMqttRequestId = "";
      pendingMqttAdapterId = "";
    }
    JsonDocument d;
    d["request_id"] = requestId;
    d["adapter_id"] = adapterId;
    d["status"] = cfg.pollEnabled ? "cancelled_legacy_enabled" : "invalid_profile";
    String json;
    serializeJson(d, json);
    MqttHa::publishText("command/poll_data/result", json, false);
    if (alternate) MqttHa::publishAdapterPollResult(adapterId, json, d["status"].as<String>());
    updateCache();
    return;
  }

  // The default device is left entirely untouched by the alternate-target path.
  if (!alternate && cfg.bleMac.isEmpty()) {
    if (requested) {
      forcePoll = false;
      std::lock_guard<std::mutex> lk(mtx);
      pendingMqttRequestId = "";
      pendingMqttAdapterId = "";
    }
    updateCache();
    return;
  }

  Mono::Tick now = Mono::now();
  if (msUntilNextDue(now) == 0 && Mono::due(now, nextConnectTry.get())) {
    const Mono::Tick startedMs = Mono::now();
    if (requested) {
      mqttVoltageUnavailable = false;
      std::lock_guard<std::mutex> lk(mtx);
      lastVoltage = NAN;  // a previous reading can never satisfy a new manual request
    }
    pollDue();  // per-adapter voltage policy; then one pass through enabled profile PIDs
    if (requested) forcePoll = false;  // also disarm when pollDue returns early

    if (requested) {
      const Mono::Tick finishedMs = Mono::now();
      const Mono::Tick elapsed = finishedMs - startedMs;
      size_t enabled = 0, fresh = 0;
      const float volts = lastVoltage;
      const String err = lastError;
      JsonDocument d;
      d["request_id"] = requestId;
      d["adapter_id"] = adapterId;
      d["metrics"] = "full";
      d["profile_id"] = alternate ? target.profileId : cfg.profile;
      if (alternate) {
        d["vehicle_id"] = target.vehicleId;
        d["protocol"] = target.protocol;
        d["voltage_mode"] = target.voltageMode;
      }
      d["duration_ms"] = elapsed;
      JsonObject values = d["values"].to<JsonObject>();
      for (size_t i = 0; i < profile.pids.size() && i < states.size(); i++) {
        if (!profile.pids[i].enabled) continue;
        ++enabled;
        if (states[i].lastOk.within(startedMs, finishedMs)) {
          ++fresh;
          values[profile.pids[i].id] = states[i].value;
        }
      }
      d["pids_enabled"] = enabled;
      d["pids_fresh"] = fresh;
      if (!isnan(volts)) d["voltage_12v"] = volts;
      if (err.length()) d["last_error"] = err.substring(0, 120);
      d["status"] = mqttVoltageUnavailable ? "blocked_voltage_unknown"
                    : ((!isnan(volts) && cfg.minVoltage > 0 && volts < cfg.minVoltage)
                       ? "blocked_low_voltage"
                       : (enabled > 0 && fresh == enabled ? "success"
                          : (fresh > 0 ? "partial" : "no_ecu_response")));
      String payload;
      serializeJson(d, payload);
      // PubSubClient uses a 1536 B packet buffer; per-PID retained topics still
      // contain data when the optional inline snapshot is too large.
      if (payload.length() > 1200) {
        d.remove("values");
        d["values_omitted"] = true;
        payload = "";
        serializeJson(d, payload);
      }
      endAdapterSession(previous);
      {
        std::lock_guard<std::mutex> lk(mtx);
        pendingMqttRequestId = "";
        pendingMqttAdapterId = "";
      }
      MqttHa::publishText("command/poll_data/result", payload, false);
      if (alternate) MqttHa::publishAdapterPollResult(adapterId, payload, d["status"].as<String>());
    }
  }
  // Never leave an alternate profile or MAC in effect even after an early skip.
  if (previous.active) endAdapterSession(previous);
  if (ElmBle::connected() && !cfg.keepConnected && msUntilNextDue(Mono::now()) > 20000) {
    bool jobBusy;
    {
      std::lock_guard<std::mutex> lk(mtx);
      jobBusy = job.state == "pending" || job.state == "running";
    }
    if (!jobBusy && (!lastJobMs.valid || lastJobMs.elapsed(Mono::now()) > 60000)) {
      ElmBle::disconnect();   // Dongle darf schlafen
      elmReady = false;
    }
  }
  updateCache();
}

void statusJson(JsonDocument& d) {
  std::lock_guard<std::mutex> lk(mtx);
  Mono::Tick now = Mono::now();
  d["fw"] = FW_VERSION;
  d["fs_mounted"] = fsMounted();   // false means configuration was not loaded; no destructive auto-format
  d["uptime"] = now / 1000;
  d["heap"] = ESP.getFreeHeap();
  d["heap_min"] = ESP.getMinFreeHeap();
  d["heap_block"] = ESP.getMaxAllocHeap();
  d["fs_used"] = LittleFS.usedBytes();
  d["fs_total"] = LittleFS.totalBytes();
  d["wifi"]["connected"] = WiFi.status() == WL_CONNECTED;
  d["wifi"]["ssid"] = WiFi.SSID();
  d["wifi"]["ip"] = WiFi.localIP().toString();
  d["wifi"]["rssi"] = WiFi.RSSI();
  d["wifi"]["gw"] = WiFi.gatewayIP().toString();
  d["wifi"]["mask"] = WiFi.subnetMask().toString();
  d["wifi"]["dns"] = WiFi.dnsIP(0).toString();
  d["wifi"]["ip_mode"] = g_ipFallback ? "fallback" : cfg.ipMode;
  d["mqtt"] = cacheMqtt;
  d["ble"]["connected"] = cacheBle;
  d["ble"]["mac"] = cfg.bleMac;
  d["ble"]["rssi"] = cacheRssi;
  d["ble"]["uuids"] = cacheUuids;
  d["ble"]["name"] = cacheName;
  d["ble"]["kind"] = cacheKind;
  d["ble"]["elm"] = elmVersion;
  d["ble"]["slow_params"] = ElmBle::relaxedParams();
  d["ble"]["drops"] = ElmBle::dropCount();
  d["hang_step"] = Watchdog::hangStep();
  if (timeValid()) {
    time_t tnow = time(nullptr);
    struct tm tmv;
    localtime_r(&tnow, &tmv);
    char tb[32];
    strftime(tb, sizeof(tb), "%d.%m.%Y %H:%M:%S %Z", &tmv);
    d["time"] = tb;
  }
  d["ble"]["last_ok_s"] = lastConnectOk.ageSeconds(now);
  d["ble"]["next_try_s"] = Mono::remaining(now, nextConnectTry.get()) / 1000ULL;
  if (!isnan(lastVoltage)) d["voltage"] = lastVoltage;
  d["car_asleep"] = cfg.sleepVoltage > 0 && carAsleep;
  d["poll_enabled"] = cfg.pollEnabled;
  d["ble_autopoll_enabled"] = cfg.bleAutoPollEnabled;
  d["ble_autopoll_status"] = autoStatus;
  const auto debugRemaining = Mono::remaining(now, debugUntil.get());
  d["debug_min"] = debugRemaining ? debugRemaining / 60000ULL + 1 : 0;
  d["profile"] = cfg.profile;
  d["profile_name"] = profile.name;
  d["last_error"] = lastError;
  d["cycles"] = pollCycles;
  JsonArray arr = d["pids"].to<JsonArray>();
  for (size_t i = 0; i < profile.pids.size() && i < states.size(); i++) {
    const PidDef& p = profile.pids[i];
    const PidState& s = states[i];
    JsonObject o = arr.add<JsonObject>();
    o["id"] = p.id; o["name"] = p.name; o["unit"] = p.unit; o["enabled"] = p.enabled;
    if (!isnan(s.value)) o["value"] = serialized(String(s.value, p.precision));
    o["age_s"] = s.lastOk.ageSeconds(now);
    o["next_s"] = s.lastPoll.remaining(now, Mono::seconds(p.interval)) / 1000ULL;
    o["error"] = s.err;
  }
  JsonArray lg = d["log"].to<JsonArray>();
  logToJson(lg);
}

}  // namespace Poller

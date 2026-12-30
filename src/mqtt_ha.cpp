#include "mqtt_ha.h"
#include "dtc_monitor.h"
#include "mqtt_identity.h"
#include <esp_system.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include <esp_system.h>
#include <cstring>
#include <LittleFS.h>
#include "config.h"
#include "log.h"
#include "i18n.h"
#include "poller.h"
#include "poll_command_guard.h"
#include "obd_adapter_registry.h"
#include "ble_presence.h"

namespace MqttHa {

static WiFiClient net;
static PubSubClient mqtt(net);
static uint32_t lastTry = 0;
static bool discoveryPending = true;
static std::vector<String> announced;   // bereits per Discovery angelegte Sensor-IDs
static std::vector<String> announcedBle; // persisted to permit cleanup after restart
static const char* bleDiscoveryCache = "/ble_ha_discovery_ids.json";
static String lastPollRequestId;  // bounded duplicate guard; stale commands rejected by timestamp
static String pendingPollAckJson; // publish only AFTER PubSubClient::loop() callback returns
static String vehicleContext;     // only set while a non-default adapter is polled
static String buttonSessionNonce; // random per broker connection; no retained PRESS replay on reconnect
static String pendingButtonAdapterId, pendingButtonOutcome, pendingButtonRequestId;
static std::vector<String> announcedAdapters;
static std::vector<String> subscribedButtonIds; // avoid duplicate subscriptions within one connection
static const char* adapterDiscoveryCache = "/obd_ha_discovery_ids.json";

static void loadAnnouncedBle() {
  File f = LittleFS.open(bleDiscoveryCache, "r");
  if (!f) return;
  JsonDocument d;
  if (!deserializeJson(d, f) && d.is<JsonArray>()) {
    for (JsonVariantConst id : d.as<JsonArrayConst>()) {
      if (!id.is<const char*>()) continue;
      String value = id.as<String>();
      if (validProfileName(value) && announcedBle.size() < 8) announcedBle.push_back(value);
    }
  }
  f.close();
}

static void saveAnnouncedBle(const std::vector<String>& next) {
  if (announcedBle == next) return; // avoid repeated flash writes on reconnect
  JsonDocument d;
  JsonArray arr = d.to<JsonArray>();
  for (const String& id : next) arr.add(id);
  File f = LittleFS.open(bleDiscoveryCache, "w");
  if (!f) return;
  serializeJson(d, f);
  f.close();
}

static void loadAnnouncedAdapters() {
  File f = LittleFS.open(adapterDiscoveryCache, "r");
  if (!f) return;
  JsonDocument d;
  if (!deserializeJson(d, f) && d.is<JsonArray>()) {
    for (JsonVariantConst x : d.as<JsonArrayConst>()) {
      if (!x.is<const char*>()) continue;
      String id = x.as<String>();
      if (ObdAdapterRegistry::validId(id.c_str()) && announcedAdapters.size() < 4)
        announcedAdapters.push_back(id);
    }
  }
  f.close();
}

static void saveAnnouncedAdapters(const std::vector<String>& ids) {
  if (announcedAdapters == ids) return;
  JsonDocument d;
  JsonArray list = d.to<JsonArray>();
  for (const auto& id : ids) list.add(id);
  File f = LittleFS.open(adapterDiscoveryCache, "w");
  if (!f) return;
  serializeJson(d, f);
  f.close();
}

// Resolved once before MQTT connects; config changes cannot change the
// namespace of an already running session. Reboot applies an explicit migration.
static String activeDeviceId;
String deviceId() { return activeDeviceId; }

static String topic(const String& sub) { return cfg.mqttBase + "/" + sub; }
static String telemetryTopic(const String& sub) {
  return topic(vehicleContext.length() ? "vehicles/" + vehicleContext + "/" + sub : sub);
}
void setVehicleContext(const String& adapterId) { vehicleContext = adapterId; }

static void addDevice(JsonDocument& d) {
  JsonObject dev = d["device"].to<JsonObject>();
  dev["identifiers"][0] = deviceId();
  dev["name"] = cfg.deviceName;
  dev["model"] = profile.model.length() ? profile.model : String("OBD2 BLE Bridge");
  dev["manufacturer"] = "OBD2MQTT (ESP32)";
  dev["sw_version"] = FW_VERSION;
  dev["configuration_url"] = "http://" + WiFi.localIP().toString() + "/";
  JsonArray av = d["availability"].to<JsonArray>();
  av.add<JsonObject>()["topic"] = topic("status");
}

static bool publishConfig(const String& component, const String& objId, JsonDocument& d) {
  String t = cfg.haPrefix + "/" + component + "/" + deviceId() + "/" + objId + "/config";
  String payload;
  if (!d.isNull()) {
    d["unique_id"] = deviceId() + "_" + objId;
    addDevice(d);
    serializeJson(d, payload);
  }
  return mqtt.publish(t.c_str(), payload.c_str(), true);   // leerer Payload = Entität entfernen
}

// <base>/profile = Anzeigename, <base>/profile/attributes = Details (JSON)
void publishProfile() {
  if (!mqtt.connected()) return;
  mqtt.publish(topic("profile").c_str(), (profile.name.length() ? profile.name : cfg.profile).c_str(), true);
  JsonDocument a;
  a["id"] = cfg.profile;
  a["name"] = profile.name;
  a["model"] = profile.model;
  if (profile.batteryKwh > 0) a["battery_kwh"] = profile.batteryKwh;
  if (profile.consumption > 0) a["consumption_kwh_100km"] = profile.consumption;
  JsonArray en = a["active_pids"].to<JsonArray>();
  for (auto& p : profile.pids) if (p.enabled) en.add(p.id);
  a["firmware"] = FW_VERSION;
  String s;
  serializeJson(a, s);
  mqtt.publish(topic("profile/attributes").c_str(), s.c_str(), true);
}

static void sendDiscovery() {
  std::vector<String> now;
  for (auto& p : profile.pids) {
    JsonDocument d;
    if (p.enabled) {
      d["name"] = p.name;
      d["state_topic"] = topic(p.id);
      if (p.unit.length()) d["unit_of_measurement"] = p.unit;
      if (p.deviceClass.length()) d["device_class"] = p.deviceClass;
      if (p.stateClass.length()) d["state_class"] = p.stateClass;
      if (p.icon.length()) d["icon"] = p.icon;
      d["suggested_display_precision"] = p.precision;
      now.push_back(p.id);
    }
    publishConfig("sensor", p.id, d);
  }
  // Entfernte PIDs aus HA löschen
  for (auto& old : announced) {
    bool still = false;
    for (auto& n : now) if (n == old) still = true;
    bool inProfile = false;
    for (auto& p : profile.pids) if (p.id == old) inProfile = true;
    if (!still && !inProfile) { JsonDocument empty; publishConfig("sensor", old, empty); }
  }
  announced = now;

  { // Hide invalid legacy battery-voltage telemetry for the same no-ATRV dongle.
    bool suppress = false;
    if (!cfg.pollEnabled) for (const auto& a : cfg.obdAdapters)
      if (a.enabled && a.mac == cfg.bleMac && a.voltageMode == "ignore") suppress = true;
    JsonDocument d;
    if (!suppress) {
      d["name"] = T("12V Bordnetz", "12V battery");
      d["state_topic"] = topic("voltage_12v");
      d["unit_of_measurement"] = "V";
      d["device_class"] = "voltage";
      d["state_class"] = "measurement";
      d["suggested_display_precision"] = 1;
    }
    publishConfig("sensor", "voltage_12v", d);
    if (suppress) mqtt.publish(topic("voltage_12v").c_str(), "", true); // purge stale retained reading
    // Separate historical samples, with the classification attached to the same MQTT payload.
    const char* ids[] = {"voltage_first_contact", "voltage_engine_off", "voltage_engine_running"};
    const char* names[] = {T("12V Erstkontakt", "12V first contact"),
                           T("12V Motor aus (RPM 0 / NO DATA)", "12V engine off (RPM 0 / NO DATA)"),
                           T("12V Motor dreht", "12V engine running (RPM positive)")};
    for (size_t i = 0; i < 3; ++i) {
      JsonDocument sample;
      if (!suppress && cfg.bleAutoPollEnabled) {
        sample["name"] = names[i];
        sample["state_topic"] = topic(ids[i]);
        sample["value_template"] = "{{ value_json.voltage }}";
        sample["json_attributes_topic"] = topic(ids[i]);
        sample["unit_of_measurement"] = "V";
        sample["device_class"] = "voltage";
        sample["state_class"] = "measurement";
        sample["suggested_display_precision"] = 1;
      }
      publishConfig("sensor", ids[i], sample);
      if (suppress) mqtt.publish(topic(ids[i]).c_str(), "", true);
    }
  }
  { // Expose the local auto-session decision, including configuration blocks.
    JsonDocument d;
    if (cfg.bleAutoPollEnabled) {
      d["name"]="BLE auto-poll status";
      d["state_topic"]=topic("ble/autopoll/status");
      d["entity_category"]="diagnostic";
      d["icon"]="mdi:bluetooth-connect";
    }
    publishConfig("sensor","ble_autopoll_status",d);
  }
  { // Nissan CAN DTC diagnostics, same MQTT device identity.
    for (size_t i=0;i<3;++i) {
      String category=DtcMonitor::categories()[i];
      JsonDocument d;
      if (DtcMonitor::enabled()) {
        d["name"]="DTC "+category;
        d["state_topic"]=topic("dtc/"+category);
        d["value_template"]="{{ value_json.count if value_json.status == 'ok' else value_json.status }}";
        d["json_attributes_topic"]=topic("dtc/"+category);
        d["entity_category"]="diagnostic";
      }
      publishConfig("sensor","dtc_"+category,d);
    }
    JsonDocument d;
    if (DtcMonitor::enabled()) {
      d["name"]="DTC last new";
      d["state_topic"]=topic("dtc/last_new");
      d["value_template"]="{{ value_json.codes | join(', ') if value_json.count <= 30 else value_json.code ~ ' (+' ~ (value_json.count - 1) ~ ')' }}";
      d["json_attributes_topic"]=topic("dtc/last_new");
      d["entity_category"]="diagnostic";
    }
    publishConfig("sensor","dtc_last_new",d);
  }
  { // Dongle erreichbar
    JsonDocument d;
    d["name"] = T("OBD-Dongle verbunden", "OBD dongle connected");
    d["state_topic"] = topic("car");
    d["payload_on"] = "online";
    d["payload_off"] = "offline";
    d["device_class"] = "connectivity";
    publishConfig("binary_sensor", "car", d);
  }
  if (cfg.sleepVoltage > 0) { // Auto wach (12V über Schwelle = DC/DC-Wandler aktiv)
    JsonDocument d;
    d["name"] = T("Auto wach", "Car awake");
    d["state_topic"] = topic("car_awake");
    d["icon"] = "mdi:car-electric";
    publishConfig("binary_sensor", "car_awake", d);
  } else { JsonDocument empty; publishConfig("binary_sensor", "car_awake", empty); }
  if (cfg.lowBattVoltage > 0) { // 12V-Warnung
    JsonDocument d;
    d["name"] = T("12V niedrig", "12V low");
    d["state_topic"] = topic("battery_low");
    d["device_class"] = "battery";   // ON = niedrig
    publishConfig("binary_sensor", "battery_low", d);
  } else { JsonDocument empty; publishConfig("binary_sensor", "battery_low", empty); }
  { // Hauptschalter Abfrage
    JsonDocument d;
    d["name"] = T("Automatische Abfrage (alt)", "Auto polling (legacy)");
    d["state_topic"] = topic("polling");
    d["command_topic"] = topic("polling/set");
    d["payload_on"] = "ON";
    d["payload_off"] = "OFF";
    d["icon"] = "mdi:car-connected";
    d["entity_category"] = "config";
    publishConfig("switch", "polling", d);
  }
  mqtt.publish(topic("polling").c_str(), cfg.pollEnabled ? "ON" : "OFF", true);
  // Per-adapter, one-shot controls live on the same bridge device in Home Assistant.
  // The command topic includes a random token regenerated on every MQTT reconnect:
  // a retained PRESS from any previous session is never subscribed to again.
  std::vector<String> activeAdapters;
  bool adaptersOk = true;
  for (const auto& a : cfg.obdAdapters) {
    if (!a.enabled) continue;
    activeAdapters.push_back(a.id);
    String press = topic("vehicles/" + a.id + "/poll/press/" + buttonSessionNonce);
    bool subscribed = false;
    for (const auto& id : subscribedButtonIds) if (id == a.id) subscribed = true;
    if (!subscribed && buttonSessionNonce.length()) {
      bool ok = mqtt.subscribe(press.c_str(), 1);
      adaptersOk = ok && adaptersOk;
      if (ok) subscribedButtonIds.push_back(a.id);
    }
    JsonDocument button;
    button["name"] = "Read OBD " + a.id;
    button["command_topic"] = press;
    button["payload_press"] = "PRESS";
    button["icon"] = "mdi:car-connected";
    adaptersOk = publishConfig("button", "obd_" + a.id + "_poll", button) && adaptersOk;

    JsonDocument state;
    state["name"] = "Last OBD read " + a.id;
    state["state_topic"] = topic("vehicles/" + a.id + "/poll_status");
    state["json_attributes_topic"] = topic("vehicles/" + a.id + "/poll_result");
    state["entity_category"] = "diagnostic";
    state["icon"] = "mdi:car-info";
    adaptersOk = publishConfig("sensor", "obd_" + a.id + "_poll_status", state) && adaptersOk;
  }
  for (const auto& old : announcedAdapters) {
    bool exists = false;
    for (const auto& id : activeAdapters) if (old == id) exists = true;
    if (exists) continue;
    JsonDocument emptyButton, emptyStatus;
    adaptersOk = publishConfig("button", "obd_" + old + "_poll", emptyButton) && adaptersOk;
    adaptersOk = publishConfig("sensor", "obd_" + old + "_poll_status", emptyStatus) && adaptersOk;
    adaptersOk = mqtt.publish(topic("vehicles/" + old + "/poll_status").c_str(), "", true) && adaptersOk;
    adaptersOk = mqtt.publish(topic("vehicles/" + old + "/poll_result").c_str(), "", true) && adaptersOk;
  }
  if (adaptersOk) {
    saveAnnouncedAdapters(activeAdapters);
    announcedAdapters = activeAdapters;
  } else logf("OBD adapters MQTT Discovery incomplete; will retry after reconnect");
  { // BLE-Signal
    JsonDocument d;
    d["name"] = "BLE Signal";
    d["state_topic"] = topic("ble_rssi");
    d["unit_of_measurement"] = "dBm";
    d["device_class"] = "signal_strength";
    d["entity_category"] = "diagnostic";
    publishConfig("sensor", "ble_rssi", d);
  }
  { // Letzter Fehler – aktuellen Stand sofort veröffentlichen (überschreibt alten retained Wert)
    String le = Poller::lastErrorText();
    mqtt.publish(topic("last_error").c_str(), le.length() ? le.c_str() : T("keiner", "none"), true);
  }
  { // Letzter Fehler
    JsonDocument d;
    d["name"] = T("Letzter Fehler", "Last error");
    d["state_topic"] = topic("last_error");
    d["entity_category"] = "diagnostic";
    d["icon"] = "mdi:alert-circle-outline";
    publishConfig("sensor", "last_error", d);
  }
  { // Aktives Fahrzeugprofil (Name als Wert, Details als Attribute)
    JsonDocument d;
    d["name"] = T("Fahrzeugprofil", "Vehicle profile");
    d["state_topic"] = topic("profile");
    d["json_attributes_topic"] = topic("profile/attributes");
    d["entity_category"] = "diagnostic";
    d["icon"] = "mdi:car-info";
    publishConfig("sensor", "profile", d);
  }
  // BLE Presence: tri-state sensor avoids mistaking UNKNOWN for NOT_IN_RANGE.
  // One bridge device, independent entities per configured observed BLE device.
  std::vector<String> currentBle;
  bool bleDiscoveryOk = true;
  if (cfg.blePresenceEnabled) {
    for (const auto& b : cfg.blePresenceDevices) {
      currentBle.push_back(b.id);
      JsonDocument state;
      state["name"] = b.name + " BLE presence";
      state["state_topic"] = topic("ble/" + b.id + "/state");
      state["icon"] = "mdi:bluetooth";
      bleDiscoveryOk = publishConfig("sensor", "ble_" + b.id + "_state", state) && bleDiscoveryOk;
      JsonDocument rssi;
      rssi["name"] = b.name + " BLE RSSI";
      rssi["state_topic"] = topic("ble/" + b.id + "/rssi");
      rssi["unit_of_measurement"] = "dBm";
      rssi["device_class"] = "signal_strength";
      rssi["entity_category"] = "diagnostic";
      bleDiscoveryOk = publishConfig("sensor", "ble_" + b.id + "_rssi", rssi) && bleDiscoveryOk;
    }
  }
  for (const auto& old : announcedBle) {
    bool found = false;
    for (const auto& id : currentBle) if (id == old) { found = true; break; }
    if (!found) {
      JsonDocument empty1, empty2;
      bleDiscoveryOk = publishConfig("sensor", "ble_" + old + "_state", empty1) && bleDiscoveryOk;
      bleDiscoveryOk = publishConfig("sensor", "ble_" + old + "_rssi", empty2) && bleDiscoveryOk;
      // Retained data from removed IDs must not be mistaken for live observations.
      bleDiscoveryOk = mqtt.publish(topic("ble/" + old + "/state").c_str(), "", true) && bleDiscoveryOk;
      bleDiscoveryOk = mqtt.publish(topic("ble/" + old + "/rssi").c_str(), "", true) && bleDiscoveryOk;
      bleDiscoveryOk = mqtt.publish(topic("ble/" + old + "/last_seen_epoch").c_str(), "", true) && bleDiscoveryOk;
    }
  }
  if (bleDiscoveryOk) {
    saveAnnouncedBle(currentBle);
    announcedBle = currentBle;
  } else {
    logf("BLE discovery: MQTT publication failed, retained IDs left for retry after reconnect");
  }
  BlePresence::publishAll();
  Poller::publishBleAutoStatus();
  { JsonDocument empty; publishConfig("update", "firmware", empty); }   // Update-Entität aus 0.3.23 wieder entfernen
  publishProfile();
  logf(T("MQTT Discovery gesendet (%u PIDs aktiv)", "MQTT discovery sent (%u PIDs active)"), (unsigned)now.size());
}

// M2a: restricted public on-demand command, NOT yet multi-adapter or multi-metric.
static bool validPollId(const String& id) {
  return PollCommandGuard::validRequestId(id.c_str(), id.length());
}

static void publishPollAck(const String& id, const String& status) {
  JsonDocument d;
  if (validPollId(id)) d["request_id"] = id;
  d["status"] = status;
  String out;
  serializeJson(d, out);
  // PubSubClient reuses the inbound packet buffer; do not publish from its callback.
  pendingPollAckJson = out;
}

static void onMessage(char* t, byte* payload, unsigned int len) {
  const String incomingTopic(t);
  // Native HA MQTT button: one-shot poll for the registered adapter.
  // Never rely on HA scripting or on the legacy continuous Polling switch.
  // A per-connection nonce in the topic prevents old retained PRESS replay.
  for (const auto& a : cfg.obdAdapters) {
    if (!a.enabled || buttonSessionNonce.isEmpty()) continue;
    if (incomingTopic != topic("vehicles/" + a.id + "/poll/press/" + buttonSessionNonce)) continue;
    if (len != 5 || memcmp(payload, "PRESS", 5) != 0) return;
    String id = "ui_" + a.id + "_" + String((unsigned long)time(nullptr)) + "_" +
                String((unsigned long)(millis() % 1000000UL));
    String outcome = Poller::requestMqttPoll(id, a.id);
    // Publish only after PubSubClient's message callback exits.
    pendingButtonAdapterId = a.id;
    pendingButtonOutcome = outcome;
    pendingButtonRequestId = id;
    return;
  }
  if (incomingTopic == topic("command/poll_data")) {
    if (len == 0 || len > 384) { publishPollAck("", "invalid_size"); return; }
    JsonDocument d;
    if (deserializeJson(d, payload, len) || !d.is<JsonObject>()) {
      publishPollAck("", "invalid_json");
      return;
    }
    const String id = d["request_id"] | "";
    if (!validPollId(id)) { publishPollAck("", "invalid_request_id"); return; }
    // Explicit intent. M2b resolves adapter_id to a saved BLE + ECU profile mapping.
    // Only full-profile, one-shot queries are supported; no user-supplied AT commands.
    const String adapter = d["adapter_id"] | "";
    const String metrics = d["metrics"] | "";
    if ((adapter != "current" && !ObdAdapterRegistry::validId(adapter.c_str())) ||
        metrics != "full" || !d["force"].is<bool>() ||
        !d["force"].as<bool>()) { publishPollAck(id, "unsupported_scope"); return; }
    // Non-retained commands are required; an absolute time-to-live also rejects
    // old commands replayed at reconnect/reboot (PubSubClient does not expose retain).
    time_t now = time(nullptr);
    int64_t issued = d["issued_at"].as<int64_t>();
    if (!PollCommandGuard::freshTimestamp((int64_t)now, issued)) {
      publishPollAck(id, "expired_or_clock_unsynced");
      return;
    }
    if (lastPollRequestId == id) { publishPollAck(id, "duplicate"); return; }
    const String outcome = Poller::requestMqttPoll(id, adapter);
    if (outcome != "accepted") { publishPollAck(id, outcome); return; }
    lastPollRequestId = id;
    publishPollAck(id, "accepted");
    return;
  }
  String tp(t), v;
  for (unsigned i = 0; i < len && i < 16; i++) v += (char)payload[i];
  v.trim();
  v.toUpperCase();
  if (tp == topic("polling/set")) {
    bool on = v == "ON" || v == "1" || v == "TRUE";
    if (on || v == "OFF" || v == "0" || v == "FALSE") Poller::requestEnabled(on);
  }
}

void begin() {
  uint8_t mac[6] = {};
  // Read the default STA MAC even in setup AP mode, before any STA connection.
  // This is the same address used by the legacy WiFi.macAddress() path.
  const char* configured = cfg.mqttDeviceId.length() ? cfg.mqttDeviceId.c_str() : nullptr;
  const bool macOk = configured || esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK;
  char id[16];
  if (macOk && MqttIdentity::resolve(configured, mac, id)) {
    activeDeviceId = id;
    cfg.mqttDeviceId = activeDeviceId;
    logf("MQTT device identity: %s", id);
  } else {
    logf("Invalid MQTT device identity: MQTT disabled until configuration repaired");
  }
  loadAnnouncedBle();
  loadAnnouncedAdapters();
  mqtt.setCallback(onMessage);
  mqtt.setBufferSize(1536);
  mqtt.setKeepAlive(30);
}

bool connected() { return mqtt.connected(); }
void requestDiscovery() { discoveryPending = true; }

void loop() {
  if (activeDeviceId.isEmpty() || cfg.mqttHost.isEmpty() || WiFi.status() != WL_CONNECTED) return;
  if (!mqtt.connected()) {
    if (millis() - lastTry < 10000 && lastTry) return;
    lastTry = millis();
    mqtt.setServer(cfg.mqttHost.c_str(), cfg.mqttPort);
    String will = topic("status");
    bool ok = mqtt.connect(deviceId().c_str(),
                           cfg.mqttUser.length() ? cfg.mqttUser.c_str() : nullptr,
                           cfg.mqttPass.length() ? cfg.mqttPass.c_str() : nullptr,
                           will.c_str(), 1, true, "offline");
    if (!ok) { logf(T("MQTT-Verbindung fehlgeschlagen (rc=%d)", "MQTT connection failed (rc=%d)"), mqtt.state()); return; }
    logf(T("MQTT verbunden mit %s:%u", "MQTT connected to %s:%u"), cfg.mqttHost.c_str(), cfg.mqttPort);
    mqtt.publish(will.c_str(), "online", true);
    mqtt.subscribe(topic("polling/set").c_str());
    mqtt.subscribe(topic("command/poll_data").c_str(), 1);
    uint32_t nonce = esp_random();
    buttonSessionNonce = String((unsigned long)nonce, HEX) + String((unsigned long)millis(), HEX);
    subscribedButtonIds.clear();
    discoveryPending = true;
  }
  if (discoveryPending) { discoveryPending = false; sendDiscovery(); }
  mqtt.loop();
  if (pendingButtonAdapterId.length() && mqtt.connected()) {
    String adapter = pendingButtonAdapterId, outcome = pendingButtonOutcome;
    String id = pendingButtonRequestId;
    pendingButtonAdapterId = "";
    pendingButtonOutcome = "";
    pendingButtonRequestId = "";
    if (outcome != "accepted") {
      JsonDocument d;
      d["request_id"] = id;
      d["adapter_id"] = adapter;
      d["status"] = outcome;
      d["source"] = "mqtt_button";
      if (time(nullptr) > 0) d["reported_at"] = (int64_t)time(nullptr);
      String json;
      serializeJson(d, json);
      publishAdapterPollResult(adapter, json, outcome);
    }
  }
  if (pendingPollAckJson.length() && mqtt.connected()) {
    String ack = pendingPollAckJson;
    pendingPollAckJson = "";
    mqtt.publish(topic("command/poll_data/ack").c_str(), ack.c_str(), false);
  }
}

void publishAdapterPollResult(const String& adapterId, const String& payload, const String& status) {
  if (!mqtt.connected() || !ObdAdapterRegistry::validId(adapterId.c_str())) return;
  // Last completed/rejected attempt, not a live vehicle connection indicator.
  String state = topic("vehicles/" + adapterId + "/poll_status");
  String result = topic("vehicles/" + adapterId + "/poll_result");
  mqtt.publish(result.c_str(), payload.c_str(), true);
  mqtt.publish(state.c_str(), status.c_str(), true);
}

void publishValue(const String& id, double v, int precision) {
  if (!mqtt.connected()) return;
  mqtt.publish(telemetryTopic(id).c_str(), String(v, precision).c_str(), true);
}

bool publishText(const String& sub, const String& v, bool retain) {
  return mqtt.connected() && mqtt.publish(telemetryTopic(sub).c_str(), v.c_str(), retain);
}

}  // namespace MqttHa

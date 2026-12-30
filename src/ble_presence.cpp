#include "ble_presence.h"
#include "monotonic_time.h"
#include "ble_presence_state.h"
#include <vector>
#include <time.h>
#include "config.h"
#include "elm_ble.h"
#include "log.h"
#include "mqtt_ha.h"
#include "poller.h"

// All state changes and MQTT writes run in the main Arduino loop task.
// NimBLE callbacks never touch this registry or the MQTT client.
namespace BlePresence {
namespace {
constexpr uint32_t kScanDurationMs = 4000;
constexpr uint32_t kScanPeriodMs = 30000;
constexpr uint32_t kFastScanPeriodMs = 5000;
constexpr uint8_t kMissedWindows = 3;
constexpr uint8_t kFastMissedWindows = 18; // preserve ~90 s absence hysteresis

struct Observation {
  String id, mac, name;
  Tracker tracker;
  int rssi = 0;             // zero = not measured (never sent as a dBm sample)
  Mono::Stamp lastRssiPublish, lastSeenPublish;
  int publishedRssi = 0;
};

std::vector<Observation> devices;
bool enabled = false;
Mono::Tick nextScanAt = 0;
Mono::Stamp lastConfigCheck;

void publishState(const Observation& d) {
  MqttHa::publishText("ble/" + d.id + "/state", stateText(d.tracker.state));
}

void publishRssi(const Observation& d) {
  MqttHa::publishText("ble/" + d.id + "/rssi",
                      d.tracker.state == State::InRange && d.rssi < 0 ? String(d.rssi) : String("unknown"));
}

void transition(Observation& d, State from, Mono::Tick now) {
  State to = d.tracker.state;
  if (from == to) return;
  publishState(d);
  publishRssi(d);
  // UNKNOWN after boot, scan pause or restart is not a movement event.
  if (from == State::Unknown || to == State::Unknown) return;
  JsonDocument evt;
  evt["id"] = d.id;
  evt["from"] = stateText(from);
  evt["to"] = stateText(to);
  evt["uptime_ms"] = now;
  String json;
  serializeJson(evt, json);
  MqttHa::publishText("ble/events", json, false);
}

bool sameConfig() {
  if (enabled != cfg.blePresenceEnabled) return false;
  const size_t count = cfg.blePresenceEnabled ? cfg.blePresenceDevices.size() : 0;
  if (devices.size() != count) return false;
  for (size_t i = 0; i < count; ++i)
    if (devices[i].id != cfg.blePresenceDevices[i].id ||
        devices[i].mac != cfg.blePresenceDevices[i].mac ||
        devices[i].name != cfg.blePresenceDevices[i].name) return false;
  return true;
}

void syncConfig() {
  if (sameConfig()) return;
  ElmBle::stopPresenceScan();
  std::vector<Observation> updated;
  if (cfg.blePresenceEnabled) {
    updated.reserve(cfg.blePresenceDevices.size());
    for (const auto& d : cfg.blePresenceDevices) {
      Observation o;
      o.id = d.id;
      o.mac = d.mac;
      o.name = d.name;
      for (const auto& previous : devices) {
        if (previous.id == o.id && previous.mac == o.mac) {
          o = previous;
          o.name = d.name;
          break;
        }
      }
      updated.push_back(o);
    }
  }
  devices.swap(updated);
  enabled = cfg.blePresenceEnabled;
  nextScanAt = 0;
  MqttHa::requestDiscovery();
  publishAll();
}

void processWindow(const std::vector<ElmBle::ScanEntry>& seen, Mono::Tick now) {
  for (auto& d : devices) {
    const ElmBle::ScanEntry* match = nullptr;
    for (const auto& e : seen)
      if (e.mac.equalsIgnoreCase(d.mac)) { match = &e; break; }

    // A saturated result buffer cannot establish absence.
    if (!match && seen.size() >= 64) continue;
    Poller::observeBleWindow(d.mac, match != nullptr, now);
    State before = d.tracker.state;
    bool changed = d.tracker.completeWindow(match != nullptr, now,
                        cfg.bleAutoPollEnabled ? kFastMissedWindows : kMissedWindows);
    if (match) {
      d.rssi = match->rssi;
      if (changed) {
        transition(d, before, now);
        d.publishedRssi = d.rssi; d.lastRssiPublish.set(now);
      } else if (d.publishedRssi != d.rssi && d.lastRssiPublish.due(now, 30000)) {
        publishRssi(d);
        d.publishedRssi = d.rssi; d.lastRssiPublish.set(now);
      }
      if (timeValid() && (changed || d.lastSeenPublish.due(now, 30000))) {
        MqttHa::publishText("ble/" + d.id + "/last_seen_epoch", String((uint32_t)time(nullptr)));
        d.lastSeenPublish.set(now);
      }
    } else if (changed) {
      transition(d, before, now);
    }
  }
}

}  // namespace

void publishAll() {
  if (!MqttHa::connected()) return;
  for (const auto& d : devices) {
    publishState(d);
    publishRssi(d);
  }
}

void loop() {
  Mono::Tick now = Mono::now();
  if (lastConfigCheck.due(now, 1000)) {
    lastConfigCheck.set(now);
    syncConfig();
  }
  // No completed window for a long time => telemetry becomes UNKNOWN, not stale IN_RANGE.
  // Keep this check before the early return for long ELM sessions or Wi-Fi outages.
  for (auto& d : devices) {
    State before = d.tracker.state;
    if (d.tracker.markStale(now, 120000UL)) transition(d, before, now);
  }
  if (!enabled || devices.empty() || Poller::isPaused()) {
    ElmBle::stopPresenceScan();
    return;
  }
  if (ElmBle::connected()) {
    ElmBle::stopPresenceScan();   // existing ELM connection has priority
    return;
  }
  std::vector<ElmBle::ScanEntry> result;
  if (ElmBle::takePresenceScanResults(result)) processWindow(result, now);
  if (ElmBle::isPresenceScanning()) return;
  if (!Mono::due(now, nextScanAt)) return;
  nextScanAt = now + (cfg.bleAutoPollEnabled ? kFastScanPeriodMs : kScanPeriodMs);
  ElmBle::startPresenceScan(kScanDurationMs);
}
}  // namespace BlePresence

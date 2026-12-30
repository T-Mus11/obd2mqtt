#pragma once
#include "config.h"
#include "dtc_can.h"
#include "mqtt_ha.h"
#include "monotonic_time.h"
#include "log.h"
#include <time.h>
#include <Preferences.h>

// This feature is scoped to the current Nissan profile, not to the unrelated
// registered on-demand adapters. No scheduler or connection is created here.
namespace DtcMonitor {
inline bool enabled() {
  String label=profile.name+" "+profile.model; label.toLowerCase();
  return cfg.bleAutoPollEnabled && label.indexOf("nissan")>=0 && label.indexOf("qashqai")>=0;
}
inline void stamp(JsonDocument& d) {
  d["profile_id"]=cfg.profile;
  d["sample_uptime_ms"]=Mono::now();
  if (timeValid()) d["sample_epoch"]=(uint32_t)time(nullptr);
}
inline const char* const* categories() {
  static const char* const names[]={"stored","pending","permanent"};
  return names;
}
inline void addCodes(JsonArray a, const DtcCan::Codes& codes) {
  for (const auto& c:codes) a.add(c.c_str());
}
inline void status(const char* category,const char* quality) {
  JsonDocument d;
  d["status"]=quality; stamp(d);
  String payload; serializeJson(d,payload);
  MqttHa::publishText("dtc/"+String(category),payload);
}
inline void report(const char* category,const DtcCan::Result& result) {
  if (result.status!=DtcCan::Status::Ok) {
    status(category,DtcCan::statusName(result.status));
    return; // no modification of baseline on any failed response
  }
  JsonDocument snapshot;
  snapshot["status"]="ok"; snapshot["count"]=result.codes.size();
  addCodes(snapshot["codes"].to<JsonArray>(),result.codes); stamp(snapshot);
  String payload; serializeJson(snapshot,payload);
  if (!MqttHa::publishText("dtc/"+String(category),payload)) return;
  // NVS baseline per category, scoped by adapter and profile. Write only on change.
  Preferences prefs;
  const bool persistent=prefs.begin("obd2dtc",false);
  static String ramIdentity;
  static String ram[3];
  String identity=cfg.bleMac+"|"+cfg.profile+"|"+profile.name+"|"+profile.model+"\n";
  if (identity!=ramIdentity) {
    ramIdentity=identity;
    for (auto& item:ram) item="";
  }
  size_t idx=0;
  while (idx<3 && String(categories()[idx])!=category) ++idx;
  if (idx==3) { if (persistent) prefs.end(); return; }
  const String saved=persistent?prefs.getString(category,""):"";
  String old=ram[idx].length()?ram[idx]:saved;
  DtcCan::Codes baseline;
  bool known=old.startsWith(identity) &&
             DtcCan::decodeBaseline(old.substring(identity.length()).c_str(),baseline);
  const auto added=DtcCan::additions(baseline,result.codes);
  String next=identity+DtcCan::encodeBaseline(result.codes).c_str();
  bool delivered=true;
  if (!added.empty()) {
    JsonDocument event;
    event["category"]=category;
    event["kind"]=known?"new":"first_observed";
    event["status"]="ok";
    event["count"]=added.size();
    event["code"]=added.front().c_str();
    addCodes(event["codes"].to<JsonArray>(),added); stamp(event);
    payload=""; serializeJson(event,payload);
    // Retained last report survives HA restart; non-retained topic is for live automations.
    delivered=MqttHa::publishText("dtc/last_new",payload);
    if (delivered) MqttHa::publishText("dtc/new",payload,false);
  }
  // Do not advance the baseline if we could not hand the report to MQTT.
  if (delivered) {
    ram[idx]=next;
    if (persistent && next!=saved && prefs.putString(category,next)!=next.length())
      logf("DTC %s: NVS baseline write failed",category);
    if (!persistent) logf("DTC %s: NVS unavailable; dedup in RAM only",category);
  }
  if (persistent) prefs.end();
}
}

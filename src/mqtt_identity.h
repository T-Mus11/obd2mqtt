#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// Preserve the pre-migration ID format. Exactly 15 lowercase ASCII characters,
// safe in MQTT topics and client IDs; no slash, wildcard, whitespace or suffix.
namespace MqttIdentity {
inline bool valid(const char* id) {
  if (!id || strlen(id) != 15 || strncmp(id, "obd2mqtt_", 9) != 0) return false;
  for (unsigned i = 9; i < 15; ++i) {
    const char c = id[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}
inline void legacy(const uint8_t (&mac)[6], char (&out)[16]) {
  snprintf(out, sizeof(out), "obd2mqtt_%02x%02x%02x",
           unsigned(mac[3]), unsigned(mac[4]), unsigned(mac[5]));
}
// Missing field on a legacy upgrade resolves to the same hardware-derived ID.
// Invalid explicit input is not a request to silently use a different ID.
inline bool resolve(const char* configured, const uint8_t (&mac)[6], char (&out)[16]) {
  if (!configured) { legacy(mac, out); return true; }
  if (!valid(configured)) return false;
  memcpy(out, configured, sizeof(out));
  return true;
}
}

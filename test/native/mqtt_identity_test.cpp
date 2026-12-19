#include "mqtt_identity.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>
int main() {
  const uint8_t oldMac[6] = {0, 0, 0, 0x2f, 0x0b, 0xc0};
  const uint8_t newMac[6] = {0, 0, 0, 0xa9, 0xc3, 0x44};
  char oldId[16], newId[16], migrated[16];
  assert(MqttIdentity::resolve(nullptr, oldMac, oldId));
  assert(MqttIdentity::resolve(nullptr, newMac, newId));
  assert(strcmp(oldId, "obd2mqtt_2f0bc0") == 0);
  assert(strcmp(newId, "obd2mqtt_a9c344") == 0);
  assert(MqttIdentity::resolve(oldId, newMac, migrated));
  assert(strcmp(oldId, migrated) == 0);
  assert(MqttIdentity::valid("obd2mqtt_000000"));
  assert(MqttIdentity::valid("obd2mqtt_ffffff"));
  for (const char* invalid : {"", "obd2mqtt_12345", "obd2mqtt_1234567", "obd2mqtt_ABCDEF", "obd2mqtt_abcde/", "obd2mqtt_abcde+", "obd2mqtt_abcde#", " obd2mqtt_abcde", "obd2mqtt_abcde ", "otherid__123456"}) {
    assert(!MqttIdentity::valid(invalid));
    assert(!MqttIdentity::resolve(invalid, newMac, migrated));
    assert(strcmp(oldId, migrated) == 0);
  }
  assert(!MqttIdentity::valid(nullptr));
  puts("PASS: legacy identity preserved, backup ID portable, invalid inputs rejected");
}

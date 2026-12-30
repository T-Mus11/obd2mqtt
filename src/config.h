#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <vector>


// ESP32 keeps only a small registry; HA handles history and scheduling.
struct BlePresenceDevice {
  String id;      // stable MQTT-safe id (lowercase letters/digits/_/-)
  String mac;     // stable BLE address, uppercase
  String name;    // presentation only
};

// Registered OBD adapters: each owns a vehicle, BLE identity, ECU profile and protocol.
// Max 4 entries; kept separate from the 8 passive presence tags.
struct ObdAdapterConfig {
  String id;                        // stable adapter_id for MQTT commands
  String vehicleId;                 // HA vehicle identity (not used to infer a car from RSSI)
  String mac;                       // BLE address, uppercase
  String profileId;                 // /profiles/<profileId>.json
  String protocol = "profile";     // profile, auto (=ATSP0), or ELM ATSP code 0..9/A..C
  String addrType = "auto";        // auto/public/random
  String voltageMode = "guard";     // guard = ATRV protection; ignore = no voltage measurement for this adapter
  bool enabled = true;
};

// ---------- Geräte-Konfiguration (/config.json) ----------
struct AppConfig {
  // Netzwerk
  String wifiSsid, wifiPass;
  String hostname = "obd2mqtt";
  String webPass;                       // leer = keine Anmeldung (User: admin)
  String ipMode = "dhcp";               // dhcp | static (bei Fehler Fallback auf DHCP)
  String ipAddr, ipGw, ipMask = "255.255.255.0", ipDns1, ipDns2;

  // MQTT
  String mqttHost;
  uint16_t mqttPort = 1883;
  String mqttUser, mqttPass;
  String mqttBase = "obd2mqtt";         // State-Topics: <base>/<pid>
  String haPrefix = "homeassistant";    // Discovery-Prefix
  String mqttDeviceId;                  // logical MQTT/HA ID; initialized on boot
  String deviceName = "Auto OBD";       // Gerätename in Home Assistant

  // BLE-Dongle
  String bleMac;                        // AA:BB:CC:DD:EE:FF
  String bleAddrType = "auto";          // auto | public | random
  String bleService, bleNotify, bleWrite; // leer = automatisch erkennen
  String bleName;                       // Anzeigename (aus Scan bzw. Dongle)
  String blePin;                        // BLE-Passkey für Dongles mit Kopplung (z. B. WiCAN Pro: 123456), leer = keiner
  bool bleAutoPollEnabled = false;       // opt-in bounded local advertising-driven polling
  bool blePresenceEnabled = false;        // opt-in; no scanning changes for old installs
  std::vector<BlePresenceDevice> blePresenceDevices;  // max 8 stable-MAC devices
  std::vector<ObdAdapterConfig> obdAdapters;         // max 4 vehicle-bound adapters

  // Abfrage
  String profile = "ioniq5";            // Datei /profiles/<name>.json
  bool pollEnabled = true;              // Hauptschalter: automatische Abfrage ein/aus
  float minVoltage = 12.2f;             // 12V-Schutz, 0 = aus
  float sleepVoltage = 13.2f;           // darunter gilt das Auto als schlafend → keine CAN-Abfragen (0 = aus)
  uint32_t sleepPollMin = 0;
  float lowBattVoltage = 12.0f;         // 12V-Warnung (HA-Sensor „12V niedrig“), 0 = aus            // trotzdem abfragen, während das Auto schläft: alle N min (0 = nie)
  uint32_t retrySec = 60;               // Pause nach fehlgeschlagener BLE-Verbindung
  uint32_t cmdTimeoutMs = 3000;
  bool keepConnected = false;           // BLE zwischen den Abfragen halten
  uint32_t backoffSec = 600;            // Pause, wenn das Auto nicht antwortet (0 = aus)

  // Zeit & Log
  String ntpServer = "pool.ntp.org";
  String tz = "CET-1CEST,M3.5.0,M10.5.0/3";  // POSIX-Zeitzone (Deutschland)
  bool logPersist = true;               // Log im Flash speichern (übersteht Neustarts)
  String lang = "de";                   // Sprache: de | en
};

// ---------- Fahrzeug-Profil (/profiles/<name>.json) ----------
struct PidDef {
  String id, name, header, cmd, formula;
  String unit, deviceClass, stateClass = "measurement", icon;
  uint32_t interval = 120;              // Sekunden
  float minVal = NAN, maxVal = NAN;     // Plausibilitätsfilter
  int precision = 1;
  bool enabled = true;
  bool sleepZero = false;               // beim Einschlafen des Autos auf 0 setzen (z. B. Ladeleistung)
};

struct BatteryOption { String name; float kwh; };
struct Profile {
  String name, model;
  float batteryKwh = 0;                 // nutzbare Kapazität (kWh) → Formel-Variable CAP
  float consumption = 0;                // Verbrauch (kWh/100 km) → Formel-Variable CONS
  std::vector<BatteryOption> batteryOptions;   // Auswahlliste in der Oberfläche
  std::vector<String> init;
  std::vector<PidDef> pids;
};

extern AppConfig cfg;
extern bool g_ipFallback;          // feste IP fehlgeschlagen → DHCP aktiv (main.cpp)
extern Profile profile;

bool fsBegin();
bool fsMounted();  // true only when existing LittleFS successfully mounted; never auto-formats
bool loadConfig();
bool saveConfig();
void migrateProfiles();              // gespeicherte Profile reparieren (z. B. fehlendes ATFCSD)
void configToJson(JsonDocument& doc, bool maskSecrets);
bool validMqttIdentityField(JsonVariantConst src); // missing is valid for legacy JSON
void configFromJson(JsonVariantConst src);   // "********" = Wert unverändert lassen

bool loadProfile(const String& name);
bool loadProfileInto(const String& name, Profile& out); // validate without changing active profile
bool parseProfile(JsonVariantConst src, Profile& out, String& err);
void profileToJson(const Profile& p, JsonDocument& doc);
bool saveProfileRaw(const String& name, const String& json, String& err);
String readProfileRaw(const String& name);
std::vector<String> listProfiles();
void installDefaultProfiles(bool overwrite);
bool validProfileName(const String& n);

extern const char* MASK;

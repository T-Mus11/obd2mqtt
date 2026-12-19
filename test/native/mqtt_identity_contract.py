from pathlib import Path
config = Path("src/config.cpp").read_text()
mqtt = Path("src/mqtt_ha.cpp").read_text()
web = Path("src/web.cpp").read_text()
ui = Path("src/web_ui.h").read_text()
main = Path("src/main.cpp").read_text()
assert 'd["mqtt_device_id"] = cfg.mqttDeviceId;' in config
assert 'cfg.mqttDeviceId = s["mqtt_device_id"].as<String>();' in config
assert 'if (ok && !validMqttIdentityField' in config
assert 'String deviceId() { return activeDeviceId; }' in mqtt
assert mqtt.count("activeDeviceId = id;") == 1
assert 'dev["identifiers"][0] = deviceId();' in mqtt
assert 'd["unique_id"] = deviceId() + "_" + objId;' in mqtt
assert 'cfg.haPrefix + "/" + component + "/" + deviceId() + "/" + objId + "/config"' in mqtt
assert 'mqtt.connect(deviceId().c_str(),' in mqtt
assert 'cfg.mqttBase + "/" + sub' in mqtt
assert 'd["mqtt_device_id"] = MqttHa::deviceId();' in web
assert 'Changing MQTT device ID requires Save & restart' in web
assert 'Invalid MQTT device ID in backup; nothing restored' in web
assert 'configToJson(cd, !secrets);' in web
assert 'MqttHa::begin();' in main
assert 'fsOk && cfgOk && needsMqttIdentity' in main
assert 'id="mqtt_device_id"' in ui
print("PASS: identity config, backup, status, boot, discovery and client ID contracts")

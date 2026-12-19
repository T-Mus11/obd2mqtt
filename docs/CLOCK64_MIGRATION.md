# M2d clock64 (2026-12-19)

Base: PR #7 diagnostic commit 20bd56cf88d3450ccbfd0c67e472923eb69aa7e1,
M2d PR #6. All stacked PRs are unmerged. See TIMER_ROLLOVER_DIAGNOSTIC.md for
reproduction; the original diagnostic script intentionally tests the failing
base and should be run on PR #7, not used as a regression test for this fix.

- Native ESP Timer monotonic 64-bit milliseconds for Poller, retries, PID
  age/due, sleep polling, manual session save/restore, BLE presence and web reboot.
- Stamp validity is explicit, including a real sample at boot ms 0.
- Cross-task deadlines use mutex-protected reads/writes; existing PID and last
  connect state remain protected by Poller mutex on writes/status reads.
- Interval conversion is in 64 bits. No change to thresholds or configured
  seconds/minutes. Short local elapsed-time clocks remain modular 32-bit.
- Legacy retry deadline is preserved when handling an alternate adapter.
- CI uses the helpers directly in 365-day synthetic regression, existing
  native tests and builds all 3 targets. Hardware validation is still required.

## New ESP-WROOM-32UE board

Target esp32dev (classic ESP32); external antenna is hardware-only. Verify
flash size >=4 MiB and chip before flashing. Attach 2.4 GHz antenna before power.
Factory image for blank devices includes pre-formatted LittleFS and a minimal,
non-secret configuration with automatic polling OFF. Flash factory at 0x0 on
the NEW board only. OTA image is for an existing installation and must not be
written at 0x0. Firmware never auto-formats an existing filesystem.

1. Export backup with secrets from existing ESP32 and keep it locally (do not
   commit it). Confirm vehicle profiles and adapter mapping included.
2. Install factory image on new board, verify boot/setup AP and filesystem,
   restore backup via Web UI, restart. Keep old board intact as fallback.
3. Before connecting new unit to same MQTT base/hostname, power down old unit.
   Discovery deviceId uses WiFi MAC: replacement board has different MQTT
   unique IDs and will create a new HA device. Keep topic base if desired, but
   review existing HA entity IDs/automations and remove obsolete discovery
   only after confirming new data. No automatic HA changes in this PR.
4. Verify WiFi/MQTT, backup restored, voltage policy, a single manual Nissan
   and Fiat read with ignition as appropriate, PID/status freshness and BLE RSSI.
   Do not assume greater range until comparing under identical conditions.

No merge or production upgrade is performed by CI.

## CI results 2026-12-19

- Tested source commit: `4533e48ecdbb984137c548c2bdc692465184b621`.
- [Actions run 50502639381](https://github.com/T-Mus11/obd2mqtt/actions/runs/50502639381): 5/5 jobs successful (native + esp32dev, esp32s3, esp32c3 + v0.3.24 source rollback).
- ESP32 classic: static RAM 60,720 B (18.5%); app 1,614,601 B (82.1% of OTA slot). Free runtime heap not measured.
- Factory image generated from actual partition table and initialized LittleFS: 0x3f0000 bytes, flash at 0x0 on NEW hardware only.
- [Artifact 17316090220](https://github.com/T-Mus11/obd2mqtt/actions/runs/50502639381/artifacts/17316090220), contains separate OTA/factory binaries plus SHA256SUMS-clock64.txt and source manifest, expires 2027-01-18. Archive SHA256: d0863c1ef30e0596d0f476064b42fc5422c120bf3fad9a4dabf924909b1c684c.
- Native clock regression: 52,560 synthetic starts over 365 days, 0 blocked; all existing CI checks passed. Not an ECU/scheduler integration measurement.
- At CI completion the new board was not yet attached. See the subsequent hardware validation below.

## Initial hardware flash – 2026-12-19

- New ESP-WROOM-32UE board connected through CP210x USB UART (COM8); esptool identified ESP32-D0WD-V3 rev 3.1, 4 MiB flash, 40 MHz crystal.
- Verified ZIP SHA256 against Actions artifact digest and factory BIN SHA256 against the packaged manifest: `62165f4c45a85ad38d7958f41e3f35d5023ac2b26a9be97ace74f7d7b71369da`.
- Flashed factory BIN (4,128,768 bytes) at 0x0 using esptool 5.6.0, baud 460800. Exit code 0; written-data hash verified.
- Controlled reset and 115200 baud UART log confirmed SPI fast-flash boot, exact firmware version `0.3.24-m2d-clock64-test`, setup AP, default Ioniq5 profile loaded (12 PIDs), watchdog enabled. Initial missing optional log/discovery files were reported; no filesystem mount failure or boot loop in 8-second capture.
- No existing device was flashed; no PR merge, HA changes or backup restore. Next: fresh backup of old production unit, restore on new unit with old unit powered off, verify MQTT identity and vehicle data.

## Backup restore and second boot – 2026-12-19

- Full export from old unit included secrets, 4 profiles and 1 Nissan BLE adapter, with automatic polling OFF. The active profile ID `ioniq5` is a customized Nissan Qashqai profile (22 PIDs, 17 enabled); it was preserved without renaming.
- Web backup restore on new unit resulted in an Exception/Panic restart and DHCP 0.0.0.0. A controlled UART boot showed the default AP and factory configuration; the restore was not applied. The pre-recovery LittleFS and core-dump partitions were saved locally, and a non-empty crash dump was observed. The exact crash cause has not been decoded.
- After confirming the original board was powered off, rebuilt a 128 KiB LittleFS image from the exported configuration and all four profile JSON files. Verified the five files by unpacking and byte comparison; wrote only 0x3d0000–0x3effff via USB/esptool and verified written data. The firmware and core-dump partition were not overwritten. The backup, staged JSON and filesystem image contain secrets and are excluded from Git.
- UART after reboot: correct clock64 firmware, DHCP Wi-Fi connected, Nissan profile loaded (22 PIDs), watchdog enabled, MQTT connected, discovery published (17 enabled PIDs), NTP synchronized. One incomplete adapter-discovery message was followed by another discovery publish. No further panic in the 26-second serial capture.
- HA device registry confirmed two Auto OBD MQTT devices (old and new MAC-derived identifiers), each with 27 entities. New HA vehicle-profile sensor reported the Nissan profile; automatic polling OFF, last-error sensor `none`, BLE presence `NOT_IN_RANGE`. Shared MQTT topics can expose retained values, so these alone do not prove an ECU connection or new PID samples.
- Still required: verify a fresh manual Nissan read, compare RSSI/range under same conditions, investigate web restore crash, and plan MQTT identity continuity before removing old discovery or changing HA entity IDs. No HA configuration was modified, original board kept untouched. PR remains unmerged.

## MQTT identity continuity – design proposal (not implemented)

Read-only comparison of both HA device-registry records after USB migration: all 27 entity unique-ID suffixes match one-to-one (no missing or added suffix). Old identity `obd2mqtt_2f0bc0`, replacement identity `obd2mqtt_a9c344`. Both have the same configured MQTT state/command base. The legacy old HA button may still reference its old session-specific command topic until discovery is republished; matching sensor values alone do not prove the old button routes correctly.

Source: `src/mqtt_ha.cpp` uses the last three bytes of the Wi-Fi MAC in `deviceId()`, and reuses it as the HA device identifier, component unique-ID prefix, discovery topic node and MQTT client ID. The configuration JSON serialization/import do not persist a logical MQTT identity today. The exported configuration therefore cannot reproduce the old HA identity on different hardware. No MAC spoofing or manual HA database editing is needed.

Proposed follow-up (requires approval, separate implementation and tests):
1. Add an explicitly validated persistent logical HA/MQTT ID to configuration, export/restore and read-only status. Initial default for existing firmware upgrades must be **exactly** the current legacy MAC-derived ID; do not generate a different random ID for existing installations. New backups must include the resolved logical identity independently of secrets. Legacy backup import without this field cannot infer the source identity; migration needs the old HA registry ID supplied explicitly. For this replacement, use the old logical ID, not the new hardware ID.
2. Keep the existing MQTT base, HA prefix, sensor/object IDs and discovery schema unchanged. Physical Wi-Fi/BLE MACs remain untouched. Freeze identity before MQTT connect; changing it requires explicit migration/restart. Never run two units simultaneously on the same logical identity/topic base.
3. Before any destructive cleanup, take snapshots of both registry mappings and broker discovery configs, confirm all old entities/device metadata survive and refresh the old command-topic nonce by publishing discovery under the old identity. Test a new non-retained command safely when vehicle conditions allow.
4. Only then clear the **replacement** identity's duplicate retained discovery configs (`homeassistant/<component>/obd2mqtt_a9c344/<object_id>/config`) with empty retained payloads. Do not clear shared state topics or delete the original HA entities. Verify one device, 27 expected original entity IDs and unchanged unique IDs, original references/Recorder continuity, no duplicate repopulation after reconnect/restart. Inventory all retained configs, not merely visible entities, before cleanup; no wildcard publication.

Alternative of manually reassigning entity IDs to the replacement relies on preserving Recorder and automation/device references, so it is inferior to restoring the original discovery identity. No HA change, firmware change, merge, or deployment is performed by this design note.

## Persistent identity implementation

Follow-up branch preserves the exact legacy format `obd2mqtt_[0-9a-f]{6}`, initially derived from the same WiFi MAC if absent, then stored in config and exported with both masked and full backups. Explicit invalid values are rejected instead of silently publishing under another identity. A missing field in a legacy backup preserves the destination's resolved identity; supply the source ID explicitly for legacy hardware migration. The active identity is frozen at boot, and the web settings require reboot for a change. MQTT client ID and Discovery ID remain consistent, telemetry base and radio MAC unchanged. The UI shows the active ID in System and the configured ID in MQTT settings. Do not copy the same identity/base to a simultaneously powered bridge. Tests include legacy resolution, replacement hardware, invalid input and source contracts. No automatic duplicate cleanup; do it only after verification on the deployed replacement. Firmware build: `0.3.24-m2d-clock64-id-test`.

## Persistent identity hardware cutover — 2026-12-19

- Source `e3669b02aeff2a505c4da19932010c2b28ae3b63`, branch `fix/persistent-mqtt-identity`, draft [PR #9](https://github.com/T-Mus11/obd2mqtt/pull/9). [CI 50508779959](https://github.com/T-Mus11/obd2mqtt/actions/runs/50508779959): all 5 jobs passed (including native identity test/contract, 64-bit regression, 3 ESP boards and rollback). Artifact 17318072146, ZIP SHA256 `2d2929b4048896fe68c9759b0d20d68d31426c4a69a8c1fb61ad0b26481a39aa`, app SHA256 `472e9fff7e60c6611f03c5f582e0ca78c9af8be94ba5587951bd1e5f7474580b`; matched CI source manifest and factory image app bytes.
- New USB board verified as ESP32-D0WD-V3 rev3.1, MAC suffix a9c344, COM8. Read and preserved existing 128 KiB LittleFS; unpacked and verified original settings/4 profiles. Changed only config key `mqtt_device_id` to `obd2mqtt_2f0bc0`. Verified rebuilt FS by byte comparison of all 5 files; original automatic polling remains OFF. Existing partition table and OTA selection matched original factory image; USB wrote only the application at 0x10000 and LittleFS at 0x3d0000, both hashes verified. NVS, bootloader, coredump untouched. Keep secret-bearing filesystem images locally only; prior verified clock64 app and pre-cutover FS are rollback options.
- UART and local web panel confirmed version `0.3.24-m2d-clock64-id-test`, logical identity 2f0bc0 despite new hardware MAC, Wi-Fi and MQTT connected, Nissan profile 22 PIDs/17 enabled, watchdog and NTP. No panic in 26-second capture and 15-second post-cleanup reboot capture. Web status showed no new vehicle samples (updated: never), polling OFF.
- HA initial registry: both original and duplicate devices, 27 entities each. On new firmware, original device updated its version and URL; **27/27 original entity IDs, MQTT unique IDs and internal entity registry IDs byte-for-byte unchanged**. Checked consumers by OBD prefix and duplicate device ID; Nissan Arrived automation and three dashboard graphs reference original IDs. No duplicate refs found in searched automations/scripts/scenes/helpers/dashboard cards; integration config entry internals are not exhaustively covered. No automation or dashboard config changed.
- User elected backup before cleanup. HA-native backup tool failed due to missing default backup password; existing Supervisor service created local partial snapshot `8693da37` (17,233,920 B, HA settings and Mosquitto, no Recorder database, unencrypted in line with existing local backups). Snapshot listing verified both requested parts and no failed apps or folders. Removed only duplicate MQTT device ID `obd2mqtt_a9c344` through HA's supported device removal, not original device or shared telemetry topics. HA device registry confirmed exactly one device, all 27 original entity mappings unchanged. Controlled restart of new ESP and discovery republish did not recreate duplicate. Recorder not modified; actual historic query and fresh Nissan ECU poll/range comparison not exercised. Backup export code is covered by contract test; actual new export download and web restore of a large backup remain to be tested. No PR merge.

## First Nissan field read — 2026-12-19

- HA automation Nissan Arrived (unchanged) triggered at 17:22:42 local, enabling legacy polling for 600 s. BLE present, ECU attempt at 17:22:45–48: ATRV 11.4 V, last error NO DATA; no further ECU values reported until intervention. Migrated configuration snapshot had `backoff_sec=600`, `retry_sec=60`, `min_voltage=0`, `sleep_voltage=0`, Nissan adapter voltage_mode=guard. The native one-shot button is separately refused while automatic polling ON or when guard-mode min_voltage <12 V; voltage threshold zero disables legacy voltage guard only. No settings changed in this test.
- User confirmed engine running. At 17:28:03 switched legacy polling OFF, verified OFF, switched ON at 17:28:06, preserving existing automation window. Source `src/poller.cpp` applyEnable clears nextConnectTry on an actual OFF->ON transition; all-ECU-failure path schedules backoff_sec. ECU fresh reports immediately at 17:28:09–12: 938 rpm, coolant 45 C, ATRV 12.2 V, BLE link RSSI -58 dBm, engine load 21.6%, intake 19 C, MAF 2.43 g/s, throttle 6.7%, LTFT -0.8%, advance 15 degrees, runtime 267 s. Last error none. Nine PID value reports observed with new timestamps; same-valued or unreported PID freshness not proven, including distance since DTC clear. No code change or safety override.
- Confirmed practical interaction: a 600 s automatic HA polling window and a 600 s no-response ESP backoff can exclude the very next retry (deadline occurs after window end). Recovery by rearming strongly supports this as the cause; exact live backoff deadline was not sampled. Recommend a dedicated retry policy within the bounded active polling window (e.g. 60 s for no-response when presence remains, keep long idle backoff and separate low-voltage guard), or equivalent single manual retry semantics. The explicit one-shot guard-mode configuration mismatch needs a separate design decision; do not lower or disable safety guards as a fix. No firmware or HA automation changes in this field test.

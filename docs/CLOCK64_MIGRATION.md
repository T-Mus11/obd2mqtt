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

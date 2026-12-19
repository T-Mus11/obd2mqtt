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
- New board not yet detected by local USB serial enumeration (only legacy COM1). No physical flash, restore or production HA changes performed.

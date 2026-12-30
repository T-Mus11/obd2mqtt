# BLE-triggered OBD polling safety audit — 2026-12-30

**Status:** read-only code/field review; documentation only, no firmware/HA changes, no OTA. Base `fix/ecu-startup-retry-window` @ `b1ca3ba0de4dc56ab90e1ef2f758009363895efb` (draft PR #10). HA MQTT device reports matching FW_VERSION `0.3.24-m2d-clock64-id-retry-test`; this corroborates the build family, not a byte-for-byte flash verification. All stacked PRs remain open.

## Requirement versus current implementation

The original backlog `docs/BLE_PRESENCE_BACKLOG.md` @ `ed4f1aa08cc97ffa0e44d469e1cac9693399f540` (PR #1), US-12/13/14/24, requires a Vgate advertisement-triggered opt-in local ESP session, confirmed absence/cooldown before rearm, bounded 600 s session, no old session restoration at reboot, and no dependence on HA for termination. M3 is not implemented by M1/M2 or the startup retry patch.

- `src/ble_presence.cpp:16-18,97-119,131-157`: scan 4 s per 30 s; three completed missed windows => NOT_IN_RANGE. 120 s without a completed window => UNKNOWN. Telemetry only; no local OBD trigger. The scanner is stopped while the ELM connection is active.
- `src/elm_ble.cpp:376-386,429-439`: presence uses **active scan** (`setActiveScan(true)`), not strictly receive-only scanning. It may send BLE scan requests; no GATT/ECU query is initiated by the scanner. Verify whether scan requests influence the dongle's own sleep.
- HA production configuration (read-only audit): state trigger to IN_RANGE (no explicit from), turns legacy polling ON, sends notification, waits 10 min, then turns it OFF. Reconnect/restored states may trigger; absence does not terminate the sequence. A running sequence is not an autonomous firmware deadline.
- `src/mqtt_ha.cpp:406-408` forwards legacy MQTT ON/OFF. `src/poller.cpp:979-999` persists `cfg.pollEnabled` with saveConfig(); `src/config.cpp:260,386` writes/loads the flag. `begin()` only safeguards explicit no-ATRV adapters. On reboot ON can resume without a new advertisement.
- `src/poller.cpp:1081-1093,1151-1159`: legacy scheduler checks enable/PID due/retry deadline, not fresh presence. `src/elm_ble.cpp:217-269` attempts direct MAC connection; BLE link still needs a connectable advertisement at radio level, but there is no app-level presence admission check. Connection cancels a presence scan.
- `src/poller.cpp:959-977` checks configured presence-device membership, not actual observed state. `src/ecu_startup_retry.h` bounds only **fast retries** to 180 seconds (10 s after failed cycles), not total session lifetime. Once expired, normal configured retry/backoff continues indefinitely while enabled; `poller.cpp:545-549`.
- `poller.cpp:307-359`: connection/ELM init precedes voltage guard. Guard skips ECU queries below configured positive minVoltage and disconnects, but schedules another attempt after at least 900 s, not a permanent latch or hardware cutoff. Legacy unknown voltage can continue. Separate MQTT manual guard requires minVoltage >=12 V in guard mode, so a proposed 11.9 V setting conflicts with that explicit API admission policy. Confirm actual voltage calibration/config before changing it.

## Field observations (sanitized)

HA Recorder and Logbook demonstrate a valid advertising-derived ON, followed by RPM=0, no timely OFF, brief entity unavailable/unknown and restoration to ON. Polling stayed enabled for approximately 11 h 12 min rather than 10 min; in a >10 h subset the error sensor recorded 1,037 changes, all NO DATA, while indicated 12 V voltage fell 11.8 -> 11.3 V. Later advertising state became NOT_IN_RANGE while polling was still ON; subsequent valid arrival and completion of its 10-minute automation switched it OFF. A restored MQTT state is not a new advertising event. Old automation trace not retained; exact cause of missing OFF is not proven. The observed energy drain is not proof of dongle-only causality.

A separate session at 10.4-10.7 V sent NO DATA ECU requests, indicating the voltage guard did not effectively prevent them. Effective configuration not read; do not infer exact threshold or physical battery voltage from ATRV alone.

## P0 next work / acceptance

1. Implement original M3: opt-in registered OBD adapter fresh advertisement following confirmed absence/cooldown, local monotonic total deadline (600 s maximum from trigger), no persisted active session, no restart/resume from UNKNOWN or retained state; keep manual one-shot separate. No scheduled idle connection probes.
2. Enforce fresh-scan admission to a new/retry connection when disconnected; never count a scan cancelled by connection as absence. Existing healthy session may continue within deadline without requiring advertisement from a connected peripheral. Bound retries, stop after deadline, low-voltage/unknown response fail-safe and disconnect. Consider early stop after complete required metrics or explicit engine-off evidence.
3. Strictly passive presence scanning for known MAC where practical; validate on hardware with receiver-only scan versus active scan and measure dongle current. Advertisement can mean door wake, not ignition. Keep scanning separate from ECU traffic.
4. Retire HA legacy ON/delay/OFF as automatic trigger only after replacement is tested; meanwhile disable or use independent local timeout/off on fault with explicit approval. Publish result and reason; avoid retained-state transition as new trigger.
5. Tests: 30+ min parked without ignition; fresh advert before ignition; no advertisement -> zero connect attempts; continuous advertisings cannot extend deadline; HA/Supervisor/ESP reboot or MQTT loss during ON; 0 RPM / low/invalid voltage; 2 vehicles; measure current and BLE sleep; confirm no regressions in DTC, PID, identity, manual poll. Simulate 11-hour lost-OFF incident. No deployment until reviewed.

No sources, credentials, addresses, identifiers, private raw logs or configuration backups included. No new compile/test executed during audit.

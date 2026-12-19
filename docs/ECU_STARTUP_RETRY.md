# Bounded ECU startup retry (2026-12-19)

Base: draft PR #9 `fix/persistent-mqtt-identity` at
`9897c28cf6242e531244f349af082e5f22763257`, deployed code e3669b0
(see CLOCK64_MIGRATION.md for field observations). All stacked PRs unmerged.

## Problem and policy

When Nissan doors are opened the Vgate advertises BLE before the engine starts.
HA's existing 600-second polling window can begin before ECU data is available.
The old Poller schedules backoff_sec (600 s in field configuration) if no ECU
replies; it also marks failed PIDs as attempted, suppressing retries until their
individual intervals expire. The next attempt can fall beyond the HA window.

- Explicit OFF -> ON of legacy polling opens a 180-second monotonic window
  only when BLE presence is enabled and the legacy dongle MAC is tracked.
  First pass starts immediately with all enabled PIDs due.
- After an attempted automatic cycle with **zero newly validated PID values**
  and an established BLE link, schedule the next cycle 10 seconds after the
  previous finishes, marking attempted failed PIDs due again. A negative or
  incomplete response, BLE connection, ATRV, retained values or AT replies do
  not count as success. One valid decoded PID ends accelerated retry early.
- Deadline is bounded to the original 180 s; duplicate ON does not extend it.
  At/near expiry fall back to original scheduling/backoff; a cycle already
  in progress is not forcibly aborted. Actual start-to-start latency includes
  BLE re-init, profile command time and existing timeouts, so is not a hard
  10-second sampling guarantee.
- OFF and profile/adapter replacements cancel the window. No automatic
  fast retry on boot, no changes to untracked legacy devices or explicit
  MQTT one-shot/alternate sessions. If BLE fails, preserve configured BLE
  connect retry and existing 60 s mid-cycle disconnect retry.
- Existing minimum-voltage, sleep and safe-mode checks run first. No shortened
  CAN retry while voltage policy indicates sleep, on forced Web Poll now, or
  when a configured voltage guard cannot obtain ATRV. No guard is disabled or
  reconfigured; existing zero thresholds remain user configuration.
- No new MQTT entities, topics, discovery identity, HA automation, or profile
  changes. No merge or automatic deployment.

## Tests

Native C++ policy test covers time zero, failure, partial fresh success,
one-shot isolation, safety/no attempted PID, cancellation/rearm, 180-second
bounds and 64-bit rollover/one-year uptime. CI compiles all 3 ESP32 targets and
runs the existing regressions. Unit tests exercise the production policy;
they do not simulate BLE or ECU response timing.

Hardware acceptance: start with automatic polling OFF; open door and wait
60–120 s before ignition; verify multiple failed cycles with startup-retry log,
then fresh RPM/other valid PID and no further accelerated retries. Repeat with
no ignition for the whole window and verify long backoff, then leave/return and
verify a new limited window. Confirm existing voltage guard and HA OFF still
stop CAN polling, preserved 27 entity identities, no regression in Wi-Fi/BLE
or watchdog. Use verified OTA application only on the already configured board;
retain prior verified clock64-id OTA and current private configuration backup.

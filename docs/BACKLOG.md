# OBD2MQTT backlog

## B-001 — Infer parked near garage vs departed from BLE advertising duration
**Status:** research / not implemented  
**Recorded:** 2026-12-30; Nissan Qashqai J10; firmware 0.3.27 (PR #14, d1778c7946995abf12fadb73a5d864c2dadbfbb7).

### Evidence
HA Poland Recorder, CET:
- 16:31:57.202 IN_RANGE → 16:53:23.241 NOT_IN_RANGE = 21 min 26.039 s.
- 17:01:08.552 IN_RANGE → 17:22:34.689 NOT_IN_RANGE = 21 min 26.137 s.

The visible state has nominal ~90 s hysteresis (18 missed 5 s scan windows), so these intervals suggest a repeatable ~20 min advertising lifetime. They do not yet establish the exact sleep timer or its anchor (door opening, ignition shutdown, CAN activity, etc.).

### User goal
Use this behavior as evidence that the car remained near the garage antenna until the adapter slept, rather than drove away before the timer expired. Loss of BLE by itself is not equivalent to departure.

### Research and acceptance
- Observe repeated controlled engine-off/parked and actual departure cases; capture first/last advertising, scan coverage and hysteresis, and trustworthy RPM/ignition evidence and RSSI when available.
- Establish the timer distribution and tolerance empirically; avoid hardcoding 20 min or claiming certainty.
- Infer probable parked/slept when duration matches the timer with valid continuously observed scan coverage; infer probable departure when signal disappears prematurely; retain unknown for ambiguous cases, restart, scan gaps or insufficient evidence.
- Publish classification with its evidence and timestamp to HA; distinguish inferred location/parking from confirmed engine state.
- Passive-only classification: do not connect to the adapter or issue OBD/CAN commands for this feature, and do not relax voltage protection.
- Do not change current firmware or deploy as part of this backlog entry.

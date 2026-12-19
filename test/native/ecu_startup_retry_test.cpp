#include "ecu_startup_retry.h"
#include <cassert>
#include <cstdio>

int main() {
  EcuStartupRetry r;
  // No implicit window at boot or after an untracked adapter enable.
  assert(r.afterCycle(500, true, true, false, true) == 0);
  r.arm(0);  // real monotonic timestamp zero is valid
  assert(r.afterCycle(0, true, true, false, true) == 10000);
  assert(r.afterCycle(10000, true, true, false, true) == 20000);
  // A negative/incomplete response is not a fresh validated PID.
  assert(r.afterCycle(120000, true, true, false, true) == 130000);
  // Manual one-shot and alternate vehicle neither retry nor consume the window.
  assert(r.afterCycle(121000, false, true, true, true) == 0);
  assert(r.afterCycle(122000, true, true, false, true) == 132000);
  // Safety / BLE loss / no attempted PID must not schedule fast retry.
  assert(r.afterCycle(123000, true, true, false, false) == 0);
  assert(r.afterCycle(124000, true, false, false, true) == 0);
  assert(r.afterCycle(125000, true, true, false, true) == 135000);
  // One fresh decoded value, even a partial cycle, ends fast retries.
  assert(r.afterCycle(135000, true, true, true, false) == 0);
  assert(r.afterCycle(136000, true, true, false, true) == 0);
  // New OFF -> ON window; no retries indefinitely, or exactly at deadline.
  r.arm(200000);
  assert(r.afterCycle(369999, true, true, false, true) == 379999);
  assert(r.afterCycle(370000, true, true, false, true) == 0);
  assert(r.afterCycle(371000, true, true, false, true) == 0);
  r.arm(400000);
  assert(r.afterCycle(580000, true, true, false, true) == 0);
  r.arm(600000);
  r.cancel();  // OFF or profile/adapter replacement
  assert(r.afterCycle(600100, true, true, false, true) == 0);
  // 64-bit time at historical signed/unsigned millis rollover and one year.
  const Mono::Tick starts[] = {0, (1ULL << 31) - 5000, (1ULL << 32) - 5000,
                              365ULL * 24 * 60 * 60 * 1000};
  for (auto start : starts) {
    r.arm(start);
    for (unsigned sec = 0; sec < 170; sec += 10)
      assert(r.afterCycle(start + sec * 1000ULL, true, true, false, true) ==
             start + (sec + 10) * 1000ULL);
    assert(r.afterCycle(start + 170000, true, true, false, true) == 0);
  }
  std::puts("PASS: bounded startup retries, validated ECU sample, manual/safety isolation, 64-bit timing");
}

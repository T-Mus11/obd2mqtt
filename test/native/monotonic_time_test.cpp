#include "monotonic_time.h"
#include <cassert>
#include <cstdint>
#include <initializer_list>

int main() {
  using namespace Mono;
  const Tick sign = 1ULL << 31, wrap = 1ULL << 32;
  // Same functions as Poller/BLE gates; 365 days of simulated requests.
  for (Tick now = 0; now < 365ULL * 86400000ULL; now += 600000ULL) {
    assert(due(now, 0));
    const auto deadline = now + seconds(600);
    assert(!due(deadline - 1, deadline));
    assert(remaining(deadline - 1, deadline) == 1);
    assert(due(deadline, deadline));
    assert(remaining(deadline, deadline) == 0);
    assert(due(deadline + wrap * 3, deadline));
  }
  const Tick points[] = {sign - 1, sign, wrap - 1, wrap, wrap * 2, 365ULL * 86400000ULL};
  for (Tick now : points) {
    Stamp sample;
    assert(sample.due(now, seconds(120)));
    assert(sample.ageSeconds(now) == -1);
    sample.set(now);
    assert(sample.valid);
    assert(!sample.due(now, seconds(120)));
    assert(sample.remaining(now + 119999, seconds(120)) == 1);
    assert(sample.due(now + 120000, seconds(120)));
    assert(sample.ageSeconds(now + wrap) == int64_t(wrap / 1000));
    assert(sample.within(now, now + 1));
    assert(!sample.within(now + 1, now + 2));
    sample.clear();
    assert(sample.due(now, seconds(120)));
    assert(!sample.within(now, now + 1));
  }
  Stamp atBoot;
  atBoot.set(0);
  assert(atBoot.valid && atBoot.ageSeconds(0) == 0);
  assert(!atBoot.due(0, 1000));
  // Save/restore an adapter deadline without narrowing or losing the old backoff.
  const Tick deadline = wrap + 900000;
  Tick alternate = deadline;
  const Tick saved = alternate;
  alternate = 0;
  assert(due(wrap, alternate));
  alternate = saved;
  assert(!due(wrap, alternate));
  assert(due(deadline, alternate));
  assert(seconds(UINT32_MAX) == 4294967295000ULL);
  assert(minutes(UINT32_MAX) == 257698037700000ULL);
  return 0;
}

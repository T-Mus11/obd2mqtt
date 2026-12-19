#pragma once
#include <stdint.h>

namespace Mono {
using Tick = uint64_t;

// Nonzero scheduled deadlines are absolute monotonic times; zero means inactive.
inline bool due(Tick now, Tick deadline) { return now >= deadline; }
inline Tick remaining(Tick now, Tick deadline) { return deadline > now ? deadline - now : 0; }
inline Tick seconds(uint32_t s) { return Tick(s) * 1000ULL; }
inline Tick minutes(uint32_t m) { return Tick(m) * 60000ULL; }

// The real clock can return zero at boot. Never use zero to mean "not measured".
struct Stamp {
  Tick at = 0;
  bool valid = false;
  void set(Tick now) { at = now; valid = true; }
  void clear() { at = 0; valid = false; }
  Tick elapsed(Tick now) const { return valid && now >= at ? now - at : 0; }
  bool due(Tick now, Tick interval) const { return !valid || elapsed(now) >= interval; }
  Tick remaining(Tick now, Tick interval) const {
    return valid ? Mono::remaining(elapsed(now), interval) : 0;
  }
  int64_t ageSeconds(Tick now) const { return valid ? int64_t(elapsed(now) / 1000ULL) : -1; }
  bool within(Tick start, Tick end) const { return valid && at >= start && at <= end; }
};
}  // namespace Mono

#ifdef ARDUINO
#include <esp_timer.h>
#include <mutex>
namespace Mono {
// Espressif's native monotonic 64-bit microseconds since boot; not a cast of millis().
inline Tick now() { return static_cast<Tick>(esp_timer_get_time()) / 1000ULL; }

// Web/Arduino tasks can run on different cores; 64-bit access isn't atomic on ESP32.
class SharedDeadline {
  std::mutex lock_;
  Tick value_ = 0;
public:
  Tick get() { std::lock_guard<std::mutex> guard(lock_); return value_; }
  void set(Tick value) { std::lock_guard<std::mutex> guard(lock_); value_ = value; }
};
}  // namespace Mono
#endif

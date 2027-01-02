#pragma once
#include <stddef.h>
#include <stdint.h>
#include <cmath>

namespace EngineVoltage {
enum class Kind { Unknown, RpmZero, RpmNoData, RpmPositive };
struct Result {
  Kind kind;
  double rpm;
};
// Classify only the response to the actual standard Mode 01 PID 0C.
// No-data is explicitly an inference, not a confirmed stopped engine.
inline Result classify(float voltage, uint64_t voltageAgeMs, bool parsed, bool explicitNoData,
                       const uint8_t* bytes, size_t count) {
  if (!std::isfinite(voltage) || voltage <= 5 || voltage >= 20 || voltageAgeMs > 10000)
    return {Kind::Unknown, 0};
  if (!parsed) return {explicitNoData ? Kind::RpmNoData : Kind::Unknown, 0};
  if (!bytes || count < 4 || bytes[0] != 0x41 || bytes[1] != 0x0C)
    return {Kind::Unknown, 0};
  const double rpm = ((uint16_t(bytes[2]) << 8) | bytes[3]) / 4.0;
  return {rpm == 0 ? Kind::RpmZero : Kind::RpmPositive, rpm};
}

// Session-scoped, low/sleep-voltage-blocked first contact. The runtime
// observation is evidence of a later most-recent start, not a measured RPM=0.
struct PrestartCandidate {
  bool valid = false;
  float voltage = NAN;
  uint64_t sampleMs = 0;
  uint32_t sampleEpoch = 0;
  void clear() { *this = PrestartCandidate{}; }
  void remember(float v, uint64_t at, uint32_t epoch) {
    if (valid || !std::isfinite(v) || v <= 5 || v >= 20) return;
    valid = true; voltage = v; sampleMs = at; sampleEpoch = epoch;
  }
  bool infer(uint64_t evidenceMs, bool freshPositiveRpm, bool parsed,
             const uint8_t* bytes, size_t count, uint16_t& runtime) const {
    // 011F = seconds since engine start (16-bit). Reject saturated and
    // malformed replies; allow zero with positive RPM (first second).
    if (!valid || !freshPositiveRpm || !parsed || !bytes || count < 4 ||
        bytes[0] != 0x41 || bytes[1] != 0x1F || evidenceMs < sampleMs)
      return false;
    const uint64_t elapsed = evidenceMs - sampleMs;
    const uint16_t seconds = (uint16_t(bytes[2]) << 8) | bytes[3];
    // Match the existing 600-second session limit; allow >3 s uncertainty
    // for quantization/transport before inferring a later engine start.
    if (seconds == 0xFFFF || elapsed > 600000ULL ||
        elapsed <= uint64_t(seconds) * 1000ULL + 3000ULL) return false;
    runtime = seconds;
    return true;
  }
};
}

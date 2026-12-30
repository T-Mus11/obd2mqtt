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
}

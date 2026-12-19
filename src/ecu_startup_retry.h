#pragma once
#include "monotonic_time.h"

// Loop-task-owned policy. One bounded window per explicit OFF -> ON transition;
// only a newly validated ECU value closes it early (not ATRV or BLE/ELM replies).
class EcuStartupRetry {
  Mono::Stamp opened_;
public:
  void arm(Mono::Tick now) { opened_.set(now); }
  void cancel() { opened_.clear(); }

  // Return an absolute deadline, or 0 to keep ordinary scheduling.
  // A manual one-shot or alternate adapter must not affect the legacy window.
  Mono::Tick afterCycle(Mono::Tick now, bool automatic, bool tried,
                        bool fresh, bool canRetry) {
    if (!automatic) return 0;
    if (fresh) { cancel(); return 0; }
    if (!opened_.valid) return 0;
    const Mono::Tick elapsed = opened_.elapsed(now);
    if (elapsed >= Mono::seconds(180)) { cancel(); return 0; }
    if (!tried || !canRetry) return 0;
    // Do not schedule an accelerated attempt outside the original window.
    if (elapsed + Mono::seconds(10) >= Mono::seconds(180)) {
      cancel();
      return 0;
    }
    return now + Mono::seconds(10);
  }
};

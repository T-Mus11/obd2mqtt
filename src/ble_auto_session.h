#pragma once
#include "monotonic_time.h"
class BleAutoSession {
  Mono::Stamp absent_, last_, grant_;
  Mono::Tick started_=0, deadline_=0, cooldown_=0, nextAttempt_=0;
  bool active_=false;
public:
  bool active() const { return active_; }
  Mono::Tick started() const { return started_; }
  Mono::Tick remaining(Mono::Tick now) const { return active_ ? Mono::remaining(now,deadline_) : 0; }
  void finish(Mono::Tick now) {
    active_=false; absent_.clear(); last_.clear(); grant_.clear();
    cooldown_=now+Mono::seconds(300); nextAttempt_=0;
  }
  void invalidate(Mono::Tick now) {
    if (active_) finish(now);
    absent_.clear(); last_.clear(); grant_.clear();
  }
  bool observe(bool seen, Mono::Tick now) {
    if (active_ && !remaining(now)) finish(now);
    if (last_.due(now,Mono::seconds(15))) absent_.clear();
    last_.set(now);
    if (active_) {
      if (seen) grant_.set(now); else grant_.clear();
      return false;
    }
    if (!seen) { if (!absent_.valid) absent_.set(now); return false; }
    bool start=Mono::due(now,cooldown_) && absent_.valid && absent_.elapsed(now)>=Mono::seconds(180);
    absent_.clear();
    if (!start) return false;
    active_=true; started_=now; deadline_=now+Mono::seconds(600); nextAttempt_=now; grant_.set(now);
    return true;
  }
  bool takeGrant(Mono::Tick now) {
    bool ok=remaining(now) && Mono::due(now,nextAttempt_) && grant_.valid && grant_.elapsed(now)<=Mono::seconds(5);
    grant_.clear();
    if (ok) nextAttempt_=now+Mono::seconds(30); // faster passive scan must not accelerate OBD connections
    return ok;
  }
};

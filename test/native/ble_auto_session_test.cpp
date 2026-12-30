#include "ble_auto_session.h"
#include <cassert>
int main() {
  using Mono::seconds;
  // Boot is ready on the first completed positive scan, never without one.
  BleAutoSession boot;
  assert(!boot.takeGrant(0));
  assert(boot.observe(true,seconds(4)));
  assert(boot.takeGrant(seconds(4)));
  assert(boot.attempts()==1);
  boot.observe(true,seconds(9)); assert(!boot.takeGrant(seconds(9)));
  boot.observe(true,seconds(34)); assert(boot.takeGrant(seconds(34)));
  boot.observe(true,seconds(64)); assert(boot.takeGrant(seconds(64)));
  assert(boot.attemptsExhausted());
  boot.observe(true,seconds(94)); assert(!boot.takeGrant(seconds(94)));
  boot.finish(seconds(95));
  // Continuous advertising cannot restart a finished session.
  for (int i=1;i<=80;++i) assert(!boot.observe(true,seconds(95+i*5)));
  // A new ordinary arrival still requires a continuous 180 s absence.
  for (int i=1;i<=37;++i) assert(!boot.observe(false,seconds(495+i*5)));
  assert(boot.observe(true,seconds(685)));
  assert(boot.takeGrant(seconds(686)));
  assert(boot.attempts()==1);
  boot.invalidate(seconds(687));
  assert(!boot.active());
  assert(!boot.takeGrant(seconds(688)));
  // Poller::begin reloads the profile (invalidate), then arms boot exactly once.
  BleAutoSession reloaded;
  reloaded.invalidate(0);
  reloaded = BleAutoSession{};
  assert(reloaded.observe(true,seconds(4)));
  assert(reloaded.takeGrant(seconds(4)));
  // No 180-second boot delay even if the car was absent only briefly.
  BleAutoSession ready;
  assert(!ready.observe(false,seconds(4)));
  assert(ready.observe(true,seconds(9)));
  assert(ready.takeGrant(seconds(9)));
  // Cannot take a grant based on stale or negative observations.
  ready.observe(true,seconds(39)); assert(!ready.takeGrant(seconds(45)));
  ready.observe(false,seconds(46)); assert(!ready.takeGrant(seconds(46)));
  ready.observe(true,seconds(49)); assert(ready.takeGrant(seconds(49)));
  assert(ready.remaining(seconds(599))==seconds(10));
  assert(!ready.takeGrant(seconds(609)));
  ready.observe(true,seconds(609)); assert(!ready.active());
  // An invalidated startup never creates an unsolicited new allowance.
  BleAutoSession gap;
  gap.invalidate(0);
  gap.observe(false,seconds(1)); assert(!gap.observe(true,seconds(300)));
  // A qualified regular session around the 32-bit rollover.
  BleAutoSession rollover;
  const Mono::Tick origin=0xFFFFFFFFULL-seconds(100);
  rollover.invalidate(origin);
  for (int i=0;i<37;++i) rollover.observe(false,origin+seconds(i*5));
  assert(rollover.observe(true,origin+seconds(185)));
  assert(rollover.takeGrant(origin+seconds(186)));
}

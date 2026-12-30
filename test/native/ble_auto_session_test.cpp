#include "ble_auto_session.h"
#include <cassert>
int main() {
  using Mono::seconds;
  BleAutoSession s;
  assert(!s.observe(true, 0));
  assert(!s.takeGrant(1));
  for (int i=1;i<=37;++i) assert(!s.observe(false,seconds(i*5)));
  assert(s.observe(true,seconds(190)));
  assert(s.takeGrant(seconds(191)));
  s.observe(true,seconds(195)); assert(!s.takeGrant(seconds(195)));
  s.observe(true,seconds(220)); assert(!s.takeGrant(seconds(220)));
  s.observe(true,seconds(225)); assert(s.takeGrant(seconds(225)));
  s.observe(true,seconds(260)); assert(!s.takeGrant(seconds(266))); // stale positive
  s.observe(true,seconds(780));
  assert(s.remaining(seconds(780))==seconds(10)); // never extended
  assert(!s.takeGrant(seconds(790)));
  s.observe(true,seconds(790)); // timeout
  for (int i=1;i<=37;++i) s.observe(false,seconds(790+i*5));
  assert(!s.observe(true,seconds(980))); // cooldown
  for (int i=1;i<=37;++i) s.observe(false,seconds(980+i*5));
  assert(s.observe(true,seconds(1170)));
  s.invalidate(seconds(1171));
  assert(!s.active());
  assert(!s.takeGrant(seconds(1172)));
  BleAutoSession gap;
  gap.observe(false,0);
  assert(!gap.observe(true,seconds(300)));
  BleAutoSession rollover;
  const Mono::Tick origin=0xFFFFFFFFULL-seconds(100);
  for (int i=0;i<37;++i) rollover.observe(false,origin+seconds(i*5));
  assert(rollover.observe(true,origin+seconds(185)));
  assert(rollover.takeGrant(origin+seconds(186)));
}

#include "ble_auto_session.h"
#include <cassert>
int main() {
  using Mono::seconds;
  BleAutoSession s;
  assert(!s.observe(true, 0));
  assert(!s.takeGrant(1));
  for (int i=1;i<=7;++i) assert(!s.observe(false,seconds(i*30)));
  assert(s.observe(true, seconds(240)));
  assert(s.takeGrant(seconds(241)));
  assert(!s.takeGrant(seconds(241)));
  s.observe(true, seconds(270));
  assert(!s.takeGrant(seconds(276)));
  s.observe(true, seconds(300));
  assert(s.takeGrant(seconds(300)));
  s.observe(true, seconds(810));
  assert(s.remaining(seconds(810)) == seconds(30));
  assert(!s.takeGrant(seconds(840)));
  s.observe(true, seconds(840));
  for (int i=1;i<=7;++i) s.observe(false, seconds(840+i*30));
  assert(!s.observe(true, seconds(1080)));
  for (int i=1;i<=7;++i) s.observe(false, seconds(1080+i*30));
  assert(s.observe(true, seconds(1320)));
  s.invalidate(seconds(1321));
  assert(!s.active());
  assert(!s.takeGrant(seconds(1322)));
  BleAutoSession gap;
  gap.observe(false, 0);
  assert(!gap.observe(true, seconds(300)));
  BleAutoSession rollover;
  const Mono::Tick origin = 0xFFFFFFFFULL - seconds(100);
  for (int i=0;i<7;++i) rollover.observe(false, origin+seconds(i*30));
  assert(rollover.observe(true, origin+seconds(210)));
  assert(rollover.takeGrant(origin+seconds(211)));
}

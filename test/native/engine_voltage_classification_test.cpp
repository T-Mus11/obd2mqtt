#include "engine_voltage_classification.h"
#include <cassert>
int main() {
  using namespace EngineVoltage;
  const uint8_t stopped[]={0x41,0x0C,0,0};
  const uint8_t running[]={0x41,0x0C,0x0C,0x80};
  const uint8_t wrong[]={0x41,0x0D,0,0};
  assert(classify(12.5f,100,true,false,stopped,4).kind==Kind::RpmZero);
  auto r=classify(14.2f,200,true,false,running,4);
  assert(r.kind==Kind::RpmPositive && r.rpm==800);
  assert(classify(12.3f,200,false,true,nullptr,0).kind==Kind::RpmNoData);
  assert(classify(12.3f,200,false,false,nullptr,0).kind==Kind::Unknown);
  assert(classify(12.3f,10001,true,false,stopped,4).kind==Kind::Unknown);
  assert(classify(NAN,100,false,true,nullptr,0).kind==Kind::Unknown);
  assert(classify(12.3f,100,true,false,wrong,4).kind==Kind::Unknown);
  assert(classify(12.3f,100,true,false,stopped,2).kind==Kind::Unknown);

  // The actual 2027-01-02 cold start: blocked 11.5 V, runtime 10 s
  // reported 36 s after the original sample, no extra CAN request.
  PrestartCandidate candidate;
  const uint8_t runtime10[]={0x41,0x1F,0,10};
  const uint8_t runtime1200[]={0x41,0x1F,4,0xB0};
  const uint8_t runtime0[]={0x41,0x1F,0,0};
  const uint8_t saturated[]={0x41,0x1F,0xFF,0xFF};
  uint16_t seconds=999;
  assert(!candidate.infer(36000,true,true,runtime10,4,seconds));
  candidate.remember(NAN,0,100);
  candidate.remember(4.0f,0,100);
  candidate.remember(20.0f,0,100);
  assert(!candidate.valid);
  // Zero monotonic timestamp is legitimate at boot.
  candidate.remember(11.5f,0,1798889289U);
  candidate.remember(12.1f,2000,1798889291U);
  assert(candidate.valid && candidate.voltage==11.5f && candidate.sampleMs==0);
  assert(candidate.sampleEpoch==1798889289U);
  assert(candidate.infer(36000,true,true,runtime10,4,seconds) && seconds==10);
  // Already-running return, no fresh RPM, no data, wrong PID, short reply.
  assert(!candidate.infer(36000,true,true,runtime1200,4,seconds));
  assert(!candidate.infer(36000,false,true,runtime10,4,seconds));
  assert(!candidate.infer(36000,true,false,runtime10,4,seconds));
  assert(!candidate.infer(36000,true,true,running,4,seconds));
  assert(!candidate.infer(36000,true,true,runtime10,3,seconds));
  assert(!candidate.infer(36000,true,true,nullptr,4,seconds));
  assert(!candidate.infer(36000,true,true,saturated,4,seconds));
  // Conservative >3 s timing margin, zero runtime, session deadline.
  assert(!candidate.infer(13000,true,true,runtime10,4,seconds));
  assert(candidate.infer(13001,true,true,runtime10,4,seconds));
  assert(!candidate.infer(3000,true,true,runtime0,4,seconds));
  assert(candidate.infer(3001,true,true,runtime0,4,seconds) && seconds==0);
  assert(!candidate.infer(600001,true,true,runtime10,4,seconds));
  // Clearing on a newer off observation, session end/cancel or publication.
  candidate.clear();
  assert(!candidate.infer(36000,true,true,runtime10,4,seconds));
  // Long uptime and no monotonic time reversal.
  const uint64_t longUptime=0x100000000ULL+100;
  candidate.remember(11.5f,longUptime,0);
  assert(!candidate.infer(longUptime-1,true,true,runtime10,4,seconds));
  assert(candidate.infer(longUptime+36000,true,true,runtime10,4,seconds));
  candidate.clear();
}

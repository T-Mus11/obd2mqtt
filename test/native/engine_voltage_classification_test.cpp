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
}

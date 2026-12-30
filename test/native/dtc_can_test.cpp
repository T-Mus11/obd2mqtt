#include "dtc_can.h"
#include <cassert>
#include <iostream>
using namespace DtcCan;
int main() {
  assert(canProtocol("A6") && canProtocol("8\r\n") && !canProtocol("A3"));
  assert(parse("43 00 00 00\r>",3).status==Status::Ok);
  assert(parse("43 00",3).codes.empty());
  assert(parse("NO DATA",3).status==Status::NoData);
  assert(parse("43 02 01 33",3).status==Status::Invalid);
  assert(parse("43 01 00 00",3).status==Status::Invalid);
  assert(parse("7F 07 11",7).status==Status::Negative);
  assert(parse("43 00\rNO DATA",3).status==Status::Invalid);
  assert(parse("CAN ERROR",3).status==Status::Invalid);
  assert(parse("43 01 01 33",7).status==Status::Invalid);
  assert(parse("SEARCHING...\r43 01 01 33\r4302C1010133\r>",3).codes==(Codes{"P0133","U0101"}));
  assert(parse("47 01 01 33",7).codes==(Codes{"P0133"}));
  assert(parse("4A 01 C1 01",10).codes==(Codes{"U0101"}));
  assert(parse("00A\r0:430401330201\r1:C1018002",3).codes==(Codes{"B0002","P0133","P0201","U0101"}));
  assert(parse("00A\r0:430401330201",3).status==Status::Invalid);
  assert(parse("00A\r0:430401330201\r2:C1018002",3).status==Status::Invalid);
  assert(parse("430001",3).status==Status::Invalid);
  assert(additions({"P0133"},{"P0133","U0101"})==(Codes{"U0101"}));
  assert(additions({"P0133"},{"P0133"}).empty());
  assert(additions({},{"P0133"})==(Codes{"P0133"}));
  Codes saved;
  assert(decodeBaseline(encodeBaseline({"P0133","U0101"}),saved) && saved==(Codes{"P0133","U0101"}));
  assert(decodeBaseline("",saved) && saved.empty());
  assert(!decodeBaseline("PZ133;",saved));
  std::cout<<"PASS: CAN DTC parser, complete/partial/negative responses, dedup and persisted baseline\n";
}

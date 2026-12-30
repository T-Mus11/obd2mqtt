#pragma once
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

// ISO 15765, ELM CAF1/ATH0. Never infer a zero count from silence or partial data.
namespace DtcCan {
using Codes = std::vector<std::string>;
enum class Status { Ok, NoData, Negative, Invalid };
struct Result {
  Status status = Status::Invalid;
  Codes codes;
};
inline const char* statusName(Status s) {
  switch (s) {
    case Status::Ok: return "ok";
    case Status::NoData: return "no_data";
    case Status::Negative: return "negative_response";
    default: return "invalid_response";
  }
}
inline int hex(char c) {
  if (c >= '0' && c <= '9') return c-'0';
  if (c >= 'A' && c <= 'F') return c-'A'+10;
  return -1;
}
inline std::string compact(const std::string& str) {
  std::string out;
  for (char c : str) {
    if (c==' ' || c=='\t' || c=='>') continue;
    if (c>='a' && c<='z') c-=32;
    out+=c;
  }
  return out;
}
inline bool canProtocol(const std::string& raw) {
  std::string p=compact(raw);
  while (!p.empty() && (p.back()=='\r' || p.back()=='\n')) p.pop_back();
  if (p.size()==2 && p[0]=='A') p.erase(0,1);
  return p.size()==1 && p[0]>='6' && p[0]<='9';
}
inline bool bytes(const std::string& s, std::vector<uint8_t>& out) {
  if (s.empty() || s.size()%2) return false;
  for (size_t i=0;i<s.size();i+=2) {
    int a=hex(s[i]), b=hex(s[i+1]);
    if (a<0 || b<0) return false;
    out.push_back(uint8_t((a<<4)|b));
  }
  return true;
}
inline std::string decode(uint8_t a, uint8_t b) {
  static const char digits[]="0123456789ABCDEF";
  std::string code;
  code+="PCBU"[a>>6]; code+=digits[(a>>4)&3];
  code+=digits[a&15]; code+=digits[b>>4]; code+=digits[b&15];
  return code;
}
inline Status packet(const std::vector<uint8_t>& p, uint8_t mode, Codes& out) {
  if (p.size()>=3 && p[0]==0x7f && p[1]==mode) return Status::Negative;
  if (p.size()<2 || p[0]!=mode+0x40 || p[1]>64) return Status::Invalid;
  const size_t n=2+2*size_t(p[1]);
  if (p.size()<n) return Status::Invalid;
  // Some clones include zero/AA CAN padding. Reject non-padding extra bytes.
  for (size_t i=n;i<p.size();++i) if (p[i]!=0 && p[i]!=0xaa) return Status::Invalid;
  for (size_t i=2;i<n;i+=2) {
    if (p[i]==0 && p[i+1]==0) return Status::Invalid;
    auto c=decode(p[i],p[i+1]);
    if (std::find(out.begin(),out.end(),c)==out.end()) out.push_back(c);
    if (out.size()>64) return Status::Invalid;
  }
  return Status::Ok;
}
inline Result parse(const std::string& raw, uint8_t mode) {
  Result result;
  if (mode!=3 && mode!=7 && mode!=10) return result;
  if (raw.size()>8192) return result;
  const std::string echo=mode==3?"03":mode==7?"07":"0A";
  std::vector<uint8_t> multi;
  size_t expected=0, seq=0, pos=0;
  bool positive=false, noData=false;
  while (pos<raw.size()) {
    size_t end=raw.find_first_of("\r\n",pos);
    if (end==std::string::npos) end=raw.size();
    std::string line=compact(raw.substr(pos,end-pos)); pos=end+1;
    const std::string searching="SEARCHING...";
    if (line.compare(0,searching.size(),searching)==0) line.erase(0,searching.size());
    if (line.empty() || line==echo) continue;
    if (line=="NODATA") { noData=true; continue; }
    if (!expected && line.size()==3 && hex(line[0])>=0 && hex(line[1])>=0 && hex(line[2])>=0) {
      expected=size_t((hex(line[0])<<8)|(hex(line[1])<<4)|hex(line[2]));
      if (expected<2 || expected>130) return Result{};
      multi.clear(); seq=0; continue;
    }
    std::vector<uint8_t> single;
    if (expected) {
      if (line.size()<3 || line[1]!=':' || hex(line[0])!=int(seq%16)) return Result{};
      if (!bytes(line.substr(2),multi)) return Result{};
      ++seq;
      if (multi.size()<expected) continue;
      for (size_t i=expected;i<multi.size();++i)
        if (multi[i]!=0 && multi[i]!=0xaa) return Result{};
      multi.resize(expected); single.swap(multi); expected=0;
    } else {
      if (!bytes(line,single)) return Result{};
    }
    const Status st=packet(single,mode,result.codes);
    if (st!=Status::Ok) { Result fail; fail.status=st; return fail; }
    positive=true;
  }
  if (expected || (positive && noData)) return Result{};
  if (!positive) { result.status=noData?Status::NoData:Status::Invalid; return result; }
  std::sort(result.codes.begin(),result.codes.end());
  result.status=Status::Ok;
  return result;
}
inline Codes additions(const Codes& old, const Codes& now) {
  Codes out;
  for (const auto& c:now) if (std::find(old.begin(),old.end(),c)==old.end()) out.push_back(c);
  return out;
}
inline std::string encodeBaseline(const Codes& codes) {
  std::string out;
  for (const auto& c:codes) out+=c+";";
  return out;
}
inline bool decodeBaseline(const std::string& raw, Codes& codes) {
  codes.clear();
  if (raw.size()%6 || raw.size()>384) return false;
  for (size_t i=0;i<raw.size();i+=6) {
    if (std::string("PCBU").find(raw[i])==std::string::npos ||
        raw[i+1]<'0' || raw[i+1]>'3' || hex(raw[i+2])<0 ||
        hex(raw[i+3])<0 || hex(raw[i+4])<0 || raw[i+5]!=';') {
      codes.clear(); return false;
    }
    codes.push_back(raw.substr(i,5));
  }
  return true;
}
}

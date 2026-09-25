#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>
#include "retexcon/retexcon.hpp"

namespace rtc {
using Byte = uint8_t;
inline uint32_t u32(const Byte* p) { return uint32_t(p[0]) | (uint32_t(p[1])<<8) | (uint32_t(p[2])<<16) | (uint32_t(p[3])<<24); }
inline uint16_t u16(const Byte* p) { return uint16_t(p[0]) | (uint16_t(p[1])<<8); }
inline void put32(Byte* p,uint32_t v) { for(int i=0;i<4;i++)p[i]=Byte(v>>(i*8)); }
inline void put16(Byte* p,uint16_t v) { p[0]=Byte(v);p[1]=Byte(v>>8); }
inline uint64_t add64(uint64_t a,uint64_t b,const char* what) {
  if(b>UINT64_MAX-a)throw Error(std::string("overflow: ")+what);
  return a+b;
}
inline uint64_t mul64(uint64_t a,uint64_t b,const char* what) {
  if(b && a>UINT64_MAX/b)throw Error(std::string("overflow: ")+what);
  return a*b;
}
inline uint32_t ceildiv(uint32_t x,uint32_t y) {return x/y+(x%y!=0);}
inline Byte clamp8(int c){return Byte(std::clamp(c,0,255));}
struct Pixel { Byte r,g,b,a; };
static_assert(sizeof(Pixel)==4);
constexpr int TILE=120;
}

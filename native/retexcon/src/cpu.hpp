#pragma once
#include "dds.hpp"
namespace rtc {
using AstcPaletteSelector=uint32_t(*)(const Pixel*,const Pixel*,unsigned,Byte*);
uint32_t select_astc_palette_scalar(const Pixel*,const Pixel*,unsigned,Byte*);
struct CpuDispatch{
  BCColorDecoder decode_color;
  const char* name;
  AstcPaletteSelector select_astc_palette=select_astc_palette_scalar;
};
CpuDispatch choose_cpu(const std::string& request);
#ifdef RETEXCON_BUILD_SSSE3
void decode_bc_color_ssse3(const Byte*,Pixel*,bool);
#endif
#ifdef RETEXCON_BUILD_NEON
void decode_bc_color_neon(const Byte*,Pixel*,bool);
uint32_t select_astc_palette_neon(const Pixel*,const Pixel*,unsigned,Byte*);
#endif
}

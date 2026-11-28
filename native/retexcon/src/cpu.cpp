#include "cpu.hpp"
#if defined(RETEXCON_BUILD_NEON) && defined(__linux__)
#include <sys/auxv.h>
#if defined(__aarch64__)
#include <asm/hwcap.h>
#elif defined(__arm__)
#include <asm/hwcap.h>
#endif
#endif
namespace rtc {
uint32_t select_etc_scalar(const Pixel *pixels, const EtcPalette &palette, bool punchthrough,
                           Byte &best_table, Byte *selectors) {
  uint32_t overall = UINT32_MAX;
  for (unsigned table = 0; table < 8; table++) {
    uint32_t total = 0;
    Byte selected[8];
    for (unsigned texel = 0; texel < 8; texel++) {
      const Pixel &source = pixels[texel];
      if (punchthrough && source.a < 128) {
        selected[texel] = 2;
        continue;
      }
      uint32_t best = UINT32_MAX;
      unsigned index = 0;
      for (unsigned entry = 0; entry < 4; entry++) {
        if (punchthrough && entry == 2)
          continue;
        const Pixel &color = palette[table][entry];
        const int red = int(source.r) - color.r, green = int(source.g) - color.g,
                  blue = int(source.b) - color.b;
        const uint32_t error = uint32_t(red * red + green * green + blue * blue);
        if (error < best) {
          best = error;
          index = entry;
        }
      }
      total += best;
      selected[texel] = Byte(index);
      // A nonnegative partial error cannot beat the earlier table on a tie.
      if (total >= overall)
        break;
    }
    if (total < overall) {
      overall = total;
      best_table = Byte(table);
      std::copy_n(selected, 8, selectors);
    }
    if (!overall)
      break;
  }
  return overall;
}

uint32_t select_astc_palette_scalar(const Pixel *pixels, const Pixel *palette, unsigned count,
                                    Byte *selectors) {
  uint32_t total = 0;
  for (unsigned texel = 0; texel < 16; texel++) {
    uint32_t best = UINT32_MAX;
    for (unsigned entry = 0; entry < count; entry++) {
      const int red = int(pixels[texel].r) - palette[entry].r;
      const int green = int(pixels[texel].g) - palette[entry].g;
      const int blue = int(pixels[texel].b) - palette[entry].b;
      const int alpha = int(pixels[texel].a) - palette[entry].a;
      const uint32_t error = uint32_t(red * red + green * green + blue * blue + alpha * alpha);
      if (error < best) {
        best = error;
        selectors[texel] = Byte(entry);
      }
    }
    total += best;
  }
  return total;
}

CpuDispatch choose_cpu(const std::string &requested) {
  if (requested != "auto" && requested != "scalar" && requested != "neon" && requested != "ssse3")
    throw Error("--cpu expected auto, scalar, ssse3 or neon");
  if (requested == "scalar")
    return {decode_bc_color_scalar, "scalar"};
#ifdef RETEXCON_BUILD_SSSE3
  bool ssse3 = __builtin_cpu_supports("ssse3");
  if (ssse3 && (requested == "auto" || requested == "ssse3"))
    return {decode_bc_color_ssse3, "SSSE3"};
#endif
  if (requested == "ssse3")
    throw Error("SSSE3 requested but not available on this CPU/build");
#ifdef RETEXCON_BUILD_NEON
  bool available = false;
#if defined(__aarch64__)
  available = true; // NEON is mandatory in AArch64 user mode.
#elif defined(__arm__) && defined(__linux__) && defined(HWCAP_NEON)
  available = (getauxval(AT_HWCAP) & HWCAP_NEON) != 0;
#endif
  if (available && (requested == "auto" || requested == "neon"))
    return {decode_bc_color_neon, "NEON", select_astc_palette_neon, select_etc_neon};
#endif
  if (requested == "neon")
    throw Error("NEON requested but not available on this CPU/build");
  return {decode_bc_color_scalar, "scalar"};
}
}

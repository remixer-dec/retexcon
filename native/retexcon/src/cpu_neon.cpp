#include "cpu.hpp"
#include "cpu_palette.hpp"
#include <arm_neon.h>

namespace rtc {
namespace {
template <bool Punchthrough>
uint32_t select_etc(const Pixel *pixels, const EtcPalette &palette, Byte &best_table,
                    Byte *selectors) {
  // One lane per texel. RGB squared error needs 32 bits (3 * 255^2).
  const uint8x8x4_t channels = vld4_u8(reinterpret_cast<const Byte *>(pixels));
  const uint16x8_t alpha = vmovl_u8(channels.val[3]);
  const uint32x4_t visible[2] = {vcgeq_u32(vmovl_u16(vget_low_u16(alpha)), vdupq_n_u32(128)),
                                 vcgeq_u32(vmovl_u16(vget_high_u16(alpha)), vdupq_n_u32(128))};
  const uint8x8_t transparent = vclt_u8(channels.val[3], vdup_n_u8(128));
  uint32_t overall = UINT32_MAX;
  for (unsigned table = 0; table < 8; table++) {
    uint32x4_t best[2] = {vdupq_n_u32(UINT32_MAX), vdupq_n_u32(UINT32_MAX)};
    uint32x4_t indices[2] = {vdupq_n_u32(0), vdupq_n_u32(0)};
    for (unsigned entry = 0; entry < 4; entry++) {
      if constexpr (Punchthrough)
        if (entry == 2)
          continue;
      const Byte *color = reinterpret_cast<const Byte *>(&palette[table][entry]);
      uint32x4_t errors[2] = {vdupq_n_u32(0), vdupq_n_u32(0)};
      for (unsigned channel = 0; channel < 3; channel++) {
        const uint8x8_t difference = vabd_u8(channels.val[channel], vdup_n_u8(color[channel]));
        const uint16x8_t squared = vmull_u8(difference, difference);
        errors[0] = vaddw_u16(errors[0], vget_low_u16(squared));
        errors[1] = vaddw_u16(errors[1], vget_high_u16(squared));
      }
      for (unsigned group = 0; group < 2; group++) {
        const uint32x4_t improved = vcltq_u32(errors[group], best[group]);
        best[group] = vminq_u32(errors[group], best[group]);
        indices[group] = vbslq_u32(improved, vdupq_n_u32(entry), indices[group]);
      }
    }
    if constexpr (Punchthrough) {
      best[0] = vandq_u32(best[0], visible[0]);
      best[1] = vandq_u32(best[1], visible[1]);
    }
    const uint32x4_t sum = vaddq_u32(best[0], best[1]);
    const uint32x2_t pair = vadd_u32(vget_low_u32(sum), vget_high_u32(sum));
    const uint32_t total = vget_lane_u32(pair, 0) + vget_lane_u32(pair, 1);
    if (total < overall) {
      overall = total;
      best_table = Byte(table);
      const uint16x8_t selected = vcombine_u16(vmovn_u32(indices[0]), vmovn_u32(indices[1]));
      uint8x8_t packed = vmovn_u16(selected);
      if constexpr (Punchthrough)
        packed = vbsl_u8(transparent, vdup_n_u8(2), packed);
      vst1_u8(selectors, packed);
    }
    if (!overall)
      break;
  }
  return overall;
}
}

uint32_t select_etc_neon(const Pixel *pixels, const EtcPalette &palette, bool punchthrough,
                         Byte &best_table, Byte *selectors) {
  return punchthrough ? select_etc<true>(pixels, palette, best_table, selectors)
                      : select_etc<false>(pixels, palette, best_table, selectors);
}

uint32_t select_astc_palette_neon(const Pixel *pixels, const Pixel *palette, unsigned count,
                                  Byte *selectors) {
  const uint8x16x4_t channels = vld4q_u8(reinterpret_cast<const Byte *>(pixels));
  uint32x4_t best[4], indices[4];
  for (unsigned group = 0; group < 4; group++) {
    best[group] = vdupq_n_u32(UINT32_MAX);
    indices[group] = vdupq_n_u32(0);
  }
  for (unsigned entry = 0; entry < count; entry++) {
    uint32x4_t errors[4] = {vdupq_n_u32(0), vdupq_n_u32(0), vdupq_n_u32(0), vdupq_n_u32(0)};
    const Byte *color = reinterpret_cast<const Byte *>(palette + entry);
    for (unsigned channel = 0; channel < 4; channel++) {
      const uint8x16_t difference = vabdq_u8(channels.val[channel], vdupq_n_u8(color[channel]));
      const uint16x8_t low = vmovl_u8(vget_low_u8(difference));
      const uint16x8_t high = vmovl_u8(vget_high_u8(difference));
      errors[0] = vmlal_u16(errors[0], vget_low_u16(low), vget_low_u16(low));
      errors[1] = vmlal_u16(errors[1], vget_high_u16(low), vget_high_u16(low));
      errors[2] = vmlal_u16(errors[2], vget_low_u16(high), vget_low_u16(high));
      errors[3] = vmlal_u16(errors[3], vget_high_u16(high), vget_high_u16(high));
    }
    for (unsigned group = 0; group < 4; group++) {
      const uint32x4_t improved = vcltq_u32(errors[group], best[group]);
      best[group] = vminq_u32(errors[group], best[group]);
      indices[group] = vbslq_u32(improved, vdupq_n_u32(entry), indices[group]);
    }
  }
  const uint16x8_t low = vcombine_u16(vmovn_u32(indices[0]), vmovn_u32(indices[1]));
  const uint16x8_t high = vcombine_u16(vmovn_u32(indices[2]), vmovn_u32(indices[3]));
  vst1q_u8(selectors, vcombine_u8(vmovn_u16(low), vmovn_u16(high)));
  const uint32x4_t total = vaddq_u32(vaddq_u32(best[0], best[1]), vaddq_u32(best[2], best[3]));
  const uint32x2_t pair = vadd_u32(vget_low_u32(total), vget_high_u32(total));
  return vget_lane_u32(pair, 0) + vget_lane_u32(pair, 1);
}

// Selector gather is entirely SIMD: no per-pixel unpack/index stack stores.
// Scalar two-endpoint RGB565 expansion remains deliberately small and exact.
void decode_bc_color_neon(const Byte *p, Pixel *out, bool force4) {
  auto expand565 = [](uint16_t v) -> Pixel {
    int r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    return {Byte((r << 3) | (r >> 2)), Byte((g << 2) | (g >> 4)), Byte((b << 3) | (b >> 2)), 255};
  };
  uint16_t c0 = u16(p), c1 = u16(p + 2);
  Pixel colors[4]{expand565(c0), expand565(c1), {}, {}};
  if (force4 || c0 > c1) {
    for (int k = 0; k < 3; k++) {
      int a = reinterpret_cast<Byte *>(&colors[0])[k], b = reinterpret_cast<Byte *>(&colors[1])[k];
      reinterpret_cast<Byte *>(&colors[2])[k] = Byte((a * 2 + b) / 3);
      reinterpret_cast<Byte *>(&colors[3])[k] = Byte((a + b * 2) / 3);
    }
    colors[2].a = colors[3].a = 255;
  } else {
    for (int k = 0; k < 3; k++)
      reinterpret_cast<Byte *>(&colors[2])[k] =
          Byte((int(reinterpret_cast<Byte *>(&colors[0])[k]) +
                int(reinterpret_cast<Byte *>(&colors[1])[k])) /
               2);
    colors[2].a = 255;
    colors[3] = {0, 0, 0, 0};
  }
  const uint32_t packed = u32(p + 4);
  const uint8x16_t palette = vld1q_u8(reinterpret_cast<const Byte *>(colors));
#if !defined(__aarch64__)
  const uint8x8x2_t table{{vget_low_u8(palette), vget_high_u8(palette)}};
#endif
  for (unsigned batch = 0; batch < 4; batch++) {
    const auto &idx = detail::palette_shuffle[(packed >> (8 * batch)) & 255u];
    const uint8x16_t ids = vld1q_u8(idx.data());
#if defined(__aarch64__)
    vst1q_u8(reinterpret_cast<Byte *>(out + batch * 4), vqtbl1q_u8(palette, ids));
#else
    vst1_u8(reinterpret_cast<Byte *>(out + batch * 4), vtbl2_u8(table, vget_low_u8(ids)));
    vst1_u8(reinterpret_cast<Byte *>(out + batch * 4) + 8, vtbl2_u8(table, vget_high_u8(ids)));
#endif
  }
}
}

#pragma once
#include "common.hpp"

namespace rtc::detail {
// Four BC1 selectors are contained in one byte. Expand each selector to its
// RGBA palette byte indices at compile time, not in a scalar hot-path loop.
// Shared by both x86 and Arm 128-bit table-lookup implementations.
consteval auto make_shuffle_table() {
  std::array<std::array<Byte, 16>, 256> lut{};
  for (unsigned packed = 0; packed < 256; packed++)
    for (unsigned i = 0; i < 4; i++) {
      unsigned color = ((packed >> (2 * i)) & 3u) * 4;
      for (unsigned c = 0; c < 4; c++)
        lut[packed][i * 4 + c] = Byte(color + c);
    }
  return lut;
}

alignas(64) inline constexpr auto palette_shuffle = make_shuffle_table();
}

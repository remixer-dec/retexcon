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

inline uint32_t u32(const Byte *p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline uint16_t u16(const Byte *p) {
  return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

inline void put32(Byte *p, uint32_t v) {
  for (int i = 0; i < 4; i++)
    p[i] = Byte(v >> (i * 8));
}

inline void put16(Byte *p, uint16_t v) {
  p[0] = Byte(v);
  p[1] = Byte(v >> 8);
}

inline uint64_t add64(uint64_t a, uint64_t b, const char *what) {
  if (b > UINT64_MAX - a)
    throw Error(std::string("overflow: ") + what);
  return a + b;
}

inline uint64_t mul64(uint64_t a, uint64_t b, const char *what) {
  if (b && a > UINT64_MAX / b)
    throw Error(std::string("overflow: ") + what);
  return a * b;
}

inline uint32_t ceildiv(uint32_t x, uint32_t y) {
  return x / y + (x % y != 0);
}

inline Byte clamp8(int c) {
  return Byte(std::clamp(c, 0, 255));
}

// Compact per-block alpha presence index. Four 64-bit words hold one bit per
// alpha level 0..255, so min/max, "constant" and BC's binary (0/255) alphabet
// are decided with pure integer arithmetic: no 256-entry lookup table and no
// data-dependent search. `distinct()` uses the hardware popcount. This is the
// "compact alpha index" both BC seed extraction and the Transcode local-grid
// fallback build (DUALPLANE.md, PATHWAY.md Phase 6).
struct AlphaPresence {
  uint64_t levels[4]{};
  Byte minimum{255}, maximum{};

  void add(Byte a) {
    levels[a >> 6] |= uint64_t(1) << (a & 63u);
    minimum = std::min(minimum, a);
    maximum = std::max(maximum, a);
  }

  bool constant() const {
    return minimum == maximum;
  }

  bool binary() const {
    constexpr uint64_t zero = 1ull, top = 1ull << 63;
    return (levels[0] & ~zero) == 0 && levels[1] == 0 && levels[2] == 0 && (levels[3] & ~top) == 0;
  }

  int distinct() const {
    return __builtin_popcountll(levels[0]) + __builtin_popcountll(levels[1]) +
           __builtin_popcountll(levels[2]) + __builtin_popcountll(levels[3]);
  }
};

struct Pixel {
  Byte r, g, b, a;
};

static_assert(sizeof(Pixel) == 4);
constexpr int TILE = 120;
}

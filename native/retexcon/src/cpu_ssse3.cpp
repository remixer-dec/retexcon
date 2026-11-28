#include "cpu.hpp"
#include "cpu_palette.hpp"
#include <tmmintrin.h>
#include <cstring>

namespace rtc {
// Vectorized BC1 interpolation and selector expansion. Division by 3 is
// exact for 0..765 via mulhi(21846); output is byte-identical to scalar.
void decode_bc_color_ssse3(const Byte *p, Pixel *out, bool force4) {
  auto expand565 = [](uint16_t v) -> Pixel {
    int r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    return {Byte((r << 3) | (r >> 2)), Byte((g << 2) | (g >> 4)), Byte((b << 3) | (b >> 2)), 255};
  };
  uint16_t c0 = u16(p), c1 = u16(p + 2);
  Pixel colors[4]{expand565(c0), expand565(c1), {}, {}};
  const __m128i zero = _mm_setzero_si128();
  const __m128i a =
      _mm_unpacklo_epi8(_mm_cvtsi32_si128(int(u32(reinterpret_cast<Byte *>(&colors[0])))), zero);
  const __m128i b =
      _mm_unpacklo_epi8(_mm_cvtsi32_si128(int(u32(reinterpret_cast<Byte *>(&colors[1])))), zero);
  if (force4 || c0 > c1) {
    const __m128i two = _mm_set1_epi16(2);
    const __m128i div3 = _mm_set1_epi16(short(21846));
    __m128i m2 = _mm_mulhi_epu16(_mm_add_epi16(_mm_mullo_epi16(a, two), b), div3);
    __m128i m3 = _mm_mulhi_epu16(_mm_add_epi16(a, _mm_mullo_epi16(b, two)), div3);
    uint32_t v2 = uint32_t(_mm_cvtsi128_si32(_mm_packus_epi16(m2, zero)));
    uint32_t v3 = uint32_t(_mm_cvtsi128_si32(_mm_packus_epi16(m3, zero)));
    std::memcpy(&colors[2], &v2, 4);
    std::memcpy(&colors[3], &v3, 4);
    colors[2].a = colors[3].a = 255;
  } else {
    __m128i avg = _mm_srli_epi16(_mm_add_epi16(a, b), 1);
    uint32_t v = uint32_t(_mm_cvtsi128_si32(_mm_packus_epi16(avg, zero)));
    std::memcpy(&colors[2], &v, 4);
    colors[2].a = 255;
    colors[3] = {0, 0, 0, 0};
  }
  const uint32_t packed = u32(p + 4);
  const __m128i palette = _mm_loadu_si128(reinterpret_cast<const __m128i *>(colors));
  for (unsigned batch = 0; batch < 4; batch++) {
    const auto &indices = detail::palette_shuffle[(packed >> (batch * 8)) & 255u];
    const __m128i ids = _mm_loadu_si128(reinterpret_cast<const __m128i *>(indices.data()));
    _mm_storeu_si128(reinterpret_cast<__m128i *>(out + batch * 4), _mm_shuffle_epi8(palette, ids));
  }
}
}

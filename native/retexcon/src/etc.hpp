#pragma once
#include "common.hpp"

namespace rtc {
void encode_etc1(const Pixel *rgba, Quality q, Byte output[8]);
void encode_etc2a1(const Pixel *rgba, Quality q, Byte output[8]);
// Full alpha plus independently encoded RGB, including RGB under zero alpha.
void encode_etc2rgba(const Pixel *rgba, Quality q, Byte output[16]);
// Alpha half only, for callers that already encoded the shared ETC1 RGB half.
void encode_eac_alpha(const Pixel *rgba, Quality q, Byte output[8]);
// Independent restricted-mode decoder, also used to test bitstream/alpha correctness.
void decode_etc(const Byte block[8], bool punchthrough, Pixel out[16]);
void decode_etc2rgba(const Byte block[16], Pixel out[16]);
}

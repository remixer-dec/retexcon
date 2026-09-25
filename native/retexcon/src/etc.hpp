#pragma once
#include "common.hpp"
namespace rtc {
void encode_etc1(const Pixel* rgba,Quality q,Byte output[8]);
void encode_etc2a1(const Pixel* rgba,Quality q,Byte output[8]);
// Independent restricted-mode decoder, also used to test bitstream/alpha correctness.
void decode_etc(const Byte block[8],bool punchthrough,Pixel out[16]);
}

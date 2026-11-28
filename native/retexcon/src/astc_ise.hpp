#pragma once
#include <array>
#include <cstdint>

namespace rtc {
/*
  Bounded integer sequence encoding (ISE) for the ASTC bitstream, following
  the ASTC specification (C.2.12) and Arm's astc-encoder 5.7.0
  (astcenc_integer_sequence.cpp, Apache-2.0) bit-for-bit.

  This engine is self-contained on purpose: any quantization scheme is a data
  entry (a Format) and the whole implementation can be swapped here without
  touching encoder/decoder call sites. Values are plain ISE integers; the
  caller owns any level<->ISE scrambling and unquantization tables.

  Two stream placements are supported because the spec uses both:
    reversed=false: stream bit s sits at block bit  offset + s
                    (color endpoint streams, e.g. bit 17/29 forward)
    reversed=true : stream bit s sits at block bit  127 - offset - s
                    (weight streams, stored bit-reversed at the block top;
                    identical to astcenc's encode_ise + bitrev8 round-trip)
*/
namespace ise {

struct Format {
  int bits;   // direct bits carried per value (0..8)
  int trits;  // 1: groups of 5 values share one packed base-3 integer
  int quints; // 1: groups of 3 values share one packed base-5 integer
};

namespace detail {

inline void write_stream(uint8_t *block, int position, int count, unsigned value, bool reversed) {
  for (int bit = 0; bit < count; bit++)
    if (value & (1u << bit)) {
      const int spot = reversed ? 127 - (position + bit) : position + bit;
      block[spot / 8] |= uint8_t(1u << (spot % 8));
    }
}

constexpr std::array<uint8_t, 256> make_reverse8() {
  std::array<uint8_t, 256> table{};
  for (int value = 0; value < 256; value++) {
    unsigned reversed = 0;
    for (int bit = 0; bit < 8; bit++)
      reversed = (reversed << 1) | unsigned((value >> bit) & 1);
    table[value] = uint8_t(reversed);
  }
  return table;
}

inline constexpr auto reverse8 = make_reverse8();

/*
  O(1) counterpart of write_stream for direct (no trit/quint) fields of up to
  eight bits, which is every direct weight and QUANT_256 endpoint stream. The
  whole value is placed with a shift and at most two byte stores instead of one
  branch and store per bit. Reversed placement reverses the low `count` bits
  through a table so the descending block targets can be written ascending.
*/
inline void write_bits(uint8_t *block, int position, int count, unsigned value, bool reversed) {
  if (reversed) {
    value = unsigned(reverse8[value & 0xFFu]) >> (8 - count);
    position = 127 - (position + count - 1);
  }
  const int byte = position >> 3, shift = position & 7;
  const unsigned placed = value << shift;
  block[byte] |= uint8_t(placed);
  if (shift + count > 8)
    block[byte + 1] |= uint8_t(placed >> 8);
}

inline unsigned read_stream(const uint8_t *block, int position, int count, bool reversed) {
  // ISE fields contain at most eight bits. Read just the one or two bytes
  // covering the field, including fields that end at the block boundary.
  if (!count)
    return 0;
  if (reversed)
    position = 128 - position - count;
  const int byte = position >> 3, shift = position & 7;
  unsigned value = block[byte] >> shift;
  if (shift + count > 8)
    value |= unsigned(block[byte + 1]) << (8 - shift);
  value &= (1u << count) - 1;
  return reversed ? unsigned(reverse8[value]) >> (8 - count) : value;
}

// clang-format off
// Unpacked quint triplets <low,middle,high> for each packed value.
const uint8_t quints_of_integer[128][3]{
    {0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {3, 0, 0},
    {4, 0, 0}, {0, 4, 0}, {4, 4, 0}, {4, 4, 4},
    {0, 1, 0}, {1, 1, 0}, {2, 1, 0}, {3, 1, 0},
    {4, 1, 0}, {1, 4, 0}, {4, 4, 1}, {4, 4, 4},
    {0, 2, 0}, {1, 2, 0}, {2, 2, 0}, {3, 2, 0},
    {4, 2, 0}, {2, 4, 0}, {4, 4, 2}, {4, 4, 4},
    {0, 3, 0}, {1, 3, 0}, {2, 3, 0}, {3, 3, 0},
    {4, 3, 0}, {3, 4, 0}, {4, 4, 3}, {4, 4, 4},
    {0, 0, 1}, {1, 0, 1}, {2, 0, 1}, {3, 0, 1},
    {4, 0, 1}, {0, 4, 1}, {4, 0, 4}, {0, 4, 4},
    {0, 1, 1}, {1, 1, 1}, {2, 1, 1}, {3, 1, 1},
    {4, 1, 1}, {1, 4, 1}, {4, 1, 4}, {1, 4, 4},
    {0, 2, 1}, {1, 2, 1}, {2, 2, 1}, {3, 2, 1},
    {4, 2, 1}, {2, 4, 1}, {4, 2, 4}, {2, 4, 4},
    {0, 3, 1}, {1, 3, 1}, {2, 3, 1}, {3, 3, 1},
    {4, 3, 1}, {3, 4, 1}, {4, 3, 4}, {3, 4, 4},
    {0, 0, 2}, {1, 0, 2}, {2, 0, 2}, {3, 0, 2},
    {4, 0, 2}, {0, 4, 2}, {2, 0, 4}, {3, 0, 4},
    {0, 1, 2}, {1, 1, 2}, {2, 1, 2}, {3, 1, 2},
    {4, 1, 2}, {1, 4, 2}, {2, 1, 4}, {3, 1, 4},
    {0, 2, 2}, {1, 2, 2}, {2, 2, 2}, {3, 2, 2},
    {4, 2, 2}, {2, 4, 2}, {2, 2, 4}, {3, 2, 4},
    {0, 3, 2}, {1, 3, 2}, {2, 3, 2}, {3, 3, 2},
    {4, 3, 2}, {3, 4, 2}, {2, 3, 4}, {3, 3, 4},
    {0, 0, 3}, {1, 0, 3}, {2, 0, 3}, {3, 0, 3},
    {4, 0, 3}, {0, 4, 3}, {0, 0, 4}, {1, 0, 4},
    {0, 1, 3}, {1, 1, 3}, {2, 1, 3}, {3, 1, 3},
    {4, 1, 3}, {1, 4, 3}, {0, 1, 4}, {1, 1, 4},
    {0, 2, 3}, {1, 2, 3}, {2, 2, 3}, {3, 2, 3},
    {4, 2, 3}, {2, 4, 3}, {0, 2, 4}, {1, 2, 4},
    {0, 3, 3}, {1, 3, 3}, {2, 3, 3}, {3, 3, 3},
    {4, 3, 3}, {3, 4, 3}, {0, 3, 4}, {1, 3, 4}
};

// Unpacked trit quintuplets <low,...,high> for each packed value.
const uint8_t trits_of_integer[256][5]{
    {0, 0, 0, 0, 0}, {1, 0, 0, 0, 0}, {2, 0, 0, 0, 0}, {0, 0, 2, 0, 0},
    {0, 1, 0, 0, 0}, {1, 1, 0, 0, 0}, {2, 1, 0, 0, 0}, {1, 0, 2, 0, 0},
    {0, 2, 0, 0, 0}, {1, 2, 0, 0, 0}, {2, 2, 0, 0, 0}, {2, 0, 2, 0, 0},
    {0, 2, 2, 0, 0}, {1, 2, 2, 0, 0}, {2, 2, 2, 0, 0}, {2, 0, 2, 0, 0},
    {0, 0, 1, 0, 0}, {1, 0, 1, 0, 0}, {2, 0, 1, 0, 0}, {0, 1, 2, 0, 0},
    {0, 1, 1, 0, 0}, {1, 1, 1, 0, 0}, {2, 1, 1, 0, 0}, {1, 1, 2, 0, 0},
    {0, 2, 1, 0, 0}, {1, 2, 1, 0, 0}, {2, 2, 1, 0, 0}, {2, 1, 2, 0, 0},
    {0, 0, 0, 2, 2}, {1, 0, 0, 2, 2}, {2, 0, 0, 2, 2}, {0, 0, 2, 2, 2},
    {0, 0, 0, 1, 0}, {1, 0, 0, 1, 0}, {2, 0, 0, 1, 0}, {0, 0, 2, 1, 0},
    {0, 1, 0, 1, 0}, {1, 1, 0, 1, 0}, {2, 1, 0, 1, 0}, {1, 0, 2, 1, 0},
    {0, 2, 0, 1, 0}, {1, 2, 0, 1, 0}, {2, 2, 0, 1, 0}, {2, 0, 2, 1, 0},
    {0, 2, 2, 1, 0}, {1, 2, 2, 1, 0}, {2, 2, 2, 1, 0}, {2, 0, 2, 1, 0},
    {0, 0, 1, 1, 0}, {1, 0, 1, 1, 0}, {2, 0, 1, 1, 0}, {0, 1, 2, 1, 0},
    {0, 1, 1, 1, 0}, {1, 1, 1, 1, 0}, {2, 1, 1, 1, 0}, {1, 1, 2, 1, 0},
    {0, 2, 1, 1, 0}, {1, 2, 1, 1, 0}, {2, 2, 1, 1, 0}, {2, 1, 2, 1, 0},
    {0, 1, 0, 2, 2}, {1, 1, 0, 2, 2}, {2, 1, 0, 2, 2}, {1, 0, 2, 2, 2},
    {0, 0, 0, 2, 0}, {1, 0, 0, 2, 0}, {2, 0, 0, 2, 0}, {0, 0, 2, 2, 0},
    {0, 1, 0, 2, 0}, {1, 1, 0, 2, 0}, {2, 1, 0, 2, 0}, {1, 0, 2, 2, 0},
    {0, 2, 0, 2, 0}, {1, 2, 0, 2, 0}, {2, 2, 0, 2, 0}, {2, 0, 2, 2, 0},
    {0, 2, 2, 2, 0}, {1, 2, 2, 2, 0}, {2, 2, 2, 2, 0}, {2, 0, 2, 2, 0},
    {0, 0, 1, 2, 0}, {1, 0, 1, 2, 0}, {2, 0, 1, 2, 0}, {0, 1, 2, 2, 0},
    {0, 1, 1, 2, 0}, {1, 1, 1, 2, 0}, {2, 1, 1, 2, 0}, {1, 1, 2, 2, 0},
    {0, 2, 1, 2, 0}, {1, 2, 1, 2, 0}, {2, 2, 1, 2, 0}, {2, 1, 2, 2, 0},
    {0, 2, 0, 2, 2}, {1, 2, 0, 2, 2}, {2, 2, 0, 2, 2}, {2, 0, 2, 2, 2},
    {0, 0, 0, 0, 2}, {1, 0, 0, 0, 2}, {2, 0, 0, 0, 2}, {0, 0, 2, 0, 2},
    {0, 1, 0, 0, 2}, {1, 1, 0, 0, 2}, {2, 1, 0, 0, 2}, {1, 0, 2, 0, 2},
    {0, 2, 0, 0, 2}, {1, 2, 0, 0, 2}, {2, 2, 0, 0, 2}, {2, 0, 2, 0, 2},
    {0, 2, 2, 0, 2}, {1, 2, 2, 0, 2}, {2, 2, 2, 0, 2}, {2, 0, 2, 0, 2},
    {0, 0, 1, 0, 2}, {1, 0, 1, 0, 2}, {2, 0, 1, 0, 2}, {0, 1, 2, 0, 2},
    {0, 1, 1, 0, 2}, {1, 1, 1, 0, 2}, {2, 1, 1, 0, 2}, {1, 1, 2, 0, 2},
    {0, 2, 1, 0, 2}, {1, 2, 1, 0, 2}, {2, 2, 1, 0, 2}, {2, 1, 2, 0, 2},
    {0, 2, 2, 2, 2}, {1, 2, 2, 2, 2}, {2, 2, 2, 2, 2}, {2, 0, 2, 2, 2},
    {0, 0, 0, 0, 1}, {1, 0, 0, 0, 1}, {2, 0, 0, 0, 1}, {0, 0, 2, 0, 1},
    {0, 1, 0, 0, 1}, {1, 1, 0, 0, 1}, {2, 1, 0, 0, 1}, {1, 0, 2, 0, 1},
    {0, 2, 0, 0, 1}, {1, 2, 0, 0, 1}, {2, 2, 0, 0, 1}, {2, 0, 2, 0, 1},
    {0, 2, 2, 0, 1}, {1, 2, 2, 0, 1}, {2, 2, 2, 0, 1}, {2, 0, 2, 0, 1},
    {0, 0, 1, 0, 1}, {1, 0, 1, 0, 1}, {2, 0, 1, 0, 1}, {0, 1, 2, 0, 1},
    {0, 1, 1, 0, 1}, {1, 1, 1, 0, 1}, {2, 1, 1, 0, 1}, {1, 1, 2, 0, 1},
    {0, 2, 1, 0, 1}, {1, 2, 1, 0, 1}, {2, 2, 1, 0, 1}, {2, 1, 2, 0, 1},
    {0, 0, 1, 2, 2}, {1, 0, 1, 2, 2}, {2, 0, 1, 2, 2}, {0, 1, 2, 2, 2},
    {0, 0, 0, 1, 1}, {1, 0, 0, 1, 1}, {2, 0, 0, 1, 1}, {0, 0, 2, 1, 1},
    {0, 1, 0, 1, 1}, {1, 1, 0, 1, 1}, {2, 1, 0, 1, 1}, {1, 0, 2, 1, 1},
    {0, 2, 0, 1, 1}, {1, 2, 0, 1, 1}, {2, 2, 0, 1, 1}, {2, 0, 2, 1, 1},
    {0, 2, 2, 1, 1}, {1, 2, 2, 1, 1}, {2, 2, 2, 1, 1}, {2, 0, 2, 1, 1},
    {0, 0, 1, 1, 1}, {1, 0, 1, 1, 1}, {2, 0, 1, 1, 1}, {0, 1, 2, 1, 1},
    {0, 1, 1, 1, 1}, {1, 1, 1, 1, 1}, {2, 1, 1, 1, 1}, {1, 1, 2, 1, 1},
    {0, 2, 1, 1, 1}, {1, 2, 1, 1, 1}, {2, 2, 1, 1, 1}, {2, 1, 2, 1, 1},
    {0, 1, 1, 2, 2}, {1, 1, 1, 2, 2}, {2, 1, 1, 2, 2}, {1, 1, 2, 2, 2},
    {0, 0, 0, 2, 1}, {1, 0, 0, 2, 1}, {2, 0, 0, 2, 1}, {0, 0, 2, 2, 1},
    {0, 1, 0, 2, 1}, {1, 1, 0, 2, 1}, {2, 1, 0, 2, 1}, {1, 0, 2, 2, 1},
    {0, 2, 0, 2, 1}, {1, 2, 0, 2, 1}, {2, 2, 0, 2, 1}, {2, 0, 2, 2, 1},
    {0, 2, 2, 2, 1}, {1, 2, 2, 2, 1}, {2, 2, 2, 2, 1}, {2, 0, 2, 2, 1},
    {0, 0, 1, 2, 1}, {1, 0, 1, 2, 1}, {2, 0, 1, 2, 1}, {0, 1, 2, 2, 1},
    {0, 1, 1, 2, 1}, {1, 1, 1, 2, 1}, {2, 1, 1, 2, 1}, {1, 1, 2, 2, 1},
    {0, 2, 1, 2, 1}, {1, 2, 1, 2, 1}, {2, 2, 1, 2, 1}, {2, 1, 2, 2, 1},
    {0, 2, 1, 2, 2}, {1, 2, 1, 2, 2}, {2, 2, 1, 2, 2}, {2, 1, 2, 2, 2},
    {0, 0, 0, 1, 2}, {1, 0, 0, 1, 2}, {2, 0, 0, 1, 2}, {0, 0, 2, 1, 2},
    {0, 1, 0, 1, 2}, {1, 1, 0, 1, 2}, {2, 1, 0, 1, 2}, {1, 0, 2, 1, 2},
    {0, 2, 0, 1, 2}, {1, 2, 0, 1, 2}, {2, 2, 0, 1, 2}, {2, 0, 2, 1, 2},
    {0, 2, 2, 1, 2}, {1, 2, 2, 1, 2}, {2, 2, 2, 1, 2}, {2, 0, 2, 1, 2},
    {0, 0, 1, 1, 2}, {1, 0, 1, 1, 2}, {2, 0, 1, 1, 2}, {0, 1, 2, 1, 2},
    {0, 1, 1, 1, 2}, {1, 1, 1, 1, 2}, {2, 1, 1, 1, 2}, {1, 1, 2, 1, 2},
    {0, 2, 1, 1, 2}, {1, 2, 1, 1, 2}, {2, 2, 1, 1, 2}, {2, 1, 2, 1, 2},
    {0, 2, 2, 2, 2}, {1, 2, 2, 2, 2}, {2, 2, 2, 2, 2}, {2, 1, 2, 2, 2},
};

// Packed-value inverses (index: t0+3t1+9t2+27t3+81t4 / q0+5q1+25q2).
const uint8_t integer_of_trits[243]{
    0, 1, 2, 4, 5, 6, 8, 9, 10, 16, 17, 18, 20, 21, 22, 24,
    25, 26, 3, 7, 15, 19, 23, 27, 12, 13, 14, 32, 33, 34, 36, 37,
    38, 40, 41, 42, 48, 49, 50, 52, 53, 54, 56, 57, 58, 35, 39, 47,
    51, 55, 59, 44, 45, 46, 64, 65, 66, 68, 69, 70, 72, 73, 74, 80,
    81, 82, 84, 85, 86, 88, 89, 90, 67, 71, 79, 83, 87, 91, 76, 77,
    78, 128, 129, 130, 132, 133, 134, 136, 137, 138, 144, 145, 146, 148, 149, 150,
    152, 153, 154, 131, 135, 143, 147, 151, 155, 140, 141, 142, 160, 161, 162, 164,
    165, 166, 168, 169, 170, 176, 177, 178, 180, 181, 182, 184, 185, 186, 163, 167,
    175, 179, 183, 187, 172, 173, 174, 192, 193, 194, 196, 197, 198, 200, 201, 202,
    208, 209, 210, 212, 213, 214, 216, 217, 218, 195, 199, 207, 211, 215, 219, 204,
    205, 206, 96, 97, 98, 100, 101, 102, 104, 105, 106, 112, 113, 114, 116, 117,
    118, 120, 121, 122, 99, 103, 111, 115, 119, 123, 108, 109, 110, 224, 225, 226,
    228, 229, 230, 232, 233, 234, 240, 241, 242, 244, 245, 246, 248, 249, 250, 227,
    231, 239, 243, 247, 251, 236, 237, 238, 28, 29, 30, 60, 61, 62, 92, 93,
    94, 156, 157, 158, 188, 189, 190, 220, 221, 222, 31, 63, 127, 159, 191, 255,
    252, 253, 254
};
const uint8_t integer_of_quints[125]{
    0, 1, 2, 3, 4, 8, 9, 10, 11, 12, 16, 17, 18, 19, 20, 24,
    25, 26, 27, 28, 5, 13, 21, 29, 6, 32, 33, 34, 35, 36, 40, 41,
    42, 43, 44, 48, 49, 50, 51, 52, 56, 57, 58, 59, 60, 37, 45, 53,
    61, 14, 64, 65, 66, 67, 68, 72, 73, 74, 75, 76, 80, 81, 82, 83,
    84, 88, 89, 90, 91, 92, 69, 77, 85, 93, 22, 96, 97, 98, 99, 100,
    104, 105, 106, 107, 108, 112, 113, 114, 115, 116, 120, 121, 122, 123, 124, 101,
    109, 117, 125, 30, 102, 103, 70, 71, 38, 110, 111, 78, 79, 46, 118, 119,
    86, 87, 54, 126, 127, 94, 95, 62, 39, 47, 55, 63, 31
};
// clang-format on

} // namespace detail

inline int bit_count(const Format &f, int count) {
  if (f.trits)
    return (count / 5) * (3 * (f.bits + 2) + 2 * (f.bits + 1)) + (count % 5 ? f.bits + 2 : 0);
  if (f.quints)
    return (count / 3) * ((f.bits + 3) + 2 * (f.bits + 2)) + (count % 3 ? f.bits + 3 : 0);
  return count * f.bits;
}

/*
  Pack `count` ISE integers into the block. Group layout per the spec:
  trits:  per 5 values the shared packed integer T is split 2,2,1,2,1 bits
          after each value's low `bits` bits; a partial tail group carries
          2,2,1,2 bits for the values present.
  quints: per 3 values the shared packed integer T is split 3,2,2 bits; a
          partial tail group carries 3,2 bits.
*/
inline void pack(const Format &f, int count, const uint8_t *values, uint8_t *block, int offset,
                 bool reversed) {
  const int bits = f.bits, mask = (1 << bits) - 1;
  int position = offset, index = 0;
  if (f.trits) {
    for (int group = 0; group < count / 5; group++) {
      const uint8_t packed =
          detail::integer_of_trits[(values[index + 4] >> bits) * 81 +
                                   (values[index + 3] >> bits) * 27 +
                                   (values[index + 2] >> bits) * 9 +
                                   (values[index + 1] >> bits) * 3 + (values[index] >> bits)];
      detail::write_stream(block, position, bits + 2,
                           unsigned(values[index] & mask) | unsigned(packed & 3) << bits, reversed);
      position += bits + 2;
      index++;
      detail::write_stream(block, position, bits + 2,
                           unsigned(values[index] & mask) | unsigned((packed >> 2) & 3) << bits,
                           reversed);
      position += bits + 2;
      index++;
      detail::write_stream(block, position, bits + 1,
                           unsigned(values[index] & mask) | unsigned((packed >> 4) & 1) << bits,
                           reversed);
      position += bits + 1;
      index++;
      detail::write_stream(block, position, bits + 2,
                           unsigned(values[index] & mask) | unsigned((packed >> 5) & 3) << bits,
                           reversed);
      position += bits + 2;
      index++;
      detail::write_stream(block, position, bits + 1,
                           unsigned(values[index] & mask) | unsigned((packed >> 7) & 1) << bits,
                           reversed);
      position += bits + 1;
      index++;
    }
    if (index < count) {
      const int remain = count - index;
      uint8_t packed = detail::integer_of_trits[(values[index] >> bits)];
      // Tail groups hold at most 4 values; T's high trit stays zero.
      if (remain > 1)
        packed =
            detail::integer_of_trits[(values[index + 1] >> bits) * 3 + (values[index] >> bits)];
      if (remain > 2)
        packed =
            detail::integer_of_trits[(values[index + 2] >> bits) * 9 +
                                     (values[index + 1] >> bits) * 3 + (values[index] >> bits)];
      if (remain > 3)
        packed =
            detail::integer_of_trits[(values[index + 3] >> bits) * 27 +
                                     (values[index + 2] >> bits) * 9 +
                                     (values[index + 1] >> bits) * 3 + (values[index] >> bits)];
      static const int tbits[4]{2, 2, 1, 2}, tshift[4]{0, 2, 4, 5};
      for (int j = 0; j < remain; j++, index++) {
        detail::write_stream(block, position, bits + tbits[j],
                             unsigned(values[index] & mask) |
                                 unsigned(((packed >> tshift[j]) & ((1 << tbits[j]) - 1)) << bits),
                             reversed);
        position += bits + tbits[j];
      }
    }
  } else if (f.quints) {
    for (int group = 0; group < count / 3; group++) {
      const uint8_t packed =
          detail::integer_of_quints[(values[index + 2] >> bits) * 25 +
                                    (values[index + 1] >> bits) * 5 + (values[index] >> bits)];
      detail::write_stream(block, position, bits + 3,
                           unsigned(values[index] & mask) | unsigned(packed & 7) << bits, reversed);
      position += bits + 3;
      index++;
      detail::write_stream(block, position, bits + 2,
                           unsigned(values[index] & mask) | unsigned((packed >> 3) & 3) << bits,
                           reversed);
      position += bits + 2;
      index++;
      detail::write_stream(block, position, bits + 2,
                           unsigned(values[index] & mask) | unsigned((packed >> 5) & 3) << bits,
                           reversed);
      position += bits + 2;
      index++;
    }
    if (index < count) {
      const int remain = count - index;
      uint8_t packed = detail::integer_of_quints[values[index] >> bits];
      if (remain > 1)
        packed =
            detail::integer_of_quints[(values[index + 1] >> bits) * 5 + (values[index] >> bits)];
      if (remain > 2)
        packed =
            detail::integer_of_quints[(values[index + 2] >> bits) * 25 +
                                      (values[index + 1] >> bits) * 5 + (values[index] >> bits)];
      static const int qbits[3]{3, 2, 2}, qshift[3]{0, 3, 5};
      for (int j = 0; j < remain; j++, index++) {
        detail::write_stream(block, position, bits + qbits[j],
                             unsigned(values[index] & mask) |
                                 unsigned(((packed >> qshift[j]) & ((1 << qbits[j]) - 1)) << bits),
                             reversed);
        position += bits + qbits[j];
      }
    }
  } else {
    for (int index = 0; index < count; index++)
      detail::write_bits(block, position + index * bits, bits, values[index], reversed);
  }
}

/*
  Inverse of pack(). Truncated tail groups decode through the trit/quint
  tables exactly like astcenc's decode_ise: a partially-used packed value may
  carry high-order trits/quints for absent elements and those are ignored
  (there is no invalid encoding to reject). Returns false only on internal
  range violations; valid block data always decodes.
*/
inline bool unpack(const Format &f, int count, const uint8_t *block, int offset, bool reversed,
                   uint8_t *values) {
  const int bits = f.bits, mask = (1 << bits) - 1;
  int position = offset, index = 0;
  if (f.trits) {
    for (int group = 0; group < count / 5; group++) {
      const unsigned p0 = detail::read_stream(block, position, bits + 2, reversed);
      position += bits + 2;
      const unsigned p1 = detail::read_stream(block, position, bits + 2, reversed);
      position += bits + 2;
      const unsigned p2 = detail::read_stream(block, position, bits + 1, reversed);
      position += bits + 1;
      const unsigned p3 = detail::read_stream(block, position, bits + 2, reversed);
      position += bits + 2;
      const unsigned p4 = detail::read_stream(block, position, bits + 1, reversed);
      position += bits + 1;
      const unsigned packed = (p0 >> bits) | ((p1 >> bits) << 2) | ((p2 >> bits) << 4) |
                              ((p3 >> bits) << 5) | ((p4 >> bits) << 7);
      const uint8_t *trits = detail::trits_of_integer[packed];
      const unsigned extras[5]{p0, p1, p2, p3, p4};
      for (int element = 0; element < 5; element++, index++)
        values[index] = uint8_t((trits[element] << bits) | (extras[element] & mask));
    }
    if (index < count) {
      const int remain = count - index;
      unsigned packed = 0;
      static const int tbits[4]{2, 2, 1, 2}, tshift[4]{0, 2, 4, 5};
      for (int j = 0; j < remain; j++, index++) {
        const unsigned part = detail::read_stream(block, position, bits + tbits[j], reversed);
        position += bits + tbits[j];
        packed |= ((part >> bits) & ((1u << tbits[j]) - 1)) << tshift[j];
        values[index] = uint8_t(part & mask);
      }
      const uint8_t *trits = detail::trits_of_integer[packed];
      for (int j = 0; j < remain; j++)
        values[index - remain + j] |= uint8_t(trits[j] << bits);
    }
  } else if (f.quints) {
    for (int group = 0; group < count / 3; group++) {
      const unsigned p0 = detail::read_stream(block, position, bits + 3, reversed);
      position += bits + 3;
      const unsigned p1 = detail::read_stream(block, position, bits + 2, reversed);
      position += bits + 2;
      const unsigned p2 = detail::read_stream(block, position, bits + 2, reversed);
      position += bits + 2;
      const unsigned packed = (p0 >> bits) | ((p1 >> bits) << 3) | ((p2 >> bits) << 5);
      const uint8_t *quints = detail::quints_of_integer[packed];
      const unsigned extras[3]{p0, p1, p2};
      for (int element = 0; element < 3; element++, index++)
        values[index] = uint8_t((quints[element] << bits) | (extras[element] & mask));
    }
    if (index < count) {
      const int remain = count - index;
      unsigned packed = 0;
      static const int qbits[3]{3, 2, 2}, qshift[3]{0, 3, 5};
      for (int j = 0; j < remain; j++, index++) {
        const unsigned part = detail::read_stream(block, position, bits + qbits[j], reversed);
        position += bits + qbits[j];
        packed |= ((part >> bits) & ((1u << qbits[j]) - 1)) << qshift[j];
        values[index] = uint8_t(part & mask);
      }
      const uint8_t *quints = detail::quints_of_integer[packed];
      for (int j = 0; j < remain; j++)
        values[index - remain + j] |= uint8_t(quints[j] << bits);
    }
  } else {
    for (int i = 0; i < count; i++)
      values[i] = uint8_t(detail::read_stream(block, position + i * bits, bits, reversed));
  }
  return true;
}

} // namespace ise
} // namespace rtc

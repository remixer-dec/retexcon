#include "astc_native.hpp"
#include "astc_ise.hpp"
#include "cpu.hpp"
#include <cmath>
#include <cstring>
#if defined(__ARM_NEON) || defined(__ARM_NEON__) || defined(__aarch64__)
#include <arm_neon.h>
#endif
#ifdef ASTC_PROF
#include <chrono>
long long g_prof_rank = 0, g_prof_endpoints = 0, g_prof_assign = 0, g_prof_refine = 0,
          g_prof_rgberr = 0, g_prof_pack = 0, g_prof_subsets = 0, g_prof_cand = 0, g_prof_2p = 0,
          g_prof_1p = 0, g_prof_admit = 0, g_prof_enter = 0, g_prof_fits = 0, g_prof_accept = 0,
          g_prof_cand_reject = 0, g_prof_prep = 0, g_prof_1p_be = 0, g_prof_1p_pass = 0,
          g_prof_1p_dual = 0, g_prof_1p_entry = 0;
#define PROF_T(v) auto v = std::chrono::steady_clock::now()
#define PROF_A(acc, t0)                                                                          \
  acc += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - \
                                                              (t0))                              \
             .count()
#define PROF_C(acc) acc++;
#else
#define PROF_T(v) ((void)0)
#define PROF_A(acc, t0) ((void)0)
#define PROF_C(acc) ((void)0)
#endif
namespace rtc {
Pixel bc_color_to_pixel(uint16_t color, int alpha);

namespace {
// Tuning constants. They are overridable at compile time so a policy can be
// swept without editing the source; the defaults are the shipped Balanced
// configuration (see the "Performance" section of RESEARCH.md).
//   ASTC_PCA_ITERS   power-iteration count of the 4D endpoint PCA (estimation)
//   ASTC_DUAL_PASSES k-means-style passes of the dual-plane endpoint fit
//   ASTC_DUAL_RGB/ALPHA  whether to attempt the RGB / alpha dual-plane block
#ifndef ASTC_PCA_ITERS
#define ASTC_PCA_ITERS 2
#endif
#ifndef ASTC_DUAL_PASSES
#define ASTC_DUAL_PASSES 2
#endif
#ifndef ASTC_DUAL_RGB
#define ASTC_DUAL_RGB 1
#endif
#ifndef ASTC_DUAL_ALPHA
#define ASTC_DUAL_ALPHA 1
#endif
constexpr uint16_t BLOCK_MODE = 0x042;
constexpr uint16_t RGB_BLOCK_MODE = 0x053;
constexpr uint16_t RGB5_BLOCK_MODE = 0x052; // 4x4 single plane, quint weight ISE (QUANT_5)
constexpr uint16_t DUAL_BLOCK_MODE = 0x441;
constexpr uint16_t RGBA_ISE_BLOCK_MODE = 0x241; // 4x4 single plane, quint+1 bit weights, CEM 12
constexpr uint16_t RGB_ISE_BLOCK_MODE = 0x251;  // 4x4 single plane, trit+2 bit weights, CEM 8
constexpr int WEIGHTS4[4] = {0, 21, 43, 64};
constexpr int WEIGHTS5[5] = {0, 16, 32, 48, 64};
constexpr int WEIGHTS8[8] = {0, 9, 18, 27, 37, 46, 55, 64};
constexpr int WEIGHTS10[10] = {0, 7, 14, 21, 28, 36, 43, 50, 57, 64};
constexpr int WEIGHTS12[12] = {0, 5, 11, 17, 23, 28, 36, 41, 47, 53, 59, 64};
enum class WeightPacking { Direct, Trit, Quint };

/*
  Weight quantization scheme. Weight grids always store quantization levels
  (0..count-1); `values` unquantizes a level to 0..64, `scramble`/`unscramble`
  map levels to ISE integers and back (null = identity). The bitstream
  placement of the ISE stream is derived from `packing`.
*/
struct WeightEncoding {
  uint16_t mode;
  int bits, count;
  const int *values;
  const uint8_t *scramble;   // level -> ISE integer; null = identity
  const uint8_t *unscramble; // ISE integer -> level; null = identity
  WeightPacking packing;
  int cem; // endpoint color endpoint mode (8: RGB, 12: RGBA)
};

constexpr WeightEncoding RGBA_WEIGHTS{
    BLOCK_MODE, 2, 4, WEIGHTS4, nullptr, nullptr, WeightPacking::Direct, 12};
// CEM 8 form of the same 0x042 block: 4x4 grid, 2-bit direct weights (QUANT_4),
// but only the six RGB endpoints. For opaque blocks it decodes to identical RGB
// with alpha 255, and it is the semantically correct direct mode there; it is
// the registered counterpart the BC1 direct constructor may emit.
constexpr WeightEncoding RGB4_WEIGHTS{
    BLOCK_MODE, 2, 4, WEIGHTS4, nullptr, nullptr, WeightPacking::Direct, 8};
constexpr WeightEncoding RGB5_WEIGHTS{RGB5_BLOCK_MODE,      0, 5, WEIGHTS5, nullptr, nullptr,
                                      WeightPacking::Quint, 12};
constexpr WeightEncoding RGB_WEIGHTS{RGB_BLOCK_MODE,        3, 8, WEIGHTS8, nullptr, nullptr,
                                     WeightPacking::Direct, 8};
// Same mode 0x053 and 8-level weight set as RGB_WEIGHTS, but carrying RGBA
// endpoints: the single-partition CEM12 form of 0x053. decode_block_mode_2d
// gives QUANT_8 weights (48 bits) and leaves color_bits = 111 - 48 = 63, so the
// endpoint quant is QUANT_192 (see single_partition_endpoints).
constexpr WeightEncoding RGBA8_WEIGHTS{RGB_BLOCK_MODE,        3, 8, WEIGHTS8, nullptr, nullptr,
                                       WeightPacking::Direct, 12};
constexpr uint8_t SCRAMBLE10[10] = {0, 2, 4, 6, 8, 9, 7, 5, 3, 1};
constexpr uint8_t UNSCRAMBLE10[10] = {0, 9, 1, 8, 2, 7, 3, 6, 4, 5};
constexpr uint8_t SCRAMBLE12[12] = {0, 4, 8, 2, 6, 10, 11, 7, 3, 9, 5, 1};
constexpr uint8_t UNSCRAMBLE12[12] = {0, 11, 3, 8, 1, 10, 4, 7, 2, 9, 5, 6};
constexpr WeightEncoding RGBA_ISE_WEIGHTS{
    RGBA_ISE_BLOCK_MODE, 1, 10, WEIGHTS10, SCRAMBLE10, UNSCRAMBLE10, WeightPacking::Quint, 12};
constexpr WeightEncoding RGB_ISE_WEIGHTS{
    RGB_ISE_BLOCK_MODE, 2, 12, WEIGHTS12, SCRAMBLE12, UNSCRAMBLE12, WeightPacking::Trit, 8};

const WeightEncoding *encoding_from_mode(uint16_t mode, unsigned cem) {
  switch (mode) {
  case BLOCK_MODE:
    return cem == 8 ? &RGB4_WEIGHTS : &RGBA_WEIGHTS;
  case RGB_BLOCK_MODE:
    return cem == 12 ? &RGBA8_WEIGHTS : &RGB_WEIGHTS;
  case RGB5_BLOCK_MODE:
    return &RGB5_WEIGHTS;
  case RGBA_ISE_BLOCK_MODE:
    return &RGBA_ISE_WEIGHTS;
  case RGB_ISE_BLOCK_MODE:
    return &RGB_ISE_WEIGHTS;
  default:
    return nullptr;
  }
}

void bits(Byte *output, int start, int count, unsigned value) {
  for (int bit = 0; bit < count; bit++)
    if (value & (1u << bit)) {
      const int position = start + bit;
      output[position / 8] |= Byte(1u << (position % 8));
    }
}

unsigned getbits(const Byte *input, int start, int count) {
  unsigned value = 0;
  for (int bit = 0; bit < count; bit++)
    value |= unsigned((input[(start + bit) / 8] >> ((start + bit) % 8)) & 1u) << bit;
  return value;
}

/*
  Weight-stream ISE wrappers around the ise:: engine (astc_ise.hpp). The
  weight stream is the spec's bit-reversed placement at the block top. The
  weight grid always has 16 nodes; `encoding.count` is the level count.
*/
constexpr int WEIGHT_NODES = 16;

ise::Format ise_format_of(const WeightEncoding &encoding) {
  return {encoding.bits, encoding.packing == WeightPacking::Trit ? 1 : 0,
          encoding.packing == WeightPacking::Quint ? 1 : 0};
}

void pack_weights_ise(const Byte *grid, const WeightEncoding &encoding, Byte *output) {
  uint8_t sequence[WEIGHT_NODES];
  for (int node = 0; node < WEIGHT_NODES; node++) {
    const Byte level = grid[node];
    sequence[node] = encoding.scramble ? encoding.scramble[level] : level;
  }
  ise::pack(ise_format_of(encoding), WEIGHT_NODES, sequence, output, 0, true);
}

bool decode_weights_ise(const Byte *input, const WeightEncoding &encoding, Byte *grid) {
  uint8_t sequence[WEIGHT_NODES];
  if (!ise::unpack(ise_format_of(encoding), WEIGHT_NODES, input, 0, true, sequence))
    return false;
  for (int node = 0; node < WEIGHT_NODES; node++) {
    const unsigned value = sequence[node];
    if (value >= unsigned(encoding.count))
      return false;
    grid[node] = encoding.unscramble ? encoding.unscramble[value] : Byte(value);
  }
  return true;
}

struct Infill {
  Byte indices[100][4]{};
  Byte coefficients[100][4]{};
  Byte affected[16][100]{};
  Byte influence[16][100]{};
  Byte counts[16]{};
  int size;

  explicit Infill(int footprint) : size(footprint * footprint) {
    const int scale = (1024 + footprint / 2) / (footprint - 1);
    for (int row = 0; row < footprint; row++)
      for (int column = 0; column < footprint; column++) {
        const int horizontal = std::min(48, (scale * column * 3 + 32) >> 6);
        const int vertical = std::min(48, (scale * row * 3 + 32) >> 6);
        const int left = std::min(2, horizontal >> 4), top = std::min(2, vertical >> 4);
        const int fraction_x = horizontal - left * 16, fraction_y = vertical - top * 16;
        const int diagonal = (fraction_x * fraction_y + 8) >> 4;
        const int texel = row * footprint + column;
        indices[texel][0] = Byte(top * 4 + left);
        indices[texel][1] = Byte((top + 1) * 4 + left);
        indices[texel][2] = Byte(top * 4 + left + 1);
        indices[texel][3] = Byte((top + 1) * 4 + left + 1);
        coefficients[texel][0] = Byte(16 - fraction_x - fraction_y + diagonal);
        coefficients[texel][1] = Byte(fraction_y - diagonal);
        coefficients[texel][2] = Byte(fraction_x - diagonal);
        coefficients[texel][3] = Byte(diagonal);
        for (int corner = 0; corner < 4; corner++)
          if (coefficients[texel][corner]) {
            const int node = indices[texel][corner], slot = counts[node]++;
            affected[node][slot] = Byte(texel);
            influence[node][slot] = coefficients[texel][corner];
          }
      }
  }

  int sum(int texel, const Byte *grid, const WeightEncoding &encoding) const {
    int result = 8;
    for (int corner = 0; corner < 4; corner++)
      result += coefficients[texel][corner] * encoding.values[grid[indices[texel][corner]]];
    return result;
  }

  int weight(int texel, const Byte *grid, const WeightEncoding &encoding) const {
    return size == 16 ? encoding.values[grid[texel]] : sum(texel, grid, encoding) >> 4;
  }
};

const Infill &infill_for(int footprint) {
  static const Infill block4(4), block6(6), block8(8), block10(10);
  return footprint == 4 ? block4 : (footprint == 6 ? block6 : (footprint == 8 ? block8 : block10));
}

Pixel interpolate(const Pixel &low, const Pixel &high, int weight) {
  Pixel result;
  const Byte *first = reinterpret_cast<const Byte *>(&low);
  const Byte *last = reinterpret_cast<const Byte *>(&high);
  Byte *channels = reinterpret_cast<Byte *>(&result);
  for (int channel = 0; channel < 4; channel++)
    channels[channel] = Byte((first[channel] * (64 - weight) + last[channel] * weight + 32) >> 6);
  return result;
}

uint32_t pixel_error(const Pixel &source, const Pixel &decoded) {
  const int red = int(source.r) - decoded.r, green = int(source.g) - decoded.g;
  const int blue = int(source.b) - decoded.b, alpha = int(source.a) - decoded.a;
  return uint32_t(red * red + green * green + blue * blue + alpha * alpha);
}

uint32_t rgb_pixel_error(const Pixel &source, const Pixel &decoded) {
  const int red = int(source.r) - decoded.r, green = int(source.g) - decoded.g,
            blue = int(source.b) - decoded.b;
  return uint32_t(red * red + green * green + blue * blue);
}

void best_endpoints(const Pixel *pixels, int count, Pixel &low, Pixel &high, int iterations) {
  float average[4]{}, covariance[4][4]{};
  for (int texel = 0; texel < count; texel++) {
    const Byte *channels = reinterpret_cast<const Byte *>(pixels + texel);
    for (int channel = 0; channel < 4; channel++)
      average[channel] += channels[channel];
  }
  const float inverse_count = 1.0f / count;
  for (float &value : average)
    value *= inverse_count;
  for (int texel = 0; texel < count; texel++) {
    const Byte *channels = reinterpret_cast<const Byte *>(pixels + texel);
    float difference[4];
    for (int channel = 0; channel < 4; channel++)
      difference[channel] = channels[channel] - average[channel];
    for (int channel = 0; channel < 4; channel++)
      for (int other = channel; other < 4; other++)
        covariance[channel][other] += difference[channel] * difference[other];
  }
  int strongest = 0;
  for (int channel = 0; channel < 4; channel++) {
    if (covariance[channel][channel] > covariance[strongest][strongest])
      strongest = channel;
    for (int other = 0; other < channel; other++)
      covariance[channel][other] = covariance[other][channel];
  }
  float axis[4]{};
  axis[strongest] = 1.0f;
  for (int pass = 0; pass < iterations; pass++) {
    float next[4]{}, magnitude = 0;
    for (int channel = 0; channel < 4; channel++) {
      for (int other = 0; other < 4; other++)
        next[channel] += covariance[channel][other] * axis[other];
      magnitude = std::max(magnitude, std::abs(next[channel]));
    }
    if (magnitude < 1.0e-8f)
      break;
    const float inverse = 1.0f / magnitude;
    for (int channel = 0; channel < 4; channel++)
      axis[channel] = next[channel] * inverse;
  }
  float minimum = 1.0e30f, maximum = -1.0e30f, length = 0;
  for (float component : axis)
    length += component * component;
  for (int texel = 0; texel < count; texel++) {
    const Byte *channels = reinterpret_cast<const Byte *>(pixels + texel);
    float projection = 0;
    for (int channel = 0; channel < 4; channel++)
      projection += (channels[channel] - average[channel]) * axis[channel];
    minimum = std::min(minimum, projection);
    maximum = std::max(maximum, projection);
  }
  const float inverse_length = 1.0f / length;
  Byte *first = reinterpret_cast<Byte *>(&low);
  Byte *last = reinterpret_cast<Byte *>(&high);
  for (int channel = 0; channel < 4; channel++) {
    first[channel] =
        clamp8(int(std::lround(average[channel] + axis[channel] * minimum * inverse_length)));
    last[channel] =
        clamp8(int(std::lround(average[channel] + axis[channel] * maximum * inverse_length)));
  }
}

void initialize_grid(const Pixel *pixels, int footprint, const Pixel &low, const Pixel &high,
                     const WeightEncoding &encoding, Byte *grid) {
  const int direction[4] = {int(high.r) - low.r, int(high.g) - low.g, int(high.b) - low.b,
                            int(high.a) - low.a};
  int denominator = 0;
  for (int component : direction)
    denominator += component * component;
  const float scale = denominator ? 64.0f / denominator : 0.0f;
  const Byte *first = reinterpret_cast<const Byte *>(&low);
  for (int node = 0; node < 16; node++) {
    const int column = ((node % 4) * (footprint - 1) + 1) / 3,
              row = ((node / 4) * (footprint - 1) + 1) / 3;
    const Byte *source = reinterpret_cast<const Byte *>(pixels + row * footprint + column);
    int dot = 0;
    for (int channel = 0; channel < 4; channel++)
      dot += (int(source[channel]) - first[channel]) * direction[channel];
    const float weight = dot * scale;
    int nearest = 0;
    for (int entry = 1; entry < encoding.count; entry++)
      if (std::abs(weight - encoding.values[entry]) < std::abs(weight - encoding.values[nearest]))
        nearest = entry;
    grid[node] = Byte(nearest);
  }
}

uint32_t assign_weights(const Pixel *pixels, const Pixel &low, const Pixel &high,
                        const Infill &info, const WeightEncoding &encoding, Byte *grid) {
  if (info.size == 16) {
    Pixel palette[16];
    for (int entry = 0; entry < encoding.count; entry++)
      palette[entry] = interpolate(low, high, encoding.values[entry]);
    static const AstcPaletteSelector select = choose_cpu("auto").select_astc_palette;
    return select(pixels, palette, unsigned(encoding.count), grid);
  }
  Pixel palette[65];
  for (int weight = 0; weight <= 64; weight++)
    palette[weight] = interpolate(low, high, weight);
  int sums[100];
  for (int texel = 0; texel < info.size; texel++)
    sums[texel] = info.sum(texel, grid, encoding);
  for (int node = 0; node < 16; node++) {
    const int previous = encoding.values[grid[node]];
    int best_entry = grid[node];
    uint32_t best = UINT32_MAX;
    for (int entry = 0; entry < encoding.count; entry++) {
      const int delta = encoding.values[entry] - previous;
      uint32_t error = 0;
      for (int slot = 0; slot < info.counts[node]; slot++) {
        const int texel = info.affected[node][slot];
        const int weight = (sums[texel] + info.influence[node][slot] * delta) >> 4;
        error += pixel_error(pixels[texel], palette[weight]);
      }
      if (error < best) {
        best = error;
        best_entry = entry;
      }
    }
    grid[node] = Byte(best_entry);
    const int delta = encoding.values[best_entry] - previous;
    for (int slot = 0; slot < info.counts[node]; slot++)
      sums[info.affected[node][slot]] += info.influence[node][slot] * delta;
  }
  uint32_t error = 0;
  for (int texel = 0; texel < info.size; texel++)
    error += pixel_error(pixels[texel], palette[sums[texel] >> 4]);
  return error;
}

void refine_endpoints(const Pixel *pixels, const Infill &info, const WeightEncoding &encoding,
                      const Byte *grid, Pixel &low, Pixel &high) {
  int weight_sum = 0, weight_squared_sum = 0, color_sum[4]{}, weighted_sum[4]{};
  for (int texel = 0; texel < info.size; texel++) {
    const int weight = info.weight(texel, grid, encoding);
    weight_sum += weight;
    weight_squared_sum += weight * weight;
    const Byte *channels = reinterpret_cast<const Byte *>(pixels + texel);
    for (int channel = 0; channel < 4; channel++) {
      color_sum[channel] += channels[channel];
      weighted_sum[channel] += channels[channel] * weight;
    }
  }
  const float first_squared = float(info.size * 4096 - 128 * weight_sum + weight_squared_sum);
  const float cross = float(64 * weight_sum - weight_squared_sum),
              last_squared = float(weight_squared_sum);
  const float determinant = first_squared * last_squared - cross * cross;
  if (determinant <= 0.0f)
    return;
  const float inverse = 1.0f / determinant;
  Byte *first = reinterpret_cast<Byte *>(&low);
  Byte *last = reinterpret_cast<Byte *>(&high);
  for (int channel = 0; channel < 4; channel++) {
    const float first_sum = float(64 * color_sum[channel] - weighted_sum[channel]) * 64.0f;
    const float last_sum = float(weighted_sum[channel]) * 64.0f;
    float first_value = (first_sum * last_squared - last_sum * cross) * inverse;
    float last_value = (last_sum * first_squared - first_sum * cross) * inverse;
    if (first_value < 0.0f || first_value > 255.0f) {
      first_value = std::clamp(first_value, 0.0f, 255.0f);
      if (last_squared > 0.0f)
        last_value = (last_sum - first_value * cross) / last_squared;
    }
    if (last_value < 0.0f || last_value > 255.0f) {
      last_value = std::clamp(last_value, 0.0f, 255.0f);
      if (first_squared > 0.0f)
        first_value = (first_sum - last_value * cross) / first_squared;
    }
    first[channel] = clamp8(int(std::lround(first_value)));
    last[channel] = clamp8(int(std::lround(last_value)));
  }
}

void order_endpoints(Pixel &low, Pixel &high, Byte *grid, const WeightEncoding &encoding) {
  if (int(low.r) + low.g + low.b > int(high.r) + high.g + high.b) {
    std::swap(low, high);
    for (int node = 0; node < 16; node++)
      grid[node] = Byte(encoding.count - 1 - grid[node]);
  }
}

/*
  Endpoint quantization. `unquant` maps an ISE value (a scrambled pquant) to its
  stored byte value; `pack` maps a byte to the nearest ISE value. Modular: add a
  table + descriptor here and reference it from an encoding or a TWO_PART_MODES
  entry to offer another endpoint precision. Quantized endpoints are always exact
  `unquant` values, so error evaluation and packing cannot disagree. A null
  `unquant` means the identity table (used by QUANT_256).
*/
constexpr uint8_t ENDPOINT_UNQUANT8[8] = {0, 36, 73, 109, 146, 182, 219, 255};
constexpr uint8_t ENDPOINT_UNQUANT12[12] = {0, 255, 69, 186, 23, 232, 92, 163, 46, 209, 116, 139};
constexpr uint8_t ENDPOINT_UNQUANT16[16] = {0,   17,  34,  51,  68,  85,  102, 119,
                                            136, 153, 170, 187, 204, 221, 238, 255};
// clang-format off
// astcenc color_scrambled_pquant_to_uquant_q192; kept verbatim so quantization
// ties break exactly like the reference encoder.
constexpr uint8_t ENDPOINT_UNQUANT192[] = {
      0, 255,   4, 251,   8, 247,  12, 243,  16, 239,  20, 235,  24, 231,  28, 227,
     32, 223,  36, 219,  40, 215,  44, 211,  48, 207,  52, 203,  56, 199,  60, 195,
     64, 191,  68, 187,  72, 183,  76, 179,  80, 175,  84, 171,  88, 167,  92, 163,
     96, 159, 100, 155, 104, 151, 108, 147, 112, 143, 116, 139, 120, 135, 124, 131,
      1, 254,   5, 250,   9, 246,  13, 242,  17, 238,  21, 234,  25, 230,  29, 226,
     33, 222,  37, 218,  41, 214,  45, 210,  49, 206,  53, 202,  57, 198,  61, 194,
     65, 190,  69, 186,  73, 182,  77, 178,  81, 174,  85, 170,  89, 166,  93, 162,
     97, 158, 101, 154, 105, 150, 109, 146, 113, 142, 117, 138, 121, 134, 125, 130,
      2, 253,   6, 249,  10, 245,  14, 241,  18, 237,  22, 233,  26, 229,  30, 225,
     34, 221,  38, 217,  42, 213,  46, 209,  50, 205,  54, 201,  58, 197,  62, 193,
     66, 189,  70, 185,  74, 181,  78, 177,  82, 173,  86, 169,  90, 165,  94, 161,
     98, 157, 102, 153, 106, 149, 110, 145, 114, 141, 118, 137, 122, 133, 126, 129,
};
// astcenc color_uquant_to_scrambled_pquant_tables[QUANT_12] / [QUANT_192];
// kept verbatim so quantization ties break exactly like the reference encoder.
constexpr uint8_t PACK_ENDPOINT_Q12[] = {
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   4,   4,   4,   4,
      4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,   4,
      4,   4,   4,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   8,
      8,   8,   8,   8,   8,   8,   8,   8,   8,   8,   2,   2,   2,   2,   2,   2,
      2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,   2,
      2,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,   6,
      6,   6,   6,   6,   6,   6,   6,   6,  10,  10,  10,  10,  10,  10,  10,  10,
     10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,  10,
     11,  11,  11,  11,  11,  11,  11,  11,  11,  11,  11,  11,  11,  11,  11,  11,
     11,  11,  11,  11,  11,  11,  11,  11,   7,   7,   7,   7,   7,   7,   7,   7,
      7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   7,   3,
      3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,   3,
      3,   3,   3,   3,   3,   3,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,
      9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   9,   5,   5,   5,
      5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,   5,
      5,   5,   5,   5,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,
};
constexpr uint8_t PACK_ENDPOINT_Q192[] = {
      0,  64, 128, 128,   2,  66, 130, 130,   4,  68, 132, 132,   6,  70, 134, 134,
      8,  72, 136, 136,  10,  74, 138, 138,  12,  76, 140, 140,  14,  78, 142, 142,
     16,  80, 144, 144,  18,  82, 146, 146,  20,  84, 148, 148,  22,  86, 150, 150,
     24,  88, 152, 152,  26,  90, 154, 154,  28,  92, 156, 156,  30,  94, 158, 158,
     32,  96, 160, 160,  34,  98, 162, 162,  36, 100, 164, 164,  38, 102, 166, 166,
     40, 104, 168, 168,  42, 106, 170, 170,  44, 108, 172, 172,  46, 110, 174, 174,
     48, 112, 176, 176,  50, 114, 178, 178,  52, 116, 180, 180,  54, 118, 182, 182,
     56, 120, 184, 184,  58, 122, 186, 186,  60, 124, 188, 188,  62, 126, 190, 190,
    191, 191, 127,  63, 189, 189, 125,  61, 187, 187, 123,  59, 185, 185, 121,  57,
    183, 183, 119,  55, 181, 181, 117,  53, 179, 179, 115,  51, 177, 177, 113,  49,
    175, 175, 111,  47, 173, 173, 109,  45, 171, 171, 107,  43, 169, 169, 105,  41,
    167, 167, 103,  39, 165, 165, 101,  37, 163, 163,  99,  35, 161, 161,  97,  33,
    159, 159,  95,  31, 157, 157,  93,  29, 155, 155,  91,  27, 153, 153,  89,  25,
    151, 151,  87,  23, 149, 149,  85,  21, 147, 147,  83,  19, 145, 145,  81,  17,
    143, 143,  79,  15, 141, 141,  77,  13, 139, 139,  75,  11, 137, 137,  73,   9,
    135, 135,  71,   7, 133, 133,  69,   5, 131, 131,  67,   3, 129, 129,  65,   1,
};
// clang-format on

// Every entry is load-bearing: an accidental dropped initializer is zero-filled
// at the tail and silently shifts the whole byte->ISE mapping.
static_assert(sizeof(ENDPOINT_UNQUANT192) == 192, "ENDPOINT_UNQUANT192 needs 192 entries");
static_assert(sizeof(PACK_ENDPOINT_Q12) == 256, "PACK_ENDPOINT_Q12 needs 256 entries");
static_assert(sizeof(PACK_ENDPOINT_Q192) == 256, "PACK_ENDPOINT_Q192 needs 256 entries");

struct EndpointQuant {
  int levels;
  const uint8_t *unquant; // ISE value -> byte value; null = identity
  const uint8_t *pack;    // byte -> ISE value; null = linear round
  ise::Format ise;

  int ise_of(int value) const {
    return pack ? pack[value] : (value * (levels - 1) + 127) / 255;
  }

  Byte snap(int value) const {
    return unquant ? unquant[ise_of(value)] : Byte(ise_of(value));
  }
};

constexpr EndpointQuant ENDPOINTS_Q256{256, nullptr, nullptr, {8, 0, 0}};
constexpr EndpointQuant ENDPOINTS_Q16{16, ENDPOINT_UNQUANT16, nullptr, {4, 0, 0}};
constexpr EndpointQuant ENDPOINTS_Q8{8, ENDPOINT_UNQUANT8, nullptr, {3, 0, 0}};
constexpr EndpointQuant ENDPOINTS_Q12{12, ENDPOINT_UNQUANT12, PACK_ENDPOINT_Q12, {2, 1, 0}};
constexpr EndpointQuant ENDPOINTS_Q192{192, ENDPOINT_UNQUANT192, PACK_ENDPOINT_Q192, {6, 1, 0}};

// Single-partition endpoint precision is a function of block mode and CEM:
// 0x053 + CEM12 leaves 63 color bits -> QUANT_192; every other single-partition
// form this encoder emits leaves QUANT_256.
const EndpointQuant *single_partition_endpoints(uint16_t mode, unsigned cem) {
  return (mode == RGB_BLOCK_MODE && cem == 12) ? &ENDPOINTS_Q192 : &ENDPOINTS_Q256;
}

// One-partition mode search. Non-opaque blocks try all three CEM12 forms;
// opaque blocks only need 0x053 CEM8, whose 8 weight levels already leave
// QUANT_256 endpoints.
struct SinglePartMode {
  const WeightEncoding *weights;
  const EndpointQuant *endpoints;
};

constexpr SinglePartMode SINGLE_PART_MODES[] = {
    {&RGBA_WEIGHTS, &ENDPOINTS_Q256},
    {&RGB5_WEIGHTS, &ENDPOINTS_Q256},
    {&RGBA8_WEIGHTS, &ENDPOINTS_Q192},
    {&RGB_WEIGHTS, &ENDPOINTS_Q256},
};

void pack_block(const Pixel &low, const Pixel &high, bool opaque, const Byte *grid,
                const WeightEncoding &encoding, const EndpointQuant &endpoints, Byte *output) {
  std::memset(output, 0, 16);
  bits(output, 0, 11, encoding.mode);
  bits(output, 13, 4, unsigned(encoding.cem));
  const Byte *first = reinterpret_cast<const Byte *>(&low);
  const Byte *last = reinterpret_cast<const Byte *>(&high);
  const int channels = encoding.cem == 8 ? 3 : 4;
  uint8_t values[16];
  int count = 0;
  for (int channel = 0; channel < channels; channel++) {
    values[count++] = Byte(endpoints.ise_of(first[channel]));
    values[count++] = Byte(endpoints.ise_of(last[channel]));
  }
  ise::pack(endpoints.ise, count, values, output, 17, false);
  pack_weights_ise(grid, encoding, output);
}

/*
  Single-partition sparse dual-plane modes. astcenc spends much of its 1P
  budget here: a 3x2 or 2x3 weight grid with 10-12 weight levels and 8-bit
  (QUANT_256) endpoints. The endpoint precision is what closes the smooth
  gradient colour gap; the sparse grid keeps the weight bit cost low.
  Layout matches astcenc_symbolic_physical.cpp: mode header, CEM12 at bit 13,
  QUANT_256 endpoints forward at bit 17, the 2-bit second-plane component just
  below the weight stream, and the node-interleaved (plane0,plane1,...) weight
  ISE bit-reversed at the top.
*/
constexpr uint16_t SPARSE_DUAL_MODE_12 = 0x79d; // 3x2 grid, QUANT_12 weights, 44 bits
constexpr uint16_t SPARSE_DUAL_MODE_10 = 0x72d; // 2x3 grid, QUANT_10 weights, 40 bits

/*
  Bilinear infill for a non-square weight grid, same ASTC scaling as astcenc's
  init_decimation_info_2d. Each texel reads up to four grid nodes whose
  coefficients sum to 16; `node`/`coef` are in corner order, `affected` inverts
  that so a coordinate-descent node update only rescans its own texels.
*/
struct SparseGrid {
  int nnodes;
  int count[16];
  int node[16][4];
  int coef[16][4];
  int affected[8][16];
  int influence[8][16];
  int affected_count[8];

  constexpr SparseGrid(int wx, int wy)
      : nnodes(wx * wy), count{}, node{}, coef{}, affected{}, influence{}, affected_count{} {
    const int scale = (1024 + 2) / 3;
    for (int y = 0; y < 4; y++)
      for (int x = 0; x < 4; x++) {
        const int xw = std::min((scale * x * (wx - 1) + 32) >> 6, (wx - 1) * 16);
        const int yw = std::min((scale * y * (wy - 1) + 32) >> 6, (wy - 1) * 16);
        const int xf = xw & 15, yf = yw & 15, xi = xw >> 4, yi = yw >> 4;
        const int q0 = xi + yi * wx, q1 = q0 + 1, q2 = q0 + wx, q3 = q2 + 1;
        const int diagonal = (xf * yf + 8) >> 4;
        const int coefficients[4] = {16 - xf - yf + diagonal, xf - diagonal, yf - diagonal,
                                     diagonal};
        const int nodes[4] = {q0, q1, q2, q3};
        const int texel = y * 4 + x;
        for (int corner = 0; corner < 4; corner++)
          if (coefficients[corner]) {
            const int slot = count[texel]++;
            node[texel][slot] = nodes[corner];
            coef[texel][slot] = coefficients[corner];
          }
      }
    for (int index = 0; index < nnodes; index++) {
      affected_count[index] = 0;
      for (int texel = 0; texel < 16; texel++)
        for (int slot = 0; slot < count[texel]; slot++)
          if (node[texel][slot] == index) {
            const int entry = affected_count[index]++;
            affected[index][entry] = texel;
            influence[index][entry] = coef[texel][slot];
          }
    }
  }
};

constexpr SparseGrid SPARSE_GRID_3x2(3, 2);
constexpr SparseGrid SPARSE_GRID_2x3(2, 3);

struct SparseDualMode {
  uint16_t mode;
  const SparseGrid *grid;
  ise::Format format;
  int count;
  const int *values;
  const uint8_t *scramble;
  const uint8_t *unscramble;
};

constexpr SparseDualMode SPARSE_DUAL_MODES[] = {
    {SPARSE_DUAL_MODE_12, &SPARSE_GRID_3x2, {2, 1, 0}, 12, WEIGHTS12, SCRAMBLE12, UNSCRAMBLE12},
    {SPARSE_DUAL_MODE_10, &SPARSE_GRID_2x3, {1, 0, 1}, 10, WEIGHTS10, SCRAMBLE10, UNSCRAMBLE10},
};

const SparseDualMode *sparse_dual_mode(uint16_t mode) {
  for (const SparseDualMode &entry : SPARSE_DUAL_MODES)
    if (entry.mode == mode)
      return &entry;
  return nullptr;
}

/*
  ASTC ISE stream bit count, matching astcenc get_ise_sequence_bitcount. The
  generic ise::bit_count undercounts a truncated tail of two or more characters,
  which is exactly the 12-value sparse weight stream, and that count sets the
  second-plane component position.
*/
int weight_stream_bits(const ise::Format &format, int count) {
  if (format.trits)
    return ((5 * format.bits + 8) * count + 4) / 5;
  if (format.quints)
    return ((3 * format.bits + 7) * count + 2) / 3;
  return count * format.bits;
}

void try_dual_plane(const Pixel *pixels, bool opaque, int component, Pixel low, Pixel high,
                    uint32_t &best_error, Byte *output) {
  Byte *first = reinterpret_cast<Byte *>(&low);
  Byte *last = reinterpret_cast<Byte *>(&high);
  first[component] = 255;
  last[component] = 0;
  for (int texel = 0; texel < 16; texel++) {
    const Byte value = reinterpret_cast<const Byte *>(pixels + texel)[component];
    first[component] = std::min(first[component], value);
    last[component] = std::max(last[component], value);
  }
  if (first[component] == last[component])
    return;
  Byte grid[16]{};
  for (int pass = 0; pass < ASTC_DUAL_PASSES; pass++) {
    unsigned sums[2][4]{}, primary_counts[2]{}, secondary_counts[2]{};
    uint32_t error = 0;
    for (int texel = 0; texel < 16; texel++) {
      const Byte *source = reinterpret_cast<const Byte *>(pixels + texel);
      unsigned primary_error[2]{}, secondary_error[2]{};
      for (int channel = 0; channel < 4; channel++) {
        const int first_difference = int(source[channel]) - first[channel];
        const int last_difference = int(source[channel]) - last[channel];
        unsigned *errors = channel == component ? secondary_error : primary_error;
        errors[0] += unsigned(first_difference * first_difference);
        errors[1] += unsigned(last_difference * last_difference);
      }
      const unsigned primary = primary_error[1] < primary_error[0];
      const unsigned secondary = secondary_error[1] < secondary_error[0];
      grid[texel] = Byte(primary | (secondary << 1));
      error += primary_error[primary] + secondary_error[secondary];
      primary_counts[primary]++;
      secondary_counts[secondary]++;
      for (int channel = 0; channel < 4; channel++)
        sums[channel == component ? secondary : primary][channel] += source[channel];
    }
    if (error < best_error) {
      best_error = error;
      Pixel ordered_low = low, ordered_high = high;
      Byte ordered_grid[16];
      std::copy_n(grid, 16, ordered_grid);
      order_endpoints(ordered_low, ordered_high, ordered_grid, RGBA_WEIGHTS);
      pack_block(ordered_low, ordered_high, opaque, ordered_grid, RGBA_WEIGHTS, ENDPOINTS_Q256,
                 output);
      output[0] = Byte(DUAL_BLOCK_MODE);
      output[1] = Byte((output[1] & 0xf8u) | (DUAL_BLOCK_MODE >> 8));
      bits(output, 94, 2, unsigned(component));
    }
    if (!error)
      break;
    for (int channel = 0; channel < 4; channel++) {
      const unsigned *counts = channel == component ? secondary_counts : primary_counts;
      if (counts[0])
        first[channel] = Byte((sums[0][channel] + counts[0] / 2) / counts[0]);
      if (counts[1])
        last[channel] = Byte((sums[1][channel] + counts[1] / 2) / counts[1]);
    }
  }
}

// Bilinear weight (0..64) for one sparse-grid plane. Same rounding as Infill.
int sparse_weight(const SparseGrid &grid, int texel, const Byte *levels, const int *values) {
  int sum = 8;
  for (int slot = 0; slot < grid.count[texel]; slot++)
    sum += grid.coef[texel][slot] * values[levels[grid.node[texel][slot]]];
  return sum >> 4;
}

/*
  Seed a sparse plane from the source projection onto the endpoint axis, in the
  spirit of initialize_grid for the dense grids. A coordinate descent started
  from an all-zero grid can lock onto a poor local minimum on smooth ramps.
*/
void initialize_sparse_plane(const Pixel *pixels, int component, bool second,
                             const SparseGrid &grid, int count, const int *values, const Pixel &low,
                             const Pixel &high, Byte *levels) {
  const Byte *first = reinterpret_cast<const Byte *>(&low);
  const Byte *last = reinterpret_cast<const Byte *>(&high);
  int target[16];
  for (int texel = 0; texel < 16; texel++) {
    const Byte *source = reinterpret_cast<const Byte *>(pixels + texel);
    int dot = 0, denominator = 0;
    for (int channel = 0; channel < 4; channel++) {
      if (second != (channel == component))
        continue;
      const int direction = int(last[channel]) - first[channel];
      dot += (int(source[channel]) - first[channel]) * direction;
      denominator += direction * direction;
    }
    const int projected = denominator ? int(std::lround(64.0 * dot / denominator)) : 0;
    target[texel] = std::clamp(projected, 0, 64);
  }
  for (int index = 0; index < grid.nnodes; index++) {
    const int texels = grid.affected_count[index];
    int sum = 0;
    for (int slot = 0; slot < texels; slot++)
      sum += target[grid.affected[index][slot]];
    const int average = texels ? sum / texels : 0;
    int nearest = 0;
    for (int level = 1; level < count; level++)
      if (std::abs(average - values[level]) < std::abs(average - values[nearest]))
        nearest = level;
    levels[index] = Byte(nearest);
  }
}

/*
  One coordinate-descent plane fit. Plane 0 (second=false) reconstructs every
  channel except `component`; plane 1 (second=true) reconstructs only
  `component`. The planes act on disjoint channels, so for fixed endpoints they
  can be fitted independently.
*/
void assign_sparse_plane(const Pixel *pixels, int component, bool second, const SparseGrid &grid,
                         const int *values, int count, const Pixel &low, const Pixel &high,
                         Byte *levels) {
  Pixel palette[65];
  for (int weight = 0; weight <= 64; weight++)
    palette[weight] = interpolate(low, high, weight);
  int sums[16];
  for (int texel = 0; texel < 16; texel++) {
    sums[texel] = 8;
    for (int slot = 0; slot < grid.count[texel]; slot++)
      sums[texel] += grid.coef[texel][slot] * values[levels[grid.node[texel][slot]]];
  }
  for (int index = 0; index < grid.nnodes; index++) {
    const int previous = values[levels[index]];
    int best_level = levels[index];
    uint32_t best = UINT32_MAX;
    for (int level = 0; level < count; level++) {
      const int delta = values[level] - previous;
      uint32_t error = 0;
      for (int slot = 0; slot < grid.affected_count[index]; slot++) {
        const int texel = grid.affected[index][slot];
        const int weight = (sums[texel] + grid.influence[index][slot] * delta) >> 4;
        const Pixel &decoded = palette[weight];
        const Byte *source = reinterpret_cast<const Byte *>(pixels + texel);
        const Byte *reconstructed = reinterpret_cast<const Byte *>(&decoded);
        if (second) {
          const int difference = int(source[component]) - reconstructed[component];
          error += uint32_t(difference * difference);
        } else {
          for (int channel = 0; channel < 4; channel++)
            if (channel != component) {
              const int difference = int(source[channel]) - reconstructed[channel];
              error += uint32_t(difference * difference);
            }
        }
        if (error >= best)
          break;
      }
      if (error < best) {
        best = error;
        best_level = level;
      }
      if (!best)
        break;
    }
    levels[index] = Byte(best_level);
    const int delta = values[best_level] - previous;
    for (int slot = 0; slot < grid.affected_count[index]; slot++)
      sums[grid.affected[index][slot]] += grid.influence[index][slot] * delta;
  }
}

// Per-channel weighted endpoint fit. Each channel uses its own plane's weights;
// opaque alpha keeps the pinned 255 endpoints.
void refine_sparse_endpoints(const Pixel *pixels, int component, const Byte *primary,
                             const Byte *secondary, const SparseGrid &grid, const int *values,
                             bool opaque, Pixel &low, Pixel &high) {
  int weight[2][16];
  for (int texel = 0; texel < 16; texel++) {
    weight[0][texel] = sparse_weight(grid, texel, primary, values);
    weight[1][texel] = sparse_weight(grid, texel, secondary, values);
  }
  Byte *first = reinterpret_cast<Byte *>(&low);
  Byte *last = reinterpret_cast<Byte *>(&high);
  const int channels = opaque ? 3 : 4;
  for (int channel = 0; channel < channels; channel++) {
    const int *plane = channel == component ? weight[1] : weight[0];
    int weight_sum = 0, weight_squared_sum = 0, color_sum = 0, weighted_sum = 0;
    for (int texel = 0; texel < 16; texel++) {
      const int value = int(reinterpret_cast<const Byte *>(pixels + texel)[channel]);
      const int texel_weight = plane[texel];
      weight_sum += texel_weight;
      weight_squared_sum += texel_weight * texel_weight;
      color_sum += value;
      weighted_sum += value * texel_weight;
    }
    const float first_squared = float(16 * 4096 - 128 * weight_sum + weight_squared_sum);
    const float cross = float(64 * weight_sum - weight_squared_sum),
                last_squared = float(weight_squared_sum);
    const float determinant = first_squared * last_squared - cross * cross;
    if (determinant <= 0.0f)
      continue;
    const float inverse = 1.0f / determinant;
    const float first_sum = float(64 * color_sum - weighted_sum) * 64.0f;
    const float last_sum = float(weighted_sum) * 64.0f;
    float first_value = (first_sum * last_squared - last_sum * cross) * inverse;
    float last_value = (last_sum * first_squared - first_sum * cross) * inverse;
    if (first_value < 0.0f || first_value > 255.0f) {
      first_value = std::clamp(first_value, 0.0f, 255.0f);
      if (last_squared > 0.0f)
        last_value = (last_sum - first_value * cross) / last_squared;
    }
    if (last_value < 0.0f || last_value > 255.0f) {
      last_value = std::clamp(last_value, 0.0f, 255.0f);
      if (first_squared > 0.0f)
        first_value = (first_sum - last_value * cross) / first_squared;
    }
    first[channel] = clamp8(int(std::lround(first_value)));
    last[channel] = clamp8(int(std::lround(last_value)));
  }
  if (opaque) {
    low.a = 255;
    high.a = 255;
  }
}

// Pack one sparse dual-plane candidate, then score the packed bytes through the
// decoder so search and decode can never disagree about the bitstream.
uint32_t score_sparse_dual(const Pixel *pixels, const SparseDualMode &mode, const SparseGrid &grid,
                           int component, const Pixel &low, const Pixel &high, const Byte *primary,
                           const Byte *secondary, Byte *output, int max_error[4]) {
  std::memset(output, 0, 16);
  bits(output, 0, 11, mode.mode);
  bits(output, 13, 4, 12);
  const Byte *first = reinterpret_cast<const Byte *>(&low);
  const Byte *last = reinterpret_cast<const Byte *>(&high);
  uint8_t values[8];
  for (int channel = 0; channel < 4; channel++) {
    values[2 * channel] = Byte(first[channel]);
    values[2 * channel + 1] = Byte(last[channel]);
  }
  ise::pack(ENDPOINTS_Q256.ise, 8, values, output, 17, false);
  const int weight_bits = weight_stream_bits(mode.format, 2 * grid.nnodes);
  bits(output, 128 - weight_bits - 2, 2, unsigned(component));
  uint8_t sequence[12];
  for (int index = 0; index < grid.nnodes; index++) {
    sequence[2 * index] = mode.scramble ? mode.scramble[primary[index]] : primary[index];
    sequence[2 * index + 1] = mode.scramble ? mode.scramble[secondary[index]] : secondary[index];
  }
  ise::pack(mode.format, 2 * grid.nnodes, sequence, output, 0, true);
  Pixel decoded[16];
  if (!native_astc_decode_block(output, 4, decoded)) {
    for (int channel = 0; channel < 4; channel++)
      max_error[channel] = 0x7fffffff;
    return UINT32_MAX;
  }
  uint32_t error = 0;
  int worst[4] = {0, 0, 0, 0};
  for (int texel = 0; texel < 16; texel++) {
    const Byte *source = reinterpret_cast<const Byte *>(pixels + texel);
    const Byte *result = reinterpret_cast<const Byte *>(decoded + texel);
    for (int channel = 0; channel < 4; channel++)
      worst[channel] = std::max(worst[channel], std::abs(int(source[channel]) - result[channel]));
    error += pixel_error(pixels[texel], decoded[texel]);
  }
  for (int channel = 0; channel < 4; channel++)
    max_error[channel] = worst[channel];
  return error;
}

/*
  DUALPLANE.md source-guided seed. RGB endpoints come straight from the BC
  colour half and the alpha endpoints and per-texel target weights straight from
  the BC alpha half, without decoding an RGBA tile for the guidance itself. The
  per-texel selector fields are resampled onto the sparse ASTC weight grid by a
  coefficient-free node average (the SparseGrid rows already list the texels a
  node influences). No PCA, no partition ranking, no generic mode enumeration,
  no iterative assign/refine loop.
*/
constexpr int DUAL_MASK_MODE = DUAL_BLOCK_MODE;

// BC2/BC3 alpha half -> per-texel alpha values plus min/max and a binary flag.
void bc_alpha_seed(bool bc3, const Byte *block, Byte alpha[16], int &minimum, int &maximum,
                   bool &binary) {
  if (bc3) {
    Byte palette[8];
    const Byte a0 = block[0], a1 = block[1];
    palette[0] = a0;
    palette[1] = a1;
    if (a0 > a1)
      for (int i = 2; i < 8; i++)
        palette[i] = Byte(((8 - i) * int(a0) + (i - 1) * int(a1)) / 7);
    else {
      for (int i = 2; i < 6; i++)
        palette[i] = Byte(((6 - i) * int(a0) + (i - 1) * int(a1)) / 5);
      palette[6] = 0;
      palette[7] = 255;
    }
    uint64_t bits = 0;
    for (int k = 0; k < 6; k++)
      bits |= uint64_t(block[2 + k]) << (8 * k);
    for (int i = 0; i < 16; i++)
      alpha[i] = palette[(bits >> (3 * i)) & 7u];
  } else {
    for (int i = 0; i < 16; i++)
      alpha[i] = Byte((((block[i / 2] >> (4 * (i % 2))) & 15) * 17));
  }
  minimum = 255;
  maximum = 0;
  AlphaPresence presence;
  for (int i = 0; i < 16; i++)
    presence.add(alpha[i]);
  minimum = presence.minimum;
  maximum = presence.maximum;
  binary = presence.distinct() <= 2;
}

// BC colour half (four-colour BC1 form) -> RGB565 endpoints via bc_color_to_pixel
// and a per-texel target weight 0..64 on the endpoint axis. Ordering keeps
// sum(low.rgb) <= sum(high.rgb) so the decoder never applies blue contraction.
void bc_color_seed(const Byte *color_half, Pixel &low, Pixel &high, int target[16],
                   uint8_t selector[16]) {
  const uint16_t c0 = u16(color_half), c1 = u16(color_half + 2);
  const uint32_t bits = u32(color_half + 4);
  const Pixel first = bc_color_to_pixel(c0, 255), last = bc_color_to_pixel(c1, 255);
  const bool swap = int(first.r) + first.g + first.b > int(last.r) + last.g + last.b;
  low = swap ? last : first;
  high = swap ? first : last;
  static const int forward[4] = {0, 64, 21, 43};
  static const int inverse[4] = {64, 0, 43, 21};
  for (int i = 0; i < 16; i++) {
    const int value = int((bits >> (2 * i)) & 3u);
    selector[i] = Byte(value);
    target[i] = swap ? inverse[value] : forward[value];
  }
}

// Average a target weight field over the texels a node influences, then snap to
// the mode's nearest level.
void seed_sparse_plane(const SparseGrid &grid, int count, const int *values, const int target[16],
                       Byte *levels) {
  for (int index = 0; index < grid.nnodes; index++) {
    const int texels = grid.affected_count[index];
    int sum = 0;
    for (int slot = 0; slot < texels; slot++)
      sum += target[grid.affected[index][slot]];
    const int average = texels ? (sum + texels / 2) / texels : 0;
    int nearest = 0;
    for (int level = 1; level < count; level++)
      if (std::abs(average - values[level]) < std::abs(average - values[nearest]))
        nearest = level;
    levels[index] = Byte(nearest);
  }
}

// Seed + (optionally) one bounded endpoint fit, then pack and score through the
// decoder. Returns the packed SSE; output receives the candidate only when it is
// finite.
uint32_t pack_sparse_seeded(const Pixel *pixels, const SparseDualMode &mode, int component,
                            Pixel low, Pixel high, const int target_rgb[16],
                            const int target_alpha[16], bool fit_once, Byte *output) {
  const SparseGrid &grid = *mode.grid;
  Byte primary[8]{}, secondary[8]{};
  seed_sparse_plane(grid, mode.count, mode.values, target_rgb, primary);
  seed_sparse_plane(grid, mode.count, mode.values, target_alpha, secondary);
  if (fit_once) {
    refine_sparse_endpoints(pixels, component, primary, secondary, grid, mode.values, false, low,
                            high);
    if (int(low.r) + low.g + low.b > int(high.r) + high.g + high.b) {
      std::swap(low, high);
      for (int index = 0; index < grid.nnodes; index++) {
        primary[index] = Byte(mode.count - 1 - primary[index]);
        secondary[index] = Byte(mode.count - 1 - secondary[index]);
      }
    }
  }
  int max_error[4];
  return score_sparse_dual(pixels, mode, grid, component, low, high, primary, secondary, output,
                           max_error);
}

// Source-seeded 0x441 two-level dual-plane block for binary/near-binary alpha.
void pack_dual_mask(const Pixel &low, const Pixel &high, const Byte *grid, Byte *output) {
  pack_block(low, high, false, grid, RGBA_WEIGHTS, ENDPOINTS_Q256, output);
  output[0] = Byte(DUAL_MASK_MODE);
  output[1] = Byte((output[1] & 0xf8u) | (DUAL_MASK_MODE >> 8));
  bits(output, 94, 2, 3u);
}

// Coordinate-descent / endpoint-refit rounds for the sparse dual-plane fit.
#ifndef ASTC_SPARSE_PASSES
#define ASTC_SPARSE_PASSES 3
#endif
// Reject a sparse candidate whose worst single channel error exceeds the block
// it would replace. Total SSE alone can prefer a sparse block with a large
// per-texel outlier; astcenc's fit does not expose that. Set 0 to disable.
#ifndef ASTC_SPARSE_MAX_GUARD
#define ASTC_SPARSE_MAX_GUARD 1
#endif
// Fit and pack one sparse dual-plane mode for one second-plane component.
uint32_t fit_sparse_dual(const Pixel *pixels, bool opaque, const SparseDualMode &mode,
                         int component, const int max_limit[4], Pixel low, Pixel high,
                         Byte *output) {
  const SparseGrid &grid = *mode.grid;
  Byte *first = reinterpret_cast<Byte *>(&low);
  Byte *last = reinterpret_cast<Byte *>(&high);
  first[component] = 255;
  last[component] = 0;
  for (int texel = 0; texel < 16; texel++) {
    const Byte value = reinterpret_cast<const Byte *>(pixels + texel)[component];
    first[component] = std::min(first[component], value);
    last[component] = std::max(last[component], value);
  }
  if (opaque) {
    low.a = 255;
    high.a = 255;
  }
  Byte primary[8]{}, secondary[8]{};
  initialize_sparse_plane(pixels, component, false, grid, mode.count, mode.values, low, high,
                          primary);
  if (!(opaque && component == 3))
    initialize_sparse_plane(pixels, component, true, grid, mode.count, mode.values, low, high,
                            secondary);
  uint32_t best_error = UINT32_MAX;
  Pixel best_low = low, best_high = high;
  Byte best_primary[8]{}, best_secondary[8]{};
  for (int pass = 0; pass < ASTC_SPARSE_PASSES; pass++) {
    assign_sparse_plane(pixels, component, false, grid, mode.values, mode.count, low, high,
                        primary);
    if (!(opaque && component == 3))
      assign_sparse_plane(pixels, component, true, grid, mode.values, mode.count, low, high,
                          secondary);
    refine_sparse_endpoints(pixels, component, primary, secondary, grid, mode.values, opaque, low,
                            high);
    Pixel ordered_low = low, ordered_high = high;
    Byte ordered_primary[8], ordered_secondary[8];
    std::copy_n(primary, 8, ordered_primary);
    std::copy_n(secondary, 8, ordered_secondary);
    if (int(low.r) + low.g + low.b > int(high.r) + high.g + high.b) {
      std::swap(ordered_low, ordered_high);
      for (int index = 0; index < grid.nnodes; index++) {
        ordered_primary[index] = Byte(mode.count - 1 - ordered_primary[index]);
        ordered_secondary[index] = Byte(mode.count - 1 - ordered_secondary[index]);
      }
    }
    int pass_max[4];
    const uint32_t error =
        score_sparse_dual(pixels, mode, grid, component, ordered_low, ordered_high, ordered_primary,
                          ordered_secondary, output, pass_max);
    bool within = true;
    for (int channel = 0; channel < 4; channel++)
      if (pass_max[channel] > max_limit[channel]) {
        within = false;
        break;
      }
    if (error < best_error && within) {
      best_error = error;
      best_low = ordered_low;
      best_high = ordered_high;
      std::copy_n(ordered_primary, 8, best_primary);
      std::copy_n(ordered_secondary, 8, best_secondary);
    }
  }
  if (best_error == UINT32_MAX)
    return UINT32_MAX;
  int final_max[4];
  return score_sparse_dual(pixels, mode, grid, component, best_low, best_high, best_primary,
                           best_secondary, output, final_max);
}

// Try both sparse modes for one component and keep the smallest packed error.
void try_sparse_dual_planes(const Pixel *pixels, bool opaque, const Pixel &base_low,
                            const Pixel &base_high, int component, uint32_t &best_error,
                            Byte *output) {
#if ASTC_SPARSE_MAX_GUARD
  // Cap every sparse candidate at the per-channel worst error of the block it
  // would replace, so a lower total SSE cannot introduce a visible outlier in
  // any single channel (RGB and alpha are tracked independently).
  int max_limit[4] = {0x7fffffff, 0x7fffffff, 0x7fffffff, 0x7fffffff};
  Pixel incumbent[16];
  if (native_astc_decode_block(output, 4, incumbent)) {
    for (int channel = 0; channel < 4; channel++)
      max_limit[channel] = 0;
    for (int texel = 0; texel < 16; texel++) {
      const Byte *source = reinterpret_cast<const Byte *>(pixels + texel);
      const Byte *result = reinterpret_cast<const Byte *>(incumbent + texel);
      for (int channel = 0; channel < 4; channel++)
        max_limit[channel] =
            std::max(max_limit[channel], std::abs(int(source[channel]) - result[channel]));
    }
  }
#else
  const int max_limit[4] = {0x7fffffff, 0x7fffffff, 0x7fffffff, 0x7fffffff};
#endif
  for (const SparseDualMode &mode : SPARSE_DUAL_MODES) {
    Byte candidate[16];
    const uint32_t error =
        fit_sparse_dual(pixels, opaque, mode, component, max_limit, base_low, base_high, candidate);
    if (error < best_error) {
      best_error = error;
      std::copy_n(candidate, 16, output);
    }
  }
}
}

/*
  Two-partition encoding for difficult blocks, following the ASTC
  specification. Partition hash and endpoint quantization follow Arm's
  astc-encoder 5.7.0 (Apache-2.0). Layout: a single-plane 4x4 weight-grid
  block mode from the TWO_PART_MODES registry below, partition count 2,
  10-bit seed, matched CEM type, endpoint values of partition 0 then 1 as
  channel-interleaved pairs (lo.p, hi.p per channel), weights at the top.
*/
/*
  Two-partition block-mode implementations. Each entry is optional: remove an
  entry to stop emitting and accepting that mode (e.g. if its search cost is
  not wanted) - the encoder only searches and the decoder only accepts
  registered modes. `rgb`/`rgba` give the endpoint quant per matched CEM
  (null = mode not offered for that CEM).
*/
struct TwoPartMode {
  uint16_t mode;
  const WeightEncoding *weights;
  const EndpointQuant *rgb;  // CEM 8
  const EndpointQuant *rgba; // CEM 12
};

const TwoPartMode TWO_PART_MODES[] = {
    {RGB_BLOCK_MODE, &RGB_WEIGHTS, &ENDPOINTS_Q16, &ENDPOINTS_Q8},
    {RGB5_BLOCK_MODE, &RGB5_WEIGHTS, nullptr, &ENDPOINTS_Q12},
};

const TwoPartMode *two_part_mode(uint16_t mode) {
  for (const TwoPartMode &entry : TWO_PART_MODES)
    if (entry.mode == mode)
      return &entry;
  return nullptr;
}

/*
  Session-2 Pareto gate: accept a two-partition candidate only when its RGB
  error does not exceed the RGB error of the block it replaces. With the
  QUANT_12 endpoints of mode 0x052 this may be unnecessary (BUGS.md: "re-
  evaluate the chroma cap"); set to false to accept purely on total error.
*/
constexpr bool CHROMA_BUDGET_GATE = true;
/*
  Admission gate: two-partition search only runs when the one-partition fit is
  worse than this total SSE (16 texels x RGBA). The historical value was 256,
  which sent ~81% of blocks through the full candidate search while fewer than
  a third accepted a split. Swept on the 256x256 crop of big_rgba.dds and a
  512x512 synthetic corpus (tools/hostbench/astc_measure.cpp synthetic): 512 is
  a strict Pareto win over 256 on both corpora, and with the cheap Hamming rank
  1024 is quality-neutral versus 768. 1024 is the shipped knee.
*/
#ifndef ASTC_2P_GATE
#define ASTC_2P_GATE 1024
#endif
/*
  Candidate rank for the two-partition search:
    0 = exhaustive exact within-partition variance (slowest, reference)
    1 = nearest-K Hamming prefilter, then exact variance    (ASTC_RANK_K)
    2 = nearest-by-Hamming only                             (fastest)
  Modes 1/2 compare each ASTC mask to the variance-optimal mean-threshold split
  of the block's PCA projection; `Complement` drops a mask when the label-swapped
  complement already appeared (they are the same split and tie under Hamming).
*/
#ifndef ASTC_RANK_K
#define ASTC_RANK_K 0
#endif
#ifndef ASTC_RANK_MODE
#define ASTC_RANK_MODE 2
#endif
#ifndef ASTC_RANK_COMPLEMENT
#define ASTC_RANK_COMPLEMENT 1
#endif
// Number of ranked partition candidates evaluated per eligible block, and the
// number of assign/refine passes per candidate. Two candidates at one pass is
// the shipped Pareto knee; more candidates buy back the remaining colour gap.
#ifndef ASTC_2P_CANDIDATES
#define ASTC_2P_CANDIDATES 2
#endif
#ifndef ASTC_2P_PASSES
#define ASTC_2P_PASSES 1
#endif
// Bitmask of registered two-partition modes to search (bit0 = 0x053 CEM8/Q16,
// bit1 = 0x052 CEM12/Q12). 0 toggles a mode off without recompiling tables.
#ifndef ASTC_2P_MODE_MASK
#define ASTC_2P_MODE_MASK 3
#endif
// One-partition assign/refine passes (Balanced) and whether the dual-plane
// block search runs. Both are Part-1 quality levers; the defaults keep the
// historical 1P quality.
#ifndef ASTC_1P_PASSES
#define ASTC_1P_PASSES 2
#endif
#ifndef ASTC_1P_DUAL
#define ASTC_1P_DUAL 1
#endif
// Total-SSE floor above which the sparse dual-plane 0x79d/0x72d search runs.
// These modes buy endpoint precision (QUANT_256 vs QUANT_8/192) with 10-12
// weight levels, so they matter even on "low" one-partition error that the
// 2P admission gate never reaches. 0 runs them on any imperfect block.
#ifndef ASTC_SPARSE_GATE
#define ASTC_SPARSE_GATE 0
#endif
constexpr uint32_t ADMISSION_GATE = ASTC_2P_GATE;

/*
  Matched-CEM direct endpoints (types 8 and 12) carry the ASTC blue-contraction
  rule: when e0's RGB sum exceeds e1's, the stored values are contracted and the
  decoder uncontracts both (r,g = (x+b)>>1) and swaps the pair. Decoding must
  apply this; encoding avoids it by keeping each pair RGB-sum ordered.
*/
void uncontract_if_needed(Pixel &low, Pixel &high) {
  if (int(low.r) + low.g + low.b <= int(high.r) + high.g + high.b)
    return;
  for (Pixel *endpoint : {&low, &high}) {
    Byte *channels = reinterpret_cast<Byte *>(endpoint);
    const int blue = channels[2];
    channels[0] = Byte((int(channels[0]) + blue) >> 1);
    channels[1] = Byte((int(channels[1]) + blue) >> 1);
  }
  std::swap(low, high);
}

void order_pair(Pixel &low, Pixel &high) {
  if (int(low.r) + low.g + low.b > int(high.r) + high.g + high.b)
    std::swap(low, high);
}

constexpr uint32_t hash52(uint32_t seed) {
  seed ^= seed >> 15;
  seed *= 0xEEDE0891u;
  seed ^= seed >> 5;
  seed += seed << 16;
  seed ^= seed >> 7;
  seed ^= seed >> 3;
  seed ^= seed << 6;
  seed ^= seed >> 17;
  return seed;
}

constexpr uint8_t select_partition(int seed, int x, int y, int footprint) {
  const bool small = footprint * footprint < 32;
  if (small) {
    x <<= 1;
    y <<= 1;
  }
  seed += 1024;
  const uint32_t rnum = hash52(seed);
  int seed1 = (rnum & 0xF) * ((rnum & 0xF)), seed2 = ((rnum >> 4) & 0xF) * ((rnum >> 4) & 0xF),
      seed3 = ((rnum >> 8) & 0xF) * ((rnum >> 8) & 0xF),
      seed4 = ((rnum >> 12) & 0xF) * ((rnum >> 12) & 0xF),
      seed5 = ((rnum >> 16) & 0xF) * ((rnum >> 16) & 0xF),
      seed6 = ((rnum >> 20) & 0xF) * ((rnum >> 20) & 0xF),
      seed7 = ((rnum >> 24) & 0xF) * ((rnum >> 24) & 0xF),
      seed8 = ((rnum >> 28) & 0xF) * ((rnum >> 28) & 0xF),
      seed9 = ((rnum >> 18) & 0xF) * ((rnum >> 18) & 0xF),
      seed10 = ((rnum >> 22) & 0xF) * ((rnum >> 22) & 0xF),
      seed11 = ((rnum >> 26) & 0xF) * ((rnum >> 26) & 0xF),
      seed12 = (((rnum >> 30) | (rnum << 2)) & 0xF);
  seed12 *= seed12;
  int sh1 = 5, sh2 = 5;
  if (seed & 1) {
    sh1 = (seed & 2 ? 4 : 5);
    sh2 = 5;
  } else {
    sh1 = 5;
    sh2 = (seed & 2 ? 4 : 5);
  }
  const int sh3 = (seed & 0x10) ? sh1 : sh2;
  seed1 >>= sh1;
  seed2 >>= sh2;
  seed3 >>= sh1;
  seed4 >>= sh2;
  seed5 >>= sh1;
  seed6 >>= sh2;
  seed7 >>= sh1;
  seed8 >>= sh2;
  seed9 >>= sh3;
  seed10 >>= sh3;
  seed11 >>= sh3;
  seed12 >>= sh3;
  const int a = (seed1 * x + seed2 * y + (rnum >> 14)) & 0x3F;
  const int b = (seed3 * x + seed4 * y + (rnum >> 10)) & 0x3F;
  const int c = 0, d = 0;
  return (a >= b && a >= c && a >= d) ? 0 : (b >= c && b >= d) ? 1 : (c >= d) ? 2 : 3;
}

/*
  The ASTC partition hash depends only on (seed, texel, footprint), never on the
  block contents. The 1024 two-partition patterns are therefore a global constant
  table for a 4x4 block, computed once at compile time. The hot two-partition
  search then reads a 16-bit mask per seed instead of re-deriving the hash for
  every texel of every block. select_partition also serves the larger-pattern
  cache and the decoder.
*/
struct PartitionMasks4 {
  uint16_t mask[1024]{};

  constexpr PartitionMasks4() {
    for (int seed = 0; seed < 1024; seed++) {
      uint32_t m = 0;
      for (int texel = 0; texel < 16; texel++)
        if (select_partition(seed, texel % 4, texel / 4, 4) == 1)
          m |= 1u << texel;
      mask[seed] = uint16_t(m);
    }
  }
};

constexpr PartitionMasks4 PART4{};

// Cache the smaller side of each split as nonempty four-texel subsets. Each
// group indexes a block-local table of exact projection sums, avoiding a
// separate accumulation for every texel in the partition. Keep all seeds and
// their original order, including duplicates, so ranking ties do not change.
template <int Footprint> struct PartitionLists {
  static constexpr int size = Footprint * Footprint;

  struct Pattern {
    Byte count{}, side{}, group_count{};
    uint16_t groups[size / 4]{};
  };

  Pattern patterns[1024]{};

  PartitionLists() {
    for (int seed = 0; seed < 1024; seed++) {
      Byte parts[size];
      int ones = 0;
      for (int texel = 0; texel < size; texel++) {
        parts[texel] = select_partition(seed, texel % Footprint, texel / Footprint, Footprint);
        ones += parts[texel];
      }
      auto &pattern = patterns[seed];
      pattern.side = Byte(ones <= size / 2 ? 1 : 0);
      for (int group = 0; group < size / 4; group++) {
        int mask = 0;
        for (int bit = 0; bit < 4; bit++)
          if (parts[group * 4 + bit] == pattern.side) {
            mask |= 1 << bit;
            ++pattern.count;
          }
        if (mask)
          pattern.groups[pattern.group_count++] = uint16_t(group * 16 + mask);
      }
    }
  }
};

template <int Footprint> const PartitionLists<Footprint> &partition_lists() {
  static const PartitionLists<Footprint> table;
  return table;
}

/*
  Distinct 4x4 two-partition patterns in ascending-seed order. Roughly half of
  the 1024 seeds hash to a pattern another seed already produced; ranking the
  duplicates can never change the selected partition, only waste time. Keeping
  the lowest seed of each pattern preserves the previous tie-break exactly.
  `Canonical` additionally drops a pattern when its complement (~mask, the same
  split with the labels swapped) already appeared: under the Hamming rank the
  two score identically, so only one can ever be selected.
*/
template <bool Canonical> struct UniqueMasks4 {
  uint16_t mask[1024]{};
  uint16_t seed[1024]{};
  uint8_t bits[1024][16]{};
  uint8_t nbits[1024]{};
  int count = 0;

  constexpr UniqueMasks4() {
    for (int s = 0; s < 1024; s++) {
      const uint16_t m = PART4.mask[s];
      if (Canonical) {
        const uint16_t complement = uint16_t(~m);
        bool skip = false;
        for (int i = 0; i < count; i++)
          if (mask[i] == complement) {
            skip = true;
            break;
          }
        if (skip)
          continue;
      }
      bool found = false;
      for (int i = 0; i < count; i++)
        if (mask[i] == m) {
          found = true;
          break;
        }
      if (!found) {
        mask[count] = m;
        seed[count] = uint16_t(s);
        int n = 0;
        for (int t = 0; t < 16; t++)
          if (m & (1u << t))
            bits[count][n++] = uint8_t(t);
        nbits[count] = uint8_t(n);
        count++;
      }
    }
  }
};

constexpr UniqueMasks4<false> UNIQ4{};
constexpr UniqueMasks4<true> UNIQ4_COMPLEMENT{};
#if ASTC_RANK_COMPLEMENT
constexpr const UniqueMasks4<true> &RANK_MASKS = UNIQ4_COMPLEMENT;
#else
constexpr const UniqueMasks4<false> &RANK_MASKS = UNIQ4;
#endif
void quantize_pair(Pixel &low, Pixel &high, bool opaque, const EndpointQuant &endpoints) {
  if (opaque) {
    low.a = 255;
    high.a = 255;
  }
  Byte *first = reinterpret_cast<Byte *>(&low);
  Byte *last = reinterpret_cast<Byte *>(&high);
  const int channels = opaque ? 3 : 4;
  for (int channel = 0; channel < channels; channel++) {
    first[channel] = endpoints.snap(first[channel]);
    last[channel] = endpoints.snap(last[channel]);
  }
}

uint32_t assign_two_pairs(const Pixel *pixels, const Infill &info, const Byte *part,
                          const Pixel &low0, const Pixel &high0, const Pixel &low1,
                          const Pixel &high1, const WeightEncoding &encoding, Byte *grid,
                          uint32_t &rgb_error) {
  if (info.size == 16) {
    // For a 4x4 block every weight-grid node maps to exactly one texel, so the
    // per-node search is independent: each texel simply picks the palette level
    // closest to its source colour. Only the `count` level colours are ever
    // indexed, so build those instead of the full 0..64 ramp.
    Pixel levels[2][16];
    for (int entry = 0; entry < encoding.count; entry++) {
      levels[0][entry] = interpolate(low0, high0, encoding.values[entry]);
      levels[1][entry] = interpolate(low1, high1, encoding.values[entry]);
    }
    uint32_t error = 0, rgb = 0;
    for (int texel = 0; texel < 16; texel++) {
      const Pixel *row = levels[part[texel]];
      const Pixel &source = pixels[texel];
      int best_entry = 0;
      uint32_t best = pixel_error(source, row[0]);
      for (int entry = 1; entry < encoding.count; entry++) {
        const uint32_t candidate = pixel_error(source, row[entry]);
        if (candidate < best) {
          best = candidate;
          best_entry = entry;
        }
      }
      grid[texel] = Byte(best_entry);
      error += best;
      rgb += rgb_pixel_error(source, row[best_entry]);
    }
    rgb_error = rgb;
    return error;
  }
  Pixel palette[2][65];
  for (int weight = 0; weight <= 64; weight++) {
    palette[0][weight] = interpolate(low0, high0, weight);
    palette[1][weight] = interpolate(low1, high1, weight);
  }
  int sums[100];
  for (int texel = 0; texel < info.size; texel++)
    sums[texel] = info.sum(texel, grid, encoding);
  for (int node = 0; node < 16; node++) {
    const int previous = encoding.values[grid[node]];
    int best_entry = grid[node];
    uint32_t best = UINT32_MAX;
    for (int entry = 0; entry < encoding.count; entry++) {
      const int delta = encoding.values[entry] - previous;
      uint32_t error = 0;
      for (int slot = 0; slot < info.counts[node]; slot++) {
        const int texel = info.affected[node][slot];
        const int weight = (sums[texel] + info.influence[node][slot] * delta) >> 4;
        error += pixel_error(pixels[texel], palette[part[texel]][weight]);
      }
      if (error < best) {
        best = error;
        best_entry = entry;
      }
    }
    grid[node] = Byte(best_entry);
    const int delta = encoding.values[best_entry] - previous;
    for (int slot = 0; slot < info.counts[node]; slot++)
      sums[info.affected[node][slot]] += info.influence[node][slot] * delta;
  }
  // Accumulate the RGB error in the same pass; the caller needs it for the
  // chroma budget gate, and deriving it separately would rebuild both palettes
  // and re-walk the block.
  uint32_t error = 0, rgb = 0;
  for (int texel = 0; texel < info.size; texel++) {
    const Pixel &decoded = palette[part[texel]][sums[texel] >> 4];
    error += pixel_error(pixels[texel], decoded);
    rgb += rgb_pixel_error(pixels[texel], decoded);
  }
  rgb_error = rgb;
  return error;
}

void refine_pair(const Pixel *pixels, const int *texels, int count, const Infill &info,
                 const WeightEncoding &encoding, const Byte *grid, Pixel &low, Pixel &high) {
  int weight_sum = 0, weight_squared_sum = 0, color_sum[4]{}, weighted_sum[4]{};
  for (int entry = 0; entry < count; entry++) {
    const int texel = texels[entry];
    const int weight = info.weight(texel, grid, encoding);
    weight_sum += weight;
    weight_squared_sum += weight * weight;
    const Byte *channels = reinterpret_cast<const Byte *>(pixels + texel);
    for (int channel = 0; channel < 4; channel++) {
      color_sum[channel] += channels[channel];
      weighted_sum[channel] += channels[channel] * weight;
    }
  }
  const float first_squared = float(count * 4096 - 128 * weight_sum + weight_squared_sum);
  const float cross = float(64 * weight_sum - weight_squared_sum),
              last_squared = float(weight_squared_sum);
  const float determinant = first_squared * last_squared - cross * cross;
  if (determinant <= 0.0f)
    return;
  const float inverse = 1.0f / determinant;
  Byte *first = reinterpret_cast<Byte *>(&low);
  Byte *last = reinterpret_cast<Byte *>(&high);
  for (int channel = 0; channel < 4; channel++) {
    const float first_sum = float(64 * color_sum[channel] - weighted_sum[channel]) * 64.0f;
    const float last_sum = float(weighted_sum[channel]) * 64.0f;
    float first_value = (first_sum * last_squared - last_sum * cross) * inverse;
    float last_value = (last_sum * first_squared - first_sum * cross) * inverse;
    if (first_value < 0.0f || first_value > 255.0f) {
      first_value = std::clamp(first_value, 0.0f, 255.0f);
      if (last_squared > 0.0f)
        last_value = (last_sum - first_value * cross) / last_squared;
    }
    if (last_value < 0.0f || last_value > 255.0f) {
      last_value = std::clamp(last_value, 0.0f, 255.0f);
      if (first_squared > 0.0f)
        first_value = (first_sum - last_value * cross) / first_squared;
    }
    first[channel] = clamp8(int(std::lround(first_value)));
    last[channel] = clamp8(int(std::lround(last_value)));
  }
}

void pack_two_partitions(const TwoPartMode &mode, int cem, uint16_t seed, const Pixel &low0,
                         const Pixel &high0, const Pixel &low1, const Pixel &high1,
                         const Byte *grid, Byte *output) {
  std::memset(output, 0, 16);
  bits(output, 0, 11, mode.mode);
  bits(output, 11, 2, 1);
  bits(output, 13, 10, seed);
  bits(output, 23, 6, unsigned(cem) << 2);
  const EndpointQuant &endpoints = cem == 8 ? *mode.rgb : *mode.rgba;
  const int channels = cem == 8 ? 3 : 4;
  const Pixel *pairs[4] = {&low0, &high0, &low1, &high1};
  uint8_t values[16];
  int count = 0;
  for (int partition = 0; partition < 2; partition++) {
    for (int channel = 0; channel < channels; channel++) {
      for (int side = 0; side < 2; side++) {
        const Byte *endpoint = reinterpret_cast<const Byte *>(pairs[partition * 2 + side]);
        values[count++] = Byte(endpoints.ise_of(endpoint[channel]));
      }
    }
  }
  ise::pack(endpoints.ise, count, values, output, 29, false);
  pack_weights_ise(grid, *mode.weights, output);
}

// Retarget a weight grid from one quantization scheme to another by unquantized
// weight value, so a candidate search can start from the 1-partition fit.
void remap_grid(const Byte *source, const WeightEncoding &from, const WeightEncoding &to,
                Byte *grid) {
  for (int node = 0; node < 16; node++) {
    const int weight = from.values[source[node]];
    int nearest = 0;
    for (int level = 1; level < to.count; level++)
      if (std::abs(weight - to.values[level]) < std::abs(weight - to.values[nearest]))
        nearest = level;
    grid[node] = Byte(nearest);
  }
}

void try_two_partitions(const Pixel *pixels, bool opaque, int footprint, const Infill &info,
                        Quality quality, const Pixel &base_low, const Pixel &base_high,
                        const Byte *base_grid, const WeightEncoding &base_encoding,
                        uint32_t chroma_budget, uint32_t &best_error, int pca_iters, Byte *output) {
  PROF_T(_tp0);
  PROF_C(g_prof_enter);
  const int size = info.size;
  // 4x4 (the device target) uses the fast candidate count; the larger
  // footprints need the full 4-candidate search to keep their fit tight.
  const int candidates = quality == Quality::Best ? 8 : (footprint == 4 ? ASTC_2P_CANDIDATES : 4);
  const int keep = candidates;
  const int direction[4] = {int(base_high.r) - base_low.r, int(base_high.g) - base_low.g,
                            int(base_high.b) - base_low.b, int(base_high.a) - base_low.a};
  // The projection of every texel onto the block's dominant axis is independent
  // of the partition seed; compute it once instead of once per (seed, texel).
  // Channel bytes and integer directions make every projection an exact integer,
  // so integer accumulation reproduces the previous double sums bit-for-bit.
  int projection[100];
  int64_t projection_sq[100];
  for (int texel = 0; texel < size; texel++) {
    const Byte *channels = reinterpret_cast<const Byte *>(pixels + texel);
    int value = 0;
    for (int channel = 0; channel < 4; channel++)
      value += int(channels[channel]) * direction[channel];
    projection[texel] = value;
    projection_sq[texel] = int64_t(value) * value;
  }

  struct Ranked {
    uint16_t seed;
    float score;
  };

  Ranked ranked[8];
  int ranked_count = 0;
  auto consider = [&](float score, uint16_t seed) {
    const int limit = ranked_count < keep ? ranked_count : keep;
    if (limit == keep && score >= ranked[keep - 1].score)
      return;
    int slot = limit;
    for (int entry = 0; entry < limit; entry++)
      if (score < ranked[entry].score) {
        slot = entry;
        break;
      }
    if (slot < keep) {
      for (int move = ranked_count < keep ? ranked_count : keep - 1; move > slot; move--)
        ranked[move] = ranked[move - 1];
      ranked[slot] = {seed, score};
      if (ranked_count < keep)
        ranked_count++;
    }
  };
  // Larger footprints can put up to 99 texels in one partition.
  // Using the exact double reciprocal is within one ulp of the previous divide
  // and only ever reorders near-tie candidates.
  static constexpr auto inv_count = [] {
    std::array<double, 101> values{};
    for (size_t i = 1; i < values.size(); i++)
      values[i] = 1.0 / double(i);
    return values;
  }();
  auto score_of = [&](const int *sum, const int64_t *squared, const int *counts) {
    float score = 0;
    for (int part = 0; part < 2; part++) {
      const double p = double(sum[part]);
      score += float(double(squared[part]) - p * p * inv_count[counts[part]]);
    }
    return score;
  };
  if (footprint == 4) {
    int total = 0;
    for (int texel = 0; texel < 16; texel++)
      total += projection[texel];
    // Within-partition variance is total_sq - (P0^2/N0 + P1^2/N1); the first
    // term is constant across masks, so ranking only needs the positive gain
    // P0^2/N0 + P1^2/N1. That removes the per-set-bit squared accumulation and
    // the projection_sq array entirely.
#if ASTC_RANK_MODE != 2
    auto exact = [&](int index) {
      const int ones = RANK_MASKS.nbits[index];
      int sum1 = 0;
      const uint8_t *setbits = RANK_MASKS.bits[index];
      for (int j = 0; j < ones; j++)
        sum1 += projection[setbits[j]];
      const int sum0 = total - sum1;
      const double p0 = double(sum0), p1 = double(sum1);
      const float gain = float(p0 * p0 * inv_count[16 - ones] + p1 * p1 * inv_count[ones]);
      consider(-gain, RANK_MASKS.seed[index]);
    };
#endif
#if ASTC_RANK_MODE != 0
    // Distances from every candidate mask to the variance-optimal mean-
    // threshold split (label-symmetric: min(h, 16-h)). Eight per NEON op.
    uint32_t assign = 0;
    for (int texel = 0; texel < 16; texel++)
      if (int64_t(projection[texel]) * 16 > int64_t(total))
        assign |= 1u << texel;
    uint8_t distance[1024];
#if defined(__ARM_NEON) || defined(__ARM_NEON__) || defined(__aarch64__)
    {
      const uint16x8_t broadcast = vdupq_n_u16(uint16_t(assign));
      const uint16x8_t sixteen = vdupq_n_u16(16);
      int index = 0;
      for (; index + 8 <= RANK_MASKS.count; index += 8) {
        const uint16x8_t masks = vld1q_u16(RANK_MASKS.mask + index);
        const uint16x8_t difference = veorq_u16(masks, broadcast);
        const uint16x8_t bits = vpaddlq_u8(vcntq_u8(vreinterpretq_u8_u16(difference)));
        const uint16x8_t d = vminq_u16(bits, vsubq_u16(sixteen, bits));
        uint16_t lanes[8];
        vst1q_u16(lanes, d);
        for (int lane = 0; lane < 8; lane++)
          distance[index + lane] = uint8_t(lanes[lane]);
      }
      for (; index < RANK_MASKS.count; index++) {
        int d = __builtin_popcount(RANK_MASKS.mask[index] ^ assign);
        distance[index] = uint8_t(d > 8 ? 16 - d : d);
      }
    }
#else
    for (int index = 0; index < RANK_MASKS.count; index++) {
      int d = __builtin_popcount(RANK_MASKS.mask[index] ^ assign);
      distance[index] = uint8_t(d > 8 ? 16 - d : d);
    }
#endif
#endif
#if ASTC_RANK_MODE == 2
    // Pure Hamming rank (astcenc-style): pick the ASTC masks nearest the
    // variance-optimal mean-threshold split. No set-bit sums at all.
    for (int index = 0; index < RANK_MASKS.count; index++) {
      const int ones = RANK_MASKS.nbits[index];
      if (ones == 0 || ones == 16)
        continue;
      consider(float(distance[index]), RANK_MASKS.seed[index]);
    }
#elif ASTC_RANK_K > 0
    // Only ASTC masks close to the mean-threshold split can be plausible
    // winners; score the nearest ASTC_RANK_K exactly.
    int histogram[9] = {0};
    for (int index = 0; index < RANK_MASKS.count; index++) {
      const int ones = RANK_MASKS.nbits[index];
      if (ones == 0 || ones == 16)
        continue;
      histogram[distance[index]]++;
    }
    int limit = 0, cumulative = 0;
    for (; limit < 8; limit++) {
      cumulative += histogram[limit];
      if (cumulative >= ASTC_RANK_K)
        break;
    }
    for (int index = 0; index < RANK_MASKS.count; index++) {
      const int ones = RANK_MASKS.nbits[index];
      if (ones == 0 || ones == 16)
        continue;
      if (distance[index] > limit)
        continue;
      exact(index);
    }
#else
    for (int index = 0; index < RANK_MASKS.count; index++) {
      const int ones = RANK_MASKS.nbits[index];
      if (ones == 0 || ones == 16)
        continue;
      // Integer sums are associative, so accumulating only the set texels and
      // deriving the others by subtraction is bit-identical to the full sweep.
      exact(index);
    }
#endif
  } else {
    int total = 0;
    int64_t total_squared = 0;
    for (int texel = 0; texel < size; texel++) {
      total += projection[texel];
      total_squared += projection_sq[texel];
    }
    // Integer sums remain exact under regrouping. Build all 16 subsets of
    // each four-texel group once, then reuse them across all 1,024 seeds.
    int subset_sum[400];
    int64_t subset_squared[400];
    for (int group = 0; group < size / 4; group++) {
      const int first = group * 16;
      subset_sum[first] = 0;
      subset_squared[first] = 0;
      for (unsigned mask = 1; mask < 16; mask++) {
        const int bit = __builtin_ctz(mask), previous = first + int(mask & (mask - 1));
        subset_sum[first + mask] = subset_sum[previous] + projection[group * 4 + bit];
        subset_squared[first + mask] = subset_squared[previous] + projection_sq[group * 4 + bit];
      }
    }
    auto rank = [&](const auto &table) {
      for (int seed = 0; seed < 1024; seed++) {
        const auto &pattern = table.patterns[seed];
        if (!pattern.count)
          continue;
        int partial = 0;
        int64_t partial_squared = 0;
        for (int slot = 0; slot < pattern.group_count; slot++) {
          const int subset = pattern.groups[slot];
          partial += subset_sum[subset];
          partial_squared += subset_squared[subset];
        }
        int sum[2], counts[2];
        int64_t squared[2];
        const int side = pattern.side;
        sum[side] = partial;
        sum[1 - side] = total - partial;
        squared[side] = partial_squared;
        squared[1 - side] = total_squared - partial_squared;
        counts[side] = pattern.count;
        counts[1 - side] = size - pattern.count;
        consider(score_of(sum, squared, counts), uint16_t(seed));
      }
    };
    if (footprint == 6)
      rank(partition_lists<6>());
    else if (footprint == 8)
      rank(partition_lists<8>());
    else
      rank(partition_lists<10>());
  }
  PROF_A(g_prof_rank, _tp0);
  const int passes = ASTC_2P_PASSES;
  const int use_count = candidates < ranked_count ? candidates : ranked_count;

  /*
    Partition assignment and the raw (unquantized) endpoint fit depend only on
    the seed and the block, not on the block mode. Compute them once per ranked
    candidate and reuse the result for every registered mode instead of
    re-deriving them in the mode loop.
  */
  struct Candidate {
    uint16_t seed;
    Byte part[100];
    int subsets[2][100];
    int subcount[2];
    Pixel raw_low[2], raw_high[2];
  };

  Candidate cand[8];
  for (int entry = 0; entry < use_count; entry++) {
    Candidate &c = cand[entry];
    c.seed = ranked[entry].seed;
    c.subcount[0] = c.subcount[1] = 0;
    PROF_T(_tsub2);
    if (footprint == 4) {
      const uint32_t mask = PART4.mask[c.seed];
      for (int texel = 0; texel < 16; texel++) {
        const int p = int((mask >> texel) & 1u);
        c.part[texel] = Byte(p);
        c.subsets[p][c.subcount[p]++] = Byte(texel);
      }
    } else {
      for (int texel = 0; texel < size; texel++) {
        const int p = select_partition(c.seed, texel % footprint, texel / footprint, footprint);
        c.part[texel] = Byte(p);
        c.subsets[p][c.subcount[p]++] = Byte(texel);
      }
    }
    PROF_A(g_prof_subsets, _tsub2);
    PROF_T(_tbe2);
    Pixel buffer[100];
    for (int side = 0; side < 2; side++) {
      for (int texel = 0; texel < c.subcount[side]; texel++)
        buffer[texel] = pixels[c.subsets[side][texel]];
      best_endpoints(buffer, c.subcount[side], c.raw_low[side], c.raw_high[side], pca_iters);
    }
    PROF_A(g_prof_endpoints, _tbe2);
  }
  // Defer the pack until the whole search is done: a candidate can improve on
  // an earlier one several times, but only the final winner ever needs its
  // base-5/base-12 ISE built.
  const TwoPartMode *chosen_mode = nullptr;
  int chosen_cem = 0;
  uint16_t chosen_seed = 0;
  Pixel chosen_low0{}, chosen_high0{}, chosen_low1{}, chosen_high1{};
  Byte chosen_grid[16];
  for (int mode_index = 0; mode_index < int(sizeof(TWO_PART_MODES) / sizeof(TWO_PART_MODES[0]));
       mode_index++) {
    if (!(ASTC_2P_MODE_MASK & (1 << mode_index)))
      continue;
    const TwoPartMode &mode = TWO_PART_MODES[mode_index];
    const EndpointQuant *endpoints = opaque ? mode.rgb : mode.rgba;
    if (!endpoints)
      continue;
    const WeightEncoding &encoding = *mode.weights;
    Byte initial_grid[16];
    remap_grid(base_grid, base_encoding, encoding, initial_grid);
    for (int entry = 0; entry < use_count; entry++) {
      Candidate &c = cand[entry];
      PROF_C(g_prof_fits);
      const uint16_t seed = c.seed;
      const Byte *part = c.part;
      Pixel low0 = c.raw_low[0], high0 = c.raw_high[0], low1 = c.raw_low[1], high1 = c.raw_high[1];
      if (opaque) {
        low0.a = 255;
        high0.a = 255;
        low1.a = 255;
        high1.a = 255;
      }
      quantize_pair(low0, high0, opaque, *endpoints);
      quantize_pair(low1, high1, opaque, *endpoints);
      order_pair(low0, high0);
      order_pair(low1, high1);
      Byte grid[16];
      std::copy_n(initial_grid, 16, grid);
      uint32_t error = UINT32_MAX, best_rgb = 0;
      Pixel best_low0{}, best_high0{}, best_low1{}, best_high1{};
      Byte best_grid[16];
      for (int pass = 0; pass < passes; pass++) {
        PROF_T(_tas);
        uint32_t rgb = 0;
        const uint32_t candidate =
            assign_two_pairs(pixels, info, part, low0, high0, low1, high1, encoding, grid, rgb);
        PROF_A(g_prof_assign, _tas);
        if (candidate < error) {
          error = candidate;
          best_rgb = rgb;
          best_low0 = low0;
          best_high0 = high0;
          best_low1 = low1;
          best_high1 = high1;
          std::copy_n(grid, 16, best_grid);
        }
        if (!error || pass == passes - 1)
          break;
        PROF_T(_trf);
        refine_pair(pixels, c.subsets[0], c.subcount[0], info, encoding, grid, low0, high0);
        refine_pair(pixels, c.subsets[1], c.subcount[1], info, encoding, grid, low1, high1);
        PROF_A(g_prof_refine, _trf);
        quantize_pair(low0, high0, opaque, *endpoints);
        quantize_pair(low1, high1, opaque, *endpoints);
        order_pair(low0, high0);
        order_pair(low1, high1);
      }
      if (error < best_error) {
        if (!CHROMA_BUDGET_GATE || best_rgb <= chroma_budget) {
          best_error = error;
          PROF_C(g_prof_accept);
          chosen_mode = &mode;
          chosen_cem = opaque ? 8 : 12;
          chosen_seed = seed;
          chosen_low0 = best_low0;
          chosen_high0 = best_high0;
          chosen_low1 = best_low1;
          chosen_high1 = best_high1;
          std::copy_n(best_grid, 16, chosen_grid);
        }
      }
    }
  }
  if (chosen_mode) {
    PROF_T(_tpk);
    pack_two_partitions(*chosen_mode, chosen_cem, chosen_seed, chosen_low0, chosen_high0,
                        chosen_low1, chosen_high1, chosen_grid, output);
    PROF_A(g_prof_pack, _tpk);
  }
  PROF_A(g_prof_2p, _tp0);
}

/*
  Fit and score one single-partition encoding: returns the packed-block SSE and
  leaves the winning endpoints/grid in out_low/out_high/out_grid. The caller
  runs this once per registered SinglePartMode and keeps the minimum, so the
  non-opaque path can choose between the 4-level 0x042, 5-level 0x052 and
  8-level 0x053+CEM12 (QUANT_192 endpoints) forms.
*/
uint32_t fit_single_partition(const Pixel *pixels, bool opaque, int footprint, const Infill &info,
                              const SinglePartMode &mode, Pixel low, Pixel high, int passes,
                              Pixel &out_low, Pixel &out_high, Byte *out_grid) {
  const WeightEncoding &encoding = *mode.weights;
  // Order and score the endpoints the GPU will unpack. Quantizing RGB after
  // ordering can reverse their sums and make the decoder apply blue contraction.
  quantize_pair(low, high, opaque, *mode.endpoints);
  Byte grid[16]{};
  if (footprint != 4)
    initialize_grid(pixels, footprint, low, high, encoding, grid);
  order_endpoints(low, high, grid, encoding);
  Pixel best_low = low, best_high = high;
  Byte best_grid[16]{};
  std::copy_n(grid, 16, best_grid);
  uint32_t best_error = UINT32_MAX;
  for (int pass = 0; pass <= passes; pass++) {
    const uint32_t error = assign_weights(pixels, low, high, info, encoding, grid);
    if (error >= best_error)
      break;
    best_error = error;
    best_low = low;
    best_high = high;
    std::copy_n(grid, 16, best_grid);
    if (!error || pass == passes)
      break;
    refine_endpoints(pixels, info, encoding, grid, low, high);
    quantize_pair(low, high, opaque, *mode.endpoints);
    order_endpoints(low, high, grid, encoding);
  }
  out_low = best_low;
  out_high = best_high;
  std::copy_n(best_grid, 16, out_grid);
  return best_error;
}

void native_astc_encode_block(const Pixel *pixels, int footprint, Quality quality, Byte output[16],
                              bool sparse_dual) {
  if (footprint != 4 && footprint != 6 && footprint != 8 && footprint != 10)
    throw Error("native ASTC unsupported footprint");
  bool opaque = true, constant = true;
  const uint32_t reference = u32(reinterpret_cast<const Byte *>(pixels));
  for (int texel = 0; texel < footprint * footprint; texel++) {
    opaque &= pixels[texel].a == 255;
    constant &= u32(reinterpret_cast<const Byte *>(pixels + texel)) == reference;
  }
  if (constant) {
    const WeightEncoding &encoding = opaque ? RGB_WEIGHTS : RGBA_WEIGHTS;
    const Byte grid[16]{};
    pack_block(pixels[0], pixels[0], opaque, grid, encoding, ENDPOINTS_Q256, output);
    return;
  }
  const Infill &info = infill_for(footprint);
  const int pca_iters = quality == Quality::Fast ? 7 : ASTC_PCA_ITERS;
  const int passes =
      quality == Quality::Fast ? 0 : (quality == Quality::Balanced ? ASTC_1P_PASSES : 4);
  PROF_T(_one_be);
  const SinglePartMode *chosen = &SINGLE_PART_MODES[0];
  Pixel best_low{}, best_high{};
  Byte best_grid[16]{};
  uint32_t best_error = UINT32_MAX;
  const bool want_alpha = !opaque;
  Pixel initial_low{}, initial_high{};
  best_endpoints(pixels, info.size, initial_low, initial_high, pca_iters);
  for (const SinglePartMode &mode : SINGLE_PART_MODES) {
    if (want_alpha != (mode.weights->cem == 12))
      continue;
    Pixel low, high;
    Byte grid[16];
    const uint32_t error = fit_single_partition(pixels, opaque, footprint, info, mode, initial_low,
                                                initial_high, passes, low, high, grid);
    if (error < best_error) {
      best_error = error;
      best_low = low;
      best_high = high;
      std::copy_n(grid, 16, best_grid);
      chosen = &mode;
    }
  }
  PROF_A(g_prof_1p_be, _one_be);
  const WeightEncoding &encoding = *chosen->weights;
  pack_block(best_low, best_high, opaque, best_grid, encoding, *chosen->endpoints, output);
  PROF_T(_one_dual);
  if (footprint == 4 && quality != Quality::Fast) {
    uint32_t residual[4]{};
    Byte minimum[4] = {255, 255, 255, 255}, maximum[4]{};
    for (int texel = 0; texel < 16; texel++) {
      const Pixel decoded = interpolate(best_low, best_high, encoding.values[best_grid[texel]]);
      const Byte *source = reinterpret_cast<const Byte *>(pixels + texel);
      const Byte *reconstructed = reinterpret_cast<const Byte *>(&decoded);
      for (int channel = 0; channel < 4; channel++) {
        const int difference = int(source[channel]) - reconstructed[channel];
        residual[channel] += uint32_t(difference * difference);
        minimum[channel] = std::min(minimum[channel], source[channel]);
        maximum[channel] = std::max(maximum[channel], source[channel]);
      }
    }
    int component = -1;
    for (int channel = 0; channel < 3; channel++)
      if (minimum[channel] != maximum[channel]) {
        if (component < 0 || residual[channel] > residual[component])
          component = channel;
      }
    Byte alpha_min = 255, alpha_max = 0;
    for (int texel = 0; texel < 16; texel++) {
      const Byte *source = reinterpret_cast<const Byte *>(pixels + texel);
      alpha_min = std::min(alpha_min, source[3]);
      alpha_max = std::max(alpha_max, source[3]);
    }
    if (ASTC_1P_DUAL && best_error > 1024) {
      if (ASTC_DUAL_RGB && component >= 0 && best_error)
        try_dual_plane(pixels, opaque, component, best_low, best_high, best_error, output);
      if (ASTC_DUAL_ALPHA && !opaque && alpha_min != alpha_max && best_error)
        try_dual_plane(pixels, false, 3, best_low, best_high, best_error, output);
    }
    // Sparse dual-plane modes: high-precision endpoints on a 3x2/2x3 weight
    // grid. Try the varying channel (alpha when it varies, else the worst RGB
    // channel) and the opposite plane assignment. Component 3 with a constant
    // alpha is the common opaque-gradient case: plane 1 is inert and plane 0
    // carries the whole RGB gradient at 8-bit endpoints.
    if (sparse_dual && best_error > uint32_t(ASTC_SPARSE_GATE)) {
      const int sparse_component = (!opaque && alpha_min != alpha_max) ? 3 : component;
      if (sparse_component >= 0)
        try_sparse_dual_planes(pixels, opaque, best_low, best_high, sparse_component, best_error,
                               output);
      const int alternate = sparse_component == 3 ? component : 3;
      if (alternate >= 0 && alternate != sparse_component)
        try_sparse_dual_planes(pixels, opaque, best_low, best_high, alternate, best_error, output);
    }
  }
  PROF_A(g_prof_1p_dual, _one_dual);
  if (quality != Quality::Fast && best_error > ADMISSION_GATE) {
    PROF_T(_one_entry);
    uint32_t current = best_error, current_rgb = UINT32_MAX;
    Pixel decoded[100];
    if (native_astc_decode_block(output, footprint, decoded)) {
      current = 0;
      current_rgb = 0;
      for (int texel = 0; texel < info.size; texel++) {
        current += pixel_error(pixels[texel], decoded[texel]);
        current_rgb += rgb_pixel_error(pixels[texel], decoded[texel]);
      }
    }
    try_two_partitions(pixels, opaque, footprint, info, quality, best_low, best_high, best_grid,
                       encoding, current_rgb, current, pca_iters, output);
    PROF_A(g_prof_1p_entry, _one_entry);
  }
}

Pixel bc_color_to_pixel(uint16_t color, int alpha) {
  const int red = (color >> 11) & 31, green = (color >> 5) & 63, blue = color & 31;
  return {Byte((red << 3) | (red >> 2)), Byte((green << 2) | (green >> 4)),
          Byte((blue << 3) | (blue >> 2)), Byte(alpha)};
}

bool native_astc_transcode_bc_color_alpha(const Byte bc1[8], bool force_four, int alpha,
                                          Byte astc[16]) {
  const uint16_t first = u16(bc1), last = u16(bc1 + 2);
  // BC1 three-colour blocks (first<=last) carry a transparent selector and are
  // never opaque. BC2/BC3 colour halves always decode as four-colour, so the
  // caller passes force_four.
  if (!force_four && first <= last)
    return false;
  Pixel low = bc_color_to_pixel(first, alpha < 0 ? 255 : alpha),
        high = bc_color_to_pixel(last, alpha < 0 ? 255 : alpha);
  const uint32_t selectors = u32(bc1 + 4);
  constexpr Byte mapping[4] = {0, 3, 1, 2};
  Byte grid[16];
  for (int texel = 0; texel < 16; texel++)
    grid[texel] = mapping[(selectors >> (2 * texel)) & 3u];
  order_endpoints(low, high, grid, RGBA_WEIGHTS);
  pack_block(low, high, alpha < 0, grid, RGBA_WEIGHTS, ENDPOINTS_Q256, astc);
  return true;
}

bool native_astc_transcode_bc_dual_seed(const Byte block[16], bool bc3, const Pixel *source,
                                        Byte output[16], BlockError *error, bool try_second) {
  Byte alpha[16];
  int minimum = 0, maximum = 0;
  bool binary = false;
  bc_alpha_seed(bc3, block, alpha, minimum, maximum, binary);
  if (minimum == maximum)
    return false;
  Pixel low, high;
  int target_rgb[16];
  uint8_t selector[16];
  bc_color_seed(block + 8, low, high, target_rgb, selector);
  Byte candidate[16]{};
  if (binary) {
    // 0x441: two weight levels per plane, QUANT_256 endpoints. Plane 1 picks the
    // nearer alpha endpoint; plane 0 picks the nearer colour endpoint from the BC
    // selector parity.
    low.a = Byte(minimum);
    high.a = Byte(maximum);
    Byte grid[16];
    for (int texel = 0; texel < 16; texel++) {
      const bool high_alpha =
          std::abs(int(alpha[texel]) - minimum) > std::abs(maximum - int(alpha[texel]));
      grid[texel] = Byte((selector[texel] & 1) | (high_alpha ? 2 : 0));
    }
    pack_dual_mask(low, high, grid, candidate);
  } else {
    // Smooth alpha: one high-precision sparse dual-plane mode, optionally the
    // second when the first is not good enough. Alpha weights come from the BC
    // alpha representation, never from decoded pixels.
    const uint32_t range = uint32_t(maximum - minimum);
    int target_alpha[16];
    for (int texel = 0; texel < 16; texel++)
      target_alpha[texel] = int((uint32_t(alpha[texel] - minimum) * 64 + range / 2) / range);
    low.a = Byte(minimum);
    high.a = Byte(maximum);
    uint32_t best = UINT32_MAX;
    Byte scratch[16];
    const uint32_t primary = pack_sparse_seeded(source, SPARSE_DUAL_MODES[0], 3, low, high,
                                                target_rgb, target_alpha, true, scratch);
    if (primary < best) {
      best = primary;
      std::copy_n(scratch, 16, candidate);
    }
    if (try_second) {
      const uint32_t second = pack_sparse_seeded(source, SPARSE_DUAL_MODES[1], 3, low, high,
                                                 target_rgb, target_alpha, true, scratch);
      if (second < best) {
        best = second;
        std::copy_n(scratch, 16, candidate);
      }
    }
  }
  Pixel decoded[16];
  if (!native_astc_decode_block(candidate, 4, decoded))
    return false;
  uint32_t rgb = 0, alpha_error = 0;
  for (int texel = 0; texel < 16; texel++) {
    rgb += rgb_pixel_error(source[texel], decoded[texel]);
    const int difference = int(source[texel].a) - decoded[texel].a;
    alpha_error += uint32_t(difference * difference);
  }
  if (error)
    *error = {rgb, alpha_error, rgb + alpha_error};
  std::copy_n(candidate, 16, output);
  return true;
}

/*
  DUALPLANE.md milestone 2: exact binary/two-tone 0x441. When alpha is binary
  (0/255) and the reconstructed RGB has at most two distinct colours, the dense
  dual-plane block is an exact representation: the two RGB values become the
  endpoint pair (ordered by RGB sum), 0/255 the component endpoints, and both
  one-bit planes come straight from the BC selector streams. Works from the BC
  bytes alone, so it can run before decode_source_block. Returns false when the
  alpha half is not binary or RGB has more than two colours.
*/
bool native_astc_transcode_bc_binary_dual(const Byte block[16], bool bc3, Byte astc[16]) {
  Byte alpha[16];
  int minimum = 0, maximum = 0;
  bool binary = false;
  bc_alpha_seed(bc3, block, alpha, minimum, maximum, binary);
  if (!binary)
    return false;
  for (int texel = 0; texel < 16; texel++)
    if (alpha[texel] != 0 && alpha[texel] != 255)
      return false;
  if (minimum == maximum)
    return false;
  const uint16_t c0 = u16(block + 8), c1 = u16(block + 10);
  const Pixel p0 = bc_color_to_pixel(c0, 255), p1 = bc_color_to_pixel(c1, 255);
  Pixel palette[4] = {p0, p1, {0, 0, 0, 255}, {0, 0, 0, 255}};
  for (int channel = 0; channel < 3; channel++) {
    const Byte first = reinterpret_cast<const Byte *>(&p0)[channel];
    const Byte last = reinterpret_cast<const Byte *>(&p1)[channel];
    reinterpret_cast<Byte *>(&palette[2])[channel] = Byte((2 * int(first) + int(last)) / 3);
    reinterpret_cast<Byte *>(&palette[3])[channel] = Byte((int(first) + 2 * int(last)) / 3);
  }
  const uint32_t selectors = u32(block + 12);
  Pixel colors[16];
  for (int texel = 0; texel < 16; texel++)
    colors[texel] = palette[(selectors >> (2 * texel)) & 3u];
  Pixel first = colors[0], second{};
  int distinct = 1;
  for (int texel = 1; texel < 16; texel++) {
    if (colors[texel].r == first.r && colors[texel].g == first.g && colors[texel].b == first.b)
      continue;
    if (distinct == 1) {
      second = colors[texel];
      distinct = 2;
    } else if (colors[texel].r != second.r || colors[texel].g != second.g ||
               colors[texel].b != second.b)
      return false;
  }
  if (distinct == 1)
    second = first;
  if (int(first.r) + first.g + first.b > int(second.r) + second.g + second.b)
    std::swap(first, second);
  Pixel low = first, high = second;
  low.a = Byte(minimum);
  high.a = Byte(maximum);
  Byte grid[16];
  for (int texel = 0; texel < 16; texel++) {
    const bool high_rgb =
        colors[texel].r == high.r && colors[texel].g == high.g && colors[texel].b == high.b;
    const bool high_alpha = alpha[texel] == high.a;
    grid[texel] = Byte((high_rgb ? 1 : 0) | (high_alpha ? 2 : 0));
  }
  pack_dual_mask(low, high, grid, astc);
  return true;
}

bool native_astc_transcode_bc1_opaque(const Byte bc1[8], Byte astc[16]) {
  const uint16_t first = u16(bc1), last = u16(bc1 + 2);
  // The RGB4/CEM8 direct form carries no alpha endpoints, so the three-colour
  // transparent-selector case cannot use it and must reject.
  if (first <= last)
    return false;
  Pixel low = bc_color_to_pixel(first, 255), high = bc_color_to_pixel(last, 255);
  const uint32_t selectors = u32(bc1 + 4);
  constexpr Byte mapping[4] = {0, 3, 1, 2};
  Byte grid[16];
  for (int texel = 0; texel < 16; texel++)
    grid[texel] = mapping[(selectors >> (2 * texel)) & 3u];
  order_endpoints(low, high, grid, RGB4_WEIGHTS);
  pack_block(low, high, true, grid, RGB4_WEIGHTS, ENDPOINTS_Q256, astc);
  return true;
}

/*
  Search-free best-effort pack for ReencodeMode::Transcode (PATHWAY.md Phase 6).
  The exact source-derived candidates cover the classes whose palette maps to a
  single ASTC endpoint pair; this covers the rest (BC1 cut-out, BC2/BC3 binary
  and multilevel alpha, and generated-mip pixels). Endpoints are the block's
  per-channel min/max and the grid is a single weight assignment: no PCA
  iterations, endpoint refinement, dual-plane or two-partition search. Only a
  genuinely constant block is emitted flat, never a general average fallback.
*/
void native_astc_transcode_pixels(const Pixel *pixels, int footprint, Byte output[16]) {
  bool opaque = true, constant = true;
  const uint32_t reference = u32(reinterpret_cast<const Byte *>(pixels));
  Byte low[4] = {255, 255, 255, 255}, high[4] = {0, 0, 0, 0};
  for (int texel = 0; texel < footprint * footprint; texel++) {
    const Byte *channels = reinterpret_cast<const Byte *>(pixels + texel);
    opaque &= channels[3] == 255;
    constant &= u32(channels) == reference;
    for (int channel = 0; channel < 4; channel++) {
      low[channel] = std::min(low[channel], channels[channel]);
      high[channel] = std::max(high[channel], channels[channel]);
    }
  }
  if (constant) {
    const WeightEncoding &encoding = opaque ? RGB_WEIGHTS : RGBA_WEIGHTS;
    const Byte grid[16]{};
    pack_block(pixels[0], pixels[0], opaque, grid, encoding, ENDPOINTS_Q256, output);
    return;
  }
  Pixel lo, hi;
  std::memcpy(reinterpret_cast<Byte *>(&lo), low, 4);
  std::memcpy(reinterpret_cast<Byte *>(&hi), high, 4);
  if (opaque) {
    lo.a = 255;
    hi.a = 255;
  }
  // Opaque blocks use 0x053/CEM8 with its 8 weight levels and QUANT_256
  // endpoints; alpha blocks use the CEM12 form (0x053, QUANT_192 endpoints)
  // that the full encoder already prefers for single-plane alpha.
  const WeightEncoding &encoding = opaque ? RGB_WEIGHTS : RGBA8_WEIGHTS;
  const EndpointQuant &endpoints =
      *single_partition_endpoints(encoding.mode, unsigned(encoding.cem));
  const Infill &info = infill_for(footprint);
  Byte grid[16]{};
  if (footprint != 4)
    initialize_grid(pixels, footprint, lo, hi, encoding, grid);
  assign_weights(pixels, lo, hi, info, encoding, grid);
  // `lo`/`hi` are the per-channel extrema, so sum(lo.rgb) <= sum(hi.rgb) holds
  // channel-wise and the blue-contraction swap in order_endpoints can never
  // fire. The second assign_weights the generic fit uses after a possible swap
  // would recompute the same grid, so it is skipped here.
  pack_block(lo, hi, opaque, grid, encoding, endpoints, output);
}

bool native_astc_decode_block(const Byte input[16], int footprint, Pixel *pixels) {
  if (footprint != 4 && footprint != 6 && footprint != 8 && footprint != 10)
    return false;
  if (input[0] == 0xfc && input[1] == 0xfd &&
      std::memcmp(input + 2, "\xff\xff\xff\xff\xff\xff", 6) == 0) {
    const Pixel color{Byte((u16(input + 8) + 128) / 257), Byte((u16(input + 10) + 128) / 257),
                      Byte((u16(input + 12) + 128) / 257), Byte((u16(input + 14) + 128) / 257)};
    std::fill_n(pixels, footprint * footprint, color);
    return true;
  }
  const unsigned mode = getbits(input, 0, 11), cem = getbits(input, 13, 4);
  const unsigned partcount = getbits(input, 11, 2);
  if (partcount == 1) {
    const unsigned seed = getbits(input, 13, 10);
    const unsigned field = getbits(input, 23, 6);
    if (field & 3u)
      return false;
    const unsigned partition_cem = field >> 2;
    if (partition_cem != 8 && partition_cem != 12)
      return false;
    const TwoPartMode *mode_entry = two_part_mode(uint16_t(mode));
    if (!mode_entry)
      return false;
    const bool rgb = partition_cem == 8;
    const EndpointQuant *endpoints = rgb ? mode_entry->rgb : mode_entry->rgba;
    if (!endpoints)
      return false;
    const int channels = rgb ? 3 : 4, value_count = rgb ? 12 : 16;
    uint8_t values[16];
    if (!ise::unpack(endpoints->ise, value_count, input, 29, false, values))
      return false;
    Pixel pairs[4];
    if (rgb)
      for (int part = 0; part < 4; part++)
        pairs[part].a = 255;
    int index = 0;
    for (int partition = 0; partition < 2; partition++) {
      for (int channel = 0; channel < channels; channel++) {
        for (int side = 0; side < 2; side++) {
          reinterpret_cast<Byte *>(pairs + partition * 2 + side)[channel] =
              endpoints->unquant[values[index++]];
        }
      }
    }
    Byte grid[16]{};
    if (!decode_weights_ise(input, *mode_entry->weights, grid))
      return false;
    for (int partition = 0; partition < 2; partition++)
      uncontract_if_needed(pairs[partition * 2], pairs[partition * 2 + 1]);
    const Infill &info = infill_for(footprint);
    for (int texel = 0; texel < info.size; texel++) {
      const int part = select_partition(int(seed), texel % footprint, texel / footprint, footprint);
      pixels[texel] = interpolate(pairs[part * 2], pairs[part * 2 + 1],
                                  info.weight(texel, grid, *mode_entry->weights));
    }
    return true;
  }
  if (partcount)
    return false;
  if (const SparseDualMode *sparse = sparse_dual_mode(uint16_t(mode))) {
    if (cem != 12 || footprint != 4)
      return false;
    const SparseGrid &grid = *sparse->grid;
    uint8_t values[8];
    if (!ise::unpack(ENDPOINTS_Q256.ise, 8, input, 17, false, values))
      return false;
    Pixel low{0, 0, 0, 255}, high{0, 0, 0, 255};
    Byte *first = reinterpret_cast<Byte *>(&low);
    Byte *last = reinterpret_cast<Byte *>(&high);
    for (int channel = 0; channel < 4; channel++) {
      first[channel] = values[2 * channel];
      last[channel] = values[2 * channel + 1];
    }
    uncontract_if_needed(low, high);
    const int weight_bits = weight_stream_bits(sparse->format, 2 * grid.nnodes);
    const int component = int(getbits(input, 128 - weight_bits - 2, 2));
    if (component > 3)
      return false;
    uint8_t sequence[12];
    if (!ise::unpack(sparse->format, 2 * grid.nnodes, input, 0, true, sequence))
      return false;
    Byte primary[8]{}, secondary[8]{};
    for (int index = 0; index < grid.nnodes; index++) {
      const unsigned first_value = sequence[2 * index], second_value = sequence[2 * index + 1];
      if (first_value >= unsigned(sparse->count) || second_value >= unsigned(sparse->count))
        return false;
      primary[index] = sparse->unscramble ? sparse->unscramble[first_value] : Byte(first_value);
      secondary[index] = sparse->unscramble ? sparse->unscramble[second_value] : Byte(second_value);
    }
    for (int texel = 0; texel < 16; texel++) {
      Pixel result = interpolate(low, high, sparse_weight(grid, texel, primary, sparse->values));
      const Pixel component_value =
          interpolate(low, high, sparse_weight(grid, texel, secondary, sparse->values));
      reinterpret_cast<Byte *>(&result)[component] =
          reinterpret_cast<const Byte *>(&component_value)[component];
      pixels[texel] = result;
    }
    return true;
  }
  if (getbits(input, 11, 2) != 0)
    return false;
  const WeightEncoding *encoding =
      mode == DUAL_BLOCK_MODE ? nullptr : encoding_from_mode(uint16_t(mode), cem);
  if (mode != DUAL_BLOCK_MODE) {
    if (!encoding)
      return false;
    if (cem != unsigned(encoding->cem))
      return false;
  } else {
    if ((cem != 8 && cem != 12))
      return false;
    if (footprint != 4)
      return false;
  }
  Pixel low{0, 0, 0, 255}, high{0, 0, 0, 255};
  Byte *first = reinterpret_cast<Byte *>(&low);
  Byte *last = reinterpret_cast<Byte *>(&high);
  const EndpointQuant &endpoints = *single_partition_endpoints(uint16_t(mode), cem);
  const int endpoint_channels = cem == 8 ? 3 : 4;
  uint8_t values[16];
  if (!ise::unpack(endpoints.ise, endpoint_channels * 2, input, 17, false, values))
    return false;
  for (int channel = 0; channel < endpoint_channels; channel++) {
    const int ise_low = values[2 * channel], ise_high = values[2 * channel + 1];
    first[channel] = endpoints.unquant ? endpoints.unquant[ise_low] : Byte(ise_low);
    last[channel] = endpoints.unquant ? endpoints.unquant[ise_high] : Byte(ise_high);
  }
  uncontract_if_needed(low, high);
  Byte grid[16]{};
  if (mode == DUAL_BLOCK_MODE) {
    for (int node = 0; node < 16; node++)
      for (int bit = 0; bit < RGBA_WEIGHTS.bits; bit++) {
        const int position = 127 - node * RGBA_WEIGHTS.bits - bit;
        grid[node] |= Byte(((input[position / 8] >> (position % 8)) & 1u) << bit);
      }
    const unsigned component = getbits(input, 94, 2);
    for (int texel = 0; texel < 16; texel++) {
      pixels[texel] = (grid[texel] & 1) ? high : low;
      reinterpret_cast<Byte *>(pixels + texel)[component] =
          (grid[texel] & 2) ? last[component] : first[component];
    }
    return true;
  }
  if (!decode_weights_ise(input, *encoding, grid))
    return false;
  const Infill &info = infill_for(footprint);
  for (int texel = 0; texel < info.size; texel++)
    pixels[texel] = interpolate(low, high, info.weight(texel, grid, *encoding));
  return true;
}

bool native_astc_block_error(const Pixel *source, int footprint, const Byte input[16],
                             BlockError *error) {
  if (footprint != 4 && footprint != 6 && footprint != 8 && footprint != 10)
    return false;
  Pixel decoded[100];
  if (!native_astc_decode_block(input, footprint, decoded))
    return false;
  uint32_t rgb = 0, alpha = 0, rgba = 0;
  for (int texel = 0; texel < footprint * footprint; texel++) {
    const int red = int(source[texel].r) - decoded[texel].r;
    const int green = int(source[texel].g) - decoded[texel].g;
    const int blue = int(source[texel].b) - decoded[texel].b;
    const int a = int(source[texel].a) - decoded[texel].a;
    const uint32_t color = uint32_t(red * red + green * green + blue * blue);
    rgb += color;
    alpha += uint32_t(a * a);
    rgba += color + uint32_t(a * a);
  }
  if (error)
    *error = {rgb, alpha, rgba};
  return true;
}
}

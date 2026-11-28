#include "etc.hpp"
#include "cpu.hpp"
#include <cmath>

namespace rtc {
namespace {
// clang-format off
constexpr int mod[8][4] = {
    {2, 8, -2, -8},
    {5, 17, -5, -17},
    {9, 29, -9, -29},
    {13, 42, -13, -42},
    {18, 60, -18, -60},
    {24, 80, -24, -80},
    {33, 106, -33, -106},
    {47, 183, -47, -183}
};

constexpr int pmod[8][4] = {
    {0, 8, 0, -8},
    {0, 17, 0, -17},
    {0, 29, 0, -29},
    {0, 42, 0, -42},
    {0, 60, 0, -60},
    {0, 80, 0, -80},
    {0, 106, 0, -106},
    {0, 183, 0, -183}
};

// OpenGL ES 3.0 appendix C, table C.10 (8-bit alpha, not R11 EAC).
constexpr int amod[16][8] = {
    {-3, -6, -9, -15, 2, 5, 8, 14},
    {-3, -7, -10, -13, 2, 6, 9, 12},
    {-2, -5, -8, -13, 1, 4, 7, 12},
    {-2, -4, -6, -13, 1, 3, 5, 12},
    {-3, -6, -8, -12, 2, 5, 7, 11},
    {-3, -7, -9, -11, 2, 6, 8, 10},
    {-4, -7, -8, -11, 3, 6, 7, 10},
    {-3, -5, -8, -11, 2, 4, 7, 10},
    {-2, -6, -8, -10, 1, 5, 7, 9},
    {-2, -5, -8, -10, 1, 4, 7, 9},
    {-2, -4, -8, -10, 1, 3, 7, 9},
    {-2, -5, -7, -10, 1, 4, 6, 9},
    {-3, -4, -7, -10, 2, 3, 6, 9},
    {-1, -2, -3, -10, 0, 1, 2, 9},
    {-4, -6, -8, -9, 3, 5, 7, 8},
    {-3, -5, -7, -9, 2, 4, 6, 8}
};
// clang-format on

void encode_alpha(const Pixel *px, Quality quality, Byte output[8]) {
  int lo = 255, hi = 0;
  for (int i = 0; i < 16; i++) {
    lo = std::min(lo, int(px[i].a));
    hi = std::max(hi, int(px[i].a));
  }
  if (lo == hi) {
    // Table 13 selector 4 has modifier zero; keep the multiplier legal (1).
    output[0] = Byte(lo);
    output[1] = 0x1d;
    uint64_t bits = 0;
    for (int i = 0; i < 16; i++)
      bits = (bits << 3) | 4;
    for (int i = 0; i < 6; i++)
      output[2 + i] = Byte(bits >> (40 - i * 8));
    return;
  }
  // Alpha often repeats (cutouts and antialiased edges). Fit each distinct
  // value once, then weight its exact integer error by its frequency. Delay
  // the 48-bit selector packing until a candidate actually improves the fit.
  Byte values[16], counts[16]{}, sample_of[16];
  int samples = 0;
  for (int x = 0; x < 4; x++)
    for (int y = 0; y < 4; y++) {
      const Byte alpha = px[y * 4 + x].a;
      int sample = 0;
      while (sample < samples && values[sample] != alpha)
        ++sample;
      if (sample == samples)
        values[samples++] = alpha;
      ++counts[sample];
      sample_of[x * 4 + y] = Byte(sample);
    }
  uint32_t best = UINT32_MAX;
  auto fit = [&](int table, int multiplier, int base) {
    base = std::clamp(base, 0, 255);
    int palette[8];
    for (int s = 0; s < 8; s++)
      palette[s] = std::clamp(base + amod[table][s] * multiplier, 0, 255);
    uint32_t error = 0;
    Byte selectors[16];
    for (int sample = 0; sample < samples; sample++) {
      const int alpha = values[sample];
      int selector = 0, nearest = INT32_MAX;
      for (int s = 0; s < 8; s++) {
        const int delta = alpha - palette[s], squared = delta * delta;
        if (squared < nearest) {
          nearest = squared;
          selector = s;
        }
      }
      error += uint32_t(nearest) * counts[sample];
      selectors[sample] = Byte(selector);
      if (error >= best)
        return;
    }
    best = error;
    output[0] = Byte(base);
    output[1] = Byte((multiplier << 4) | table);
    uint64_t bits = 0;
    for (int texel = 0; texel < 16; texel++)
      bits = (bits << 3) | selectors[sample_of[texel]];
    for (int i = 0; i < 6; i++)
      output[2 + i] = Byte(bits >> (40 - i * 8));
  };
  // Bounded range-seeded search: three base proposals, a small multiplier
  // neighbourhood in fast/balanced, all multipliers in best. No allocations.
  for (int table = 0; table < 16 && best; table++) {
    const int span = amod[table][7] - amod[table][3];
    const int seed = std::clamp((hi - lo + span / 2) / span, 1, 15);
    const int radius = quality == Quality::Fast ? 1 : 2;
    const int first = quality == Quality::Best ? 1 : std::max(1, seed - radius);
    const int last = quality == Quality::Best ? 15 : std::min(15, seed + radius);
    for (int m = first; m <= last && best; m++) {
      fit(table, m, lo - amod[table][3] * m);
      fit(table, m, hi - amod[table][7] * m);
      fit(table, m, (lo + hi - (amod[table][3] + amod[table][7]) * m + 1) / 2);
    }
  }
}

int expand(int v, int bits) {
  return bits == 5 ? ((v << 3) | (v >> 2)) : ((v << 4) | v);
}

int quant(int v, int bits) {
  int max = (1 << bits) - 1;
  return (v * max + 127) / 255;
}

// The same expanded channel and modifier recur across endpoint candidates.
// Two immutable 8 KiB tables replace per-candidate channel clamping.
constexpr auto channel_palettes(bool punchthrough) {
  std::array<std::array<Byte, 32>, 256> colors{};
  for (int base = 0; base < 256; base++)
    for (int table = 0; table < 8; table++)
      for (int selector = 0; selector < 4; selector++)
        colors[base][4 * table + selector] = Byte(std::clamp(
            base + (punchthrough ? pmod[table][selector] : mod[table][selector]), 0, 255));
  return colors;
}

constexpr auto ETC_CHANNELS = channel_palettes(false);
constexpr auto PUNCHTHROUGH_CHANNELS = channel_palettes(true);

// Sixteen bytes per fit; the entire search is stack-resident and allocation-free.
struct Fit {
  uint32_t err;
  Byte q[3], tab, sel[8];
};

static_assert(sizeof(Fit) == 16);

// Only [0,count) is used; every fit is fully assigned before insertion.
struct CandidateSet {
  std::array<Fit, 64> v;
  size_t count{};
};

int xyindex(int flip, int sb, int i) {
  int x = flip ? i % 4 : (sb * 2 + i % 2);
  int y = flip ? (sb * 2 + i / 4) : i / 2;
  return y * 4 + x;
}

static uint32_t fit_selectors(const Pixel *px, bool pta, const int rgb[3], Byte &best_table,
                              Byte sels[8]) {
  EtcPalette palette;
  const auto &channels = pta ? PUNCHTHROUGH_CHANNELS : ETC_CHANNELS;
  const auto &red = channels[rgb[0]];
  const auto &green = channels[rgb[1]];
  const auto &blue = channels[rgb[2]];
  for (int tab = 0; tab < 8; tab++) {
    for (int selector = 0; selector < 4; selector++) {
      const int entry = 4 * tab + selector;
      palette[tab][selector] = {red[entry], green[entry], blue[entry], 255};
    }
  }
  static const EtcSelector select = choose_cpu("auto").select_etc;
  return select(px, palette, pta, best_table, sels);
}

struct Subblock {
  Pixel pixels[8];
  int average[3];
  double axis[3];
};

Subblock prepare_subblock(const Pixel *px, int flip, int sb, bool pta, int radius) {
  Subblock block{};
  for (int i = 0; i < 8; i++)
    block.pixels[i] = px[xyindex(flip, sb, i)];
  double avg[3]{}, cov[3][3]{};
  int weight = 0;
  for (const Pixel &p : block.pixels) {
    if (pta && p.a < 128)
      continue;
    avg[0] += p.r;
    avg[1] += p.g;
    avg[2] += p.b;
    ++weight;
  }
  if (weight)
    for (double &x : avg)
      x /= weight;
  for (int c = 0; c < 3; c++)
    block.average[c] = int(std::lround(avg[c]));
  // Fast uses only the average. Other qualities reuse one PCA estimate for
  // the 4-bit and 5-bit endpoint searches of this split.
  if (!radius)
    return block;
  for (const Pixel &p : block.pixels) {
    if (pta && p.a < 128)
      continue;
    const double v[3] = {p.r - avg[0], p.g - avg[1], p.b - avg[2]};
    for (int c = 0; c < 3; c++)
      for (int d = 0; d < 3; d++)
        cov[c][d] += v[c] * v[d];
  }
  double *axis = block.axis;
  axis[0] = axis[1] = axis[2] = 1.;
  for (int i = 0; i < 4; i++) {
    double v[3]{};
    for (int c = 0; c < 3; c++)
      for (int d = 0; d < 3; d++)
        v[c] += cov[c][d] * axis[d];
    double len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (len < 1e-8)
      break;
    for (int c = 0; c < 3; c++)
      axis[c] = v[c] / len;
  }
  return block;
}

// PCA-biased endpoint search. One 8-pixel covariance estimate narrows the
// endpoint search from an r*g*b volume (125 fits per subblock for "best") to
// fewer than 48 targeted fits; no heap allocations or per-candidate decoding.
CandidateSet make_candidates(const Subblock &block, int bits, bool pta, int radius) {
  const double *axis = block.axis;
  int center[3]{};
  for (int c = 0; c < 3; c++)
    center[c] = quant(block.average[c], bits);
  const int lim = (1 << bits) - 1;
  CandidateSet out;
  // Every proposal lies within two steps of center. Remember the 5^3 local
  // positions directly instead of rescanning all previous candidates.
  uint64_t seen[2]{};
  auto add = [&](int r, int g, int b) {
    r = std::clamp(r, 0, lim);
    g = std::clamp(g, 0, lim);
    b = std::clamp(b, 0, lim);
    const unsigned position =
        unsigned(((r - center[0] + 2) * 5 + g - center[1] + 2) * 5 + b - center[2] + 2);
    const uint64_t mask = uint64_t(1) << (position % 64);
    if (seen[position / 64] & mask)
      return;
    seen[position / 64] |= mask;
    if (out.count >= out.v.size())
      throw Error("internal ETC PCA candidate capacity");
    Fit f;
    f.q[0] = Byte(r);
    f.q[1] = Byte(g);
    f.q[2] = Byte(b);
    int rgb[3] = {expand(r, bits), expand(g, bits), expand(b, bits)};
    f.err = fit_selectors(block.pixels, pta, rgb, f.tab, f.sel);
    out.v[out.count++] = f;
  };
  add(center[0], center[1], center[2]);
  if (radius >= 1) {
    // Strongest covariance axis plus independent channel adjustment; these
    // outperform an isotropic cube on long two-color ramps.
    for (int step : {-1, 1}) {
      add(center[0] + int(std::lround(step * axis[0])),
          center[1] + int(std::lround(step * axis[1])),
          center[2] + int(std::lround(step * axis[2])));
      for (int c = 0; c < 3; c++) {
        int v[3] = {center[0], center[1], center[2]};
        v[c] += step;
        add(v[0], v[1], v[2]);
      }
    }
  }
  if (radius >= 2) {
    for (int r = -1; r <= 1; r++)
      for (int g = -1; g <= 1; g++)
        for (int b = -1; b <= 1; b++)
          add(center[0] + r, center[1] + g, center[2] + b);
    for (int step : {-2, 2}) {
      add(center[0] + int(std::lround(step * axis[0])),
          center[1] + int(std::lround(step * axis[1])),
          center[2] + int(std::lround(step * axis[2])));
      for (int c = 0; c < 3; c++) {
        int v[3] = {center[0], center[1], center[2]};
        v[c] += step;
        add(v[0], v[1], v[2]);
      }
    }
  }
  return out;
}

void make_block(const Fit &a, const Fit &b, int flip, bool diff, bool opaque, Byte out[8]) {
  for (int c = 0; c < 3; c++)
    out[c] = diff ? Byte((a.q[c] << 3) | ((b.q[c] - a.q[c]) & 7)) : Byte((a.q[c] << 4) | b.q[c]);
  out[3] = Byte((a.tab << 5) | (b.tab << 2) | ((diff ? 1 : 0) << 1) | flip);
  // ETC2 RGB8A1 uses bit 33 as opaque, rather than differential. All blocks here use differential.
  if (diff && !opaque)
    out[3] &= Byte(~2u);
  uint32_t selectors = 0;
  for (int sb = 0; sb < 2; sb++)
    for (int i = 0; i < 8; i++) {
      int p = xyindex(flip, sb, i), x = p % 4, y = p / 4, bit = x * 4 + y,
          s = sb ? b.sel[i] : a.sel[i];
      selectors |= uint32_t(s & 1) << bit;
      selectors |= uint32_t(s >> 1) << uint32_t(16 + bit);
    }
  for (int i = 0; i < 4; i++)
    out[4 + i] = Byte(selectors >> (24 - i * 8));
}

// Search one split by independently fitting its endpoints. Differential pairing uses only
// legal three-bit signed differences, so the output never accidentally selects T/H/planar.
void encode(const Pixel *px, Quality q, bool pta, Byte output[8]) {
  int radius = q == Quality::Fast ? 0 : (q == Quality::Balanced ? 1 : 2);
  bool allOpaque = true;
  for (int i = 0; i < 16; i++)
    allOpaque &= px[i].a >= 128;
  uint64_t best = UINT64_MAX;
  for (int flip = 0; flip < 2; flip++) {
    const bool cutout = pta && !allOpaque;
    const Subblock first = prepare_subblock(px, flip, 0, cutout, radius);
    const Subblock second = prepare_subblock(px, flip, 1, cutout, radius);
    // ETC1 individual mode; forbidden in ETC2 RGB8A1 even when entirely opaque.
    if (!pta) {
      auto a = make_candidates(first, 4, false, radius);
      auto b = make_candidates(second, 4, false, radius);
      const Fit *aa = &*std::min_element(a.v.begin(), a.v.begin() + a.count,
                                         [](auto &l, auto &r) { return l.err < r.err; });
      const Fit *bb = &*std::min_element(b.v.begin(), b.v.begin() + b.count,
                                         [](auto &l, auto &r) { return l.err < r.err; });
      if (aa->err + bb->err < best) {
        best = aa->err + bb->err;
        make_block(*aa, *bb, flip, false, true, output);
      }
      if (!best)
        return;
    }
    auto a = make_candidates(first, 5, cutout, radius);
    auto b = make_candidates(second, 5, cutout, radius);
    for (size_t i = 0; i < a.count; i++)
      for (size_t j = 0; j < b.count; j++) {
        const auto &f = a.v[i];
        const auto &g = b.v[j];
        bool legal = true;
        for (int c = 0; c < 3; c++) {
          int d = g.q[c] - f.q[c];
          if (d < -4 || d > 3) {
            legal = false;
            break;
          }
        }
        if (legal && f.err + g.err < best) {
          best = f.err + g.err;
          make_block(f, g, flip, true, true, output);
          if (pta && !allOpaque)
            output[3] &= Byte(~2u);
          if (!best)
            return;
        }
      }
  }
  if (best != UINT64_MAX)
    return;
  // Always produce a legal differential block, even if the two regions are far
  // apart: approximate both from their combined average and fit selectors anew.
  uint64_t avg[3]{};
  int count = 0;
  for (int i = 0; i < 16; i++)
    if (!pta || px[i].a >= 128) {
      avg[0] += px[i].r;
      avg[1] += px[i].g;
      avg[2] += px[i].b;
      count++;
    }
  Fit a{}, b{};
  int rgb[3]{};
  for (int c = 0; c < 3; c++)
    a.q[c] = b.q[c] = count ? quant(int(avg[c] / count), 5) : 0;
  for (int c = 0; c < 3; c++)
    rgb[c] = expand(a.q[c], 5);
  const bool cutout = pta && !allOpaque;
  const Subblock first = prepare_subblock(px, 0, 0, cutout, 0);
  const Subblock second = prepare_subblock(px, 0, 1, cutout, 0);
  a.err = fit_selectors(first.pixels, cutout, rgb, a.tab, a.sel);
  b.err = fit_selectors(second.pixels, cutout, rgb, b.tab, b.sel);
  make_block(a, b, 0, true, true, output);
  if (pta && !allOpaque)
    output[3] &= Byte(~2u);
}
}

void encode_etc1(const Pixel *rgba, Quality q, Byte output[8]) {
  encode(rgba, q, false, output);
}

void encode_etc2a1(const Pixel *rgba, Quality q, Byte output[8]) {
  encode(rgba, q, true, output);
}

void encode_eac_alpha(const Pixel *rgba, Quality q, Byte output[8]) {
  encode_alpha(rgba, q, output);
}

void encode_etc2rgba(const Pixel *rgba, Quality q, Byte output[16]) {
  encode_alpha(rgba, q, output);
  // ETC1 individual/differential blocks are also legal ETC2 RGB blocks.
  encode_etc1(rgba, q, output + 8);
}

void decode_etc(const Byte p[8], bool punchthrough, Pixel out[16]) {
  bool opaque = (p[3] & 2) != 0;
  bool diff = opaque || punchthrough;
  int q[2][3]{};
  for (int c = 0; c < 3; c++) {
    if (diff) {
      int base = p[c] >> 3;
      int delta = p[c] & 7;
      if (delta >= 4)
        delta -= 8;
      q[0][c] = expand(base, 5);
      if (base + delta < 0 || base + delta > 31)
        throw Error("ETC2 T/H/planar not supported by test decoder");
      q[1][c] = expand(base + delta, 5);
    } else {
      q[0][c] = expand(p[c] >> 4, 4);
      q[1][c] = expand(p[c] & 15, 4);
    }
  }
  int flip = p[3] & 1, tab[2] = {(p[3] >> 5) & 7, (p[3] >> 2) & 7};
  uint32_t sels = uint32_t(p[4]) << 24 | uint32_t(p[5]) << 16 | uint32_t(p[6]) << 8 | p[7];
  for (int y = 0; y < 4; y++)
    for (int x = 0; x < 4; x++) {
      int bit = x * 4 + y, sel = ((sels >> bit) & 1) | (((sels >> (16 + bit)) & 1) << 1);
      bool transparent = punchthrough && !opaque && sel == 2;
      int sub = flip ? (y >= 2) : (x >= 2);
      int delta = (punchthrough && !opaque) ? pmod[tab[sub]][sel] : mod[tab[sub]][sel];
      out[y * 4 + x] = transparent ? Pixel{0, 0, 0, 0}
                                   : Pixel{clamp8(q[sub][0] + delta), clamp8(q[sub][1] + delta),
                                           clamp8(q[sub][2] + delta), 255};
    }
}

void decode_etc2rgba(const Byte block[16], Pixel out[16]) {
  decode_etc(block + 8, false, out);
  uint64_t bits = 0;
  for (int i = 2; i < 8; i++)
    bits = (bits << 8) | block[i];
  const int base = block[0], multiplier = block[1] >> 4, table = block[1] & 15;
  for (int x = 0; x < 4; x++)
    for (int y = 0; y < 4; y++) {
      const int selector = int((bits >> (45 - 3 * (x * 4 + y))) & 7);
      out[y * 4 + x].a = clamp8(base + amod[table][selector] * multiplier);
    }
}
}

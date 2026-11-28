// PNG -> DDS RGBA8, DXT1 or DXT5 (legacy DDS_HEADER, no DX10 header).
// Base level preserves PNG dimensions and RGBA samples without scaling.
// Optional --mips N advertises exactly N levels, including the original.
// By default write one additional *unadvertised* valid mip level to protect
// against the game's legacy loader reading index N (off-by-one).
// Downsampled levels use alpha-aware area filtering, or with --mip-filter
// channels an independent average of every channel (game font atlases keep an
// outline mask in RGB under zero alpha). Requires libpng.

#include <png.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

struct Image {
  uint32_t width = 0, height = 0;
  std::vector<unsigned char> rgba;
};

// libpng uses longjmp for decoding errors. Construct containers before
// setjmp; no C++ objects requiring unwinding are constructed inside it.
Image read_png(const fs::path &path) {
  FILE *file = std::fopen(path.string().c_str(), "rb");
  if (!file)
    throw std::runtime_error("cannot open PNG: " + path.string());

  png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
  if (!png) {
    std::fclose(file);
    throw std::runtime_error("png_create_read_struct failed");
  }
  png_infop info = png_create_info_struct(png);
  if (!info) {
    png_destroy_read_struct(&png, nullptr, nullptr);
    std::fclose(file);
    throw std::runtime_error("png_create_info_struct failed");
  }

  Image image;
  std::vector<png_bytep> rows;
  const char *error = "PNG decode failed (invalid or unsupported PNG)";
  // libpng's longjmp bypasses ordinary C++ unwinding; all allocations below
  // belong to objects initialized above this checkpoint.
  if (setjmp(png_jmpbuf(png))) {
    png_destroy_read_struct(&png, &info, nullptr);
    std::fclose(file);
    throw std::runtime_error(error);
  }

  png_init_io(png, file);
  png_read_info(png, info);

  image.width = png_get_image_width(png, info);
  image.height = png_get_image_height(png, info);
  const int original_color_type = png_get_color_type(png, info);
  const int original_bit_depth = png_get_bit_depth(png, info);
  if (!image.width || !image.height || image.width > UINT32_MAX / 4u) {
    error = "image dimensions are invalid or too wide for DDS pitch";
    png_error(png, error);
  }
  const size_t pitch = static_cast<size_t>(image.width) * 4u;
  if (image.height > std::numeric_limits<size_t>::max() / pitch) {
    error = "image too large";
    png_error(png, error);
  }

  // Expand color types to 8-bit straight RGBA without calling png_set_gamma.
  // 16-bit input is down-converted by keeping the high 8 bits per channel.
  if (original_bit_depth == 16)
    png_set_strip_16(png);
  if (original_color_type == PNG_COLOR_TYPE_PALETTE)
    png_set_palette_to_rgb(png);
  if (original_color_type == PNG_COLOR_TYPE_GRAY && original_bit_depth < 8)
    png_set_expand_gray_1_2_4_to_8(png);
  const bool has_trns = png_get_valid(png, info, PNG_INFO_tRNS) != 0;
  if (has_trns)
    png_set_tRNS_to_alpha(png);
  if (original_color_type == PNG_COLOR_TYPE_GRAY ||
      original_color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
    png_set_gray_to_rgb(png);
  if (!(original_color_type & PNG_COLOR_MASK_ALPHA) && !has_trns)
    png_set_filler(png, 0xFF, PNG_FILLER_AFTER);

  png_set_interlace_handling(png);
  png_read_update_info(png, info);
  if (png_get_bit_depth(png, info) != 8 || png_get_channels(png, info) != 4 ||
      png_get_rowbytes(png, info) != pitch) {
    error = "PNG could not be normalized to 8-bit RGBA";
    png_error(png, error);
  }

  image.rgba.resize(pitch * image.height);
  rows.resize(image.height);
  for (uint32_t y = 0; y < image.height; ++y)
    rows[y] = image.rgba.data() + static_cast<size_t>(y) * pitch;
  png_read_image(png, rows.data());
  png_read_end(png, nullptr);
  png_destroy_read_struct(&png, &info, nullptr);
  std::fclose(file);
  return image;
}

// Optional renderer-side workaround: double texture dimensions and insert
// bilinearly interpolated texels between the original samples. This does NOT
// request GL_LINEAR (DDS cannot encode a sampling state), but it can mitigate
// point-sampling artifacts in a buggy engine/previewer. No change unless the
// user explicitly supplies --linear-upsample-2x. It costs 4x pixel memory.
Image linear_upsample_2x(const Image &src) {
  if (src.width > UINT32_MAX / 2u || src.height > UINT32_MAX / 2u)
    throw std::runtime_error("cannot double dimensions (DDS width/height overflow)");
  Image dst;
  dst.width = src.width * 2u;
  dst.height = src.height * 2u;
  const uint64_t pixels = uint64_t(dst.width) * dst.height;
  if (pixels > std::numeric_limits<size_t>::max() / 4u || dst.width > UINT32_MAX / 4u)
    throw std::runtime_error("upsampled DDS exceeds address or pitch limits");
  dst.rgba.resize(size_t(pixels) * 4);
  for (uint32_t y = 0; y < dst.height; ++y) {
    uint32_t y0 = y / 2, y1 = std::min(y0 + 1, src.height - 1);
    uint32_t wy1 = y % 2, wy0 = 2 - wy1;
    for (uint32_t x = 0; x < dst.width; ++x) {
      uint32_t x0 = x / 2, x1 = std::min(x0 + 1, src.width - 1);
      uint32_t wx1 = x % 2, wx0 = 2 - wx1;
      const uint8_t *p[4] = {&src.rgba[(size_t(y0) * src.width + x0) * 4],
                             &src.rgba[(size_t(y0) * src.width + x1) * 4],
                             &src.rgba[(size_t(y1) * src.width + x0) * 4],
                             &src.rgba[(size_t(y1) * src.width + x1) * 4]};
      const uint32_t w[4] = {wx0 * wy0, wx1 * wy0, wx0 * wy1, wx1 * wy1};
      uint8_t *out = &dst.rgba[(size_t(y) * dst.width + x) * 4];
      uint32_t alpha_sum = 0;
      for (int k = 0; k < 4; ++k)
        alpha_sum += w[k] * p[k][3];
      out[3] = uint8_t((alpha_sum + 2) / 4);
      for (int c = 0; c < 3; ++c) {
        uint32_t premultiplied = 0, raw = 0;
        for (int k = 0; k < 4; ++k) {
          premultiplied += w[k] * p[k][c] * p[k][3];
          raw += w[k] * p[k][c];
        }
        out[c] = uint8_t(alpha_sum ? (premultiplied + alpha_sum / 2) / alpha_sum : (raw + 2) / 4);
      }
    }
  }
  return dst;
}

// DDS writer and small, dependency-free BC1/DXT1 compressor.
// RGB565 endpoints are fitted per 4x4 block using principal-axis seeds and
// least-squares refinement, then selectors are chosen by RGB squared error.
// The BC1 encoder is intentionally simple/portable, not a production-grade
// perceptual compressor; keep rgba8 for fidelity-sensitive assets.

void write_u32le(std::array<unsigned char, 128> &bytes, size_t offset, uint32_t x) {
  for (int i = 0; i < 4; ++i)
    bytes[offset + i] = static_cast<unsigned char>(x >> (8 * i));
}

struct Color {
  float r{}, g{}, b{};
};

Color operator+(Color a, Color b) {
  return {a.r + b.r, a.g + b.g, a.b + b.b};
}

Color operator-(Color a, Color b) {
  return {a.r - b.r, a.g - b.g, a.b - b.b};
}

Color operator*(Color a, float s) {
  return {a.r * s, a.g * s, a.b * s};
}

float dot(Color a, Color b) {
  return a.r * b.r + a.g * b.g + a.b * b.b;
}

float squared(Color a) {
  return dot(a, a);
}

Color src_rgb(const unsigned char *p) {
  return {float(p[0]), float(p[1]), float(p[2])};
}

int clamp_round(float x, int max_value) {
  return std::clamp(int(std::lround(x)), 0, max_value);
}

uint16_t pack565(Color c) {
  return uint16_t((clamp_round(c.r * 31.f / 255.f, 31) << 11) |
                  (clamp_round(c.g * 63.f / 255.f, 63) << 5) | clamp_round(c.b * 31.f / 255.f, 31));
}

Color unpack565(uint16_t c) {
  int r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
  return {float((r << 3) | (r >> 2)), float((g << 2) | (g >> 4)), float((b << 3) | (b >> 2))};
}

struct BC1Candidate {
  uint16_t color0{}, color1{};
  uint32_t indices{};
  double error = std::numeric_limits<double>::infinity();
  // Selector array is returned for least-squares fitting.
  std::array<uint8_t, 16> selectors{};
};

BC1Candidate score_bc1(const std::array<std::array<unsigned char, 4>, 16> &pixels, bool cutout,
                       uint8_t alpha_threshold, uint16_t c0, uint16_t c1) {
  // In BC1, c0 > c1 selects 4 opaque colors; c0 <= c1 selects
  // 3 opaque colors + a transparent fourth color.
  if (cutout) {
    if (c0 > c1)
      std::swap(c0, c1);
  } else {
    if (c0 < c1)
      std::swap(c0, c1);
    if (c0 == c1) {
      if (c0 != 65535u)
        ++c0;
      else
        --c1;
    }
  }
  const Color p0 = unpack565(c0), p1 = unpack565(c1);
  auto lerp_int = [](float a, float b, int num, int den) -> float {
    return float((num * int(a) + (den - num) * int(b)) / den);
  };
  Color pal[4]{p0, p1, {}, {}};
  // Match ReTexCon's DXT1 decoder's integer interpolation, avoiding
  // endpoint-fitting scores that disagree with actual decompression.
  if (!cutout) {
    pal[2] = {lerp_int(p0.r, p1.r, 2, 3), lerp_int(p0.g, p1.g, 2, 3), lerp_int(p0.b, p1.b, 2, 3)};
    pal[3] = {lerp_int(p0.r, p1.r, 1, 3), lerp_int(p0.g, p1.g, 1, 3), lerp_int(p0.b, p1.b, 1, 3)};
  } else {
    pal[2] = {lerp_int(p0.r, p1.r, 1, 2), lerp_int(p0.g, p1.g, 1, 2), lerp_int(p0.b, p1.b, 1, 2)};
  }
  BC1Candidate out;
  out.color0 = c0;
  out.color1 = c1;
  out.error = 0;
  int end = cutout ? 3 : 4;
  for (int i = 0; i < 16; i++) {
    if (pixels[i][3] < alpha_threshold && cutout) {
      out.selectors[i] = 3;
      out.indices |= uint32_t(3) << (2 * i);
      continue;
    }
    Color src = src_rgb(pixels[i].data());
    int best = 0;
    float min_err = std::numeric_limits<float>::infinity();
    for (int j = 0; j < end; j++) {
      float e = squared(src - pal[j]);
      if (e < min_err) {
        min_err = e;
        best = j;
      }
    }
    out.selectors[i] = uint8_t(best);
    out.indices |= uint32_t(best) << (2 * i);
    out.error += double(min_err);
  }
  return out;
}

// Refit the two RGB endpoints given the current selectors. Transparent pixels
// contribute no RGB information. This reduces BC1 error on gradients/skyboxes.
std::pair<Color, Color> refit_endpoints(const std::array<std::array<unsigned char, 4>, 16> &pixels,
                                        const BC1Candidate &selected, bool cutout,
                                        uint8_t alpha_threshold, Color fallback0, Color fallback1) {
  double aa = 0, ab = 0, bb = 0;
  Color ra{}, rb{};
  for (int i = 0; i < 16; i++) {
    if (cutout && pixels[i][3] < alpha_threshold)
      continue;
    float a = 0, b = 0;
    switch (selected.selectors[i]) {
    case 0:
      a = 1;
      break;
    case 1:
      b = 1;
      break;
    case 2:
      a = cutout ? .5f : 2.f / 3.f;
      b = cutout ? .5f : 1.f / 3.f;
      break;
    case 3:
      a = 1.f / 3.f;
      b = 2.f / 3.f;
      break;
    }
    aa += a * a;
    ab += a * b;
    bb += b * b;
    auto c = src_rgb(pixels[i].data());
    ra = ra + c * a;
    rb = rb + c * b;
  }
  const double determinant = aa * bb - ab * ab;
  if (determinant < 1e-7)
    return {fallback0, fallback1};
  const float s0 = float(bb / determinant), s1 = float(-ab / determinant);
  const float s2 = float(aa / determinant);
  return {ra * s0 + rb * s1, ra * s1 + rb * s2};
}

void bc1_block(const std::array<std::array<unsigned char, 4>, 16> &pixels, uint8_t threshold,
               unsigned char output[8]) {
  bool cutout = false;
  Color mean{}, minv{255, 255, 255}, maxv{}, first{};
  int count = 0;
  for (auto const &p : pixels) {
    if (p[3] < threshold) {
      cutout = true;
      continue;
    }
    Color c = src_rgb(p.data());
    mean = mean + c;
    minv = {std::min(minv.r, c.r), std::min(minv.g, c.g), std::min(minv.b, c.b)};
    maxv = {std::max(maxv.r, c.r), std::max(maxv.g, c.g), std::max(maxv.b, c.b)};
    if (!count)
      first = c;
    count++;
  }
  if (count == 0) { // Entire block transparent.
    output[0] = output[1] = output[2] = output[3] = 0;
    output[4] = output[5] = output[6] = output[7] = 255;
    return;
  }
  mean = mean * (1.f / float(count));
  float covariance[3][3]{};
  for (auto const &p : pixels) {
    if (p[3] < threshold)
      continue;
    Color c = src_rgb(p.data()) - mean;
    float v[3]{c.r, c.g, c.b};
    for (int i = 0; i < 3; i++)
      for (int j = 0; j < 3; j++)
        covariance[i][j] += v[i] * v[j];
  }
  Color axis = maxv - minv;
  if (squared(axis) < .01f)
    axis = {1, 1, 1};
  for (int k = 0; k < 8; k++) {
    float v[3]{axis.r, axis.g, axis.b};
    Color next{};
    next.r = covariance[0][0] * v[0] + covariance[0][1] * v[1] + covariance[0][2] * v[2];
    next.g = covariance[1][0] * v[0] + covariance[1][1] * v[1] + covariance[1][2] * v[2];
    next.b = covariance[2][0] * v[0] + covariance[2][1] * v[1] + covariance[2][2] * v[2];
    float norm = std::sqrt(squared(next));
    if (norm < 1e-8f)
      break;
    axis = next * (1.f / norm);
  }
  float minproj = std::numeric_limits<float>::infinity();
  float maxproj = -std::numeric_limits<float>::infinity();
  Color extreme0 = first, extreme1 = first;
  for (auto const &p : pixels) {
    if (p[3] < threshold)
      continue;
    Color c = src_rgb(p.data());
    float proj = dot(c - mean, axis);
    if (proj > maxproj) {
      maxproj = proj;
      extreme0 = c;
    }
    if (proj < minproj) {
      minproj = proj;
      extreme1 = c;
    }
  }
  BC1Candidate best;
  // The min/max RGB and PCA-axis extrema give complementary seeds.
  for (auto seeds : {std::pair<Color, Color>{extreme0, extreme1}, {maxv, minv}}) {
    Color a = seeds.first, b = seeds.second;
    for (int iteration = 0; iteration < 5; iteration++) {
      BC1Candidate current = score_bc1(pixels, cutout, threshold, pack565(a), pack565(b));
      if (current.error < best.error)
        best = current;
      auto refined = refit_endpoints(pixels, current, cutout, threshold, a, b);
      if (pack565(refined.first) == current.color0 && pack565(refined.second) == current.color1)
        break;
      // Keep the refit aligned with endpoint order for the next iteration.
      a = refined.first;
      b = refined.second;
    }
  }
  // One local 565-space endpoint optimization pass over red/green/blue steps.
  // This improves quantized gradients without adding an external codec library.
  for (int round = 0; round < 2; round++) {
    bool improved = false;
    for (int endpoint = 0; endpoint < 2; endpoint++)
      for (uint16_t step : {uint16_t(1), uint16_t(32), uint16_t(2048)}) {
        for (int delta : {-1, 1}) {
          uint16_t old = endpoint ? best.color1 : best.color0;
          int shift = (step == 1 ? 0 : (step == 32 ? 5 : 11));
          int bits = (step == 32 ? 6 : 5), mask = (1 << bits) - 1;
          int value = (old >> shift) & mask;
          if (value + delta < 0 || value + delta > mask)
            continue;
          uint16_t changed = uint16_t(int(old) + delta * int(step));
          BC1Candidate trial =
              score_bc1(pixels, cutout, threshold, endpoint ? best.color0 : changed,
                        endpoint ? changed : best.color1);
          if (trial.error + .001 < best.error) {
            best = trial;
            improved = true;
          }
        }
      }
    if (!improved)
      break;
  }
  output[0] = uint8_t(best.color0);
  output[1] = uint8_t(best.color0 >> 8);
  output[2] = uint8_t(best.color1);
  output[3] = uint8_t(best.color1 >> 8);
  for (int i = 0; i < 4; i++)
    output[4 + i] = uint8_t(best.indices >> (i * 8));
}

// BC3/DXT5 alpha block: two 8-bit endpoints and 3-bit selectors. Both modes are
// tried (8 interpolated values, or 6 plus exact 0 and 255) and the lower
// squared error wins.
void bc3_alpha_block(const std::array<std::array<unsigned char, 4>, 16> &pixels,
                     unsigned char output[8]) {
  int lo = 255, hi = 0, inner_lo = 255, inner_hi = 0;
  for (auto const &p : pixels) {
    lo = std::min<int>(lo, p[3]);
    hi = std::max<int>(hi, p[3]);
    if (p[3] != 0 && p[3] != 255) {
      inner_lo = std::min<int>(inner_lo, p[3]);
      inner_hi = std::max<int>(inner_hi, p[3]);
    }
  }
  auto encode = [&](int a0, int a1, uint64_t *bits) -> long {
    int palette[8]{a0, a1};
    if (a0 > a1)
      for (int i = 0; i < 6; i++)
        palette[2 + i] = ((6 - i) * a0 + (i + 1) * a1) / 7;
    else {
      for (int i = 0; i < 4; i++)
        palette[2 + i] = ((4 - i) * a0 + (i + 1) * a1) / 5;
      palette[6] = 0;
      palette[7] = 255;
    }
    long error = 0;
    *bits = 0;
    for (int i = 0; i < 16; i++) {
      int best = 0, best_error = INT32_MAX;
      for (int j = 0; j < 8; j++) {
        int e = (palette[j] - pixels[i][3]) * (palette[j] - pixels[i][3]);
        if (e < best_error) {
          best_error = e;
          best = j;
        }
      }
      error += best_error;
      *bits |= uint64_t(best) << (3 * i);
    }
    return error;
  };
  int a0 = hi, a1 = lo;
  if (a0 == a1) {
    if (a0 < 255)
      ++a0;
    else
      --a1;
  }
  uint64_t bits = 0;
  long error = encode(a0, a1, &bits);
  if (inner_lo <= inner_hi) {
    int b0 = inner_lo, b1 = inner_hi;
    if (b0 == b1) {
      if (b1 < 255)
        ++b1;
      else
        --b0;
    }
    uint64_t six = 0;
    if (encode(b0, b1, &six) < error) {
      a0 = b0;
      a1 = b1;
      bits = six;
    }
  }
  output[0] = uint8_t(a0);
  output[1] = uint8_t(a1);
  for (int i = 0; i < 6; i++)
    output[2 + i] = uint8_t(bits >> (8 * i));
}

enum class Format { RGBA8, DXT1, DXT5 };
enum class Flip { None, Vertical, BlockRows };
enum class MipFilter { Alpha, Channels };

// Returns the maximum legal mip count for a DDS whose last level is 1x1.
// The caller can request any positive count up to this limit.
uint32_t maximum_mips(uint32_t width, uint32_t height) {
  uint32_t levels = 1;
  while (width > 1 || height > 1) {
    width = std::max(1u, width / 2);
    height = std::max(1u, height / 2);
    ++levels;
  }
  return levels;
}

// Area-weighted downscale from W x H to max(1,W/2) x max(1,H/2).
// All source pixels contribute, including right/bottom edges of odd sizes.
// RGB is averaged with premultiplied-alpha weights to avoid transparent halos
// (MipFilter::Channels: plain area weights, RGB under zero alpha kept);
// stored output remains straight/unassociated RGBA8.
Image next_mip(const Image &src, MipFilter filter) {
  Image dst;
  dst.width = std::max(1u, src.width / 2);
  dst.height = std::max(1u, src.height / 2);
  dst.rgba.resize(size_t(dst.width) * dst.height * 4);
  for (uint32_t y = 0; y < dst.height; ++y) {
    const uint64_t y0 = uint64_t(y) * src.height;
    const uint64_t y1 = uint64_t(y + 1) * src.height;
    const uint32_t first_y = uint32_t(y0 / dst.height);
    const uint32_t last_y = uint32_t((y1 - 1) / dst.height);
    for (uint32_t x = 0; x < dst.width; ++x) {
      const uint64_t x0 = uint64_t(x) * src.width;
      const uint64_t x1 = uint64_t(x + 1) * src.width;
      const uint32_t first_x = uint32_t(x0 / dst.width);
      const uint32_t last_x = uint32_t((x1 - 1) / dst.width);
      double rgb[3]{}, alpha = 0, area = 0;
      for (uint32_t sy = first_y; sy <= last_y; ++sy) {
        const uint64_t overlap_y =
            std::min(y1, (uint64_t(sy) + 1) * dst.height) - std::max(y0, uint64_t(sy) * dst.height);
        for (uint32_t sx = first_x; sx <= last_x; ++sx) {
          const uint64_t overlap_x =
              std::min(x1, (uint64_t(sx) + 1) * dst.width) - std::max(x0, uint64_t(sx) * dst.width);
          const double w = double(overlap_x) * double(overlap_y);
          const unsigned char *p = &src.rgba[(size_t(sy) * src.width + sx) * 4];
          const double wa = w * p[3];
          area += w;
          alpha += wa;
          const double wc = filter == MipFilter::Channels ? w : wa;
          for (int c = 0; c < 3; c++)
            rgb[c] += wc * p[c];
        }
      }
      unsigned char *out = &dst.rgba[(size_t(y) * dst.width + x) * 4];
      const double rgb_weight = filter == MipFilter::Channels ? area : alpha;
      for (int c = 0; c < 3; c++)
        out[c] =
            rgb_weight > 0 ? uint8_t(std::clamp(std::lround(rgb[c] / rgb_weight), 0l, 255l)) : 0;
      out[3] = uint8_t(std::clamp(std::lround(alpha / area), 0l, 255l));
    }
  }
  return dst;
}

void write_mip(std::ofstream &stream, const Image &img, Format format, Flip flip,
               uint8_t alpha_threshold) {
  const uint64_t block_cols = (uint64_t(img.width) + 3) / 4;
  const uint64_t block_rows = (uint64_t(img.height) + 3) / 4;
  auto get_pixel = [&](uint32_t x, uint32_t y) -> std::array<unsigned char, 4> {
    // Both flips apply separately at every mip level, not only at level 0.
    const uint32_t src_y =
        flip == Flip::Vertical
            ? img.height - 1 - y
            : (flip == Flip::BlockRows ? std::min(img.height - 1, (y / 4) * 4 + 3 - (y % 4)) : y);
    size_t i = (size_t(src_y) * img.width + x) * 4;
    return {img.rgba[i], img.rgba[i + 1], img.rgba[i + 2], img.rgba[i + 3]};
  };
  if (format == Format::RGBA8) {
    if (flip == Flip::None) {
      stream.write(reinterpret_cast<const char *>(img.rgba.data()),
                   std::streamsize(img.rgba.size()));
    } else {
      std::vector<unsigned char> row(size_t(img.width) * 4);
      for (uint32_t y = 0; y < img.height; y++) {
        for (uint32_t x = 0; x < img.width; x++) {
          auto pixel = get_pixel(x, y);
          std::copy(pixel.begin(), pixel.end(), row.begin() + size_t(x) * 4);
        }
        stream.write(reinterpret_cast<const char *>(row.data()), std::streamsize(row.size()));
      }
    }
  } else {
    std::array<std::array<unsigned char, 4>, 16> block{};
    unsigned char encoded[16]{};
    for (uint64_t by = 0; by < block_rows; by++)
      for (uint64_t bx = 0; bx < block_cols; bx++) {
        for (uint32_t y = 0; y < 4; y++)
          for (uint32_t x = 0; x < 4; x++) {
            uint32_t sx = uint32_t(std::min<uint64_t>(bx * 4 + x, img.width - 1));
            uint32_t sy = uint32_t(std::min<uint64_t>(by * 4 + y, img.height - 1));
            block[y * 4 + x] = get_pixel(sx, sy);
          }
        if (format == Format::DXT5) {
          // Alpha block, then a four-colour BC1 block (threshold 0: no cutout).
          bc3_alpha_block(block, encoded);
          bc1_block(block, 0, encoded + 8);
          stream.write(reinterpret_cast<const char *>(encoded), 16);
        } else {
          bc1_block(block, alpha_threshold, encoded);
          stream.write(reinterpret_cast<const char *>(encoded), 8);
        }
      }
  }
  if (!stream)
    throw std::runtime_error("failed to write mip: " + std::to_string(img.width) + "x" +
                             std::to_string(img.height));
}

void write_dds(const fs::path &output, const Image &img, Format format, Flip flip,
               uint8_t alpha_threshold, uint32_t mip_count, bool legacy_pad_mip, MipFilter filter) {
  if (mip_count < 1 || mip_count > maximum_mips(img.width, img.height))
    throw std::runtime_error("invalid mip count");
  const bool compressed = format != Format::RGBA8;
  const uint64_t block_cols = (uint64_t(img.width) + 3) / 4;
  const uint64_t block_rows = (uint64_t(img.height) + 3) / 4;
  const uint64_t linear_size = block_cols * block_rows * (format == Format::DXT5 ? 16 : 8);
  if (compressed && linear_size > UINT32_MAX)
    throw std::runtime_error("compressed image too large for legacy DDS header");
  std::ofstream stream(output, std::ios::binary | std::ios::trunc);
  if (!stream)
    throw std::runtime_error("cannot create DDS: " + output.string());
  std::array<unsigned char, 128> header{};
  header[0] = 'D';
  header[1] = 'D';
  header[2] = 'S';
  header[3] = ' ';
  write_u32le(header, 4, 124);
  const bool has_mips = mip_count > 1;
  const uint32_t base_flags = compressed ? 0x00081007u : 0x0000100Fu;
  write_u32le(header, 8, base_flags | (has_mips ? 0x00020000u : 0u)); // DDSD_MIPMAPCOUNT
  write_u32le(header, 12, img.height);
  write_u32le(header, 16, img.width);
  write_u32le(header, 20, compressed ? uint32_t(linear_size) : img.width * 4u);
  write_u32le(header, 28, mip_count);
  write_u32le(header, 76, 32);
  if (compressed) {
    write_u32le(header, 80, 0x4u);                                               // DDPF_FOURCC
    write_u32le(header, 84, format == Format::DXT5 ? 0x35545844u : 0x31545844u); // 'DXT5' / 'DXT1'
  } else {
    write_u32le(header, 80, 0x41u); // DDPF_RGB | DDPF_ALPHAPIXELS
    write_u32le(header, 88, 32);
    write_u32le(header, 92, 0x000000FFu);
    write_u32le(header, 96, 0x0000FF00u);
    write_u32le(header, 100, 0x00FF0000u);
    write_u32le(header, 104, 0xFF000000u);
  }
  write_u32le(header, 108,
              0x1000u | (has_mips ? 0x00400008u : 0u)); // DDSCAPS_TEXTURE|MIPMAP|COMPLEX
  stream.write(reinterpret_cast<const char *>(header.data()), std::streamsize(header.size()));
  Image downsampled;
  const Image *current = &img;
  for (uint32_t level = 0; level < mip_count; ++level) {
    write_mip(stream, *current, format, flip, alpha_threshold);
    if (level + 1 < mip_count) {
      downsampled = next_mip(*current, filter);
      current = &downsampled;
    }
  }
  if (legacy_pad_mip) {
    // Compatibility guard for a legacy game loader that incorrectly reads one
    // mip at index mip_count. The header must STILL advertise only mip_count;
    // this extra valid image is trailing payload, invisible to normal readers.
    // When the last declared mip is 1x1, next_mip() repeats that 1x1 image.
    // This is not a mere size pad: valid pixel/block bytes prevent garbage
    // uploads if the buggy loader actually uses the extra level.
    Image guard_mip = next_mip(*current, filter);
    write_mip(stream, guard_mip, format, flip, alpha_threshold);
  }
  if (!stream)
    throw std::runtime_error("failed to write DDS: " + output.string());
  stream.close();
  if (!stream)
    throw std::runtime_error("failed to close DDS: " + output.string());
}

int main(int argc, char **argv) {
  try {
    fs::path input, output;
    bool force = false;
    bool legacy_pad_mip = true; // default safe for the unmodded game's off-by-one loader
    Format format = Format::RGBA8;
    Flip flip = Flip::None;
    uint8_t alpha_threshold = 128;
    uint32_t mip_count = 1; // --mips N includes original level 0
    bool all_mips = false;
    bool linear_upsample = false;
    MipFilter mip_filter = MipFilter::Alpha;
    for (int i = 1; i < argc; i++) {
      std::string arg = argv[i];
      if (arg == "--force")
        force = true;
      else if (arg == "--legacy-pad-mip")
        legacy_pad_mip = true;
      else if (arg == "--linear-upsample-2x")
        linear_upsample = true;
      else if (arg == "--no-legacy-pad-mip")
        legacy_pad_mip = false;
      else if (arg == "--flip-y") {
        if (flip != Flip::None)
          throw std::runtime_error("choose either --flip-y or --flip-block-rows");
        flip = Flip::Vertical;
      } else if (arg == "--flip-block-rows") {
        if (flip != Flip::None)
          throw std::runtime_error("choose either --flip-y or --flip-block-rows");
        flip = Flip::BlockRows;
      } else if (arg == "--dxt1")
        format = Format::DXT1;
      else if (arg == "--format") {
        if (i + 1 >= argc)
          throw std::runtime_error("--format requires rgba8, dxt1 or dxt5");
        std::string f = argv[++i];
        if (f == "rgba8" || f == "rgba")
          format = Format::RGBA8;
        else if (f == "dxt1" || f == "bc1")
          format = Format::DXT1;
        else if (f == "dxt5" || f == "bc3")
          format = Format::DXT5;
        else
          throw std::runtime_error("unknown format: " + f);
      } else if (arg == "--mip-filter") {
        if (i + 1 >= argc)
          throw std::runtime_error("--mip-filter requires alpha or channels");
        std::string f = argv[++i];
        if (f == "alpha")
          mip_filter = MipFilter::Alpha;
        else if (f == "channels")
          mip_filter = MipFilter::Channels;
        else
          throw std::runtime_error("unknown mip filter: " + f);
      } else if (arg == "--mips") {
        if (i + 1 >= argc)
          throw std::runtime_error("--mips requires a positive total level count or all");
        std::string s = argv[++i];
        if (s == "all") {
          all_mips = true;
          continue;
        }
        size_t used = 0;
        unsigned long long n = std::stoull(s, &used);
        if (used != s.size() || n < 1 || n > UINT32_MAX)
          throw std::runtime_error("--mips must be a positive integer");
        mip_count = uint32_t(n);
      } else if (arg == "--alpha-threshold") {
        if (i + 1 >= argc)
          throw std::runtime_error("--alpha-threshold requires 0..255");
        std::string s = argv[++i];
        size_t used = 0;
        int n = std::stoi(s, &used);
        if (used != s.size() || n < 0 || n > 255)
          throw std::runtime_error("alpha threshold must be 0..255");
        alpha_threshold = uint8_t(n);
      } else if (arg == "--help" || arg == "-h") {
        std::cout
            << "Usage: png2dds INPUT.png [OUTPUT.dds] [options]\n"
            << "  --format rgba8|dxt1|dxt5  DDS encoding (default rgba8)\n"
            << "  --dxt1              Shorthand for --format dxt1\n"
            << "  --mips N|all        Advertise exactly N mip levels, including base (default 1)\n"
            << "  --mip-filter alpha|channels  Alpha-weighted RGB (default) or every\n"
            << "                      channel averaged alone (keeps RGB under zero alpha)\n"
            << "  --legacy-pad-mip    Append one unadvertised, valid mip (default ON)\n"
            << "  --linear-upsample-2x  Pre-interpolate pixels to mitigate GL_NEAREST\n"
            << "                         rendering (4x pixel data, changes dimensions)\n"
            << "  --no-legacy-pad-mip Omit compatibility guard for standard DDS output\n"
            << "  --flip-y            Flip image vertically (entire image)\n"
            << "  --flip-block-rows   Flip rows separately within each 4x4 block\n"
            << "  --alpha-threshold N BC1 cutout alpha threshold 0..255 (default 128)\n"
            << "  --force             Replace an existing output DDS\n"
            << "The default guard protects a legacy game loader that reads one extra mip.\n"
            << "DXT1 and DXT5 encoding is lossy.\n";
        return 0;
      } else if (arg.empty() || arg[0] == '-')
        throw std::runtime_error("unknown option: " + arg);
      else if (input.empty())
        input = fs::path(arg);
      else if (output.empty())
        output = fs::path(arg);
      else
        throw std::runtime_error("too many filenames");
    }
    if (input.empty())
      throw std::runtime_error(
          "Usage: png2dds INPUT.png [OUTPUT.dds] --format rgba8|dxt1|dxt5 [--flip-y]");
    if (output.empty()) {
      output = input;
      output.replace_extension(format == Format::DXT1   ? ".dxt1.dds"
                               : format == Format::DXT5 ? ".dxt5.dds"
                                                        : ".rgba.dds");
    }
    if (fs::absolute(input).lexically_normal() == fs::absolute(output).lexically_normal())
      throw std::runtime_error("input and output paths must differ");
    if (fs::exists(output) && !force)
      throw std::runtime_error("output exists; supply --force: " + output.string());
    Image image = read_png(input);
    if (linear_upsample)
      image = linear_upsample_2x(image);
    const uint32_t max_levels = maximum_mips(image.width, image.height);
    if (all_mips)
      mip_count = max_levels;
    if (mip_count > max_levels)
      throw std::runtime_error("--mips exceeds maximum " + std::to_string(max_levels) + " for " +
                               std::to_string(image.width) + "x" + std::to_string(image.height));
    fs::path temporary = output;
    temporary += ".tmp";
    if (fs::exists(temporary))
      throw std::runtime_error("temp path already exists: " + temporary.string());
    try {
      write_dds(temporary, image, format, flip, alpha_threshold, mip_count, legacy_pad_mip,
                mip_filter);
      fs::rename(temporary, output);
    } catch (...) {
      std::error_code ec;
      fs::remove(temporary, ec);
      throw;
    }
    std::cout << output.string() << ": " << image.width << "x" << image.height
              << (format == Format::DXT1   ? " DXT1/BC1 (lossy)"
                  : format == Format::DXT5 ? " DXT5/BC3 (lossy)"
                                           : " RGBA8 (uncompressed)")
              << (linear_upsample ? " [linear 2x pixel interpolation]" : "")
              << " [mips: " << mip_count << "]"
              << (legacy_pad_mip ? " [legacy guard: +1 unadvertised mip]" : " [no legacy guard]")
              << (flip == Flip::Vertical    ? " [flipped Y]"
                  : flip == Flip::BlockRows ? " [4x4 block-row flip]"
                                            : "")
              << "\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << "png2dds: " << e.what() << "\n";
    return 1;
  }
}

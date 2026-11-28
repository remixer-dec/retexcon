#include "dds.hpp"
#include "etc.hpp"
#include "astc.hpp"
#include "astc_native.hpp"
#include "astc_ise.hpp"
#include "cpu.hpp"
#include "png.hpp"
#include <array>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <random>
#include <thread>
#include <vector>
#include <zlib.h>
using namespace rtc;
#define CHECK(x)                                                         \
  do {                                                                   \
    if (!(x)) {                                                          \
      std::cerr << "check failed at " << __LINE__ << ": " << #x << "\n"; \
      return 1;                                                          \
    }                                                                    \
  } while (0)

static void append_be32(std::vector<Byte> &out, uint32_t value) {
  out.push_back(Byte(value >> 24));
  out.push_back(Byte(value >> 16));
  out.push_back(Byte(value >> 8));
  out.push_back(Byte(value));
}

static void png_chunk(std::vector<Byte> &out, const char type[5], const std::vector<Byte> &data) {
  append_be32(out, uint32_t(data.size()));
  const size_t start = out.size();
  out.insert(out.end(), type, type + 4);
  out.insert(out.end(), data.begin(), data.end());
  uLong crc = crc32(0L, Z_NULL, 0);
  crc = crc32(crc, out.data() + start, uInt(4 + data.size()));
  append_be32(out, uint32_t(crc));
}

static std::vector<Byte> make_png() {
  std::vector<Byte> png{137, 80, 78, 71, 13, 10, 26, 10}, ihdr;
  append_be32(ihdr, 2);
  append_be32(ihdr, 1);
  ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
  png_chunk(png, "IHDR", ihdr);
  const std::vector<Byte> raw{0, 255, 0, 0, 255, 0, 255, 0, 64};
  std::vector<Byte> compressed(compressBound(uLong(raw.size())));
  uLongf size = compressed.size();
  if (compress2(compressed.data(), &size, raw.data(), uLong(raw.size()), Z_BEST_SPEED) != Z_OK)
    std::abort();
  compressed.resize(size);
  png_chunk(png, "IDAT", compressed);
  png_chunk(png, "IEND", {});
  return png;
}

int main() {
  {
    // NVIDIA-style single-level DXT5: mip-count flag set, count zero, NVT3 marker.
    std::vector<Byte> dds(128 + 16, 0);
    std::memcpy(dds.data(), "DDS ", 4);
    auto word = [&](size_t offset, uint32_t value) {
      for (int i = 0; i < 4; i++)
        dds[offset + i] = Byte(value >> (8 * i));
    };
    word(4, 124);
    word(8, 0xa1007);
    word(12, 4);
    word(16, 4);
    word(20, 16);
    word(68, 0x3354564e);
    word(76, 32);
    word(80, 4);
    word(84, 0x35545844);
    word(108, 0x1000);
    dds[128] = 255;
    dds[137] = 0xf8; // opaque red BC3 block
    DDS image(dds.data(), dds.size());
    CHECK(image.codec == SourceCodec::BC3 && image.levels.size() == 1);
    Pixel pixels[16];
    decode_source_block(image, image.levels[0], 0, 0, pixels, decode_bc_color_scalar, nullptr,
                        false);
    for (const auto &pixel : pixels)
      CHECK(pixel.r == 255 && pixel.g == 0 && pixel.b == 0 && pixel.a == 255);
    word(28, 2);
    {
      DDS cut(dds.data(), dds.size());
      CHECK(cut.levels.size() == 1);
    } // a declared mip cut off: the whole levels stay
    word(28, 0);
    dds.pop_back();
    bool rejected = false;
    try {
      DDS truncated(dds.data(), dds.size());
    } catch (const Error &) {
      rejected = true;
    }
    CHECK(rejected); // zero-count compatibility never permits a short base level
  }
  {
    const auto png = make_png();
    CHECK(is_png(png.data(), png.size()));
    DDS image(png.data(), png.size());
    CHECK(image.codec == SourceCodec::RGBA32);
    CHECK(image.levels.size() == 1 && image.levels[0].w == 2 && image.levels[0].h == 1);
    const Byte *pixels = image.source_data();
    CHECK(pixels[0] == 255 && pixels[1] == 0 && pixels[2] == 0 && pixels[3] == 255);
    CHECK(pixels[4] == 0 && pixels[5] == 255 && pixels[6] == 0 && pixels[7] == 64);
    auto corrupt = png;
    corrupt.back() ^= 1;
    bool rejected = false;
    try {
      decode_png(corrupt.data(), corrupt.size());
    } catch (const Error &) {
      rejected = true;
    }
    CHECK(rejected);
  }
  {
    // BC1: red, green in four-color mode, transparent selector in three-color mode.
    Byte b[8] = {0x00, 0xf8, 0xe0, 0x07, 0xe4, 0xe4, 0xe4, 0xe4};
    Pixel p[16];
    decode_bc_color_scalar(b, p, false);
    CHECK(p[0].r == 255 && p[0].g == 0 && p[0].a == 255);
    CHECK(p[1].g == 255 && p[1].r == 0);
    b[0] = 0xe0;
    b[1] = 0x07;
    b[2] = 0x00;
    b[3] = 0xf8;
    b[4] = 0xff;
    decode_bc_color_scalar(b, p, false);
    for (int i = 0; i < 4; i++)
      CHECK(p[i].a == 0);
    decode_bc_color_scalar(b, p, true);
    for (int i = 0; i < 4; i++)
      CHECK(p[i].a == 255);
  }
  {
    Pixel p[16];
    Byte b[8] = {0x88, 0x88, 0x88, 0, 0, 0, 0, 0};
    decode_etc(b, false, p);
    CHECK(p[0].r == 138 && p[0].a == 255);
    b[0] = b[1] = b[2] = 0x80;
    b[3] = 2;
    decode_etc(b, false, p);
    CHECK(p[0].r == 134);
    b[3] = 0;
    b[4] = 0x80;
    b[5] = 1;
    decode_etc(b, true, p);
    CHECK(p[0].a == 0 && p[15].a == 0 && p[1].a == 255);
  }
  std::mt19937 rng(12345);
  {
    // Cover both bit directions, every byte crossing and the final block
    // byte. The independent bit reader also checks zero-width ISE fields.
    for (int trial = 0; trial < 64; trial++) {
      Byte block[16];
      for (auto &b : block)
        b = Byte(rng());
      for (bool reversed : {false, true})
        for (int count = 0; count <= 8; count++)
          for (int position = 0; position + count <= 128; position++) {
            unsigned expected = 0;
            for (int bit = 0; bit < count; bit++) {
              const int spot = reversed ? 127 - position - bit : position + bit;
              expected |= unsigned((block[spot / 8] >> (spot % 8)) & 1u) << bit;
            }
            CHECK(ise::detail::read_stream(block, position, count, reversed) == expected);
          }
    }
  }
  {
    // Compare both dispatch paths against an exhaustive RGB-only selector
    // search. Duplicate palettes exercise ties; alpha straddles the cutoff,
    // and transparent texels must not contribute to the returned error.
    const auto scalar = choose_cpu("scalar"), automatic = choose_cpu("auto");
    for (int trial = 0; trial < 1000; trial++) {
      Pixel source[8];
      EtcPalette palette;
      for (auto &p : source)
        p = {Byte(rng() % 256), Byte(rng() % 256), Byte(rng() % 256), Byte(rng() % 256)};
      for (auto &row : palette)
        for (auto &p : row)
          p = {Byte(rng() % 256), Byte(rng() % 256), Byte(rng() % 256), 255};
      if (trial % 4 == 0)
        for (auto &row : palette)
          row.fill(row[0]);
      if (trial % 4 == 1)
        for (auto &p : source)
          p.a = Byte(trial % 256);
      if (trial % 4 == 2)
        for (int i = 0; i < 8; i++)
          source[i].a = Byte(i % 2 ? 127 : 128);
      if (trial % 4 == 3) {
        for (auto &p : source)
          p = {255, 255, 255, 255};
        for (auto &row : palette)
          row.fill({0, 0, 0, 255});
      }
      for (bool punchthrough : {false, true}) {
        uint32_t expected = UINT32_MAX;
        Byte expected_table = 0, expected_selectors[8]{};
        for (int table = 0; table < 8; table++) {
          uint32_t error = 0;
          Byte selected[8]{};
          for (int i = 0; i < 8; i++) {
            if (punchthrough && source[i].a < 128) {
              selected[i] = 2;
              continue;
            }
            uint32_t nearest = UINT32_MAX;
            for (int entry = 0; entry < 4; entry++) {
              if (punchthrough && entry == 2)
                continue;
              const Pixel &p = palette[table][entry];
              const int r = int(source[i].r) - p.r, g = int(source[i].g) - p.g,
                        b = int(source[i].b) - p.b;
              const uint32_t candidate = uint32_t(r * r + g * g + b * b);
              if (candidate < nearest) {
                nearest = candidate;
                selected[i] = Byte(entry);
              }
            }
            error += nearest;
          }
          if (error < expected) {
            expected = error;
            expected_table = Byte(table);
            std::copy_n(selected, 8, expected_selectors);
          }
        }
        for (const auto &cpu : {scalar, automatic}) {
          Byte table = 255, selected[8]{};
          CHECK(cpu.select_etc(source, palette, punchthrough, table, selected) == expected);
          CHECK(table == expected_table && std::memcmp(selected, expected_selectors, 8) == 0);
        }
      }
    }
  }
  {
    // Khronos C.10 example: base 103, table 13, multiplier 2. Selectors
    // 0..7 twice, in column order; this catches packing/transposition errors.
    const Byte block[16] = {103,  0x2d, 0x05, 0x39, 0x77, 0x05, 0x39, 0x77,
                            0xff, 0xff, 0xff, 0,    0,    0,    0,    0};
    const int expected[8] = {101, 99, 97, 83, 103, 105, 107, 121};
    Pixel decoded[16];
    decode_etc2rgba(block, decoded);
    for (int x = 0; x < 4; x++)
      for (int y = 0; y < 4; y++) {
        CHECK(decoded[y * 4 + x].a == expected[(x * 4 + y) % 8]);
        CHECK(decoded[y * 4 + x].r == 255);
      }
    // Hidden font RGB must survive fully transparent and antialiased blocks.
    for (int alpha : {0, 1, 128, 255}) {
      Pixel source[16];
      for (auto &p : source)
        p = {255, 255, 255, Byte(alpha)};
      Byte encoded[16];
      encode_etc2rgba(source, Quality::Fast, encoded);
      CHECK((encoded[1] >> 4) > 0); // ES forbids encoding a zero multiplier
      decode_etc2rgba(encoded, decoded);
      for (const auto &p : decoded)
        CHECK(p.r == 255 && p.g == 255 && p.b == 255 && p.a == alpha);
    }
    // Alpha is also a normal-vector component: retain a smooth, spatially
    // asymmetric ramp rather than thresholding it to zero/one.
    for (Quality quality : {Quality::Fast, Quality::Balanced, Quality::Best}) {
      Pixel source[16];
      for (int i = 0; i < 16; i++)
        source[i] = {255, 128, 255, Byte(i * 17)};
      Byte encoded[16];
      encode_etc2rgba(source, quality, encoded);
      decode_etc2rgba(encoded, decoded);
      int error = 0, smooth = 0;
      for (int i = 0; i < 16; i++) {
        error += std::abs(int(decoded[i].a) - source[i].a);
        smooth += decoded[i].a > 0 && decoded[i].a < 255;
      }
      CHECK(error <= 16 * 10 && smooth >= 12);
    }
  }
  {
    auto auto_cpu = choose_cpu("auto");
    auto scalar = choose_cpu("scalar");
    for (int j = 0; j < 1000; j++) {
      Byte b[8];
      for (auto &v : b)
        v = Byte(rng() % 256);
      Pixel expected[16], got[16];
      for (bool four : {false, true}) {
        scalar.decode_color(b, expected, four);
        auto_cpu.decode_color(b, got, four);
        CHECK(std::memcmp(expected, got, sizeof(expected)) == 0);
      }
    }
  }
  for (int iter = 0; iter < 100; iter++) {
    Pixel src[16];
    for (int i = 0; i < 16; i++)
      src[i] = {Byte(rng() % 256), Byte(rng() % 256), Byte(rng() % 256), Byte(rng() % 256)};
    for (Quality q : {Quality::Fast, Quality::Balanced, Quality::Best}) {
      Byte out[8];
      Pixel decoded[16];
      encode_etc2a1(src, q, out);
      decode_etc(out, true, decoded);
      for (int i = 0; i < 16; i++)
        CHECK(decoded[i].a == (src[i].a < 128 ? 0 : 255));
      encode_etc1(src, q, out);
      decode_etc(out, false, decoded);
      for (int i = 0; i < 16; i++)
        CHECK(decoded[i].a == 255);
    }
  }
  {
    // First use of each larger partition table can race across workers.
    // Noisy blocks enter partition ranking with subregions larger than 16
    // texels; bounds sanitizers also cover the reciprocal table here.
    for (int footprint : {6, 8, 10}) {
      Pixel input[100];
      for (auto &p : input)
        p = {Byte(rng() % 256), Byte(rng() % 256), Byte(rng() % 256), Byte(rng() % 256)};
      std::array<std::array<Byte, 16>, 4> output{};
      std::array<std::thread, 4> workers;
      for (size_t i = 0; i < workers.size(); i++)
        workers[i] = std::thread([&, i] {
          native_astc_encode_block(input, footprint, Quality::Balanced, output[i].data());
        });
      for (auto &worker : workers)
        worker.join();
      Byte expected[16];
      native_astc_encode_block(input, footprint, Quality::Balanced, expected);
      for (const auto &result : output)
        CHECK(std::memcmp(result.data(), expected, 16) == 0);
    }
  }
  {
    Pixel input[16];
    for (auto &p : input)
      p = {10, 50, 100, 200};
    AstcShared shared(Quality::Fast, 4);
    AstcWorker astc(shared);
    Byte encoded[16];
    Pixel decoded[16];
    astc_encode_tile(astc, input, 4, 4, 4, encoded, sizeof(encoded));
    astc_decode_block(&astc, encoded, 4,
                      decoded); // Arm backend decode needs input context; see below.
#ifndef RETEXCON_ARM_ASTC
    for (const auto &p : decoded)
      CHECK(p.r == 10 && p.g == 50 && p.b == 100 && p.a == 200);
#endif
  }
  {
    // Native fitted ASTC blocks are no longer void-extent/flat blocks. Exercise
    // all footprints and exact source-alpha endpoint preservation on gradients.
    // Any registered block mode may win (0x042/0x053/0x052/0x441); the encoder
    // keeps the smallest-error candidate.
    for (int footprint : {4, 6, 8, 10})
      for (Quality quality : {Quality::Fast, Quality::Balanced, Quality::Best}) {
        Pixel input[100]{}, decoded[100]{};
        for (int y = 0; y < footprint; y++)
          for (int x = 0; x < footprint; x++) {
            input[y * footprint + x] = {
                Byte(x * 255 / (footprint - 1)), Byte(y * 255 / (footprint - 1)),
                Byte((x + y) * 127 / (footprint - 1)), Byte(40 + y * 180 / (footprint - 1))};
          }
        Byte out[16]{};
        native_astc_encode_block(input, footprint, quality, out);
        const unsigned mode = out[0] | ((out[1] & 7) << 8);
        CHECK(mode == 0x042 || mode == 0x053 || mode == 0x052 || mode == 0x441 || mode == 0x79d ||
              mode == 0x72d);
        CHECK(native_astc_decode_block(out, footprint, decoded));
        CHECK(decoded[0].r != decoded[footprint - 1].r ||
              decoded[0].g != decoded[(footprint - 1) * footprint].g);
        CHECK(decoded[0].a != decoded[(footprint - 1) * footprint].a);
        double squared = 0;
        for (int texel = 0; texel < footprint * footprint; texel++) {
          const Byte *source = reinterpret_cast<const Byte *>(input + texel);
          const Byte *result = reinterpret_cast<const Byte *>(decoded + texel);
          for (int channel = 0; channel < 4; channel++) {
            const int difference = int(source[channel]) - result[channel];
            squared += double(difference * difference);
          }
        }
        const double per_value = squared / (footprint * footprint * 4);
        if (quality == Quality::Fast)
          CHECK(per_value < 3200.0);
        else
          CHECK(per_value < 1600.0); // 2P modes must keep the fitted block tight
      }
    // With this range of RGB endpoints, QUANT_192 can reverse their order.
    // A wrongly contracted block decodes green near 64 instead of 114..142.
    {
      std::mt19937 normals(92);
      Pixel input[64], decoded[64];
      for (int i = 0; i < 64; i++) {
        const auto green = Byte(114 + normals() % 29);
        const auto blue = Byte(i < 32 ? 0 : normals() % 9);
        const auto alpha = Byte(115 + normals() % 30);
        input[i] = {0, green, blue, alpha};
      }
      Byte out[16];
      native_astc_encode_block(input, 8, Quality::Fast, out);
      CHECK(native_astc_decode_block(out, 8, decoded));
      for (const Pixel &texel : decoded)
        CHECK(texel.g >= 100 && texel.g <= 156);
    }
    // Direct BC1 four-color transfer keeps endpoints, alpha, and per-pixel
    // colors to within ASTC's 2-bit weight unquantization rounding.
    for (int i = 0; i < 300; i++) {
      Byte bc[8]{};
      uint16_t x = uint16_t(rng() % 65536), y = uint16_t(rng() % 65536);
      if (x == y)
        continue;
      if (x < y)
        std::swap(x, y);
      bc[0] = Byte(x);
      bc[1] = Byte(x >> 8);
      bc[2] = Byte(y);
      bc[3] = Byte(y >> 8);
      for (int b = 4; b < 8; b++)
        bc[b] = Byte(rng());
      Pixel expected[16]{}, decoded[16]{};
      Byte out[16]{};
      decode_bc_color_scalar(bc, expected, false);
      CHECK(native_astc_transcode_bc1_opaque(bc, out));
      CHECK(native_astc_decode_block(out, 4, decoded));
      BlockError scored{};
      CHECK(native_astc_block_error(expected, 4, out, &scored));
      CHECK(scored.rgb + scored.alpha == scored.rgba);
      CHECK(scored.alpha == 0); // opaque transcode keeps 255 alpha
      CHECK(scored.rgb <= 144); // 16 texels x 3 channels x max 3 counts squared
      // The CEM12 form of the same block must decode to identical RGB and 255
      // alpha: RGB4/CEM8 is a representation change, not a quality change.
      Byte out12[16]{};
      Pixel decoded12[16]{};
      CHECK(native_astc_transcode_bc_color_alpha(bc, false, -1, out12));
      CHECK(native_astc_decode_block(out12, 4, decoded12));
      for (int px = 0; px < 16; px++)
        CHECK(decoded[px].r == decoded12[px].r && decoded[px].g == decoded12[px].g &&
              decoded[px].b == decoded12[px].b && decoded[px].a == 255);
      for (int px = 0; px < 16; px++) {
        CHECK(abs(int(expected[px].r) - int(decoded[px].r)) <= 3);
        CHECK(abs(int(expected[px].g) - int(decoded[px].g)) <= 3);
        CHECK(abs(int(expected[px].b) - int(decoded[px].b)) <= 3);
        CHECK(decoded[px].a == 255);
      }
    }
    Byte transparent[8] = {0, 0, 0xff, 0xff, 0, 0, 0, 0};
    Byte out[16]{};
    CHECK(!native_astc_transcode_bc1_opaque(transparent, out));
  }
  {
    // Transcode-mode search-free pack: constant blocks stay exact, every other
    // block decodes with bounded error, opaque stays opaque and a cut-out block
    // keeps more than one alpha level (it is never flattened to an average).
    Pixel constant[16];
    for (auto &p : constant)
      p = {12, 200, 64, 255};
    Byte out[16]{};
    Pixel decoded[16]{};
    native_astc_transcode_pixels(constant, 4, out);
    CHECK(native_astc_decode_block(out, 4, decoded));
    for (const auto &p : decoded)
      CHECK(p.r == 12 && p.g == 200 && p.b == 64 && p.a == 255);

    Pixel alpha_constant[16];
    for (auto &p : alpha_constant)
      p = {30, 40, 50, 128};
    native_astc_transcode_pixels(alpha_constant, 4, out);
    CHECK(native_astc_decode_block(out, 4, decoded));
    for (const auto &p : decoded)
      CHECK(p.r == 30 && p.g == 40 && p.b == 50 && p.a == 128);

    for (int iter = 0; iter < 200; iter++) {
      Pixel input[16];
      for (int i = 0; i < 16; i++)
        input[i] = {Byte(rng() % 256), Byte(rng() % 256), Byte(rng() % 256), Byte(rng() % 256)};
      native_astc_transcode_pixels(input, 4, out);
      CHECK(native_astc_decode_block(out, 4, decoded));
      double squared = 0;
      for (int texel = 0; texel < 16; texel++) {
        const Byte *source = reinterpret_cast<const Byte *>(input + texel);
        const Byte *result = reinterpret_cast<const Byte *>(decoded + texel);
        for (int channel = 0; channel < 4; channel++) {
          const int difference = int(source[channel]) - result[channel];
          squared += double(difference * difference);
        }
      }
      CHECK(squared / 64.0 < 20000.0);
    }

    Pixel opaque[16];
    for (int i = 0; i < 16; i++)
      opaque[i] = {Byte(i * 17), Byte(255 - i * 11), Byte(i * 7), 255};
    native_astc_transcode_pixels(opaque, 4, out);
    CHECK(native_astc_decode_block(out, 4, decoded));
    for (const auto &p : decoded)
      CHECK(p.a == 255);

    Pixel cutout[16];
    for (int i = 0; i < 16; i++)
      cutout[i] = {Byte(30 + i * 10), 200, 60, Byte((i % 2) ? 255 : 0)};
    native_astc_transcode_pixels(cutout, 4, out);
    CHECK(native_astc_decode_block(out, 4, decoded));
    Byte amin = 255, amax = 0;
    for (const auto &p : decoded) {
      amin = std::min(amin, p.a);
      amax = std::max(amax, p.a);
    }
    CHECK(amax - amin > 64);
  }
  std::cout << "unit tests passed\n";
}

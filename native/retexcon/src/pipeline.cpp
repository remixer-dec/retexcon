#include "pipeline.hpp"
#include "astc.hpp"
#include "astc_native.hpp"
#include "cpu.hpp"
#include "dds.hpp"
#include "etc.hpp"
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <exception>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <sys/resource.h>

namespace rtc {
namespace fs = std::filesystem;

namespace {
// Transcode fallback policy, selectable at build time:
//   0 = no fallback     : uncovered classes always take the cheap single-grid pack.
//   1 = indexed fallback: the compact per-block alpha index decides; any block
//                         whose opacity value drifts takes the full encoder.
//   2 = full fallback   : pre-dispatch behaviour. The full encoder runs only for
//                         multilevel alpha; opaque/constant take the exact BC
//                         transcode, binary two-tone the exact 0x441, and the
//                         remaining cutout/binary cases the cheap pack.
// Default is 1: the compact alpha index full-encodes any drifting-opacity
// block, prioritising quality on binary/multilevel content.
#ifndef RETEXCON_TRANSCODE_FULL_FALLBACK
#define RETEXCON_TRANSCODE_FULL_FALLBACK 1
#endif
constexpr int TRANSCODE_FALLBACK_MODE = RETEXCON_TRANSCODE_FULL_FALLBACK;
static_assert(TRANSCODE_FALLBACK_MODE >= 0 && TRANSCODE_FALLBACK_MODE <= 2,
              "RETEXCON_TRANSCODE_FULL_FALLBACK must be 0 (none), 1 (indexed) or 2 (full)");

struct Spec {
  const char *suffix;
  int block, bytes;
  bool etc2, etc1;
};

constexpr unsigned format_count = 7;
constexpr Spec formats[format_count] = {
    {"astc4x4.astc", 4, 16, false, false}, {"astc6x6.astc", 6, 16, false, false},
    {"astc8x8.astc", 8, 16, false, false}, {"astc10x10.astc", 10, 16, false, false},
    {"etc2a1.ktx", 4, 8, true, false},     {"etc1.ktx", 4, 8, false, true},
    {"etc2rgba.ktx", 4, 16, true, false}};

void write_exact(int fd, const Byte *buf, size_t n, uint64_t offset, const std::string &name) {
  if (offset > INT64_MAX || n > uint64_t(INT64_MAX) - offset)
    throw Error(name + ": positional write offset overflow");
  size_t done = 0;
  while (done < n) {
    ssize_t count = ::pwrite(fd, buf + done, n - done, off_t(offset + done));
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0)
      throw Error(name + ": positional write failed: " + std::strerror(errno));
    done += size_t(count);
  }
}

// On Linux and Android, posix_fallocate provisions storage instead of creating
// a sparse file; on unsupported filesystems we retain the checked ftruncate fallback.
void allocate_file(int fd, uint64_t size, const std::string &name) {
  if (size > INT64_MAX)
    throw Error(name + ": output too large for off_t");
#if defined(__linux__) || defined(__ANDROID__)
  int rc = ::posix_fallocate(fd, 0, off_t(size));
  if (!rc)
    return;
  if (rc != EOPNOTSUPP && rc != ENOSYS && rc != EINVAL)
    throw Error(name + ": posix_fallocate: " + std::strerror(rc));
#endif
  if (::ftruncate(fd, off_t(size)))
    throw Error(name + ": ftruncate: " + std::strerror(errno));
}

std::vector<Byte> header(const Spec &f, uint32_t w, uint32_t h, unsigned count) {
  if (!f.etc1 && !f.etc2) {
    std::vector<Byte> out(16, 0);
    out[0] = 0x13;
    out[1] = 0xab;
    out[2] = 0xa1;
    out[3] = 0x5c;
    out[4] = out[5] = Byte(f.block);
    out[6] = 1;
    for (int i = 0; i < 3; i++) {
      out[7 + i] = Byte(w >> (8 * i));
      out[10 + i] = Byte(h >> (8 * i));
    }
    out[13] = 1;
    return out;
  }
  // KTX 1: header 64, orientation metadata 28. The imageSize DWORD for
  // every mip (largest first) is written at its preflight-computed offset.
  std::vector<Byte> out(92, 0);
  const Byte magic[12] = {0xab, 'K', 'T', 'X', ' ', '1', '1', 0xbb, 13, 10, 26, 10};
  std::memcpy(out.data(), magic, 12);
  put32(out.data() + 12, 0x04030201);
  put32(out.data() + 16, 0);
  put32(out.data() + 20, 1);
  put32(out.data() + 24, 0);
  put32(out.data() + 28, f.etc1 ? 0x8d64 : (f.bytes == 16 ? 0x9278 : 0x9276));
  put32(out.data() + 32, f.etc1 ? 0x1907 : 0x1908);
  put32(out.data() + 36, w);
  put32(out.data() + 40, h);
  put32(out.data() + 44, 0);
  put32(out.data() + 48, 0);
  put32(out.data() + 52, 1);
  put32(out.data() + 56, count);
  put32(out.data() + 60, 28);
  constexpr char key[] = "KTXorientation";
  constexpr char value[] = "S=r,T=d";
  constexpr size_t dataLen = sizeof(key) + sizeof(value);
  static_assert(dataLen == 23);
  put32(out.data() + 64, uint32_t(dataLen));
  std::memcpy(out.data() + 68, key, sizeof(key));
  std::memcpy(out.data() + 68 + sizeof(key), value, sizeof(value));
  return out;
}

struct Output {
  Spec spec{};
  fs::path final, temp;
  uint64_t size{};
  std::vector<uint64_t> payloads; // one independent offset per selected mip
  std::vector<uint32_t> images;   // ETC image sizes per mip, ASTC entries zero
  unsigned header_levels = 1;
  uint32_t top_w{}, top_h{};
  int fd = -1;
  Output() = default;

  Output(Output &&other) noexcept
      : spec(other.spec), final(std::move(other.final)), temp(std::move(other.temp)),
        size(other.size), payloads(std::move(other.payloads)), images(std::move(other.images)),
        header_levels(other.header_levels), top_w(other.top_w), top_h(other.top_h), fd(other.fd) {
    other.fd = -1;
    other.temp.clear();
  }

  Output &operator=(Output &&) = delete;
  Output(const Output &) = delete;
  Output &operator=(const Output &) = delete;

  ~Output() {
    if (fd >= 0)
      ::close(fd);
  }

  void close_checked() {
    if (fd >= 0) {
      int ret = ::close(fd);
      fd = -1;
      if (ret < 0)
        throw Error("closing " + temp.string() + ": " + std::strerror(errno));
    }
  }
};

void cleanup(std::vector<Output> &all) {
  for (auto &o : all) {
    if (o.fd >= 0) {
      ::close(o.fd);
      o.fd = -1;
    }
    if (!o.temp.empty()) {
      std::error_code ec;
      fs::remove(o.temp, ec);
    }
  }
}
#ifdef RETEXCON_DIAGNOSTICS
struct DiagRow {
  uint32_t mip, bx, by;
  std::string line;
};
#endif
struct Scratch {
  alignas(64) std::array<Pixel, TILE * TILE> pixels{};
  alignas(64) std::array<Pixel, 10 * 10> src{};
  alignas(64) std::array<Byte, 14400> encoded{};
  alignas(64) std::array<Byte, 240> row_a{}, row_b{};
  alignas(64) std::array<Byte, 480> row_rgba{};
  // Bounded 64-bit color sums for generated mipmaps; never an image-wide RGBA buffer.
  alignas(64) std::array<std::array<uint64_t, 4>, TILE * TILE> mip_sums{};
  uint64_t decode_ns = 0, astc_ns = 0, etc_ns = 0;
  // Phase 2 (PATHWAY.md) compressed-source counters.
  uint64_t direct_accept = 0, direct_fallback = 0;
  // Transcode-mode blocks that needed the fixed pixel-derived pack instead of an
  // exact palette transcode (BC1 cut-out, BC2/BC3 binary/multilevel alpha, and
  // every generated-mip block).
  uint64_t transcode_derived = 0;
  // Phase 3 (PATHWAY.md) strict policy outcomes among eligible accepted blocks.
  uint64_t strict_direct = 0, strict_full = 0;
#ifdef RETEXCON_DIAGNOSTICS
  // Phase 0 (PATHWAY.md) diagnostics. Compiled out of the release build so the
  // encoder pays no per-block timing, scoring or sampling cost.
  uint64_t diag_blocks = 0, diag_eligible = 0, diag_constant = 0;
  uint64_t fb_edge = 0, fb_three_color = 0, fb_alpha_binary = 0, fb_alpha_multilevel = 0;
  std::array<uint64_t, 2048> mode_hist{};
  std::vector<DiagRow> diag_rows;
#endif
};

static_assert(alignof(Scratch) >= 64);

struct Worker {
  Scratch scratch;
  AstcWorker codec;

  explicit Worker(AstcShared &shared) : codec(shared) {}
};

uint64_t nanos(std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
}

void decode_tile(const DDS &file, const Level &level, int tile_x, int tile_y, int tw, int th,
                 Scratch &s, BCColorDecoder bc, AstcWorker &codec, bool flip) {
  const int fp = source_footprint(file.codec);
  if (file.codec == SourceCodec::RGB24 || file.codec == SourceCodec::RGBA32) {
    const int pixel_bytes = file.codec == SourceCodec::RGB24 ? 3 : 4;
    for (int row = 0; row < th; row++) {
      const Byte *source = file.source_data() + level.offset +
                           uint64_t(tile_y + row) * level.pitch + uint64_t(tile_x) * pixel_bytes;
      Pixel *destination = s.pixels.data() + row * tw;
      if (pixel_bytes == 4 && file.rbyte == 0 && file.gbyte == 1 && file.bbyte == 2 &&
          file.abyte == 3) {
        std::memcpy(destination, source, size_t(tw) * sizeof(Pixel));
      } else
        for (int column = 0; column < tw; column++, source += pixel_bytes) {
          destination[column] = {source[file.rbyte], source[file.gbyte], source[file.bbyte],
                                 file.abyte < 0 ? Byte(255) : source[file.abyte]};
        }
    }
    return;
  }
  if (file.codec == SourceCodec::ASTC4 || file.codec == SourceCodec::ASTC6 ||
      file.codec == SourceCodec::ASTC8 || file.codec == SourceCodec::ASTC10) {
    // Gather contiguous ASTC block rows once, decompress the entire padded tile
    // with ONE decoder call/reset, then optionally reverse rows per source block.
    // Decode padded edges before flipping, and crop only after that repair.
    int nx = int(ceildiv(uint32_t(tw), fp)), ny = int(ceildiv(uint32_t(th), fp));
    int padded_w = nx * fp, padded_h = ny * fp;
    uint64_t image_blocks_x = ceildiv(level.w, fp);
    for (int by = 0; by < ny; by++) {
      uint64_t source =
          (uint64_t((tile_y / fp) + by) * image_blocks_x + uint32_t(tile_x / fp)) * 16;
      std::memcpy(s.encoded.data() + by * nx * 16, file.source_data() + level.offset + source,
                  size_t(nx) * 16);
    }
    astc_decode_tile(codec, s.encoded.data(), padded_w, padded_h, fp, s.pixels.data());
    if (flip)
      for (int by = 0; by < ny; by++)
        for (int bx = 0; bx < nx; bx++)
          for (int y = 0; y < fp / 2; y++)
            for (int x = 0; x < fp; x++) {
              Pixel &a = s.pixels[(by * fp + y) * padded_w + bx * fp + x];
              Pixel &b = s.pixels[(by * fp + fp - 1 - y) * padded_w + bx * fp + x];
              std::swap(a, b);
            }
    if (tw != padded_w)
      for (int row = 0; row < th; row++)
        std::memmove(s.pixels.data() + row * tw, s.pixels.data() + row * padded_w,
                     size_t(tw) * sizeof(Pixel));
    return;
  }
  for (int sy = 0; sy < th; sy += fp)
    for (int sx = 0; sx < tw; sx += fp) {
      uint32_t bx = (tile_x + sx) / fp, by = (tile_y + sy) / fp;
      decode_source_block(file, level, bx, by, s.src.data(), bc, &codec, flip);
      for (int y = 0; y < std::min(fp, th - sy); y++)
        std::memcpy(s.pixels.data() + (sy + y) * tw + sx, s.src.data() + y * fp,
                    size_t(std::min(fp, tw - sx)) * sizeof(Pixel));
    }
}

// Generate a missing mip directly from the last supplied DDS mip. Each
// destination tile accumulates an area-box filter over source-aligned 120x120
// chunks; the extra 450 KiB is independent of the full image dimensions.
// This trades additional decode work for no image-wide uncompressed mip chain.
void decode_generated_tile(const DDS &file, const Level &source, const Level &target,
                           unsigned shift, int tile_x, int tile_y, int tw, int th, Scratch &scratch,
                           BCColorDecoder bc, AstcWorker &codec, bool flip) {
  if (shift > 24)
    throw Error("generated mip downsample ratio exceeds supported range");
  const uint64_t factor = uint64_t(1) << shift;
  uint64_t xmin = uint64_t(tile_x) * factor, ymin = uint64_t(tile_y) * factor;
  uint64_t xmax = tile_x + tw == int(target.w)
                      ? source.w
                      : std::min<uint64_t>(source.w, uint64_t(tile_x + tw) * factor);
  uint64_t ymax = tile_y + th == int(target.h)
                      ? source.h
                      : std::min<uint64_t>(source.h, uint64_t(tile_y + th) * factor);
  std::fill_n(scratch.mip_sums.begin(), size_t(tw) * th, std::array<uint64_t, 4>{});
  for (uint64_t cy = (ymin / TILE) * TILE; cy < ymax; cy += TILE) {
    int sy0 = int(std::max<uint64_t>(ymin, cy)), sy1 = int(std::min<uint64_t>(ymax, cy + TILE));
    for (uint64_t cx = (xmin / TILE) * TILE; cx < xmax; cx += TILE) {
      int sx0 = int(std::max<uint64_t>(xmin, cx)), sx1 = int(std::min<uint64_t>(xmax, cx + TILE));
      int cw = int(std::min<uint64_t>(TILE, source.w - cx));
      int ch = int(std::min<uint64_t>(TILE, source.h - cy));
      decode_tile(file, source, int(cx), int(cy), cw, ch, scratch, bc, codec, flip);
      for (int sy = sy0; sy < sy1; sy++) {
        int out_y = int(std::min<uint64_t>(uint64_t(sy) / factor, target.h - 1)) - tile_y;
        for (int sx = sx0; sx < sx1; sx++) {
          int out_x = int(std::min<uint64_t>(uint64_t(sx) / factor, target.w - 1)) - tile_x;
          auto &sum = scratch.mip_sums[size_t(out_y) * tw + out_x];
          const Pixel &p = scratch.pixels[size_t(sy - int(cy)) * cw + sx - int(cx)];
          sum[0] += p.r;
          sum[1] += p.g;
          sum[2] += p.b;
          sum[3] += p.a;
        }
      }
    }
  }
  for (int y = 0; y < th; y++)
    for (int x = 0; x < tw; x++) {
      uint64_t gx = uint64_t(tile_x + x), gy = uint64_t(tile_y + y);
      uint64_t x0 = gx * factor, y0 = gy * factor;
      uint64_t x1 = gx + 1 == target.w ? source.w : std::min<uint64_t>(source.w, (gx + 1) * factor);
      uint64_t y1 = gy + 1 == target.h ? source.h : std::min<uint64_t>(source.h, (gy + 1) * factor);
      uint64_t n = (x1 - x0) * (y1 - y0);
      if (!n)
        throw Error("invalid generated mip box filter dimensions");
      const auto &sum = scratch.mip_sums[size_t(y) * tw + x];
      scratch.pixels[size_t(y) * tw + x] = {Byte((sum[0] + n / 2) / n), Byte((sum[1] + n / 2) / n),
                                            Byte((sum[2] + n / 2) / n), Byte((sum[3] + n / 2) / n)};
    }
}

void write_tile(const DDS &file, const Level &level, const std::array<Output *, format_count> &outs,
                int tile_x, int tile_y, int tw, int th, Scratch &scratch, AstcWorker &codec,
                const Options &options, unsigned level_index, unsigned mip_count) {
  auto now = std::chrono::steady_clock::now;
  for (int j = 0; j < 4; j++) {
    if (!outs[j])
      continue;
    auto &o = *outs[j];
    int b = o.spec.block;
    const int nx = int(ceildiv(uint32_t(tw), b)), ny = int(ceildiv(uint32_t(th), b));
    auto a = now();
    if (options.astc_backend == AstcBackend::Native && j == 0 && file.codec == SourceCodec::BC1 &&
        level.offset != UINT64_MAX) {
      const uint64_t source_stride = ceildiv(level.w, 4);
      for (int block_row = 0; block_row < ny; block_row++)
        for (int block_column = 0; block_column < nx; block_column++) {
          const uint32_t column = uint32_t(tile_x + block_column * 4),
                         row = uint32_t(tile_y + block_row * 4);
          Byte *output = scratch.encoded.data() + (block_row * nx + block_column) * 16;
          const Byte *source = file.source_data() + level.offset +
                               (uint64_t(row / 4) * source_stride + column / 4) * 8;
          if (column + 4 <= level.w && row + 4 <= level.h &&
              native_astc_transcode_bc1_opaque(source, output))
            continue;
          Pixel pixels[16];
          for (int local_row = 0; local_row < 4; local_row++)
            for (int local_column = 0; local_column < 4; local_column++) {
              const int source_row = std::min(block_row * 4 + local_row, th - 1);
              const int source_column = std::min(block_column * 4 + local_column, tw - 1);
              pixels[local_row * 4 + local_column] =
                  scratch.pixels[source_row * tw + source_column];
            }
          native_astc_encode_block(pixels, 4, options.quality, output, options.sparse_dual);
        }
    } else {
      astc_encode_tile(codec, scratch.pixels.data(), uint32_t(tw), uint32_t(th), b,
                       scratch.encoded.data(), scratch.encoded.size(), options.sparse_dual);
    }
    if (options.on_tile) {
      options.on_tile({Format(j), level_index, mip_count, level.w, level.h, uint32_t(tile_x),
                       uint32_t(tile_y), uint32_t(tw), uint32_t(th), uint32_t(b), uint32_t(b),
                       scratch.encoded.data(), size_t(nx) * ny * 16});
    }
    scratch.astc_ns += nanos(a, now());
    uint64_t stride = ceildiv(level.w, b);
    for (int row = 0; row < ny; row++) {
      uint64_t blk_y = uint64_t(tile_y / b + row), blk_x = uint64_t(tile_x / b);
      uint64_t off = o.payloads[level_index] + (blk_y * stride + blk_x) * 16;
      if (o.fd >= 0)
        write_exact(o.fd, scratch.encoded.data() + row * nx * 16, size_t(nx) * 16, off,
                    o.temp.string());
    }
  }
  if (!outs[4] && !outs[5] && !outs[6])
    return;
  auto a = now();
  int nx = int(ceildiv(uint32_t(tw), 4)), ny = int(ceildiv(uint32_t(th), 4));
  uint64_t stride = ceildiv(level.w, 4);
  auto *e2 = outs[4];
  auto *e1 = outs[5];
  auto *rgba = outs[6];
  for (int row = 0; row < ny; row++) {
    for (int bx = 0; bx < nx; bx++) {
      Pixel p[16];
      for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++) {
          int px = std::min(bx * 4 + x, tw - 1), py = std::min(row * 4 + y, th - 1);
          p[y * 4 + x] = scratch.pixels[py * tw + px];
        }
      if (e2)
        encode_etc2a1(p, options.quality, scratch.row_a.data() + bx * 8);
      if (e1)
        encode_etc1(p, options.quality, scratch.row_b.data() + bx * 8);
      if (rgba) {
        Byte *output = scratch.row_rgba.data() + bx * 16;
        if (e1) {
          encode_eac_alpha(p, options.quality, output);
          std::copy_n(scratch.row_b.data() + bx * 8, 8, output + 8);
        } else
          encode_etc2rgba(p, options.quality, output);
      }
    }
    uint64_t blockIndex = uint64_t(tile_y / 4 + row) * stride + uint64_t(tile_x / 4);
    for (unsigned k = 4; k < format_count; k++) {
      auto *o = outs[k];
      if (!o)
        continue;
      const Byte *bytes = k == 4   ? scratch.row_a.data()
                          : k == 5 ? scratch.row_b.data()
                                   : scratch.row_rgba.data();
      const size_t block_bytes = o->spec.bytes;
      if (options.on_tile)
        options.on_tile({Format(k), level_index, mip_count, level.w, level.h, uint32_t(tile_x),
                         uint32_t(tile_y + row * 4), uint32_t(tw),
                         uint32_t(std::min(4, th - row * 4)), 4, 4, bytes,
                         size_t(nx) * block_bytes});
      if (o->fd >= 0)
        write_exact(o->fd, bytes, size_t(nx) * block_bytes,
                    o->payloads[level_index] + blockIndex * block_bytes, o->temp.string());
    }
  }
  scratch.etc_ns += nanos(a, now());
}
#ifdef RETEXCON_DIAGNOSTICS
const char *source_codec_name(SourceCodec codec) {
  switch (codec) {
  case SourceCodec::BC1:
    return "BC1";
  case SourceCodec::BC2:
    return "BC2";
  case SourceCodec::BC3:
    return "BC3";
  case SourceCodec::RGB24:
    return "RGB24";
  case SourceCodec::RGBA32:
    return "RGBA32";
  case SourceCodec::ASTC4:
    return "ASTC4";
  case SourceCodec::ASTC6:
    return "ASTC6";
  case SourceCodec::ASTC8:
    return "ASTC8";
  case SourceCodec::ASTC10:
    return "ASTC10";
  }
  return "unknown";
}

// Cheap source-only constant test: a block whose decoded color (and, for
// BC2/BC3, alpha) is a single value. Used by the diagnostics counters only.
bool source_block_constant(SourceCodec codec, const Byte *block) {
  auto selectors_uniform = [](const Byte *packed, unsigned bits) -> bool {
    const uint32_t field = u32(packed);
    const unsigned first = field & ((1u << bits) - 1);
    for (int i = 0; i < 16; i++)
      if (((field >> (bits * i)) & ((1u << bits) - 1)) != first)
        return false;
    return true;
  };
  auto color_constant = [&](const Byte *color) -> bool {
    return u16(color) == u16(color + 2) || selectors_uniform(color + 4, 2);
  };
  if (codec == SourceCodec::BC1)
    return color_constant(block);
  if (codec == SourceCodec::BC2) {
    if (!color_constant(block + 8))
      return false;
    const Byte low = Byte(block[0] & 15), high = Byte(block[0] >> 4);
    for (int i = 0; i < 8; i++)
      if ((block[i] & 15) != low || (block[i] >> 4) != high)
        return false;
    return true;
  }
  if (codec == SourceCodec::BC3) {
    if (!color_constant(block + 8))
      return false;
    if (block[0] == block[1])
      return true;
    uint64_t bits = 0;
    for (int k = 0; k < 6; k++)
      bits |= uint64_t(block[2 + k]) << (8 * k);
    const uint64_t first = bits & 7u;
    for (int i = 0; i < 16; i++)
      if (((bits >> (3 * i)) & 7u) != first)
        return false;
    return true;
  }
  return false;
}

const char *fallback_name(int code) {
  static const char *names[] = {"none", "edge", "three_color", "alpha_binary", "alpha_multilevel"};
  return names[code];
}
#endif
// Phase 2/5 (PATHWAY.md): ASTC-4x4-only compressed-source tile for BC1/BC2/BC3.
// Fills scratch.encoded straight from the compressed blocks; accepted blocks
// skip both the tile RGBA reconstruction and the ASTC search, rejected blocks
// decode exactly one source block and call the unchanged encoder. BC1 three-
// colour blocks and BC2/BC3 binary/multilevel-alpha blocks fall back. Block
// order, callback extents and file offsets are identical to the eager path; the
// direct bytes match the previous in-write_tile branch for BC1, while BC2/BC3
// accepted blocks are a new output (measured in PATHWAY.md E5).
bool direct_compressed_astc4_only(const DDS &file, const Options &options, const Level &level) {
  const SourceCodec c = file.codec;
  const bool compressed = c == SourceCodec::BC1 || c == SourceCodec::BC2 || c == SourceCodec::BC3;
  return options.mode == ReencodeMode::Soft && options.astc_backend == AstcBackend::Native &&
         compressed && options.target_mask == 1u && level.offset != UINT64_MAX;
}

// Shared ASTC-4x4 tile emitter for the compressed-source paths: identical
// callback extents and file offsets to the eager writer. Both the Soft direct
// branch and the Transcode branch use it so their layout cannot diverge.
void emit_astc4x4_tile(const Level &level, Output &o, int tile_x, int tile_y, int tw, int th,
                       Scratch &scratch, const Options &options, unsigned level_index,
                       unsigned mip_count) {
  const int nx = int(ceildiv(uint32_t(tw), 4)), ny = int(ceildiv(uint32_t(th), 4));
  if (options.on_tile)
    options.on_tile({Format(0), level_index, mip_count, level.w, level.h, uint32_t(tile_x),
                     uint32_t(tile_y), uint32_t(tw), uint32_t(th), 4, 4, scratch.encoded.data(),
                     size_t(nx) * ny * 16});
  const uint64_t stride = ceildiv(level.w, 4);
  for (int block_row = 0; block_row < ny; block_row++) {
    const uint64_t blk_y = uint64_t(tile_y / 4 + block_row), blk_x = uint64_t(tile_x / 4);
    const uint64_t off = o.payloads[level_index] + (blk_y * stride + blk_x) * 16;
    if (o.fd >= 0)
      write_exact(o.fd, scratch.encoded.data() + block_row * nx * 16, size_t(nx) * 16, off,
                  o.temp.string());
  }
}

// Transcode (PATHWAY.md Phase 6): the optional lossy ultra-fast path. Native
// ASTC 4x4 only, compressed source only. The full encoder is never called; the
// supplied-mip branch tries the exact palette transcode first and otherwise
// reconstructs the 16 source pixels for a fixed single-partition pack, while
// generated mips feed their box-filtered pixels through the same fixed pack.
bool transcode_astc4_only(const DDS &file, const Options &options) {
  const SourceCodec c = file.codec;
  const bool compressed = c == SourceCodec::BC1 || c == SourceCodec::BC2 || c == SourceCodec::BC3;
  const bool uncompressed = c == SourceCodec::RGB24 || c == SourceCodec::RGBA32;
  return options.mode == ReencodeMode::Transcode && options.astc_backend == AstcBackend::Native &&
         (compressed || uncompressed) && options.target_mask == 1u;
}

void transcode_compressed_tile(const DDS &file, const Level &level, Output &o, int tile_x,
                               int tile_y, int tw, int th, Scratch &scratch, const CpuDispatch &cpu,
                               const Options &options, unsigned level_index, unsigned mip_count) {
  auto now = std::chrono::steady_clock::now;
  auto a = now();
  const SourceCodec codec = file.codec;
  const bool compressed =
      codec == SourceCodec::BC1 || codec == SourceCodec::BC2 || codec == SourceCodec::BC3;
  const uint64_t block_bytes = codec == SourceCodec::BC1 ? 8 : 16;
  const int nx = int(ceildiv(uint32_t(tw), 4)), ny = int(ceildiv(uint32_t(th), 4));
  const uint64_t source_stride = ceildiv(level.w, 4);
  for (int block_row = 0; block_row < ny; block_row++)
    for (int block_column = 0; block_column < nx; block_column++) {
      const uint32_t column = uint32_t(tile_x + block_column * 4),
                     row = uint32_t(tile_y + block_row * 4);
      Byte *output = scratch.encoded.data() + (block_row * nx + block_column) * 16;
      Byte candidate[16];
      bool accepted = false;
      const Byte *source = nullptr;
      // Compressed sources map their BC palette straight onto an ASTC endpoint
      // pair, so opaque/constant (and exact binary two-tone) blocks need neither a
      // pixel decode nor the full encoder. Uncompressed sources have no such
      // palette and fall through to the index-targeted path below.
      if (compressed) {
        source = file.source_data() + level.offset +
                 (uint64_t(row / 4) * source_stride + column / 4) * block_bytes;
        if (codec == SourceCodec::BC1) {
          accepted = native_astc_transcode_bc1_opaque(source, candidate);
        } else {
          Byte constant = 255;
          const AlphaClass alpha_class = classify_bc_alpha(codec, source, &constant);
          if (alpha_class == AlphaClass::Opaque)
            accepted = native_astc_transcode_bc_color_alpha(source + 8, true, -1, candidate);
          else if (alpha_class == AlphaClass::Constant)
            accepted =
                native_astc_transcode_bc_color_alpha(source + 8, true, int(constant), candidate);
          else if (alpha_class == AlphaClass::Binary)
            accepted =
                native_astc_transcode_bc_binary_dual(source, codec == SourceCodec::BC3, candidate);
        }
      }
      if (accepted) {
        std::memcpy(output, candidate, 16);
        ++scratch.direct_accept;
      } else {
        Pixel pixels[16];
        decode_source_block(file, level, column / 4, row / 4, pixels, cpu.decode_color, nullptr,
                            false);
        // Mode 2 (default) runs the full encoder only for multilevel alpha; every
        // other uncovered block keeps the exact/pack result. Mode 1 uses the
        // compact per-block alpha index and full-encodes any block whose opacity
        // value drifts. Mode 0 never runs the encoder.
        bool full_fallback = false;
        if (TRANSCODE_FALLBACK_MODE == 2) {
          full_fallback =
              !compressed || (codec != SourceCodec::BC1 &&
                              classify_bc_alpha(codec, source, nullptr) == AlphaClass::Multilevel);
        } else if (TRANSCODE_FALLBACK_MODE == 1) {
          if (compressed) {
            full_fallback = classify_pixel_alpha(pixels, 16) != AlphaClass::Constant;
          } else {
            // Uncompressed has no exact palette, so a cheap pack is only safe on a
            // genuinely flat block. Flat alpha with varying RGB still needs the
            // heavy encoder or the colour regresses.
            const uint32_t reference = u32(reinterpret_cast<const Byte *>(pixels));
            bool flat = true;
            for (int texel = 1; texel < 16; texel++)
              if (u32(reinterpret_cast<const Byte *>(pixels + texel)) != reference) {
                flat = false;
                break;
              }
            full_fallback = !flat;
          }
        }
        if (full_fallback)
          native_astc_encode_block(pixels, 4, options.quality, output, options.sparse_dual);
        else
          native_astc_transcode_pixels(pixels, 4, output);
        ++scratch.transcode_derived;
      }
    }
  emit_astc4x4_tile(level, o, tile_x, tile_y, tw, th, scratch, options, level_index, mip_count);
  scratch.astc_ns += nanos(a, now());
}

void transcode_generated_tile(const DDS &file, const Level &level, Output &o, int tile_x,
                              int tile_y, int tw, int th, Scratch &scratch, const CpuDispatch &cpu,
                              AstcWorker &codec, const Options &options, unsigned level_index,
                              unsigned mip_count) {
  auto now = std::chrono::steady_clock::now;
  auto a = now();
  unsigned delta = level_index - unsigned(file.levels.size()) + 1;
  decode_generated_tile(file, file.levels.back(), level, delta, tile_x, tile_y, tw, th, scratch,
                        cpu.decode_color, codec, options.flip_source_block_rows);
  const int nx = int(ceildiv(uint32_t(tw), 4)), ny = int(ceildiv(uint32_t(th), 4));
  for (int block_row = 0; block_row < ny; block_row++)
    for (int block_column = 0; block_column < nx; block_column++) {
      Byte *output = scratch.encoded.data() + (block_row * nx + block_column) * 16;
      Pixel pixels[16];
      for (int local_row = 0; local_row < 4; local_row++)
        for (int local_column = 0; local_column < 4; local_column++) {
          const int source_row = std::min(block_row * 4 + local_row, th - 1);
          const int source_column = std::min(block_column * 4 + local_column, tw - 1);
          pixels[local_row * 4 + local_column] = scratch.pixels[source_row * tw + source_column];
        }
      // Mode 1 applies the same targeting as the supplied-mip path: only a flat
      // (constant RGBA) generated block keeps the cheap pack; any block where the
      // opacity value or the colour drifts takes the heavy encoder. Modes 0 and 2
      // keep the pre-dispatch pack.
      bool flat = true;
      const uint32_t generated_reference = u32(reinterpret_cast<const Byte *>(pixels));
      for (int texel = 1; texel < 16; texel++)
        if (u32(reinterpret_cast<const Byte *>(pixels + texel)) != generated_reference) {
          flat = false;
          break;
        }
      if (TRANSCODE_FALLBACK_MODE == 1 && !flat)
        native_astc_encode_block(pixels, 4, options.quality, output, options.sparse_dual);
      else
        native_astc_transcode_pixels(pixels, 4, output);
      ++scratch.transcode_derived;
    }
  emit_astc4x4_tile(level, o, tile_x, tile_y, tw, th, scratch, options, level_index, mip_count);
  scratch.astc_ns += nanos(a, now());
}

void direct_compressed_tile(const DDS &file, const Level &level, Output &o, int tile_x, int tile_y,
                            int tw, int th, Scratch &scratch, const CpuDispatch &cpu,
                            const Options &options, unsigned level_index, unsigned mip_count) {
  auto now = std::chrono::steady_clock::now;
  auto a = now();
  const SourceCodec codec = file.codec;
  const uint64_t block_bytes = codec == SourceCodec::BC1 ? 8 : 16;
  const int nx = int(ceildiv(uint32_t(tw), 4)), ny = int(ceildiv(uint32_t(th), 4));
  const uint64_t source_stride = ceildiv(level.w, 4);
  const bool strict = options.soft_policy == SoftPolicy::Strict;
#ifdef RETEXCON_DIAGNOSTICS
  const bool diagnostics = !options.diagnostics_csv.empty();
  const std::string asset = options.input.stem().string();
#endif
  for (int block_row = 0; block_row < ny; block_row++)
    for (int block_column = 0; block_column < nx; block_column++) {
      const uint32_t column = uint32_t(tile_x + block_column * 4),
                     row = uint32_t(tile_y + block_row * 4);
      Byte *output = scratch.encoded.data() + (block_row * nx + block_column) * 16;
      const Byte *source = file.source_data() + level.offset +
                           (uint64_t(row / 4) * source_stride + column / 4) * block_bytes;
      const bool full_block = column + 4 <= level.w && row + 4 <= level.h;
      Byte candidate[16];
      bool accepted = false;
      Pixel pixels[16];
      Byte full[16];
#ifdef RETEXCON_DIAGNOSTICS
      bool have_full = false, chosen_full = false;
#endif
#ifdef RETEXCON_DIAGNOSTICS
      const auto block_start = std::chrono::steady_clock::now();
      int fallback = full_block ? 0 : 1;
      ++scratch.diag_blocks;
      if (source_block_constant(codec, source))
        ++scratch.diag_constant;
#endif
      if (full_block) {
        if (codec == SourceCodec::BC1) {
          accepted = native_astc_transcode_bc1_opaque(source, candidate);
#ifdef RETEXCON_DIAGNOSTICS
          if (!accepted)
            fallback = 2;
#endif
        } else {
          Byte constant = 255;
          const AlphaClass alpha_class = classify_bc_alpha(codec, source, &constant);
          if (alpha_class == AlphaClass::Opaque) {
            accepted = native_astc_transcode_bc_color_alpha(source + 8, true, -1, candidate);
          } else if (alpha_class == AlphaClass::Constant) {
            accepted =
                native_astc_transcode_bc_color_alpha(source + 8, true, int(constant), candidate);
          } else if (alpha_class == AlphaClass::Binary) {
            // Exact two-tone 0x441 where RGB has at most two colours. Binary with
            // three/four RGB colours must not be forced through it (E2/E3).
            accepted =
                native_astc_transcode_bc_binary_dual(source, codec == SourceCodec::BC3, candidate);
#ifdef RETEXCON_DIAGNOSTICS
            if (!accepted)
              fallback = 3;
#endif
          }
#ifdef RETEXCON_DIAGNOSTICS
          else
            fallback = 4;
#endif
        }
      }
      if (!accepted) {
        decode_source_block(file, level, column / 4, row / 4, pixels, cpu.decode_color, nullptr,
                            false);
        native_astc_encode_block(pixels, 4, options.quality, full, options.sparse_dual);
#ifdef RETEXCON_DIAGNOSTICS
        have_full = true;
#endif
        std::memcpy(output, full, 16);
        ++scratch.direct_fallback;
#ifdef RETEXCON_DIAGNOSTICS
        if (fallback == 1)
          ++scratch.fb_edge;
        else if (fallback == 2)
          ++scratch.fb_three_color;
        else if (fallback == 3)
          ++scratch.fb_alpha_binary;
        else if (fallback == 4)
          ++scratch.fb_alpha_multilevel;
#endif
      } else if (!strict) {
        std::memcpy(output, candidate, 16);
        ++scratch.direct_accept;
      } else {
        // Strict (PATHWAY.md Phase 3): both candidates are packed, so score the
        // bytes the decoder will actually see and keep the lower source-relative
        // error. Ties keep the direct candidate; a scoring failure falls back to
        // the full encoder, never to an unverified direct block.
        decode_source_block(file, level, column / 4, row / 4, pixels, cpu.decode_color, nullptr,
                            false);
        native_astc_encode_block(pixels, 4, options.quality, full, options.sparse_dual);
#ifdef RETEXCON_DIAGNOSTICS
        have_full = true;
#endif
        BlockError direct_error{}, full_error{};
        if (native_astc_block_error(pixels, 4, candidate, &direct_error) &&
            native_astc_block_error(pixels, 4, full, &full_error) &&
            direct_error.rgba <= full_error.rgba) {
          std::memcpy(output, candidate, 16);
          ++scratch.strict_direct;
        } else {
          std::memcpy(output, full, 16);
          ++scratch.strict_full;
#ifdef RETEXCON_DIAGNOSTICS
          chosen_full = true;
#endif
        }
      }
#ifdef RETEXCON_DIAGNOSTICS
      if (accepted)
        ++scratch.diag_eligible;
      ++scratch.mode_hist[unsigned(output[0] | ((output[1] & 7) << 8))];
      if (diagnostics) {
        if (!have_full) {
          decode_source_block(file, level, column / 4, row / 4, pixels, cpu.decode_color, nullptr,
                              false);
          native_astc_encode_block(pixels, 4, options.quality, full, options.sparse_dual);
        }
        BlockError direct_error{}, full_error{};
        const bool direct_ok =
            accepted && native_astc_block_error(pixels, 4, candidate, &direct_error);
        native_astc_block_error(pixels, 4, full, &full_error);
        int coverage = 0;
        if (codec == SourceCodec::BC1) {
          Pixel bc[16], dec[16];
          decode_bc_color_scalar(source, bc, false);
          if (native_astc_decode_block(output, 4, dec))
            for (int texel = 0; texel < 16; texel++)
              if ((bc[texel].a != 0) != (dec[texel].a != 0))
                ++coverage;
        }
        const auto block_end = std::chrono::steady_clock::now();
        const long long elapsed =
            std::chrono::duration_cast<std::chrono::nanoseconds>(block_end - block_start).count();
        const char *path = !accepted ? "fallback" : (chosen_full ? "strict-full" : "direct");
        char direct_rgb[16] = "", direct_alpha[16] = "";
        if (direct_ok) {
          std::snprintf(direct_rgb, sizeof(direct_rgb), "%u", direct_error.rgb);
          std::snprintf(direct_alpha, sizeof(direct_alpha), "%u", direct_error.alpha);
        }
        char line[384];
        std::snprintf(line, sizeof(line), "%s,%u,%u,%u,%s,%s,0x%03x,%s,%s,%d,%u,%u,%lld,%s",
                      asset.c_str(), level_index, column / 4, row / 4, source_codec_name(codec),
                      path, unsigned(output[0] | ((output[1] & 7) << 8)), direct_rgb, direct_alpha,
                      coverage, full_error.rgb, full_error.alpha, elapsed, fallback_name(fallback));
        scratch.diag_rows.push_back({level_index, column / 4, row / 4, line});
      }
#endif
    }
  emit_astc4x4_tile(level, o, tile_x, tile_y, tw, th, scratch, options, level_index, mip_count);
  scratch.astc_ns += nanos(a, now());
}

struct TileJob {
  unsigned level_index;
  int x, y, w, h;
};

// One persistent pool processes every tile of every mip level. A per-level pool
// re-created and joined for each mip left cores idle on the tail of each level
// and paid thread setup cost per level, which is expensive on Android; a flat
// job list keeps every worker busy across level boundaries.
void process_all_levels(const DDS &file, const std::vector<Level> &levels,
                        const std::vector<std::array<Output *, format_count>> &outputs,
                        unsigned threads, const CpuDispatch &cpu, const Options &options,
                        AstcShared &shared, unsigned mip_count,
                        std::vector<std::unique_ptr<Worker>> &workers) {
  std::vector<TileJob> jobs;
  for (unsigned level_index = 0; level_index < levels.size(); level_index++) {
    const Level &level = levels[level_index];
    uint64_t tilesX = ceildiv(level.w, TILE), tilesY = ceildiv(level.h, TILE);
    jobs.reserve(jobs.size() + size_t(tilesX * tilesY));
    for (uint64_t ty = 0; ty < tilesY; ty++)
      for (uint64_t tx = 0; tx < tilesX; tx++) {
        int x = int(tx * TILE), y = int(ty * TILE);
        jobs.push_back({level_index, x, y, int(std::min<uint64_t>(TILE, level.w - uint32_t(x))),
                        int(std::min<uint64_t>(TILE, level.h - uint32_t(y)))});
      }
  }
  const uint64_t numJobs = jobs.size();
  unsigned n = unsigned(std::min<uint64_t>(threads, std::max<uint64_t>(1, numJobs)));
  while (workers.size() < n)
    workers.push_back(std::make_unique<Worker>(shared));
  std::atomic<uint64_t> next{0};
  std::atomic<bool> failed{false};
  std::mutex fail_lock;
  std::exception_ptr fail;
  std::vector<std::thread> pool;
  pool.reserve(n);
  auto run = [&](unsigned tid) {
    uint64_t current_job = UINT64_MAX;
    try {
      Scratch *scratch = &workers[tid]->scratch;
      AstcWorker &codec = workers[tid]->codec;
      scratch->decode_ns = scratch->astc_ns = scratch->etc_ns = 0;
      while (!failed.load(std::memory_order_relaxed)) {
        uint64_t job = next.fetch_add(1, std::memory_order_relaxed);
        if (job >= numJobs)
          break;
        current_job = job;
        const TileJob &t = jobs[size_t(job)];
        const Level &level = levels[t.level_index];
        auto start = std::chrono::steady_clock::now();
        if (transcode_astc4_only(file, options)) {
          if (level.offset == UINT64_MAX)
            transcode_generated_tile(file, level, *outputs[t.level_index][0], t.x, t.y, t.w, t.h,
                                     *scratch, cpu, codec, options, t.level_index, mip_count);
          else
            transcode_compressed_tile(file, level, *outputs[t.level_index][0], t.x, t.y, t.w, t.h,
                                      *scratch, cpu, options, t.level_index, mip_count);
        } else if (direct_compressed_astc4_only(file, options, level)) {
          direct_compressed_tile(file, level, *outputs[t.level_index][0], t.x, t.y, t.w, t.h,
                                 *scratch, cpu, options, t.level_index, mip_count);
        } else {
          if (level.offset == UINT64_MAX) {
            unsigned delta = t.level_index - unsigned(file.levels.size()) + 1;
            decode_generated_tile(file, file.levels.back(), level, delta, t.x, t.y, t.w, t.h,
                                  *scratch, cpu.decode_color, codec,
                                  options.flip_source_block_rows);
          } else
            decode_tile(file, level, t.x, t.y, t.w, t.h, *scratch, cpu.decode_color, codec,
                        options.flip_source_block_rows);
          scratch->decode_ns += nanos(start, std::chrono::steady_clock::now());
          write_tile(file, level, outputs[t.level_index], t.x, t.y, t.w, t.h, *scratch, codec,
                     options, t.level_index, mip_count);
        }
      }
    } catch (const std::bad_alloc &) {
      failed.store(true, std::memory_order_relaxed);
      // Preserve the typed cause without allocating while handling memory pressure.
      std::lock_guard<std::mutex> lock(fail_lock);
      if (!fail)
        fail = std::current_exception();
    } catch (const std::exception &e) {
      failed.store(true, std::memory_order_relaxed);
      try {
        std::string where = "DDS output";
        if (current_job != UINT64_MAX) {
          const TileJob &t = jobs[size_t(current_job)];
          where = "DDS mip " + std::to_string(t.level_index) + " tile(" + std::to_string(t.x) +
                  "," + std::to_string(t.y) + ")";
        }
        std::lock_guard<std::mutex> lock(fail_lock);
        if (!fail)
          fail = std::make_exception_ptr(Error(where + ": " + e.what()));
      } catch (...) {
        std::lock_guard<std::mutex> lock(fail_lock);
        if (!fail)
          fail = std::current_exception();
      }
    } catch (...) {
      failed.store(true, std::memory_order_relaxed);
      std::lock_guard<std::mutex> lock(fail_lock);
      if (!fail)
        fail = std::current_exception();
    }
  };
  auto begin = std::chrono::steady_clock::now();
  if (n == 1)
    run(0);
  else {
    try {
      for (unsigned i = 0; i < n; i++)
        pool.emplace_back(run, i);
    } catch (...) {
      failed.store(true, std::memory_order_relaxed);
      for (auto &t : pool)
        t.join();
      throw;
    }
    for (auto &t : pool)
      t.join();
  }
  if (fail)
    std::rethrow_exception(fail);
  std::array<uint64_t, 3> total{};
  uint64_t direct_accept = 0, direct_fallback = 0, strict_direct = 0, strict_full = 0,
           transcode_derived = 0;
#ifdef RETEXCON_DIAGNOSTICS
  uint64_t diag_blocks = 0, diag_eligible = 0, diag_constant = 0;
  uint64_t fb_edge = 0, fb_three_color = 0, fb_alpha_binary = 0, fb_alpha_multilevel = 0;
  std::array<uint64_t, 2048> mode_hist{};
  std::vector<DiagRow> diag_rows;
#endif
  for (unsigned i = 0; i < n; i++) {
    const auto &s = workers[i]->scratch;
    total[0] += s.decode_ns;
    total[1] += s.astc_ns;
    total[2] += s.etc_ns;
    direct_accept += s.direct_accept;
    direct_fallback += s.direct_fallback;
    strict_direct += s.strict_direct;
    strict_full += s.strict_full;
    transcode_derived += s.transcode_derived;
#ifdef RETEXCON_DIAGNOSTICS
    diag_blocks += s.diag_blocks;
    diag_eligible += s.diag_eligible;
    diag_constant += s.diag_constant;
    fb_edge += s.fb_edge;
    fb_three_color += s.fb_three_color;
    fb_alpha_binary += s.fb_alpha_binary;
    fb_alpha_multilevel += s.fb_alpha_multilevel;
    for (size_t mode = 0; mode < mode_hist.size(); mode++)
      mode_hist[mode] += s.mode_hist[mode];
    diag_rows.insert(diag_rows.end(), s.diag_rows.begin(), s.diag_rows.end());
#endif
  }
  auto sec = [](uint64_t v) { return double(v) / 1.e9; };
  std::cerr << "  tiles=" << numJobs << " workers=" << n
            << " wall=" << sec(nanos(begin, std::chrono::steady_clock::now()))
            << "s CPU-stage totals: decode=" << sec(total[0]) << "s astc=" << sec(total[1])
            << "s etc=" << sec(total[2]) << "s\n";
  const uint64_t direct_total =
      direct_accept + direct_fallback + strict_direct + strict_full + transcode_derived;
  if (direct_total)
    std::cerr << "  direct compressed: accepted=" << direct_accept
              << " fallback=" << direct_fallback << " ("
              << (100.0 * double(direct_accept) / double(direct_total)) << "%)"
              << " strict direct=" << strict_direct << " full=" << strict_full
              << " policy=" << (strict_direct || strict_full ? "strict" : "direct") << "\n";
  if (transcode_derived)
    std::cerr << "  transcode lossy: derived=" << transcode_derived
              << " (exact direct=" << direct_accept << ") blocks=" << direct_total << "\n";
#ifdef RETEXCON_DIAGNOSTICS
  if (diag_blocks)
    std::cerr << "  direct diagnostics: blocks=" << diag_blocks << " eligible=" << diag_eligible
              << " constant=" << diag_constant << " fallback edge=" << fb_edge
              << " three_color=" << fb_three_color << " alpha_binary=" << fb_alpha_binary
              << " alpha_multilevel=" << fb_alpha_multilevel << "\n";
  if (!options.diagnostics_csv.empty()) {
    std::sort(diag_rows.begin(), diag_rows.end(), [](const DiagRow &a, const DiagRow &b) {
      if (a.mip != b.mip)
        return a.mip < b.mip;
      if (a.by != b.by)
        return a.by < b.by;
      return a.bx < b.bx;
    });
    std::ofstream out(options.diagnostics_csv, std::ios::binary);
    if (!out)
      throw Error("cannot open diagnostics csv: " + options.diagnostics_csv.string());
    out << "asset,mip,bx,by,source_codec,path,astc_mode,rgb_sse,alpha_sse,coverage_mismatch,"
           "full_rgb_sse,full_alpha_sse,elapsed_ns,fallback_reason\n";
    for (const auto &row : diag_rows)
      out << row.line << "\n";
    std::cerr << "  diagnostics csv: " << diag_rows.size() << " rows -> "
              << options.diagnostics_csv.string() << "\n";
  }
#endif
}
} // anonymous namespace

int convert(const Options &opt) {
  if (!opt.target_mask || (opt.target_mask & ~((1u << format_count) - 1)))
    throw Error("target_mask must select one or more supported formats");
  if (!opt.write_files && !opt.on_tile)
    throw Error("streaming requires on_tile callback");
#ifndef RETEXCON_DIAGNOSTICS
  if (!opt.diagnostics_csv.empty())
    throw Error("diagnostics_csv requires a build configured with RETEXCON_DIAGNOSTICS=ON");
#endif
  auto file = opt.input_data ? DDS(opt.input_data, opt.input_size, opt.source_astc)
                             : DDS(opt.input, opt.source_astc);
  if (opt.flip_source_block_rows && !opt.source_astc)
    throw Error("--flip-source-block-rows requires an explicit ASTC source override");
#ifdef RETEXCON_ASTC_REQUIRES_NEON
  choose_cpu("neon");
#endif
  CpuDispatch cpu = choose_cpu(opt.cpu);
  unsigned available = std::max(1u, std::thread::hardware_concurrency());
#ifdef RETEXCON_ARM_ASTC
  // Arm encoder is optional; its private contexts still need a conservative reservation.
  unsigned reservation_mib = opt.astc_backend == AstcBackend::Arm
                                 ? ((opt.target_mask & 0xfu) ? 192 : (opt.source_astc ? 64 : 2))
                                 : 2;
#else
  // Native codec staging plus bounded generated-mip accumulators uses under
  // 650KiB per worker; reserve 2MiB for stack/runtime overhead.
  unsigned reservation_mib = 2;
#endif
  unsigned limit = std::max(1u, opt.memory_mib / reservation_mib);
  unsigned threads = opt.threads ? opt.threads : std::min(available, limit);
  if (opt.threads && opt.threads > limit)
    throw Error("--threads exceeds --memory-mib reservation budget");
  std::cerr << "Input: " << opt.input.string() << " source=" << int(file.codec)
            << " source_levels=" << file.levels.size()
            << " ASTC=" << astc_backend_name(opt.astc_backend) << " BC decoder=" << cpu.name
            << " threads=" << threads << " memory cap=" << opt.memory_mib << "MiB\n";
  std::vector<Level> selected_levels;
  if (opt.all_mips) {
    selected_levels = file.levels;
    uint32_t w = selected_levels.back().w, h = selected_levels.back().h;
    while (w > 1 || h > 1) {
      w = std::max(1u, w / 2);
      h = std::max(1u, h / 2);
      selected_levels.push_back({w, h, 0, UINT64_MAX, 0});
    }
  } else
    selected_levels.push_back(file.levels.front());
  unsigned count = unsigned(selected_levels.size());
  std::cerr << "Mip levels emitted=" << count
            << " (generated=" << count - (opt.all_mips ? file.levels.size() : 1) << ")\n";
  fs::path dir = opt.output_dir;
  if (fs::exists(dir) && !fs::is_directory(dir))
    throw Error("output path exists but is not a directory");
  // Reserve first: all pointer references remain stable through the full mip chain.
  std::vector<Output> all;
  all.reserve(size_t(count) * 4 + 3);
  std::vector<std::array<size_t, format_count>> indices(count);
  for (auto &ids : indices)
    ids.fill(SIZE_MAX);
  const std::string stem = opt.input.stem().string();
  // Preflight: one native ASTC file per mip/footprint.
  for (unsigned lev = 0; lev < count; lev++)
    for (unsigned fmt = 0; fmt < 4; fmt++) {
      if (!(opt.target_mask & (1u << fmt)))
        continue;
      const auto &l = selected_levels[lev];
      const auto &f = formats[fmt];
      Output o;
      o.spec = f;
      o.top_w = l.w;
      o.top_h = l.h;
      std::string name = stem;
      if (count > 1) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), ".m%02u", lev);
        name += buf;
      }
      o.final = dir / (name + "." + f.suffix);
      uint64_t bytes = mul64(mul64(ceildiv(l.w, f.block), ceildiv(l.h, f.block), "ASTC blocks"), 16,
                             "ASTC payload");
      o.payloads.assign(count, 0);
      o.payloads[lev] = 16;
      o.images.assign(count, 0);
      o.size = add64(16, bytes, "ASTC file length");
      if (o.size > INT64_MAX)
        throw Error(o.final.string() + ": file offset overflow");
      if (opt.write_files && fs::exists(o.final) && !opt.force)
        throw Error(o.final.string() + " exists (use --force)");
      indices[lev][fmt] = all.size();
      all.push_back(std::move(o));
    }
  // ETC KTX1 is unified: one file per format contains all selected mips, with
  // each level's imageSize DWORD followed by its compressed bytes (largest first).
  for (unsigned fmt = 4; fmt < format_count; fmt++) {
    if (!(opt.target_mask & (1u << fmt)))
      continue;
    const auto &f = formats[fmt];
    Output o;
    o.spec = f;
    o.header_levels = count;
    o.top_w = selected_levels[0].w;
    o.top_h = selected_levels[0].h;
    o.final = dir / (stem + "." + f.suffix);
    o.payloads.resize(count);
    o.images.resize(count);
    uint64_t cursor = 92;
    for (unsigned lev = 0; lev < count; lev++) {
      const auto &l = selected_levels[lev];
      uint64_t sz =
          mul64(mul64(ceildiv(l.w, 4), ceildiv(l.h, 4), "ETC blocks"), f.bytes, "ETC imageSize");
      if (sz > UINT32_MAX)
        throw Error(o.final.string() + ": mip " + std::to_string(lev) +
                    " KTX imageSize exceeds UINT32_MAX");
      o.images[lev] = uint32_t(sz);
      o.payloads[lev] = add64(cursor, 4, "KTX imageSize field");
      cursor = add64(o.payloads[lev], sz, "KTX mip level bytes");
      cursor = add64(cursor, (4 - cursor % 4) % 4, "KTX mip padding");
    }
    o.size = cursor;
    if (o.size > INT64_MAX)
      throw Error(o.final.string() + ": file offset overflow");
    if (opt.write_files && fs::exists(o.final) && !opt.force)
      throw Error(o.final.string() + " exists (use --force)");
    for (unsigned lev = 0; lev < count; lev++)
      indices[lev][fmt] = all.size();
    all.push_back(std::move(o));
  }
  AstcShared shared(opt.quality, opt.source_astc, opt.target_mask, opt.astc_backend);
  std::vector<std::unique_ptr<Worker>> workers;
  if (opt.write_files)
    fs::create_directories(dir);
  try {
    if (opt.write_files)
      for (auto &o : all) {
        int fd = -1;
        for (unsigned attempt = 0; attempt < 256; attempt++) {
          fs::path candidate = o.final.string() + ".tmp." + std::to_string(::getpid()) + "." +
                               std::to_string(attempt);
          fd = ::open(candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
          if (fd >= 0) {
            o.temp = std::move(candidate);
            break;
          }
          if (errno != EEXIST)
            throw Error("cannot create staging file " + candidate.string() + ": " +
                        std::strerror(errno));
        }
        if (fd < 0)
          throw Error("too many staging filename collisions");
        o.fd = fd;
        allocate_file(fd, o.size, o.temp.string());
        auto hdr = header(o.spec, o.top_w, o.top_h, o.header_levels);
        write_exact(fd, hdr.data(), hdr.size(), 0, o.temp.string());
        if (o.spec.etc1 || o.spec.etc2) {
          for (unsigned lev = 0; lev < count; lev++) {
            Byte size[4];
            put32(size, o.images[lev]);
            write_exact(fd, size, 4, o.payloads[lev] - 4, o.temp.string());
          }
        }
      }
    std::vector<std::array<Output *, format_count>> level_outputs(count);
    for (unsigned lev = 0; lev < count; lev++) {
      const auto &l = selected_levels[lev];
      for (unsigned j = 0; j < format_count; j++)
        if (indices[lev][j] != SIZE_MAX)
          level_outputs[lev][j] = &all[indices[lev][j]];
      std::cerr << "DDS mip " << lev << " (" << l.w << "x" << l.h << ")\n";
    }
    process_all_levels(file, selected_levels, level_outputs, threads, cpu, opt, shared, count,
                       workers);
    if (opt.write_files)
      for (auto &o : all) {
        if (::fsync(o.fd) < 0)
          throw Error("fsync failed: " + o.temp.string());
        o.close_checked();
      }
  } catch (...) {
    cleanup(all);
    throw;
  }
  std::vector<std::string> published;
  try {
    if (opt.write_files)
      for (auto &o : all) {
        fs::rename(o.temp, o.final);
        published.push_back(o.final.string());
        o.temp.clear();
      }
  } catch (const std::exception &e) {
    cleanup(all);
    std::string names;
    for (const auto &n : published)
      names += "\n  " + n;
    throw Error(std::string("final publication failed: ") + e.what() +
                "\nAlready published:" + names);
  }
  struct rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage) == 0)
    std::cerr << "Peak process RSS (platform units): " << usage.ru_maxrss << "\n";
  uint64_t output_bytes = 0;
  for (const auto &o : all)
    output_bytes += o.size;
  std::cerr << "Output bytes=" << output_bytes << "\n";
  if (opt.write_files)
    std::cerr << "Published " << published.size() << " files.\n";
  return 0;
}
} // namespace rtc

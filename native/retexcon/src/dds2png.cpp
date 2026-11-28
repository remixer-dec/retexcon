// DDS -> PNG wrapper for ReTexCon v0.2.
// Reads the original source pixel data. Does NOT re-encode to ASTC/ETC.
// Single-file top-level conversion by default; --mip selects an existing level.
#include "dds.hpp"
#include "astc.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <unistd.h> // getpid on macOS/Linux

namespace fs = std::filesystem;
using rtc::Byte;

namespace {

[[noreturn]] void usage() {
  std::cerr << "Usage: dds2png INPUT.dds [OUTPUT.png] [options]\n"
               "Options:\n"
               "  --mip N                    Existing source mip level (default 0)\n"
               "  --input-codec astc-4x4|astc-6x6|astc-8x8|astc-10x10\n"
               "                             Override a disguised DXT5/ASTC source\n"
               "  --flip-source-block-rows   Repair block-local ASTC row reversal\n"
               "  --backend native|arm       ASTC decoder (default native)\n"
               "  --force                    Overwrite output if it exists\n";
  std::exit(2);
}

void be32(Byte *out, uint32_t n) {
  out[0] = Byte(n >> 24);
  out[1] = Byte(n >> 16);
  out[2] = Byte(n >> 8);
  out[3] = Byte(n);
}

class PngWriter {
  std::ofstream file_;
  z_stream compressor_{};
  bool initialized_ = false;
  std::array<Byte, 65536> buffer_{};

  void write(const void *ptr, size_t n) {
    file_.write(static_cast<const char *>(ptr), std::streamsize(n));
    if (!file_)
      throw std::runtime_error("PNG write failed");
  }

  void chunk(const char type[4], const Byte *bytes, size_t n) {
    if (n > UINT32_MAX)
      throw std::runtime_error("oversized PNG chunk");
    Byte length[4], crc_bytes[4];
    be32(length, uint32_t(n));
    write(length, 4);
    write(type, 4);
    if (n)
      write(bytes, n);
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, reinterpret_cast<const Bytef *>(type), 4);
    if (n)
      crc = crc32(crc, bytes, uInt(n));
    be32(crc_bytes, uint32_t(crc));
    write(crc_bytes, 4);
  }

  int compress(int mode) {
    compressor_.next_out = buffer_.data();
    compressor_.avail_out = uInt(buffer_.size());
    int status = deflate(&compressor_, mode);
    if (status != Z_OK && status != Z_STREAM_END)
      throw std::runtime_error("zlib compression failed");
    size_t emitted = buffer_.size() - compressor_.avail_out;
    if (emitted)
      chunk("IDAT", buffer_.data(), emitted);
    return status;
  }

public:
  PngWriter(const fs::path &path, uint32_t width, uint32_t height)
      : file_(path, std::ios::binary | std::ios::trunc) {
    if (!file_)
      throw std::runtime_error("cannot create output: " + path.string());
    static constexpr Byte sig[] = {137, 80, 78, 71, 13, 10, 26, 10};
    write(sig, sizeof(sig));
    Byte header[13]{};
    be32(header, width);
    be32(header + 4, height);
    header[8] = 8; // eight bits per channel
    header[9] = 6; // RGBA (preserve alpha)
    chunk("IHDR", header, sizeof(header));
    if (deflateInit(&compressor_, Z_DEFAULT_COMPRESSION) != Z_OK)
      throw std::runtime_error("cannot initialize zlib");
    initialized_ = true;
  }

  ~PngWriter() {
    if (initialized_)
      deflateEnd(&compressor_);
  }

  void row(const Byte *rgba, uint32_t width) {
    // PNG filter byte 0 = raw pixels, no gamma or color transformations.
    Byte filter = 0;
    feed(&filter, 1);
    feed(rgba, size_t(width) * 4);
  }

  void feed(const Byte *data, size_t n) {
    if (n > UINT32_MAX)
      throw std::runtime_error("PNG row too wide");
    compressor_.next_in = const_cast<Bytef *>(data);
    compressor_.avail_in = uInt(n);
    while (compressor_.avail_in)
      compress(Z_NO_FLUSH);
  }

  void finish() {
    compressor_.next_in = Z_NULL;
    compressor_.avail_in = 0;
    while (compress(Z_FINISH) != Z_STREAM_END) {
    }
    chunk("IEND", nullptr, 0);
    file_.flush();
    if (!file_)
      throw std::runtime_error("PNG flush failed");
  }
};

bool source_astc(rtc::SourceCodec c) {
  return c == rtc::SourceCodec::ASTC4 || c == rtc::SourceCodec::ASTC6 ||
         c == rtc::SourceCodec::ASTC8 || c == rtc::SourceCodec::ASTC10;
}

void convert(const fs::path &input, const fs::path &output, unsigned mip, int astc_override,
             bool flip, rtc::AstcBackend backend) {
  rtc::DDS source(input, astc_override); // validates DDS header and payload sizes
  if (mip >= source.levels.size())
    throw std::runtime_error("mip not found (only existing DDS mipmaps are supported)");
  const auto &level = source.levels[mip];
  const unsigned footprint = unsigned(rtc::source_footprint(source.codec));

  // Only create the ASTC decoder for the explicit legacy-ASTC path.
  std::unique_ptr<rtc::AstcShared> shared;
  std::unique_ptr<rtc::AstcWorker> worker;
  if (source_astc(source.codec)) {
    shared = std::make_unique<rtc::AstcShared>(rtc::Quality::Fast, int(footprint), 0, backend);
    worker = std::make_unique<rtc::AstcWorker>(*shared);
  }

  // Working set: <= 10 rows of width*RGBA. No image-wide pixel buffer.
  const uint64_t scanline_bytes = uint64_t(level.w) * 4;
  if (scanline_bytes > SIZE_MAX / footprint || scanline_bytes > UINT32_MAX)
    throw std::runtime_error("source image is too wide to buffer safely");
  std::vector<Byte> band(size_t(scanline_bytes * footprint));
  PngWriter png(output, level.w, level.h);
  for (uint32_t by = 0; by < rtc::ceildiv(level.h, footprint); ++by) {
    std::fill(band.begin(), band.end(), 0);
    for (uint32_t bx = 0; bx < rtc::ceildiv(level.w, footprint); ++bx) {
      rtc::Pixel block[100]{};
      rtc::decode_source_block(source, level, bx, by, block, rtc::decode_bc_color_scalar,
                               worker.get(), flip);
      for (unsigned yy = 0; yy < footprint; ++yy) {
        if (uint64_t(by) * footprint + yy >= level.h)
          break;
        for (unsigned xx = 0; xx < footprint; ++xx) {
          if (uint64_t(bx) * footprint + xx >= level.w)
            break;
          const auto &pixel = block[yy * footprint + xx];
          const size_t i = size_t((uint64_t(yy) * level.w + uint64_t(bx) * footprint + xx) * 4);
          band[i + 0] = pixel.r;
          band[i + 1] = pixel.g;
          band[i + 2] = pixel.b;
          band[i + 3] = pixel.a;
        }
      }
    }
    for (unsigned yy = 0; yy < footprint; ++yy) {
      if (uint64_t(by) * footprint + yy >= level.h)
        break;
      png.row(band.data() + size_t(yy) * size_t(scanline_bytes), level.w);
    }
  }
  png.finish();
  std::cout << "Decoded " << level.w << "x" << level.h << " (mip " << mip
            << ", RGBA8, no resize)\n";
}

} // namespace

int main(int argc, char **argv) {
  try {
    if (argc < 2)
      usage();
    fs::path input, output;
    unsigned mip = 0;
    int astc = 0;
    bool flip = false, force = false;
    rtc::AstcBackend backend = rtc::AstcBackend::Native;
    for (int i = 1; i < argc; ++i) {
      std::string arg = argv[i];
      if (arg == "--help" || arg == "-h")
        usage();
      if (arg == "--mip" && i + 1 < argc) {
        const std::string value = argv[++i];
        size_t consumed = 0;
        unsigned long parsed = std::stoul(value, &consumed);
        if (consumed != value.size() || parsed > UINT32_MAX)
          usage();
        mip = unsigned(parsed);
      } else if (arg == "--input-codec" && i + 1 < argc) {
        std::string value = argv[++i];
        if (value == "astc-4x4")
          astc = 4;
        else if (value == "astc-6x6")
          astc = 6;
        else if (value == "astc-8x8")
          astc = 8;
        else if (value == "astc-10x10")
          astc = 10;
        else
          usage();
      } else if (arg == "--backend" && i + 1 < argc) {
        std::string value = argv[++i];
        if (value == "native")
          backend = rtc::AstcBackend::Native;
        else if (value == "arm")
          backend = rtc::AstcBackend::Arm;
        else
          usage();
      } else if (arg == "--flip-source-block-rows")
        flip = true;
      else if (arg == "--force")
        force = true;
      else if (arg.rfind("-", 0) == 0)
        usage();
      else if (input.empty())
        input = arg;
      else if (output.empty())
        output = arg;
      else
        usage();
    }
    if (input.empty())
      usage();
    if (output.empty()) {
      output = input;
      output.replace_extension(".png");
    }
    if (flip && !astc)
      throw std::runtime_error("flip only applies to explicit ASTC override");
    if (fs::absolute(input) == fs::absolute(output))
      throw std::runtime_error("input and output cannot be the same path");
    if (!force && fs::exists(output))
      throw std::runtime_error("output already exists; use --force to replace it");
    // Write to a temporary file in the same directory so errors never leave a
    // partially converted PNG at the requested destination.
    fs::path temp = output.string() + ".partial." + std::to_string(::getpid());
    if (fs::exists(temp))
      throw std::runtime_error("temporary output already exists: " + temp.string());
    try {
      convert(input, temp, mip, astc, flip, backend);
      fs::rename(temp, output);
    } catch (...) {
      std::error_code ignored;
      fs::remove(temp, ignored);
      throw;
    }
    std::cout << "Wrote " << output << "\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << "dds2png: " << e.what() << "\n";
    return 1;
  }
}

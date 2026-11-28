#include "dds.hpp"
#ifdef MBT_NATIVE_MEMORY
#include "textures/texture_native_internal.h"
#endif
#include "astc.hpp"
#include "png.hpp"
#include <cstring>
#include <fstream>
#include <system_error>
#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
namespace rtc {
MappedFile::MappedFile(const std::filesystem::path &path) {
#if defined(__unix__) || defined(__APPLE__)
  int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    throw Error("cannot open input: " + path.string());
  struct stat st{};
  if (::fstat(fd, &st) < 0 || st.st_size < 0) {
    ::close(fd);
    throw Error("cannot stat input");
  }
  if (uint64_t(st.st_size) > SIZE_MAX) {
    ::close(fd);
    throw Error("input too large to map");
  }
  size_ = size_t(st.st_size);
  if (size_) {
#ifdef MBT_NATIVE_MEMORY
    void *map;
    try {
      map = mbt_native::map(size_, PROT_READ, MAP_PRIVATE, fd, 0);
    } catch (...) {
      ::close(fd);
      throw;
    }
#else
    void *map = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
#endif
    if (map != MAP_FAILED) {
      ptr_ = static_cast<const Byte *>(map);
      mapped_ = true;
    }
  }
  ::close(fd);
  if (mapped_ || !size_)
    return;
#else
  std::error_code ec;
  auto n = std::filesystem::file_size(path, ec);
  if (ec || n > SIZE_MAX)
    throw Error("cannot stat input: " + path.string());
  size_ = size_t(n);
#endif
  std::ifstream f(path, std::ios::binary);
  if (!f)
    throw Error("cannot read input");
  if (size_ > uint64_t(std::numeric_limits<std::streamsize>::max()))
    throw Error("input too large for buffered read fallback");
  fallback_.resize(size_);
  if (size_ && !f.read(reinterpret_cast<char *>(fallback_.data()), size_))
    throw Error("cannot read complete input");
  ptr_ = fallback_.data();
}

MappedFile::~MappedFile() {
#if defined(__unix__) || defined(__APPLE__)
  if (mapped_) {
#ifdef MBT_NATIVE_MEMORY
    mbt_native::unmap(const_cast<Byte *>(ptr_), size_);
#else
    ::munmap(const_cast<Byte *>(ptr_), size_);
#endif
  }
#endif
}

static int maskbyte(uint32_t m, int bytes) {
  for (int i = 0; i < bytes; i++)
    if (m == (0xffu << (8 * i)))
      return i;
  return -1;
}

// One masked channel of an uncompressed pixel, scaled to 8 bits.
static Byte channel(uint32_t pixel, uint32_t mask) {
  int shift = 0;
  while (!((mask >> shift) & 1u))
    ++shift;
  const uint64_t top = mask >> shift, value = (pixel & mask) >> shift;
  return Byte((value * 255u + top / 2) / top);
}

static bool contiguous(uint32_t mask) {
  if (!mask)
    return true;
  while (!(mask & 1u))
    mask >>= 1;
  return (uint64_t(mask) & (uint64_t(mask) + 1)) == 0;
}

// Any other uncompressed layout the masks describe (luminance L8/L16/A4L4/A8L8,
// alpha A8, 16-bit RGB, 10-bit channels...) is expanded to tight RGBA8, as PNG
// input is. Luminance fills red, green and blue, as D3D samples it; channels
// without a mask read 0, alpha without one 255.
static std::vector<Byte> expand_masked(const Byte *p, std::vector<Level> &levels, uint32_t bytes,
                                       const uint32_t (&masks)[4], bool luminance) {
  uint64_t total = 0;
  for (const Level &l : levels)
    total = add64(total, mul64(mul64(l.w, l.h, "pixels"), 4, "RGBA bytes"), "RGBA bytes");
  if (total > SIZE_MAX)
    throw Error("DDS expanded size too large");
  std::vector<Byte> out(static_cast<size_t>(total));
  uint64_t at = 0;
  for (Level &l : levels) {
    Byte *dst = out.data() + at;
    for (uint32_t y = 0; y < l.h; y++) {
      const Byte *row = p + l.offset + uint64_t(y) * l.pitch;
      for (uint32_t x = 0; x < l.w; x++, dst += 4) {
        uint32_t v = 0;
        for (uint32_t k = 0; k < bytes; k++)
          v |= uint32_t(row[uint64_t(x) * bytes + k]) << (8 * k);
        dst[0] = masks[0] ? channel(v, masks[0]) : Byte(0);
        dst[1] = luminance ? dst[0] : masks[1] ? channel(v, masks[1]) : Byte(0);
        dst[2] = luminance ? dst[0] : masks[2] ? channel(v, masks[2]) : Byte(0);
        dst[3] = masks[3] ? channel(v, masks[3]) : Byte(255);
      }
    }
    l.pitch = l.w * 4u;
    l.offset = at;
    l.bytes = uint64_t(l.w) * l.h * 4u;
    at += l.bytes;
  }
  return out;
}

static uint64_t size_for(uint32_t w, uint32_t h, SourceCodec codec, uint32_t pitch) {
  if (codec == SourceCodec::RGB24 || codec == SourceCodec::RGBA32)
    return mul64(pitch, h, "uncompressed level byte count");
  uint32_t b = (codec == SourceCodec::BC1) ? 8u : 16u;
  int fp = source_footprint(codec);
  return mul64(mul64(ceildiv(w, fp), ceildiv(h, fp), "block count"), b, "block bytes");
}

int source_footprint(SourceCodec c) {
  switch (c) {
  case SourceCodec::ASTC6:
    return 6;
  case SourceCodec::ASTC8:
    return 8;
  case SourceCodec::ASTC10:
    return 10;
  default:
    return 4;
  }
}

DDS::DDS(const std::filesystem::path &path, int astc_override) : data(path) {
  parse(astc_override);
}

DDS::DDS(const Byte *bytes, size_t size, int astc_override) : data(bytes, size) {
  parse(astc_override);
}

void DDS::parse(int astc_override) {
  const Byte *p = data.data();
  const uint64_t n = data.size();
  if (is_png(p, size_t(n))) {
    if (astc_override)
      throw Error("--input-codec ASTC override requires DDS input");
    PngImage image = decode_png(p, size_t(n));
    codec = SourceCodec::RGBA32;
    rbyte = 0;
    gbyte = 1;
    bbyte = 2;
    abyte = 3;
    levels.push_back({image.width, image.height, image.width * 4u, 0, image.rgba.size()});
    decoded = std::move(image.rgba);
    return;
  }
  if (n >= 2 && p[0] == 'B' && p[1] == 'M')
    throw Error("BMP input is unsupported");
  if (n >= 3 && p[0] == 0xff && p[1] == 0xd8 && p[2] == 0xff)
    throw Error("JPEG input is unsupported");
  if (n < 128 || std::memcmp(p, "DDS ", 4) != 0)
    throw Error("input magic is neither DDS nor a supported PNG image");
  if (u32(p + 4) != 124 || u32(p + 76) != 32)
    throw Error("DDS header size at offset 4 or pixel format size at offset 76");
  uint32_t flags = u32(p + 8), h = u32(p + 12), w = u32(p + 16), pitchTop = u32(p + 20);
  uint32_t depth = u32(p + 24), mips = u32(p + 28), pf = u32(p + 80), fourcc = u32(p + 84),
           bits = u32(p + 88);
  uint32_t caps = u32(p + 108), caps2 = u32(p + 112);
  if ((flags & 0x1007u) != 0x1007u || !(caps & 0x1000u))
    throw Error("DDS missing mandatory flags or DDSCAPS_TEXTURE at offset 8/108");
  if (!w || !h || w > 0xffffff || h > 0xffffff)
    throw Error("DDS width/height outside ASTC 24-bit range at offset 12/16");
  // A "volume" one slice deep is a 2D texture: some exporters set DDSD_DEPTH and
  // DDSCAPS2_VOLUME with depth 1 (Gekokujo's face maps), and D3D/the game load those as 2D.
  if (depth > 1 || (caps2 & (0x200u | 0xfc00u)))
    throw Error("DDS cubemap/volume unsupported at offset 24/112");
  bool expand = false, luminance = false;
  uint32_t masks[4]{};
  if ((pf & 4u) != 0) {
    if (fourcc == 0x30315844u)
      throw Error("DDS DX10 header/arrays not supported; payload begins at 148");
    if (fourcc == 0x31545844u)
      codec = SourceCodec::BC1;
    else if (fourcc == 0x33545844u)
      codec = SourceCodec::BC2;
    else if (fourcc == 0x35545844u)
      codec = SourceCodec::BC3;
    else
      throw Error("DDS unsupported FourCC at byte 84");
  } else if ((pf & (0x40u | 0x20000u | 0x2u)) != 0 &&
             (bits == 8 || bits == 16 || bits == 24 || bits == 32)) {
    // DDPF_RGB, DDPF_LUMINANCE (colour mask at 92) or DDPF_ALPHA; the alpha
    // mask counts only with DDPF_ALPHAPIXELS or DDPF_ALPHA (X8R8G8B8 may fill it).
    luminance = (pf & 0x20000u) != 0;
    const bool rgb = (pf & 0x40u) != 0 && !luminance;
    masks[0] = (rgb || luminance) ? u32(p + 92) : 0;
    masks[1] = rgb ? u32(p + 96) : 0;
    masks[2] = rgb ? u32(p + 100) : 0;
    masks[3] = (pf & 3u) ? u32(p + 104) : 0;
    const uint64_t limit = bits == 32 ? 0xffffffffull : (1ull << bits) - 1;
    uint32_t seen = 0;
    for (uint32_t m : masks) {
      if (m > limit || !contiguous(m) || (seen & m))
        throw Error("DDS overlapping, split or oversized channel masks at offset 92");
      seen |= m;
    }
    if (!seen)
      throw Error("DDS uncompressed pixel format without channel masks at offset 92");
    rbyte = maskbyte(masks[0], bits / 8);
    gbyte = maskbyte(masks[1], bits / 8);
    bbyte = maskbyte(masks[2], bits / 8);
    abyte = masks[3] ? maskbyte(masks[3], bits / 8) : -1;
    // Whole-byte RGB(A) masks are read in place; everything else is expanded.
    expand = !rgb || bits < 24 || rbyte < 0 || gbyte < 0 || bbyte < 0 || (masks[3] && abyte < 0) ||
             (bits == 24 && masks[3]);
    codec = !expand && bits == 24 ? SourceCodec::RGB24 : SourceCodec::RGBA32;
  } else
    throw Error("DDS unsupported pixel format (BC1/2/3, uncompressed RGB, luminance or alpha)");
  if (astc_override) {
    if (codec != SourceCodec::BC3)
      throw Error("--input-codec ASTC override requires legacy DXT5 declaration");
    switch (astc_override) {
    case 4:
      codec = SourceCodec::ASTC4;
      break;
    case 6:
      codec = SourceCodec::ASTC6;
      break;
    case 8:
      codec = SourceCodec::ASTC8;
      break;
    case 10:
      codec = SourceCodec::ASTC10;
      break;
    default:
      throw Error("unsupported source ASTC footprint");
    }
  }
  // Legacy exporters sometimes set DDSD_MIPMAPCOUNT but leave the count zero.
  // Like DirectXTex, treat that as one base level; payload validation still applies.
  uint32_t count = (flags & 0x20000u) && mips ? mips : 1;
  if (count > 32)
    throw Error("DDS invalid mip count at offset 28");
  uint32_t maxLevels = 1;
  for (uint32_t v = std::max(w, h); v > 1; v /= 2)
    ++maxLevels;
  if (count > maxLevels)
    throw Error("DDS mip count exceeds full mip chain");
  // DDS files in the wild use both D3D DWORD-aligned and tightly packed
  // uncompressed mip rows. Never silently shear an RGB24 image with implicit
  // DWORD pitch; prefer an exact payload fit, then standard DWORD alignment.
  const bool raw = (codec == SourceCodec::RGB24 || codec == SourceCodec::RGBA32);
  const uint32_t bpp = expand ? bits / 8 : codec == SourceCodec::RGB24 ? 3u : 4u;
  auto layout = [&](bool aligned, std::vector<Level> &result) -> uint64_t {
    uint32_t lw = w, lh = h;
    uint64_t pos = 128;
    result.clear();
    result.reserve(count);
    for (uint32_t i = 0; i < count; i++) {
      uint32_t pitch = 0;
      if (raw) {
        uint64_t tight = mul64(lw, bpp, "RGB row pitch");
        uint64_t chosen =
            (i == 0 && (flags & 8u)) ? pitchTop : (aligned ? ((tight + 3ull) & ~3ull) : tight);
        if (chosen < tight || chosen > UINT32_MAX)
          throw Error("DDS level " + std::to_string(i) + ": invalid RGB pitch");
        pitch = uint32_t(chosen);
      }
      uint64_t bytes = size_for(lw, lh, codec, pitch);
      if (pos > n || bytes > n - pos)
        return UINT64_MAX;
      result.push_back({lw, lh, pitch, pos, bytes});
      pos = add64(pos, bytes, "mip offsets");
      lw = std::max(1u, lw / 2);
      lh = std::max(1u, lh / 2);
    }
    return pos;
  };
  std::vector<Level> aligned, tight;
  uint64_t a = layout(true, aligned), t = raw ? layout(false, tight) : UINT64_MAX;
  uint64_t pos = 0;
  if (a == n || (a != UINT64_MAX && t != n)) {
    levels = std::move(aligned);
    pos = a;
  } else if (t != UINT64_MAX) {
    levels = std::move(tight);
    pos = t;
  } else if (!astc_override && !(aligned.empty() && tight.empty())) {
    // A payload cut off inside its mip chain (SOTT ships such DXT5 files: whole top level,
    // the rest partial) keeps the levels that lie wholly inside it; the missing ones are
    // generated like those of a short chain.
    levels = std::move(tight.size() > aligned.size() ? tight : aligned);
    pos = levels.back().offset + levels.back().bytes;
  } else
    throw Error("DDS truncated payload near byte 128; tried DWORD-aligned and tight mip rows");
  if (astc_override && pos != n)
    throw Error("legacy ASTC override requires exact payload size for every level");
  if (expand) {
    decoded = expand_masked(p, levels, bits / 8, masks, luminance);
    rbyte = 0;
    gbyte = 1;
    bbyte = 2;
    abyte = masks[3] ? 3 : -1;
  }
}

static Pixel unpack565(uint16_t v) {
  int r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
  return {Byte((r << 3) | (r >> 2)), Byte((g << 2) | (g >> 4)), Byte((b << 3) | (b >> 2)), 255};
}

void decode_bc_color_scalar(const Byte *p, Pixel *out, bool force4) {
  uint16_t a = u16(p), b = u16(p + 2);
  Pixel pal[4]{unpack565(a), unpack565(b), {}, {}};
  bool four = force4 || a > b;
  if (four) {
    for (int c = 0; c < 3; c++) {
      auto a0 = reinterpret_cast<Byte *>(&pal[0])[c], b0 = reinterpret_cast<Byte *>(&pal[1])[c];
      reinterpret_cast<Byte *>(&pal[2])[c] = Byte((2 * int(a0) + int(b0)) / 3);
      reinterpret_cast<Byte *>(&pal[3])[c] = Byte((int(a0) + 2 * int(b0)) / 3);
    }
    pal[2].a = pal[3].a = 255;
  } else {
    for (int c = 0; c < 3; c++)
      reinterpret_cast<Byte *>(&pal[2])[c] = Byte(
          (int(reinterpret_cast<Byte *>(&pal[0])[c]) + int(reinterpret_cast<Byte *>(&pal[1])[c])) /
          2);
    pal[2].a = 255;
    pal[3] = {0, 0, 0, 0};
  }
  uint32_t bits = u32(p + 4);
  for (int i = 0; i < 16; i++)
    out[i] = pal[(bits >> (2 * i)) & 3];
}

void decode_source_block(const DDS &file, const Level &l, uint32_t bx, uint32_t by, Pixel *dst,
                         BCColorDecoder color, void *astc_worker, bool flip_rows) {
  const auto codec = file.codec;
  if (codec == SourceCodec::RGB24 || codec == SourceCodec::RGBA32) {
    int bytes = codec == SourceCodec::RGB24 ? 3 : 4;
    for (uint32_t y = 0; y < 4; y++)
      for (uint32_t x = 0; x < 4; x++) {
        uint32_t sx = std::min(bx * 4 + x, l.w - 1), sy = std::min(by * 4 + y, l.h - 1);
        const Byte *p =
            file.source_data() + l.offset + uint64_t(sy) * l.pitch + uint64_t(bytes) * sx;
        dst[y * 4 + x] = {p[file.rbyte], p[file.gbyte], p[file.bbyte],
                          file.abyte < 0 ? Byte(255) : p[file.abyte]};
      }
    return;
  }
  int fp = source_footprint(codec);
  const Byte *ptr = file.source_data() + l.offset +
                    (uint64_t(by) * ceildiv(l.w, fp) + bx) * ((codec == SourceCodec::BC1) ? 8 : 16);
  if (codec == SourceCodec::BC1) {
    color(ptr, dst, false);
    return;
  }
  if (codec == SourceCodec::BC2) {
    color(ptr + 8, dst, true);
    for (int i = 0; i < 16; i++)
      dst[i].a = Byte(((ptr[i / 2] >> (4 * (i % 2))) & 15) * 17);
    return;
  }
  if (codec == SourceCodec::BC3) {
    color(ptr + 8, dst, true);
    Byte pal[8]{ptr[0], ptr[1], 0, 0, 0, 0, 0, 0};
    if (ptr[0] > ptr[1])
      for (int i = 2; i < 8; i++)
        pal[i] = Byte(((8 - i) * int(ptr[0]) + (i - 1) * int(ptr[1])) / 7);
    else {
      for (int i = 2; i < 6; i++)
        pal[i] = Byte(((6 - i) * int(ptr[0]) + (i - 1) * int(ptr[1])) / 5);
      pal[6] = 0;
      pal[7] = 255;
    }
    uint64_t abits = 0;
    for (int k = 0; k < 6; k++)
      abits |= uint64_t(ptr[2 + k]) << (8 * k);
    for (int i = 0; i < 16; i++)
      dst[i].a = pal[(abits >> (3 * i)) & 7];
    return;
  }
  if (!astc_worker)
    throw Error("legacy ASTC source requires a build with RETEXCON_WITH_ARM_ASTC=ON");
  astc_decode_block(astc_worker, ptr, fp, dst);
  if (flip_rows) {
    for (int y = 0; y < fp / 2; y++)
      for (int x = 0; x < fp; x++)
        std::swap(dst[y * fp + x], dst[(fp - 1 - y) * fp + x]);
  }
}

AlphaClass classify_bc_alpha(SourceCodec codec, const Byte *block, Byte *constant) {
  bool opaque = true, binary = true, same = true;
  uint8_t first = 0;
  if (codec == SourceCodec::BC2) {
    // Fully-opaque BC2 (all sixteen nibbles 15) is the common case and is
    // decided from the two words without expanding any values.
    if ((u32(block) | u32(block + 4)) == 0xFFFFFFFFu)
      return AlphaClass::Opaque;
    for (int i = 0; i < 16; i++) {
      const uint8_t value = uint8_t((((block[i / 2] >> (4 * (i % 2))) & 15)) * 17);
      if (i == 0)
        first = value;
      opaque &= (value == 255);
      binary &= (value == 0 || value == 255);
      same &= (value == first);
      if (!opaque && !binary && !same)
        return AlphaClass::Multilevel;
    }
  } else if (codec == SourceCodec::BC3) {
    Byte palette[8]{block[0], block[1], 0, 0, 0, 0, 0, 0};
    if (block[0] > block[1])
      for (int i = 2; i < 8; i++)
        palette[i] = Byte(((8 - i) * int(block[0]) + (i - 1) * int(block[1])) / 7);
    else {
      for (int i = 2; i < 6; i++)
        palette[i] = Byte(((6 - i) * int(block[0]) + (i - 1) * int(block[1])) / 5);
      palette[6] = 0;
      palette[7] = 255;
    }
    uint64_t bits = 0;
    for (int k = 0; k < 6; k++)
      bits |= uint64_t(block[2 + k]) << (8 * k);
    for (int i = 0; i < 16; i++) {
      const uint8_t value = palette[(bits >> (3 * i)) & 7u];
      if (i == 0)
        first = value;
      opaque &= (value == 255);
      binary &= (value == 0 || value == 255);
      same &= (value == first);
      if (!opaque && !binary && !same)
        return AlphaClass::Multilevel;
    }
  } else
    return AlphaClass::Multilevel;
  if (opaque)
    return AlphaClass::Opaque;
  if (same) {
    if (constant)
      *constant = first;
    return AlphaClass::Constant;
  }
  if (binary)
    return AlphaClass::Binary;
  return AlphaClass::Multilevel;
}

AlphaClass classify_pixel_alpha(const Pixel *pixels, int count) {
  AlphaPresence presence;
  for (int i = 0; i < count; i++)
    presence.add(pixels[i].a);
  if (presence.minimum == 255)
    return AlphaClass::Opaque;
  if (presence.constant())
    return AlphaClass::Constant;
  if (presence.binary())
    return AlphaClass::Binary;
  return AlphaClass::Multilevel;
}
}

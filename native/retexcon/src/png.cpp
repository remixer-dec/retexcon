#include "png.hpp"

#include <array>
#include <cstdlib>
#include <cstring>
#include <limits>

#include <zlib.h>

namespace rtc {
namespace {

constexpr std::array<Byte, 8> kSignature{137, 80, 78, 71, 13, 10, 26, 10};
constexpr uint64_t kMaximumDecodedBytes = 256ull * 1024 * 1024;

uint32_t be32(const Byte *p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | uint32_t(p[3]);
}

uint16_t be16(const Byte *p) {
  return uint16_t(uint16_t(p[0]) << 8 | p[1]);
}

int paeth(int a, int b, int c) {
  const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
  return pa <= pb && pa <= pc ? a : (pb <= pc ? b : c);
}

unsigned channels_for(unsigned color) {
  switch (color) {
  case 0:
    return 1;
  case 2:
    return 3;
  case 3:
    return 1;
  case 4:
    return 2;
  case 6:
    return 4;
  default:
    return 0;
  }
}

bool valid_depth(unsigned color, unsigned depth) {
  if (color == 0)
    return depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16;
  if (color == 3)
    return depth == 1 || depth == 2 || depth == 4 || depth == 8;
  return depth == 8 || depth == 16;
}

uint16_t sample(const Byte *row, uint64_t index, unsigned depth) {
  if (depth == 16)
    return be16(row + index * 2);
  if (depth == 8)
    return row[index];
  const unsigned per_byte = 8 / depth;
  const unsigned shift = (per_byte - 1 - unsigned(index % per_byte)) * depth;
  return uint16_t((row[index / per_byte] >> shift) & ((1u << depth) - 1));
}

Byte scale_sample(uint16_t value, unsigned depth) {
  if (depth == 16)
    return Byte(value >> 8);
  if (depth == 8)
    return Byte(value);
  return Byte((unsigned(value) * 255u) / ((1u << depth) - 1u));
}

} // namespace

bool is_png(const Byte *data, size_t size) {
  return data != nullptr && size >= kSignature.size() &&
         std::memcmp(data, kSignature.data(), kSignature.size()) == 0;
}

PngImage decode_png(const Byte *bytes, size_t size) {
  if (!is_png(bytes, size))
    throw Error("PNG signature is missing");
  uint32_t width = 0, height = 0;
  unsigned depth = 0, color = 0;
  bool have_ihdr = false, have_plte = false, have_trns = false, have_idat = false,
       have_iend = false, idat_ended = false;
  std::vector<Byte> palette, transparency, idat;
  std::array<Byte, 6> transparent_color{};
  size_t transparent_color_size = 0;
  size_t offset = kSignature.size();
  while (offset < size) {
    if (size - offset < 12)
      throw Error("PNG has a truncated chunk header");
    const uint32_t length = be32(bytes + offset);
    const Byte *type = bytes + offset + 4;
    if (uint64_t(length) + 12 > size - offset)
      throw Error("PNG chunk exceeds the input length");
    const Byte *payload = type + 4;
    const uint32_t expected_crc = be32(payload + length);
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, type, 4);
    if (length)
      crc = crc32(crc, payload, length);
    if (uint32_t(crc) != expected_crc)
      throw Error("PNG chunk CRC mismatch");
    const bool ihdr = std::memcmp(type, "IHDR", 4) == 0;
    const bool plte = std::memcmp(type, "PLTE", 4) == 0;
    const bool trns = std::memcmp(type, "tRNS", 4) == 0;
    const bool data = std::memcmp(type, "IDAT", 4) == 0;
    const bool iend = std::memcmp(type, "IEND", 4) == 0;
    if (!have_ihdr && !ihdr)
      throw Error("PNG IHDR must be the first chunk");
    if (ihdr) {
      if (have_ihdr || length != 13)
        throw Error("PNG has an invalid or duplicate IHDR");
      width = be32(payload);
      height = be32(payload + 4);
      depth = payload[8];
      color = payload[9];
      if (!width || !height)
        throw Error("PNG dimensions must be nonzero");
      if (!channels_for(color) || !valid_depth(color, depth))
        throw Error("PNG color type or bit depth is unsupported");
      if (payload[10] != 0 || payload[11] != 0)
        throw Error("PNG compression or filter method is unsupported");
      if (payload[12] != 0)
        throw Error("interlaced PNG is unsupported");
      const uint64_t decoded = mul64(mul64(width, height, "PNG pixel count"), 4, "PNG RGBA bytes");
      if (decoded > kMaximumDecodedBytes)
        throw Error("PNG expands beyond the 256 MiB safety limit");
      have_ihdr = true;
    } else if (plte) {
      if (have_plte || have_idat || length == 0 || length > 768 || length % 3)
        throw Error("PNG has an invalid PLTE");
      palette.assign(payload, payload + length);
      have_plte = true;
    } else if (trns) {
      if (have_trns || have_idat)
        throw Error("PNG has an invalid or misplaced tRNS");
      if (color == 3) {
        if (!have_plte || length > palette.size() / 3)
          throw Error("PNG palette transparency is invalid");
        transparency.assign(payload, payload + length);
      } else if (color == 0) {
        if (length != 2)
          throw Error("PNG grayscale transparency is invalid");
        std::memcpy(transparent_color.data(), payload, 2);
        transparent_color_size = 2;
      } else if (color == 2) {
        if (length != 6)
          throw Error("PNG RGB transparency is invalid");
        std::memcpy(transparent_color.data(), payload, 6);
        transparent_color_size = 6;
      } else
        throw Error("PNG tRNS is not valid for an alpha color type");
      have_trns = true;
    } else if (data) {
      if (idat_ended)
        throw Error("PNG IDAT chunks must be consecutive");
      if (color == 3 && !have_plte)
        throw Error("indexed PNG is missing PLTE");
      if (length > size - idat.size())
        throw Error("PNG compressed data size overflow");
      idat.insert(idat.end(), payload, payload + length);
      have_idat = true;
    } else if (iend) {
      if (length != 0 || !have_idat)
        throw Error("PNG has an invalid IEND");
      have_iend = true;
      offset += 12;
      break;
    } else {
      if (have_idat)
        idat_ended = true;
      // Unknown critical chunks use an uppercase first type byte.
      if ((type[0] & 0x20) == 0)
        throw Error("PNG contains an unsupported critical chunk");
    }
    if (have_idat && !data)
      idat_ended = true;
    offset += size_t(length) + 12;
  }
  if (!have_iend || offset != size)
    throw Error("PNG is missing IEND or has trailing data");

  const unsigned channels = channels_for(color);
  const uint64_t row_bits = mul64(mul64(width, channels, "PNG row samples"), depth, "PNG row bits");
  const uint64_t row_bytes64 = (row_bits + 7) / 8;
  const uint64_t inflated_size64 =
      mul64(height, add64(row_bytes64, 1, "PNG filtered row"), "PNG filtered image");
  if (row_bytes64 > SIZE_MAX || inflated_size64 > SIZE_MAX ||
      inflated_size64 > kMaximumDecodedBytes)
    throw Error("PNG scanlines exceed the 256 MiB safety limit");
  if (idat.empty() || idat.size() > std::numeric_limits<uInt>::max() ||
      inflated_size64 > std::numeric_limits<uInt>::max())
    throw Error("PNG compressed stream is too large for zlib");
  const size_t row_bytes = size_t(row_bytes64), inflated_size = size_t(inflated_size64);
  std::vector<Byte> inflated(inflated_size), rows(size_t(row_bytes64 * height));
  z_stream stream{};
  stream.next_in = idat.data();
  stream.avail_in = uInt(idat.size());
  stream.next_out = inflated.data();
  stream.avail_out = uInt(inflated.size());
  if (inflateInit(&stream) != Z_OK)
    throw Error("cannot initialize PNG decompression");
  const int result = inflate(&stream, Z_FINISH);
  const bool exact = result == Z_STREAM_END && stream.avail_in == 0 && stream.avail_out == 0;
  inflateEnd(&stream);
  if (!exact)
    throw Error("PNG compressed stream is corrupt or has an unexpected size");

  const size_t filter_bytes = std::max<size_t>(1, (channels * depth + 7) / 8);
  for (uint32_t y = 0; y < height; y++) {
    const Byte filter = inflated[size_t(y) * (row_bytes + 1)];
    if (filter > 4)
      throw Error("PNG scanline uses an invalid filter");
    const Byte *encoded = inflated.data() + size_t(y) * (row_bytes + 1) + 1;
    Byte *row = rows.data() + size_t(y) * row_bytes;
    const Byte *previous = y ? row - row_bytes : nullptr;
    for (size_t x = 0; x < row_bytes; x++) {
      const int left = x >= filter_bytes ? row[x - filter_bytes] : 0;
      const int up = previous ? previous[x] : 0;
      const int upper_left = previous && x >= filter_bytes ? previous[x - filter_bytes] : 0;
      int predictor = 0;
      if (filter == 1)
        predictor = left;
      else if (filter == 2)
        predictor = up;
      else if (filter == 3)
        predictor = (left + up) / 2;
      else if (filter == 4)
        predictor = paeth(left, up, upper_left);
      row[x] = Byte(unsigned(encoded[x] + predictor) & 255u);
    }
  }

  PngImage image;
  image.width = width;
  image.height = height;
  image.rgba.resize(size_t(uint64_t(width) * height * 4));
  for (uint32_t y = 0; y < height; y++) {
    const Byte *row = rows.data() + size_t(y) * row_bytes;
    for (uint32_t x = 0; x < width; x++) {
      Byte *out = image.rgba.data() + (uint64_t(y) * width + x) * 4;
      if (color == 0) {
        const uint16_t grey = sample(row, x, depth);
        const Byte g = scale_sample(grey, depth);
        out[0] = out[1] = out[2] = g;
        out[3] = transparent_color_size && grey == be16(transparent_color.data()) ? 0 : 255;
      } else if (color == 2) {
        const uint16_t r = sample(row, uint64_t(x) * 3, depth),
                       g = sample(row, uint64_t(x) * 3 + 1, depth),
                       b = sample(row, uint64_t(x) * 3 + 2, depth);
        out[0] = scale_sample(r, depth);
        out[1] = scale_sample(g, depth);
        out[2] = scale_sample(b, depth);
        out[3] = transparent_color_size && r == be16(transparent_color.data()) &&
                         g == be16(transparent_color.data() + 2) &&
                         b == be16(transparent_color.data() + 4)
                     ? 0
                     : 255;
      } else if (color == 3) {
        const uint16_t index = sample(row, x, depth);
        if (size_t(index) * 3 + 2 >= palette.size())
          throw Error("PNG pixel references a missing palette entry");
        out[0] = palette[index * 3];
        out[1] = palette[index * 3 + 1];
        out[2] = palette[index * 3 + 2];
        out[3] = index < transparency.size() ? transparency[index] : 255;
      } else if (color == 4) {
        const Byte g = scale_sample(sample(row, uint64_t(x) * 2, depth), depth);
        out[0] = out[1] = out[2] = g;
        out[3] = scale_sample(sample(row, uint64_t(x) * 2 + 1, depth), depth);
      } else {
        for (unsigned channel = 0; channel < 4; channel++)
          out[channel] = scale_sample(sample(row, uint64_t(x) * 4 + channel, depth), depth);
      }
    }
  }
  return image;
}

} // namespace rtc

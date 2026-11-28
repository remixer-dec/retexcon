#pragma once

#include "common.hpp"

namespace rtc {

struct PngImage {
  uint32_t width{};
  uint32_t height{};
  std::vector<Byte> rgba;
};

bool is_png(const Byte *data, size_t size);
PngImage decode_png(const Byte *data, size_t size);

} // namespace rtc

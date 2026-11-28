#pragma once
#include "common.hpp"
#include <array>

namespace rtc {
// Root codec contexts own immutable Arm tables. Worker contexts inherit them,
// avoiding four duplicate copies of the codec's read-only tables per thread.
struct AstcShared {
  explicit AstcShared(Quality quality, int input_block, unsigned target_mask = 0x3fu,
                      AstcBackend backend = AstcBackend::Native);
  ~AstcShared();
  AstcShared(const AstcShared &) = delete;
  AstcShared &operator=(const AstcShared &) = delete;
  struct Private;
  Private *p{};
};

struct AstcWorker {
  explicit AstcWorker(AstcShared &shared);
  ~AstcWorker();
  AstcWorker(const AstcWorker &) = delete;
  AstcWorker &operator=(const AstcWorker &) = delete;
  struct Private;
  Private *p{};
};

void astc_encode_tile(AstcWorker &w, const Pixel *rgba, uint32_t width, uint32_t height, int block,
                      Byte *out, size_t out_size, bool sparse_dual = true);
void astc_decode_block(void *worker, const Byte *input, int block, Pixel *rgba);
// Source ASTC mip: decode a tile of contiguous compressed block rows once.
// width/height are padded to full source footprints (<=120). Output stride=width.
void astc_decode_tile(AstcWorker &worker, const Byte *input, uint32_t width, uint32_t height,
                      int block, Pixel *rgba);
const char *astc_backend_name(AstcBackend backend);
}

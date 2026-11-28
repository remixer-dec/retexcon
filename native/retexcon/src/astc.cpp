#include "astc.hpp"
#include "astc_native.hpp"
#include <cstring>
#ifdef RETEXCON_ARM_ASTC
#include <astcenc.h>
#endif
namespace rtc {
struct AstcShared::Private {
  AstcBackend backend = AstcBackend::Native;
  Quality quality = Quality::Fast;
#ifdef RETEXCON_ARM_ASTC
  std::array<astcenc_context *, 4> roots{};
  astcenc_context *decode_root{};
#endif
};

struct AstcWorker::Private {
  AstcBackend backend = AstcBackend::Native;
  Quality quality = Quality::Fast;
#ifdef RETEXCON_ARM_ASTC
  std::array<astcenc_context *, 4> enc{};
  astcenc_context *dec{};
#endif
};

const char *astc_backend_name(AstcBackend backend) {
#ifdef RETEXCON_ARM_ASTC
  return backend == AstcBackend::Arm ? "Arm astc-encoder 5.7.0 (shared codec tables)"
                                     : "built-in CEM8/CEM12 fitted 4x4-grid ASTC (experimental)";
#else
  (void)backend;
  return "built-in CEM8/CEM12 fitted 4x4-grid ASTC (experimental)";
#endif
}

AstcShared::AstcShared(Quality q, int input_block, unsigned target_mask, AstcBackend backend)
    : p(new Private()) {
  p->backend = backend;
  p->quality = q;
#ifdef RETEXCON_ARM_ASTC
  if (backend == AstcBackend::Arm)
    try {
      constexpr int blocks[4] = {4, 6, 8, 10};
      float preset = q == Quality::Fast
                         ? ASTCENC_PRE_FAST
                         : (q == Quality::Balanced ? ASTCENC_PRE_MEDIUM : ASTCENC_PRE_THOROUGH);
      for (int i = 0; i < 4; i++) {
        if (!(target_mask & (1u << i)))
          continue;
        astcenc_config cfg{};
        auto err = astcenc_config_init(ASTCENC_PRF_LDR, blocks[i], blocks[i], 1, preset, 0, &cfg);
        if (err != ASTCENC_SUCCESS)
          throw Error("Arm ASTC configuration failed for block " + std::to_string(blocks[i]));
        err = astcenc_context_alloc(&cfg, 1, &p->roots[i], nullptr);
        if (err != ASTCENC_SUCCESS)
          throw Error("Arm ASTC root context allocation failed (raise --memory-mib)");
      }
      if (input_block) {
        astcenc_config cfg{};
        auto err = astcenc_config_init(ASTCENC_PRF_LDR, input_block, input_block, 1,
                                       ASTCENC_PRE_FAST, ASTCENC_FLG_DECOMPRESS_ONLY, &cfg);
        if (err != ASTCENC_SUCCESS ||
            astcenc_context_alloc(&cfg, 1, &p->decode_root, nullptr) != ASTCENC_SUCCESS)
          throw Error("Arm ASTC source decoder allocation failed");
      }
    } catch (...) {
      for (auto *c : p->roots)
        if (c)
          astcenc_context_free(c);
      if (p->decode_root)
        astcenc_context_free(p->decode_root);
      delete p;
      p = nullptr;
      throw;
    }
#else
  if (backend == AstcBackend::Arm)
    throw Error("Arm ASTC backend is not included in this build");
  (void)input_block;
  (void)target_mask;
#endif
}

AstcShared::~AstcShared() {
  if (!p)
    return;
#ifdef RETEXCON_ARM_ASTC
  // Caller joins every worker before destroying shared roots.
  for (auto *c : p->roots)
    if (c)
      astcenc_context_free(c);
  if (p->decode_root)
    astcenc_context_free(p->decode_root);
#endif
  delete p;
}

AstcWorker::AstcWorker(AstcShared &shared) : p(new Private()) {
  p->backend = shared.p->backend;
  p->quality = shared.p->quality;
#ifdef RETEXCON_ARM_ASTC
  if (p->backend == AstcBackend::Arm)
    try {
      for (int i = 0; i < 4; i++)
        if (shared.p->roots[i] &&
            astcenc_context_alloc(nullptr, 1, &p->enc[i], shared.p->roots[i]) != ASTCENC_SUCCESS)
          throw Error("Arm ASTC worker context allocation failed (reduce --threads)");
      if (shared.p->decode_root &&
          astcenc_context_alloc(nullptr, 1, &p->dec, shared.p->decode_root) != ASTCENC_SUCCESS)
        throw Error("Arm ASTC worker decoder allocation failed");
    } catch (...) {
      for (auto *c : p->enc)
        if (c)
          astcenc_context_free(c);
      if (p->dec)
        astcenc_context_free(p->dec);
      delete p;
      p = nullptr;
      throw;
    }
#endif
}

AstcWorker::~AstcWorker() {
  if (!p)
    return;
#ifdef RETEXCON_ARM_ASTC
  for (auto *c : p->enc)
    if (c)
      astcenc_context_free(c);
  if (p->dec)
    astcenc_context_free(p->dec);
#endif
  delete p;
}

void astc_encode_tile(AstcWorker &w, const Pixel *rgba, uint32_t width, uint32_t height, int block,
                      Byte *out, size_t len, bool sparse_dual) {
  size_t expected = size_t(ceildiv(width, block)) * ceildiv(height, block) * 16;
  if (len < expected)
    throw Error("internal ASTC destination buffer too small");
#ifdef RETEXCON_ARM_ASTC
  if (w.p->backend == AstcBackend::Arm) {
    int index = block == 4 ? 0 : (block == 6 ? 1 : (block == 8 ? 2 : 3));
    if (!w.p->enc[index])
      throw Error("ASTC footprint not enabled in target_mask");
    void *slice = const_cast<Pixel *>(rgba);
    astcenc_image img{};
    img.dim_x = width;
    img.dim_y = height;
    img.dim_z = 1;
    img.data_type = ASTCENC_TYPE_U8;
    img.data = &slice;
    astcenc_swizzle swz{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    auto err = astcenc_compress_image(w.p->enc[index], &img, &swz, out, expected, 0);
    if (err != ASTCENC_SUCCESS)
      throw Error("Arm ASTC " + std::to_string(block) + "x" + std::to_string(block) +
                  " tile compression failed: " + std::to_string(int(err)));
    err = astcenc_compress_reset(w.p->enc[index]);
    if (err != ASTCENC_SUCCESS)
      throw Error("Arm ASTC context reset failed");
    return;
  }
#endif
  const uint32_t blocks_x = ceildiv(width, block), blocks_y = ceildiv(height, block);
  for (uint32_t block_row = 0; block_row < blocks_y; block_row++)
    for (uint32_t block_column = 0; block_column < blocks_x; block_column++) {
      Pixel pixels[100];
      const uint32_t left = block_column * block, top = block_row * block;
      if (left + block <= width && top + block <= height) {
        for (int row = 0; row < block; row++)
          std::memcpy(pixels + row * block, rgba + size_t(top + row) * width + left,
                      size_t(block) * sizeof(Pixel));
      } else {
        for (int row = 0; row < block; row++)
          for (int column = 0; column < block; column++)
            pixels[row * block + column] = rgba[size_t(std::min(top + row, height - 1)) * width +
                                                std::min(left + column, width - 1)];
      }
      native_astc_encode_block(pixels, block, w.p->quality,
                               out + (block_row * blocks_x + block_column) * 16, sparse_dual);
    }
}

void astc_decode_tile(AstcWorker &w, const Byte *input, uint32_t width, uint32_t height, int block,
                      Pixel *rgba) {
#ifdef RETEXCON_ARM_ASTC
  if (w.p->backend == AstcBackend::Arm) {
    if (!w.p->dec)
      throw Error("ASTC legacy source decoder context missing");
    void *slice = rgba;
    astcenc_image img{};
    img.dim_x = width;
    img.dim_y = height;
    img.dim_z = 1;
    img.data_type = ASTCENC_TYPE_U8;
    img.data = &slice;
    astcenc_swizzle swz{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    size_t bytes = size_t(ceildiv(width, block)) * ceildiv(height, block) * 16;
    auto err = astcenc_decompress_image(w.p->dec, input, bytes, &img, &swz, 0);
    if (err != ASTCENC_SUCCESS)
      throw Error("Arm ASTC source tile decode failed: " + std::to_string(int(err)));
    if (astcenc_decompress_reset(w.p->dec) != ASTCENC_SUCCESS)
      throw Error("ASTC tile decoder reset failed");
    return;
  }
#endif
  unsigned blocks_x = ceildiv(width, block), blocks_y = ceildiv(height, block);
  for (unsigned by = 0; by < blocks_y; by++)
    for (unsigned bx = 0; bx < blocks_x; bx++) {
      Pixel decoded[100];
      if (!native_astc_decode_block(input + (by * blocks_x + bx) * 16, block, decoded))
        throw Error("legacy ASTC source has unsupported mode; use optional Arm backend");
      for (int y = 0; y < block; y++)
        std::memcpy(rgba + (by * block + y) * width + bx * block, decoded + y * block,
                    size_t(block) * sizeof(Pixel));
    }
}

void astc_decode_block(void *worker, const Byte *input, int block, Pixel *rgba) {
  AstcWorker &w = *static_cast<AstcWorker *>(worker);
#ifdef RETEXCON_ARM_ASTC
  if (w.p->backend == AstcBackend::Arm) {
    if (!w.p->dec)
      throw Error("internal ASTC source decoder missing");
    void *slice = rgba;
    astcenc_image img{};
    img.dim_x = block;
    img.dim_y = block;
    img.dim_z = 1;
    img.data_type = ASTCENC_TYPE_U8;
    img.data = &slice;
    astcenc_swizzle swz{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    auto err = astcenc_decompress_image(w.p->dec, input, 16, &img, &swz, 0);
    if (err != ASTCENC_SUCCESS)
      throw Error("legacy ASTC block decode failed: " + std::to_string(int(err)));
    if (astcenc_decompress_reset(w.p->dec) != ASTCENC_SUCCESS)
      throw Error("Arm ASTC decoder reset failed");
    return;
  }
#endif
  if (!native_astc_decode_block(input, block, rgba))
    throw Error("legacy ASTC block uses an unsupported mode; build with RETEXCON_WITH_ARM_ASTC=ON");
}
}

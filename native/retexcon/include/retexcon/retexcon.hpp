#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>

// Accept build definitions that still use the pre-rebrand TEXCONV_* spelling so
// an existing build invocation cannot silently drop the Arm backend or ISA.
#if defined(TEXCONV_ARM_ASTC) && !defined(RETEXCON_ARM_ASTC)
#define RETEXCON_ARM_ASTC 1
#endif
#if defined(TEXCONV_ASTC_REQUIRES_NEON) && !defined(RETEXCON_ASTC_REQUIRES_NEON)
#define RETEXCON_ASTC_REQUIRES_NEON 1
#endif
#if defined(TEXCONV_BUILD_NEON) && !defined(RETEXCON_BUILD_NEON)
#define RETEXCON_BUILD_NEON 1
#endif
#if defined(TEXCONV_BUILD_SSSE3) && !defined(RETEXCON_BUILD_SSSE3)
#define RETEXCON_BUILD_SSSE3 1
#endif

namespace rtc {
struct Error : std::runtime_error {
  using std::runtime_error::runtime_error;
};
enum class Quality { Fast, Balanced, Best };
enum class Format : unsigned {
  ASTC4x4 = 0,
  ASTC6x6 = 1,
  ASTC8x8 = 2,
  ASTC10x10 = 3,
  ETC2_RGB8A1 = 4,
  ETC1_RGB8 = 5,
  ETC2_RGBA8 = 6
};
enum class AstcBackend { Native, Arm };
// Soft opts into the compressed-source pathway (PATHWAY.md): for an ASTC-4x4-only
// Native request on a BC1/BC2/BC3 source, eligible blocks are transcoded straight
// from the compressed bytes and only the rest reach the full encoder. Convert
// keeps the original decode-tile-then-search behaviour for the same request, so
// the two modes are an in-process A/B control. Measured wins are promoted into
// Convert per feature rather than living only in Soft.
//
// Transcode is the optional, explicitly lossy ultra-fast path (PATHWAY.md Phase
// 6): it never runs the ASTC search. Exact direct mapping is used where the
// source palette represents the block; everywhere else it reconstructs the 16
// source pixels and builds a single fixed single-partition candidate from them
// (per-channel min/max endpoints, one weight assignment). Only genuinely constant
// blocks become a flat block. Generated mips have no compressed source, so their
// box-filtered pixels are fed through the same fixed encoder. This trades the
// full encoder's fit quality for a bounded O(1) per-block cost.
enum class ReencodeMode { Convert, Soft, Transcode };
// Quality policy inside Soft (PATHWAY.md Phase 3). Direct accepts every eligible
// transcoded block; E3 measured it as more faithful than the full encoder on real
// BC1 content, so it stays the default. Strict is the opt-in "never worse than
// full" policy: each accepted block also runs the full encoder and the packed
// candidate with the lower source-relative error is kept. Strict forfeits the
// speed win for a per-block guarantee, so it is never the default.
enum class SoftPolicy { Direct, Strict };

constexpr unsigned format_bit(Format f) {
  return 1u << static_cast<unsigned>(f);
}

struct EncodedTile {
  Format format;
  unsigned mip, mip_count;
  uint32_t level_width, level_height;
  uint32_t x, y, width, height; // pixel-space compressed subregion; x/y align to block size
  uint32_t block_width, block_height;
  const uint8_t *data; // valid ONLY until the callback returns
  size_t byte_count;
};

using TileCallback = std::function<void(const EncodedTile &)>;

struct Options {
  std::filesystem::path input, output_dir = ".";
  // Optional in-memory source read instead of `input`; must stay valid during convert().
  const uint8_t *input_data = nullptr;
  size_t input_size = 0;
  Quality quality = Quality::Fast;
  unsigned threads = 0; // auto unless set; set 1 to invoke callback on calling thread
  unsigned memory_mib = 512;
  int source_astc = 0;
  bool all_mips = true; // preserve supplied mips; generate any missing levels through 1x1
  bool flip_source_block_rows = false, force = false;
  bool write_files = true; // false: no output allocations/files; stream compressed tile callbacks
  unsigned target_mask = 0x3fu; // historical six by default; ETC2_RGBA8 is opt-in
  AstcBackend astc_backend = AstcBackend::Native;
  ReencodeMode mode = ReencodeMode::Soft; // direct compressed-source path for eligible BC->ASTC 4x4
  SoftPolicy soft_policy = SoftPolicy::Direct; // Soft acceptance policy; see SoftPolicy
  // High-precision sparse dual-plane 1P modes (0x79d/0x72d). They fit a 3x2/2x3
  // weight grid with 8-bit endpoints, which sharpens some one-partition blocks,
  // but at ~16x the per-block encoder cost (32 vs 2 us/block) and with no
  // visible difference on the app corpus. Off by default; `--sparse 1` enables.
  bool sparse_dual = false;
  // Per-block CSV diagnostics for the direct path (PATHWAY.md Phase 0). Empty =
  // off. This is a build-time feature: it needs a library compiled with
  // RETEXCON_DIAGNOSTICS, otherwise convert() throws. The sampling, per-block
  // timing and source-relative scoring are compiled out of the release build, so
  // a normal encoder pays no measurement cost and cannot silently enable it.
  std::filesystem::path diagnostics_csv;
  std::string cpu = "auto";
  TileCallback on_tile; // runs on worker threads for threads>1; must be thread-safe
};

// POSIX Linux/Android; no OpenGL dependency. For GLES upload, initialize a
// compressed texture's storage for all source mips on the GL-owning thread,
// then call with write_files=false, threads=1 and target_mask for that format.
// The callback may issue glCompressedTexSubImage2D directly only in that mode.
int convert(const Options &options);
}

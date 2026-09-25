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
struct Error : std::runtime_error {using std::runtime_error::runtime_error;};
enum class Quality {Fast,Balanced,Best};
enum class Format : unsigned {ASTC4x4=0,ASTC6x6=1,ASTC8x8=2,ASTC10x10=3,ETC2_RGB8A1=4,ETC1_RGB8=5};
enum class AstcBackend {Native,Arm};
constexpr unsigned format_bit(Format f){return 1u<<static_cast<unsigned>(f);}
struct EncodedTile {
  Format format;
  unsigned mip,mip_count;
  uint32_t level_width,level_height;
  uint32_t x,y,width,height; // pixel-space compressed subregion; x/y align to block size
  uint32_t block_width,block_height;
  const uint8_t* data; // valid ONLY until the callback returns
  size_t byte_count;
};
using TileCallback=std::function<void(const EncodedTile&)>;
struct Options {
  std::filesystem::path input,output_dir=".";
  Quality quality=Quality::Fast;
  unsigned threads=0; // auto unless set; set 1 to invoke callback on calling thread
  unsigned memory_mib=512;
  int source_astc=0;
  bool all_mips=true; // preserve supplied mips; generate any missing levels through 1x1
  bool flip_source_block_rows=false,force=false;
  bool write_files=true; // false: no output allocations/files; stream compressed tile callbacks
  unsigned target_mask=0x3fu; // all six enabled by default
  AstcBackend astc_backend=AstcBackend::Native;
  std::string cpu="auto";
  TileCallback on_tile; // runs on worker threads for threads>1; must be thread-safe
};
// POSIX Linux/Android; no OpenGL dependency. For GLES upload, initialize a
// compressed texture's storage for all source mips on the GL-owning thread,
// then call with write_files=false, threads=1 and target_mask for that format.
// The callback may issue glCompressedTexSubImage2D directly only in that mode.
int convert(const Options& options);
}

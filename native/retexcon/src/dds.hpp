#pragma once
#include "common.hpp"
#include <memory>

namespace rtc {
enum class SourceCodec { BC1, BC2, BC3, RGB24, RGBA32, ASTC4, ASTC6, ASTC8, ASTC10 };

struct Level {
  uint32_t w{}, h{}, pitch{};
  uint64_t offset{}, bytes{};
};

class MappedFile {
  const Byte *ptr_{};
  size_t size_{};
  std::vector<Byte> fallback_;
#if defined(__unix__) || defined(__APPLE__)
  bool mapped_ = false;
#endif
public:
  explicit MappedFile(const std::filesystem::path &path);

  // Non-owning view of caller memory, which must outlive this object.
  MappedFile(const Byte *bytes, size_t size) : ptr_(bytes), size_(size) {}

  ~MappedFile();
  MappedFile(const MappedFile &) = delete;
  MappedFile &operator=(const MappedFile &) = delete;

  const Byte *data() const {
    return ptr_;
  }

  size_t size() const {
    return size_;
  }
};

struct DDS {
  MappedFile data;
  // PNG input is normalized to tightly packed RGBA8 here. DDS input continues
  // to point at `data` and stays zero-copy.
  std::vector<Byte> decoded;
  SourceCodec codec{};
  std::vector<Level> levels;
  int rbyte{}, gbyte{}, bbyte{}, abyte{-1};
  explicit DDS(const std::filesystem::path &p, int astc_override = 0);
  DDS(const Byte *bytes, size_t size, int astc_override = 0);

  const Byte *source_data() const {
    return decoded.empty() ? data.data() : decoded.data();
  }

private:
  void parse(int astc_override);
};

using BCColorDecoder = void (*)(const Byte *, Pixel *, bool);
void decode_bc_color_scalar(const Byte *color, Pixel *dst, bool force4);
void decode_source_block(const DDS &file, const Level &level, uint32_t bx, uint32_t by,
                         Pixel *block, BCColorDecoder color, void *astc_worker, bool flip_rows);
// Reconstructed-alpha class of a BC2/BC3 block, derived from source bytes only.
enum class AlphaClass : uint8_t { Opaque, Constant, Binary, Multilevel };
AlphaClass classify_bc_alpha(SourceCodec codec, const Byte *block, Byte *constant);
// Reconstructed-alpha class of an arbitrary decoded pixel block, built from the
// compact AlphaPresence index instead of the 256-entry/tables. Used by
// Transcode's local-grid fallback decision (PATHWAY.md Phase 6) so the full
// encoder runs only where transparency actually differentiates.
AlphaClass classify_pixel_alpha(const Pixel *pixels, int count);
int source_footprint(SourceCodec codec);
}

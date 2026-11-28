#pragma once
#include "common.hpp"

namespace rtc {
struct BlockError;
// Bounded, self-contained ASTC LDR subset: 4x4 weight grid, CEM 8 opaque RGB
// or CEM 12 RGBA, optional two-partition blocks (modes 0x053 and 0x052) and
// two binary weight planes on 4x4 blocks for independent color/alpha detail.
// Weight and endpoint streams use bounded integer sequence encoding where the
// block modes call for it. This is NOT a full-featured ASTC encoder or decoder.
void native_astc_encode_block(const Pixel *rgba, int footprint, Quality quality, Byte out[16],
                              bool sparse_dual = true);
// Decodes only the native subset and LDR void-extent blocks. Returns false for
// legal ASTC blocks encoded using unsupported grid/modes.
// Direct 4-color opaque BC1 to native ASTC 4x4 endpoint/selector representation.
// Returns false for 3-color/transparent blocks.
bool native_astc_transcode_bc1_opaque(const Byte bc1[8], Byte astc[16]);
// Shared BC2/BC3 colour-half transcode. `force_four` decodes first<=last as the
// four-colour palette BC2/BC3 mandate; `alpha` >= 0 pins both endpoint alphas to
// a constant (BC2/BC3 constant-alpha blocks), -1 keeps opaque 255.
bool native_astc_transcode_bc_color_alpha(const Byte bc1[8], bool force_four, int alpha,
                                          Byte astc[16]);
// Source-guided sparse dual-plane pack for BC2/BC3 alpha blocks (DUALPLANE.md).
// RGB endpoints come from the BC colour half and the alpha endpoints and
// per-texel weights from the BC alpha half; the selector fields are resampled
// onto the sparse ASTC weight grid with no PCA, partition search, generic mode
// enumeration or iterative fit, and at most one bounded endpoint refit per
// candidate. A binary alpha mask takes the dense 0x441 form, smooth alpha the
// high-precision 0x79d (and, when `try_second`, 0x72d) sparse form. The packed
// block is decoded once and the source-relative error returned in `error`.
// Returns false when no candidate could be packed (constant alpha or unsupported
// input), in which case `output` is untouched.
bool native_astc_transcode_bc_dual_seed(const Byte block[16], bool bc3, const Pixel *source,
                                        Byte output[16], BlockError *error,
                                        bool try_second = false);
// Exact binary/two-tone BC2/BC3 to dense dual-plane 0x441, from the BC bytes
// alone (no pixel decode). Requires binary alpha (0/255) and at most two
// distinct reconstructed RGB colours; returns false otherwise. The packed block
// reproduces both the two colours and the two alpha values exactly.
bool native_astc_transcode_bc_binary_dual(const Byte block[16], bool bc3, Byte astc[16]);
// Search-free best-effort pack for ReencodeMode::Transcode: one fixed
// single-partition candidate from the pixels (per-channel min/max endpoints,
// one weight assignment), no PCA iterations, partition ranking or candidate
// search. Constant blocks take the constant form; nothing else is flattened.
void native_astc_transcode_pixels(const Pixel *rgba, int footprint, Byte astc[16]);
bool native_astc_decode_block(const Byte input[16], int footprint, Pixel *out);

// Source-relative error of a packed native ASTC block against the decoded source
// pixels it was built from (PATHWAY.md Phase 1). All fields are summed squared
// channel error; `rgb` omits alpha and `rgba` includes it. Returns false when the
// block is outside the native subset, so callers must treat a false result as
// "cannot score" rather than "zero error".
struct BlockError {
  uint32_t rgb{};
  uint32_t alpha{};
  uint32_t rgba{};
};

bool native_astc_block_error(const Pixel *source, int footprint, const Byte input[16],
                             BlockError *error);
}

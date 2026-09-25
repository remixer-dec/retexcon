#pragma once
#include "common.hpp"
namespace rtc {
// Bounded, self-contained ASTC LDR subset: 4x4 weight grid, CEM 8 opaque RGB
// or CEM 12 RGBA, optional two-partition blocks (modes 0x053 and 0x052) and
// two binary weight planes on 4x4 blocks for independent color/alpha detail.
// Weight and endpoint streams use bounded integer sequence encoding where the
// block modes call for it. This is NOT a full-featured ASTC encoder or decoder.
void native_astc_encode_block(const Pixel* rgba,int footprint,Quality quality,Byte out[16]);
// Decodes only the native subset and LDR void-extent blocks. Returns false for
// legal ASTC blocks encoded using unsupported grid/modes.
// Direct 4-color opaque BC1 to native ASTC 4x4 endpoint/selector representation.
// Returns false for 3-color/transparent blocks.
bool native_astc_transcode_bc1_opaque(const Byte bc1[8],Byte astc[16]);
bool native_astc_decode_block(const Byte input[16],int footprint,Pixel* out);
}

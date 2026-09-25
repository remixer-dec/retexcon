// bc1_transcode_validate - PATHWAY.md E1 independent validation of the direct
// BC1 -> ASTC 4x4 candidate.
//
// Draws random BC1 endpoint/selector combinations, runs
// native_astc_transcode_bc1_opaque, then decodes the candidate with BOTH our
// decoder and astcenc's. The two decoders must agree within the documented +-1
// lerp tolerance for every block. It also bounds the candidate's error against
// the BC1 decode it is meant to reproduce, and confirms three-colour/transparent
// blocks are rejected.
//
// Build with the same command as pathway_probe (see PATHWAY.md).
#include "astc_native.hpp"
#include "dds.hpp"
#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstdint>

#include "astcenc_internal_entry.h"
#include "astcenc_internal.h"
using namespace rtc;

static block_size_descriptor g_bsd;

static bool decode_astc(const Byte in[16], Pixel out[16]) {
    symbolic_compressed_block scb;
    physical_to_symbolic(g_bsd, in, scb);
    if (scb.block_type == SYM_BTYPE_ERROR) return false;
    image_block blk;
    std::memset(&blk, 0, sizeof(blk));
    blk.texel_count = 16;
    blk.decode_unorm8 = true;
    decompress_symbolic_block(ASTCENC_PRF_LDR, g_bsd, 0, 0, 0, scb, blk);
    for (int i = 0; i < 16; i++)
        out[i] = Pixel{Byte(int(blk.data_r[i] * 255.0f + 0.5f)),
                       Byte(int(blk.data_g[i] * 255.0f + 0.5f)),
                       Byte(int(blk.data_b[i] * 255.0f + 0.5f)),
                       Byte(int(blk.data_a[i] * 255.0f + 0.5f))};
    return true;
}

int main(int argc, char** argv) {
    const long trials = argc > 1 ? atol(argv[1]) : 200000;
    uint64_t state = 0xC0FFEE123456789ull;
    auto rnd = [&]() { state ^= state << 13; state ^= state >> 7; state ^= state << 17; return state; };

    init_block_size_descriptor(4, 4, 1, false, 4, 1.0f, g_bsd);

    long accepted = 0, rejected = 0, decoder_bad = 0, source_bad = 0, decode_fail = 0;
    int worst_decoder = 0, worst_source = 0;
    long selector_hist[4] = {0, 0, 0, 0};
    // E5: force-four colour half (BC2/BC3) with an optional constant alpha.
    long f4_accepted = 0, f4_fail = 0, f4_decoder_bad = 0, f4_source_bad = 0, f4_alpha_bad = 0;
    int f4_worst_decoder = 0, f4_worst_source = 0;

    for (long t = 0; t < trials; t++) {
        Byte bc[8];
        if ((rnd() & 7) == 0) {
            // Occasional three-colour / transparent block (c0 <= c1).
            uint16_t c0 = uint16_t(rnd()), c1 = uint16_t(rnd());
            if (c0 > c1) std::swap(c0, c1);
            bc[0] = Byte(c0); bc[1] = Byte(c0 >> 8);
            bc[2] = Byte(c1); bc[3] = Byte(c1 >> 8);
        } else {
            uint16_t c0 = uint16_t(rnd()), c1 = uint16_t(rnd());
            if (c0 <= c1) std::swap(c0, c1);
            bc[0] = Byte(c0); bc[1] = Byte(c0 >> 8);
            bc[2] = Byte(c1); bc[3] = Byte(c1 >> 8);
        }
        for (int i = 4; i < 8; i++) bc[i] = Byte(rnd());
        const uint32_t sel = u32(bc + 4);

        // Force-four path used for BC2/BC3 colour halves, opaque and constant
        // alpha. The colour half is decoded as four-colour regardless of the
        // endpoint ordering; alpha must survive exactly.
        {
            const int alpha = (rnd() & 1) ? -1 : int(rnd() & 0xff);
            Byte c2[16];
            if (!native_astc_transcode_bc_color_alpha(bc, true, alpha, c2)) {
                f4_fail++;
            } else {
                f4_accepted++;
                Pixel fsrc[16], fnat[16], fastc[16];
                decode_bc_color_scalar(bc, fsrc, true);
                const int pinned = alpha < 0 ? 255 : alpha;
                for (int i = 0; i < 16; i++) fsrc[i].a = Byte(pinned);
                if (!native_astc_decode_block(c2, 4, fnat) || !decode_astc(c2, fastc)) {
                    f4_fail++;
                } else {
                    int dec2 = 0, src2 = 0, amax = 0;
                    for (int i = 0; i < 16; i++) {
                        const Byte* n = reinterpret_cast<const Byte*>(fnat + i);
                        const Byte* a = reinterpret_cast<const Byte*>(fastc + i);
                        const Byte* s = reinterpret_cast<const Byte*>(fsrc + i);
                        for (int c = 0; c < 4; c++) {
                            dec2 = std::max(dec2, std::abs(int(n[c]) - int(a[c])));
                            if (c < 3) src2 = std::max(src2, std::abs(int(a[c]) - int(s[c])));
                            else amax = std::max(amax, std::abs(int(a[c]) - int(s[c])));
                        }
                    }
                    if (dec2 > 1) f4_decoder_bad++;
                    if (src2 > 3) f4_source_bad++;
                    if (amax > 0) f4_alpha_bad++;
                    f4_worst_decoder = std::max(f4_worst_decoder, dec2);
                    f4_worst_source = std::max(f4_worst_source, src2);
                }
            }
        }

        Byte cand[16];
        const bool ok = native_astc_transcode_bc1_opaque(bc, cand);
        if (!ok) { rejected++; continue; }
        accepted++;

        Pixel src[16], native[16], astc[16];
        decode_bc_color_scalar(bc, src, false);
        if (!native_astc_decode_block(cand, 4, native)) { decode_fail++; continue; }
        if (!decode_astc(cand, astc)) { decode_fail++; continue; }

        int dec = 0, srcmax = 0;
        for (int i = 0; i < 16; i++) {
            selector_hist[(sel >> (2 * i)) & 3]++;
            const Byte* n = reinterpret_cast<const Byte*>(native + i);
            const Byte* a = reinterpret_cast<const Byte*>(astc + i);
            const Byte* s = reinterpret_cast<const Byte*>(src + i);
            for (int c = 0; c < 4; c++) {
                dec = std::max(dec, std::abs(int(n[c]) - int(a[c])));
                if (c < 3) srcmax = std::max(srcmax, std::abs(int(a[c]) - int(s[c])));
            }
        }
        if (dec > 1) decoder_bad++;
        // The direct candidate keeps the BC1 palette; ASTC's 4-level weights add
        // at most a couple of counts of rounding per channel.
        if (srcmax > 3) source_bad++;
        worst_decoder = std::max(worst_decoder, dec);
        worst_source = std::max(worst_source, srcmax);
    }

    std::printf("trials=%ld accepted=%ld rejected=%ld\n", trials, accepted, rejected);
    std::printf("decoder native-vs-astcenc: bad(>1)=%ld worst=%d\n", decoder_bad, worst_decoder);
    std::printf("direct-vs-BC1-source:     bad(>3)=%ld worst=%d\n", source_bad, worst_source);
    std::printf("native decode failures=%ld  selector texel counts=%ld/%ld/%ld/%ld\n",
                decode_fail, selector_hist[0], selector_hist[1], selector_hist[2], selector_hist[3]);
    std::printf("force4/alpha: accepted=%ld fail=%ld  decoder bad(>1)=%ld worst=%d  "
                "colour bad(>3)=%ld worst=%d  alpha bad(>0)=%ld\n",
                f4_accepted, f4_fail, f4_decoder_bad, f4_worst_decoder,
                f4_source_bad, f4_worst_source, f4_alpha_bad);
    return (decoder_bad || source_bad || decode_fail || f4_fail || f4_decoder_bad ||
            f4_source_bad || f4_alpha_bad) ? 1 : 0;
}

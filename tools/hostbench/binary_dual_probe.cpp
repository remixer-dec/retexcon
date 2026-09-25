// binary_dual_probe - validate the exact binary/two-tone 0x441 packer.
//
// For every full 4x4 BC2/BC3 block classified binary, builds the source-mapped
// 0x441 candidate (native_astc_transcode_bc_binary_dual), decodes it with
// astcenc and the production decoder, checks parity, and compares the
// source-relative RGB/alpha SSE and alpha coverage against the full encoder and
// the search-free fixed pack. Also reports how many binary blocks are two-tone
// (built) versus multicolour (skipped), and the candidate cost.
#include "astc_native.hpp"
#include "dds.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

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
    for (int i = 0; i < 16; i++) {
        out[i] = Pixel{Byte(int(blk.data_r[i] * 255.0f + 0.5f)), Byte(int(blk.data_g[i] * 255.0f + 0.5f)),
                       Byte(int(blk.data_b[i] * 255.0f + 0.5f)), Byte(int(blk.data_a[i] * 255.0f + 0.5f))};
    }
    return true;
}
static uint32_t rgb_sse(const Pixel* a, const Pixel* b) {
    uint32_t s = 0;
    for (int i = 0; i < 16; i++) {
        const int dr = int(a[i].r) - b[i].r, dg = int(a[i].g) - b[i].g, db = int(a[i].b) - b[i].b;
        s += uint32_t(dr * dr + dg * dg + db * db);
    }
    return s;
}
static uint32_t alpha_sse(const Pixel* a, const Pixel* b) {
    uint32_t s = 0;
    for (int i = 0; i < 16; i++) { const int d = int(a[i].a) - b[i].a; s += uint32_t(d * d); }
    return s;
}
static int coverage_mismatch(const Pixel* a, const Pixel* b) {
    int n = 0;
    for (int i = 0; i < 16; i++) if ((a[i].a >= 128) != (b[i].a >= 128)) n++;
    return n;
}

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "/tmp/opencode/pathway/e5/bc3_binary.dds";
    const int mip = argc > 2 ? atoi(argv[2]) : 0;

    init_block_size_descriptor(4, 4, 1, false, 4, 1.0f, g_bsd);

    DDS dds(path);
    if (dds.codec != SourceCodec::BC2 && dds.codec != SourceCodec::BC3) {
        std::fprintf(stderr, "requires a BC2/BC3 source\n");
        return 1;
    }
    const bool bc3 = dds.codec == SourceCodec::BC3;
    const Level& lvl = dds.levels[std::min<size_t>(mip, dds.levels.size() - 1)];
    const int W = int(lvl.w), H = int(lvl.h);
    const int nbx = (W + 3) / 4, nby = (H + 3) / 4;
    const uint64_t stride = ceildiv(lvl.w, 4);

    long binary = 0, built = 0, skipped = 0, parity_bad = 0, decode_fail = 0;
    long cand_better_full = 0, cand_worse_full = 0, cand_tie = 0;
    long cand_better_fixed = 0, cand_worse_fixed = 0;
    long cov = 0, exact_alpha = 0;
    uint64_t cand_rgb = 0, cand_a = 0, full_rgb = 0, full_a = 0, fixed_rgb = 0, fixed_a = 0;
    double ns = 0;

    for (int by = 0; by < nby; by++) for (int bx = 0; bx < nbx; bx++) {
        if (!((bx * 4 + 4 <= W) && (by * 4 + 4 <= H))) continue;
        Pixel src[16];
        decode_source_block(dds, lvl, bx, by, src, &decode_bc_color_scalar, nullptr, false);
        const Byte* block = dds.data.data() + lvl.offset + (uint64_t(by) * stride + bx) * 16;
        Byte constant = 255;
        if (classify_bc_alpha(dds.codec, block, &constant) != AlphaClass::Binary) continue;
        binary++;

        Byte full[16], fixed[16];
        native_astc_encode_block(src, 4, Quality::Balanced, full);
        native_astc_transcode_pixels(src, 4, fixed);
        Pixel dec_full[16], dec_fixed[16];
        if (!decode_astc(full, dec_full) || !decode_astc(fixed, dec_fixed)) continue;

        Byte cand[16];
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = native_astc_transcode_bc_binary_dual(block, bc3, cand);
        const auto t1 = std::chrono::steady_clock::now();
        if (!ok) { skipped++; continue; }
        built++;
        ns += double(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());

        Pixel dec_cand[16], dec_native[16];
        if (!decode_astc(cand, dec_cand)) { decode_fail++; continue; }
        bool mismatch = !native_astc_decode_block(cand, 4, dec_native);
        for (int i = 0; i < 16 && !mismatch; i++) {
            const Byte* n = reinterpret_cast<const Byte*>(dec_native + i);
            const Byte* d = reinterpret_cast<const Byte*>(dec_cand + i);
            for (int c = 0; c < 4; c++) if (std::abs(int(n[c]) - int(d[c])) > 1) { mismatch = true; break; }
        }
        if (mismatch) parity_bad++;

        const uint32_t crgb = rgb_sse(src, dec_cand), ca = alpha_sse(src, dec_cand);
        const uint32_t frgb = rgb_sse(src, dec_full), fa = alpha_sse(src, dec_full);
        const uint32_t xrgb = rgb_sse(src, dec_fixed), xa = alpha_sse(src, dec_fixed);
        cand_rgb += crgb; cand_a += ca; full_rgb += frgb; full_a += fa; fixed_rgb += xrgb; fixed_a += xa;
        cov += coverage_mismatch(src, dec_cand);
        if (ca == 0) exact_alpha++;
        const uint32_t csum = crgb + ca, fsum = frgb + fa, xsum = xrgb + xa;
        if (csum < fsum) cand_better_full++; else if (csum > fsum) cand_worse_full++; else cand_tie++;
        if (csum < xsum) cand_better_fixed++; else if (csum > xsum) cand_worse_fixed++;
    }

    std::printf("file=%s mip=%d %dx%d binary=%ld built_two_tone=%ld skipped_multicolour=%ld\n",
                path, mip, W, H, binary, built, skipped);
    std::printf("candidate: RGB_SSE=%llu alpha_SSE=%llu exact_alpha_blocks=%ld coverage_mismatch=%ld\n",
                (unsigned long long)cand_rgb, (unsigned long long)cand_a, exact_alpha, cov);
    std::printf("full     : RGB_SSE=%llu alpha_SSE=%llu\n",
                (unsigned long long)full_rgb, (unsigned long long)full_a);
    std::printf("fixed    : RGB_SSE=%llu alpha_SSE=%llu\n",
                (unsigned long long)fixed_rgb, (unsigned long long)fixed_a);
    std::printf("vs full  : better=%ld worse=%ld tie=%ld  vs fixed: better=%ld worse=%ld\n",
                cand_better_full, cand_worse_full, cand_tie, cand_better_fixed, cand_worse_fixed);
    std::printf("parity>1=%ld decode_fail=%ld  cost=%.4f us/block\n",
                parity_bad, decode_fail, built ? ns / 1000.0 / built : 0.0);
    return 0;
}

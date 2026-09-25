// dual_seed_probe - DUALPLANE.md source-guided sparse dual-plane measurement.
//
// For every full 4x4 BC2/BC3 block it builds the source-seeded dual candidate
// (native_astc_transcode_bc_dual_seed), decodes it with astcenc as the
// independent oracle and with the production decoder, and compares the
// source-relative RGB/alpha SSE against the full encoder and the search-free
// fixed pack. Reports per alpha class, decoder parity, mode histogram and
// per-block cost.
//
// Build (aarch64): tools/hostbench/build_pathway_tools.sh (add it) or:
//   g++ -O3 -std=c++20 -DRETEXCON_BUILD_NEON=1 -Inative/retexcon/src \
//     -Inative/retexcon/include -I/tmp/opencode/astcenc/Source \
//     tools/hostbench/dual_seed_probe.cpp \
//     native/retexcon/src/{astc_native,cpu,cpu_neon,dds,astc}.cpp \
//     /tmp/opencode/astcenc/build/Source/libastcenc-native-static.a \
//     -lpthread -o /tmp/opencode/dualplane/dual_seed_probe
#include "astc_native.hpp"
#include "dds.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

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
        out[i] = Pixel{Byte(int(blk.data_r[i] * 255.0f + 0.5f)),
                       Byte(int(blk.data_g[i] * 255.0f + 0.5f)),
                       Byte(int(blk.data_b[i] * 255.0f + 0.5f)),
                       Byte(int(blk.data_a[i] * 255.0f + 0.5f))};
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
static const char* class_name(AlphaClass c) {
    switch (c) {
        case AlphaClass::Opaque: return "opaque";
        case AlphaClass::Constant: return "constant";
        case AlphaClass::Binary: return "binary";
        default: return "multilevel";
    }
}

struct Acc {
    long blocks = 0, built = 0, parity_bad = 0;
    uint64_t cand_rgb = 0, cand_a = 0, full_rgb = 0, full_a = 0, fixed_rgb = 0, fixed_a = 0;
    long better = 0, worse = 0, tie = 0;      // candidate vs full (rgba)
    long fixed_better = 0, fixed_worse = 0;   // candidate vs fixed pack (rgba)
    long cov = 0;
    double ns = 0;
};

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "/tmp/opencode/pathway/e5/bc3_smooth.dds";
    const int mip = argc > 2 ? atoi(argv[2]) : 0;
    const bool try_second = argc > 3 && atoi(argv[3]) != 0;

    init_block_size_descriptor(4, 4, 1, false, 4, 1.0f, g_bsd);

    DDS dds(path);
    if (dds.codec != SourceCodec::BC2 && dds.codec != SourceCodec::BC3) {
        std::fprintf(stderr, "probe requires a BC2/BC3 source, got codec=%d\n", int(dds.codec));
        return 1;
    }
    const bool bc3 = dds.codec == SourceCodec::BC3;
    const Level& lvl = dds.levels[std::min<size_t>(mip, dds.levels.size() - 1)];
    const int W = int(lvl.w), H = int(lvl.h);
    const int nbx = (W + 3) / 4, nby = (H + 3) / 4;
    const uint64_t stride = ceildiv(lvl.w, 4);

    Acc acc[4];
    uint64_t full_rgb = 0, full_a = 0, fixed_rgb = 0, fixed_a = 0;
    std::map<unsigned, long> modes;
    long full_blocks = 0;
    int dumped = 0;

    for (int by = 0; by < nby; by++) {
        for (int bx = 0; bx < nbx; bx++) {
            if (!((bx * 4 + 4 <= W) && (by * 4 + 4 <= H))) continue;

            Pixel src[16];
            decode_source_block(dds, lvl, bx, by, src, &decode_bc_color_scalar, nullptr, false);
            const Byte* block = dds.data.data() + lvl.offset + (uint64_t(by) * stride + bx) * 16;
            Byte constant = 255;
            const AlphaClass cls = classify_bc_alpha(dds.codec, block, &constant);
            Acc& a = acc[int(cls)];
            a.blocks++;
            full_blocks++;

            Byte full[16], fixed[16];
            native_astc_encode_block(src, 4, Quality::Balanced, full);
            native_astc_transcode_pixels(src, 4, fixed);
            Pixel dec_full[16], dec_fixed[16];
            if (!decode_astc(full, dec_full)) continue;
            if (!decode_astc(fixed, dec_fixed)) continue;
            const uint32_t frgb = rgb_sse(src, dec_full), fa = alpha_sse(src, dec_full);
            const uint32_t xrgb = rgb_sse(src, dec_fixed), xa = alpha_sse(src, dec_fixed);
            full_rgb += frgb; full_a += fa; fixed_rgb += xrgb; fixed_a += xa;
            a.full_rgb += frgb; a.full_a += fa; a.fixed_rgb += xrgb; a.fixed_a += xa;

            Byte cand[16];
            BlockError err{};
            const auto t0 = std::chrono::steady_clock::now();
            const bool ok = native_astc_transcode_bc_dual_seed(block, bc3, src, cand, &err, try_second);
            const auto t1 = std::chrono::steady_clock::now();
            if (!ok) continue;
            a.built++;
            a.ns += double(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());

            Pixel dec_cand[16], dec_native[16];
            if (!decode_astc(cand, dec_cand)) { a.parity_bad++; continue; }
            bool mismatch = !native_astc_decode_block(cand, 4, dec_native);
            for (int i = 0; i < 16 && !mismatch; i++) {
                const Byte* n = reinterpret_cast<const Byte*>(dec_native + i);
                const Byte* d = reinterpret_cast<const Byte*>(dec_cand + i);
                for (int c = 0; c < 4; c++) if (std::abs(int(n[c]) - int(d[c])) > 1) { mismatch = true; break; }
            }
            if (mismatch) a.parity_bad++;

            const uint32_t crgb = rgb_sse(src, dec_cand), ca = alpha_sse(src, dec_cand);
            a.cand_rgb += crgb; a.cand_a += ca;
            a.cov += coverage_mismatch(src, dec_cand);
            const uint32_t csum = crgb + ca, fsum = frgb + fa, xsum = xrgb + xa;
            if (csum < fsum) a.better++; else if (csum > fsum) a.worse++; else a.tie++;
            if (csum < xsum) a.fixed_better++; else if (csum > xsum) a.fixed_worse++;

            const unsigned mode = cand[0] | ((cand[1] & 7) << 8);
            modes[mode]++;

            if (!dumped && cls == AlphaClass::Multilevel) {
                dumped = 1;
                std::printf("DUMP block(%d,%d) class=%s mode=0x%03x\n", bx, by, class_name(cls), mode);
                std::printf("  src   :"); for (int t = 0; t < 16; t++) std::printf(" %3d", src[t].a); std::printf("\n");
                std::printf("  cand a:"); for (int t = 0; t < 16; t++) std::printf(" %3d", dec_cand[t].a); std::printf("\n");
                std::printf("  full a:"); for (int t = 0; t < 16; t++) std::printf(" %3d", dec_full[t].a); std::printf("\n");
            }
        }
    }

    std::printf("file=%s mip=%d %dx%d full4x4=%ld try_second=%d\n", path, mip, W, H, full_blocks, int(try_second));
    std::printf("TOTAL full  RGB_SSE=%llu alpha_SSE=%llu\n",
                (unsigned long long)full_rgb, (unsigned long long)full_a);
    std::printf("TOTAL fixed RGB_SSE=%llu alpha_SSE=%llu\n",
                (unsigned long long)fixed_rgb, (unsigned long long)fixed_a);
    std::printf("%-11s %7s %7s %14s %14s %14s %14s %10s %10s %8s %8s %8s\n",
                "class", "blocks", "built", "cand_rgb", "full_rgb", "cand_a", "full_a",
                "c<f", "c>f", "cov", "parity", "us/blk");
    for (int c = 0; c < 4; c++) {
        const Acc& a = acc[c];
        if (!a.blocks) continue;
        std::printf("%-11s %7ld %7ld %14llu %14llu %14llu %14llu %5ld/%-4ld %10ld %8ld %8.3f\n",
                    class_name(AlphaClass(c)), a.blocks, a.built,
                    (unsigned long long)a.cand_rgb, (unsigned long long)a.full_rgb,
                    (unsigned long long)a.cand_a, (unsigned long long)a.full_a,
                    a.better, a.worse, a.cov, a.parity_bad,
                    a.built ? a.ns / 1000.0 / a.built : 0.0);
        std::printf("            fixed_rgb=%-12llu fixed_a=%-12llu cand<fixed=%ld cand>fixed=%ld\n",
                    (unsigned long long)a.fixed_rgb, (unsigned long long)a.fixed_a,
                    a.fixed_better, a.fixed_worse);
    }
    std::printf("modes:");
    for (const auto& entry : modes) std::printf(" 0x%03x=%ld", entry.first, entry.second);
    std::printf("\n");
    return 0;
}

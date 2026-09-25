// bc23_probe - PATHWAY.md E5 measurement harness for BC2/BC3 sources.
//
// For every full 4x4 block it classifies the reconstructed alpha (from source
// metadata only), builds the direct colour-half candidate where the class
// permits it, and compares both the direct and the full encoder output against
// the decoded BC source using astcenc as the independent decoder. Reports per
// class coverage, source-relative RGB and alpha SSE, alpha coverage mismatch
// and our-decoder-vs-astcenc parity.
//
// Build: tools/hostbench/build_pathway_tools.sh (adds it to the tool set).
#include "astc_native.hpp"
#include "dds.hpp"
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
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

static inline uint32_t rgb_sse(const Pixel* a, const Pixel* b) {
    uint32_t s = 0;
    for (int i = 0; i < 16; i++) {
        const int dr = int(a[i].r) - b[i].r, dg = int(a[i].g) - b[i].g, db = int(a[i].b) - b[i].b;
        s += uint32_t(dr * dr + dg * dg + db * db);
    }
    return s;
}

static inline uint32_t alpha_sse(const Pixel* a, const Pixel* b) {
    uint32_t s = 0;
    for (int i = 0; i < 16; i++) {
        const int d = int(a[i].a) - b[i].a;
        s += uint32_t(d * d);
    }
    return s;
}

// A texel is "covered" at the conventional 128 alpha cutoff.
static inline int coverage_mismatch(const Pixel* a, const Pixel* b) {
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
    long blocks = 0, direct = 0;
    uint64_t d_rgb = 0, f_rgb = 0, d_a = 0, f_a = 0;
    long d_better = 0, f_better = 0, tie = 0;
    long cov = 0;
    long parity_bad = 0;
    double d_ns = 0, f_ns = 0;
};

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "/tmp/opencode/pathway/e5/bc3_opaque.dds";
    const int mip = argc > 2 ? atoi(argv[2]) : 0;
    const bool csv = argc > 3 && std::strcmp(argv[3], "csv") == 0;

    init_block_size_descriptor(4, 4, 1, false, 4, 1.0f, g_bsd);

    DDS dds(path);
    if (dds.codec != SourceCodec::BC2 && dds.codec != SourceCodec::BC3) {
        std::fprintf(stderr, "probe requires a BC2/BC3 source, got codec=%d\n", int(dds.codec));
        return 1;
    }
    const Level& lvl = dds.levels[std::min<size_t>(mip, dds.levels.size() - 1)];
    const int W = int(lvl.w), H = int(lvl.h);
    const int nbx = (W + 3) / 4, nby = (H + 3) / 4;
    const uint64_t stride = ceildiv(lvl.w, 4);

    Acc acc[4];
    long edges = 0, direct_ok = 0;
    double direct_ns = 0, full_ns = 0;

    for (int by = 0; by < nby; by++) {
        for (int bx = 0; bx < nbx; bx++) {
            const bool full_block = (bx * 4 + 4 <= W) && (by * 4 + 4 <= H);
            if (!full_block) { edges++; continue; }

            Pixel expected[16];
            decode_source_block(dds, lvl, bx, by, expected, &decode_bc_color_scalar, nullptr, false);
            const Byte* block = dds.data.data() + lvl.offset + (uint64_t(by) * stride + bx) * 16;
            Byte constant = 255;
            const AlphaClass cls = classify_bc_alpha(dds.codec, block, &constant);
            Acc& a = acc[int(cls)];
            a.blocks++;

            Byte cand[16], full[16];
            bool ok = false;
            if (cls == AlphaClass::Opaque || cls == AlphaClass::Constant) {
                const int alpha = cls == AlphaClass::Constant ? int(constant) : -1;
                auto t0 = std::chrono::steady_clock::now();
                ok = native_astc_transcode_bc_color_alpha(block + 8, true, alpha, cand);
                auto t1 = std::chrono::steady_clock::now();
                const double dt = double(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
                a.d_ns += dt; direct_ns += dt;
            }
            if (ok) { a.direct++; direct_ok++; }

            auto t0 = std::chrono::steady_clock::now();
            native_astc_encode_block(expected, 4, Quality::Balanced, full);
            auto t1 = std::chrono::steady_clock::now();
            const double ft = double(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
            a.f_ns += ft; full_ns += ft;

            Pixel dec_full[16];
            if (!decode_astc(full, dec_full)) continue;
            const uint32_t f_rgb = rgb_sse(expected, dec_full);
            const uint32_t f_a = alpha_sse(expected, dec_full);

            uint32_t d_rgb = 0, d_a = 0;
            if (ok) {
                Pixel dec_direct[16], dec_native[16];
                if (!decode_astc(cand, dec_direct)) { a.parity_bad++; continue; }
                bool mismatch = !native_astc_decode_block(cand, 4, dec_native);
                for (int i = 0; i < 16 && !mismatch; i++) {
                    const Byte* n = reinterpret_cast<const Byte*>(dec_native + i);
                    const Byte* d = reinterpret_cast<const Byte*>(dec_direct + i);
                    for (int c = 0; c < 4; c++) if (std::abs(int(n[c]) - int(d[c])) > 1) { mismatch = true; break; }
                }
                if (mismatch) a.parity_bad++;
                d_rgb = rgb_sse(expected, dec_direct);
                d_a = alpha_sse(expected, dec_direct);
                a.cov += coverage_mismatch(expected, dec_direct);
                if (d_rgb + d_a < f_rgb + f_a) a.d_better++;
                else if (f_rgb + f_a < d_rgb + d_a) a.f_better++;
                else a.tie++;
            }
            a.d_rgb += d_rgb; a.f_rgb += f_rgb;
            a.d_a += d_a; a.f_a += f_a;

            if (csv) {
                std::printf("%d,%d,%s,%d,%u,%u,%u,%u,%d\n", bx, by, class_name(cls), int(ok),
                            d_rgb, f_rgb, d_a, f_a, coverage_mismatch(expected, dec_full));
            }
        }
    }

    const long n = nbx * nby - edges;
    std::printf("file=%s mip=%d %dx%d full4x4=%ld edge=%ld\n", path, mip, W, H, n, edges);
    std::printf("overall direct_ok=%ld (%.2f%% of full blocks)\n",
                direct_ok, n ? 100.0 * direct_ok / n : 0.0);
    std::printf("%-11s %8s %8s %14s %14s %14s %14s %10s %8s\n",
                "class", "blocks", "direct", "dir_rgb_sse", "full_rgb_sse",
                "dir_a_sse", "full_a_sse", "dir_better", "parity>1");
    for (int c = 0; c < 4; c++) {
        const Acc& a = acc[c];
        if (!a.blocks) continue;
        std::printf("%-11s %8ld %8ld %14llu %14llu %14llu %14llu %4ld/%-4ld %8ld\n",
                    class_name(AlphaClass(c)), a.blocks, a.direct,
                    (unsigned long long)a.d_rgb, (unsigned long long)a.f_rgb,
                    (unsigned long long)a.d_a, (unsigned long long)a.f_a,
                    a.d_better, a.f_better + a.tie, a.parity_bad);
    }
    std::printf("perf us/block: direct=%.3f full=%.3f\n",
                direct_ok ? direct_ns / 1000.0 / direct_ok : 0.0,
                full_ns / 1000.0 / std::max(1L, n));
    return 0;
}

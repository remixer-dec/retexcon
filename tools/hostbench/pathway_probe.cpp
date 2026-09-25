// pathway_probe - PATHWAY.md E0/E1/E3 measurement harness for the direct
// compressed-source BC1 -> ASTC 4x4 candidate.
//
// For every full 4x4 block of a BC1 source it compares three reconstructions
// of the *decoded BC source* (the target of the pathway):
//   source : decode_bc_color_scalar (the decoded BC1 block)
//   direct : native_astc_transcode_bc1_opaque output
//   full   : native_astc_encode_block output
// Both candidates are decoded with astcenc's independent decoder, never with
// our own. Reports coverage, source-relative RGB/alpha SSE, the direct-vs-full
// acceptance frontier (E3), and cross-checks our decoder against astcenc (E1).
//
// Build (see tools/hostbench/build_pathway_probe.sh):
//   g++ -O3 -std=c++20 -DRETEXCON_BUILD_NEON=1 -Inative/retexcon/src \
//     -Inative/retexcon/include -I$ASTCENC/Source tools/hostbench/pathway_probe.cpp \
//     native/retexcon/src/{astc_native,cpu,cpu_neon,dds,astc}.cpp \
//     $ASTCENC/build/Source/libastcenc-native-static.a -lpthread -o pathway_probe
#include "astc_native.hpp"
#include "dds.hpp"
#include <array>
#include <chrono>
#include <cmath>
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

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "/tmp/opencode/pathway/fixtures/bc1_opaque_gradient.dds";
    const int mip = argc > 2 ? atoi(argv[2]) : 0;
    const bool csv = argc > 3 && std::strcmp(argv[3], "csv") == 0;
    const bool validate = argc > 3 && std::strcmp(argv[3], "validate") == 0;
    const int crop = argc > 4 ? atoi(argv[4]) : 0;

    init_block_size_descriptor(4, 4, 1, false, 4, 1.0f, g_bsd);

    DDS dds(path);
    if (dds.codec != SourceCodec::BC1) {
        std::fprintf(stderr, "probe requires a BC1 source, got codec=%d\n", int(dds.codec));
        return 1;
    }
    const Level& lvl = dds.levels[std::min<size_t>(mip, dds.levels.size() - 1)];
    const int W = int(lvl.w), H = int(lvl.h);
    int nbx = (W + 3) / 4, nby = (H + 3) / 4;
    if (crop > 0) nbx = nby = std::min(nbx, crop / 4);

    long total = 0, direct_ok = 0, full3 = 0, transparent = 0, edges = 0;
    long direct_better = 0, full_better = 0, tie = 0;
    long decode_fail_full = 0;
    uint32_t worst_fe = 0;
    int worst_bx = 0, worst_by = 0;
    double direct_sse_sum = 0, full_sse_sum = 0, direct_max_sum = 0, full_max_sum = 0;
    long direct_abs_sum = 0, full_abs_sum = 0;
    long decoder_mismatch = 0;
    std::vector<uint32_t> direct_errors, full_errors;

    double direct_ns = 0, full_ns = 0;

    for (int by = 0; by < nby; by++) {
        for (int bx = 0; bx < nbx; bx++) {
            total++;
            Pixel expected[16];
            decode_source_block(dds, lvl, bx, by, expected, &decode_bc_color_scalar, nullptr, false);

            const uint64_t stride = ceildiv(lvl.w, 4);
            const Byte* src = dds.data.data() + lvl.offset + (uint64_t(by) * stride + bx) * 8;
            const bool full_block = (bx * 4 + 4 <= W) && (by * 4 + 4 <= H);
            if (!full_block) { edges++; continue; }

            const uint16_t c0 = u16(src), c1 = u16(src + 2);
            if (c0 <= c1) full3++;
            const uint32_t sel = u32(src + 4);
            bool has_transparent = false;
            if (c0 > c1) {
                // 4-colour path; selector 3 is opaque here.
            } else {
                for (int i = 0; i < 16; i++) if (((sel >> (2 * i)) & 3) == 3) has_transparent = true;
            }
            if (has_transparent) transparent++;

            Byte cand[16], full[16];
            auto a = std::chrono::steady_clock::now();
            const bool ok = native_astc_transcode_bc1_opaque(src, cand);
            auto b = std::chrono::steady_clock::now();
            direct_ns += double(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
            if (ok) direct_ok++;
            a = std::chrono::steady_clock::now();
            native_astc_encode_block(expected, 4, Quality::Balanced, full);
            b = std::chrono::steady_clock::now();
            full_ns += double(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());

            Pixel dec_direct[16], dec_full[16], dec_native[16];
            if (!decode_astc(cand, dec_direct)) { direct_errors.push_back(0xFFFFFFFFu); full_errors.push_back(0xFFFFFFFFu); continue; }
            if (!decode_astc(full, dec_full)) { decode_fail_full++; continue; }

            const uint32_t de = rgb_sse(expected, dec_direct);
            const uint32_t fe = rgb_sse(expected, dec_full);
            if (fe > worst_fe) { worst_fe = fe; worst_bx = bx; worst_by = by; }

            // E1 decoder parity: our decoder of the candidate vs astcenc's decoder
            // of the same bytes. A +-1 channel delta is the documented lerp tolerance.
            bool mismatch = false;
            if (!native_astc_decode_block(cand, 4, dec_native)) mismatch = true;
            for (int i = 0; i < 16 && !mismatch; i++) {
                const Byte* n = reinterpret_cast<const Byte*>(dec_native + i);
                const Byte* d = reinterpret_cast<const Byte*>(dec_direct + i);
                for (int c = 0; c < 4; c++) if (std::abs(int(n[c]) - int(d[c])) > 1) { mismatch = true; break; }
            }
            if (mismatch) decoder_mismatch++;
            direct_errors.push_back(de);
            full_errors.push_back(fe);
            direct_sse_sum += de;
            full_sse_sum += fe;
            uint32_t dmax = 0, fmax = 0;
            long dabs = 0, fabs = 0;
            for (int i = 0; i < 16; i++) {
                const Byte* s = reinterpret_cast<const Byte*>(expected + i);
                const Byte* dd = reinterpret_cast<const Byte*>(dec_direct + i);
                const Byte* ff = reinterpret_cast<const Byte*>(dec_full + i);
                for (int c = 0; c < 3; c++) {
                    dmax = std::max<uint32_t>(dmax, std::abs(int(s[c]) - int(dd[c])));
                    fmax = std::max<uint32_t>(fmax, std::abs(int(s[c]) - int(ff[c])));
                    dabs += std::abs(int(s[c]) - int(dd[c]));
                    fabs += std::abs(int(s[c]) - int(ff[c]));
                }
            }
            direct_abs_sum += dabs;
            full_abs_sum += fabs;
            direct_max_sum += dmax;
            full_max_sum += fmax;
            if (de < fe) direct_better++;
            else if (fe < de) full_better++;
            else tie++;

            if (csv) {
                std::printf("%d,%d,0x%04x,%d,%u,%u,%ld,%ld\n", bx, by, c0, int(ok), de, fe, dabs, fabs);
            }
        }
    }

    std::sort(direct_errors.begin(), direct_errors.end());
    std::sort(full_errors.begin(), full_errors.end());
    auto pct = [](std::vector<uint32_t>& v, double p) -> long {
        if (v.empty()) return 0;
        return long(v[std::min(v.size() - 1, size_t(p * v.size()))]);
    };
    const long n = total - edges;
    std::printf("file=%s mip=%d %dx%d blocks=%ld full4x4=%ld edge=%ld\n", path, mip, W, H, total, n, edges);
    std::printf("coverage direct_ok=%ld (%.2f%%)  three_color=%ld  cutout_s3=%ld\n",
                direct_ok, n ? 100.0 * direct_ok / n : 0.0, full3, transparent);
    std::printf("perf    direct=%.3f us/block full=%.3f us/block speedup=%.1fx\n",
                direct_ns / 1000.0 / std::max(1L, n), full_ns / 1000.0 / std::max(1L, n),
                direct_ns > 0 ? full_ns / direct_ns : 0.0);
    std::printf("quality direct RGB_SSE=%.0f MSE=%.4f MAE=%.4f p95=%ld p99=%ld maxavg=%.2f\n",
                direct_sse_sum, n ? direct_sse_sum / (3.0 * 16 * n) : 0.0,
                n ? double(direct_abs_sum) / (3.0 * 16 * n) : 0.0,
                pct(direct_errors, 0.95), pct(direct_errors, 0.99), n ? direct_max_sum / n : 0);
    std::printf("quality full   RGB_SSE=%.0f MSE=%.4f MAE=%.4f p95=%ld p99=%ld maxavg=%.2f\n",
                full_sse_sum, n ? full_sse_sum / (3.0 * 16 * n) : 0.0,
                n ? double(full_abs_sum) / (3.0 * 16 * n) : 0.0,
                pct(full_errors, 0.95), pct(full_errors, 0.99), n ? full_max_sum / n : 0);
    std::printf("choice direct_better=%ld full_better=%ld tie=%ld\n", direct_better, full_better, tie);
    std::printf("decoder native-vs-astcenc mismatches(>1)=%ld%s\n", decoder_mismatch,
                validate ? "" : " (run 'validate' to gate)");
    std::printf("astcenc decode failures on full=%ld  worst_full_block=(%d,%d) sse=%u\n",
                decode_fail_full, worst_bx, worst_by, worst_fe);
    return validate && decoder_mismatch ? 1 : 0;
}

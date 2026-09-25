// Host perf + accuracy harness for the native ASTC encoder.
//
// Encodes a crop of a DDS source with native_astc_encode_block, times it, and
// scores the emitted blocks with astcenc's own decoder (same decoder as the
// authoritative compare_tool). One binary, no intermediate files, so perf and
// accuracy are always measured against exactly the same build.
//
// Build (see tools/astc-bench.sh):
//   g++ -O2 -std=c++17 -I native/retexcon/src -I native/retexcon/include \
//       -I $ASTCENC/Source tools/hostbench/astc_measure.cpp \
//       native/retexcon/src/{astc_native,cpu,dds,astc}.cpp \
//       $ASTCENC/build/Source/libastcenc-native-static.a -lpthread
#include "astc_native.hpp"
#include "dds.hpp"

#include "astcenc_internal_entry.h"
#include "astcenc_internal.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace rtc;

static uint32_t rng_state = 0x9E3779B9u;
static uint32_t rnd() {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}
static int rnd_range(int lo, int hi) { return lo + int(rnd() % uint32_t(hi - lo + 1)); }

// Deterministic block corpus used to judge policy changes (admission gate,
// candidate count) across content types instead of a single hand-picked image.
static void make_synthetic(int W, int H, std::vector<Pixel>& img) {
    const int B = W / 4;
    for (int by = 0; by < B; by++)
        for (int bx = 0; bx < B; bx++) {
            const int family = (bx + by * B) % 7;
            int base[4];
            for (int c = 0; c < 4; c++) base[c] = rnd_range(0, 255);
            for (int ty = 0; ty < 4; ty++)
                for (int tx = 0; tx < 4; tx++) {
                    Pixel p{Byte(base[0]), Byte(base[1]), Byte(base[2]), Byte(base[3])};
                    switch (family) {
                        case 0: // smooth gradient
                            p.r = clamp8(base[0] + tx * 12);
                            p.g = clamp8(base[1] + ty * 12);
                            p.b = clamp8(base[2] + (tx + ty) * 6);
                            p.a = 255;
                            break;
                        case 1: // low-amplitude chroma (the Bug 1 case)
                            p.r = clamp8(base[0] + tx * 3);
                            p.g = clamp8(base[1] + ty * 3);
                            p.b = clamp8(base[2] + (tx - ty) * 2);
                            p.a = 255;
                            break;
                        case 2: // full random RGBA
                            p.r = Byte(rnd_range(0, 255));
                            p.g = Byte(rnd_range(0, 255));
                            p.b = Byte(rnd_range(0, 255));
                            p.a = Byte(rnd_range(0, 255));
                            break;
                        case 3: { // two flat regions
                            const bool left = tx < 2;
                            p.r = Byte(left ? base[0] : base[0] ^ 0x80);
                            p.g = Byte(left ? base[1] : base[1] ^ 0x40);
                            p.b = Byte(left ? base[2] : base[2] ^ 0x20);
                            p.a = 255;
                            break;
                        }
                        case 4: // opaque RGB with an alpha ramp
                            p.r = Byte(base[0]);
                            p.g = Byte(base[1]);
                            p.b = Byte(base[2]);
                            p.a = clamp8(ty * 80);
                            break;
                        case 5: { // diagonal edge
                            const bool upper = tx + ty < 4;
                            p.r = Byte(upper ? 200 : 30);
                            p.g = Byte(upper ? 200 : 30);
                            p.b = Byte(upper ? 30 : 200);
                            p.a = 255;
                            break;
                        }
                        default: // near-constant with tiny noise
                            p.r = clamp8(base[0] + rnd_range(-2, 2));
                            p.g = clamp8(base[1] + rnd_range(-2, 2));
                            p.b = clamp8(base[2] + rnd_range(-2, 2));
                            p.a = 255;
                            break;
                    }
                    img[size_t(by * 4 + ty) * W + bx * 4 + tx] = p;
                }
        }
}

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "/tmp/opencode/big_rgba.dds";
    int crop = argc > 2 ? atoi(argv[2]) : 256;
    int trials = argc > 3 ? atoi(argv[3]) : 5;
    int quality_i = argc > 4 ? atoi(argv[4]) : 1;
    Quality quality = quality_i == 0 ? Quality::Fast
                    : quality_i == 2 ? Quality::Best : Quality::Balanced;

    int W = 0, H = 0;
    std::vector<Pixel> img;
    if (std::strcmp(path, "synthetic") == 0) {
        W = H = crop > 0 ? crop : 512;
        W &= ~3; H &= ~3;
        img.assign(size_t(W) * H, Pixel{0, 0, 0, 255});
        make_synthetic(W, H, img);
        path = "synthetic-corpus";
    } else {
        DDS dds(path);
        const Level& lvl = dds.levels.front();
        W = int(lvl.w); H = int(lvl.h);
        if (crop) W = H = crop;
        const int sf = source_footprint(dds.codec);
        img.assign(size_t(W) * H, Pixel{0, 0, 0, 255});
        BCColorDecoder dec = &decode_bc_color_scalar;
        const int nbx = (W + sf - 1) / sf, nby = (H + sf - 1) / sf;
        for (int by = 0; by < nby; by++) {
            for (int bx = 0; bx < nbx; bx++) {
                Pixel blk[100];
                decode_source_block(dds, lvl, bx, by, blk, dec, nullptr, true);
                for (int ty = 0; ty < sf; ty++)
                    for (int tx = 0; tx < sf; tx++) {
                        int px = bx * sf + tx, py = by * sf + ty;
                        if (px < W && py < H) img[size_t(py) * W + px] = blk[ty * sf + tx];
                    }
            }
        }
    }

    const int obx = W / 4, oby = H / 4;
    const int block_count = obx * oby;
    std::vector<std::array<Pixel, 16>> blocks(block_count);
    for (int by = 0; by < oby; by++)
        for (int bx = 0; bx < obx; bx++)
            for (int ty = 0; ty < 4; ty++)
                for (int tx = 0; tx < 4; tx++)
                    blocks[by * obx + bx][ty * 4 + tx] = img[size_t(by * 4 + ty) * W + bx * 4 + tx];

    std::vector<std::array<Byte, 16>> encoded(block_count);
    double best_ms = 1e18;
    for (int t = 0; t < trials; t++) {
        auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < block_count; i++)
            native_astc_encode_block(blocks[i].data(), 4, quality, encoded[i].data());
        auto t1 = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (ms < best_ms) best_ms = ms;
    }

    static block_size_descriptor bsd;
    init_block_size_descriptor(4, 4, 1, false, 4, 1.0f, bsd);

    double rgb_se = 0, rgb_mae = 0, rgba_se = 0, rgba_mae = 0, rgb_max = 0;
    long rgb_n = 0, rgba_n = 0;
    int n2p = 0, n052 = 0, n053 = 0;
    for (int by = 0; by < oby; by++) {
        for (int bx = 0; bx < obx; bx++) {
            const Byte* bp = encoded[by * obx + bx].data();
            const unsigned pc = (bp[1] >> 3) & 3u;
            if (pc == 1) {
                n2p++;
                unsigned pc_mode = unsigned(bp[0]) | (unsigned(bp[1] & 7) << 8);
                if (pc_mode == 0x052) n052++;
                else if (pc_mode == 0x053) n053++;
            }
            symbolic_compressed_block scb;
            physical_to_symbolic(bsd, bp, scb);
            if (scb.block_type == SYM_BTYPE_ERROR) continue;
            image_block blk;
            memset(&blk, 0, sizeof(blk));
            blk.texel_count = 16;
            blk.decode_unorm8 = true;
            decompress_symbolic_block(ASTCENC_PRF_LDR, bsd, 0, 0, 0, scb, blk);
            for (int ty = 0; ty < 4; ty++)
                for (int tx = 0; tx < 4; tx++) {
                    const int x = bx * 4 + tx, y = by * 4 + ty;
                    const Pixel& src = img[size_t(y) * W + x];
                    const int r = int(blk.data_r[ty * 4 + tx] * 255.0f + 0.5f);
                    const int g = int(blk.data_g[ty * 4 + tx] * 255.0f + 0.5f);
                    const int b = int(blk.data_b[ty * 4 + tx] * 255.0f + 0.5f);
                    const int a = int(blk.data_a[ty * 4 + tx] * 255.0f + 0.5f);
                    const int dr = r - src.r, dg = g - src.g, db = b - src.b, da = a - src.a;
                    rgb_se += dr * dr + dg * dg + db * db;
                    rgb_mae += abs(dr) + abs(dg) + abs(db);
                    rgba_se += dr * dr + dg * dg + db * db + da * da;
                    rgba_mae += abs(dr) + abs(dg) + abs(db) + abs(da);
                    rgb_max = std::max(rgb_max, double(std::max(std::max(abs(dr), abs(dg)), abs(db))));
                    rgb_n += 3;
                    rgba_n += 4;
                }
        }
    }

    printf("file=%s crop=%d blocks=%d quality=%d\n", path, crop, block_count, quality_i);
    printf("perf   best=%.2f ms  %.2f us/block  (%.2f x original)\n",
           best_ms, best_ms * 1000.0 / block_count, (best_ms * 1000.0 / block_count) / 1.59);
    printf("quality MAE=%.4f max=%.0f psnr=%.2fdB  RGBA_MAE=%.4f\n",
           rgb_mae / rgb_n, rgb_max, 10 * log10(255 * 255 / (rgb_se / rgb_n)), rgba_mae / rgba_n);
    printf("modes   2P=%d (0x052=%d 0x053=%d)\n", n2p, n052, n053);
    return 0;
}

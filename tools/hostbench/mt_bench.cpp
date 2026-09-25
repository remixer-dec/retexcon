// Multithreaded ASTC-4x4 encode scaling bench (mip0 of a DDS, native encoder
// only, no ETC, no mip generation). Per-thread-count us/block and speedup.
#include "astc_native.hpp"
#include "dds.hpp"
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

using namespace rtc;

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "/tmp/opencode/big_rgba.dds";
    int trials = argc > 2 ? atoi(argv[2]) : 3;
    DDS dds(path);
    const Level& lvl = dds.levels.front();
    const int W = int(lvl.w), H = int(lvl.h);
    const int sf = source_footprint(dds.codec);
    std::vector<Pixel> img(size_t(W) * H);
    for (int by = 0; by < H / sf; by++)
        for (int bx = 0; bx < W / sf; bx++) {
            Pixel blk[100];
            decode_source_block(dds, lvl, bx, by, blk, &decode_bc_color_scalar, nullptr, true);
            for (int ty = 0; ty < sf; ty++)
                for (int tx = 0; tx < sf; tx++)
                    img[size_t(by * sf + ty) * W + bx * sf + tx] = blk[ty * sf + tx];
        }
    const int obx = W / 4, oby = H / 4, n = obx * oby;
    std::vector<std::array<Pixel, 16>> blocks(n);
    for (int by = 0; by < oby; by++)
        for (int bx = 0; bx < obx; bx++)
            for (int ty = 0; ty < 4; ty++)
                for (int tx = 0; tx < 4; tx++)
                    blocks[by * obx + bx][ty * 4 + tx] = img[size_t(by * 4 + ty) * W + bx * 4 + tx];
    std::vector<std::array<Byte, 16>> out(n);

    double base = 0;
    printf("%s %dx%d blocks=%d quality=balanced threads=[1 2 4 8]\n", path, W, H, n);
    for (int T : {1, 2, 4, 8}) {
        double best = 1e18;
        for (int t = 0; t < trials; t++) {
            std::vector<std::thread> pool;
            auto t0 = std::chrono::steady_clock::now();
            for (int w = 0; w < T; w++)
                pool.emplace_back([&, w] {
                    for (int i = w; i < n; i += T)
                        native_astc_encode_block(blocks[i].data(), 4, Quality::Balanced, out[i].data());
                });
            for (auto& th : pool) th.join();
            auto t1 = std::chrono::steady_clock::now();
            best = std::min(best, std::chrono::duration<double, std::milli>(t1 - t0).count());
        }
        if (T == 1) base = best;
        printf("threads=%d  %8.1f ms  %6.2f us/block  speedup=%.2fx\n",
               T, best, best * 1000.0 / n, base / best);
    }
    return 0;
}

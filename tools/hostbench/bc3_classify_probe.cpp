// bc3_classify_probe - DUALPLANE.md "next lever" classification-only probe.
//
// Over a BC2/BC3 corpus, for every full 4x4 block, classifies the source
// structure and, for multilevel alpha, computes the cheap shared-grid alpha
// lower bound grouped by BC colour selector:
//
//   E_alpha,min = sum_c ( sum_{i in c} a_i^2 - (sum_{i in c} a_i)^2 / n_c )
//
// which is the alpha SSE that remains even if every colour-selector group could
// pick its own ideal constant alpha. Passing it is permission to try a shared
// weight grid, not proof it works. No packer is implemented here.
#include "dds.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

using namespace rtc;

struct Bc3 {
    Byte alpha[16];
    Pixel rgb[16];
    uint8_t selector[16];
};

static void decode_bc3(const Byte* block, Bc3& out) {
    // BC3 alpha half (8-value or 6-value + 0/255).
    Byte palette[8];
    const Byte a0 = block[0], a1 = block[1];
    palette[0] = a0; palette[1] = a1;
    if (a0 > a1) for (int i = 2; i < 8; i++) palette[i] = Byte(((8 - i) * int(a0) + (i - 1) * int(a1)) / 7);
    else { for (int i = 2; i < 6; i++) palette[i] = Byte(((6 - i) * int(a0) + (i - 1) * int(a1)) / 5); palette[6] = 0; palette[7] = 255; }
    uint64_t abits = 0;
    for (int k = 0; k < 6; k++) abits |= uint64_t(block[2 + k]) << (8 * k);

    // BC3 colour half: always decoded four-colour.
    const uint16_t c0 = u16(block + 8), c1 = u16(block + 10);
    auto expand = [](uint16_t color) -> Pixel {
        const int r = (color >> 11) & 31, g = (color >> 5) & 63, b = color & 31;
        return {Byte((r << 3) | (r >> 2)), Byte((g << 2) | (g >> 4)), Byte((b << 3) | (b >> 2)), 255};
    };
    const Pixel p0 = expand(c0), p1 = expand(c1);
    Pixel cpal[4] = {p0, p1,
                     {Byte((2 * int(p0.r) + p1.r) / 3), Byte((2 * int(p0.g) + p1.g) / 3), Byte((2 * int(p0.b) + p1.b) / 3), 255},
                     {Byte((int(p0.r) + 2 * int(p1.r)) / 3), Byte((int(p0.g) + 2 * int(p1.g)) / 3), Byte((int(p0.b) + 2 * int(p1.b)) / 3), 255}};
    const uint32_t cbits = u32(block + 12);
    for (int i = 0; i < 16; i++) {
        out.alpha[i] = palette[(abits >> (3 * i)) & 7u];
        out.selector[i] = uint8_t((cbits >> (2 * i)) & 3u);
        out.rgb[i] = cpal[out.selector[i]];
    }
}

static bool same_rgb(const Pixel& a, const Pixel& b) { return a.r == b.r && a.g == b.g && a.b == b.b; }

// E_alpha,min grouped by BC colour selector (4 groups).
static uint64_t shared_grid_bound(const Bc3& b) {
    uint64_t total = 0;
    for (int c = 0; c < 4; c++) {
        uint64_t sum = 0, sq = 0;
        int n = 0;
        for (int i = 0; i < 16; i++) if (b.selector[i] == c) { sum += b.alpha[i]; sq += uint64_t(b.alpha[i]) * b.alpha[i]; n++; }
        if (n) total += sq - sum * sum / uint64_t(n);
    }
    return total;
}

// Per-texel shared-grid bound: group by exact decoded RGB value, the tightest
// "alpha must follow colour" test available from BC without packing. Reported
// alongside to show how much of the colour-selector bound is grid granularity.
static uint64_t shared_grid_bound_rgb(const Bc3& b) {
    uint64_t total = 0;
    bool used[16] = {};
    for (int i = 0; i < 16; i++) {
        if (used[i]) continue;
        int n = 0; uint64_t sum = 0, sq = 0;
        for (int j = 0; j < 16; j++) if (!used[j] && same_rgb(b.rgb[i], b.rgb[j])) { used[j] = true; sum += b.alpha[j]; sq += uint64_t(b.alpha[j]) * b.alpha[j]; n++; }
        total += sq - sum * sum / uint64_t(n);
    }
    return total;
}

static const char* class_name(int c) {
    switch (c) {
        case 0: return "opaque";
        case 1: return "const_alpha";
        case 2: return "binary_two_tone";
        case 3: return "binary_multi_rgb";
        case 4: return "const_rgb_var_a";
        case 5: return "shared_grid";
        case 6: return "independent";
        default: return "?";
    }
}

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "/tmp/opencode/pathway/e5/big_rgba_bc3.dds";
    const int mip = argc > 2 ? atoi(argv[2]) : 0;
    const uint64_t budget = argc > 3 ? uint64_t(atoll(argv[3])) : 512;

    DDS dds(path);
    if (dds.codec != SourceCodec::BC2 && dds.codec != SourceCodec::BC3) {
        std::fprintf(stderr, "probe requires a BC2/BC3 source, got codec=%d\n", int(dds.codec));
        return 1;
    }
    const Level& lvl = dds.levels[std::min<size_t>(mip, dds.levels.size() - 1)];
    const int W = int(lvl.w), H = int(lvl.h);
    const int nbx = (W + 3) / 4, nby = (H + 3) / 4;
    const uint64_t stride = ceildiv(lvl.w, 4);

    long counts[7]{};
    long multilevel = 0;
    std::vector<uint64_t> bounds;       // colour-selector bound, multilevel only
    std::vector<uint64_t> bounds_rgb;   // decoded-RGB bound, multilevel only
    std::vector<int> group_max_range;   // worst within-selector alpha range
    long thresholds[7]{};
    const uint64_t edges[7] = {0, 64, 256, 1024, 4096, 16384, 65536};

    for (int by = 0; by < nby; by++) for (int bx = 0; bx < nbx; bx++) {
        if (!((bx * 4 + 4 <= W) && (by * 4 + 4 <= H))) continue;
        const Byte* block = dds.data.data() + lvl.offset + (uint64_t(by) * stride + bx) * 16;
        Bc3 b;
        decode_bc3(block, b);

        bool opaque = true, binary = true, constant_rgb = true, two_tone = true;
        int distinct_alpha = 0; Byte seen_a[16];
        int distinct_rgb = 0; Pixel seen_rgb[16];
        for (int i = 0; i < 16; i++) {
            opaque &= b.alpha[i] == 255;
            binary &= (b.alpha[i] == 0 || b.alpha[i] == 255);
            constant_rgb &= same_rgb(b.rgb[i], b.rgb[0]);
            bool fa = false; for (int j = 0; j < distinct_alpha; j++) if (seen_a[j] == b.alpha[i]) { fa = true; break; }
            if (!fa) seen_a[distinct_alpha++] = b.alpha[i];
            bool fr = false; for (int j = 0; j < distinct_rgb; j++) if (same_rgb(seen_rgb[j], b.rgb[i])) { fr = true; break; }
            if (!fr) seen_rgb[distinct_rgb++] = b.rgb[i];
        }
        two_tone = distinct_rgb <= 2;
        const bool constant_alpha = distinct_alpha <= 1;

        int cls;
        if (opaque) cls = 0;
        else if (constant_alpha) cls = 1;
        else if (binary) cls = two_tone ? 2 : 3;
        else if (constant_rgb) cls = 4;
        else {
            multilevel++;
            const uint64_t bound = shared_grid_bound(b);
            const uint64_t bound_rgb = shared_grid_bound_rgb(b);
            bounds.push_back(bound);
            bounds_rgb.push_back(bound_rgb);
            int worst = 0;
            for (int c = 0; c < 4; c++) {
                int lo = 255, hi = 0;
                for (int i = 0; i < 16; i++) if (b.selector[i] == c) { lo = std::min(lo, int(b.alpha[i])); hi = std::max(hi, int(b.alpha[i])); }
                if (hi) worst = std::max(worst, hi - lo);
            }
            group_max_range.push_back(worst);
            cls = bound <= budget ? 5 : 6;
        }
        counts[cls]++;
    }

    long total = 0; for (long c : counts) total += c;
    std::printf("file=%s mip=%d %dx%d full4x4=%ld budget=%llu\n", path, mip, W, H, total, (unsigned long long)budget);
    std::printf("%-16s %8s %7s\n", "class", "blocks", "pct");
    for (int c = 0; c < 7; c++)
        std::printf("%-16s %8ld %6.2f%%\n", class_name(c), counts[c], total ? 100.0 * counts[c] / total : 0.0);

    if (!bounds.empty()) {
        std::vector<uint64_t> sorted = bounds;
        std::sort(sorted.begin(), sorted.end());
        auto pct = [&](double p) { return sorted[size_t(p * (sorted.size() - 1))]; };
        std::printf("multilevel=%ld  colour-selector bound per block: "
                    "min=%llu p25=%llu median=%llu p75=%llu p90=%llu max=%llu\n",
                    multilevel,
                    (unsigned long long)sorted.front(), (unsigned long long)pct(0.25),
                    (unsigned long long)pct(0.50), (unsigned long long)pct(0.75),
                    (unsigned long long)pct(0.90), (unsigned long long)sorted.back());
        for (int e = 0; e < 7; e++) thresholds[e] = 0;
        for (uint64_t v : bounds) for (int e = 6; e >= 0; e--) if (v >= edges[e]) { thresholds[e]++; break; }
        std::printf("colour-selector bound buckets (value >= edge):");
        for (int e = 0; e < 7; e++) std::printf("  >=%llu:%ld", (unsigned long long)edges[e], thresholds[e]);
        std::printf("\n");
        uint64_t sum_rgb = 0; for (uint64_t v : bounds_rgb) sum_rgb += v;
        std::printf("decoded-RGB bound: sum=%llu mean=%.1f (vs colour-selector sum=%llu mean=%.1f)\n",
                    (unsigned long long)sum_rgb, double(sum_rgb) / bounds_rgb.size(),
                    (unsigned long long)([&]{ uint64_t s = 0; for (uint64_t v : bounds) s += v; return s; })(),
                    double([&]{ uint64_t s = 0; for (uint64_t v : bounds) s += v; return s; }()) / bounds.size());
        std::vector<int> ranges = group_max_range;
        std::sort(ranges.begin(), ranges.end());
        auto rpct = [&](double p) { return ranges[size_t(p * (ranges.size() - 1))]; };
        std::printf("worst within-selector alpha range: median=%d p90=%d max=%d\n",
                    rpct(0.50), rpct(0.90), ranges.back());
    }
    return 0;
}

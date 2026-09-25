// dual_alpha_probe - PATHWAY.md multilevel-alpha direct candidate experiment.
//
// For every full 4x4 BC2/BC3 block it builds a direct sparse dual-plane ASTC
// candidate that puts the BC colour half on weight plane 1 and the BC alpha
// half on weight plane 2, then decodes the packed bytes with astcenc's
// independent decoder and scores RGB and alpha against the decoded BC source.
// The full native encoder is decoded the same way as the control.
//
// Weight-plane modes considered:
//   0x79d  3x2 grid, 2 planes, QUANT_12 weights (12 levels), QUANT_256 endpoints
//   0x72d  2x3 grid, 2 planes, QUANT_10 weights (10 levels), QUANT_256 endpoints
//   0x443  4x4 grid, 2 planes, QUANT_6  weights (6 levels),  QUANT_8 endpoints
//   0x452  4x4 grid, 2 planes, QUANT_5  weights (5 levels),  QUANT_16 endpoints
//
// Build: tools/hostbench/build_pathway_tools.sh (adds it to the tool set),
// or see the command in PATHWAY.md.
#include "astc_native.hpp"
#include "astc_ise.hpp"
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

static void dump_symbolic(const Byte in[16], const char* tag) {
    symbolic_compressed_block scb;
    physical_to_symbolic(g_bsd, in, scb);
    std::printf("%s: type=%d block_mode=0x%x part=%d plane2=%d quant=%d\n",
                tag, scb.block_type, scb.block_mode, scb.partition_count,
                scb.plane2_component, int(scb.quant_mode));
    if (scb.block_type != SYM_BTYPE_NONCONST) return;
    const auto& bm = g_bsd.get_block_mode(scb.block_mode);
    const auto& di = g_bsd.get_decimation_info(bm.decimation_mode);
    std::printf("  color_values[0]:");
    for (int i = 0; i < 8; i++) std::printf(" %d", scb.color_values[0][i]);
    std::printf("\n  weights(n=%d):", di.weight_count);
    for (int i = 0; i < di.weight_count && i < 8; i++) std::printf(" %d", scb.weights[i]);
    std::printf(" | plane2:");
    for (int i = 0; i < di.weight_count && i < 8; i++) std::printf(" %d", scb.weights[i + WEIGHTS_PLANE2_OFFSET]);
    std::printf("\n");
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

// ---------------------------------------------------------------------------
// Mode table
// ---------------------------------------------------------------------------
const int VALUES12[12] = {0, 5, 11, 17, 23, 28, 36, 41, 47, 53, 59, 64};
const int VALUES10[10] = {0, 7, 14, 21, 28, 36, 43, 50, 57, 64};
const int VALUES6[6]   = {0, 12, 25, 39, 52, 64};
const int VALUES5[5]   = {0, 16, 32, 48, 64};
const uint8_t SCRAMBLE12[12] = {0, 4, 8, 2, 6, 10, 11, 7, 3, 9, 5, 1};
const uint8_t SCRAMBLE10[10] = {0, 2, 4, 6, 8, 9, 7, 5, 3, 1};
const uint8_t SCRAMBLE6[6]   = {0, 2, 4, 5, 3, 1};

// Endpoint quantization: Q256 is raw 8-bit, Q16/Q8 are the astcenc linear ramps.
enum class EndpointQuant { Q256, Q16, Q8 };
static Byte snap_endpoint(EndpointQuant q, int value) {
    switch (q) {
        case EndpointQuant::Q256: return Byte(value);
        case EndpointQuant::Q16:  return Byte(((value * 15 + 127) / 255) * 17);
        default: {  // Q8
            static const uint8_t un[8] = {0, 36, 73, 109, 146, 182, 219, 255};
            int best = 0, bestd = 1 << 20;
            for (int i = 0; i < 8; i++) { int d = std::abs(value - int(un[i])); if (d < bestd) { bestd = d; best = i; } }
            return un[best];
        }
    }
}

struct Mode {
    uint16_t block_mode;
    int bits, count, trits, quints;
    const int* values;
    const uint8_t* scramble;
    int wx, wy;
    EndpointQuant ep;
};
static const Mode MODES[] = {
    {0x79d, 2, 12, 1, 0, VALUES12, SCRAMBLE12, 3, 2, EndpointQuant::Q256},
    {0x72d, 1, 10, 0, 1, VALUES10, SCRAMBLE10, 2, 3, EndpointQuant::Q256},
    {0x443, 1, 6, 1, 0, VALUES6, SCRAMBLE6, 4, 4, EndpointQuant::Q8},
    {0x452, 0, 5, 0, 1, VALUES5, nullptr, 4, 4, EndpointQuant::Q16},
};

// ---------------------------------------------------------------------------
// Weight grid interpolation (ASTC spec / astcenc init_decimation_info_2d)
// ---------------------------------------------------------------------------
struct Grid {
    int nnodes;
    int count[16];
    int node[16][4];
    int coef[16][4];
};

static void build_grid(int wx, int wy, Grid& g) {
    const int texels = 4;
    const int sx = (1024 + texels / 2) / (texels - 1);
    const int sy = (1024 + texels / 2) / (texels - 1);
    g.nnodes = wx * wy;
    for (int i = 0; i < 16; i++) g.count[i] = 0;
    for (int y = 0; y < texels; y++) {
        for (int x = 0; x < texels; x++) {
            int xw = (sx * x * (wx - 1) + 32) >> 6;
            int yw = (sy * y * (wy - 1) + 32) >> 6;
            xw = std::min(xw, (wx - 1) * 16);
            yw = std::min(yw, (wy - 1) * 16);
            const int xf = xw & 15, yf = yw & 15;
            const int xi = xw >> 4, yi = yw >> 4;
            const int q0 = xi + yi * wx, q1 = q0 + 1, q2 = q0 + wx, q3 = q2 + 1;
            const int prod = xf * yf;
            const int w3 = (prod + 8) >> 4;
            const int w1 = xf - w3;
            const int w2 = yf - w3;
            const int w0 = 16 - xf - yf + w3;
            const int coefs[4] = {w0, w1, w2, w3};
            const int nodes[4] = {q0, q1, q2, q3};
            const int texel = y * 4 + x;
            for (int k = 0; k < 4; k++) {
                if (!coefs[k]) continue;
                const int slot = g.count[texel]++;
                g.node[texel][slot] = nodes[k];
                g.coef[texel][slot] = coefs[k];
            }
        }
    }
}

static Pixel interpolate(const Pixel& low, const Pixel& high, int weight) {
    Pixel result;
    const Byte* first = reinterpret_cast<const Byte*>(&low);
    const Byte* last = reinterpret_cast<const Byte*>(&high);
    Byte* channels = reinterpret_cast<Byte*>(&result);
    for (int c = 0; c < 4; c++) channels[c] = Byte((first[c] * (64 - weight) + last[c] * weight + 32) >> 6);
    return result;
}

static int plane_weight(const Grid& g, int texel, const Byte* grid, const int* values) {
    int sum = 8;
    for (int k = 0; k < g.count[texel]; k++) sum += g.coef[texel][k] * values[grid[g.node[texel][k]]];
    return sum >> 4;
}

// Coordinate descent for one plane: choose each node's level to minimise the
// plane error against the source texels it influences. Plane 0 = RGB, 1 = alpha.
static void fit_plane(const Pixel* src, const Pixel& low, const Pixel& high, int plane,
                      const Grid& g, const int* values, int count, Byte* grid) {
    for (int i = 0; i < 16; i++) grid[i] = 0;
    // affected texels per node
    std::vector<std::vector<int>> affected(g.nnodes);
    for (int t = 0; t < 16; t++)
        for (int k = 0; k < g.count[t]; k++) affected[g.node[t][k]].push_back(t);
    for (int pass = 0; pass < 4; pass++) {
        bool changed = false;
        for (int node = 0; node < g.nnodes; node++) {
            const int previous = grid[node];
            int best = previous;
            uint32_t best_err = UINT32_MAX;
            for (int lvl = 0; lvl < count; lvl++) {
                grid[node] = Byte(lvl);
                uint32_t err = 0;
                for (int t : affected[node]) {
                    const Pixel dec = interpolate(low, high, plane_weight(g, t, grid, values));
                    if (plane == 0) err += rgb_sse(src + t, &dec);
                    else { const int d = int(src[t].a) - dec.a; err += uint32_t(d * d); }
                }
                if (err < best_err) { best_err = err; best = lvl; }
            }
            grid[node] = Byte(best);
            if (best != previous) changed = true;
        }
        if (!changed) break;
    }
}

// True number of bits pack() advances for `count` ISE characters. ise::bit_count
// is only correct when the tail group is 0 or 1 characters; tail groups of 2+
// need the full trit/quint bit split, which this mirrors.
static int real_wbits(const ise::Format& f, int count) {
    const int bits = f.bits;
    int position = 0, index = 0;
    if (f.trits) {
        for (int g = 0; g < count / 5; g++) { position += 5 * bits + 8; index += 5; }
        if (index < count) {
            static const int tbits[4] = {2, 2, 1, 2};
            for (int j = 0; j < count - index; j++) position += bits + tbits[j];
        }
    } else if (f.quints) {
        for (int g = 0; g < count / 3; g++) { position += 3 * bits + 7; index += 3; }
        if (index < count) {
            static const int qbits[3] = {3, 2, 2};
            for (int j = 0; j < count - index; j++) position += bits + qbits[j];
        }
    } else {
        position = count * bits;
    }
    return position;
}

// Pack a dual-plane 1-partition CEM12 block. Endpoints are Q256 8-bit raw
// (channel-interleaved pairs), weights are node-interleaved ISE at the top.
static void pack_dual(const Mode& m, const Grid& g, const Pixel& low, const Pixel& high,
                      const Byte* colour_grid, const Byte* alpha_grid, Byte out[16]) {
    std::memset(out, 0, 16);
    for (int bit = 0; bit < 11; bit++) if (m.block_mode & (1u << bit)) out[bit / 8] |= Byte(1u << (bit % 8));
    // partition_count-1 = 0 at 11..12; CEM12 at 13..16
    const unsigned cem = 12;
    for (int bit = 0; bit < 4; bit++) if (cem & (1u << bit)) {
        const int p = 13 + bit;
        out[p / 8] |= Byte(1u << (p % 8));
    }
    const Byte* first = reinterpret_cast<const Byte*>(&low);
    const Byte* last = reinterpret_cast<const Byte*>(&high);
    const int epwidth = m.ep == EndpointQuant::Q256 ? 8 : (m.ep == EndpointQuant::Q16 ? 4 : 3);
    auto ep_index = [&](Byte value) -> int {
        if (m.ep == EndpointQuant::Q256) return value;
        if (m.ep == EndpointQuant::Q16) return (int(value) + 8) / 17;
        static const uint8_t un[8] = {0, 36, 73, 109, 146, 182, 219, 255};
        int best = 0, bestd = 1 << 20;
        for (int i = 0; i < 8; i++) { int d = std::abs(int(value) - int(un[i])); if (d < bestd) { bestd = d; best = i; } }
        return best;
    };
    for (int c = 0; c < 4; c++) {
        const int fv = ep_index(first[c]), lv = ep_index(last[c]);
        for (int bit = 0; bit < epwidth; bit++) {
            if (fv & (1u << bit)) { const int p = 17 + (2 * c) * epwidth + bit; out[p / 8] |= Byte(1u << (p % 8)); }
            if (lv & (1u << bit)) { const int p = 17 + (2 * c + 1) * epwidth + bit; out[p / 8] |= Byte(1u << (p % 8)); }
        }
    }
    const ise::Format fmt{m.bits, m.trits, m.quints};
    const int real_count = 2 * m.wx * m.wy;
    const int wbits = real_wbits(fmt, real_count);
    const int component_pos = 128 - wbits - 2;
    for (int bit = 0; bit < 2; bit++) if (3u & (1u << bit)) {
        const int p = component_pos + bit;
        out[p / 8] |= Byte(1u << (p % 8));
    }
    std::array<uint8_t, 64> seq{};
    for (int node = 0; node < g.nnodes; node++) {
        seq[2 * node] = m.scramble ? m.scramble[colour_grid[node]] : colour_grid[node];
        seq[2 * node + 1] = m.scramble ? m.scramble[alpha_grid[node]] : alpha_grid[node];
    }
    ise::pack(fmt, real_count, seq.data(), out, 0, true);
}

// Build a direct candidate for one BC2/BC3 block. Returns mode index or -1.
static int build_candidate(const Mode& m, const Grid& g, const Byte* block, const Pixel* src,
                           Byte out[16]) {
    // BC3 (DXT5) stores the alpha half first (bytes 0..7) and the four-colour
    // BC1 colour half second (bytes 8..15).
    const uint16_t c0 = u16(block + 8), c1 = u16(block + 10);
    auto expand = [](uint16_t color) -> Pixel {
        const int r = (color >> 11) & 31, gg = (color >> 5) & 63, b = color & 31;
        return {Byte((r << 3) | (r >> 2)), Byte((gg << 2) | (gg >> 4)), Byte((b << 3) | (b >> 2)), 255};
    };
    Pixel colour0 = expand(c0), colour1 = expand(c1);
    // Order the pair by rgb sum so astcenc never applies blue contraction.
    bool swapped = false;
    if (int(colour0.r) + colour0.g + colour0.b > int(colour1.r) + colour1.g + colour1.b) {
        std::swap(colour0, colour1); swapped = true;
    }
    // BC3 alpha half (a0 > a1, eight-value mode only).
    const Byte a0 = block[0], a1 = block[1];
    if (a0 <= a1) return -1;
    Byte colour_grid[16]{}, alpha_grid[16]{};

    Pixel low{snap_endpoint(m.ep, colour0.r), snap_endpoint(m.ep, colour0.g),
              snap_endpoint(m.ep, colour0.b), a0};
    Pixel high{snap_endpoint(m.ep, colour1.r), snap_endpoint(m.ep, colour1.g),
               snap_endpoint(m.ep, colour1.b), a1};
    fit_plane(src, low, high, 0, g, m.values, m.count, colour_grid);
    fit_plane(src, low, high, 1, g, m.values, m.count, alpha_grid);
    if (swapped) {
        for (int i = 0; i < g.nnodes; i++) {
            colour_grid[i] = Byte(m.count - 1 - colour_grid[i]);
            alpha_grid[i] = Byte(m.count - 1 - alpha_grid[i]);
        }
    }
    pack_dual(m, g, low, high, colour_grid, alpha_grid, out);
    return 0;
}

// Synthetic self-test: patterns that are exactly representable by the candidate
// must decode back near-exactly. If they do not, the bitstream or fit is wrong.
static int synth_test() {
    init_block_size_descriptor(4, 4, 1, false, 4, 1.0f, g_bsd);
    Grid grids[4];
    for (int k = 0; k < 4; k++) build_grid(MODES[k].wx, MODES[k].wy, grids[k]);
    const Pixel colour{200, 100, 50, 255};
    for (int pattern = 0; pattern < 3; pattern++) {
        Byte block[16]{};
        block[0] = 255; block[1] = 0;  // BC3 8-value alpha, a0 > a1
        // colour half: constant grey-ish endpoints, selectors all 0
        const uint16_t c = (25 << 11) | (25 << 5) | 6;  // (200,100,48)
        block[8] = Byte(c); block[9] = Byte(c >> 8);
        block[10] = Byte(c); block[11] = Byte(c >> 8);
        Pixel src[16];
        for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {
            int i;
            if (pattern == 0) i = x * 7 / 3;          // horizontal ramp
            else if (pattern == 1) i = y * 7 / 3;     // vertical ramp
            else i = (x + y) * 7 / 6;                 // diagonal ramp
            const int bit = 3 * (y * 4 + x);
            block[2 + bit / 8] |= Byte((i & 7) << (bit % 8));
            const int alpha = (255 * (7 - i) + 0 * i) / 7;
            src[y * 4 + x] = Pixel{colour.r, colour.g, colour.b, Byte(alpha)};
        }
        for (size_t mi = 0; mi < sizeof(MODES) / sizeof(MODES[0]); mi++) {
            Byte cand[16];
            if (build_candidate(MODES[mi], grids[mi], block, src, cand) != 0) continue;
            Pixel dec[16];
            if (!decode_astc(cand, dec)) { std::printf("pattern %d mode 0x%x DECODE FAIL\n", pattern, MODES[mi].block_mode); continue; }
            std::printf("pattern %d mode 0x%x: alpha_SSE=%u rgb_SSE=%u | src/dec alpha:",
                        pattern, MODES[mi].block_mode, alpha_sse(src, dec), rgb_sse(src, dec));
            for (int t = 0; t < 4; t++) std::printf(" %d/%d", src[t].a, dec[t].a);
            std::printf("\n");
        }
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "synth") == 0) return synth_test();
    const char* path = argc > 1 ? argv[1] : "/tmp/opencode/pathway/e5/big_rgba_bc3.dds";
    const int mip = argc > 2 ? atoi(argv[2]) : 0;
    const int crop = argc > 3 ? atoi(argv[3]) : 0;
    const bool dump = argc > 4 && std::strcmp(argv[4], "dump") == 0;
    int dumped = 0;

    init_block_size_descriptor(4, 4, 1, false, 4, 1.0f, g_bsd);

    DDS dds(path);
    if (dds.codec != SourceCodec::BC2 && dds.codec != SourceCodec::BC3) {
        std::fprintf(stderr, "probe requires a BC2/BC3 source, got codec=%d\n", int(dds.codec));
        return 1;
    }
    const Level& lvl = dds.levels[std::min<size_t>(mip, dds.levels.size() - 1)];
    const int W = int(lvl.w), H = int(lvl.h);
    int nbx = (W + 3) / 4, nby = (H + 3) / 4;
    if (crop > 0) nbx = nby = std::min(nbx, crop / 4);
    const uint64_t stride = ceildiv(lvl.w, 4);

    struct Acc {
        long blocks = 0, emitted = 0, decode_fail = 0;
        uint64_t d_rgb = 0, d_a = 0;
        long d_better = 0, f_better = 0, tie = 0;
        double cand_ns = 0;
    };
    std::vector<Acc> acc(4);
    uint64_t full_rgb = 0, full_a = 0;
    double full_ns = 0, full_blocks = 0;

    Grid grids[4];
    for (int k = 0; k < 4; k++) build_grid(MODES[k].wx, MODES[k].wy, grids[k]);

    for (int by = 0; by < nby; by++) {
        for (int bx = 0; bx < nbx; bx++) {
            const bool full_block = (bx * 4 + 4 <= W) && (by * 4 + 4 <= H);
            if (!full_block) continue;
            Pixel src[16];
            decode_source_block(dds, lvl, bx, by, src, &decode_bc_color_scalar, nullptr, false);
            const Byte* block = dds.data.data() + lvl.offset + (uint64_t(by) * stride + bx) * 16;

            Byte full[16];
            auto t0 = std::chrono::steady_clock::now();
            native_astc_encode_block(src, 4, Quality::Balanced, full);
            auto t1 = std::chrono::steady_clock::now();
            Pixel dec_full[16];
            if (!decode_astc(full, dec_full)) continue;
            const uint32_t f_rgb = rgb_sse(src, dec_full);
            const uint32_t f_a = alpha_sse(src, dec_full);
            full_rgb += f_rgb; full_a += f_a;
            full_ns += double(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
            full_blocks += 1;

            for (size_t mi = 0; mi < sizeof(MODES) / sizeof(MODES[0]); mi++) {
                const Mode& m = MODES[mi];
                Acc& a = acc[mi];
                Byte cand[16];
                auto c0 = std::chrono::steady_clock::now();
                const int ok = build_candidate(m, grids[mi], block, src, cand);
                auto c1 = std::chrono::steady_clock::now();
                a.blocks++;
                if (ok != 0) continue;
                if (dump && mi == 0 && dumped == 0) {
                    dumped = 1;
                    std::printf("DUMP (%d,%d) source texels:\n", bx, by);
                    for (int t = 0; t < 16; t++)
                        std::printf("  [%2d] %3d %3d %3d %3d\n", t, src[t].r, src[t].g, src[t].b, src[t].a);
                    std::printf("block:");
                    for (int i = 0; i < 16; i++) std::printf(" %02x", block[i]);
                    std::printf("\ncand :");
                    for (int i = 0; i < 16; i++) std::printf(" %02x", cand[i]);
                    std::printf("\n");
                    dump_symbolic(cand, "candidate");
                    Pixel d[16];
                    if (decode_astc(cand, d)) for (int t = 0; t < 16; t++)
                        std::printf("  dec[%2d] %3d %3d %3d %3d\n", t, d[t].r, d[t].g, d[t].b, d[t].a);
                }
                Pixel dec_cand[16];
                if (!decode_astc(cand, dec_cand)) { a.decode_fail++; continue; }
                a.emitted++;
                a.cand_ns += double(std::chrono::duration_cast<std::chrono::nanoseconds>(c1 - c0).count());
                const uint32_t d_rgb = rgb_sse(src, dec_cand);
                const uint32_t d_a = alpha_sse(src, dec_cand);
                a.d_rgb += d_rgb; a.d_a += d_a;
                if (d_rgb + d_a < f_rgb + f_a) a.d_better++;
                else if (f_rgb + f_a < d_rgb + d_a) a.f_better++;
                else a.tie++;
            }
        }
    }

    const char* cname[4] = {"0x79d q12 3x2", "0x72d q10 2x3", "0x443 q6 4x4", "0x452 q5 4x4"};
    std::printf("file=%s mip=%d %dx%d full4x4=%.0f\n", path, mip, W, H, full_blocks);
    std::printf("FULL encoder: RGB_SSE=%llu alpha_SSE=%llu  %.3f us/blk\n",
                (unsigned long long)full_rgb, (unsigned long long)full_a,
                full_blocks ? full_ns / 1000.0 / full_blocks : 0.0);
    for (size_t mi = 0; mi < sizeof(MODES) / sizeof(MODES[0]); mi++) {
        const Acc& a = acc[mi];
        if (!a.blocks) continue;
        std::printf("mode %-14s emitted=%ld (%.2f%%) decode_fail=%ld",
                    cname[mi], a.emitted, 100.0 * a.emitted / a.blocks, a.decode_fail);
        if (a.emitted) {
            std::printf("  cand RGB_SSE=%llu alpha_SSE=%llu  better=%ld worse=%ld tie=%ld  %.3f us/blk\n",
                        (unsigned long long)a.d_rgb, (unsigned long long)a.d_a,
                        a.d_better, a.f_better, a.tie, a.cand_ns / 1000.0 / a.emitted);
        } else {
            std::printf("\n");
        }
    }
    return 0;
}

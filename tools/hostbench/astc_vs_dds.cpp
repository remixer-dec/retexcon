// astc_vs_dds - source-relative RGBA quality of a production .astc output.
//
//   astc_vs_dds fixture.dds output.astc
//
// Decodes the DDS source blocks and the ASTC file (through astcenc's independent
// decoder) and reports RGB and alpha MAE/SSE over all full 4x4 blocks. Full
// blocks only: partial edge blocks are decoded with different clamping rules by
// the eager and direct paths and are counted separately.
#include "dds.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: %s fixture.dds output.astc\n", argv[0]); return 2; }
    init_block_size_descriptor(4, 4, 1, false, 4, 1.0f, g_bsd);

    DDS dds(argv[1]);
    const Level& lvl = dds.levels.front();

    FILE* f = fopen(argv[2], "rb");
    if (!f) { std::fprintf(stderr, "cannot open %s\n", argv[2]); return 1; }
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<Byte> astc(size_t(size), 0);
    if (fread(astc.data(), 1, astc.size(), f) != astc.size()) { fclose(f); return 1; }
    fclose(f);
    const uint32_t W = uint32_t(astc[7] | (astc[8] << 8) | (astc[9] << 16));
    const uint32_t H = uint32_t(astc[10] | (astc[11] << 8) | (astc[12] << 16));
    if (W != lvl.w || H != lvl.h) { std::fprintf(stderr, "dims mismatch astc=%ux%u dds=%ux%u\n", W, H, lvl.w, lvl.h); return 2; }

    const int nbx = (int(W) + 3) / 4, nby = (int(H) + 3) / 4;
    long full = 0, edge = 0, decode_fail = 0;
    uint64_t rgb_sse = 0, alpha_sse = 0;
    double rgb_abs = 0, alpha_abs = 0, rgba_abs = 0;
    int max_rgb = 0, max_alpha = 0;
    for (int by = 0; by < nby; by++) for (int bx = 0; bx < nbx; bx++) {
        const bool is_full = (bx * 4 + 4 <= int(W)) && (by * 4 + 4 <= int(H));
        if (!is_full) { edge++; continue; }
        Pixel source[16], decoded[16];
        decode_source_block(dds, lvl, bx, by, source, &decode_bc_color_scalar, nullptr, false);
        if (!decode_astc(astc.data() + 16 + (size_t(by) * nbx + bx) * 16, decoded)) { decode_fail++; continue; }
        full++;
        for (int i = 0; i < 16; i++) {
            const int dr = int(source[i].r) - decoded[i].r;
            const int dg = int(source[i].g) - decoded[i].g;
            const int db = int(source[i].b) - decoded[i].b;
            const int da = int(source[i].a) - decoded[i].a;
            rgb_sse += uint64_t(dr * dr + dg * dg + db * db);
            alpha_sse += uint64_t(da * da);
            rgb_abs += std::abs(dr) + std::abs(dg) + std::abs(db);
            alpha_abs += std::abs(da);
            rgba_abs += std::abs(dr) + std::abs(dg) + std::abs(db) + std::abs(da);
            max_rgb = std::max(max_rgb, std::max(std::abs(dr), std::max(std::abs(dg), std::abs(db))));
            max_alpha = std::max(max_alpha, std::abs(da));
        }
    }
    const double texels = double(full) * 16.0;
    const double rgb_mae = full ? rgb_abs / (texels * 3.0) : 0.0;
    const double alpha_mae = full ? alpha_abs / texels : 0.0;
    const double rgba_mae = full ? rgba_abs / (texels * 4.0) : 0.0;
    const double rgb_psnr = full && rgb_sse ? 10.0 * std::log10(255.0 * 255.0 / (rgb_sse / (texels * 3.0))) : 99.0;
    std::printf("%s: full=%ld edge=%ld fail=%ld rgb_mae=%.4f alpha_mae=%.4f rgba_mae=%.4f "
                "rgb_psnr=%.2fdB max_rgb=%d max_alpha=%d\n",
                argv[2], full, edge, decode_fail, rgb_mae, alpha_mae, rgba_mae, rgb_psnr, max_rgb, max_alpha);
    return 0;
}

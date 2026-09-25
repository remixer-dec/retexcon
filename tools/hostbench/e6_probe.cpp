// e6_probe - PATHWAY.md E6 measurement harness for mipmap guidance.
//
// Runs the four E6 variants on complete supplied, twofold-aligned mip chains
// without changing the pipeline. The actionable decisions in the current
// architecture are (a) the child-local direct/fallback decision and (b) the
// ASTC mode the fallback encoder emits. Parent and child BC bytes are read
// independently; a parent can never certify a child.
//
//   variant 1  coarser source -> finer: parent BC decision predicts child
//   variant 2  coarser encoded -> finer: parent emitted mode == child mode
//   variant 3  finer source -> coarser: majority of 4 child decisions -> parent
//   variant 4  finer encoded -> coarser: majority of 4 child modes -> parent mode
//
// It also reports the hint-map size and build time. Parent block for child
// (bx,by) is (bx/2, by/2) under exact twofold scaling. Blocks whose child or
// parent is not a full 4x4 are counted as ambiguous and excluded.
#include "astc_native.hpp"
#include "dds.hpp"
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

using namespace rtc;

struct BlockInfo {
    bool valid = false, direct = false;
    int mode = -1;
    int alpha_class = -1;
};

static int emitted_mode(const Byte out[16]) {
    return int(out[0]) | ((int(out[1]) & 7) << 8);
}

static bool direct_decision(const DDS& dds, const Byte* src, Byte out[16]) {
    if (dds.codec == SourceCodec::BC1) return native_astc_transcode_bc1_opaque(src, out);
    Byte constant = 255;
    const AlphaClass cls = classify_bc_alpha(dds.codec, src, &constant);
    if (cls == AlphaClass::Opaque)
        return native_astc_transcode_bc_color_alpha(src + 8, true, -1, out);
    if (cls == AlphaClass::Constant)
        return native_astc_transcode_bc_color_alpha(src + 8, true, int(constant), out);
    return false;
}

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "/tmp/opencode/pathway/e6/big_rgba_bc3_chain.dds";
    const bool csv = argc > 2 && std::strcmp(argv[2], "csv") == 0;

    DDS dds(path);
    if (dds.codec != SourceCodec::BC1 && dds.codec != SourceCodec::BC2 && dds.codec != SourceCodec::BC3) {
        std::fprintf(stderr, "E6 probe requires BC1/BC2/BC3, got codec=%d\n", int(dds.codec));
        return 1;
    }
    const uint64_t bytes = dds.codec == SourceCodec::BC1 ? 8 : 16;

    long total_blocks = 0, total_direct = 0, total_ambiguous = 0;
    long v1_n = 0, v1_agree = 0, v1_pd_cd = 0, v1_pd = 0, v1_pf_cf = 0, v1_pf = 0;
    long v2_all_n = 0, v2_all_agree = 0, v2_fb_n = 0, v2_fb_agree = 0;
    long v3_parents = 0, v3_agree = 0;
    long v4_parents = 0, v4_agree = 0;
    long fb_multilevel = 0, fb_multilevel_agree = 0;
    long fb_alpha_edge = 0, fb_alpha_edge_agree = 0;
    long fb_edge = 0, fb_edge_agree = 0;
    std::map<int, long> mode_hist;
    double hint_build_ns = 0;
    uint64_t hint_bytes = 0;
    auto pct = [](long a, long b) { return b ? 100.0 * double(a) / double(b) : 0.0; };

    for (size_t f = 0; f + 1 < dds.levels.size(); f++) {
        const Level& child = dds.levels[f];
        const Level& parent = dds.levels[f + 1];
        // Exact twofold scaling only; odd geometry is excluded in the prototype.
        if ((child.w % 2) || (child.h % 2) ||
            parent.w != child.w / 2 || parent.h != child.h / 2) {
            continue;
        }
        const int cnx = int(child.w / 4), cny = int(child.h / 4);
        const int pnx = int(parent.w / 4), pny = int(parent.h / 4);
        if (!cnx || !cny || !pnx || !pny) continue;  // need full blocks both sides
        const uint64_t cstride = ceildiv(child.w, 4), pstride = ceildiv(parent.w, 4);
        long pair_blocks = 0, pair_direct = 0;

        // Child and parent metadata for every aligned full block.
        std::vector<BlockInfo> cinfo(size_t(cnx) * cny), pinfo(size_t(pnx) * pny);
        auto hint_start = std::chrono::steady_clock::now();
        for (int py = 0; py < pny; py++) {
            for (int px = 0; px < pnx; px++) {
                const Byte* src = dds.data.data() + parent.offset + (uint64_t(py) * pstride + px) * bytes;
                BlockInfo& info = pinfo[size_t(py) * pnx + px];
                Pixel pixels[16];
                decode_source_block(dds, parent, px, py, pixels, &decode_bc_color_scalar, nullptr, false);
                Byte cand[16], full[16];
                info.valid = true;
                info.direct = direct_decision(dds, src, cand);
                if (dds.codec != SourceCodec::BC1) {
                    Byte c = 255;
                    info.alpha_class = int(classify_bc_alpha(dds.codec, src, &c));
                }
                native_astc_encode_block(pixels, 4, Quality::Balanced, full);
                info.mode = emitted_mode(full);
            }
        }
        hint_build_ns += double(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - hint_start).count());
        hint_bytes += uint64_t(pnx) * pny;

        for (int cy = 0; cy < cny; cy++) {
            for (int cx = 0; cx < cnx; cx++) {
                const Byte* src = dds.data.data() + child.offset + (uint64_t(cy) * cstride + cx) * bytes;
                BlockInfo& info = cinfo[size_t(cy) * cnx + cx];
                Pixel pixels[16];
                decode_source_block(dds, child, cx, cy, pixels, &decode_bc_color_scalar, nullptr, false);
                Byte cand[16], full[16];
                info.valid = true;
                info.direct = direct_decision(dds, src, cand);
                if (dds.codec != SourceCodec::BC1) {
                    Byte c = 255;
                    info.alpha_class = int(classify_bc_alpha(dds.codec, src, &c));
                }
                native_astc_encode_block(pixels, 4, Quality::Balanced, full);
                info.mode = emitted_mode(full);

                const BlockInfo& pinfo_ref = pinfo[size_t(cy / 2) * pnx + (cx / 2)];
                total_blocks++;
                pair_blocks++;
                if (info.direct) { total_direct++; pair_direct++; }

                // Variant 1: parent source decision predicts child decision.
                v1_n++;
                if (pinfo_ref.direct == info.direct) v1_agree++;
                if (pinfo_ref.direct) { v1_pd++; if (info.direct) v1_pd_cd++; }
                else { v1_pf++; if (!info.direct) v1_pf_cf++; }

                // Variant 2: parent emitted mode vs child emitted mode.
                v2_all_n++;
                if (pinfo_ref.mode == info.mode) v2_all_agree++;
                if (!info.direct) {
                    v2_fb_n++;
                    if (pinfo_ref.mode == info.mode) v2_fb_agree++;
                    mode_hist[info.mode]++;
                    if (info.alpha_class == int(AlphaClass::Multilevel)) {
                        fb_multilevel++;
                        if (pinfo_ref.mode == info.mode) fb_multilevel_agree++;
                    }
                    bool opaque_texel = false, transparent_texel = false;
                    for (int t = 0; t < 16; t++) {
                        if (pixels[t].a >= 128) opaque_texel = true; else transparent_texel = true;
                    }
                    if (opaque_texel && transparent_texel) {
                        fb_alpha_edge++;
                        if (pinfo_ref.mode == info.mode) fb_alpha_edge_agree++;
                    }
                    int lo = 255, hi = 0;
                    for (int t = 0; t < 16; t++)
                        for (int c = 0; c < 3; c++) {
                            const int v = reinterpret_cast<const Byte*>(pixels + t)[c];
                            lo = std::min(lo, v); hi = std::max(hi, v);
                        }
                    if (hi - lo >= 96) {
                        fb_edge++;
                        if (pinfo_ref.mode == info.mode) fb_edge_agree++;
                    }
                }

                if (csv) {
                    std::printf("%zu,%d,%d,%d,%d,%d,%d\n", f, cx, cy, int(info.direct),
                                info.mode, int(pinfo_ref.direct), pinfo_ref.mode);
                }
            }
        }

        // Variant 3/4: aggregate up to four children onto each parent block.
        for (int py = 0; py < pny; py++) {
            for (int px = 0; px < pnx; px++) {
                int ndirect = 0, n = 0;
                std::map<int, int> modes;
                for (int dy = 0; dy < 2; dy++) for (int dx = 0; dx < 2; dx++) {
                    const int cx = px * 2 + dx, cy = py * 2 + dy;
                    if (cx >= cnx || cy >= cny) continue;
                    const BlockInfo& ci = cinfo[size_t(cy) * cnx + cx];
                    if (!ci.valid) continue;
                    n++; if (ci.direct) ndirect++;
                    if (!ci.direct) modes[ci.mode]++;
                }
                if (!n) continue;
                const BlockInfo& pi = pinfo[size_t(py) * pnx + px];
                if (!pi.valid) continue;
                v3_parents++;
                if ((ndirect * 2 >= n) == pi.direct) v3_agree++;
                if (!pi.direct && !modes.empty()) {
                    int best = -1, best_n = 0;
                    for (auto& kv : modes) if (kv.second > best_n) { best_n = kv.second; best = kv.first; }
                    v4_parents++;
                    if (best == pi.mode) v4_agree++;
                }
            }
        }
        std::printf("pair child=%ux%u parent=%ux%u blocks=%ld direct=%.1f%%\n",
                    child.w, child.h, parent.w, parent.h, pair_blocks,
                    pct(pair_direct, pair_blocks));
    }

    std::printf("chain=%s codec=%d fullblocks=%ld direct=%.2f%%\n",
                path, int(dds.codec), total_blocks, pct(total_direct, total_blocks));
    std::printf("v1 read-only parent-source -> child decision: agree=%.2f%%  "
                "(parentD->childD=%.2f%% of %ld, parentF->childF=%.2f%% of %ld)\n",
                pct(v1_agree, v1_n), pct(v1_pd_cd, v1_pd), v1_pd, pct(v1_pf_cf, v1_pf), v1_pf);
    std::printf("v2 coarse-encoded parent mode == child mode: all=%.2f%% (%ld)  fallback=%.2f%% (%ld)\n",
                pct(v2_all_agree, v2_all_n), v2_all_n, pct(v2_fb_agree, v2_fb_n), v2_fb_n);
    std::printf("v3 fine-source 4-child majority -> parent decision: agree=%.2f%% (%ld parents)\n",
                pct(v3_agree, v3_parents), v3_parents);
    std::printf("v4 fine-encoded 4-child mode majority -> parent mode: fallback=%.2f%% (%ld parents)\n",
                pct(v4_agree, v4_parents), v4_parents);
    std::printf("fallback strata mode agreement: multilevel=%.2f%% (%ld)  alpha-boundary=%.2f%% (%ld)  edge=%.2f%% (%ld)\n",
                pct(fb_multilevel_agree, fb_multilevel), fb_multilevel,
                pct(fb_alpha_edge_agree, fb_alpha_edge), fb_alpha_edge,
                pct(fb_edge_agree, fb_edge), fb_edge);
    std::printf("hint map: %llu parent bytes (%.3f MiB) built in %.1f ms\n",
                (unsigned long long)hint_bytes, double(hint_bytes) / 1048576.0, hint_build_ns / 1e6);
    std::printf("child fallback mode histogram:");
    for (auto& kv : mode_hist) std::printf(" 0x%03x=%ld", kv.first, kv.second);
    std::printf("\n");
    long best_mode = 0, best_count = 0, fb_total = 0;
    for (auto& kv : mode_hist) {
        fb_total += kv.second;
        if (kv.second > best_count) { best_count = kv.second; best_mode = kv.first; }
    }
    std::printf("child-local prior (always pick the commonest fallback mode 0x%03lx): %.2f%% of %ld\n",
                best_mode, pct(best_count, fb_total), fb_total);
    return 0;
}

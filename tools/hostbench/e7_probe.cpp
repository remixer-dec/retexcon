// e7_probe - PATHWAY.md E7 measurement harness for fallback processing.
//
// Part A: per-block fallback decode_source_block() versus one decode_tile() for
//   the whole tile, swept across corpora with different fallback densities.
//   decode_tile's BC branch is itself a per-block loop, so the delta measures
//   per-call overhead versus decoding direct blocks that need no fallback.
// Part B: exact source-block duplicates among fallback blocks, global and
//   within a 120x120 tile, plus the encode and lookup costs that decide whether
//   a fixed-size worker-local result cache is net-positive.
//
// It does not modify the pipeline; E7 is a keep/drop decision.
#include "astc_native.hpp"
#include "dds.hpp"
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

using namespace rtc;

static bool direct_decision(const DDS& dds, const Byte* src) {
    Byte out[16];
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
    const char* path = argc > 1 ? argv[1] : "/tmp/opencode/pathway/e5/bc3_smooth.dds";
    const int mip = argc > 2 ? atoi(argv[2]) : 0;

    DDS dds(path);
    if (dds.codec != SourceCodec::BC1 && dds.codec != SourceCodec::BC2 && dds.codec != SourceCodec::BC3) {
        std::fprintf(stderr, "E7 probe requires BC1/BC2/BC3, got codec=%d\n", int(dds.codec));
        return 1;
    }
    const uint64_t bytes = dds.codec == SourceCodec::BC1 ? 8 : 16;
    const Level& level = dds.levels[std::min<size_t>(mip, dds.levels.size() - 1)];
    const uint64_t stride = ceildiv(level.w, 4);
    const int nx = int(ceildiv(level.w, 4)), ny = int(ceildiv(level.h, 4));

    auto now = std::chrono::steady_clock::now;
    auto src_at = [&](int bx, int by) {
        return dds.data.data() + level.offset + (uint64_t(by) * stride + bx) * bytes;
    };

    // Fallback mask (untimed) so Part A isolates decode, not classification.
    std::vector<uint8_t> is_fallback(size_t(nx) * ny);
    long fallback_blocks = 0;
    for (int by = 0; by < ny; by++)
        for (int bx = 0; bx < nx; bx++) {
            const bool fallback = !direct_decision(dds, src_at(bx, by));
            is_fallback[size_t(by) * nx + bx] = fallback ? 1 : 0;
            fallback_blocks += fallback ? 1 : 0;
        }

    // ---- Part A: per-block fallback decode vs full-tile decode -------------
    const int tilesX = int(ceildiv(level.w, TILE)), tilesY = int(ceildiv(level.h, TILE));
    std::vector<Pixel> tilebuf(size_t(TILE) * TILE);
    long total_blocks = 0;
    double perblock_ns = 0, tile_ns = 0;
    for (int ty = 0; ty < tilesY; ty++) {
        for (int tx = 0; tx < tilesX; tx++) {
            const int tw = int(std::min<uint32_t>(TILE, level.w - uint32_t(tx) * TILE));
            const int th = int(std::min<uint32_t>(TILE, level.h - uint32_t(ty) * TILE));
            const int tnx = int(ceildiv(uint32_t(tw), 4)), tny = int(ceildiv(uint32_t(th), 4));
            const uint32_t base_bx = uint32_t(tx) * (TILE / 4), base_by = uint32_t(ty) * (TILE / 4);

            Pixel tmp[16];
            auto a = now();
            for (int by = 0; by < tny; by++)
                for (int bx = 0; bx < tnx; bx++) {
                    const uint32_t gx = base_bx + bx, gy = base_by + by;
                    if (gx >= uint32_t(nx) || gy >= uint32_t(ny)) continue;
                    if (!is_fallback[size_t(gy) * nx + gx]) continue;
                    decode_source_block(dds, level, gx, gy, tmp, &decode_bc_color_scalar, nullptr, false);
                }
            auto b = now();
            perblock_ns += double(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());

            a = now();
            for (int by = 0; by < tny; by++)
                for (int bx = 0; bx < tnx; bx++) {
                    const uint32_t gx = base_bx + bx, gy = base_by + by;
                    if (gx >= uint32_t(nx) || gy >= uint32_t(ny)) continue;
                    decode_source_block(dds, level, gx, gy, tmp, &decode_bc_color_scalar, nullptr, false);
                    for (int y = 0; y < 4 && by * 4 + y < th; y++)
                        for (int x = 0; x < 4 && bx * 4 + x < tw; x++)
                            tilebuf[size_t(by * 4 + y) * tw + bx * 4 + x] = tmp[y * 4 + x];
                    total_blocks++;
                }
            b = now();
            tile_ns += double(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
        }
    }

    // ---- Part B: exact duplicate rate among fallback blocks ----------------
    std::unordered_map<std::string, int> global, tilelocal;
    std::vector<const Byte*> fallback;
    long global_dups = 0, tile_dups = 0;
    double encode_ns = 0, lookup_ns = 0;
    for (int ty = 0; ty < tilesY; ty++) {
        for (int tx = 0; tx < tilesX; tx++) {
            tilelocal.clear();
            const int tw = int(std::min<uint32_t>(TILE, level.w - uint32_t(tx) * TILE));
            const int th = int(std::min<uint32_t>(TILE, level.h - uint32_t(ty) * TILE));
            const int tnx = int(ceildiv(uint32_t(tw), 4)), tny = int(ceildiv(uint32_t(th), 4));
            const uint32_t base_bx = uint32_t(tx) * (TILE / 4), base_by = uint32_t(ty) * (TILE / 4);
            for (int by = 0; by < tny; by++)
                for (int bx = 0; bx < tnx; bx++) {
                    const uint32_t gx = base_bx + bx, gy = base_by + by;
                    if (gx >= uint32_t(nx) || gy >= uint32_t(ny)) continue;
                    if (!is_fallback[size_t(gy) * nx + gx]) continue;
                    const Byte* src = src_at(int(gx), int(gy));
                    Pixel pixels[16];
                    decode_source_block(dds, level, gx, gy, pixels, &decode_bc_color_scalar, nullptr, false);
                    Byte out[16];
                    auto a = now();
                    native_astc_encode_block(pixels, 4, Quality::Balanced, out);
                    auto b = now();
                    encode_ns += double(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());

                    const std::string key(reinterpret_cast<const char*>(src), size_t(bytes));
                    a = now();
                    auto git = global.find(key);
                    const bool gdup = git != global.end();
                    if (gdup) { global_dups++; git->second++; } else global[key] = 1;
                    auto cit = tilelocal.find(key);
                    const bool tdup = cit != tilelocal.end();
                    if (tdup) { tile_dups++; cit->second++; } else tilelocal[key] = 1;
                    b = now();
                    lookup_ns += double(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
                    fallback.push_back(src);
                }
        }
    }

    auto pct = [](long a, long b) { return b ? 100.0 * double(a) / double(b) : 0.0; };
    const long nfb = long(fallback.size());
    const long distinct = long(global.size());
    const double t_enc = nfb ? encode_ns / nfb : 0;
    const double t_lookup = nfb ? lookup_ns / nfb : 0;
    const double no_cache = double(nfb) * t_enc;
    const double with_cache = double(distinct) * t_enc + double(nfb) * t_lookup;
    std::printf("file=%s mip=%d %ux%u blocks=%d fallback=%ld (%.2f%%)\n",
                path, mip, level.w, level.h, nx * ny, fallback_blocks, pct(fallback_blocks, nx * ny));
    std::printf("A decode: perblock(fallback only)=%.2f us/block  tile(all blocks)=%.2f us/block  "
                "perblock/tile=%.3f\n",
                nfb ? perblock_ns / 1000.0 / nfb : 0.0, total_blocks ? tile_ns / 1000.0 / total_blocks : 0.0,
                tile_ns > 0 ? perblock_ns / tile_ns : 0.0);
    std::printf("B duplicates: global=%ld/%ld (%.2f%%) within-tile=%ld/%ld (%.2f%%)  distinct=%ld\n",
                global_dups, nfb, pct(global_dups, nfb), tile_dups, nfb, pct(tile_dups, nfb), distinct);
    std::printf("B cost: encode=%.2f us  lookup=%.3f us  break-even hit rate=%.2f%%\n",
                t_enc / 1000.0, t_lookup / 1000.0, t_enc ? 100.0 * t_lookup / t_enc : 0.0);
    std::printf("B projected: no-cache=%.3f ms  cache=%.3f ms  delta=%.3f ms\n",
                no_cache / 1e6, with_cache / 1e6, (with_cache - no_cache) / 1e6);
    return 0;
}

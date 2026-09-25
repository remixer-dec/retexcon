// Hot-swap reencoder plugin: wraps the retexcon library and emits the TCV1
// mip-chain blob expected by the Texture Lab JNI bridge. Arm ASTC targets
// (6-9) fall back to the built-in encoder via TEXTURE_LAB_REENCODER_USE_BUILTIN.
#include <retexcon/retexcon.hpp>
#include <retexcon/reencode_targets.hpp>
#include <retexcon/texture_lab_plugin.h>

#include "dds.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>

namespace {

struct MipOutput {
    uint32_t width{};
    uint32_t height{};
    std::vector<uint8_t> bytes;
};

void append_u32(std::vector<uint8_t>& output, uint32_t value) {
    output.push_back(uint8_t(value));
    output.push_back(uint8_t(value >> 8));
    output.push_back(uint8_t(value >> 16));
    output.push_back(uint8_t(value >> 24));
}

int convert(const char* dds_path, uint32_t target, uint32_t quality, uint8_t** result, size_t* result_size) {
    if (!dds_path || !result || !result_size) return 2;
    const rtc::ReencodeTargetSpec spec = rtc::reencode_spec_from_request(target);
    if (!spec.valid) return 3;
    if (quality > 2) return 4;
    if (spec.backend == rtc::AstcBackend::Arm) return TEXTURE_LAB_REENCODER_USE_BUILTIN;

    *result = nullptr;
    *result_size = 0;

    const int format_target = int(spec.format);
    constexpr uint32_t footprints[] = {4, 6, 8, 10, 4, 4};
    const uint32_t footprint = footprints[format_target];
    const size_t bytes_per_block = format_target < 4 ? 16u : 8u;

    uint32_t width = 0, height = 0;
    {
        const rtc::DDS source(dds_path);
        width = source.levels.front().w;
        height = source.levels.front().h;
    }

    size_t result_capacity = 12;
    std::vector<MipOutput> levels;
    while (true) {
        const uint64_t block_count = ((uint64_t(width) + footprint - 1) / footprint) *
            ((uint64_t(height) + footprint - 1) / footprint);
        const uint64_t byte_count = block_count * bytes_per_block;
        if (byte_count + 12 > uint64_t(std::numeric_limits<int32_t>::max()) - result_capacity) {
            return 5;
        }
        result_capacity += size_t(byte_count) + 12;
        levels.push_back({width, height, std::vector<uint8_t>(size_t(byte_count))});
        if (width == 1 && height == 1) break;
        width = std::max(1u, width / 2);
        height = std::max(1u, height / 2);
    }

    try {
        rtc::Options options;
        options.input = dds_path;
        options.threads = rtc::reencode_thread_count(spec.threads);
        options.write_files = false;
        options.all_mips = true;
        options.target_mask = rtc::format_bit(rtc::Format(format_target));
        options.astc_backend = rtc::AstcBackend::Native;
        options.mode = spec.mode;
        options.sparse_dual = spec.sparse_dual;
        options.quality = rtc::Quality(quality);
        options.on_tile = [&](const rtc::EncodedTile& tile) {
            if (tile.format != rtc::Format(format_target)) throw rtc::Error("unexpected format");
            if (tile.mip_count == 0 || tile.mip >= tile.mip_count) throw rtc::Error("invalid mip metadata");
            if (levels.size() != tile.mip_count) throw rtc::Error("mip count changed");
            auto& level = levels[tile.mip];
            if (tile.block_width != footprint || tile.block_height != footprint) {
                throw rtc::Error("footprint changed");
            }
            const uint64_t blocks_x = (uint64_t(tile.level_width) + tile.block_width - 1) / tile.block_width;
            const uint64_t blocks_y = (uint64_t(tile.level_height) + tile.block_height - 1) / tile.block_height;
            const uint64_t level_bytes = blocks_x * blocks_y * bytes_per_block;
            if (level.width != tile.level_width || level.height != tile.level_height) {
                throw rtc::Error("mip dimensions changed");
            }
            if (level.bytes.size() != level_bytes || tile.x % footprint || tile.y % footprint ||
                uint64_t(tile.x) + tile.width > level.width || uint64_t(tile.y) + tile.height > level.height) {
                throw rtc::Error("invalid tile bounds");
            }
            const size_t tile_blocks_x = (tile.width + tile.block_width - 1) / tile.block_width;
            const size_t tile_block_rows = (tile.height + tile.block_height - 1) / tile.block_height;
            const size_t expected = tile_blocks_x * tile_block_rows * bytes_per_block;
            if (tile.byte_count != expected) throw rtc::Error("tile byte count inconsistent");
            for (size_t row = 0; row < tile_block_rows; ++row) {
                const size_t destination_block = (size_t(tile.y / tile.block_height) + row) * size_t(blocks_x) +
                    size_t(tile.x / tile.block_width);
                std::memcpy(
                    level.bytes.data() + destination_block * bytes_per_block,
                    tile.data + row * tile_blocks_x * bytes_per_block,
                    tile_blocks_x * bytes_per_block
                );
            }
        };
        rtc::convert(options);
    } catch (...) {
        return 6;
    }

    if (levels.empty()) return 7;
    std::vector<uint8_t> blob;
    blob.reserve(result_capacity);
    blob.insert(blob.end(), {'T', 'C', 'V', '1'});
    append_u32(blob, target);
    append_u32(blob, uint32_t(levels.size()));
    for (const auto& level : levels) {
        if (level.bytes.size() > UINT32_MAX) return 8;
        append_u32(blob, level.width);
        append_u32(blob, level.height);
        append_u32(blob, uint32_t(level.bytes.size()));
        blob.insert(blob.end(), level.bytes.begin(), level.bytes.end());
    }
    uint8_t* copy = static_cast<uint8_t*>(std::malloc(blob.size()));
    if (!copy) return 9;
    std::memcpy(copy, blob.data(), blob.size());
    *result = copy;
    *result_size = blob.size();
    return 0;
}

}  // namespace

extern "C" TEXTURE_LAB_REENCODER_EXPORT const char* texture_lab_reencoder_name() {
    return "ReTexCon hot-swap plugin";
}

extern "C" TEXTURE_LAB_REENCODER_EXPORT uint32_t texture_lab_reencoder_abi() {
    return TEXTURE_LAB_REENCODER_ABI;
}

extern "C" TEXTURE_LAB_REENCODER_EXPORT int texture_lab_reencoder_convert(
    const char* dds_path, uint32_t target, uint32_t quality, uint8_t** result, size_t* result_size
) {
    return convert(dds_path, target, quality, result, result_size);
}

extern "C" TEXTURE_LAB_REENCODER_EXPORT void texture_lab_reencoder_free(void* result) {
    std::free(result);
}

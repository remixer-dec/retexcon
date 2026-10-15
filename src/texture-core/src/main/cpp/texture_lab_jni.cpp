#include <jni.h>
#include <retexcon/retexcon.hpp>
#include <retexcon/reencode_targets.hpp>
#include <retexcon/texture_lab_plugin.h>

#include "cpu.hpp"
#include "dds.hpp"
#include "vulkan_texture_interop.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <dlfcn.h>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" const char* texture_lab_reencoder_name() __attribute__((weak));
extern "C" int texture_lab_reencoder_convert(
    const char*, uint32_t, uint32_t, uint8_t**, size_t*
) __attribute__((weak));
extern "C" void texture_lab_reencoder_free(void*) __attribute__((weak));

namespace {

using PluginName = const char* (*)();
using PluginAbi = uint32_t (*)();
using PluginConvert = int (*)(const char*, uint32_t, uint32_t, uint8_t**, size_t*);
using PluginFree = void (*)(void*);

struct DynamicPlugin {
    void* handle{};
    PluginName name{};
    PluginConvert convert{};
    PluginFree free_result{};
    std::string display_name;
};

std::mutex plugin_mutex;
DynamicPlugin dynamic_plugin;

struct MipOutput {
    uint32_t width{};
    uint32_t height{};
    std::vector<uint8_t> bytes;
};

class JStringChars {
public:
    JStringChars(JNIEnv* env, jstring value) : env_(env), value_(value), chars_(env->GetStringUTFChars(value, nullptr)) {
        if (!chars_) throw std::runtime_error("input path is unavailable");
    }

    ~JStringChars() {
        if (chars_) env_->ReleaseStringUTFChars(value_, chars_);
    }

    const char* get() const { return chars_; }

private:
    JNIEnv* env_;
    jstring value_;
    const char* chars_;
};

void append_u32(std::vector<uint8_t>& output, uint32_t value) {
    output.push_back(uint8_t(value));
    output.push_back(uint8_t(value >> 8));
    output.push_back(uint8_t(value >> 16));
    output.push_back(uint8_t(value >> 24));
}

jbyteArray to_java_bytes(JNIEnv* env, const std::vector<uint8_t>& bytes) {
    if (bytes.size() > size_t(std::numeric_limits<jsize>::max())) {
        throw std::runtime_error("native result exceeds the JNI byte-array limit");
    }
    auto result = env->NewByteArray(jsize(bytes.size()));
    if (!result) throw std::runtime_error("could not allocate native result");
    if (!bytes.empty()) {
        env->SetByteArrayRegion(result, 0, jsize(bytes.size()), reinterpret_cast<const jbyte*>(bytes.data()));
    }
    return result;
}

void throw_java(JNIEnv* env, const std::exception& error) {
    auto exception = env->FindClass("java/lang/IllegalArgumentException");
    if (exception) env->ThrowNew(exception, error.what());
}

std::vector<uint8_t> convert(const std::filesystem::path& path, int target, int quality) {
    if (target < 0) throw std::runtime_error("native reencode request is out of range");
    const rtc::ReencodeTargetSpec spec = rtc::reencode_spec_from_request(uint32_t(target));
    if (!spec.valid) throw std::runtime_error("native reencode request is invalid");
    if (quality < 0 || quality > 2) throw std::runtime_error("native quality is out of range");
    std::unique_lock<std::mutex> plugin_lock(plugin_mutex);
    PluginConvert plugin_convert = dynamic_plugin.convert ? dynamic_plugin.convert : texture_lab_reencoder_convert;
    PluginFree plugin_free = dynamic_plugin.convert ? dynamic_plugin.free_result : texture_lab_reencoder_free;
    if (plugin_convert) {
        uint8_t* external_result = nullptr;
        size_t external_size = 0;
        const int status = plugin_convert(
            path.c_str(), uint32_t(target), uint32_t(quality), &external_result, &external_size
        );
        if (status != TEXTURE_LAB_REENCODER_USE_BUILTIN) {
            if (status != 0) throw std::runtime_error("external reencoder failed with status " + std::to_string(status));
            if (!external_result || !external_size) throw std::runtime_error("external reencoder returned an empty result");
            std::vector<uint8_t> result(external_result, external_result + external_size);
            if (plugin_free) plugin_free(external_result);
            else std::free(external_result);
            return result;
        }
        if (external_result || external_size) throw std::runtime_error("external fallback returned unexpected data");
    }
    plugin_lock.unlock();
    const int format_target = int(spec.format);
    std::vector<MipOutput> levels;
    const rtc::DDS source(path);
    uint32_t width = source.levels.front().w;
    uint32_t height = source.levels.front().h;
    constexpr uint32_t footprints[] = {4, 6, 8, 10, 4, 4};
    const uint32_t footprint = footprints[format_target];
    const size_t bytes_per_block = format_target < 4 ? 16u : 8u;
    size_t result_size = 12;
    while (true) {
        const uint64_t block_count = ((uint64_t(width) + footprint - 1) / footprint) *
            ((uint64_t(height) + footprint - 1) / footprint);
        const uint64_t byte_count = block_count * bytes_per_block;
        if (byte_count + 12 > uint64_t(std::numeric_limits<jsize>::max()) - result_size) {
            throw rtc::Error("encoded mip chain exceeds the JNI byte-array limit");
        }
        result_size += size_t(byte_count) + 12;
        levels.push_back({width, height, std::vector<uint8_t>(size_t(byte_count))});
        if (width == 1 && height == 1) break;
        width = std::max(1u, width / 2);
        height = std::max(1u, height / 2);
    }
    rtc::Options options;
    options.input = path;
    options.threads = rtc::reencode_thread_count(spec.threads);
    options.write_files = false;
    options.all_mips = true;
    options.target_mask = rtc::format_bit(spec.format);
    options.astc_backend = spec.backend;
    options.mode = spec.mode;
    options.sparse_dual = spec.sparse_dual;
    options.quality = rtc::Quality(quality);
    options.on_tile = [&](const rtc::EncodedTile& tile) {
        if (tile.format != rtc::Format(format_target)) throw rtc::Error("encoder returned an unexpected format");
        if (tile.mip_count == 0 || tile.mip >= tile.mip_count) throw rtc::Error("encoder returned invalid mip metadata");
        if (levels.size() != tile.mip_count) throw rtc::Error("encoder changed its mip count");
        auto& level = levels[tile.mip];
        if (tile.block_width != footprint || tile.block_height != footprint) {
            throw rtc::Error("encoder changed its block footprint");
        }
        const uint64_t blocks_x = (uint64_t(tile.level_width) + tile.block_width - 1) / tile.block_width;
        const uint64_t blocks_y = (uint64_t(tile.level_height) + tile.block_height - 1) / tile.block_height;
        const uint64_t level_bytes = blocks_x * blocks_y * bytes_per_block;
        if (level_bytes > size_t(-1)) throw rtc::Error("encoded mip exceeds addressable memory");
        if (level.width != tile.level_width || level.height != tile.level_height) {
            throw rtc::Error("encoder changed mip dimensions");
        }
        if (level.bytes.size() != level_bytes || tile.x % footprint || tile.y % footprint ||
            uint64_t(tile.x) + tile.width > level.width || uint64_t(tile.y) + tile.height > level.height) {
            throw rtc::Error("encoder returned invalid tile bounds");
        }
        const size_t tile_blocks_x = (tile.width + tile.block_width - 1) / tile.block_width;
        const size_t tile_block_rows = (tile.height + tile.block_height - 1) / tile.block_height;
        const size_t expected = tile_blocks_x * tile_block_rows * bytes_per_block;
        if (tile.byte_count != expected) throw rtc::Error("encoder tile byte count is inconsistent");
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
    if (levels.empty()) throw std::runtime_error("encoder returned no mip levels");
    std::vector<uint8_t> result;
    result.reserve(result_size);
    result.insert(result.end(), {'T', 'C', 'V', '1'});
    append_u32(result, uint32_t(target));
    append_u32(result, uint32_t(levels.size()));
    for (const auto& level : levels) {
        if (level.bytes.size() > UINT32_MAX) throw std::runtime_error("encoded mip exceeds the bridge limit");
        append_u32(result, level.width);
        append_u32(result, level.height);
        append_u32(result, uint32_t(level.bytes.size()));
        result.insert(result.end(), level.bytes.begin(), level.bytes.end());
    }
    return result;
}

std::string load_plugin(const std::filesystem::path& path) {
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) throw std::runtime_error(std::string("could not load reencoder plugin: ") + dlerror());
    dlerror();
    auto name = reinterpret_cast<PluginName>(dlsym(handle, "texture_lab_reencoder_name"));
    auto convert = reinterpret_cast<PluginConvert>(dlsym(handle, "texture_lab_reencoder_convert"));
    auto free_result = reinterpret_cast<PluginFree>(dlsym(handle, "texture_lab_reencoder_free"));
    const char* symbol_error = dlerror();
    if (symbol_error || !name || !convert) {
        std::string message = symbol_error ? symbol_error : "required plugin symbols are missing";
        dlclose(handle);
        throw std::runtime_error("invalid reencoder plugin: " + message);
    }
    auto abi = reinterpret_cast<PluginAbi>(dlsym(handle, "texture_lab_reencoder_abi"));
    const uint32_t plugin_abi = abi ? abi() : 1u;
    if (plugin_abi < TEXTURE_LAB_REENCODER_ABI) {
        dlclose(handle);
        throw std::runtime_error(
            "reencoder plugin ABI " + std::to_string(plugin_abi) + " is too old; rebuild it for ABI " +
            std::to_string(TEXTURE_LAB_REENCODER_ABI));
    }
    const char* reported_name = name();
    if (!reported_name || !*reported_name || std::strlen(reported_name) > 160) {
        dlclose(handle);
        throw std::runtime_error("reencoder plugin name is invalid");
    }
    DynamicPlugin replacement{handle, name, convert, free_result, reported_name};
    std::lock_guard<std::mutex> lock(plugin_mutex);
    void* previous = dynamic_plugin.handle;
    dynamic_plugin = std::move(replacement);
    if (previous) dlclose(previous);
    return dynamic_plugin.display_name;
}

void reset_plugin() {
    std::lock_guard<std::mutex> lock(plugin_mutex);
    void* previous = dynamic_plugin.handle;
    dynamic_plugin = {};
    if (previous) dlclose(previous);
}

const char* built_in_name() {
#ifdef RETEXCON_ARM_ASTC
    return "ReTexCon 0.2 native + Arm astc-encoder 5.7.0";
#else
    return "ReTexCon 0.2 native";
#endif
}

std::vector<uint8_t> decode(const std::filesystem::path& path) {
    rtc::DDS dds(path);
    const auto& level = dds.levels.front();
    const uint64_t pixel_count = uint64_t(level.w) * level.h;
    if (pixel_count > 16'777'216u) throw std::runtime_error("decoded image exceeds the bridge pixel limit");
    std::vector<uint8_t> result;
    result.reserve(size_t(pixel_count) * 4 + 12);
    result.insert(result.end(), {'T', 'D', 'R', '1'});
    append_u32(result, level.w);
    append_u32(result, level.h);
    result.resize(size_t(pixel_count) * 4 + 12);
    const auto cpu = rtc::choose_cpu("auto");
    rtc::Pixel block[16];
    const uint32_t blocks_x = (level.w + 3) / 4;
    const uint32_t blocks_y = (level.h + 3) / 4;
    for (uint32_t block_y = 0; block_y < blocks_y; ++block_y) {
        for (uint32_t block_x = 0; block_x < blocks_x; ++block_x) {
            rtc::decode_source_block(dds, level, block_x, block_y, block, cpu.decode_color, nullptr, false);
            for (uint32_t y = 0; y < 4 && block_y * 4 + y < level.h; ++y) {
                for (uint32_t x = 0; x < 4 && block_x * 4 + x < level.w; ++x) {
                    const size_t destination = 12 + (size_t(block_y * 4 + y) * level.w + block_x * 4 + x) * 4;
                    std::memcpy(result.data() + destination, &block[y * 4 + x], 4);
                }
            }
        }
    }
    return result;
}
}  // namespace

extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_remixer_1dec_texture_core_NativeRetexcon_nativeConvert(
    JNIEnv* env,
    jclass,
    jstring input_path,
    jint target,
    jint quality
) {
    try {
        JStringChars path(env, input_path);
        return to_java_bytes(env, convert(path.get(), target, quality));
    } catch (const std::exception& error) {
        throw_java(env, error);
        return nullptr;
    }
}

extern "C" JNIEXPORT jbyteArray JNICALL
Java_com_remixer_1dec_texture_core_NativeRetexcon_nativeDecode(
    JNIEnv* env,
    jclass,
    jstring input_path
) {
    try {
        JStringChars path(env, input_path);
        return to_java_bytes(env, decode(path.get()));
    } catch (const std::exception& error) {
        throw_java(env, error);
        return nullptr;
    }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_remixer_1dec_texture_core_NativeRetexcon_nativeHasArmAstc(
    JNIEnv*,
    jclass
) {
#ifdef RETEXCON_ARM_ASTC
    return JNI_TRUE;
#else
    return JNI_FALSE;
#endif
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_remixer_1dec_texture_core_NativeRetexcon_nativeLoadPlugin(
    JNIEnv* env,
    jclass,
    jstring plugin_path
) {
    try {
        JStringChars path(env, plugin_path);
        const std::string name = load_plugin(path.get());
        return env->NewStringUTF(name.c_str());
    } catch (const std::exception& error) {
        throw_java(env, error);
        return nullptr;
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_remixer_1dec_texture_core_NativeRetexcon_nativeResetPlugin(JNIEnv*, jclass) {
    reset_plugin();
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_remixer_1dec_texture_core_NativeRetexcon_nativeImplementationName(
    JNIEnv* env,
    jclass
) {
    std::lock_guard<std::mutex> lock(plugin_mutex);
    const char* name = dynamic_plugin.convert ? dynamic_plugin.display_name.c_str() :
        (texture_lab_reencoder_name ? texture_lab_reencoder_name() : nullptr);
    if (!name || !*name) name = built_in_name();
    return env->NewStringUTF(name && *name ? name : "external reencoder");
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_remixer_1dec_texture_core_VulkanTextureInterop_nativeUploadBcToGl(
    JNIEnv* env,
    jclass,
    jint gl_texture,
    jint vk_format,
    jint width,
    jint height,
    jbyteArray payload
) {
    try {
        if (!payload) throw std::runtime_error("Vulkan BC payload is null");
        const jsize size = env->GetArrayLength(payload);
        if (size <= 0) throw std::runtime_error("Vulkan BC payload is empty");
        std::vector<uint8_t> bytes(static_cast<size_t>(size));
        env->GetByteArrayRegion(payload, 0, size, reinterpret_cast<jbyte*>(bytes.data()));
        if (env->ExceptionCheck()) return nullptr;
        const std::string result = upload_bc_to_current_gl(
            uint32_t(gl_texture),
            uint32_t(vk_format),
            uint32_t(width),
            uint32_t(height),
            bytes
        );
        return env->NewStringUTF(result.c_str());
    } catch (const std::exception& error) {
        throw_java(env, error);
        return nullptr;
    }
}

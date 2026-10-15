# ReTexCon v0.2 — Android/Linux DDS → ASTC and ETC

An embeddable **C++20 static library**, plus a CLI, for producing GPU-compressed texture mip chains. Linux and Android are the supported platforms; there is no Windows or macOS support target.

This is a **testable experimental encoder**, not yet GPU-qualified for production. In particular, the new native ASTC encoder uses a small legal-looking ASTC mode subset but has **not been accepted by an independent hardware ASTC decoder** in this release. Use the optional pinned Arm backend for production-oriented ASTC bitstreams and arbitrary legacy ASTC input.

The Android harness can build both backends into one ARMv7 library. Set
`RETEXCON_WITH_ARM_ASTC=1` when running `build-texture-native.sh`; the UI then
shows separate `(Arm)` ASTC targets. ARMv7 uses Arm's portable ISA variant,
while the built-in targets remain available for side-by-side comparison.

Temporary replacement libraries implement the C ABI in
`include/retexcon/texture_lab_plugin.h` and return a `TCV1` result blob. Texture
Lab remotely links PIC `.o` files and hot-loads the resulting ARM32 `.so`.

## Build

Linux:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/retexcon examples/sample_rgb24.dds --out-dir converted --threads 2
```

Android NDK (example for AArch64; select the NDK/API required by your app):

```sh
cmake -S . -B build-android \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 \
  -DCMAKE_BUILD_TYPE=Release -DRETEXCON_TESTS=OFF
cmake --build build-android -j
```

Your application can link `retexcon_core`, which exposes `include/retexcon/retexcon.hpp`. The default build requires a C++20 compiler, CMake and the platform's thread/POSIX APIs. Python 3 is only used for integration tests; GLES headers/libraries are **not** a dependency of `retexcon_core`.

Optional Arm `astc-encoder` **5.7.0** for wider ASTC mode coverage and arbitrary legacy ASTC decoding:

```sh
cmake -S . -B build-arm -DCMAKE_BUILD_TYPE=Release -DRETEXCON_WITH_ARM_ASTC=ON
cmake --build build-arm -j
```

CMake fetches the pinned Arm release if necessary. For an offline copy, supply `-DFETCHCONTENT_SOURCE_DIR_ASTC_ENCODER=/path/to/astc-encoder`. `RETEXCON_ASTC_ISA=auto|native|none|neon` controls the optional backend. Shared immutable tables and only the selected footprint contexts are initialized; nevertheless, the Arm build conservatively reserves substantial memory per ASTC worker.

A test-only Linux x86-64 binary is included at `bin/linux-x86_64/retexcon`. Build from source for Android or another Linux ABI.

## What is produced

By default, **all existing DDS mip levels are preserved and a complete chain down to 1×1 is generated if any are missing**. A generated level is area-box-filtered from the last supplied source mip. This bounded-memory strategy intentionally decodes that source mip again for each generated level, so generating many missing levels costs extra CPU time. `--mips top` is available for diagnostics; for GPU use, keep the default.

Each level produces four native `.astc` files (4×4, 6×6, 8×8, 10×10), named `texture.m00.astc4x4.astc`, `texture.m01.astc4x4.astc`, etc. if there are multiple levels. ETC1 RGB8 and ETC2 RGB8A1 each produce **one unified KTX 1.0 file** with all mips in level-0-to-smallest order: `texture.etc1.ktx`, `texture.etc2a1.ktx`. For a 1×1 source without additional mips, ASTC filenames omit `.m00`. The streaming library path skips writing containers altogether.

Full-alpha ETC2 is available with `--targets etc2rgba` or `Format::ETC2_RGBA8` in the library. It emits `texture.etc2rgba.ktx` (`GL_COMPRESSED_RGBA8_ETC2_EAC`, 16 bytes per 4×4 block), preserving smooth alpha and RGB beneath zero alpha. RGB uses the existing ETC1 individual/differential fitter and alpha uses a bounded EAC search. The default mask retains the historical six outputs; `--targets all` includes the new format. An application can select RGB8A1 for opaque/binary cutouts and RGBA8 for textures whose alpha or hidden RGB carries additional data.

Supported DDS: BC1/DXT1, BC2/DXT3, BC3/DXT5; byte-masked uncompressed RGB24, RGBX32 and RGBA32 (RGB/BGR channel orders). For 24-bit files without `DDSD_PITCH`, the reader accepts standard DWORD row alignment and tightly packed rows, preferring an exact payload match when unambiguous. Only one regular 2D surface is supported. `DX10`, cubemaps, arrays and HDR are rejected. Existing byte channels are treated as straight *linear* RGBA; the converter does not infer sRGB, gamma-transform or premultiply alpha.

```sh
./build/retexcon image.dds --out-dir converted --quality balanced --threads auto
./build/retexcon legacy.dds --input-codec astc-4x4 --flip-source-block-rows --out-dir converted
./build/retexcon image.dds --quality best --memory-mib 256 --cpu scalar --force
```

CLI switches: `--quality fast|balanced|best`, `--mips all|top` (default all), `--threads auto|N`, `--memory-mib N` (advisory worker-reservation budget, default 512), `--cpu auto|scalar|ssse3|neon`, `--out-dir`, `--force`, `--input-codec astc-4x4|astc-6x6|astc-8x8|astc-10x10`, `--flip-source-block-rows`. The legacy ASTC override is explicit and requires a DXT5 header with the matching exact compressed payload length.

## Embedding in OpenGL ES

The public header exposes `tc::convert(tc::Options)` and compressed `tc::EncodedTile` callbacks. The callback is invoked once for every ASTC tile or ETC 4-pixel-high compressed block row, **for each mip**. Metadata includes format, mip index/count, mip dimensions, pixel-space offsets, block footprint, compressed byte count and block-ordered payload pointer. The pointer is temporary: use it before the callback returns, or copy its bytes.

For direct GPU upload, select **one** format supported by your device, disable files and use **one thread** so the callback runs synchronously on the GL-context-owning caller thread. For example, with an existing bound `GL_TEXTURE_2D` and an OpenGL ES 3.0+ context supporting ETC2:

```cpp
#include <retexcon/retexcon.hpp>
#include <GLES3/gl3.h> // application only; the library itself has no GL dependency

bool storage_allocated = false;
tc::Options options;
options.input = "image.dds";
options.threads = 1;
options.write_files = false;
options.target_mask = tc::format_bit(tc::Format::ETC2_RGB8A1);
options.on_tile = [&](const tc::EncodedTile& tile) {
    constexpr GLenum format = GL_COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2;
    if (!storage_allocated) {
        glTexStorage2D(GL_TEXTURE_2D, GLsizei(tile.mip_count), format,
                       GLsizei(tile.level_width), GLsizei(tile.level_height));
        storage_allocated = true;
    }
    glCompressedTexSubImage2D(GL_TEXTURE_2D, GLint(tile.mip),
                              GLint(tile.x), GLint(tile.y),
                              GLsizei(tile.width), GLsizei(tile.height),
                              format, GLsizei(tile.byte_count), tile.data);
};
tc::convert(options);
```

Check the relevant device extensions/API version before selecting ASTC, ETC1 or ETC2. Check GL errors in your application. With `threads > 1`, callbacks run on worker threads: copy compressed tiles into a bounded queue and upload on the GL thread rather than invoking GLES directly without a shared/current context. `target_mask` avoids allocating unused Arm ASTC encoder footprints.

## Codec and memory design

- **120×120 source-aligned work tiles** allow all six compressed block sizes to share decode work. Native encoders use fitted ASTC blocks (single partition, CEM 8 RGB/CEM 12 RGBA direct endpoints, 4×4 two-bit weight grid, fixed-point infill and PCA-oriented fitting) and legal ETC1/ETC2 differential modes. The native ASTC subset does not need trit/quint BISE, which is **not implemented** here.
- A direct **opaque four-color BC1 → native ASTC 4×4** repack path maps source RGB565 endpoints and selectors to native endpoints/weights without fitting that block again. Transparent BC1 and other source/target pairs still use the bounded decoded tile; there is no full-image RGBA buffer or general zero-decode transcoder.
- ETC endpoint proposals use 3D covariance/PCA and a fixed-size search. Each split reuses its PCA estimate across endpoint precisions; a 16-byte local bitset deduplicates proposals in their original order. Shared channel tables supply clamped palettes, fitted through runtime-selected NEON or scalar code; NEON specializes ordinary RGB and punchthrough fitting separately. Full-alpha ETC2 reuses ETC1 RGB when both targets are selected, and EAC fits repeated alpha values once with their exact frequencies. **ETC2 punchthrough uses the existing correct Khronos modifier table** (`0, ±8`, `0, ±17`, …), with selector 2 transparent, and thresholds source alpha at 128. Proposed replacement `{3,9,16,...}` is *not* the RGB8A1 differential modifier table.
- Native ASTC 6×6/8×8/10×10 partition ranking caches the smaller side of each partition as groups of up to four texels and reuses exact block-local subset sums. The pattern tables occupy 112 KiB together, initialize lazily per footprint, and are shared by all workers. Single-partition weight modes reuse the same initial endpoint estimate; 4×4 sparse dual-plane fits update weight sums incrementally and stop losing level evaluations at exact error bounds. See [performance measurements and reference comparison](docs/performance.md).
- The BC decoder chooses SSSE3 on compatible x86 or NEON on compatible ARM, with scalar fallback. SSSE3 interpolates BC palettes using parallel 16-bit arithmetic and uses an index-shuffle LUT. NEON uses a table lookup for selectors, but scalar RGB565 palette construction remains; complete NEON vectorization still needs ARM profiling.
- Each worker reuses ~57.6 KiB of source pixels, at most 14.4 KiB of compressed output, two 240-byte ETC row buffers, one 480-byte full-alpha ETC2 row buffer and ~450 KiB of mip accumulation only; other stack/runtime allocations and optional Arm contexts are additional. Generated mip work is CPU-expensive but memory-bounded. `--memory-mib` is a worker-selection estimate, **not an RSS limit**.
- Input is mapped read-only. On Linux/Android, `posix_fallocate` allocates staged output space where supported, followed by checked disjoint `pwrite`, `fsync` and rename. Unsupported filesystems use a checked `ftruncate` fallback. Multi-file rename is not a single atomic transaction.

## Verification and remaining limitations

Run `ctest` for native C++ unit tests, synchronous callback tests and Python integration tests. Set `RETEXCON_SLOW_TESTS=1` to include the synthetic 512×512 disguised-ASTC fixture. The independent ETC decoder in `tests/integration.py` checks actual selectors, block order and exact alpha masks; source pitch, RGBA32, multi-mip KTX, generated levels, edge blocks and threading determinism are also exercised.

**Still missing:** ETC2 T/H/planar fitting, full native ASTC block modes/BISE trits/quints, a fully independent ASTC hardware/reference decoding qualification, native decoding of arbitrary third-party ASTC modes, comprehensive independent GPU tests on Android (ARMv7/AArch64) and a measured quality/throughput corpus. For arbitrary legacy ASTC payloads, enable the optional Arm library. A generated mip chain uses area averaging, not a gamma-correct or alpha-coverage-preserving mip filter. See `docs/next_steps.md` for exact follow-up work.

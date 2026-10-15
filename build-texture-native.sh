#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
NDK_ROOT="${ANDROID_NDK_ROOT:-/workspace/android-ndk-r23}"
TOOLCHAIN_ROOT="$NDK_ROOT/toolchains/llvm/prebuilt"
HOST_TOOLCHAIN="$(find "$TOOLCHAIN_ROOT" -mindepth 1 -maxdepth 1 -type d | head -n 1)"
CXX="$HOST_TOOLCHAIN/bin/armv7a-linux-androideabi24-clang++"
OUTPUT="$SCRIPT_DIR/src/texture-core/src/main/jniLibs/armeabi-v7a/libtexture_lab.so"
RETEXCON="$SCRIPT_DIR/native/retexcon"
# Accept the pre-rebrand TEXCONV_* variable names so existing build invocations
# cannot silently omit the Arm ASTC backend.
WITH_ARM_ASTC="${RETEXCON_WITH_ARM_ASTC:-${TEXCONV_WITH_ARM_ASTC:-0}}"
ARM_ASTC_VERSION="${RETEXCON_ARM_ASTC_VERSION:-${TEXCONV_ARM_ASTC_VERSION:-5.7.0}}"
ARM_ASTC_SOURCE="${RETEXCON_ARM_ASTC_SOURCE:-${TEXCONV_ARM_ASTC_SOURCE:-$SCRIPT_DIR/.cache/astc-encoder-$ARM_ASTC_VERSION}}"

[ -x "$CXX" ] || { echo "Android NDK ARMv7 compiler is unavailable: $CXX" >&2; exit 1; }
export PATH="$HOST_TOOLCHAIN/bin:$PATH"
mkdir -p "$(dirname "$OUTPUT")"

extra_objects=()
EXTRA_OBJECTS_VALUE="${RETEXCON_EXTRA_OBJECTS:-${TEXCONV_EXTRA_OBJECTS:-}}"
if [[ -n "$EXTRA_OBJECTS_VALUE" ]]; then
  read -r -a extra_objects <<< "$EXTRA_OBJECTS_VALUE"
  for object in "${extra_objects[@]}"; do
    [[ -f "$object" && "$object" == *.o ]] || {
      echo "RETEXCON_EXTRA_OBJECTS must contain readable .o files: $object" >&2
      exit 1
    }
  done
fi

sources=(
  "$SCRIPT_DIR/src/texture-core/src/main/cpp/texture_lab_jni.cpp"
  "$SCRIPT_DIR/src/texture-core/src/main/cpp/vulkan_texture_interop.cpp"
  "$RETEXCON/src/dds.cpp"
  "$RETEXCON/src/etc.cpp"
  "$RETEXCON/src/astc.cpp"
  "$RETEXCON/src/astc_native.cpp"
  "$RETEXCON/src/pipeline.cpp"
  "$RETEXCON/src/cpu.cpp"
  "$RETEXCON/src/cpu_neon.cpp"
)

arm_objects=()
if [[ "$WITH_ARM_ASTC" == "1" ]]; then
  if [[ ! -f "$ARM_ASTC_SOURCE/Source/astcenc.h" ]]; then
    mkdir -p "$(dirname "$ARM_ASTC_SOURCE")"
    archive="$(mktemp "${TMPDIR:-/tmp}/astc-encoder.XXXXXX.tar.gz")"
    curl -fsSL "https://github.com/ARM-software/astc-encoder/archive/refs/tags/$ARM_ASTC_VERSION.tar.gz" -o "$archive"
    mkdir -p "$ARM_ASTC_SOURCE"
    tar -xzf "$archive" --strip-components=1 -C "$ARM_ASTC_SOURCE"
  fi
  arm_build="$(mktemp -d "${TMPDIR:-/tmp}/texture-lab-arm-astc.XXXXXX")"
  mapfile -t arm_sources < <(find "$ARM_ASTC_SOURCE/Source" -maxdepth 1 -type f -name 'astcenc_*.cpp' ! -name 'astcenccli_*' | sort)
  [[ "${#arm_sources[@]}" -gt 0 ]] || { echo "Arm ASTC source tree is incomplete: $ARM_ASTC_SOURCE" >&2; exit 1; }
  for source in "${arm_sources[@]}"; do
    object="$arm_build/$(basename "${source%.cpp}").o"
    "$CXX" -std=c++14 -O3 -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections \
      -DASTCENC_NEON=0 -I"$ARM_ASTC_SOURCE/Source" -mfpu=neon -c "$source" -o "$object"
    arm_objects+=("$object")
  done
fi

native_definitions=()
native_includes=(-I"$RETEXCON/include" -I"$RETEXCON/src")
if [[ "$WITH_ARM_ASTC" == "1" ]]; then
  native_definitions+=(-DRETEXCON_ARM_ASTC=1)
  native_includes+=(-I"$ARM_ASTC_SOURCE/Source")
fi

"$CXX" \
  -std=c++20 -O3 -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections \
  "${native_definitions[@]}" -DRETEXCON_BUILD_NEON=1 -mfpu=neon \
  "${native_includes[@]}" \
  "${sources[@]}" \
  "${arm_objects[@]}" "${extra_objects[@]}" \
  -shared -static-libstdc++ -pthread -llog -ldl -lvulkan -lEGL -lGLESv2 -fuse-ld=lld \
  -Wl,--gc-sections -Wl,--no-undefined -Wl,-z,max-page-size=16384 \
  -o "$OUTPUT"

echo "  native: $OUTPUT ($(wc -c < "$OUTPUT") bytes)"

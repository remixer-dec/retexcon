#!/usr/bin/env bash
# astc-bench.sh - reliable host perf + accuracy harness and device A/B capture
# for the native ASTC encoder.
#
# Host measurement (perf + accuracy in one deterministic binary):
#   tools/astc-bench.sh build
#   tools/astc-bench.sh host [DDS] [CROP] [TRIALS] [QUALITY]
#     QUALITY: 0=Fast 1=Balanced 2=Best (default 1)
#
# Device measurement (renders through Texture Lab and records encode/render
# timing and similarity):
#   tools/astc-bench.sh device [DDS] [TARGET] [INSTANCES] [ZOOM] [ACCURACY]
#   tools/astc-bench.sh plugin            # build the hot-swap .so from source
#   tools/astc-bench.sh bench [DDS] [CROP] [TRIALS]
#
# Configuration (environment):
#   ASTCENC_ROOT    astcenc 5.7.0 checkout with a built lib  (default /tmp/opencode/astcenc)
#   ASTC_BENCH_WORK scratch dir                             (default /tmp/opencode/astcbench)
#   ASTC_BENCH_DATA captured result dir                     (default $ROOT/.bench)
#   ASTC_BENCH_DDS  default texture                         (default /tmp/opencode/big_rgba.dds)
#   Device: TEXTURE_LAB_ENDPOINT (default http://192.168.172.153:49322),
#           TEXTURE_LAB_TOKEN (or .token), ASTC_BENCH_PLUGIN
#   Remote NDK build host: TEXTURE_LAB_BUILD_HOST (default root@172.17.0.4),
#           TEXTURE_LAB_BUILD_PORT (2222), TEXTURE_LAB_BUILD_KEY
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SRC="$ROOT/native/retexcon/src"
INC="$ROOT/native/retexcon/include"
ASTCENC_ROOT="${ASTCENC_ROOT:-/tmp/opencode/astcenc}"
WORK="${ASTC_BENCH_WORK:-/tmp/opencode/astcbench}"
DATA="${ASTC_BENCH_DATA:-$ROOT/.bench}"
DEFAULT_DDS="${ASTC_BENCH_DDS:-/tmp/opencode/big_rgba.dds}"
TEXTURE_LAB_ENDPOINT="${TEXTURE_LAB_ENDPOINT:-http://192.168.172.153:49322}"
ASTC_LIB="$ASTCENC_ROOT/build/Source/libastcenc-native-static.a"
MEASURE="$WORK/astc_measure"

CXX_BIN="${CXX:-g++}"
# std=c++20 is needed by the NEON palette selector (consteval LUT). On an ARM
# host the encoder dispatch is built with NEON, matching the shipped device
# build, so the host number reflects what the plugin actually runs.
CXX_FLAGS=(-O3 -std=c++20 -fno-omit-frame-pointer)
MEASURE_SOURCES=()
case "$(uname -m)" in
  aarch64|arm64|arm*|armv7l)
    CXX_FLAGS+=(-DRETEXCON_BUILD_NEON=1)
    MEASURE_SOURCES+=("$SRC/cpu_neon.cpp") ;;
esac
if [[ "${ASTC_BENCH_NATIVE:-0}" == "1" ]]; then
  CXX_FLAGS+=(-march=native)
fi

log() { printf '%s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

build_measure() {
  mkdir -p "$WORK"
  [[ -f "$ASTCENC_ROOT/Source/astcenc_internal_entry.h" ]] || die "astcenc headers not found under $ASTCENC_ROOT"
  [[ -f "$ASTC_LIB" ]] || die "astcenc static lib not found: $ASTC_LIB"
  log "building $MEASURE"
  "$CXX_BIN" "${CXX_FLAGS[@]}" \
    -I"$SRC" -I"$INC" -I"$ASTCENC_ROOT/Source" \
    "$ROOT/tools/hostbench/astc_measure.cpp" \
    "$SRC/astc_native.cpp" "$SRC/cpu.cpp" "${MEASURE_SOURCES[@]}" "$SRC/dds.cpp" "$SRC/astc.cpp" \
    "$ASTC_LIB" -lpthread -o "$MEASURE"
}

host() {
  local dds="${1:-$DEFAULT_DDS}" crop="${2:-256}" trials="${3:-5}" quality="${4:-1}"
  [[ -x "$MEASURE" ]] || build_measure
  mkdir -p "$DATA"
  local stamp; stamp="$(date -u +%Y%m%dT%H%M%SZ)"
  local out="$DATA/host_${stamp}.txt"
  "$MEASURE" "$dds" "$crop" "$trials" "$quality" | tee "$out"
  ln -sf "$(basename "$out")" "$DATA/host_latest.txt"
  log "saved: $out"
}

# ---- device --------------------------------------------------------------

device_env() {
  if [[ -z "${TEXTURE_LAB_ENDPOINT:-}" ]]; then die "TEXTURE_LAB_ENDPOINT is not set"; fi
  if [[ -z "${TEXTURE_LAB_TOKEN:-}" && -f "$ROOT/.token" ]]; then
    export TEXTURE_LAB_TOKEN; TEXTURE_LAB_TOKEN="$(cat "$ROOT/.token")"
  fi
  [[ -n "${TEXTURE_LAB_TOKEN:-}" ]] || die "TEXTURE_LAB_TOKEN is unavailable"
}

device_status() { device_env; curl -fsS -H "Authorization: Bearer $TEXTURE_LAB_TOKEN" \
  "$TEXTURE_LAB_ENDPOINT/v1/status"; printf '\n'; }

upload_plugin() {
  local plugin="${1:-${ASTC_BENCH_PLUGIN:-}}"
  [[ -n "$plugin" && -f "$plugin" ]] || die "plugin .so not found (ASTC_BENCH_PLUGIN)"
  device_env
  log "uploading plugin $(sha256sum "$plugin" | cut -d' ' -f1)"
  curl -fsS -H "Authorization: Bearer $TEXTURE_LAB_TOKEN" -H 'Content-Type: application/octet-stream' \
    --data-binary "@$plugin" "$TEXTURE_LAB_ENDPOINT/v1/reencoder"; printf '\n'
}

# Build the hot-swap plugin .so from the current source on the remote NDK host.
build_plugin() {
  local out="${1:-$WORK/plugin.so}"
  local build_host="${TEXTURE_LAB_BUILD_HOST:-root@172.17.0.4}"
  local build_port="${TEXTURE_LAB_BUILD_PORT:-2222}"
  local build_key="${TEXTURE_LAB_BUILD_KEY:-/root/.ssh/id_dropbear}"
  local remote_dir="/tmp/astc-bench-plugin-$$"
  local extra="${ASTC_BENCH_EXTRA_FLAGS:-}"
  mkdir -p "$WORK"; local tar="$WORK/plugin-src.tar.gz"
  tar -C "$ROOT" -czf "$tar" \
    native/retexcon/src native/retexcon/include tools/hostbench/plugin_shim.cpp
  ssh -i "$build_key" -p "$build_port" -o StrictHostKeyChecking=no "$build_host" "mkdir -p '$remote_dir'"
  scp -O -q -i "$build_key" -P "$build_port" "$tar" "$build_host:$remote_dir/src.tar.gz"
  ssh -i "$build_key" -p "$build_port" -o StrictHostKeyChecking=no "$build_host" \
    "set -e; cd '$remote_dir'; tar -xzf src.tar.gz; toolchain=\$(find /workspace/android-ndk-r23/toolchains/llvm/prebuilt -mindepth 1 -maxdepth 1 -type d | head -n1); \"\$toolchain/bin/armv7a-linux-androideabi24-clang++\" -std=c++20 -O3 -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DRETEXCON_BUILD_NEON=1 -mfpu=neon $extra -Inative/retexcon/include -Inative/retexcon/src tools/hostbench/plugin_shim.cpp native/retexcon/src/dds.cpp native/retexcon/src/etc.cpp native/retexcon/src/astc.cpp native/retexcon/src/astc_native.cpp native/retexcon/src/pipeline.cpp native/retexcon/src/cpu.cpp native/retexcon/src/cpu_neon.cpp -shared -static-libstdc++ -pthread -llog -ldl -fuse-ld=lld -Wl,--gc-sections -Wl,--no-undefined -Wl,-z,max-page-size=16384 -o plugin.so; rm -f src.tar.gz"
  scp -O -q -i "$build_key" -P "$build_port" "$build_host:$remote_dir/plugin.so" "$out"
  ssh -i "$build_key" -p "$build_port" -o StrictHostKeyChecking=no "$build_host" "rm -rf '$remote_dir'"
  log "plugin: $out ($(wc -c < "$out") bytes, $(sha256sum "$out" | cut -d' ' -f1))"
}

# Render once, retrying as an async job when the synchronous call is slow.
device_render() {
  local dds="$1" target="$2" instances="$3" zoom="$4" accuracy="$5"
  local timeout="${ASTC_BENCH_TIMEOUT:-240}"
  [[ -f "$dds" ]] || die "texture not found: $dds"
  local url="$TEXTURE_LAB_ENDPOINT/v1/render?texture=0&instances=$instances&zoom=$zoom&accuracy=$accuracy"
  [[ -z "$target" ]] || url="$url&target=$target"
  curl -sS -m "$timeout" -H "Authorization: Bearer $TEXTURE_LAB_TOKEN" \
    -H 'Content-Type: application/octet-stream' --data-binary "@$dds" "$url"
}

device() {
  local dds="${1:-$DEFAULT_DDS}" target="${2:-astc-4x4}" instances="${3:-1}" zoom="${4:-1}" accuracy="${5:-global}"
  device_env
  if [[ -n "${ASTC_BENCH_PLUGIN:-}" ]]; then upload_plugin "$ASTC_BENCH_PLUGIN"; fi
  local status; status="$(device_status)"
  local plugin_id; plugin_id="$(printf '%s' "$status" | jq -r '.plugin.id // "builtin"')"
  mkdir -p "$DATA"
  local stamp; stamp="$(date -u +%Y%m%dT%H%M%SZ)"
  local body; body="$(device_render "$dds" "$target" "$instances" "$zoom" "$accuracy")"
  printf '%s\n' "$body" > "$DATA/device_${stamp}.json"
  printf '%s\n' "$body" | jq -r --arg plugin "$plugin_id" --arg tex "$(basename "$dds")" --arg target "$target" '
    if .error then "FAILED \(.error.code): \(.error.message)"
    else "texture=\($tex) target=\($target) plugin=\($plugin) status=\(.status)\n" +
         "  similarity MAE=\(.similarity.mean_absolute_error) max=\(.similarity.max_channel_error) ratio=\(.similarity.ratio)\n" +
         "  channels r/g/b/a=\(.similarity.channel_mean_absolute_error.r)/\(.similarity.channel_mean_absolute_error.g)/\(.similarity.channel_mean_absolute_error.b)/\(.similarity.channel_mean_absolute_error.a)\n" +
         "  timing elapsed_ms=\(.elapsed_ms) upload_ms=\(.memory.upload_ms) draw_ms=\(.memory.draw_ms)"
    end' || { cat "$body"; printf '\n'; }
  log "saved: $DATA/device_${stamp}.json"
}

bench() {
  host "${1:-$DEFAULT_DDS}" "${2:-256}" "${3:-5}" "${4:-1}"
  if [[ -n "${TEXTURE_LAB_ENDPOINT:-}" ]]; then device "${1:-$DEFAULT_DDS}"; fi
}

cmd="${1:-help}"; shift || true
case "$cmd" in
  build) build_measure ;;
  host) host "$@" ;;
  device) device "$@" ;;
  plugin) build_plugin "$@" ;;
  status) device_status ;;
  bench) bench "$@" ;;
  *) sed -n '2,30p' "${BASH_SOURCE[0]}" ;;
esac

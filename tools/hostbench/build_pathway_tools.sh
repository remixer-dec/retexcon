#!/usr/bin/env bash
# Build the PATHWAY.md compressed-source experiment tools against the current
# source tree and astcenc's independent decoder.
#
#   tools/hostbench/build_pathway_tools.sh [OUTDIR]
#
# Environment: ASTCENC_ROOT (default /tmp/opencode/astcenc), CXX (default g++).
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SRC="$ROOT/native/retexcon/src"
INC="$ROOT/native/retexcon/include"
ASTCENC_ROOT="${ASTCENC_ROOT:-/tmp/opencode/astcenc}"
ASTC_LIB="$ASTCENC_ROOT/build/Source/libastcenc-native-static.a"
OUT="${1:-/tmp/opencode/pathway}"
CXX_BIN="${CXX:-g++}"

[[ -f "$ASTC_LIB" ]] || { echo "error: astcenc static lib not found: $ASTC_LIB" >&2; exit 1; }
mkdir -p "$OUT"

FLAGS=(-O3 -std=c++20 -fno-omit-frame-pointer)
EXTRA_SRC=()
case "$(uname -m)" in
  aarch64|arm64|arm*|armv7l) FLAGS+=(-DRETEXCON_BUILD_NEON=1); EXTRA_SRC+=("$SRC/cpu_neon.cpp") ;;
esac

for tool in pathway_probe bc1_transcode_validate bc23_probe e6_probe e7_probe dual_alpha_probe dual_seed_probe bc3_classify_probe binary_dual_probe astc_vs_dds; do
  echo "building $OUT/$tool"
  "$CXX_BIN" "${FLAGS[@]}" -I"$SRC" -I"$INC" -I"$ASTCENC_ROOT/Source" \
    "$ROOT/tools/hostbench/$tool.cpp" \
    "$SRC/astc_native.cpp" "$SRC/cpu.cpp" "${EXTRA_SRC[@]}" "$SRC/dds.cpp" "$SRC/astc.cpp" \
    "$ASTC_LIB" -lpthread -o "$OUT/$tool"
done
echo "done: $OUT/{pathway_probe,bc1_transcode_validate,bc23_probe,e6_probe,e7_probe,dual_alpha_probe,dual_seed_probe,bc3_classify_probe,binary_dual_probe,astc_vs_dds}"

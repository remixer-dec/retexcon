#!/usr/bin/env bash
set -euo pipefail

PACKAGE=com.remixer_dec.texture.lab
PORT=49322
ENDPOINT="${TEXTURE_LAB_ENDPOINT:-}"

usage() {
  cat <<'EOF'
Usage:
  tools/texture-lab-client.sh status
  tools/texture-lab-client.sh inspect HOST_FILE
  tools/texture-lab-client.sh render HOST_FILE [TEXTURE_INDEX] [TARGET_ID] [INSTANCES] [ZOOM] [ACCURACY]
  tools/texture-lab-client.sh job HOST_FILE [TEXTURE_INDEX] [TARGET_ID] [INSTANCES] [ZOOM] [ACCURACY]
  tools/texture-lab-client.sh poll JOB_ID
  tools/texture-lab-client.sh retry JOB_ID
  tools/texture-lab-client.sh benchmark HOST_FILE
  tools/texture-lab-client.sh render-path DEVICE_PATH [TEXTURE_INDEX] [TARGET_ID] [INSTANCES] [ZOOM] [ACCURACY]
  tools/texture-lab-client.sh render-folder-path RELATIVE_PATH [TEXTURE_INDEX] [TARGET_ID] [INSTANCES] [ZOOM] [ACCURACY]
  tools/texture-lab-client.sh screenshot RESULT_ID OUTPUT.png
  tools/texture-lab-client.sh plugin-so PLUGIN.so
  tools/texture-lab-client.sh plugin-object PLUGIN.o [MORE.o ...]
  tools/texture-lab-client.sh plugin-reset

Set TEXTURE_LAB_TOKEN to bypass token discovery through adb run-as.

For direct LAN mode set `TEXTURE_LAB_ENDPOINT` and `TEXTURE_LAB_TOKEN`; ADB is
only used automatically when the endpoint is omitted.
EOF
}

command -v curl >/dev/null || { echo "curl is required" >&2; exit 1; }

TOKEN="${TEXTURE_LAB_TOKEN:-}"
if [ -z "$ENDPOINT" ]; then
  if command -v adb >/dev/null 2>&1; then
    adb forward "tcp:$PORT" "tcp:$PORT" >/dev/null
    ENDPOINT="http://127.0.0.1:$PORT"
    if [ -z "$TOKEN" ]; then
      TOKEN="$(adb shell run-as "$PACKAGE" cat files/auth-token | tr -d '\r\n')"
    fi
  else
    # No LAN endpoint given and no adb: default to the device's LAN address.
    ENDPOINT="http://192.168.172.153:$PORT"
  fi
fi
[ -n "$TOKEN" ] || { echo "Texture Lab token is unavailable; launch the app first" >&2; exit 1; }

auth=(-H "Authorization: Bearer $TOKEN")
command_name="${1:-}"

case "$command_name" in
  status)
    curl -fsS "${auth[@]}" "$ENDPOINT/v1/status"
    ;;
  inspect)
    file="${2:-}"
    [ -f "$file" ] || { echo "host file is unavailable: $file" >&2; exit 1; }
    curl -fsS "${auth[@]}" -H 'Content-Type: application/octet-stream' \
      --data-binary "@$file" "$ENDPOINT/v1/inspect"
    ;;
  render)
    file="${2:-}"
    texture_index="${3:-0}"
    target_id="${4:-}"
    instances="${5:-1}"
    zoom="${6:-1}"
    accuracy="${7:-global}"
    [ -f "$file" ] || { echo "host file is unavailable: $file" >&2; exit 1; }
    url="$ENDPOINT/v1/render?texture=$texture_index&instances=$instances&zoom=$zoom&accuracy=$accuracy"
    [ -z "$target_id" ] || url="$url&target=$target_id"
    curl -fsS "${auth[@]}" -H 'Content-Type: application/octet-stream' \
      --data-binary "@$file" "$url"
    ;;
  job)
    file="${2:-}"
    texture_index="${3:-0}"
    target_id="${4:-}"
    instances="${5:-1}"
    zoom="${6:-1}"
    accuracy="${7:-global}"
    [ -f "$file" ] || { echo "host file is unavailable: $file" >&2; exit 1; }
    url="$ENDPOINT/v1/jobs?texture=$texture_index&instances=$instances&zoom=$zoom&accuracy=$accuracy"
    [ -z "$target_id" ] || url="$url&target=$target_id"
    curl -fsS "${auth[@]}" -H 'Content-Type: application/octet-stream' \
      --data-binary "@$file" "$url"
    ;;
  poll)
    job_id="${2:-}"
    [ -n "$job_id" ] || { usage >&2; exit 1; }
    while true; do
      response="$(curl -fsS "${auth[@]}" "$ENDPOINT/v1/jobs/$job_id")"
      printf '%s\n' "$response"
      status="$(printf '%s' "$response" | sed -n 's/.*"status":"\([^"]*\)".*/\1/p')"
      case "$status" in
        succeeded|failed|timeout) break ;;
      esac
      sleep 1
    done
    ;;
  retry)
    job_id="${2:-}"
    [ -n "$job_id" ] || { usage >&2; exit 1; }
    curl -fsS "${auth[@]}" -X POST "$ENDPOINT/v1/jobs/$job_id/retry"
    ;;
  benchmark)
    file="${2:-}"
    [ -f "$file" ] || { echo "host file is unavailable: $file" >&2; exit 1; }
    inspection="$(curl -fsS "${auth[@]}" -H 'Content-Type: application/octet-stream' \
      --data-binary "@$file" "$ENDPOINT/v1/inspect")"
    targets=(astc-4x4 astc-6x6 astc-8x8 astc-10x10 etc2-rgb8a1 etc1-rgb8)
    if printf '%s' "$inspection" | grep -q 'astc-4x4-arm'; then
      targets+=(astc-4x4-arm astc-6x6-arm astc-8x8-arm astc-10x10-arm)
    fi
    for target_id in "${targets[@]}"; do
      for instances in 1000 10000 100000; do
        echo "format=$target_id instances=$instances zoom=1"
        curl -fsS "${auth[@]}" -H 'Content-Type: application/octet-stream' \
          --data-binary "@$file" \
          "$ENDPOINT/v1/render?texture=0&target=$target_id&instances=$instances&zoom=1"
        printf '\n'
      done
    done
    ;;
  render-path)
    device_path="${2:-}"
    texture_index="${3:-0}"
    target_id="${4:-}"
    instances="${5:-1}"
    zoom="${6:-1}"
    accuracy="${7:-global}"
    [ -n "$device_path" ] || { usage >&2; exit 1; }
    url="$ENDPOINT/v1/render-path?texture=$texture_index&instances=$instances&zoom=$zoom&accuracy=$accuracy"
    [ -z "$target_id" ] || url="$url&target=$target_id"
    curl -fsS "${auth[@]}" -H 'Content-Type: text/plain' --data-binary "$device_path" "$url"
    ;;
  render-folder-path)
    relative_path="${2:-}"
    texture_index="${3:-0}"
    target_id="${4:-}"
    instances="${5:-1}"
    zoom="${6:-1}"
    accuracy="${7:-global}"
    [ -n "$relative_path" ] || { usage >&2; exit 1; }
    url="$ENDPOINT/v1/render-granted-path?texture=$texture_index&instances=$instances&zoom=$zoom&accuracy=$accuracy"
    [ -z "$target_id" ] || url="$url&target=$target_id"
    curl -fsS "${auth[@]}" -H 'Content-Type: text/plain' --data-binary "$relative_path" "$url"
    ;;
  screenshot)
    result_id="${2:-}"
    output="${3:-}"
    [ -n "$result_id" ] && [ -n "$output" ] || { usage >&2; exit 1; }
    curl -fsS "${auth[@]}" "$ENDPOINT/v1/results/$result_id/screenshot.png" -o "$output"
    ;;
  plugin-so)
    plugin="${2:-}"
    [ -f "$plugin" ] || { echo "plugin is unavailable: $plugin" >&2; exit 1; }
    curl -fsS "${auth[@]}" -H 'Content-Type: application/octet-stream' \
      --data-binary "@$plugin" "$ENDPOINT/v1/reencoder"
    ;;
  plugin-object)
    shift
    [ "$#" -gt 0 ] || { usage >&2; exit 1; }
    for object in "$@"; do
      [ -f "$object" ] && [[ "$object" == *.o ]] || { echo "object is unavailable: $object" >&2; exit 1; }
    done
    build_host="${TEXTURE_LAB_BUILD_HOST:-root@172.17.0.4}"
    build_port="${TEXTURE_LAB_BUILD_PORT:-2222}"
    build_key="${TEXTURE_LAB_BUILD_KEY:-/root/.ssh/id_dropbear}"
    build_root="${TEXTURE_LAB_BUILD_ROOT:-/workspace/retexcon/hot-swap}"
    plugin_id="$(sha256sum "$@" | sha256sum | cut -d' ' -f1)"
    remote_dir="$build_root/$plugin_id"
    ssh -i "$build_key" -p "$build_port" "$build_host" "mkdir -p '$remote_dir'"
    object_index=0
    for object in "$@"; do
      scp -O -q -i "$build_key" -P "$build_port" "$object" "$build_host:$remote_dir/object-$object_index.o"
      object_index=$((object_index + 1))
    done
    ssh -i "$build_key" -p "$build_port" "$build_host" \
      "set -e; toolchain=\$(find /workspace/android-ndk-r23/toolchains/llvm/prebuilt -mindepth 1 -maxdepth 1 -type d | head -n1); \"\$toolchain/bin/armv7a-linux-androideabi24-clang++\" -shared -static-libstdc++ -pthread -llog -ldl -fuse-ld=lld -Wl,--no-undefined -Wl,-z,max-page-size=16384 '$remote_dir'/*.o -o '$remote_dir/plugin.so'"
    linked_plugin="$(mktemp "${TMPDIR:-/tmp}/texture-lab-plugin.XXXXXX.so")"
    trap 'unlink "$linked_plugin" 2>/dev/null || true' EXIT
    scp -O -q -i "$build_key" -P "$build_port" "$build_host:$remote_dir/plugin.so" "$linked_plugin"
    curl -fsS "${auth[@]}" -H 'Content-Type: application/octet-stream' \
      --data-binary "@$linked_plugin" "$ENDPOINT/v1/reencoder"
    ;;
  plugin-reset)
    curl -fsS "${auth[@]}" -X DELETE "$ENDPOINT/v1/reencoder"
    ;;
  *)
    usage >&2
    exit 1
    ;;
esac
printf '\n'

#!/usr/bin/env bash
# Build the ReTexCon DDS reencoder test app APK.
#   ./build.sh                 # release
#   ./build.sh --debug         # debug build
#   ./build.sh --release       # release build
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ANDROID_SRC="$SCRIPT_DIR/src"
ANDROID_SDK="${ANDROID_HOME:-/opt/android-sdk}"

BUILD_TYPE="release"

for arg in "$@"; do
  case "$arg" in
    --debug)        BUILD_TYPE="debug" ;;
    --release)      BUILD_TYPE="release" ;;
    --texture-lab)  : ;; # single module now; accepted for compatibility
    -h|--help)
      sed -n '2,5p' "$0"; exit 0 ;;
    *) echo "unknown arg: $arg" >&2; exit 1 ;;
  esac
done

# ── Android build ─────────────────────────────────────────────────────────────
export ANDROID_HOME="$ANDROID_SDK"
export ANDROID_SDK_ROOT="$ANDROID_SDK"

ANDROID_NDK_ROOT="${ANDROID_NDK_ROOT:-/workspace/android-ndk-r23}" \
  bash "$SCRIPT_DIR/build-texture-native.sh"

cd "$ANDROID_SRC"

if [ ! -f gradlew ]; then
  command -v gradle >/dev/null || { echo "gradle missing; run env.setup.sh" >&2; exit 1; }
  gradle wrapper --gradle-version 8.10.2 --distribution-type bin >/dev/null
fi
chmod +x gradlew

# Point AGP at the native aarch64 aapt2 if we're on arm.
ARCH="$(uname -m)"
GRADLE_ARGS=()
if [ "$ARCH" = "aarch64" ] && [ -f "$ANDROID_SDK/build-tools/35.0.2/aapt2" ]; then
  export GRADLE_OPTS="${GRADLE_OPTS:-} -Dandroid.aapt2FromMavenOverride=$ANDROID_SDK/build-tools/35.0.2/aapt2"
  GRADLE_ARGS+=("-Pandroid.aapt2FromMavenOverride=$ANDROID_SDK/build-tools/35.0.2/aapt2")
fi

if [ "$BUILD_TYPE" = "debug" ]; then
  ./gradlew :texture-core:contractCheck :texture-lab:assembleDebug "${GRADLE_ARGS[@]}" --no-daemon --rerun-tasks
  APK="$ANDROID_SRC/texture-lab/build/outputs/apk/debug/texture-lab-debug.apk"
else
  ./gradlew :texture-core:contractCheck :texture-lab:assembleRelease "${GRADLE_ARGS[@]}" --no-daemon --rerun-tasks
  APK="$ANDROID_SRC/texture-lab/build/outputs/apk/release/texture-lab-release.apk"
fi

# Gradle has already aligned and signed the APK. Rewriting its ZIP entries
# invalidates v2+ signatures and can compress resources.arsc, blocking installs.

echo ""
echo "════════════════════════════════════════════════"
echo "Build OK ($BUILD_TYPE)"
echo "  APK:  $APK"
echo "  Size: $(wc -c < "$APK") bytes"
echo "════════════════════════════════════════════════"

#!/usr/bin/env bash
# Build the starter or isolated Texture Lab APK.
#   ./build.sh                     # release, webview=single
#   ./build.sh --webview=vue       # release, vite/vue3 webview
#   ./build.sh --texture-lab --debug
#   ./build.sh --debug             # debug build
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ANDROID_SRC="$SCRIPT_DIR/src"
ANDROID_SDK="${ANDROID_HOME:-/opt/android-sdk}"
ASSETS_DIR="$ANDROID_SRC/app/src/main/assets/webview"

BUILD_TYPE="release"
WEBVIEW_MODE="single"
APP_MODULE="app"

for arg in "$@"; do
  case "$arg" in
    --webview=*) WEBVIEW_MODE="${arg#*=}" ;;
    --texture-lab) APP_MODULE="texture-lab" ;;
    --app=starter) APP_MODULE="app" ;;
    --app=texture-lab) APP_MODULE="texture-lab" ;;
    --debug)     BUILD_TYPE="debug" ;;
    --release)   BUILD_TYPE="release" ;;
    -h|--help)
      sed -n '2,5p' "$0"; exit 0 ;;
    *) echo "unknown arg: $arg" >&2; exit 1 ;;
  esac
done

# ── Webview build ─────────────────────────────────────────────────────────────
build_single() {
  local src="$SCRIPT_DIR/webview/single/index.html"
  local cache="$SCRIPT_DIR/.cache"
  local vue="$cache/vue.runtime.global.prod.js"
  mkdir -p "$cache"
  if [ ! -s "$vue" ]; then
    curl -fsSL "https://unpkg.com/vue@3/dist/vue.runtime.global.prod.js" -o "$vue.tmp"
    mv "$vue.tmp" "$vue"
  fi

  rm -rf "$ASSETS_DIR"; mkdir -p "$ASSETS_DIR"
  awk -v runtime="$vue" '
    /<!--VUE_RUNTIME-->/ {
      print "<script>"
      while ((getline line < runtime) > 0) print line
      print "</script>"
      next
    }
    { print }
  ' "$src" > "$ASSETS_DIR/index.html"
  echo "  webview: single ($(du -h "$ASSETS_DIR/index.html" | cut -f1))"
}

build_vue() {
  local proj="$SCRIPT_DIR/webview/vue-project"
  (cd "$proj" && npm install --no-audit --no-fund --silent && npm run build --silent)
  rm -rf "$ASSETS_DIR"; mkdir -p "$ASSETS_DIR"
  cp -r "$proj/dist/"* "$ASSETS_DIR/"
  echo "  webview: vue ($(du -sh "$ASSETS_DIR" | cut -f1))"
}

if [ "$APP_MODULE" = "app" ]; then
  case "$WEBVIEW_MODE" in
    single) build_single ;;
    vue)    build_vue ;;
    skip)   echo "  webview: skipped (reusing existing assets)" ;;
    *) echo "unknown --webview mode: $WEBVIEW_MODE" >&2; exit 1 ;;
  esac
else
  echo "  webview: not used by Texture Lab"
fi

# ── Android build ─────────────────────────────────────────────────────────────
export ANDROID_HOME="$ANDROID_SDK"
export ANDROID_SDK_ROOT="$ANDROID_SDK"

if [ "$APP_MODULE" = "texture-lab" ]; then
  ANDROID_NDK_ROOT="${ANDROID_NDK_ROOT:-/workspace/android-ndk-r23}" \
    bash "$SCRIPT_DIR/build-texture-native.sh"
fi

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
  if [ "$APP_MODULE" = "texture-lab" ]; then
    ./gradlew :texture-core:contractCheck ":$APP_MODULE:assembleDebug" "${GRADLE_ARGS[@]}" --no-daemon --rerun-tasks
  else
    ./gradlew ":$APP_MODULE:assembleDebug" "${GRADLE_ARGS[@]}" --no-daemon
  fi
  APK="$ANDROID_SRC/$APP_MODULE/build/outputs/apk/debug/$APP_MODULE-debug.apk"
else
  if [ "$APP_MODULE" = "texture-lab" ]; then
    ./gradlew :texture-core:contractCheck ":$APP_MODULE:assembleRelease" "${GRADLE_ARGS[@]}" --no-daemon --rerun-tasks
  else
    ./gradlew ":$APP_MODULE:assembleRelease" "${GRADLE_ARGS[@]}" --no-daemon
  fi
  APK="$ANDROID_SRC/$APP_MODULE/build/outputs/apk/release/$APP_MODULE-release.apk"
fi

# Gradle has already aligned and signed the APK. Rewriting its ZIP entries
# invalidates v2+ signatures and can compress resources.arsc, blocking installs.

echo ""
echo "════════════════════════════════════════════════"
echo "Build OK ($BUILD_TYPE)"
echo "  App:  $APP_MODULE"
echo "  APK:  $APK"
echo "  Size: $(wc -c < "$APK") bytes"
echo "════════════════════════════════════════════════"

# android-starter

Tiny Android + WebView template. One Kotlin activity, one WebView, one HTML app.
Release-first: minify + resource shrink + runtime-only Vue. App package:
`com.remixer_dec.starter` (hyphens aren't valid in Java package names, so underscore).

The Gradle project also contains an isolated, removable Texture Lab used while
developing the DDS texture reencoder. The production starter does not depend on it.

## Layout

```
android-starter/
├── env.setup.sh              # one-shot VM bootstrap (x86_64 + aarch64)
├── build.sh                  # build release/debug APK + webview
├── src/                      # Android Gradle project (Kotlin DSL)
│   ├── build.gradle.kts
│   ├── settings.gradle.kts
│   ├── gradle.properties
│   ├── app/
│       ├── build.gradle.kts  # release, minify, shrinkResources, en-only
│       ├── proguard-rules.pro
│       └── src/main/
│           ├── AndroidManifest.xml
│           └── kotlin/com/remixer_dec/starter/MainActivity.kt
│   ├── texture-core/         # reusable DDS/reencoder contract and metrics
│   └── texture-lab/          # temporary picker, GLES preview, and loopback API
├── native/retexcon/               # integrated DDS → ASTC/ETC C++ library
└── webview/
    ├── single/index.html     # HTML + render function, Vue runtime inlined at build time
    └── vue-project/          # full Vite + Vue 3 + TS project
```

The Android source tree is intentionally stripped: no icon, no `res/values`,
no AppCompat/AndroidX deps, `buildConfig`/`resValues` disabled, locale filter
set to `en`. Only `kotlin-stdlib` is pulled in (and R8 shrinks it).

## Usage

```bash
# 1. On a fresh VM (x86_64 or aarch64), once:
sudo ./env.setup.sh

# 2. Build. Defaults: release + single-file webview.
./build.sh                     # release, single HTML
./build.sh --webview=vue       # release, Vite/Vue build
./build.sh --debug             # debug APK
./build.sh --webview=skip      # reuse existing assets/webview/
./build.sh --texture-lab --debug # build only the temporary Texture Lab
```

Output APK: `src/app/build/outputs/apk/release/app-release.apk`.

## Texture Lab

Texture Lab is documented and built independently in
[`src/texture-lab/README.md`](src/texture-lab/README.md).

## Webview modes

**`single`** — `webview/single/index.html` with a `<!--VUE_RUNTIME-->` marker.
`build.sh` fetches `vue.runtime.global.prod.js` (cached under `.cache/`) and inlines
it into the shipped HTML. The page uses Vue's `h()` render function and `ref()`
reactivity, so the template compiler is unnecessary. Edit the render function to
change the UI; HTML templates require the compiler or the `vue` build mode.
Fully offline, no network at runtime.

**`vue`** — `webview/vue-project/` is a standard Vite + Vue 3 project
(`npm install && npm run build`). Output from `dist/` is copied into the APK's
assets. `base: './'` makes it work from `file:///android_asset/`.
Templates are compiled at build time. The starter uses the Composition API;
`__VUE_OPTIONS_API__` is disabled in `vite.config.ts` to omit unused runtime code.
Re-enable it if future components or dependencies need the Options API.

Both variants already set touch-friendly CSS: `touch-action: manipulation`
(kills the 300 ms tap delay), `overscroll-behavior: none`, disabled text
selection outside of inputs, `-webkit-tap-highlight-color: transparent`, and
safe-area-inset padding.

## Release sizing

Both modes retain Vue and the touch-friendly counter UI. The single-file mode
omits Vue's template compiler; the Vite mode also tree-shakes unused runtime code.
R8 handles code shrinking using AGP's generated manifest keep rules, without a
blanket keep rule for every activity member. SDK dependency metadata is omitted
from APKs, and release builds omit legacy v1 signatures because `minSdk` is 24.

`build.sh` reports the final APK's byte size. Previous post-compression sizes are
not valid installable-APK benchmarks; sizes need to be measured after rebuilding.

## Signing

The release build is signed with `~/.android/debug.keystore` so the APK is
installable immediately. `env.setup.sh` generates that keystore if missing.
**Replace `signingConfigs.release` in `src/app/build.gradle.kts` before
publishing anything real.**

Gradle handles alignment and signing; `build.sh` leaves that APK intact. Running
`advzip` or rewriting alignment after signing invalidates v2+ signatures.
Recompression can also compress `resources.arsc`, which must remain uncompressed
and four-byte aligned for this target SDK. See Android's
[signing rules](https://developer.android.com/tools/apksigner) and
[resource packaging requirements](https://developer.android.com/about/versions/11/behavior-changes-11#compressed-resource-file).

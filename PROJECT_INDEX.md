# Project index

| Path | Description |
| --- | --- |
| `README.md` | Project overview, layout, build usage, and release notes. |
| `.gitignore` | Ignores caches, Gradle outputs, local SDK files, and web build artifacts. |
| `build.sh` | Builds the selected WebView variant and Android APK. |
| `env.setup.sh` | Installs the Android build environment and creates the Gradle wrapper and debug keystore. |
| `src/build.gradle.kts` | Declares Android Gradle and Kotlin plugin versions. |
| `src/settings.gradle.kts` | Configures repositories and includes the app module. |
| `src/gradle.properties` | Gradle project properties. |
| `src/gradlew` | Unix Gradle wrapper launcher. |
| `src/gradlew.bat` | Windows Gradle wrapper launcher. |
| `src/gradle/wrapper/gradle-wrapper.jar` | Gradle wrapper runtime. |
| `src/gradle/wrapper/gradle-wrapper.properties` | Gradle distribution settings. |
| `src/app/build.gradle.kts` | Android app configuration, signing, shrinking, and packaging. |
| `src/app/proguard-rules.pro` | App-specific R8/ProGuard rules. |
| `src/app/src/main/AndroidManifest.xml` | Declares the app and launcher activity. |
| `src/app/src/main/kotlin/com/remixer_dec/starter/MainActivity.kt` | Hosts a JavaScript-enabled WebView loading the bundled HTML. |
| `src/texture-core/src/main/kotlin/com/remixer_dec/texture/core/TextureContract.kt` | Reencoder boundary, GPU texture model, processing result, and similarity metrics. |
| `src/texture-core/src/main/kotlin/com/remixer_dec/texture/core/DdsInspector.kt` | Bounded DDS header inspection and texture selection metadata. |
| `src/texture-core/src/main/kotlin/com/remixer_dec/texture/core/RgbaDdsSmokeReencoder.kt` | Uncompressed-DDS adapter retained for isolated harness contract checks. |
| `src/texture-core/src/main/kotlin/com/remixer_dec/texture/core/NativeRetexconReencoder.kt` | Production harness adapter for DDS decode and ASTC/ETC conversion. |
| `src/texture-core/src/main/kotlin/com/remixer_dec/texture/core/NativeRetexcon.kt` | Bounded JNI result parser for decoded RGBA and compressed mip chains. |
| `src/texture-core/src/main/cpp/texture_lab_jni.cpp` | JNI bridge collecting retexcon tiles and exposing reference DDS decode. |
| `native/retexcon/` | Integrated C++20 DDS-to-ASTC/ETC encoder library and its original tests/docs. |
| `build-texture-native.sh` | Builds the ARMv7 JNI library with the provisioned Android NDK. |
| `src/texture-core/src/test/kotlin/com/remixer_dec/texture/core/TextureCoreContractCheck.kt` | Dependency-free DDS channel-order and similarity contract checks. |
| `src/texture-lab/src/main/kotlin/com/remixer_dec/texture/lab/TextureComponents.kt` | Single integration point for the separately developed reencoder. |
| `src/texture-lab/README.md` | Texture Lab build, API, folder-grant, encoder, and plugin workflow. |
| `src/texture-lab/src/main/kotlin/com/remixer_dec/texture/lab/TextureLabApiService.kt` | Same-process foreground service that owns the loopback API. |
| `src/texture-lab/src/main/kotlin/com/remixer_dec/texture/lab/MainActivity.kt` | Manual DDS picker, texture/target selectors, preview, and metrics. |
| `src/texture-lab/src/main/kotlin/com/remixer_dec/texture/lab/TexturePreviewView.kt` | Game-compatible GLES2 upload, preview, source-sized offscreen capture, and PNG output. |
| `src/texture-lab/src/main/kotlin/com/remixer_dec/texture/lab/TextureLabServer.kt` | Authenticated loopback API for inspection, rendering, metadata, and screenshots. |
| `src/texture-lab/src/main/kotlin/com/remixer_dec/texture/lab/TextureLabJobManager.kt` | Serial pollable render jobs with retry support. |
| `tools/texture-lab-client.sh` | ADB-forwarded host client accepting ordinary host file paths. |
| `tools/astc-bench.sh` | Host perf+accuracy harness (`astc_measure`) and device A/B capture for the native ASTC encoder. |
| `tools/hostbench/astc_measure.cpp` | Single-binary host benchmark: times `native_astc_encode_block` and scores it with astcenc's decoder; built-in synthetic corpus. |
| `tools/hostbench/mt_bench.cpp` | ASTC-only 1/2/4/8-thread scaling bench on a DDS mip. |
| `tools/hostbench/plugin_shim.cpp` | Hot-swap reencoder C ABI shim, used to build the device test plugin. |
| `native/retexcon/include/retexcon/texture_lab_plugin.h` | Stable C ABI for build-time `.o` reencoder plugins. |
| `webview/single/index.html` | Vue render-function demo with an inlined runtime-only build. |
| `webview/vue-project/index.html` | Vite entry page for the Vue variant. |
| `webview/vue-project/src/App.vue` | Vue demo screen with a reactive tap counter. |
| `webview/vue-project/src/main.ts` | Mounts the Vue app and imports its styles. |
| `webview/vue-project/src/style.css` | Touch-friendly layout and control styles. |
| `webview/vue-project/tsconfig.json` | TypeScript compiler settings for the Vite project. |
| `webview/vue-project/vite.config.ts` | Vite/Vue build configuration for Android asset paths. |

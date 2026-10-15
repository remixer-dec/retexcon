# Texture Lab

Temporary isolated DDS reencoder test app (`com.remixer_dec.texture.lab`). It
is separate from the production `app` module and can be removed later.

## Build

From the repository root:

```bash
./build.sh --texture-lab --debug
RETEXCON_WITH_ARM_ASTC=1 ./build.sh --texture-lab --debug
```

The second build adds Arm astc-encoder 5.7.0 ASTC targets alongside the built-in
targets. On ARMv7 it uses Arm's portable `NONE` ISA variant because the NDK's
ARMv7 headers do not provide the encoder's ARMv8-only NEON intrinsics.

## App

- Pick a DDS to immediately attempt an original 2D render.
- Convert to built-in ASTC 4×4/6×6/8×8/10×10, optional `(Arm)` ASTC, ETC2
  RGB8A1, or ETC1 RGB8.
- For DXT1/DXT3/DXT5, try **Vulkan native BC → RGBA8 EGLImage
  (experimental)**. This option uploads the original BC base level to Vulkan,
  uses `vkCmdBlitImage` for hardware decompression, exports the RGBA8 result in
  an `AHardwareBuffer`, and imports it into the current GLES2 context. It
  requires Android 8.0+, Vulkan BC blit support,
  `VK_ANDROID_external_memory_android_hardware_buffer`, and the Android
  native-buffer EGL/GLES extensions. Unsupported devices return the missing
  capability instead of silently transcoding. The experiment currently binds
  mip 0 only.
- When source alpha exists, `RGBA4444 (ETC1 alpha fallback)` appears because
  ETC1 itself cannot store alpha; it packs every mip as 4-bit RGBA.
- Hold **Hold to show original** after conversion; release to return to output.
- Use black, white, or Valve-style checkerboard transparency backgrounds.
- Test shared-texture instances `1`, `1,000`, `10,000`, `100,000` and centered
  deterministic zoom `1×`, `2×`, `4×`, `10×`.
- Scene screenshots use a fixed `1024×1024` canvas, so zoom is not constrained
  by the source texture dimensions. Similarity still uses a source-sized raw
  capture and is not affected by the selected scene zoom or background.

The API is owned by a same-process foreground service and the Activity keeps its
GLES renderer registered while temporarily unfocused. A separate process cannot
safely share the renderer. Choose a device IPv4 interface in **API interface**
to bind directly on the LAN; the bearer token remains required.

## API/client

Launch the APK, then use `tools/texture-lab-client.sh` after ADB forwarding:

```bash
tools/texture-lab-client.sh status
tools/texture-lab-client.sh inspect texture.dds
tools/texture-lab-client.sh render texture.dds 0 astc-4x4 1 1
tools/texture-lab-client.sh render texture.dds 0 astc-4x4 1 4 zoomed
tools/texture-lab-client.sh job texture.dds 0 astc-4x4 1000 1
tools/texture-lab-client.sh poll 1
tools/texture-lab-client.sh retry 1
tools/texture-lab-client.sh screenshot 1 result.png
```

`POST /v1/jobs` queues a render, `GET /v1/jobs/:id` polls status and returns the
same similarity, screenshot, renderer, texture metadata, and memory statistics
as synchronous `/v1/render`, and `POST /v1/jobs/:id/retry` repeats the stored
case. Results report exact uploaded mip payload bytes, fixed scene/comparison
framebuffer sizes, upload/draw time, and median Android PSS/native/graphics
diagnostics. Similarity includes aggregate and per-channel RGBA mean/max errors.
PSS is not treated as GPU allocation because Android drivers do
not expose portable texture memory accounting through GLES2. `benchmark` covers
all available formats and the three large instance counts.

Use `accuracy=global` (the default) for the whole source image, or
`accuracy=zoomed` to score the centered crop at the requested `zoom` value.
The mode is accepted by `/v1/render`, `/v1/jobs`, `/v1/render-path`, and
`/v1/render-granted-path`; queued retries preserve the original mode.

For direct LAN mode, copy the token with **Copy API token**, then run:

```bash
TEXTURE_LAB_ENDPOINT=http://PHONE_LAN_IP:49322 \
TEXTURE_LAB_TOKEN=PASTE_TOKEN \
tools/texture-lab-client.sh status
```

ADB forwarding remains available for local-only mode. The manual equivalent is:

```bash
adb devices
adb forward tcp:49322 tcp:49322
tools/texture-lab-client.sh status
```

Launch Texture Lab on the device first. The client reads the debug app token
with `adb shell run-as`; set `TEXTURE_LAB_TOKEN` manually if that is unavailable.

## Granted folder access

Use **Grant API folder** once in the Activity and choose the texture directory.
The app persists only the Android Storage Access Framework read grant. The
client can then request a relative path without broad storage permission:

```bash
tools/texture-lab-client.sh render-folder-path materials/ui.dds 0 astc-4x4
```

This calls `POST /v1/render-granted-path`; `..`, absolute paths, and files
outside the granted tree are rejected. `/v1/render-path` remains available for
app-readable absolute paths on test devices.

## Hot-swapping reencoders

`plugin-so` uploads an ARM32 shared object to the running app; `plugin-reset`
returns to the built-in encoder. `plugin-object` accepts one or more PIC `.o`
files, links them in the dedicated remote `hot-swap` folder, then uploads the
result without rebuilding or reinstalling the APK:

```bash
tools/texture-lab-client.sh plugin-object reencoder.o
tools/texture-lab-client.sh status
tools/texture-lab-client.sh plugin-reset
```

Plugins implement `native/retexcon/include/retexcon/texture_lab_plugin.h` and
return the existing `TCV1` result blob. This authenticated endpoint executes
trusted native test code and must not ship in the production app.

The integrated library accepts DXT1/DXT3/DXT5, RGB24, RGBX32, and RGBA32 DDS.
Missing mip levels are generated through 1×1. The native library is moved into
`native/retexcon` and linked into `texture-core` before the APK is packaged.

## Native encoder optimization

Quality changes: opaque ASTC uses eight weight levels instead of four, endpoint
fitting starts from the strongest covariance channel and accounts for clamped
endpoints, and refinement keeps the lowest decoded squared-error candidate after
reassigning weights. Difficult 4×4 blocks also try two binary weight planes,
separating the RGB channel with the largest residual error or alpha from the
other channels. Candidates replace the shared-plane result only when decoded
RGBA squared error decreases. RGBA shared-plane blocks retain four weight levels;
partitions, higher-precision dual planes, and full ASTC mode coverage remain unfinished.

Speed changes: ARMv7/AArch64 NEON scores all 16 texels together, constant blocks
bypass fitting, and opaque BC1 blocks bypass ASTC fitting before fallback. Larger
footprints cache interpolation sums and visit only affected texels. Workers and
codec contexts are reused across mips, raw DDS rows are decoded directly, and the
JNI bridge preallocates disjoint mip buffers for up to four native workers (two
Arm workers under its context memory budget). Small mips run on the calling thread.

These source changes have not been rebuilt or benchmarked. API `elapsed_ms`
includes processing, rendering, capture, memory sampling, and similarity;
it is not an isolated encoder timing.

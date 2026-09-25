# ReTexCon

On-device DDS texture reencoder and test app. It decodes DirectDraw Surface
textures, re-encodes them to ASTC/ETC, previews the result through a
game-compatible GLES2 upload, and scores it against the source. The encoder is a
self-contained C++20 library. Arm astc-encoder 5.7.0 can be enabled at build
time as an additional target, mainly for comparison against the built-in
encoder; it is not a runtime dependency.

## Features

- DDS in: BC1/BC2/BC3 and uncompressed RGB/RGBA.
- Out: ASTC 4x4/6x6/8x8/10x10, ETC2 RGB8A1, ETC1 RGB8, and the ETC1 RGBA4444
  alpha fallback.
- Direct transcode of compressed blocks where the source palette maps onto an
  ASTC endpoint pair (opaque 4-colour BC1, opaque/constant-alpha BC2/BC3, exact
  binary two-tone); the full search runs only when the source does not
  represent the block.
- `Transcode` lossy fast mode with a selectable fallback policy for the
  multilevel-alpha cases.
- GPU preview with source-relative similarity metrics.

## Layout

```
native/retexcon/    C++20 DDS → ASTC/ETC encoder and tests
src/texture-core/   reencoder contract, DDS inspection, JNI bridge
src/texture-lab/    texture picker, GLES preview, and loopback API
```

## Encoder modes

- `convert` — full encoder, no transcode shortcut.
- `soft` — direct transcode where the source is exactly representable, full
  encoder otherwise, behind a strict acceptance gate.
- `transcode` — explicitly lossy fast mode: exact/transcoded where possible, a
  cheap pack elsewhere, and a configurable fallback policy.

The encoder reproduces the source block exactly where its palette allows, then
falls back to a bounded fit, then to the full search, in that order.

## Build

Host library and tests:

```bash
cmake -S native/retexcon -B build
cmake --build build -j
ctest --test-dir build
```

Android app:

```bash
./env.setup.sh                       # once, installs SDK/NDK
./build.sh --texture-lab --debug     # built-in encoder targets
RETEXCON_WITH_ARM_ASTC=1 ./build.sh --texture-lab --debug   # + Arm ASTC
```

## License

MIT. See [LICENSE](LICENSE).

## Credits

- Ideas and proof of concept for transcoding: **leakman**.

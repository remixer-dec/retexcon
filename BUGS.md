# Bug report: native ASTC colour fidelity vs astcenc 5.7.0

Scope: the gap between `native/retexcon` ASTC output and Arm astc-encoder 5.7.0 that
the artist sees as "palette"/chroma artefacts, measured on the 256x256 crop of
`/tmp/opencode/big_rgba.dds` (4x4 blocks, balanced quality). This is the actionable
bug list behind the Session 2/3 notes in `RESEARCH.md`.

Owner of the tooling: host oracle in `/tmp/opencode/hosttest`. All decode/vs-reference
numbers below come from astcenc's own decoder (`compare_tool`, `perblock`, `stagetrace`),
not from our decoder, so encoder and decoder are judged independently.

---

## Reference correction (read this first)

The stored `arm.astc` is **not** a valid oracle. It was produced by
`astccompress.cpp` at `ASTCENC_PRE_MEDIUM` (60) with `ASTCENC_FLG_USE_ALPHA_WEIGHT`,
which spends RGB bits on alpha:

| file | config | RGB MAE | PSNR |
| --- | --- | --- | --- |
| `arm.astc` | q60 + alpha-weight | 3.1363 | 31.66 dB |
| `arm_q100.astc` | q100, no alpha-weight | **1.2004** | **41.25 dB** |
| `arm_q98.astc` | q98, no alpha-weight | 1.4132 | 40.75 dB |
| `arm_q60.astc` | q60, no alpha-weight | 1.7152 | 39.25 dB |
| `ise.astc` (ours) | balanced | 2.9035 | 34.97 dB |

Any "we beat astcenc" conclusion drawn against `arm.astc` is wrong. Use
`arm_q100.astc` (or q60 without alpha-weight when alpha matters). Generator is the
host tool `astccompress2` (a copy of `astccompress.cpp` with the flag made an argv):

```bash
cd /tmp/opencode/hosttest
./astccompress2 100 /tmp/opencode/hosttest/arm_q100.astc 0   # quality, out, flags(0=RGB)
./perblock arm_q100.astc ref.ppm arm100.tsv
```

Against the correct reference the total RGB SSE is **ours 4,069,268 vs arm 958,536
(4.25x)**. That is the real colour gap.

---

## Bug 1 (primary): two-partition CEM12 is pinned to block mode `0x053`

**Symptom.** Low-amplitude colour (chroma) is posterised inside 2-partition blocks.
The palette collapses to the 8 endpoint levels of `QUANT_8`.

**Evidence.** Block `(12,27)`, ours `0x053 2P` vs astcenc `0x051 2P` (both decoded by
astcenc):

```
texel |       source        |        ours         |       astcenc
  0   | 154 204 100 255     | 146 219 109 255     | 156 222  99 255
  1   | 155 211 100 255     | 146 219 109 255     | 156 222  99 255
  2   | 156 218  99 255     | 146 219 109 255     | 156 222  99 255
  8   | 158 230  97 255     | 146 219 109 255     | 156 222  99 255
 11   | 161 251  95 128     | 146 250 109 130     | 156 239  99 132
```

Source R runs 154..164, G 204..251. Ours pins R at **146** and snaps G to 219/250.
`146` is `ENDPOINT_UNQUANT8[4]` and `219` is `[6]` from
`{0,36,73,109,146,182,219,255}`. Block `(13,53)` shows the identical failure
(R pinned at 36). Our block at `(12,27)`:

```
53082398f4b78f053602e7b00d1b3000   mode 0x053, field 48 (=12<<2), CEM12, QUANT_8 endpoints
```

**Root cause.** `try_two_partitions` (`astc_native.cpp:765`) hard-codes
`RGB_WEIGHTS` (`RGB_BLOCK_MODE = 0x053`). `quantize_pair` (`astc_native.cpp:638`)
then quantises RGBA endpoints to 8 levels. `0x053` spends 48 bits on 3-bit weights,
leaving only `QUANT_8` for the endpoints. astcenc spends fewer weight bits and more
endpoint bits, preserving chroma:

- `0x052` (2P, matched CEM12): QUANT_5 weights (38 bits) + **QUANT_12** endpoints.
  16 blocks in `arm_q100.astc`, 134 in the alpha-weighted build.
- `0x051` (2P): QUANT_3 weights + much higher endpoint quant (the `(12,27)` case).

The per-block stage join against `arm_q100.astc` puts **~541,398 excess RGB SSE** on
our 626 `0x053` 2P blocks. The partition split, weight assignment, and decode are all
correct; only endpoint precision is wrong.

**Fix (spec validated).** Emit `0x052` matched-CEM12 for non-opaque 2P blocks:

- header: mode `0x052`; `partition_count-1` at bits 11..12; seed at 13; field
  `12 << 2` at bits 23..28 (`baseclass = 0`, no highpart bits).
- endpoints: 16 values, channel-interleaved pairs per partition
  (`lo.r, hi.r, lo.g, hi.g, lo.b, hi.b, lo.a, hi.a`), each channel quantised to the
  nearest of `color_scrambled_pquant_to_uquant_q12 = {0,255,69,186,23,232,92,163,46,209,116,139}`,
  mapped through the pack table (nearest-level argmin), then **base-12 ISE**
  (`bits=2, trits=1`) written **forward** starting at block bit 29. 58 bits total.
- weights: 16 values, `QUANT_5`, levels `{0,16,32,48,64}`, no scramble, base-5 ISE
  (`bits=0, quints=1`) written at the block top (bit 127 downward). 38 bits total.
- `color_bits = 99 - 38 = 61`; `quant_mode_table[8][61] = QUANT_12`. Bits 87..89 stay
  zero.

Validation already done (host, Python model of the ISE + real astcenc):
decoding real `arm.astc` block `3340` (`5248860722453a0181480888560200f9`) reproduced
astcenc's `color_values` and weights exactly, and a hand-built matched `0x052` block
(`5248061822453a0181480888560200f9`) decoded back to the same values in astcenc.

**Status. FIXED** (build `af4a4926`, host-verified + on device). The encoder now
emits matched-CEM12 `0x052` (QUANT_5 weights + QUANT_12 endpoints) alongside
`0x053`, keeping whichever candidate has the smallest error. The ISE engine
(base-5/base-12, forward and bit-reversed placements) is bit-exact against
astcenc's `encode_ise`/`decode_ise` for all quant modes and truncated tail
groups; the decoder accepts both registered 2P modes. The QUANT_12 pack table is
astcenc's `color_uquant_to_scrambled_pquant_tables[QUANT_12]` verbatim, so
quantization ties match the reference.

Host (256x256 crop of `big_rgba.dds`, judged by astcenc's decoder):

| metric | before (chroma gate, `0x053` only) | after (`0x052`+`0x053`) |
| --- | --- | --- |
| MAE / PSNR | 2.9035 / 34.97 dB | **2.8478 / 35.52 dB** |
| max channel error | 34 | 38 |
| 2P blocks | 626 | 1144 |
| RGB SSE | 4,069,268 | 3,585,242 (gap to arm 4.25x -> 3.74x) |
| `blkprobe` mismatch(>2) | 0 | 0 (worst 1, the known ±1 lerp) |

Block `(12,27)` now decodes `0x052 MATCH12` with R at 163/164 instead of pinned
146 — the QUANT_8 posterisation is gone (`stagetrace 12 27`).

Device A/B (quality=balanced, `astc-4x4`, Adreno 640):

| texture | built-in | v3 (plugin3) | plugin7 | chroma | **0x052 (`af4a4926`)** |
| --- | --- | --- | --- | --- | --- |
| big_rgba 1x global MAE | 6.2722 | 4.5126 | 3.8809 | 4.0250 | **3.7040** |
| big_rgba r/g/b/a | 10.70/10.03/1.14/3.23 | 7.56/7.12/1.12/2.26 | 5.75/5.82/3.24/0.71 | 5.67/5.74/2.64/2.04 | 5.22/5.20/2.70/1.69 |
| bush_a 4x zoomed MAE | 2.5863 | 2.3762 | 1.5855 | 1.5855 | **0.6685** |
| sample 1x global MAE | - | - | - | - | 5.7757 |

Chroma-cap A/B after `0x052`: gate off is *worse* (MAE 3.0318, max 72), so
`CHROMA_BUDGET_GATE` stays true for now — but its job is now mostly guarding
the remaining `0x053` (CEM 8) splits, not RGBA chroma.

---

## Bug 2 (larger): single-partition mode ceiling (`0x042` / `0x053` only)

**Symptom.** Even 1-partition blocks lose colour. A smooth gradient block that astcenc
reproduces near-losslessly comes out quantised.

**Evidence.** Worst per-class contributions against `arm_q100.astc`:

| our mode | astcenc mode | count | ours SSE | ref SSE |
| --- | --- | --- | --- | --- |
| `0x042` 1P | `0x79d` 1P | 731 | 398,382 | 15,726 |
| `0x042` 1P | `0x72d` 1P | 467 | 229,951 | 12,926 |
| `0x441` 1P (dual) | `0x51` 2P | 232 | 495,799 | 232,076 |
| `0x053` 1P | `0x79d` 1P | 545 | 109,625 | 10,758 |

`0x79d` decodes (via `refdecode`) to: 1 partition, **dual-plane**, weight grid `3x2`
(6 nodes -> 12 weights), weight quant `QUANT_12` (44 bits), and colour quant
`QUANT_256` (8-bit endpoints) for CEM12. `0x72d` is the same family with `QUANT_10`
weights. These sparse-weight, high-endpoint-precision modes are where astcenc gets its
fidelity, and our encoder never generates them.

**Root cause.** Mode coverage. Our 1P path only uses:

- `0x042` (2-bit direct weights, 8-bit endpoints),
- `0x053` (3-bit direct weights),
- `0x441` (dual-plane but a full 4x4 grid of 2-bit weights, 8-bit endpoints).

`initialize_grid` / `assign_weights` support arbitrary `WeightEncoding`, but no
sparse-grid or QUANT_10/12 weight mode is wired in for 1P, and `try_dual_plane` uses a
fixed `DUAL_BLOCK_MODE` grid.

**Fix direction.** Extend the 1P mode search to cover dual-plane sparse grids with
QUANT_10/12 weights and high endpoint quant, mirroring astcenc's block-mode table
(`decode_block_mode_2d`, `astcenc_block_sizes.cpp:36`). This is a larger, separate
effort than Bug 1. Candidate first step: `0x79d`/`0x72d` families.

**Status.** Open, unprioritised. Bug 1 is the artist-visible palette defect; Bug 2 is
the bulk of the numeric colour gap.

---

## Exonerated (not the bug)

- **Decoder.** The blue-contraction `uncontract_if_needed` path and the 2P endpoint
  interleave decode identically to astcenc (`blkprobe` mismatch(>2) = 0 on `ise.astc`).
- **Partition selection.** `select_partition` is byte-identical to astcenc; `blkdiv`
  reports `partition_pattern=same` on diverging blocks.
- **Weight ISE.** QUANT_5 (base-5) and QUANT_12 (base-12) sequences reproduce astcenc
  bit-exactly in the host model.
- **`0x052` bitstream assumption.** Verified, not the "2-bit direct weights" of the
  failed Session 2 attempt.

---

## Reproduction

```bash
cd /tmp/opencode/hosttest
./dump_dds /tmp/opencode/big_rgba.dds 256      # ref.ppm, ise.astc; part2=626
./compare_tool ise.astc ref.ppm                # ours: MAE 2.9035
./astccompress2 100 arm_q100.astc 0            # true oracle
./compare_tool arm_q100.astc ref.ppm           # ref:  MAE 1.2004
./perblock arm_q100.astc ref.ppm arm100.tsv
./perblock ise.astc ref.ppm ise.tsv
./stagetrace 12 27                             # per-texel source / ours / astcenc
./blkdiv /tmp/opencode/hosttest/a52_q12_0.bin  # real astcenc 0x052 parse
```

## Next target

**Implement Bug 1 (matched-CEM12 `0x052`) first.** It is fully specified above and
directly removes the artist-visible chroma posterisation in 2P blocks. Re-evaluate the
chroma cap after it lands, then scope Bug 2 (1P sparse/dual-plane high-precision modes).

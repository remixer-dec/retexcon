#pragma once

#include "retexcon.hpp"

#include <algorithm>
#include <thread>

namespace rtc {

// Reencode requests cross the JNI and hot-swap plugin ABI as a single packed
// 32-bit value. Previously each (format, mode, thread) combination was a fixed
// index; packing lets the ASTC-only settings - mode and thread count - be
// chosen independently of the output format instead of exploding the target
// list.
//
// Layout (low to high):
//   bits 0..3  Format (0..5)
//   bits 4..5  ReencodeMode (0 Convert, 1 Soft, 2 Transcode)
//   bits 6..8  thread code (0 auto, 1->1, 2->2, 3->4, 4->8)
//   bit  9     AstcBackend (0 Native, 1 Arm)
//   bit  10    sparse dual-plane HP search
// All other bits must be zero; the decoder rejects anything else.
constexpr uint32_t kReencodeRequestMask = 0x7ffu;

constexpr unsigned encode_reencode_threads(unsigned threads) {
  switch (threads) {
  case 1:
    return 1;
  case 2:
    return 2;
  case 4:
    return 3;
  case 8:
    return 4;
  default:
    return 0; // 0/auto
  }
}

constexpr unsigned decode_reencode_threads(unsigned code) {
  return code == 0 ? 0u : (1u << (code - 1));
}

constexpr uint32_t encode_reencode_request(Format format, ReencodeMode mode, unsigned threads,
                                           AstcBackend backend, bool sparse = false) {
  return (uint32_t(format) & 0xfu) | ((uint32_t(mode) & 0x3u) << 4) |
         ((encode_reencode_threads(threads) & 0x7u) << 6) | ((uint32_t(backend) & 0x1u) << 9) |
         (sparse ? (1u << 10) : 0u);
}

// Runtime request descriptor. `valid` is false for an out-of-range format/mode,
// an unknown thread code, or set bits outside the defined layout.
struct ReencodeTargetSpec {
  Format format;
  AstcBackend backend;
  unsigned threads;
  ReencodeMode mode;
  bool valid;
  bool sparse_dual;
};

constexpr ReencodeTargetSpec reencode_spec_from_request(uint32_t request) {
  const unsigned format = request & 0xfu;
  const unsigned mode = (request >> 4) & 0x3u;
  const unsigned thread_code = (request >> 6) & 0x7u;
  const unsigned backend = (request >> 9) & 0x1u;
  const bool sparse = (request >> 10) & 0x1u;
  const bool valid = (request & ~kReencodeRequestMask) == 0 &&
                     format <= uint32_t(Format::ETC1_RGB8) &&
                     mode <= uint32_t(ReencodeMode::Transcode) && thread_code <= 4;
  return {Format(format),
          AstcBackend(backend),
          decode_reencode_threads(thread_code),
          ReencodeMode(mode),
          valid,
          sparse};
}

static_assert(encode_reencode_request(Format::ASTC6x6, ReencodeMode::Soft, 4,
                                      AstcBackend::Native) == (1u | (1u << 4) | (3u << 6)));
static_assert(reencode_spec_from_request(encode_reencode_request(Format::ASTC4x4,
                                                                 ReencodeMode::Transcode, 8,
                                                                 AstcBackend::Arm, true))
                  .threads == 8);

// Resolve a target's thread policy into rtc::Options::threads. Zero means let
// the pipeline pick (hardware concurrency, capped by its memory reservation
// budget); an explicit request is clamped to hardware concurrency. Keeping
// auto as 0 is important for the Arm backend, whose per-worker contexts make
// the memory cap more restrictive than the raw core count.
inline unsigned reencode_thread_count(unsigned requested) {
  if (!requested)
    return 0;
  const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
  return std::min(requested, hw);
}

} // namespace rtc

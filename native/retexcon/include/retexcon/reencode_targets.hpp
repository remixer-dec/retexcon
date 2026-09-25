#pragma once

#include "retexcon.hpp"

#include <algorithm>
#include <thread>

namespace rtc {

// Native target indices are part of the Texture Lab ABI: the Kotlin target
// list, the JNI bridge and the hot-swap reencoder plugin all resolve the same
// index. Indices 0..5 are the original Native formats, 6..9 the Arm ASTC
// formats, and 10+ carry an explicit thread policy so single- and
// multi-threaded encodes can be selected per render.
//
// threads: 0 = auto (hardware concurrency), otherwise an explicit upper bound.
struct ReencodeTargetSpec {
  Format format;
  AstcBackend backend;
  unsigned threads;
  bool valid;
};

constexpr unsigned kReencodeTargetCount = 14;

constexpr ReencodeTargetSpec reencode_target_spec(unsigned index) {
  switch (index) {
    case 0: return {Format::ASTC4x4, AstcBackend::Native, 4, true};
    case 1: return {Format::ASTC6x6, AstcBackend::Native, 4, true};
    case 2: return {Format::ASTC8x8, AstcBackend::Native, 4, true};
    case 3: return {Format::ASTC10x10, AstcBackend::Native, 4, true};
    case 4: return {Format::ETC2_RGB8A1, AstcBackend::Native, 4, true};
    case 5: return {Format::ETC1_RGB8, AstcBackend::Native, 4, true};
    case 6: return {Format::ASTC4x4, AstcBackend::Arm, 2, true};
    case 7: return {Format::ASTC6x6, AstcBackend::Arm, 2, true};
    case 8: return {Format::ASTC8x8, AstcBackend::Arm, 2, true};
    case 9: return {Format::ASTC10x10, AstcBackend::Arm, 2, true};
    case 10: return {Format::ASTC4x4, AstcBackend::Native, 1, true};
    case 11: return {Format::ASTC4x4, AstcBackend::Native, 0, true};
    case 12: return {Format::ASTC4x4, AstcBackend::Arm, 1, true};
    case 13: return {Format::ASTC4x4, AstcBackend::Arm, 0, true};
    default: return {Format::ASTC4x4, AstcBackend::Native, 0, false};
  }
}

// Resolve a target's thread policy into rtc::Options::threads. Zero means let
// the pipeline pick (hardware concurrency, capped by its memory reservation
// budget); an explicit request is clamped to hardware concurrency. Keeping
// auto as 0 is important for the Arm backend, whose per-worker contexts make
// the memory cap more restrictive than the raw core count.
inline unsigned reencode_thread_count(unsigned requested) {
  if (!requested) return 0;
  const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
  return std::min(requested, hw);
}

}  // namespace rtc

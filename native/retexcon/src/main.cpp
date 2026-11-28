#include "pipeline.hpp"
#include <charconv>
#include <iostream>
#include <string_view>

namespace {
void help() {
  std::cout << R"(retexcon v0.2 — DDS to ASTC 4/6/8/10 + ETC2 RGB8A1 + ETC1
Usage: retexcon input.dds [--out-dir DIR] [--mips all|top] [--quality fast|balanced|best]
  [--threads N|auto] [--memory-mib N] [--cpu auto|scalar|ssse3|neon] [--force]
  [--targets astc|astc4x4,astc6x6,astc8x8,astc10x10,etc2a1,etc1,etc2rgba|all]
  [--mode soft|convert|transcode]
  [--soft-policy direct|strict] [--sparse 0|1]
  [--diagnostics FILE]
  [--input-codec astc-4x4|astc-6x6|astc-8x8|astc-10x10]
  [--flip-source-block-rows]
Defaults to all DDS mip levels and native fitted ASTC; Arm is optional for expanded mode support.
)";
}

unsigned parse_positive(std::string_view sv, const char *name) {
  unsigned v = 0;
  auto [p, err] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
  if (err != std::errc{} || p != sv.data() + sv.size() || v == 0)
    throw rtc::Error(std::string(name) + " requires a positive integer");
  return v;
}
}

int main(int argc, char **argv) {
  try {
    if (argc <= 1) {
      help();
      return 2;
    }
    rtc::Options o;
    bool found = false;
    for (int i = 1; i < argc; i++) {
      std::string arg = argv[i];
      if (arg == "-h" || arg == "--help") {
        help();
        return 0;
      }
      if (arg == "--force") {
        o.force = true;
        continue;
      }
      if (arg == "--flip-source-block-rows") {
        o.flip_source_block_rows = true;
        continue;
      }
      if (arg.rfind("--", 0) != 0) {
        if (found)
          throw rtc::Error("only one input DDS supported");
        o.input = arg;
        found = true;
        continue;
      }
      if (i + 1 == argc)
        throw rtc::Error(arg + " needs an argument");
      std::string val = argv[++i];
      if (arg == "--out-dir")
        o.output_dir = val;
      else if (arg == "--quality") {
        if (val == "fast")
          o.quality = rtc::Quality::Fast;
        else if (val == "balanced")
          o.quality = rtc::Quality::Balanced;
        else if (val == "best")
          o.quality = rtc::Quality::Best;
        else
          throw rtc::Error("--quality expected fast, balanced, best");
      } else if (arg == "--mips") {
        if (val == "all")
          o.all_mips = true;
        else if (val == "top")
          o.all_mips = false;
        else
          throw rtc::Error("--mips expected all or top");
      } else if (arg == "--targets") {
        unsigned mask = 0;
        size_t start = 0;
        while (start <= val.size()) {
          const size_t comma = val.find(',', start);
          const std::string token =
              val.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
          if (token == "astc")
            mask |= 0x0fu;
          else if (token == "etc")
            mask |= 0x30u;
          else if (token == "all")
            mask |= 0x7fu;
          else if (token == "astc4x4")
            mask |= 1u << 0;
          else if (token == "astc6x6")
            mask |= 1u << 1;
          else if (token == "astc8x8")
            mask |= 1u << 2;
          else if (token == "astc10x10")
            mask |= 1u << 3;
          else if (token == "etc2a1")
            mask |= 1u << 4;
          else if (token == "etc2rgba")
            mask |= rtc::format_bit(rtc::Format::ETC2_RGBA8);
          else if (token == "etc1")
            mask |= 1u << 5;
          else
            throw rtc::Error("--targets unknown format: " + token);
          if (comma == std::string::npos)
            break;
          start = comma + 1;
        }
        if (!mask)
          throw rtc::Error("--targets selected no formats");
        o.target_mask = mask;
      } else if (arg == "--threads")
        o.threads = val == "auto" ? 0 : parse_positive(val, "--threads");
      else if (arg == "--memory-mib")
        o.memory_mib = parse_positive(val, "--memory-mib");
      else if (arg == "--mode") {
        if (val == "soft")
          o.mode = rtc::ReencodeMode::Soft;
        else if (val == "convert")
          o.mode = rtc::ReencodeMode::Convert;
        else if (val == "transcode")
          o.mode = rtc::ReencodeMode::Transcode;
        else
          throw rtc::Error("--mode expected soft, convert or transcode");
      } else if (arg == "--soft-policy") {
        if (val == "direct")
          o.soft_policy = rtc::SoftPolicy::Direct;
        else if (val == "strict")
          o.soft_policy = rtc::SoftPolicy::Strict;
        else
          throw rtc::Error("--soft-policy expected direct or strict");
      } else if (arg == "--sparse") {
        if (val == "1" || val == "on")
          o.sparse_dual = true;
        else if (val == "0" || val == "off")
          o.sparse_dual = false;
        else
          throw rtc::Error("--sparse expected 0 or 1");
      } else if (arg == "--diagnostics")
        o.diagnostics_csv = val;
      else if (arg == "--cpu")
        o.cpu = val;
      else if (arg == "--input-codec") {
        if (val == "astc-4x4")
          o.source_astc = 4;
        else if (val == "astc-6x6")
          o.source_astc = 6;
        else if (val == "astc-8x8")
          o.source_astc = 8;
        else if (val == "astc-10x10")
          o.source_astc = 10;
        else
          throw rtc::Error("--input-codec expected astc-4x4/6x6/8x8/10x10");
      } else
        throw rtc::Error("unknown option: " + arg);
    }
    if (!found)
      throw rtc::Error("missing DDS filename");
    return rtc::convert(o);
  } catch (const std::exception &e) {
    std::cerr << "retexcon: " << e.what() << "\n";
    return 1;
  }
}

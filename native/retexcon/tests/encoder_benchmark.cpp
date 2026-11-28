#include "astc_native.hpp"
#include "etc.hpp"
#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>

using namespace rtc;

namespace {
using Block = std::array<Pixel, 100>;

uint32_t random_byte(uint32_t &state) {
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state & 255u;
}

std::vector<Block> corpus(unsigned count, int footprint, uint32_t seed, bool stress) {
  std::vector<Block> blocks(count);
  uint32_t state = seed;
  for (unsigned block = 0; block < count; block++) {
    const Pixel first{Byte(random_byte(state)), Byte(random_byte(state)), Byte(random_byte(state)),
                      255};
    const Pixel last{Byte(random_byte(state)), Byte(random_byte(state)), Byte(random_byte(state)),
                     255};
    for (int y = 0; y < footprint; y++)
      for (int x = 0; x < footprint; x++) {
        Pixel p{};
        switch (block % 5) {
        case 0:
          p = first;
          break;
        case 1:
          p = {Byte(x * 255 / (footprint - 1)), Byte(y * 255 / (footprint - 1)),
               Byte((x + y) * 127 / (footprint - 1)), 255};
          break;
        case 2:
          p = (x < footprint / 2) ? first : last;
          break;
        case 3: {
          const Byte v = Byte(random_byte(state));
          p = {v, v, v, 255};
          break;
        }
        default:
          p = {Byte(random_byte(state)), Byte(random_byte(state)), Byte(random_byte(state)), 255};
          break;
        }
        switch ((block / 5) % 6) {
        case 1:
          p.a = 0;
          break;
        case 2:
          p.a = Byte((x + y) % 2 ? 255 : 0);
          break;
        case 3:
          p.a = Byte((x * 17 + y * 31 + block) % 256);
          break;
        case 4:
          p.a = Byte((x + y) % 2 ? 128 : 127);
          break;
        case 5:
          p.a = Byte(block % 256);
          break;
        }
        if (stress) {
          auto *channels = reinterpret_cast<Byte *>(&p);
          constexpr Byte edges[6] = {0, 1, 127, 128, 254, 255};
          for (int channel = 0; channel < 4; channel++) {
            const unsigned value = random_byte(state);
            switch (block % 4) {
            case 0:
              channels[channel] = Byte(value);
              break;
            case 1:
              channels[channel] = edges[value % 6];
              break;
            case 2:
              channels[channel] = Byte(value & 1 ? 255 : 0);
              break;
            default:
              channels[channel] =
                  clamp8(int(reinterpret_cast<const Byte *>(&first)[channel]) + int(value % 3) - 1);
              break;
            }
          }
        }
        blocks[block][y * footprint + x] = p;
      }
  }
  return blocks;
}
}

int main(int argc, char **argv) {
  try {
    unsigned blocks = 192, repeats = 3;
    uint32_t seed = 1234567;
    bool stress = false;
    std::string write_path, compare_path;
    for (int i = 1; i < argc; i++) {
      const std::string arg = argv[i];
      if (i + 1 == argc)
        throw Error("missing benchmark option value");
      const std::string value = argv[++i];
      if (arg == "--blocks")
        blocks = unsigned(std::stoul(value));
      else if (arg == "--repeats")
        repeats = unsigned(std::stoul(value));
      else if (arg == "--write-reference")
        write_path = value;
      else if (arg == "--compare-reference")
        compare_path = value;
      else if (arg == "--seed")
        seed = uint32_t(std::stoul(value));
      else if (arg == "--corpus") {
        if (value != "standard" && value != "stress")
          throw Error("corpus must be standard or stress");
        stress = value == "stress";
      } else
        throw Error("unknown benchmark option: " + arg);
    }
    if (!blocks || !repeats || blocks > 100000 || repeats > 100)
      throw Error("invalid benchmark count");
    std::vector<Byte> reference, encoded;
    if (!compare_path.empty()) {
      std::ifstream input(compare_path, std::ios::binary);
      if (!input)
        throw Error("cannot read reference");
      reference.assign(std::istreambuf_iterator<char>(input), {});
    }
    std::cout << "microseconds/block (median of " << repeats << " runs, " << blocks
              << " blocks per format/quality)\n";
    uint64_t observed = 0;
    for (int format = 0; format < 7; format++) {
      const int footprint = format < 4 ? 4 + 2 * format : 4;
      const auto pixels = corpus(blocks, footprint, seed, stress);
      const size_t bytes = (format == 4 || format == 5) ? 8 : 16;
      const std::string label = format < 4    ? "ASTC" + std::to_string(footprint)
                                : format == 4 ? "ETC1"
                                : format == 5 ? "ETC2A1"
                                              : "ETC2RGBA";
      for (Quality quality : {Quality::Fast, Quality::Balanced, Quality::Best}) {
        const char *name = quality == Quality::Fast       ? "fast"
                           : quality == Quality::Balanced ? "balanced"
                                                          : "best";
        std::vector<Byte> output(size_t(blocks) * bytes);
        auto run = [&] {
          for (unsigned i = 0; i < blocks; i++) {
            Byte *dest = output.data() + i * bytes;
            if (format < 4)
              native_astc_encode_block(pixels[i].data(), footprint, quality, dest);
            else if (format == 4)
              encode_etc1(pixels[i].data(), quality, dest);
            else if (format == 5)
              encode_etc2a1(pixels[i].data(), quality, dest);
            else
              encode_etc2rgba(pixels[i].data(), quality, dest);
          }
          observed += output.back();
        };
        run(); // Warm immutable tables before measuring steady-state work.
        if (!compare_path.empty() &&
            (encoded.size() + output.size() > reference.size() ||
             !std::equal(output.begin(), output.end(), reference.begin() + encoded.size())))
          throw Error(label + " " + name +
                      " differs from reference (use matching --blocks and compiler flags)");
        encoded.insert(encoded.end(), output.begin(), output.end());
        std::vector<double> timings;
        for (unsigned repeat = 0; repeat < repeats; repeat++) {
          const auto start = std::chrono::steady_clock::now();
          run();
          timings.push_back(
              std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start)
                  .count() /
              blocks);
        }
        std::sort(timings.begin(), timings.end());
        std::cout << label << " " << name << " " << timings[timings.size() / 2] << "\n";
      }
    }
    if (!compare_path.empty()) {
      if (reference != encoded)
        throw Error(
            "encoded bytes differ from reference (use matching --blocks and compiler flags)");
      std::cout << "reference comparison passed: " << blocks * 21 << " blocks\n";
    }
    if (!write_path.empty()) {
      std::ofstream output(write_path, std::ios::binary);
      output.write(reinterpret_cast<const char *>(encoded.data()), std::streamsize(encoded.size()));
      if (!output)
        throw Error("cannot write reference");
    }
    return observed == UINT64_MAX ? 1 : 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << "\n";
    return 1;
  }
}

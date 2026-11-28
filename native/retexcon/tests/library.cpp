#include <retexcon/retexcon.hpp>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>
#include <unistd.h>
#define CHECK(x)                                                                   \
  do {                                                                             \
    if (!(x)) {                                                                    \
      std::cerr << "library check failed line " << __LINE__ << ": " << #x << "\n"; \
      return 1;                                                                    \
    }                                                                              \
  } while (0)

static void put32(uint8_t *p, uint32_t x) {
  for (int i = 0; i < 4; i++)
    p[i] = uint8_t(x >> (i * 8));
}

int main() {
  namespace fs = std::filesystem;
  fs::path dir = fs::temp_directory_path() / ("tc_lib_" + std::to_string(::getpid()));
  fs::create_directories(dir);
  try {
    // Two DDS mips, uncompressed RGBA32 with B,G,R,A masks and no row padding.
    std::vector<uint8_t> dds(128 + 5 * 5 * 4 + 2 * 2 * 4, 0);
    std::memcpy(dds.data(), "DDS ", 4);
    put32(dds.data() + 4, 124);
    put32(dds.data() + 8, 0x1007 | 0x20000 | 0x8);
    put32(dds.data() + 12, 5);
    put32(dds.data() + 16, 5);
    put32(dds.data() + 20, 20);
    put32(dds.data() + 28, 2);
    put32(dds.data() + 76, 32);
    put32(dds.data() + 80, 0x41);
    put32(dds.data() + 88, 32);
    put32(dds.data() + 92, 0xff0000);
    put32(dds.data() + 96, 0xff00);
    put32(dds.data() + 100, 0xff);
    put32(dds.data() + 104, 0xff000000);
    put32(dds.data() + 108, 0x1000 | 0x400000);
    for (int mip = 0, off = 128; mip < 2; mip++) {
      int size = mip == 0 ? 5 : 2;
      for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
          int k = off + (y * size + x) * 4;
          dds[k] = uint8_t(x * 31);
          dds[k + 1] = uint8_t(y * 23);
          dds[k + 2] = uint8_t(x * 11 + y * 13);
          dds[k + 3] = uint8_t((x + y) % 2 ? 255 : 0);
        }
      off += size * size * 4;
    }
    fs::path path = dir / "input.dds";
    {
      std::ofstream f(path, std::ios::binary);
      f.write(reinterpret_cast<const char *>(dds.data()), dds.size());
    }
    const auto parent_thread = std::this_thread::get_id();
    rtc::Options o;
    o.input = path;
    o.output_dir = dir / "no-files";
    o.write_files = false;
    o.target_mask = rtc::format_bit(rtc::Format::ETC2_RGB8A1);
    o.threads = 1;
    std::vector<rtc::EncodedTile> tiles;
    std::vector<std::vector<uint8_t>> data;
    std::mutex tile_mutex;
    o.on_tile = [&](const rtc::EncodedTile &t) {
      if (o.threads == 1 && std::this_thread::get_id() != parent_thread)
        throw rtc::Error("single-thread callback ran off caller's thread");
      std::lock_guard<std::mutex> lock(tile_mutex);
      tiles.push_back(t);
      data.emplace_back(t.data, t.data + t.byte_count);
    };
    CHECK(rtc::convert(o) == 0);
    CHECK(!fs::exists(o.output_dir));
    CHECK(tiles.size() == 4); // 5x5 => two rows, 2x2 => one, generated 1x1 => one
    CHECK(tiles[0].format == rtc::Format::ETC2_RGB8A1);
    CHECK(tiles[0].mip == 0 && tiles[0].mip_count == 3);
    CHECK(tiles[0].x == 0 && tiles[0].y == 0 && tiles[0].width == 5 && tiles[0].height == 4);
    CHECK(tiles[0].byte_count == 16);
    CHECK(tiles[1].y == 4 && tiles[1].height == 1 && tiles[1].byte_count == 16);
    CHECK(tiles[2].mip == 1 && tiles[2].width == 2 && tiles[2].height == 2);
    CHECK(tiles[2].byte_count == 8);
    CHECK(tiles[3].mip == 2 && tiles[3].mip_count == 3);
    CHECK(tiles[3].width == 1 && tiles[3].height == 1 && tiles[3].byte_count == 8);
    // No clipping of binary alpha on a visible texel: selector 2 means transparent.
    for (int y = 0; y < 5; y++)
      for (int x = 0; x < 5; x++) {
        const auto &tile_data = data[y / 4];
        const uint8_t *block = tile_data.data() + (x / 4) * 8;
        unsigned bits = uint32_t(block[4]) << 24 | uint32_t(block[5]) << 16 |
                        uint32_t(block[6]) << 8 | block[7];
        unsigned bit = (x % 4) * 4 + y % 4;
        unsigned sel = ((bits >> bit) & 1) | (((bits >> (bit + 16)) & 1) << 1);
        unsigned alpha = ((block[3] & 2) != 0 || sel != 2) ? 255 : 0;
        CHECK(alpha == (((x + y) % 2) ? 255u : 0u));
      }
    // Full-alpha ETC2 streams 16-byte blocks through every supplied/generated
    // mip, and writes a unified KTX with the matching format and image sizes.
    o.target_mask = rtc::format_bit(rtc::Format::ETC2_RGBA8);
    tiles.clear();
    data.clear();
    CHECK(rtc::convert(o) == 0);
    CHECK(tiles.size() == 4 && tiles[0].format == rtc::Format::ETC2_RGBA8);
    CHECK(tiles[0].byte_count == 32 && tiles[1].byte_count == 32);
    CHECK(tiles[2].byte_count == 16 && tiles[3].byte_count == 16);
    const auto single_thread = data;
    o.threads = 2;
    tiles.clear();
    data.clear();
    CHECK(rtc::convert(o) == 0);
    // Callback ordering can differ between workers; compare the matching mip/row.
    for (size_t i = 0; i < tiles.size(); i++) {
      const size_t row = tiles[i].mip == 0 ? tiles[i].y / 4 : tiles[i].mip + 1;
      CHECK(data[i] == single_thread[row]);
    }
    // Multi-target conversion reuses the ETC1 bytes for ETC2's RGB half.
    // Compare both outputs with the earlier independent full-alpha conversion.
    o.threads = 1;
    o.target_mask =
        rtc::format_bit(rtc::Format::ETC1_RGB8) | rtc::format_bit(rtc::Format::ETC2_RGBA8);
    tiles.clear();
    data.clear();
    CHECK(rtc::convert(o) == 0);
    CHECK(tiles.size() == 8);
    for (size_t i = 0; i < tiles.size(); i++) {
      const size_t row = tiles[i].mip == 0 ? tiles[i].y / 4 : tiles[i].mip + 1;
      if (tiles[i].format == rtc::Format::ETC2_RGBA8)
        CHECK(data[i] == single_thread[row]);
      else {
        CHECK(tiles[i].format == rtc::Format::ETC1_RGB8);
        for (size_t block = 0; block < data[i].size() / 8; block++)
          CHECK(std::memcmp(data[i].data() + block * 8, single_thread[row].data() + block * 16 + 8,
                            8) == 0);
      }
    }
    o.target_mask = rtc::format_bit(rtc::Format::ETC2_RGBA8);
    o.write_files = true;
    tiles.clear();
    data.clear();
    CHECK(rtc::convert(o) == 0);
    std::ifstream ktx(o.output_dir / "input.etc2rgba.ktx", std::ios::binary);
    std::vector<uint8_t> container((std::istreambuf_iterator<char>(ktx)), {});
    auto word = [&](size_t offset) {
      return uint32_t(container[offset]) | uint32_t(container[offset + 1]) << 8 |
             uint32_t(container[offset + 2]) << 16 | uint32_t(container[offset + 3]) << 24;
    };
    CHECK(container.size() == 200 && word(28) == 0x9278 && word(56) == 3);
    CHECK(word(92) == 64 && word(160) == 16 && word(180) == 16);
    o.write_files = false;
    o.target_mask = rtc::format_bit(rtc::Format::ASTC6x6);
    tiles.clear();
    data.clear();
    CHECK(rtc::convert(o) == 0);
    CHECK(tiles.size() == 3);
    CHECK(tiles[0].byte_count == 16);
    CHECK(tiles[1].byte_count == 16);
    CHECK(tiles[0].block_width == 6 && tiles[1].mip == 1 && tiles[2].mip == 2);
    fs::remove_all(dir);
    std::cout << "streaming library callback tests passed\n";
    return 0;
  } catch (const std::exception &e) {
    fs::remove_all(dir);
    std::cerr << e.what() << "\n";
    return 2;
  }
}

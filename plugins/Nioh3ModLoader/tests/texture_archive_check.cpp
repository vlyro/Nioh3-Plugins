#include "texture_archive.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <iostream>

namespace fs = std::filesystem;

// Offline replay of F12 DX10 single-surface exports. Never overwrite an input.
int main(int argc, char** argv) {
  if (argc < 3 || argc > 4) {
    std::cerr << "ArchiveCheck <package> <exports> [new-output-directory]\n";
    return 2;
  }
  if (argc == 4 && !fs::create_directory(argv[3])) return 2;
  auto start = std::chrono::steady_clock::now();
  TextureArchive index(argv[1]);
  std::cout << "entries=" << index.Size() << " seconds="
            << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << '\n';
  if (!index.Size()) return 1;
  int tested = 0, matched = 0, repaired = 0, ambiguous = 0;
  for (const auto& file : fs::recursive_directory_iterator(argv[2])) {
    if (file.path().extension() != ".dds" || file.file_size() > 128 * 1024 * 1024) continue;
    std::ifstream input(file.path(), std::ios::binary);
    std::array<uint32_t, 37> h{};
    if (!input.read(reinterpret_cast<char*>(h.data()), sizeof(h)) || h[0] != 0x20534444 ||
        h[21] != 0x30315844 || h[33] != 3 || h[34] || !h[35] || h[35] > 3 || h[7] < 2 || h[7] > 15 ||
        !h[3] || !h[4] || h[3] > 16384 || h[4] > 16384) continue;
    DdsImage image{h[4], h[3], h[7], h[35], h[32]};
    const auto block = h[32] == 71 || h[32] == 80 ? 8 : 16;
    const size_t pitch = image.width / 4 * block;
    if (pitch % 1024 || image.height % 256 || !pitch) continue;
    image.pixels.resize(file.file_size() - sizeof(h));
    if (image.pixels.size() < pitch * (image.height / 4) ||
        !input.read(reinterpret_cast<char*>(image.pixels.data()), image.pixels.size())) continue;
    for (size_t y = 0; y < image.height / 4; y += 64) {
      for (size_t x = 0; x < pitch; x += 1024) {
        bool empty = true;
        for (size_t r = 0; r < 64 && empty; ++r) {
          auto row = image.pixels.begin() + (y + r) * pitch + x;
          empty = std::all_of(row, row + 1024, [](uint8_t b) { return !b; });
        }
        image.zeroMip0Tiles += empty;
      }
    }
    ++tested;
    const auto zeros = image.zeroMip0Tiles;
    const auto original = image.pixels;
    const auto result = index.Match(image);
    ambiguous += result.ambiguous;
    const auto name = fs::relative(file.path(), argv[2]);
    std::cout << std::hex << result.asset << std::dec << " missing=" << result.missingTiles << " firstMipZeros=" << zeros
              << " " << name.string() << '\n';
    if (!result.asset) {
      if (original != image.pixels) return 3;
      continue;
    }
    ++matched;
    if (result.missingTiles) ++repaired;
    if (argc == 4) {
      std::string error;
      if (!result.SaveOriginal(argv[3], error) || !WriteDdsFile(fs::path(argv[3]) / name, result.decoded, error)) {
        std::cerr << error << '\n';
        return 4;
      }
    }
    // Reject conflicts within a partially populated tile and outside the lookup tail.
    auto bad = image;
    bad.zeroMip0Tiles = 1;
    bad.pixels[0] ^= 1;
    bad.pixels[1] = 1;
    if (index.Match(bad).asset) return 5;
    bad = image;
    bad.zeroMip0Tiles = 1;
    bad.pixels[pitch * (image.height / 4)] ^= 1;
    if (index.Match(bad).asset) return 6;
    if (image.arraySize > 1) {
      bad = image;
      bad.zeroMip0Tiles = 1;
      bad.pixels.back() ^= 1;
      if (index.Match(bad).asset) return 7;
    }
  }
  std::cout << "tested=" << tested << " matched=" << matched << " repaired=" << repaired
            << " ambiguous=" << ambiguous << '\n';
  return matched ? 0 : 1;
}

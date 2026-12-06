#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <vector>

#include "tile_layout.h"

namespace {

void CheckTileLayout(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAILED: " << message << '\n';
    std::exit(1);
  }
}

// A linear image where every block row/column has a unique byte pattern, so a packing mistake
// shows up as a wrong byte rather than as an equal-looking blob.
std::vector<uint8_t> MakeImage(uint32_t columns, uint32_t rows, uint32_t blockBytes,
                               uint32_t rowPitch) {
  std::vector<uint8_t> image(static_cast<size_t>(rowPitch) * rows, 0);
  for (uint32_t row = 0; row < rows; ++row) {
    for (uint32_t column = 0; column < columns; ++column) {
      for (uint32_t byte = 0; byte < blockBytes; ++byte) {
        const uint32_t value = (row * 131u + column * 17u + byte * 7u) & 0xFFu;
        image[static_cast<size_t>(row) * rowPitch + column * blockBytes + byte] =
            static_cast<uint8_t>(value);
      }
    }
  }
  return image;
}

}  // namespace

void RunTileLayoutTests() {
  using namespace tile_layout;

  // Block-compressed geometry: BC1/BC4 are 8 bytes per block, so a tile is 128 blocks wide.
  CheckTileLayout(TileBlockColumns(8) == 128, "BC1 tiles are 128 blocks wide");
  CheckTileLayout(TileBlockColumns(16) == 64, "BC7 tiles are 64 blocks wide");
  CheckTileLayout(TileBlockColumns(0) == 0, "an unknown block size has no tile width");
  CheckTileLayout(TileBytesFor(8) == kTileBytes, "a BC1 tile is exactly 64KB");
  CheckTileLayout(TileBytesFor(16) == kTileBytes, "a BC7 tile is exactly 64KB");

  uint32_t tilesX = 0;
  uint32_t tilesY = 0;
  // 2048x2048 BC1: 512x512 blocks, four tiles across, eight down.
  CheckTileLayout(IsTileAligned(512, 512, 8, tilesX, tilesY), "512x512 BC1 blocks are tile aligned");
  CheckTileLayout(tilesX == 4 && tilesY == 8, "512x512 BC1 blocks are 4x8 tiles");
  // 512x512 BC7: 128x128 blocks, two tiles across, two down.
  CheckTileLayout(IsTileAligned(128, 128, 16, tilesX, tilesY), "128x128 BC7 blocks are tile aligned");
  CheckTileLayout(tilesX == 2 && tilesY == 2, "128x128 BC7 blocks are 2x2 tiles");
  // A row count that is not a whole number of 64-block tiles cannot be described by CopyTiles.
  CheckTileLayout(!IsTileAligned(128, 100, 16, tilesX, tilesY), "100 block rows are not aligned");
  CheckTileLayout(!IsTileAligned(100, 128, 16, tilesX, tilesY), "100 block columns are not aligned");
  CheckTileLayout(!IsTileAligned(0, 128, 16, tilesX, tilesY), "an empty image is not aligned");

  // One tile wide: the packed buffer must equal the linear image with a matching row pitch.
  {
    constexpr uint32_t kBlockBytes = 8;
    constexpr uint32_t kColumns = 128;
    constexpr uint32_t kRows = 64;
    const uint32_t rowPitch = kColumns * kBlockBytes;
    const std::vector<uint8_t> image = MakeImage(kColumns, kRows, kBlockBytes, rowPitch);
    std::vector<uint8_t> packed;
    CheckTileLayout(PackTilesForCopy(image.data(), rowPitch, kRows, kBlockBytes, kColumns, packed),
                    "a one-tile-wide image packs");
    CheckTileLayout(packed.size() == kTileBytes, "a one-tile-wide image packs to one tile");
    CheckTileLayout(packed == image, "a one-tile-wide image packs to itself");
  }

  // Four tiles wide: row 0 of tile 1 must follow the last row of tile 0, column 128 onwards.
  {
    constexpr uint32_t kBlockBytes = 8;
    constexpr uint32_t kColumns = 512;
    constexpr uint32_t kRows = 128;
    const uint32_t rowPitch = kColumns * kBlockBytes;
    const std::vector<uint8_t> image = MakeImage(kColumns, kRows, kBlockBytes, rowPitch);
    std::vector<uint8_t> packed;
    CheckTileLayout(PackTilesForCopy(image.data(), rowPitch, kRows, kBlockBytes, kColumns, packed),
                    "a 4x2 tile image packs");
    CheckTileLayout(packed.size() == 8 * kTileBytes, "a 4x2 tile image packs to eight tiles");
    // Tile 1 (x=1, y=0) starts one tile in and holds blocks [128, 256) of rows [0, 64).
    const size_t tileOffset = kTileBytes;
    const size_t expected = static_cast<size_t>(0) * rowPitch + 128 * kBlockBytes;
    CheckTileLayout(std::equal(packed.begin() + static_cast<long>(tileOffset),
                               packed.begin() + static_cast<long>(tileOffset + 8 * kBlockBytes),
                               image.begin() + static_cast<long>(expected)),
                    "the first blocks of tile 1 come from column 128");
    // Tile 4 (x=0, y=1) starts at row 64.
    const size_t secondTileRow = 4 * kTileBytes;
    const size_t expectedRow = static_cast<size_t>(64) * rowPitch;
    CheckTileLayout(std::equal(packed.begin() + static_cast<long>(secondTileRow),
                               packed.begin() + static_cast<long>(secondTileRow + 8 * kBlockBytes),
                               image.begin() + static_cast<long>(expectedRow)),
                    "the first blocks of tile 4 come from row 64");
  }

  // Round trip: unpack(pack(image)) must reproduce the image, for both block sizes.
  for (uint32_t blockBytes : {8u, 16u}) {
    const uint32_t columns = TileBlockColumns(blockBytes) * 3;
    const uint32_t rows = kTileRows * 2;
    const uint32_t rowPitch = columns * blockBytes;
    const std::vector<uint8_t> image = MakeImage(columns, rows, blockBytes, rowPitch);
    std::vector<uint8_t> packed;
    CheckTileLayout(PackTilesForCopy(image.data(), rowPitch, rows, blockBytes, columns, packed),
                    "a 3x2 tile image packs");
    std::vector<uint8_t> restored;
    CheckTileLayout(UnpackTiles(packed.data(), packed.size(), rowPitch, rows, blockBytes, columns,
                                restored),
                    "a packed 3x2 tile image unpacks");
    CheckTileLayout(restored == image, "packing then unpacking reproduces the image");
  }

  // A row pitch wider than the image (padded rows) must not leak padding into the tiles: the
  // result has to equal packing the same image without padding.
  {
    constexpr uint32_t kBlockBytes = 16;
    constexpr uint32_t kColumns = 64;
    constexpr uint32_t kRows = 64;
    const uint32_t rowPitch = kColumns * kBlockBytes + 256;
    std::vector<uint8_t> image = MakeImage(kColumns, kRows, kBlockBytes, rowPitch);
    for (uint32_t row = 0; row < kRows; ++row) {
      std::memset(image.data() + static_cast<size_t>(row) * rowPitch + kColumns * kBlockBytes,
                  0xEE, rowPitch - kColumns * kBlockBytes);
    }
    const std::vector<uint8_t> tight = MakeImage(kColumns, kRows, kBlockBytes, kColumns * kBlockBytes);
    std::vector<uint8_t> packed;
    CheckTileLayout(PackTilesForCopy(image.data(), rowPitch, kRows, kBlockBytes, kColumns, packed),
                    "a padded image packs");
    std::vector<uint8_t> expected;
    CheckTileLayout(
        PackTilesForCopy(tight.data(), kColumns * kBlockBytes, kRows, kBlockBytes, kColumns, expected),
        "the unpadded image packs");
    CheckTileLayout(packed == expected, "padding is not copied into the packed tiles");
  }

  // Refusals.
  {
    std::vector<uint8_t> packed;
    CheckTileLayout(!PackTilesForCopy(nullptr, 0, 0, 8, 128, packed), "a null image does not pack");
    const std::vector<uint8_t> image(1024, 0);
    CheckTileLayout(!PackTilesForCopy(image.data(), 1024, 100, 8, 128, packed),
                    "unaligned rows do not pack");
    CheckTileLayout(!PackTilesForCopy(image.data(), 1024, 64, 8, 100, packed),
                    "unaligned columns do not pack");
    CheckTileLayout(!PackTilesForCopy(image.data(), 1024, 64, 0, 128, packed),
                    "an unknown block size does not pack");
  }
}

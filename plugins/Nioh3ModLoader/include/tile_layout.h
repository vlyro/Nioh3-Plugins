#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

// CopyTiles reads an upload buffer as a sequence of whole 64KB tiles (x fastest, then y): each tile
// is `tileRows` rows of `1024 / blockBytes` blocks, stored contiguously. A plain linear image only
// matches that layout when the texture is exactly one tile wide, so a mip has to be repacked before
// it can be handed to CopyTiles. Kept header-only and free of D3D12 types so it can be unit tested.

namespace tile_layout {

constexpr uint32_t kTileBytes = 65536;
constexpr uint32_t kTileRows = 64;

// Blocks per tile row for a block-compressed format (0 for formats that are not supported).
inline uint32_t TileBlockColumns(uint32_t blockBytes) {
  return blockBytes == 0 ? 0 : 1024 / blockBytes;
}

inline uint32_t BlockColumnsFor(uint64_t width) {
  return static_cast<uint32_t>((width + 3) / 4);
}

inline uint32_t BlockRowsFor(uint64_t height) {
  return static_cast<uint32_t>((height + 3) / 4);
}

// True when mip 0 can be described as whole 64KB tiles: a whole number of tiles across and down.
inline bool IsTileAligned(uint32_t columns, uint32_t rows, uint32_t blockBytes,
                          uint32_t& tilesX, uint32_t& tilesY) {
  const uint32_t tileColumns = TileBlockColumns(blockBytes);
  tilesX = 0;
  tilesY = 0;
  if (tileColumns == 0 || columns == 0 || rows == 0) return false;
  if (columns % tileColumns != 0 || rows % kTileRows != 0) return false;
  tilesX = columns / tileColumns;
  tilesY = rows / kTileRows;
  return true;
}

inline size_t TileBytesFor(uint32_t blockBytes) {
  return static_cast<size_t>(TileBlockColumns(blockBytes)) * blockBytes * kTileRows;
}

// Repacks a linear (row-major, rows of `rowPitch` bytes) mip 0 into the tile order CopyTiles wants.
inline bool PackTilesForCopy(const uint8_t* source, uint32_t rowPitch, uint32_t rows,
                             uint32_t blockBytes, uint32_t columns, std::vector<uint8_t>& packed) {
  uint32_t tilesX = 0;
  uint32_t tilesY = 0;
  if (source == nullptr) return false;
  if (!IsTileAligned(columns, rows, blockBytes, tilesX, tilesY)) return false;
  const uint32_t tileColumns = TileBlockColumns(blockBytes);
  const size_t tileBytes = TileBytesFor(blockBytes);
  const size_t tileRowBytes = static_cast<size_t>(tileColumns) * blockBytes;
  if (static_cast<uint64_t>(rowPitch) * rows > (1ull << 31)) return false;
  packed.assign(static_cast<size_t>(tilesX) * tilesY * tileBytes, 0);
  for (uint32_t ty = 0; ty < tilesY; ++ty) {
    for (uint32_t tx = 0; tx < tilesX; ++tx) {
      uint8_t* tile = packed.data() + (static_cast<size_t>(ty) * tilesX + tx) * tileBytes;
      for (uint32_t row = 0; row < kTileRows; ++row) {
        const size_t sourceOffset = static_cast<size_t>(ty * kTileRows + row) * rowPitch +
                                    static_cast<size_t>(tx) * tileRowBytes;
        std::memcpy(tile + static_cast<size_t>(row) * tileRowBytes, source + sourceOffset,
                    tileRowBytes);
      }
    }
  }
  return true;
}

// Inverse of PackTilesForCopy; used by the unit tests and by diagnostics that need to look at a
// tile buffer as an image.
inline bool UnpackTiles(const uint8_t* tiles, size_t tilesBytes, uint32_t rowPitch, uint32_t rows,
                        uint32_t blockBytes, uint32_t columns, std::vector<uint8_t>& image) {
  uint32_t tilesX = 0;
  uint32_t tilesY = 0;
  if (tiles == nullptr) return false;
  if (!IsTileAligned(columns, rows, blockBytes, tilesX, tilesY)) return false;
  const uint32_t tileColumns = TileBlockColumns(blockBytes);
  const size_t tileBytes = TileBytesFor(blockBytes);
  const size_t tileRowBytes = static_cast<size_t>(tileColumns) * blockBytes;
  if (tilesBytes < static_cast<size_t>(tilesX) * tilesY * tileBytes) return false;
  image.assign(static_cast<size_t>(rowPitch) * rows, 0);
  for (uint32_t ty = 0; ty < tilesY; ++ty) {
    for (uint32_t tx = 0; tx < tilesX; ++tx) {
      const uint8_t* tile = tiles + (static_cast<size_t>(ty) * tilesX + tx) * tileBytes;
      for (uint32_t row = 0; row < kTileRows; ++row) {
        const size_t target = static_cast<size_t>(ty * kTileRows + row) * rowPitch +
                              static_cast<size_t>(tx) * tileRowBytes;
        std::memcpy(image.data() + target, tile + static_cast<size_t>(row) * tileRowBytes,
                    tileRowBytes);
      }
    }
  }
  return true;
}

}  // namespace tile_layout

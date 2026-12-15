#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

struct DdsImage {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t mips = 1;
  uint32_t arraySize = 1;
  uint32_t format = 0;
  bool cube = false;
  uint32_t zeroMip0Tiles = 0;
  uint32_t mip0TileCount = 0;
  std::vector<uint8_t> pixels;
  bool operator==(const DdsImage&) const = default;
};

struct DdsExportCoverage {
  uint32_t issues = 0;
  uint32_t unverified = 0;
  uint64_t resource = 0;
  uint32_t totalTiles = 0;
  uint64_t zeroResource = 0;
  uint32_t zeroTiles = 0;
  uint32_t zeroTotalTiles = 0;

  void Add(uint64_t textureResource, const DdsImage& image);
  void Fail();
  void OverlayReport(uint64_t& textureResource, uint32_t& zeroMip0Tiles,
                     uint32_t& tileCount, bool& failed) const;
};

uint32_t DdsFormatFromResource(uint32_t format);
bool WriteDdsFile(const std::filesystem::path& path, const DdsImage& image, std::string& error);

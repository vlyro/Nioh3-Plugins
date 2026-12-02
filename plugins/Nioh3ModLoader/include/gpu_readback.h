#pragma once

#include "dds_export.h"
#include "plugin.h"

class GpuReadback {
 public:
  GpuReadback();
  ~GpuReadback();
  GpuReadback(const GpuReadback&) = delete;
  GpuReadback& operator=(const GpuReadback&) = delete;

  bool Initialize(std::string& error);
  bool ReadBuffer(uintptr_t resource, uint64_t offset, uint64_t size, std::vector<uint8_t>& data,
                  std::string& error);
  bool ReadTexture(uintptr_t resource, DdsImage& image, std::string& error);
  bool ReadTextureOnce(uintptr_t resource, DdsImage& image, std::string& error);

  // Ground truth for "is the 64KB tile empty or is the copy out of the tiled resource wrong".
  // Renders mip 0 through a pixel shader (the same hardware path the game uses to shade with it)
  // into an R8G8B8A8 target, then reads that target back. CopyTextureRegion out of a resource
  // created with D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE is not a defined operation, so this
  // sample is the only way to tell "the tile holds zeros" from "the copy refused to give us the
  // tile". tileNonZero is row-major, 1 = the tile's RGB is not all zero.
  bool ProbeMip0Tiles(uintptr_t resource, uint32_t blockBytes, std::vector<uint8_t>& tileNonZero,
                      uint32_t& gridX, uint32_t& gridY, std::string& error);

 private:
  struct State;
  State* state_ = nullptr;

  // Reads mip 0 of a D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE resource with CopyTiles and the
  // swizzled->linear flag. CopyTextureRegion out of such a resource is the only other option and
  // is what produced whole 64KB tiles of zeros, so this is an independent second opinion that
  // also lets the runtime perform the un-swizzling.
  bool ReadTiledMip0(uintptr_t resource, uint32_t width, uint32_t height, uint32_t format,
                     uint32_t layout, std::vector<uint8_t>& out, std::string& error);
};

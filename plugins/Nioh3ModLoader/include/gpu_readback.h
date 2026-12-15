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
  struct Snapshot {
    uintptr_t resource = 0;
    DdsImage image;
    std::string error;
  };
  // Caller holds resource references. Returns the first unprocessed index.
  size_t ReadTextureGroup(const std::vector<Snapshot*>& textures, size_t next);

 private:
  struct State;
  State* state_ = nullptr;

  bool ReadTextureOnce(uintptr_t resource, DdsImage& image, std::string& error, unsigned depth = 0);
  // Only STANDARD_SWIZZLE supports a linear CopyTiles fallback.
  bool ReadTiledMip0(uintptr_t resource, uint32_t width, uint32_t height, uint32_t format,
                     std::vector<uint8_t>& out, std::string& error);
};

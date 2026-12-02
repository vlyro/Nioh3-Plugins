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

 private:
  struct State;
  State* state_ = nullptr;
};

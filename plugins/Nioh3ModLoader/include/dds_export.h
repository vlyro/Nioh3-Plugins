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
  std::vector<uint8_t> pixels;
};

uint32_t DdsFormatFromResource(uint32_t format);
bool WriteDdsFile(const std::filesystem::path& path, const DdsImage& image, std::string& error);

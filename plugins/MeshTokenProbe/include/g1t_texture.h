#pragma once

#include "plugin.h"

bool ReadG1tAsDds(const std::filesystem::path& path, std::vector<uint8_t>& dds,
                  std::string& error);

bool DecodeG1tAsDds(const std::vector<uint8_t>& raw, const std::filesystem::path& source,
                    std::vector<uint8_t>& dds, std::string& error);

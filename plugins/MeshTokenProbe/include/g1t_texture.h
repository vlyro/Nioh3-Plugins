#pragma once

#include "plugin.h"

bool ReadG1tAsDds(const std::filesystem::path& path, std::vector<uint8_t>& dds,
                  std::string& error);

#pragma once

#include "plugin.h"

struct G1mPart {
  uint32_t index = 0;
  uint32_t stride = 0;
  uint32_t vertexCount = 0;
  uint32_t indexCount = 0;
  uint32_t topology = 0;
  bool index32 = false;
  const uint8_t* vb = nullptr;
  const uint8_t* ib = nullptr;
  size_t vbBytes = 0;
  size_t ibBytes = 0;
  std::string error;
};

struct G1mModel {
  std::vector<uint8_t> bytes;
  std::vector<G1mPart> parts;
};

bool ParseG1mMesh(const std::filesystem::path& path, G1mModel& model, std::string& error);

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

inline uint64_t GeometryHashBytes(const void* data, size_t size) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  uint64_t hash = 0xCBF29CE484222325ull;
  for (size_t i = 0; i < size; ++i) {
    hash ^= bytes[i];
    hash *= 0x100000001B3ull;
  }
  return hash;
}

inline bool GeometryIndexRange(const void* data, uint32_t count, bool index32, uint32_t& first,
                               uint32_t& last) {
  if (data == nullptr || count == 0) return false;
  const uint32_t restart = index32 ? UINT32_MAX : UINT16_MAX;
  bool found = false;
  first = UINT32_MAX;
  last = 0;
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (uint32_t index = 0; index < count; ++index) {
    uint32_t value = 0;
    if (index32) {
      std::memcpy(&value, bytes + static_cast<size_t>(index) * 4, sizeof(value));
    } else {
      uint16_t value16 = 0;
      std::memcpy(&value16, bytes + static_cast<size_t>(index) * 2, sizeof(value16));
      value = value16;
    }
    if (value == restart) continue;
    first = value < first ? value : first;
    last = value > last ? value : last;
    found = true;
  }
  return found;
}

bool ReadGeometrySignatures(uintptr_t vbView, uintptr_t ibView, uint32_t count, uint32_t stride,
                            uint32_t start, uint32_t firstVertex, uint32_t vertexCount,
                            uint64_t& vbHash, uint64_t& ibHash, std::string& error);

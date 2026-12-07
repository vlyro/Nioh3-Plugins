#include "geometry_signature.h"

#include <d3d12.h>

#include <cstring>
#include <vector>

#include "gpu_readback.h"

namespace {

template <class T>
T ReadValue(uintptr_t address) {
  T value{};
  if (address != 0) std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
  return value;
}

bool ReadRange(GpuReadback& reader, uintptr_t view, bool vertex, uint64_t relativeOffset,
               uint64_t size, std::vector<uint8_t>& data, std::string& error) {
  const uintptr_t resourceAddress = ReadValue<uintptr_t>(view + 0x10);
  auto* resource = reinterpret_cast<ID3D12Resource*>(resourceAddress);
  if (resource == nullptr) {
    error = "geometry view has no resource";
    return false;
  }
  uint64_t offset = ReadValue<uint64_t>(view + 0x40);
  const uint64_t resourceGpu = resource->GetGPUVirtualAddress();
  if (offset < resourceGpu) {
    error = "geometry view starts before its resource";
    return false;
  }
  offset -= resourceGpu;
  if (vertex) offset += ReadValue<uint64_t>(view + 0x50);
  if (relativeOffset > UINT64_MAX - offset) {
    error = "geometry range overflow";
    return false;
  }
  offset += relativeOffset;
  const uint64_t viewSize = vertex ? ReadValue<uint64_t>(view + 0x58)
                                   : ReadValue<uint32_t>(view + 0x48);
  if (relativeOffset > viewSize || size > viewSize - relativeOffset) {
    error = "geometry range is outside its view";
    return false;
  }
  return reader.ReadBuffer(resourceAddress, offset, size, data, error);
}

}  // namespace

bool ReadGeometrySignatures(uintptr_t vbView, uintptr_t ibView, uint32_t count, uint32_t stride,
                            uint32_t start, uint32_t firstVertex, uint32_t vertexCount,
                            uint64_t& vbHash, uint64_t& ibHash, std::string& error) {
  vbHash = 0;
  ibHash = 0;
  try {
    const uint64_t vbSize = ReadValue<uint64_t>(vbView + 0x58);
    const uint32_t format = ReadValue<uint32_t>(ibView + 0x4C);
    if (vbSize == 0 || (format != 42 && format != 57) || count == 0 || stride == 0 ||
        (vertexCount == 0 && firstVertex != 0)) {
      error = "invalid geometry view, index format, or vertex range";
      return false;
    }
    const uint64_t indexBytes = format == 42 ? 4 : 2;
    GpuReadback reader;
    if (!reader.Initialize(error)) return false;
    std::vector<uint8_t> ib;
    if (!ReadRange(reader, ibView, false, static_cast<uint64_t>(start) * indexBytes,
                   static_cast<uint64_t>(count) * indexBytes, ib, error)) {
      return false;
    }
    ibHash = GeometryHashBytes(ib.data(), ib.size());

    uint64_t vbOffset = 0;
    uint64_t vbBytes = vbSize;
    if (vertexCount != 0) {
      uint32_t actualFirst = 0;
      uint32_t actualLast = 0;
      if (!GeometryIndexRange(ib.data(), count, format == 42, actualFirst, actualLast)) {
        error = "draw has no non-restart indices";
        return false;
      }
      if (actualFirst != firstVertex || actualLast - actualFirst + 1 != vertexCount) {
        error = "draw vertex range differs from the exported signature";
        return false;
      }
      vbOffset = static_cast<uint64_t>(firstVertex) * stride;
      vbBytes = static_cast<uint64_t>(vertexCount) * stride;
      if (vbOffset > vbSize || vbBytes > vbSize - vbOffset) {
        error = "signed vertex range is outside the VB view";
        return false;
      }
    }
    std::vector<uint8_t> vb;
    if (!ReadRange(reader, vbView, true, vbOffset, vbBytes, vb, error)) return false;
    vbHash = GeometryHashBytes(vb.data(), vb.size());
    return true;
  } catch (...) {
    error = "geometry memory changed during signature readback";
    vbHash = 0;
    ibHash = 0;
    return false;
  }
}

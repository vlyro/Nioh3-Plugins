#include "texture_replace.h"

#include <d3d12.h>

#include <algorithm>
#include <limits>
#include <stdexcept>

#include "d3d12_texture.h"
#include "diagnostics.h"
#include "g1t_texture.h"
#include "replay_task.h"
#include "texture_content.h"
#include "mesh_mods.h"

namespace {

const char* ReleasePhase(ID3D12Resource*) { return "texture.release.resource.begin"; }
const char* ReleasePhase(ID3D12CommandQueue*) { return "texture.release.queue.begin"; }
const char* ReleasePhase(ID3D12CommandAllocator*) { return "texture.release.allocator.begin"; }
const char* ReleasePhase(ID3D12GraphicsCommandList*) { return "texture.release.command-list.begin"; }
const char* ReleasePhase(ID3D12Fence*) { return "texture.release.fence.begin"; }

template <class T>
struct ComPtr {
  T* value = nullptr;
  ~ComPtr() {
    if (value != nullptr) {
      const uintptr_t address = reinterpret_cast<uintptr_t>(value);
      DiagnosticCheckpoint(ReleasePhase(value), 0, address);
      value->Release();
      DiagnosticCheckpoint("texture.release.end", 0, address);
    }
  }
  T* operator->() const { return value; }
  T* Detach() {
    T* result = value;
    value = nullptr;
    return result;
  }
};

struct CleanupCheckpoint {
  ~CleanupCheckpoint() { DiagnosticCheckpoint("texture.locals-destroyed"); }
};

std::vector<uintptr_t> g_ownedReplacementTextures;
ComPtr<ID3D12CommandQueue> g_uploadQueue;

struct DdsInfo {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t mips = 1;
  uint32_t arraySize = 1;
  uint32_t format = 0;
  size_t dataOffset = 0;
};

struct CopyInfo {
  uint32_t subresource = 0;
  uint64_t fileOffset = 0;
  uint64_t fileBytes = 0;
  uint64_t rowSize = 0;
  uint32_t rows = 0;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
};

uint32_t Read32(const std::vector<uint8_t>& data, size_t offset) {
  uint32_t value = 0;
  if (offset + sizeof(value) <= data.size()) {
    std::memcpy(&value, data.data() + offset, sizeof(value));
  }
  return value;
}

uint32_t CanonicalFormat(uint32_t format) {
  switch (static_cast<DXGI_FORMAT>(format)) {
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
      return DXGI_FORMAT_BC1_TYPELESS;
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
      return DXGI_FORMAT_BC2_TYPELESS;
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
      return DXGI_FORMAT_BC3_TYPELESS;
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
      return DXGI_FORMAT_BC4_TYPELESS;
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
      return DXGI_FORMAT_BC5_TYPELESS;
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
      return DXGI_FORMAT_BC6H_TYPELESS;
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
      return DXGI_FORMAT_BC7_TYPELESS;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    default:
      return format;
  }
}

bool ReadableTarget(uintptr_t address, size_t size) {
  if (address == 0) return false;
  MEMORY_BASIC_INFORMATION info{};
  if (VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) == 0 ||
      info.State != MEM_COMMIT) return false;
  const DWORD protect = info.Protect & 0xFF;
  if (protect == PAGE_NOACCESS || protect == PAGE_EXECUTE) return false;
  const uintptr_t begin = reinterpret_cast<uintptr_t>(info.BaseAddress);
  return address >= begin && address - begin + size <= info.RegionSize;
}

uintptr_t ReadTargetPointer(uintptr_t address) {
  if (!ReadableTarget(address, sizeof(uintptr_t))) return 0;
  uintptr_t value = 0;
  std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
  return value;
}

bool ParseDds(const std::vector<uint8_t>& data, DdsInfo& info, std::string& error) {
  if (data.size() < 128 || Read32(data, 0) != 0x20534444) {
    error = "not a DDS file";
    return false;
  }
  if (Read32(data, 4) != 124 || Read32(data, 76) != 32) {
    error = "invalid DDS header size";
    return false;
  }

  info.height = Read32(data, 12);
  info.width = Read32(data, 16);
  info.mips = std::max(1u, Read32(data, 28));
  info.dataOffset = 128;
  const uint32_t fourCc = Read32(data, 84);
  if (fourCc == 0x30315844) {  // DX10
    if (data.size() < 148) {
      error = "truncated DX10 header";
      return false;
    }
    info.format = Read32(data, 128);
    if (Read32(data, 132) != 3) {
      error = "only 2D DDS textures are supported";
      return false;
    }
    info.arraySize = std::max(1u, Read32(data, 140));
    if ((Read32(data, 136) & 0x4) != 0) info.arraySize *= 6;
    info.dataOffset = 148;
  } else {
    switch (fourCc) {
      case 0x31545844:  // DXT1
        info.format = DXGI_FORMAT_BC1_UNORM;
        break;
      case 0x33545844:  // DXT3
        info.format = DXGI_FORMAT_BC2_UNORM;
        break;
      case 0x35545844:  // DXT5
        info.format = DXGI_FORMAT_BC3_UNORM;
        break;
      case 0x31495441:  // ATI1
      case 0x55344342:  // BC4U
        info.format = DXGI_FORMAT_BC4_UNORM;
        break;
      case 0x32495441:  // ATI2
      case 0x55354342:  // BC5U
        info.format = DXGI_FORMAT_BC5_UNORM;
        break;
      default: {
        const uint32_t flags = Read32(data, 80);
        const uint32_t bits = Read32(data, 88);
        if ((flags & 0x40) != 0 && bits == 32 &&
            Read32(data, 92) == 0x00FF0000 && Read32(data, 96) == 0x0000FF00 &&
            Read32(data, 100) == 0x000000FF && Read32(data, 104) == 0xFF000000) {
          info.format = DXGI_FORMAT_B8G8R8A8_UNORM;
        } else if ((flags & 0x40) != 0 && bits == 32 &&
                   Read32(data, 92) == 0x000000FF && Read32(data, 96) == 0x0000FF00 &&
                   Read32(data, 100) == 0x00FF0000 && Read32(data, 104) == 0xFF000000) {
          info.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        } else {
          error = "unsupported legacy DDS pixel format";
          return false;
        }
        break;
      }
    }
  }

  if (info.width == 0 || info.height == 0 || info.format == 0 || info.dataOffset >= data.size()) {
    error = "DDS has no usable pixel payload";
    return false;
  }
  return true;
}

bool ReadWholeFile(const std::filesystem::path& path, std::vector<uint8_t>& data) {
  FILE* file = nullptr;
  if (fopen_s(&file, path.string().c_str(), "rb") != 0 || file == nullptr) return false;
  std::fseek(file, 0, SEEK_END);
  const long size = std::ftell(file);
  std::fseek(file, 0, SEEK_SET);
  if (size <= 0) {
    std::fclose(file);
    return false;
  }
  data.resize(static_cast<size_t>(size));
  const size_t read = std::fread(data.data(), 1, data.size(), file);
  std::fclose(file);
  return read == data.size();
}

HRESULT CreateBuffer(ID3D12Device* device, D3D12_HEAP_TYPE heapType, uint64_t size,
                     D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out) {
  D3D12_HEAP_PROPERTIES heap{heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                             D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  desc.Width = size;
  desc.Height = 1;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.Format = DXGI_FORMAT_UNKNOWN;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  return device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                         IID_PPV_ARGS(&out.value));
}

HRESULT CreateTexture(ID3D12Device* device, const DdsInfo& dds, ComPtr<ID3D12Resource>& out) {
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                             D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = dds.width;
  desc.Height = dds.height;
  desc.DepthOrArraySize = static_cast<uint16_t>(dds.arraySize);
  desc.MipLevels = static_cast<uint16_t>(dds.mips);
  desc.Format = static_cast<DXGI_FORMAT>(CanonicalFormat(dds.format));
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  return device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                         D3D12_RESOURCE_STATE_COMMON, nullptr,
                                         IID_PPV_ARGS(&out.value));
}

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition.pResource = resource;
  barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  barrier.Transition.StateBefore = before;
  barrier.Transition.StateAfter = after;
  list->ResourceBarrier(1, &barrier);
}

void UpdateTextureDescriptor(uint32_t assetHash, ID3D12Device* device, ID3D12Resource* resource,
                             const DdsInfo& dds, uintptr_t handle, uintptr_t expectedResource) {
  if (handle == 0 || (handle & 7) != 0 || !ReadableTarget(handle, 32)) return;
  DiagnosticCheckpoint("texture.srv.begin", assetHash, handle);

  D3D12_SHADER_RESOURCE_VIEW_DESC view{};
  view.Format = static_cast<DXGI_FORMAT>(dds.format);
  view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  if (dds.arraySize == 1) {
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    view.Texture2D.MostDetailedMip = 0;
    view.Texture2D.MipLevels = dds.mips;
    view.Texture2D.PlaneSlice = 0;
    view.Texture2D.ResourceMinLODClamp = 0.0f;
  } else {
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    view.Texture2DArray.MostDetailedMip = 0;
    view.Texture2DArray.MipLevels = dds.mips;
    view.Texture2DArray.FirstArraySlice = 0;
    view.Texture2DArray.ArraySize = dds.arraySize;
    view.Texture2DArray.PlaneSlice = 0;
    view.Texture2DArray.ResourceMinLODClamp = 0.0f;
  }
  D3D12_SHADER_RESOURCE_VIEW_DESC originalView{};
  DiagnosticCheckpoint("texture.srv-freeze.begin", assetHash, handle);
  FreezeShaderResourceView(handle);
  DiagnosticCheckpoint("texture.srv-freeze.end", assetHash, handle);
  DiagnosticCheckpoint("texture.srv-source.begin", assetHash, handle);
  bool hasOriginal = FindShaderResourceViewDesc(handle, &originalView);
  DiagnosticCheckpoint("texture.srv-source.end", assetHash, hasOriginal ? 1 : 0);
  if (hasOriginal && CanonicalFormat(originalView.Format) != CanonicalFormat(dds.format)) {
    _MESSAGE("%s: texture 0x%08X rejected incompatible original SRV format=%u, DDS format=%u",
             kPluginName, assetHash, static_cast<uint32_t>(originalView.Format), dds.format);
    hasOriginal = false;
  }
  if (hasOriginal) {
    view = originalView;
    if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
      if (view.Texture2D.MostDetailedMip >= dds.mips) {
        view.Texture2D.MostDetailedMip = 0;
        view.Texture2D.MipLevels = dds.mips;
      } else {
        view.Texture2D.MipLevels =
            std::min(view.Texture2D.MipLevels, dds.mips - view.Texture2D.MostDetailedMip);
      }
    } else if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
      if (view.Texture2DArray.MostDetailedMip >= dds.mips) {
        view.Texture2DArray.MostDetailedMip = 0;
        view.Texture2DArray.MipLevels = dds.mips;
      } else {
        view.Texture2DArray.MipLevels =
            std::min(view.Texture2DArray.MipLevels, dds.mips - view.Texture2DArray.MostDetailedMip);
      }
      if (view.Texture2DArray.FirstArraySlice >= dds.arraySize) {
        view.Texture2DArray.FirstArraySlice = 0;
        view.Texture2DArray.ArraySize = dds.arraySize;
      } else {
        view.Texture2DArray.ArraySize = std::min(
            view.Texture2DArray.ArraySize, dds.arraySize - view.Texture2DArray.FirstArraySlice);
      }
    }
  }

  const uintptr_t originalResource = FindShaderResourceViewResource(handle);
  const bool ownedResource = std::find(g_ownedReplacementTextures.begin(), g_ownedReplacementTextures.end(),
                                       expectedResource) != g_ownedReplacementTextures.end();
  if (originalResource != expectedResource && !ownedResource) {
    DiagnosticCheckpoint("texture.srv.rejected", assetHash, originalResource);
    _MESSAGE("%s: texture 0x%08X rejected SRV descriptor=0x%llX: original resource=0x%llX, expected=0x%llX",
             kPluginName, assetHash, static_cast<unsigned long long>(handle),
             static_cast<unsigned long long>(originalResource),
             static_cast<unsigned long long>(expectedResource));
    return;
  }
  DiagnosticCheckpoint("texture.srv-create.begin", assetHash, handle);
  device->CreateShaderResourceView(resource, &view, D3D12_CPU_DESCRIPTOR_HANDLE{handle});
  DiagnosticCheckpoint("texture.srv-create.end", assetHash, handle);
  _MESSAGE("%s: texture 0x%08X updated SRV descriptor=0x%llX -> resource=0x%llX | "
           "format=%u dimension=%u originalView=%u originalResource=0x%llX", kPluginName,
           assetHash, static_cast<unsigned long long>(handle),
           static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(resource)),
           static_cast<uint32_t>(view.Format), static_cast<uint32_t>(view.ViewDimension),
           hasOriginal ? 1 : 0, static_cast<unsigned long long>(originalResource));
}

}  // namespace

bool ReplaceTextureFromDds(uint32_t assetHash, uintptr_t resourceAddress, uintptr_t resourceSlot,
                           uint64_t runtimeSignature) {
  char fileName[32] = {};
  std::snprintf(fileName, sizeof(fileName), "0x%08X.dds", assetHash);
  std::filesystem::path path = FindMeshModTexture(assetHash);
  if (path.empty()) {
    path = PluginDirectory() / kTextureDirectory / std::filesystem::path(fileName);
  }
  std::error_code fileError;
  if (!std::filesystem::exists(path, fileError)) return false;
  DiagnosticCheckpoint("texture.begin", assetHash, resourceAddress);

  auto fail = [&](const std::string& reason) {
    DiagnosticCheckpoint("texture.failed", assetHash);
    _MESSAGE("%s: texture replace 0x%08X failed: %s (%s)", kPluginName, assetHash,
             reason.c_str(), path.string().c_str());
    return false;
  };

  try {
    CleanupCheckpoint cleanupCheckpoint;
    DiagnosticCheckpoint("texture.decode.begin", assetHash);
    std::vector<uint8_t> data;
    std::string parseError;
    const std::string extension = path.extension().string();
    const bool packedSource = extension == ".g1t" || extension == ".g1ts";
    if (packedSource) {
      if (!ReadG1tAsDds(path, data, parseError)) {
        MarkMeshModTextureRejected(assetHash);
        return fail(parseError);
      }
    } else if (!ReadWholeFile(path, data)) {
      return fail("cannot read DDS");
    }
    DdsInfo dds{};
    if (!ParseDds(data, dds, parseError)) {
      MarkMeshModTextureRejected(assetHash);
      return fail(parseError);
    }
    DiagnosticCheckpoint("texture.decode.end", assetHash, data.size());

    auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
    auto* target = reinterpret_cast<ID3D12Resource*>(resourceAddress);
    if (device == nullptr || target == nullptr) return fail("device or target is null");
    DiagnosticCheckpoint("texture.target-desc.begin", assetHash, resourceAddress);
    D3D12_RESOURCE_DESC targetDesc = target->GetDesc();
    DiagnosticCheckpoint("texture.target-desc.end", assetHash, targetDesc.Format);
    if (targetDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
      return fail("target is not a 2D texture");
    }
    if (!MeshModTextureNeedsApply(assetHash, resourceSlot, runtimeSignature)) {
      DiagnosticCheckpoint("texture.unchanged", assetHash, resourceSlot);
      _MESSAGE("%s: texture replace 0x%08X skipped: packed file and runtime texture are unchanged",
               kPluginName, assetHash);
      return false;
    }

    const bool needsNewResource = packedSource || !IsReplayThread() ||
                                  targetDesc.Width != dds.width ||
                                  targetDesc.Height != dds.height ||
                                  targetDesc.MipLevels != dds.mips ||
                                  targetDesc.DepthOrArraySize != dds.arraySize ||
                                  CanonicalFormat(targetDesc.Format) != CanonicalFormat(dds.format);
    ComPtr<ID3D12Resource> newTarget;
    if (needsNewResource) {
      if (resourceSlot == 0) return fail("new resource requested but the resource slot is unknown");
      _MESSAGE("%s: texture replace 0x%08X creates a new resource: old %llux%u fmt %u mips %u "
               "array %u -> new %ux%u fmt %u mips %u array %u",
               kPluginName, assetHash, static_cast<unsigned long long>(targetDesc.Width),
               targetDesc.Height, static_cast<uint32_t>(targetDesc.Format), targetDesc.MipLevels,
               targetDesc.DepthOrArraySize, dds.width, dds.height, dds.format, dds.mips,
               dds.arraySize);
      DiagnosticCheckpoint("texture.create-resource.begin", assetHash, dds.format);
      const HRESULT createResult = CreateTexture(device, dds, newTarget);
      DiagnosticCheckpoint("texture.create-resource.end", assetHash,
                           static_cast<uintptr_t>(static_cast<uint32_t>(createResult)));
      if (FAILED(createResult)) return fail("CreateCommittedResource(new texture) failed");
      target = newTarget.value;
      targetDesc = target->GetDesc();
    }

    DiagnosticCheckpoint("texture.footprints.begin", assetHash);
    std::vector<CopyInfo> copies;
    copies.reserve(static_cast<size_t>(dds.mips) * dds.arraySize);
    uint64_t uploadBytes = 0;
    uint64_t fileOffset = dds.dataOffset;
    for (uint32_t layer = 0; layer < dds.arraySize; ++layer) {
      for (uint32_t mip = 0; mip < dds.mips; ++mip) {
        CopyInfo copy{};
        copy.subresource = mip + layer * dds.mips;
        uploadBytes = (uploadBytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
                      ~static_cast<uint64_t>(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
        uint64_t totalBytes = 0;
        device->GetCopyableFootprints(&targetDesc, copy.subresource, 1, uploadBytes, &copy.layout,
                                      &copy.rows, &copy.rowSize, &totalBytes);
        if (copy.layout.Footprint.RowPitch == 0 || copy.rowSize == 0 || copy.rows == 0 ||
            copy.rowSize > std::numeric_limits<uint64_t>::max() / copy.rows) {
          return fail("invalid subresource footprint");
        }
        copy.fileOffset = fileOffset;
        copy.fileBytes = copy.rowSize * copy.rows;
        if (copy.fileOffset > data.size() || copy.fileBytes > data.size() - copy.fileOffset) {
          return fail("DDS pixel payload is truncated");
        }
        fileOffset += copy.fileBytes;
        if (copy.layout.Offset > std::numeric_limits<uint64_t>::max() - totalBytes) {
          return fail("upload buffer size overflow");
        }
        uploadBytes = copy.layout.Offset + totalBytes;
        copies.push_back(copy);
      }
    }
    DiagnosticCheckpoint("texture.footprints.end", assetHash, copies.size());
    if (copies.empty() || uploadBytes == 0) return fail("no subresources to copy");

    DiagnosticCheckpoint("texture.upload-buffer.begin", assetHash, uploadBytes);
    ComPtr<ID3D12Resource> upload;
    HRESULT hr = CreateBuffer(device, D3D12_HEAP_TYPE_UPLOAD, uploadBytes,
                              D3D12_RESOURCE_STATE_GENERIC_READ, upload);
    DiagnosticCheckpoint("texture.upload-buffer.end", assetHash,
                         static_cast<uintptr_t>(static_cast<uint32_t>(hr)));
    if (FAILED(hr)) return fail("CreateCommittedResource(upload) failed");

    DiagnosticCheckpoint("texture.upload-map.begin", assetHash);
    uint8_t* mapped = nullptr;
    D3D12_RANGE noRead{0, 0};
    hr = upload->Map(0, &noRead, reinterpret_cast<void**>(&mapped));
    DiagnosticCheckpoint("texture.upload-map.end", assetHash,
                         static_cast<uintptr_t>(static_cast<uint32_t>(hr)));
    if (FAILED(hr) || mapped == nullptr) return fail("upload Map failed");
    for (const CopyInfo& copy : copies) {
      auto* destination = mapped + copy.layout.Offset;
      const auto* source = data.data() + copy.fileOffset;
      for (uint32_t row = 0; row < copy.rows; ++row) {
        std::memcpy(destination + static_cast<uint64_t>(row) * copy.layout.Footprint.RowPitch,
                    source + static_cast<uint64_t>(row) * copy.rowSize,
                    static_cast<size_t>(copy.rowSize));
      }
    }
    upload->Unmap(0, nullptr);
    DiagnosticCheckpoint("texture.upload-fill.end", assetHash, uploadBytes);

    DiagnosticCheckpoint("texture.readback-buffer.begin", assetHash);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT readbackLayout{};
    uint32_t readbackRows = 0;
    uint64_t readbackRowSize = 0;
    uint64_t readbackBytes = 0;
    device->GetCopyableFootprints(&targetDesc, 0, 1, 0, &readbackLayout, &readbackRows,
                                  &readbackRowSize, &readbackBytes);
    ComPtr<ID3D12Resource> readback;
    hr = CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, readbackBytes,
                      D3D12_RESOURCE_STATE_COPY_DEST, readback);
    DiagnosticCheckpoint("texture.readback-buffer.end", assetHash,
                         static_cast<uintptr_t>(static_cast<uint32_t>(hr)));
    if (FAILED(hr)) return fail("CreateCommittedResource(readback) failed");

    if (g_uploadQueue.value == nullptr) {
      DiagnosticCheckpoint("texture.queue.begin", assetHash);
      D3D12_COMMAND_QUEUE_DESC queueDesc{};
      queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
      hr = device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&g_uploadQueue.value));
      DiagnosticCheckpoint("texture.queue.end", assetHash,
                           static_cast<uintptr_t>(static_cast<uint32_t>(hr)));
      if (FAILED(hr)) return fail("CreateCommandQueue failed");
    }
    auto* queue = g_uploadQueue.value;

    DiagnosticCheckpoint("texture.allocator.begin", assetHash);
    ComPtr<ID3D12CommandAllocator> allocator;
    hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                        IID_PPV_ARGS(&allocator.value));
    DiagnosticCheckpoint("texture.allocator.end", assetHash,
                         static_cast<uintptr_t>(static_cast<uint32_t>(hr)));
    if (FAILED(hr)) return fail("CreateCommandAllocator failed");
    DiagnosticCheckpoint("texture.command-list.begin", assetHash);
    ComPtr<ID3D12GraphicsCommandList> list;
    hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.value, nullptr,
                                   IID_PPV_ARGS(&list.value));
    DiagnosticCheckpoint("texture.command-list.end", assetHash,
                         static_cast<uintptr_t>(static_cast<uint32_t>(hr)));
    if (FAILED(hr)) return fail("CreateCommandList failed");

    DiagnosticCheckpoint("texture.record.begin", assetHash);
    Transition(list.value, target, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    for (const CopyInfo& copy : copies) {
      D3D12_TEXTURE_COPY_LOCATION destination{};
      destination.pResource = target;
      destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      destination.SubresourceIndex = copy.subresource;
      D3D12_TEXTURE_COPY_LOCATION source{};
      source.pResource = upload.value;
      source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      source.PlacedFootprint = copy.layout;
      list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    }

    Transition(list.value, target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION verifyDestination{};
    verifyDestination.pResource = readback.value;
    verifyDestination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    verifyDestination.PlacedFootprint = readbackLayout;
    D3D12_TEXTURE_COPY_LOCATION verifySource{};
    verifySource.pResource = target;
    verifySource.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    verifySource.SubresourceIndex = 0;
    list->CopyTextureRegion(&verifyDestination, 0, 0, 0, &verifySource, nullptr);
    Transition(list.value, target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);

    hr = list->Close();
    DiagnosticCheckpoint("texture.record.end", assetHash,
                         static_cast<uintptr_t>(static_cast<uint32_t>(hr)));
    if (FAILED(hr)) return fail("command list Close failed");
    ID3D12CommandList* lists[] = {list.value};
    DiagnosticCheckpoint("texture.execute.begin", assetHash);
    queue->ExecuteCommandLists(1, lists);
    DiagnosticCheckpoint("texture.execute.end", assetHash);

    DiagnosticCheckpoint("texture.fence.begin", assetHash);
    ComPtr<ID3D12Fence> fence;
    hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence.value));
    DiagnosticCheckpoint("texture.fence.end", assetHash,
                         static_cast<uintptr_t>(static_cast<uint32_t>(hr)));
    if (FAILED(hr)) return fail("CreateFence failed");
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (event == nullptr) return fail("CreateEvent failed");
    DiagnosticCheckpoint("texture.signal.begin", assetHash);
    hr = queue->Signal(fence.value, 1);
    DiagnosticCheckpoint("texture.signal.end", assetHash,
                         static_cast<uintptr_t>(static_cast<uint32_t>(hr)));
    if (FAILED(hr)) {
      CloseHandle(event);
      return fail("queue Signal failed");
    }
    DiagnosticCheckpoint("texture.gpu-wait.begin", assetHash);
    if (fence->GetCompletedValue() < 1) {
      hr = fence->SetEventOnCompletion(1, event);
      if (FAILED(hr)) {
        CloseHandle(event);
        return fail("SetEventOnCompletion failed");
      }
      const DWORD wait = WaitForSingleObject(event, 30000);
      DiagnosticCheckpoint("texture.gpu-wait.result", assetHash, wait);
      if (wait != WAIT_OBJECT_0) {
        CloseHandle(event);
        return fail("GPU completion wait failed or timed out");
      }
    }
    CloseHandle(event);
    DiagnosticCheckpoint("texture.gpu-wait.end", assetHash, fence->GetCompletedValue());

    DiagnosticCheckpoint("texture.verify.begin", assetHash);
    const uint8_t* verify = nullptr;
    D3D12_RANGE readRange{0, static_cast<SIZE_T>(readbackBytes)};
    hr = readback->Map(0, &readRange, reinterpret_cast<void**>(const_cast<uint8_t**>(&verify)));
    DiagnosticCheckpoint("texture.verify-map.end", assetHash,
                         static_cast<uintptr_t>(static_cast<uint32_t>(hr)));
    if (FAILED(hr) || verify == nullptr) return fail("readback Map failed");
    bool same = readbackRows == copies[0].rows && readbackRowSize == copies[0].rowSize;
    for (uint32_t row = 0; same && row < readbackRows; ++row) {
      same = std::memcmp(verify + static_cast<uint64_t>(row) * readbackLayout.Footprint.RowPitch,
                         data.data() + copies[0].fileOffset +
                             static_cast<uint64_t>(row) * copies[0].rowSize,
                         static_cast<size_t>(readbackRowSize)) == 0;
    }
    readback->Unmap(0, nullptr);
    DiagnosticCheckpoint("texture.verify.end", assetHash, same ? 1 : 0);
    if (!same) return fail("mip 0 readback differs from the DDS");

    if (newTarget.value != nullptr) {
      ID3D12Resource* replacement = newTarget.value;
      const DdsInfo viewDds = dds;
      ExecuteOnReplayThread([=] {
        if (ReadTargetPointer(resourceSlot) != resourceAddress) {
          throw std::runtime_error("streaming changed the resource slot before the swap");
        }
        for (uintptr_t offset = 0x18; offset <= 0x20; offset += sizeof(uintptr_t)) {
          UpdateTextureDescriptor(assetHash, device, replacement, viewDds,
                                  ReadTargetPointer(resourceSlot + offset), resourceAddress);
        }
      });
      g_ownedReplacementTextures.push_back(reinterpret_cast<uintptr_t>(newTarget.Detach()));
      _MESSAGE("%s: runtime texture 0x%llX retains original resource 0x%llX; SRVs use 0x%llX",
               kPluginName, static_cast<unsigned long long>(resourceSlot),
               static_cast<unsigned long long>(resourceAddress),
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(target)));
    }

    _MESSAGE("%s: texture replace 0x%08X -> resource=0x%llX succeeded: %u subresources, "
             "%llu upload bytes, mip 0 readback ok (%s)",
             kPluginName, assetHash,
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(target)),
             static_cast<uint32_t>(copies.size()), static_cast<unsigned long long>(uploadBytes),
             path.string().c_str());
    MarkMeshModTextureApplied(assetHash, resourceSlot, runtimeSignature);
    DiagnosticCheckpoint("texture.success", assetHash, resourceSlot);
    return true;
  } catch (const std::exception& exception) {
    return fail(exception.what());
  } catch (...) {
    return fail("unknown exception; see native diagnostics");
  }
}

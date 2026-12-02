#include "resource_export.h"

#include <d3d12.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <fstream>
#include <limits>
#include <sstream>
#include <unordered_map>

#include "asset_index.h"
#include "config.h"
#include "dds_export.h"
#include "descriptor_probe.h"
#include "draw_selection.h"
#include "gpu_readback.h"
#include "geometry_signature.h"
#include "model_identity.h"
#include "model_texture_map.h"
#include "root_signature_capture.h"
#include "texture_content.h"

namespace {

struct ExportedPart {
  uint32_t index = 0;
  uint32_t stride = 0;
  bool index32 = false;
};

struct ExportedModel {
  uint32_t hash = 0;
  std::vector<ExportedPart> parts;
};

std::atomic<bool> g_pending{false};
std::filesystem::path g_directory;
std::vector<ExportedModel> g_models;
std::vector<uint32_t> g_textures;
uint64_t g_exportDeadline = 0;
uint64_t g_nextExportLookup = 0;
std::vector<DrawBoundTexture> g_drawTextures;
uint32_t g_directTextureCount = 0;
std::vector<DrawTextureCaptureRequest> g_modelCaptureRequests;
bool g_materialCaptureStarted = false;

std::string HashText(uint32_t hash) {
  char text[16] = {};
  std::snprintf(text, sizeof(text), "0x%08X", hash);
  return text;
}

bool Readable(uintptr_t address, size_t size) {
  if (address == 0) return false;
  MEMORY_BASIC_INFORMATION info{};
  if (VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) == 0 ||
      info.State != MEM_COMMIT) {
    return false;
  }
  const DWORD protect = info.Protect & 0xFF;
  if (protect == PAGE_NOACCESS || protect == PAGE_EXECUTE) return false;
  const uintptr_t base = reinterpret_cast<uintptr_t>(info.BaseAddress);
  return address >= base && address - base <= info.RegionSize &&
         size <= info.RegionSize - (address - base);
}

template <class T>
T ReadValue(uintptr_t address) {
  T value{};
  if (Readable(address, sizeof(value))) std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
  return value;
}

bool WriteBytes(const std::filesystem::path& path, const void* data, size_t size, std::string& error) {
  std::error_code filesystemError;
  std::filesystem::create_directories(path.parent_path(), filesystemError);
  if (filesystemError) {
    error = filesystemError.message();
    return false;
  }
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (!stream) {
    error = "cannot open file for writing";
    return false;
  }
  stream.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
  stream.close();
  if (!stream) {
    error = "short file write";
    return false;
  }
  return true;
}

bool WriteText(const std::filesystem::path& path, const std::string& text, std::string& error) {
  return WriteBytes(path, text.data(), text.size(), error);
}

std::vector<uint32_t> ExportBoundTextures(const std::filesystem::path& directory,
                                          const std::vector<DrawBoundTexture>& textures,
                                          uint32_t& filesWritten) {
  std::vector<uint32_t> hashes;
  filesWritten = 0;
  if (textures.empty()) return hashes;
  GpuReadback reader;
  std::string error;
  if (!reader.Initialize(error)) {
    _MESSAGE("%s: draw texture export could not initialize GPU readback: %s", kPluginName,
             error.c_str());
    return hashes;
  }
  std::ostringstream metadata;
  std::unordered_map<std::string, DdsImage> exportedImages;
  // One ID3D12Resource can be bound through several descriptors (and through several shader
  // registers), and the old name embedded descriptorIndex, so each binding produced another
  // byte-identical DDS. Names are now decided once per resource, and an asset hash wins over the
  // draw-derived name whichever order the bindings are discovered in.
  std::unordered_map<uintptr_t, std::string> nameByResource;
  for (const DrawBoundTexture& texture : textures) {
    if (texture.resource == 0 || texture.format == 0) continue;
    std::string drawName;
    char name[128] = {};
    std::snprintf(name, sizeof(name), "textures/draw_ps_t%u_space%u_%llX.dds",
                  texture.shaderRegister, texture.registerSpace,
                  static_cast<unsigned long long>(texture.resource));
    drawName = name;
    const std::string assetName =
        texture.assetHash != 0 ? "textures/" + HashText(texture.assetHash) + ".dds" : std::string();
    auto found = nameByResource.find(texture.resource);
    if (found == nameByResource.end()) {
      nameByResource.emplace(texture.resource, assetName.empty() ? drawName : assetName);
    } else if (!assetName.empty()) {
      found->second = assetName;
    }
  }
  uint32_t index = 0;
  uint32_t bindingIndex = 0;
  for (const DrawBoundTexture& texture : textures) {
    try {
      // Every captured binding is listed once with the state the filters below will see, so a
      // texture that reflection found but the export dropped can be explained without a debugger.
      if (bindingIndex++ < 24) {
        D3D12_RESOURCE_DESC logged{};
        const char* dimension = "?";
        if (texture.resource != 0) {
          logged = reinterpret_cast<ID3D12Resource*>(texture.resource)->GetDesc();
          switch (logged.Dimension) {
            case D3D12_RESOURCE_DIMENSION_BUFFER: dimension = "buffer"; break;
            case D3D12_RESOURCE_DIMENSION_TEXTURE1D: dimension = "tex1d"; break;
            case D3D12_RESOURCE_DIMENSION_TEXTURE2D: dimension = "tex2d"; break;
            case D3D12_RESOURCE_DIMENSION_TEXTURE3D: dimension = "tex3d"; break;
            default: break;
          }
        }
        _MESSAGE("%s: draw binding ps=t%u(space%u) root=%u desc=%u format=%u cube=%u resource=0x%llX dim=%s %ux%u mips=%u array=%u pso=0x%llX asset=%s",
                 kPluginName, texture.shaderRegister, texture.registerSpace, texture.rootParameter,
                 texture.descriptorIndex, texture.format, texture.cube ? 1u : 0u,
                 static_cast<unsigned long long>(texture.resource), dimension,
                 static_cast<uint32_t>(logged.Width), logged.Height, logged.MipLevels,
                 logged.DepthOrArraySize, static_cast<unsigned long long>(texture.pipeline),
                 texture.assetHash != 0 ? HashText(texture.assetHash).c_str() : "unknown");
      }
      if (texture.resource == 0) {
        _MESSAGE("%s: draw texture export skipped ps=t%u(space%u): null resource", kPluginName,
                 texture.shaderRegister, texture.registerSpace);
        continue;
      }
      if (texture.format == 0) {
        _MESSAGE("%s: draw texture export skipped ps=t%u(space%u) resource=0x%llX: not a texture "
                 "SRV or its view was not recorded", kPluginName, texture.shaderRegister,
                 texture.registerSpace, static_cast<unsigned long long>(texture.resource));
        continue;
      }
      const D3D12_RESOURCE_DESC resourceDesc =
          reinterpret_cast<ID3D12Resource*>(texture.resource)->GetDesc();
      if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || resourceDesc.Width == 0 ||
          resourceDesc.Height == 0) {
        _MESSAGE("%s: draw texture export skipped ps=t%u(space%u) resource=0x%llX: dimension=%u size=%ux%u is not a copyable 2D texture",
                 kPluginName, texture.shaderRegister, texture.registerSpace,
                 static_cast<unsigned long long>(texture.resource),
                 static_cast<uint32_t>(resourceDesc.Dimension),
                 static_cast<uint32_t>(resourceDesc.Width), resourceDesc.Height);
        continue;
      }
      DdsImage image;
      image.width = static_cast<uint32_t>(resourceDesc.Width);
      image.height = resourceDesc.Height;
      image.mips = resourceDesc.MipLevels;
      image.arraySize = resourceDesc.DepthOrArraySize / (texture.cube ? 6 : 1);
      image.format = texture.format;
      image.cube = texture.cube;
      std::string filename;
      const auto named = nameByResource.find(texture.resource);
      if (named != nameByResource.end()) filename = named->second;
      if (filename.empty()) {
        _MESSAGE("%s: draw texture export skipped ps=t%u(space%u) resource=0x%llX: no file name was assigned",
                 kPluginName, texture.shaderRegister, texture.registerSpace,
                 static_cast<unsigned long long>(texture.resource));
        continue;
      }
      const auto previous = exportedImages.find(filename);
      if (previous != exportedImages.end()) {
        image = previous->second;
        _MESSAGE("%s: draw texture binding ps=t%u(space%u) reuses %s (same resource already exported)",
                 kPluginName, texture.shaderRegister, texture.registerSpace, filename.c_str());
      } else {
        _MESSAGE("%s: draw texture readback begin ps=t%u(space%u) asset=%s resource=0x%llX",
                 kPluginName, texture.shaderRegister, texture.registerSpace,
                 texture.assetHash != 0 ? HashText(texture.assetHash).c_str() : "unknown",
                 static_cast<unsigned long long>(texture.resource));
        if (!reader.ReadTexture(texture.resource, image, error) ||
            !WriteDdsFile(directory / filename, image, error)) {
          _MESSAGE("%s: draw texture export failed root=%u resource=0x%llX: %s", kPluginName,
                   texture.rootParameter, static_cast<unsigned long long>(texture.resource),
                   error.c_str());
          continue;
        }
        exportedImages[filename] = image;
        ++filesWritten;
      }
      if (texture.assetHash != 0 &&
          std::find(hashes.begin(), hashes.end(), texture.assetHash) == hashes.end()) {
        hashes.push_back(texture.assetHash);
      }
      metadata << "[ResourceTexture" << index << "]\n";
      if (texture.assetHash != 0) metadata << "asset = " << HashText(texture.assetHash) << "\n";
      metadata << "filename = " << filename << "\n\n"
               << "[DrawTexture" << index << "]\n"
               << "root_parameter = " << texture.rootParameter << "\n"
               << "descriptor_index = " << texture.descriptorIndex << "\n"
               << "shader_register = t" << texture.shaderRegister << "\n"
               << "register_space = " << texture.registerSpace << "\n"
               << "filter = pixel_shader_reflection\n"
               << "draw_count = " << texture.drawCount << "\n"
               << "draw_start = " << texture.drawStart << "\n";
      if (texture.modelPart != UINT32_MAX) metadata << "model_part = " << texture.modelPart << "\n";
      metadata << "pso = 0x" << std::hex << texture.pipeline << std::dec << "\n";
      if (!texture.resourceName.empty()) metadata << "resource_name = " << texture.resourceName << "\n";
      metadata << "source = draw\n"
               << "asset = " << (texture.assetHash != 0 ? HashText(texture.assetHash) : "unknown") << "\n"
               << "resource = 0x" << std::hex << texture.resource << std::dec << "\n"
               << "descriptor = 0x" << std::hex << texture.descriptor << std::dec << "\n"
               << "format = " << texture.format << "\n"
               << "width = " << image.width << "\n"
               << "height = " << image.height << "\n"
               << "mips = " << image.mips << "\n"
               << "filename = " << filename << "\n\n";
      ++index;
      _MESSAGE("%s: exported draw texture ps=t%u(space%u) root=%u asset=%s resource=0x%llX -> %s",
               kPluginName, texture.shaderRegister, texture.registerSpace, texture.rootParameter,
               texture.assetHash != 0 ? HashText(texture.assetHash).c_str() : "unknown",
               static_cast<unsigned long long>(texture.resource), filename.c_str());
    } catch (const std::exception& exception) {
      _MESSAGE("%s: draw texture export skipped root=%u resource=0x%llX: %s", kPluginName,
               texture.rootParameter, static_cast<unsigned long long>(texture.resource),
               exception.what());
    } catch (...) {
      _MESSAGE("%s: draw texture export skipped unreadable root=%u resource=0x%llX", kPluginName,
               texture.rootParameter, static_cast<unsigned long long>(texture.resource));
    }
  }
  if (index != 0 && !WriteText(directory / "draw_textures.ini", metadata.str(), error)) {
    _MESSAGE("%s: cannot write draw_textures.ini: %s", kPluginName, error.c_str());
  }
  if (!textures.empty()) {
    _MESSAGE("%s: draw texture export %u file(s) for %u binding(s), %u unique resource(s) -> textures/",
             kPluginName, filesWritten, static_cast<uint32_t>(textures.size()),
             static_cast<uint32_t>(nameByResource.size()));
  }
  return hashes;
}

bool ReadViewBuffer(GpuReadback& reader, uintptr_t view, bool vertex, uint64_t relativeOffset,
                    uint64_t size, std::vector<uint8_t>& data, std::string& error) {
  const uintptr_t resourceAddress = ReadValue<uintptr_t>(view + 0x10);
  auto* resource = reinterpret_cast<ID3D12Resource*>(resourceAddress);
  if (resource == nullptr) {
    error = "KTGL view has no ID3D12Resource";
    return false;
  }
  const uint64_t viewAddress = ReadValue<uint64_t>(view + 0x40);
  const uint64_t resourceAddressGpu = resource->GetGPUVirtualAddress();
  if (viewAddress < resourceAddressGpu) {
    error = "KTGL view GPU address is before its resource";
    return false;
  }
  uint64_t offset = viewAddress - resourceAddressGpu;
  if (vertex) {
    const uint64_t poolOffset = ReadValue<uint64_t>(view + 0x50);
    if (poolOffset > UINT64_MAX - offset) {
      error = "vertex buffer offset overflow";
      return false;
    }
    offset += poolOffset;
  }
  if (relativeOffset > UINT64_MAX - offset) {
    error = "buffer range offset overflow";
    return false;
  }
  offset += relativeOffset;
  const uint64_t viewSize = vertex ? ReadValue<uint64_t>(view + 0x58)
                                   : ReadValue<uint32_t>(view + 0x48);
  if (relativeOffset > viewSize || size > viewSize - relativeOffset) {
    error = "requested bytes are outside the KTGL view";
    return false;
  }
  return reader.ReadBuffer(resourceAddress, offset, size, data, error);
}

std::string PartConfig(uint32_t model, const ExportedPart& part) {
  const std::string modelHash = HashText(model);
  const std::string number = std::to_string(part.index);
  const std::string resource = "Resource" + modelHash + "_Part" + number;
  std::ostringstream text;
  text << "part = " << part.index << "\n"
       << "vb0 = " << resource << "_VB\n"
       << "ib = " << resource << "_IB\n"
       << "drawindexed = auto\n\n";
  return text.str();
}

std::string ResourceConfig(uint32_t model, const ExportedPart& part) {
  const std::string modelHash = HashText(model);
  const std::string number = std::to_string(part.index);
  const std::string resource = "Resource" + modelHash + "_Part" + number;
  const std::string base = "meshes/" + modelHash + "/" + number;
  std::ostringstream text;
  text << "[" << resource << "_VB]\n"
       << "type = Buffer\n"
       << "stride = " << part.stride << "\n"
       << "filename = " << base << ".vb\n\n"
       << "[" << resource << "_IB]\n"
       << "type = Buffer\n"
       << "format = " << (part.index32 ? "DXGI_FORMAT_R32_UINT" : "DXGI_FORMAT_R16_UINT") << "\n"
       << "filename = " << base << ".ib\n\n";
  return text.str();
}

std::filesystem::path CreateExportDirectory() {
  const std::time_t now = std::time(nullptr);
  std::tm local{};
  localtime_s(&local, &now);
  char name[64] = {};
  std::snprintf(name, sizeof(name), "Export_%04d%02d%02d_%02d%02d%02d_%llu", local.tm_year + 1900,
                local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec,
                static_cast<unsigned long long>(GetTickCount64() & 0xFFFF));
  const std::filesystem::path directory = PluginDirectory().parent_path() / "Nioh3ModLoader_exports" / name;
  std::error_code error;
  std::filesystem::create_directories(directory, error);
  if (error) {
    _MESSAGE("%s: cannot create export directory: %s", kPluginName, error.message().c_str());
    return {};
  }
  return directory;
}

}  // namespace

void ResetExportCollection() {
  g_models.clear();
  g_textures.clear();
  g_drawTextures.clear();
  g_modelCaptureRequests.clear();
  g_directTextureCount = 0;
  g_materialCaptureStarted = false;
}

void RequestAssetExport() {
  if (g_pending.load(std::memory_order_acquire)) {
    _MESSAGE("%s: an export is already in progress", kPluginName);
    return;
  }
  ReloadExportConfig();
  if (g_config.exportModelHashes.empty() && g_config.exportTextureHashes.empty()) {
    _MESSAGE("%s: ExportModels and ExportTextures are empty in %s", kPluginName, g_iniPath);
    return;
  }

  g_directory = CreateExportDirectory();
  if (g_directory.empty()) return;
  ResetExportCollection();
  g_pending.store(true, std::memory_order_release);
  const uint64_t now = GetTickCount64();
  g_exportDeadline = now + 10000;
  g_nextExportLookup = now;
  _MESSAGE("%s: export requested -> %s", kPluginName, g_directory.string().c_str());
}

void RequestAssetExportForModel(uint32_t modelHash) {
  if (modelHash == 0 || g_pending.load(std::memory_order_acquire)) {
    if (g_pending.load(std::memory_order_acquire)) {
      _MESSAGE("%s: an export is already in progress", kPluginName);
    }
    return;
  }
  g_config.exportModelHashes = {modelHash};
  g_config.exportTextureHashes = GetAssociatedTextureHashes(modelHash);
  g_directory = CreateExportDirectory();
  if (g_directory.empty()) return;
  ResetExportCollection();
  g_pending.store(true, std::memory_order_release);
  const uint64_t now = GetTickCount64();
  g_exportDeadline = now + 10000;
  g_nextExportLookup = now;
  _MESSAGE("%s: export requested model=0x%08X with %zu associated texture(s) -> %s", kPluginName,
           modelHash, g_config.exportTextureHashes.size(), g_directory.string().c_str());
}

bool AssetExportPending() {
  return g_pending.load(std::memory_order_acquire);
}

void CaptureModelMaterials() {
  if (g_materialCaptureStarted) return;
  g_materialCaptureStarted = true;
  for (auto& request : g_modelCaptureRequests) request.collectVariants = true;
  _MESSAGE("%s: model material capture begin: parts=%zu", kPluginName, g_modelCaptureRequests.size());
  RequestDrawTextureCaptures(g_modelCaptureRequests);
  const bool complete = WaitDrawTextureCapture(3000);
  g_drawTextures = CapturedDrawTextures();
  _MESSAGE("%s: model material capture wait complete=%d parts=%zu textures=%zu", kPluginName,
           complete ? 1 : 0, g_modelCaptureRequests.size(), g_drawTextures.size());
  const std::string summary = DrawTextureCaptureSummary();
  if (!summary.empty()) _MESSAGE("%s: %s", kPluginName, summary.c_str());
  LogDescriptorProbe();
  const std::vector<uint32_t> hashes =
      ExportBoundTextures(g_directory, g_drawTextures, g_directTextureCount);
  for (const uint32_t hash : hashes) {
    if (!AssetExportIncludesTexture(hash)) g_config.exportTextureHashes.push_back(hash);
    if (std::find(g_textures.begin(), g_textures.end(), hash) == g_textures.end()) {
      g_textures.push_back(hash);
    }
  }
  g_drawTextures.clear();
}

void PollAssetExport() {
  if (!AssetExportPending()) return;
  const uint64_t now = GetTickCount64();
  const bool modelReady = g_models.size() >= g_config.exportModelHashes.size();
  if (modelReady || now >= g_exportDeadline) CaptureModelMaterials();
  const bool complete = modelReady && g_materialCaptureStarted &&
                        g_textures.size() >= g_config.exportTextureHashes.size();
  if (complete || now >= g_exportDeadline) {
    FinishAssetExport();
    return;
  }
  if (now >= g_nextExportLookup) {
    g_nextExportLookup = now + 750;
    RequestAssetLookup();
  }
}

bool AssetExportIncludesModel(uint32_t hash) {
  return std::find(g_config.exportModelHashes.begin(), g_config.exportModelHashes.end(), hash) !=
         g_config.exportModelHashes.end();
}

bool AssetExportIncludesTexture(uint32_t hash) {
  return std::find(g_config.exportTextureHashes.begin(), g_config.exportTextureHashes.end(), hash) !=
         g_config.exportTextureHashes.end();
}

std::filesystem::path AssetExportDirectory() {
  return g_directory;
}

void ExportSelectedModel() {
  const uint32_t modelHash = GetSelectedModelHash();
  if (modelHash != 0) {
    RequestAssetExportForModel(modelHash);
    if (AssetExportPending()) RequestAssetLookup();
    return;
  }

  SelectedDraw selected;
  g_drawTextures.clear();
  if (GetSelectedDraw(selected)) {
    // A row is keyed by geometry only (count/start/stride/vb/ib), so the same vertices are drawn
    // once per pass - depth prepass, shadow, main opaque - each with its own vertex/pixel shader.
    // Capturing a single pipeline therefore reports only the textures that pass binds; the depth
    // prepass, for example, binds the colour map for alpha-test and nothing else. collectVariants
    // keeps the bindings of every pipeline that draws this geometry.
    DrawTextureCaptureRequest request;
    request.count = selected.count;
    request.start = selected.start;
    request.vb = selected.vb[0];
    request.ib = selected.ib;
    request.collectVariants = true;
    RequestDrawTextureCaptures({request});
    const bool complete = WaitDrawTextureCapture(3000);
    g_drawTextures = CapturedDrawTextures();
    _MESSAGE("%s: selected draw captured %zu bound texture(s), complete=%d", kPluginName,
             g_drawTextures.size(), complete ? 1 : 0);
    const std::string summary = DrawTextureCaptureSummary();
    if (!summary.empty()) _MESSAGE("%s: %s", kPluginName, summary.c_str());
    LogDescriptorProbe();
    if (!complete) _MESSAGE("%s: selected draw texture capture timed out; exporting partial data",
                            kPluginName);
  }
  _MESSAGE("%s: selected draw has no ModelData association; exporting the single draw", kPluginName);
  ExportSelectedDraw();
}

void ExportSelectedDraw() {
  SelectedDraw draw;
  if (!GetSelectedDraw(draw)) {
    _MESSAGE("%s: selected export needs a valid draw; use F7/F8 first", kPluginName);
    return;
  }
  if (draw.kind != 1 || draw.vb[0] == 0 || draw.ib == 0 || draw.stride == 0 || draw.count == 0) {
    _MESSAGE("%s: selected export rejected an invalid indexed draw", kPluginName);
    return;
  }
  if (draw.vb[1] != 0 || draw.vb[2] != 0) {
    _MESSAGE("%s: selected export supports single-stream draws only", kPluginName);
    return;
  }
  const uint64_t vbSize = ReadValue<uint64_t>(draw.vb[0] + 0x58);
  const uint32_t format = ReadValue<uint32_t>(draw.ib + 0x4C);
  if (vbSize == 0 || vbSize > std::numeric_limits<size_t>::max() || (format != 42 && format != 57)) {
    _MESSAGE("%s: selected export has an invalid VB size or index format", kPluginName);
    return;
  }
  const bool index32 = format == 42;
  const uint64_t indexBytes = index32 ? 4 : 2;
  const uint64_t ibSize = static_cast<uint64_t>(draw.count) * indexBytes;
  const uint64_t ibOffset = static_cast<uint64_t>(draw.start) * indexBytes;
  const std::filesystem::path directory = CreateExportDirectory();
  if (directory.empty()) return;

  GpuReadback reader;
  std::string error;
  std::vector<uint8_t> vb;
  std::vector<uint8_t> ib;
  if (!reader.Initialize(error) ||
      !ReadViewBuffer(reader, draw.vb[0], true, 0, vbSize, vb, error) ||
      !ReadViewBuffer(reader, draw.ib, false, ibOffset, ibSize, ib, error)) {
    _MESSAGE("%s: selected export readback failed: %s", kPluginName, error.c_str());
    return;
  }
  uint32_t firstVertex = 0;
  uint32_t lastVertex = 0;
  if (!GeometryIndexRange(ib.data(), draw.count, index32, firstVertex, lastVertex)) {
    _MESSAGE("%s: selected export has no usable vertex indices", kPluginName);
    return;
  }
  const uint32_t vertexCount = lastVertex - firstVertex + 1;
  const uint64_t vertexOffset = static_cast<uint64_t>(firstVertex) * draw.stride;
  const uint64_t vertexBytes = static_cast<uint64_t>(vertexCount) * draw.stride;
  if (vertexOffset > vb.size() || vertexBytes > vb.size() - vertexOffset) {
    _MESSAGE("%s: selected export vertex range is outside the VB view", kPluginName);
    return;
  }
  // The PSO of the pass that drew this geometry is what carries its vertex input layout. Take it
  // before ExportBoundTextures() clears the captured bindings below.
  const uintptr_t selectedPipeline =
      g_drawTextures.empty() ? 0 : g_drawTextures.front().pipeline;
  std::ostringstream fmt;
  fmt << "stride: " << draw.stride << "\n";
  const std::string inputLayout = InputLayoutFmtForPipeline(selectedPipeline);
  if (!inputLayout.empty()) {
    fmt << inputLayout;
  } else {
    _MESSAGE("%s: selected export has no recorded input layout for pso=0x%llX (layouts recorded=%u, elements for this pso=%u, ps layout %s); .fmt keeps only stride (Blender will import it without attributes)",
             kPluginName, static_cast<unsigned long long>(selectedPipeline),
             InputLayoutRecordCount(), InputLayoutElementCountForPipeline(selectedPipeline),
             FindPixelShaderLayout(reinterpret_cast<void*>(selectedPipeline)) != nullptr ? "known"
                                                                                        : "unknown");
  }
  fmt << "format: " << (index32 ? "DXGI_FORMAT_R32_UINT" : "DXGI_FORMAT_R16_UINT") << "\n";
  uint32_t directTextureCount = 0;
  const std::vector<uint32_t> drawTextureHashes =
      ExportBoundTextures(directory, g_drawTextures, directTextureCount);
  g_drawTextures.clear();
  const uint64_t vbHash = GeometryHashBytes(vb.data() + vertexOffset, vertexBytes);
  const uint64_t ibHash = GeometryHashBytes(ib.data(), ib.size());
  Sleep(120);
  uint64_t currentVbHash = 0;
  uint64_t currentIbHash = 0;
  std::string stabilityError;
  const bool secondRead = ReadGeometrySignatures(draw.vb[0], draw.ib, draw.count, draw.stride,
                                                 draw.start, firstVertex, vertexCount, currentVbHash,
                                                 currentIbHash, stabilityError);
  const bool contentIdentified = secondRead && currentVbHash == vbHash && currentIbHash == ibHash &&
                                 vbHash != 0 && ibHash != 0;
  if (!contentIdentified) {
    _MESSAGE("%s: selected export signature is not stable: secondRead=%d VB=%s IB=%s | %s",
             kPluginName, secondRead ? 1 : 0,
             secondRead && currentVbHash == vbHash ? "stable" : "changed",
             secondRead && currentIbHash == ibHash ? "stable" : "changed", stabilityError.c_str());
  } else {
    _MESSAGE("%s: selected export signature stable across frames: vertices=%u+%u, %llu VB bytes",
             kPluginName, firstVertex, vertexCount, static_cast<unsigned long long>(vertexBytes));
  }
  char match[256] = {};
  std::snprintf(match, sizeof(match), "%u:%u:%u:0x%016llX:0x%016llX:%u:%u", draw.count,
                draw.stride, draw.start, static_cast<unsigned long long>(vbHash),
                static_cast<unsigned long long>(ibHash), firstVertex, vertexCount);
  std::ostringstream config;
  config << "[MeshMod]\nEnabled = " << (contentIdentified ? 1 : 0) << "\n\n"
         << "[TextureOverrideSelected]\n"
         << "; Original VB/IB content signature; no RDB identity is required.\n"
         << "match = " << match << "\n";
  if (draw.modelHash != 0) {
    config << "; Informational only: ModelData " << HashText(draw.modelHash) << ", part "
           << draw.modelPart << "\n";
  }
  config << "vb0 = ResourceSelected_VB\n"
         << "ib = ResourceSelected_IB\n"
         << "drawindexed = auto\n\n"
         << "[ResourceSelected_VB]\n"
         << "type = Buffer\n"
         << "stride = " << draw.stride << "\n"
         << "filename = selected.vb\n\n"
         << "[ResourceSelected_IB]\n"
         << "type = Buffer\n"
         << "format = " << (index32 ? "DXGI_FORMAT_R32_UINT" : "DXGI_FORMAT_R16_UINT") << "\n"
         << "filename = selected.ib\n\n";
  for (const uint32_t hash : drawTextureHashes) {
    config << "[ResourceTexture" << HashText(hash) << "]\n"
           << "asset = " << HashText(hash) << "\n"
           << "filename = textures/" << HashText(hash) << ".dds\n\n";
  }
  if (!WriteBytes(directory / "selected.vb", vb.data(), vb.size(), error) ||
      !WriteBytes(directory / "selected.ib", ib.data(), ib.size(), error) ||
      !WriteText(directory / "selected.fmt", fmt.str(), error) ||
      !WriteText(directory / "mod.ini", config.str(), error)) {
    _MESSAGE("%s: selected export write failed: %s", kPluginName, error.c_str());
    return;
  }
  _MESSAGE("%s: selected export finished: row=%u count=%u start=%u stride=%u vb=%zu bytes ib=%zu bytes -> %s",
           kPluginName, draw.rowIndex, draw.count, draw.start, draw.stride, vb.size(), ib.size(),
           directory.string().c_str());
  if (!contentIdentified) {
    _MESSAGE("%s: selected export has no valid content signature; package is disabled by default",
             kPluginName);
  }
}

void ExportModelForMod(uint32_t hash, const std::vector<MeshAssetPart>& parts) {
  if (!AssetExportPending() || !AssetExportIncludesModel(hash)) return;
  const auto alreadyExported = std::find_if(g_models.begin(), g_models.end(), [hash](const ExportedModel& model) {
    return model.hash == hash;
  });
  if (alreadyExported != g_models.end()) return;
  ExportedModel exported;
  exported.hash = hash;
  GpuReadback reader;
  std::string error;
  if (!reader.Initialize(error)) {
    _MESSAGE("%s: model export 0x%08X failed: %s", kPluginName, hash, error.c_str());
    return;
  }

  for (const MeshAssetPart& part : parts) {
    if (part.indexCount == 0) continue;
    if (part.vb[0] != 0 && part.ib != 0) {
      DrawTextureCaptureRequest request{part.indexCount, part.indexStart, part.vb[0], part.ib,
                                        part.index};
      const ULONGLONG now = GetTickCount64();
      bool matched = false;
      for (const Row& row : g_rows) {
        if (row.state.load(std::memory_order_acquire) != kRowReady || row.kind != 1 ||
            row.lastSeen.load(std::memory_order_acquire) + 2000 < now ||
            row.count != part.indexCount || row.start != part.indexStart ||
            row.stride != part.stride) {
          continue;
        }
        const ModelDrawIdentity identity = FindModelDrawIdentity(row);
        if (identity.modelHash == hash && identity.part == part.index) {
          request.vb = row.vb[0];
          request.ib = row.ib;
          matched = true;
          break;
        }
        if (!matched) {
          request.vb = row.vb[0];
          request.ib = row.ib;
          matched = true;
        }
      }
      g_modelCaptureRequests.push_back(request);
    }
    if (part.vb[0] == 0 || part.ib == 0 || part.vb[1] != 0 || part.vb[2] != 0) {
      _MESSAGE("%s: model export 0x%08X part %u skipped: only single-stream parts are supported",
               kPluginName, hash, part.index);
      continue;
    }
    const uint64_t vbSize = static_cast<uint64_t>(part.stride) * part.vertexCount;
    const uint64_t indexBytes = part.index32 ? 4 : 2;
    const uint64_t ibSize = static_cast<uint64_t>(part.indexCount) * indexBytes;
    const uint64_t ibOffset = static_cast<uint64_t>(part.indexStart) * indexBytes;
    if (vbSize == 0 || vbSize > std::numeric_limits<size_t>::max() ||
        ibSize > std::numeric_limits<size_t>::max()) {
      _MESSAGE("%s: model export 0x%08X part %u has an invalid buffer size", kPluginName, hash,
               part.index);
      continue;
    }

    std::vector<uint8_t> vb;
    std::vector<uint8_t> ib;
    if (!ReadViewBuffer(reader, part.vb[0], true, 0, vbSize, vb, error) ||
        !ReadViewBuffer(reader, part.ib, false, ibOffset, ibSize, ib, error)) {
      _MESSAGE("%s: model export 0x%08X part %u readback failed: %s", kPluginName, hash, part.index,
               error.c_str());
      break;
    }
    const std::filesystem::path directory = g_directory / "meshes" / HashText(hash);
    const std::string base = std::to_string(part.index);
    std::ostringstream fmt;
    fmt << "stride: " << part.stride << "\n"
        << "format: " << (part.index32 ? "DXGI_FORMAT_R32_UINT" : "DXGI_FORMAT_R16_UINT") << "\n";
    if (!WriteBytes(directory / (base + ".vb"), vb.data(), vb.size(), error) ||
        !WriteBytes(directory / (base + ".ib"), ib.data(), ib.size(), error) ||
        !WriteText(directory / (base + ".fmt"), fmt.str(), error)) {
      _MESSAGE("%s: model export 0x%08X part %u write failed: %s", kPluginName, hash, part.index,
               error.c_str());
      continue;
    }
    exported.parts.push_back({part.index, part.stride, part.index32});
    _MESSAGE("%s: exported model 0x%08X part %u: %u vertices, %u indices, stride %u", kPluginName,
             hash, part.index, part.vertexCount, part.indexCount, part.stride);
  }
  if (!exported.parts.empty()) g_models.push_back(std::move(exported));
}

void ExportTextureForMod(const RuntimeTextureAsset& asset) {
  if (!AssetExportPending() || !AssetExportIncludesTexture(asset.hash) || asset.texture == 0) return;
  if (std::find(g_textures.begin(), g_textures.end(), asset.hash) != g_textures.end()) return;
  _MESSAGE("%s: associated texture prepare begin 0x%08X", kPluginName, asset.hash);
  const uintptr_t resource = ReadValue<uintptr_t>(asset.texture);
  if (resource == 0) {
    _MESSAGE("%s: texture export 0x%08X has no D3D12 resource", kPluginName, asset.hash);
    return;
  }

  DdsImage image;
  for (uintptr_t offset = 0x18; offset <= 0x20; offset += sizeof(uintptr_t)) {
    const uintptr_t handle = ReadValue<uintptr_t>(asset.texture + offset);
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    if (handle != 0 && FindShaderResourceViewDesc(handle, &view)) {
      image.format = view.Format;
      image.cube = view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE ||
                   view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
      break;
    }
  }

  const std::filesystem::path output =
      g_directory / "textures" / (HashText(asset.hash) + ".dds");
  GpuReadback reader;
  std::string error;
  _MESSAGE("%s: associated texture readback begin 0x%08X resource=0x%llX format=%u", kPluginName,
           asset.hash, static_cast<unsigned long long>(resource), image.format);
  if (!reader.Initialize(error) || !reader.ReadTexture(resource, image, error) ||
      !WriteDdsFile(output, image, error)) {
    _MESSAGE("%s: texture export 0x%08X failed: %s", kPluginName, asset.hash, error.c_str());
    return;
  }
  g_textures.push_back(asset.hash);
  _MESSAGE("%s: exported texture 0x%08X: %ux%u, %u mip(s), %u array element(s), format %u, %zu bytes",
           kPluginName, asset.hash, image.width, image.height, image.mips, image.arraySize, image.format,
           image.pixels.size());
}

void FinishAssetExport() {
  if (!g_pending.exchange(false, std::memory_order_acq_rel)) return;
  g_exportDeadline = 0;
  g_nextExportLookup = 0;
  std::sort(g_models.begin(), g_models.end(), [](const ExportedModel& a, const ExportedModel& b) {
    return a.hash < b.hash;
  });
  std::sort(g_textures.begin(), g_textures.end());
  g_textures.erase(std::unique(g_textures.begin(), g_textures.end()), g_textures.end());

  size_t partCount = 0;
  for (const ExportedModel& model : g_models) partCount += model.parts.size();
  for (const uint32_t hash : g_config.exportTextureHashes) {
    if (std::find(g_textures.begin(), g_textures.end(), hash) == g_textures.end()) {
      _MESSAGE("%s: export texture unavailable: 0x%08X was not resolved in the current scene",
               kPluginName, hash);
    }
  }
  if (partCount == 0 && g_textures.empty() && g_directTextureCount == 0) {
    _MESSAGE("%s: export finished with no files; assets must be loaded in the current scene", kPluginName);
    return;
  }

  std::ostringstream config;
  config << "[MeshMod]\nEnabled = 1\n\n";
  for (const ExportedModel& model : g_models) {
    config << "[TextureOverride" << HashText(model.hash) << "]\n"
           << "model = " << HashText(model.hash) << "\n";
    for (const ExportedPart& part : model.parts) config << PartConfig(model.hash, part);
  }
  for (const ExportedModel& model : g_models) {
    for (const ExportedPart& part : model.parts) config << ResourceConfig(model.hash, part);
  }
  for (const uint32_t hash : g_textures) {
    config << "[ResourceTexture" << HashText(hash) << "]\n"
           << "asset = " << HashText(hash) << "\n"
           << "filename = textures/" << HashText(hash) << ".dds\n\n";
  }
  std::string error;
  if (!WriteText(g_directory / "mod.ini", config.str(), error)) {
    _MESSAGE("%s: export config write failed: %s", kPluginName, error.c_str());
    return;
  }
  _MESSAGE("%s: export finished: %zu model(s), %zu part(s), %zu texture(s) -> %s", kPluginName,
           g_models.size(), partCount, g_textures.size(), g_directory.string().c_str());
  _MESSAGE("%s: copy the export directory into %s and press F9 to load it", kPluginName,
           kModsDirectory);
}

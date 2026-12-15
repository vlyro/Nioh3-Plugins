#include "resource_export.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "dds_export.h"
#include "descriptor_probe.h"
#include "draw_selection.h"
#include "geometry_signature.h"
#include "geometry_probe.h"
#include "gpu_readback.h"
#include "plugin.h"
#include "root_signature_capture.h"
#include "selection_overlay.h"
#include "texture_archive.h"

namespace {

struct ExportedTextureBinding {
  uint32_t shaderRegister = 0;
  uint32_t registerSpace = 0;
  uint64_t psHash = 0;
  uint32_t format = 0;
  uint32_t resourceFormat = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t mips = 0;
  uint32_t arraySize = 1;
  bool cube = false;
  std::string filename;
};

bool Readable(uintptr_t address, size_t size) {
  if (address == 0) return false;
  MEMORY_BASIC_INFORMATION info{};
  if (VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) == 0) return false;
  if (info.State != MEM_COMMIT) return false;
  if (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
  const uintptr_t start = address;
  const uintptr_t end = address + size;
  const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
  return end >= start && end <= regionEnd;
}

template <class T>
T ReadValue(uintptr_t address) {
  T value{};
  if (Readable(address, sizeof(T))) std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
  return value;
}

bool WriteBytes(const std::filesystem::path& path, const void* data, size_t size, std::string& error) {
  std::ofstream stream(path, std::ios::binary);
  if (!stream) {
    error = "cannot create " + path.string();
    return false;
  }
  stream.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
  if (!stream) {
    error = "cannot write " + path.string();
    return false;
  }
  return true;
}

bool WriteText(const std::filesystem::path& path, const std::string& text, std::string& error) {
  return WriteBytes(path, text.data(), text.size(), error);
}

std::filesystem::path CreateExportDirectory() {
  std::error_code error;
  std::time_t now = std::time(nullptr);
  std::tm local{};
  localtime_s(&local, &now);
  char name[64] = {};
  std::strftime(name, sizeof(name), "Export_%Y%m%d_%H%M%S", &local);
  const std::filesystem::path root = PluginDirectory().parent_path() / (std::string(kPluginName) + "_exports");
  const std::filesystem::path directory = root / name;
  std::filesystem::create_directories(directory, error);
  if (error) return {};
  return directory;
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
    error = "requested range is outside the KTGL view";
    return false;
  }
  return reader.ReadBuffer(resourceAddress, offset, size, data, error);
}

struct CachedTexture {
  Microsoft::WRL::ComPtr<ID3D12Resource> resource;
  D3D12_RESOURCE_DESC desc{};
  GpuReadback::Snapshot snapshot;
  std::string sourceFile;
  uint32_t asset = 0;
  bool originalFailed = false;
  bool writeFailed = false;
};

struct TextureExportBatch {
  DdsExportCoverage coverage;
  std::unordered_map<uintptr_t, CachedTexture> cache;
  uint32_t unique = 0, reused = 0;
  uint64_t readbackMs = 0, archiveMs = 0;
};

uint32_t ExportBoundTextures(const std::filesystem::path& directory,
                             const std::string& textureFolder,
                             const std::vector<DrawBoundTexture>& textures,
                             std::vector<ExportedTextureBinding>& bindings,
                             TextureExportBatch& batch) {
  auto& coverage = batch.coverage;
  const auto previousIssues = coverage.issues;
  GpuReadback reader;
  std::string error;
  if (!reader.Initialize(error)) {
    _MESSAGE("%s: texture readback unavailable: %s", kPluginName, error.c_str());
    coverage.Fail();
    return 1;
  }
  std::vector<GpuReadback::Snapshot*> pending;
  for (const auto& texture : textures) {
    if (!texture.resource || !texture.format) continue;
    auto [it, inserted] = batch.cache.try_emplace(texture.resource);
    if (!inserted) continue;
    auto& entry = it->second;
    // Pin the object so its address cannot be recycled during this export.
    entry.resource = reinterpret_cast<ID3D12Resource*>(texture.resource);
    entry.desc = entry.resource->GetDesc();
    if (entry.desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) continue;
    entry.snapshot.resource = texture.resource;
    pending.push_back(&entry.snapshot);
  }
  batch.unique += static_cast<uint32_t>(pending.size());
  size_t next = 0;
  std::unordered_map<uintptr_t, std::string> nameByResource;
  for (const DrawBoundTexture& texture : textures) {
    if (texture.resource == 0 || texture.format == 0) continue;
    auto& entry = batch.cache.at(texture.resource);
    auto& image = entry.snapshot.image;
    auto [named, first] = nameByResource.try_emplace(texture.resource);
    if (first) {
      const auto& desc = entry.desc;
      if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) continue;
      // Consume each group in first-binding order before allocating the next one.
      if (next < pending.size() && pending[next] == &entry.snapshot) {
        const auto start = GetTickCount64();
        next = reader.ReadTextureGroup(pending, next);
        batch.readbackMs += GetTickCount64() - start;
      }
      char name[128] = {};
      std::snprintf(name, sizeof(name), "%s/draw_ps_t%u_space%u_%llX.dds",
                    textureFolder.c_str(), texture.shaderRegister, texture.registerSpace,
                    static_cast<unsigned long long>(texture.resource));
      std::string filename = name;
      const bool auxiliary = desc.MipLevels == 1 && desc.DepthOrArraySize == 1 &&
                             desc.Width * desc.Height <= 16;
      if (entry.writeFailed) {
        coverage.Fail();
        _MESSAGE("%s: DDS unavailable %s: initial write failed", kPluginName, filename.c_str());
        continue;
      }
      const auto& readError = entry.snapshot.error;
      if (!readError.empty()) {
        if (auxiliary) {
          _MESSAGE("%s: dynamic auxiliary texture skipped ps=t%u: %s", kPluginName,
                   texture.shaderRegister, readError.c_str());
        } else {
          coverage.Fail();
          _MESSAGE("%s: texture readback failed ps=t%u: %s", kPluginName, texture.shaderRegister,
                   readError.c_str());
        }
        continue;
      }
      if (!entry.sourceFile.empty()) {
        if (entry.asset) filename = textureFolder + "/" + std::filesystem::path(entry.sourceFile).filename().string();
      } else if (image.mips > 1 && !image.cube && image.format >= 70 && image.format <= 99) {
        const auto start = GetTickCount64();
        try {
          static TextureArchive archive(PluginDirectory().parent_path() / "package");
          auto result = archive.Match(image);
          if (result.asset) {
            if (!result.SaveOriginal(directory, error)) {
              entry.originalFailed = true;
              _MESSAGE("%s: G1TS export failed: %s", kPluginName, error.c_str());
            } else {
              filename = textureFolder + "/" + result.Stem() + ".dds";
              image = std::move(result.decoded);
              entry.asset = result.asset;
            }
          } else {
            _MESSAGE("%s: GPU DDS %s status=%s", kPluginName, filename.c_str(),
                     result.ambiguous ? "ambiguous" : "unverified");
          }
        } catch (...) {
          _MESSAGE("%s: DDS archive unavailable for %s; retaining GPU readback", kPluginName, filename.c_str());
        }
        batch.archiveMs += GetTickCount64() - start;
      }
      if (entry.originalFailed) coverage.Fail();
      coverage.Add(texture.resource, image);
      if (image.zeroMip0Tiles != 0) {
        _MESSAGE("%s: texture ZERO TILES ps=t%u space=%u: %u/%u mip0 tile(s) are zero; "
                 "source completeness is unverified",
                 kPluginName, texture.shaderRegister, texture.registerSpace,
                 image.zeroMip0Tiles, image.mip0TileCount);
      }
      if (entry.sourceFile.empty()) {
        const bool written = WriteDdsFile(directory / filename, image, error);
        std::vector<uint8_t>().swap(image.pixels);
        if (!written) {
          coverage.Fail();
          entry.writeFailed = true;
          _MESSAGE("%s: DDS write failed %s: %s", kPluginName, filename.c_str(), error.c_str());
          continue;
        }
        entry.sourceFile = filename;
      } else {
        std::error_code ec;
        if (!std::filesystem::copy_file(directory / entry.sourceFile, directory / filename,
                                       std::filesystem::copy_options::overwrite_existing, ec)) {
          coverage.Fail();
          _MESSAGE("%s: DDS copy failed %s: %s", kPluginName, filename.c_str(), ec.message().c_str());
          continue;
        }
        ++batch.reused;
      }
      if (entry.asset) {
        _MESSAGE("%s: DDS archive %s asset=0x%08X mips=%u status=matched", kPluginName,
                 filename.c_str(), entry.asset, image.mips);
      }
      named->second = std::move(filename);
    }
    const auto& filename = named->second;
    if (filename.empty()) continue;
    bool duplicate = false;
    for (const ExportedTextureBinding& existing : bindings) {
      if (existing.shaderRegister == texture.shaderRegister &&
          existing.registerSpace == texture.registerSpace) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) continue;
    ExportedTextureBinding binding;
    binding.shaderRegister = texture.shaderRegister;
    binding.registerSpace = texture.registerSpace;
    binding.psHash = texture.psHash;
    binding.format = texture.format;
    binding.resourceFormat = static_cast<uint32_t>(entry.desc.Format);
    if (binding.resourceFormat == 0) binding.resourceFormat = texture.format;
    binding.width = image.width;
    binding.height = image.height;
    binding.mips = image.mips;
    binding.arraySize = image.arraySize * (image.cube ? 6 : 1);
    binding.cube = image.cube;
    binding.filename = filename;
    bindings.push_back(std::move(binding));
    _MESSAGE("%s: exported texture ps=t%u space=%u %ux%u fmt %u mips %u array %u -> %s",
             kPluginName, binding.shaderRegister, binding.registerSpace, binding.width,
             binding.height, binding.format, binding.mips, binding.arraySize, filename.c_str());
  }
  return coverage.issues - previousIssues;
}

}  // namespace

namespace {

// One draw -> one mesh set inside `directory`, which the caller has already created:
// <prefix>.vb / <prefix>.ib / <prefix>.fmt, <prefix>.ini and <prefix>_textures/*.dds.
//
// The flat, index-prefixed layout is what tool/blender_3dmigoto_nioh3.py imports in one go: it walks
// the directory's *.fmt files and pairs each one with the .vb/.ib of the same base name, so every
// draw of a batch has to sit side by side rather than in a directory of its own. `label` prefixes the
// log lines so a batch export says which draw a message belongs to.
bool ExportOneDraw(const SelectedDraw& draw, const std::vector<DrawBoundTexture>& textures,
                   const std::string& label, const std::filesystem::path& directory,
                   const std::string& prefix, TextureExportBatch& textureBatch) {
  const auto identity = geometry_probe::Identify({draw.vb[0], draw.ib}, draw.count, draw.start, draw.stride);
  const uint32_t indexBytes = ReadValue<uint32_t>(draw.ib + 0x4C) == 42 ? 4 : 2;
  const bool index32 = indexBytes == 4;
  const uint64_t vbSize = ReadValue<uint64_t>(draw.vb[0] + 0x58);
  const uint64_t ibSize = static_cast<uint64_t>(draw.count) * indexBytes;
  const uint64_t ibOffset = static_cast<uint64_t>(draw.start) * indexBytes;
  if (vbSize == 0 || ibSize == 0) {
    _MESSAGE("%s: export %s: empty geometry", kPluginName, label.c_str());
    return false;
  }

  GpuReadback reader;
  std::string error;
  std::vector<uint8_t> vb;
  std::vector<uint8_t> ib;
  if (!reader.Initialize(error) ||
      !ReadViewBuffer(reader, draw.vb[0], true, 0, vbSize, vb, error) ||
      !ReadViewBuffer(reader, draw.ib, false, ibOffset, ibSize, ib, error)) {
    _MESSAGE("%s: export %s: readback failed: %s", kPluginName, label.c_str(), error.c_str());
    return false;
  }
  uint32_t firstVertex = 0;
  uint32_t lastVertex = 0;
  if (!GeometryIndexRange(ib.data(), draw.count, index32, firstVertex, lastVertex)) {
    _MESSAGE("%s: export %s: no usable vertex indices", kPluginName, label.c_str());
    return false;
  }
  const uint32_t vertexCount = lastVertex - firstVertex + 1;
  const uint64_t vertexOffset = static_cast<uint64_t>(firstVertex) * draw.stride;
  const uint64_t vertexBytes = static_cast<uint64_t>(vertexCount) * draw.stride;
  if (vertexOffset > vb.size() || vertexBytes > vb.size() - vertexOffset) {
    _MESSAGE("%s: export %s: vertex range is outside the VB view", kPluginName, label.c_str());
    return false;
  }
  uintptr_t pipeline = 0;
  uint32_t bestLayoutCount = 0;
  for (const DrawBoundTexture& texture : textures) {
    const uint32_t count = InputLayoutElementCountForPipeline(texture.pipeline);
    if (count > bestLayoutCount) {
      bestLayoutCount = count;
      pipeline = texture.pipeline;
    }
  }
  std::ostringstream fmt;
  fmt << "stride: " << draw.stride << "\n";
  const std::string inputLayout = InputLayoutFmtForPipeline(pipeline);
  if (!inputLayout.empty()) fmt << inputLayout;
  fmt << "format: " << (index32 ? "DXGI_FORMAT_R32_UINT" : "DXGI_FORMAT_R16_UINT") << "\n";

  const uint64_t vbHash = GeometryHashBytes(vb.data() + vertexOffset, vertexBytes);
  const uint64_t ibHash = GeometryHashBytes(ib.data(), ib.size());
  Sleep(120);
  uint64_t currentVbHash = 0;
  uint64_t currentIbHash = 0;
  std::string stabilityError;
  const bool stable = ReadGeometrySignatures(draw.vb[0], draw.ib, draw.count, draw.stride,
                                             draw.start, firstVertex, vertexCount, currentVbHash,
                                             currentIbHash, stabilityError);

  std::vector<ExportedTextureBinding> bindings;
  const uint32_t textureIssues =
      ExportBoundTextures(directory, prefix + "_textures", textures, bindings, textureBatch);

  // The same geometry row is drawn by the depth, shadow and main passes; keep the pass that
  // bound the most textures and record its pixel shader hash so F9 can tell them apart.
  uint64_t chosenPsHash = 0;
  {
    std::unordered_map<uint64_t, size_t> counts;
    for (const ExportedTextureBinding& binding : bindings) {
      if (binding.psHash != 0) ++counts[binding.psHash];
    }
    size_t best = 0;
    for (const auto& [hash, count] : counts) {
      if (count > best) {
        best = count;
        chosenPsHash = hash;
      }
    }
  }
  std::vector<ExportedTextureBinding> selectedBindings;
  for (const ExportedTextureBinding& binding : bindings) {
    bool duplicate = false;
    for (const ExportedTextureBinding& existing : selectedBindings) {
      if (existing.shaderRegister == binding.shaderRegister &&
          existing.registerSpace == binding.registerSpace &&
          existing.psHash == binding.psHash) {
        duplicate = true;
        break;
      }
    }
    if (!duplicate) selectedBindings.push_back(binding);
  }

  const bool stableBuffers = stable && currentVbHash == vbHash && currentIbHash == ibHash &&
                             vbHash != 0 && ibHash != 0;
  const auto current = geometry_probe::Identify({draw.vb[0], draw.ib}, draw.count, draw.start, draw.stride);
  const bool identified = geometry_probe::Exportable(identity, current, stableBuffers);
  std::ostringstream config;
  config << "[Mod]\nEnabled = " << (identified ? 1 : 0) << "\n";
  config << "GeometryKey = " << geometry_probe::KeyText(identified ? identity.key : 0) << "\n"
         << "vb = " << prefix << ".vb\n"
         << "ib = " << prefix << ".ib\n"
         << "fmt = " << prefix << ".fmt\n"
         << "; HideGeometryKey = <0x...>  (F10)\n";
  if (chosenPsHash != 0) {
    char hash[32] = {};
    std::snprintf(hash, sizeof(hash), "0x%016llX", static_cast<unsigned long long>(chosenPsHash));
    config << "ps_hash = " << hash << "\n";
  }
  for (size_t i = 0; i < selectedBindings.size(); ++i) {
    const ExportedTextureBinding& binding = selectedBindings[i];
    config << "\n[Texture" << i << "]\n"
           << "ps = t" << binding.shaderRegister << "\n"
           << "space = " << binding.registerSpace << "\n";
    if (binding.psHash != 0) {
      char hash[32] = {};
      std::snprintf(hash, sizeof(hash), "0x%016llX",
                    static_cast<unsigned long long>(binding.psHash));
      config << "ps_hash = " << hash << "\n";
    }
    config << "filename = " << binding.filename << "\n"
           << "format = " << binding.format << "\n"
           << "resource_format = " << binding.resourceFormat << "\n"
           << "width = " << binding.width << "\n"
           << "height = " << binding.height << "\n"
           << "mips = " << binding.mips << "\n"
           << "array = " << binding.arraySize << "\n"
           << "cube = " << (binding.cube ? 1 : 0) << "\n";
  }
  if (!WriteBytes(directory / (prefix + ".vb"), vb.data(), vb.size(), error) ||
      !WriteBytes(directory / (prefix + ".ib"), ib.data(), ib.size(), error) ||
      !WriteText(directory / (prefix + ".fmt"), fmt.str(), error) ||
      !WriteText(directory / (prefix + ".ini"), config.str(), error)) {
    _MESSAGE("%s: export %s: write failed: %s", kPluginName, label.c_str(), error.c_str());
    return false;
  }
  if (!identified) {
    _MESSAGE("%s: export %s disabled: %s (%s)", kPluginName, label.c_str(),
             stableBuffers ? "GeometryKey unavailable or changed" : "unstable buffers", stabilityError.c_str());
  } else if (textureIssues != 0) {
    _MESSAGE("%s: export %s INCOMPLETE: texture-issues=%u; "
             "package remains enabled for modder review -> %s",
             kPluginName, label.c_str(), textureIssues, directory.string().c_str());
  } else {
    _MESSAGE("%s: export %s finished: count=%u start=%u stride=%u vb=%zu ib=%zu "
             "textures=%zu -> %s",
             kPluginName, label.c_str(), draw.count, draw.start, draw.stride, vb.size(), ib.size(),
             selectedBindings.size(), directory.string().c_str());
  }
  return true;
}

}  // namespace

void ExportSelectedDraw() {
  // The batch is what F5 sizes (1 / 10 / 25) and what F6 hides, so F12 writes exactly the draws the
  // modder is currently working with instead of only the one the cursor is on.
  constexpr uint32_t kMaxExportBatch = 25;
  SelectedDraw batch[kMaxExportBatch] = {};
  const uint32_t selected = GetSelectedBatchDraws(batch, kMaxExportBatch);
  if (selected == 0) {
    _MESSAGE("%s: selected export needs a valid draw; use F7/F8 first", kPluginName);
    return;
  }
  std::vector<uint32_t> exportable;
  exportable.reserve(selected);
  for (uint32_t i = 0; i < selected; ++i) {
    const SelectedDraw& draw = batch[i];
    if (draw.kind != 1 || draw.vb[0] == 0 || draw.ib == 0 || draw.stride == 0 || draw.count == 0) {
      _MESSAGE("%s: export skipped row %u: indexed draws with a vertex buffer only", kPluginName,
               draw.rowIndex);
      continue;
    }
    exportable.push_back(i);
  }
  if (exportable.empty()) {
    _MESSAGE("%s: selected export supports indexed draws with a vertex buffer only", kPluginName);
    return;
  }
  // One capture request per draw and a single wait: the probe arms each request as the game draws it,
  // so a 25 draw export costs a few frames instead of one round trip per draw.
  std::vector<DrawTextureCaptureRequest> requests;
  requests.reserve(exportable.size());
  for (uint32_t index : exportable) {
    const SelectedDraw& draw = batch[index];
    DrawTextureCaptureRequest request;
    request.count = draw.count;
    request.start = draw.start;
    request.vb = draw.vb[0];
    request.ib = draw.ib;
    request.collectVariants = true;
    requests.push_back(request);
  }
  RequestDrawTextureCaptures(requests);
  const bool captured =
      WaitDrawTextureCapture(3000 + 400 * static_cast<uint32_t>(requests.size()));
  const std::vector<DrawBoundTexture> all = CapturedDrawTextures();
  const auto start = GetTickCount64();
  _MESSAGE("%s: batch export captured %zu texture binding(s) for %zu of %u draw(s), complete=%d",
           kPluginName, all.size(), requests.size(), selected, captured ? 1 : 0);

  const std::filesystem::path root = CreateExportDirectory();
  if (root.empty()) {
    _MESSAGE("%s: cannot create export directory", kPluginName);
    return;
  }
  uint32_t written = 0;
  uint32_t failed = 0;
  ResetTextureCoverageReport();
  TextureExportBatch textureBatch;
  auto& coverage = textureBatch.coverage;
  for (size_t n = 0; n < exportable.size(); ++n) {
    const SelectedDraw& draw = batch[exportable[n]];
    std::vector<DrawBoundTexture> textures;
    for (const DrawBoundTexture& texture : all) {
      if (texture.drawCount == draw.count && texture.drawStart == draw.start &&
          texture.drawVb == draw.vb[0] && texture.drawIb == draw.ib) {
        textures.push_back(texture);
      }
    }
    char label[64] = {};
    std::snprintf(label, sizeof(label), "draw %zu/%zu (row %u)", n + 1, exportable.size(),
                  draw.rowIndex);
    // Every draw of the batch sits in the same directory, numbered from 0: 0.vb / 0.ib / 0.fmt /
    // 0.ini / 0_textures/. That is the layout tool/blender_3dmigoto_nioh3.py walks (one *.fmt per
    // mesh, paired with the .vb/.ib of the same base name), so a whole batch imports in one go.
    const std::string prefix = std::to_string(n);
    std::error_code directoryError;
    std::filesystem::create_directories(root / (prefix + "_textures"), directoryError);
    if (directoryError) {
      _MESSAGE("%s: export %s: cannot create %s: %s", kPluginName, label,
               (root / (prefix + "_textures")).string().c_str(), directoryError.message().c_str());
      ++failed;
      continue;
    }
    if (ExportOneDraw(draw, textures, label, root, prefix, textureBatch)) {
      ++written;
    } else {
      ++failed;
    }
  }
  uint64_t resource = 0;
  uint32_t zeroTiles = 0, total = 0;
  bool incomplete = false;
  coverage.OverlayReport(resource, zeroTiles, total, incomplete);
  SetTextureCoverageReport(resource, zeroTiles, total, incomplete);
  _MESSAGE("%s: batch export timing elapsedMs=%llu unique=%u reused=%u readbackMs=%llu archiveMs=%llu",
           kPluginName, GetTickCount64() - start, textureBatch.unique, textureBatch.reused,
           textureBatch.readbackMs, textureBatch.archiveMs);
  _MESSAGE("%s: batch export finished: %u of %zu draw(s) written, %u failed (batch=%u) texture-issues=%u unverified=%u -> %s",
           kPluginName, written, exportable.size(), failed, selected, coverage.issues,
           coverage.unverified, root.string().c_str());
}

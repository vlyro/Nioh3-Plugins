#include "mesh_mods.h"

#include <algorithm>
#include <deque>
#include <limits>
#include <memory>

#include "asset_index.h"
#include "g1m_mesh.h"
#include "ktgl_views.h"
#include "own_mesh.h"

namespace {

constexpr uint32_t kMaxTextureMods = 128;

struct TextureMod {
  std::atomic<bool> configured{false};
  std::atomic<bool> enabled{false};
  std::atomic<bool> seen{false};
  std::atomic<uint32_t> hash{0};
  std::filesystem::path path;
  std::filesystem::path packageRoot;
  std::string key;
  bool packed = false;
  std::atomic<uint64_t> stamp{0};
  std::atomic<uint64_t> appliedStamp{0};
  std::atomic<uintptr_t> appliedTexture{0};
  std::atomic<uint64_t> appliedSignature{0};
  std::atomic<uint64_t> lastAttempt{0};
};

struct MeshMod {
  std::atomic<bool> configured{false};
  std::atomic<bool> enabled{false};
  std::atomic<bool> ready{false};
  std::atomic<bool> seen{false};
  std::atomic<bool> assetMapped{false};
  std::atomic<bool> hide{false};
  std::atomic<uint64_t> nextAssetLookup{0};
  std::string key;
  std::filesystem::path packageRoot;
  std::filesystem::path fmtPath;
  std::filesystem::path vbPath;
  std::filesystem::path ibPath;
  std::filesystem::path g1mPath;
  std::shared_ptr<const G1mModel> g1m;
  std::atomic<uint32_t> assetHash{0};
  std::atomic<uint32_t> assetPart{0};
  std::atomic<uint32_t> fromCount{0};
  std::atomic<uint32_t> fromStride{0};
  std::atomic<uint32_t> fromStart{0};
  std::atomic<uint32_t> stride{0};
  std::atomic<bool> index32{false};
  std::atomic<uint32_t> topology{0};
  std::atomic<uint64_t> stamp{0};
  std::atomic<uint64_t> loadedStamp{0};
  std::atomic<uintptr_t> vb{0};
  std::atomic<uintptr_t> ib{0};
  std::atomic<uintptr_t> fromVb{0};
  std::atomic<uintptr_t> fromIb{0};
  std::atomic<uint64_t> vbBytes{0};
  std::atomic<uint64_t> ibBytes{0};
  std::atomic<uint32_t> indexCount{0};
  std::atomic<uint64_t> candidateDraws{0};
  std::atomic<uint64_t> matchedDraws{0};
  std::atomic<uint64_t> swappedDraws{0};
  std::atomic<uint64_t> swappedVb{0};
  std::atomic<uint64_t> swappedIb{0};
  MeshView vbView;
  MeshView ibView;
};

TextureMod g_textures[kMaxTextureMods];
using MeshSnapshot = std::vector<MeshMod*>;
std::deque<MeshMod> g_meshStorage;
std::atomic<std::shared_ptr<const MeshSnapshot>> g_meshSnapshot{
    std::make_shared<const MeshSnapshot>()};
std::atomic<uint32_t> g_meshConfigured{0};
std::atomic<uint32_t> g_textureConfigured{0};

std::shared_ptr<const MeshSnapshot> GetMeshSnapshot() {
  return g_meshSnapshot.load(std::memory_order_acquire);
}

void PublishMeshSnapshot() {
  auto next = std::make_shared<MeshSnapshot>();
  for (auto& slot : g_meshStorage) {
    if (slot.configured.load(std::memory_order_acquire)) next->push_back(&slot);
  }
  g_meshConfigured.store(static_cast<uint32_t>(next->size()), std::memory_order_release);
  g_meshSnapshot.store(next, std::memory_order_release);
}

MeshMod* FindMeshSlot(const std::string& key);

std::string ReadIni(const std::filesystem::path& path, const char* section, const char* key,
                    const char* fallback = "") {
  char value[1024] = {};
  GetPrivateProfileStringA(section, key, fallback, value, sizeof(value), path.string().c_str());
  return value;
}

std::vector<std::string> SplitList(const std::string& text) {
  std::vector<std::string> result;
  std::string token;
  auto flush = [&]() {
    if (!token.empty()) result.push_back(token);
    token.clear();
  };
  for (const char ch : text) {
    if (ch == ',' || ch == ';' || ch == ' ' || ch == '\t') flush();
    else token.push_back(ch);
  }
  flush();
  return result;
}

uint32_t ParseHash(const std::string& text) {
  try {
    const size_t used = 0;
    const auto value = std::stoull(text, nullptr, 0);
    if (value > 0 && value <= std::numeric_limits<uint32_t>::max()) {
      return static_cast<uint32_t>(value);
    }
  } catch (...) {
  }
  return 0;
}

bool ParseMatch(const std::string& text, uint32_t& count, uint32_t& stride, uint32_t& start) {
  count = 0;
  stride = 0;
  start = 0;
  uint32_t values[3] = {};
  uint32_t field = 0;
  size_t begin = 0;
  for (size_t i = 0; i <= text.size() && field < 3; ++i) {
    if (i != text.size() && text[i] != ':') continue;
    values[field++] = ParseHash(text.substr(begin, i - begin));
    begin = i + 1;
  }
  count = values[0];
  stride = values[1];
  start = values[2];
  return count != 0 && stride != 0;
}

uint64_t FileStamp(const std::filesystem::path& path) {
  std::error_code error;
  const auto size = std::filesystem::file_size(path, error);
  if (error) return 0;
  const auto time = std::filesystem::last_write_time(path, error);
  if (error) return 0;
  uint64_t stamp = static_cast<uint64_t>(size) * 1000003ull;
  stamp ^= static_cast<uint64_t>(time.time_since_epoch().count());
  return stamp == 0 ? 1 : stamp;
}

uint64_t MeshStamp(const std::filesystem::path& fmt, const std::filesystem::path& vb,
                   const std::filesystem::path& ib) {
  const uint64_t a = FileStamp(fmt);
  const uint64_t b = FileStamp(vb);
  const uint64_t c = FileStamp(ib);
  if (a == 0 || b == 0 || c == 0) return 0;
  return (a * 1000003ull) ^ (b * 999983ull) ^ (c * 31ull);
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

bool ParseFmt(const std::filesystem::path& path, uint32_t& stride, bool& index32) {
  std::vector<uint8_t> bytes;
  if (!ReadWholeFile(path, bytes)) return false;
  const std::string text(bytes.begin(), bytes.end());
  stride = 0;
  index32 = false;
  bool formatKnown = false;
  size_t begin = 0;
  while (begin <= text.size()) {
    const size_t end = text.find_first_of("\r\n", begin);
    const std::string line = text.substr(begin, end == std::string::npos ? text.size() - begin
                                                                         : end - begin);
    if (line.starts_with("stride:")) stride = ParseHash(line.substr(7));
    if (line.starts_with("format:")) {
      formatKnown = true;
      index32 = line.find("R32_UINT") != std::string::npos;
      if (!index32 && line.find("R16_UINT") == std::string::npos) return false;
    }
    if (end == std::string::npos) break;
    begin = text.find_first_not_of("\r\n", end);
    if (begin == std::string::npos) break;
  }
  return stride != 0 && formatKnown;
}

void ResetView(MeshView& view) {
  view.view.store(0, std::memory_order_release);
  view.reference.store(0, std::memory_order_release);
  view.buffer.store(0, std::memory_order_release);
}

void ResetMeshRuntime(MeshMod& slot) {
  slot.ready.store(false, std::memory_order_release);
  slot.assetMapped.store(false, std::memory_order_release);
  slot.nextAssetLookup.store(0, std::memory_order_release);
  slot.vb.store(0, std::memory_order_release);
  slot.ib.store(0, std::memory_order_release);
  slot.fromVb.store(0, std::memory_order_release);
  slot.fromIb.store(0, std::memory_order_release);
  slot.loadedStamp.store(0, std::memory_order_release);
  ResetView(slot.vbView);
  ResetView(slot.ibView);
}

void ConfigureTexture(const std::filesystem::path& path, uint32_t hash, bool enabled,
                      const std::filesystem::path& packageRoot, bool packed) {
  const std::string key = path.string();
  TextureMod* slot = nullptr;
  for (auto& candidate : g_textures) {
    if (candidate.configured.load(std::memory_order_acquire) && candidate.key == key) {
      slot = &candidate;
      break;
    }
  }
  if (slot == nullptr) {
    for (auto& candidate : g_textures) {
      if (!candidate.configured.load(std::memory_order_acquire)) {
        slot = &candidate;
        break;
      }
    }
  }
  if (slot == nullptr) return;
  if (slot->key != key || slot->packageRoot != packageRoot || slot->packed != packed) {
    slot->configured.store(false, std::memory_order_release);
    slot->path = path;
    slot->packageRoot = packageRoot;
    slot->key = key;
    slot->packed = packed;
    slot->hash.store(hash, std::memory_order_release);
    slot->appliedStamp.store(0, std::memory_order_release);
    slot->appliedTexture.store(0, std::memory_order_release);
    slot->appliedSignature.store(0, std::memory_order_release);
    slot->lastAttempt.store(0, std::memory_order_release);
  }
  slot->stamp.store(FileStamp(path), std::memory_order_release);
  slot->enabled.store(enabled, std::memory_order_release);
  slot->seen.store(true, std::memory_order_release);
  slot->configured.store(true, std::memory_order_release);
}

void ConfigureMesh(const std::filesystem::path& ini, const std::string& part, bool enabled) {
  const std::string section = "Part" + part;
  const std::string match = ReadIni(ini, section.c_str(), "Match");
  uint32_t count = 0, stride = 0, start = 0;
  const bool hasMatch = ParseMatch(match, count, stride, start);
  const std::string packageModel = ReadIni(ini, "MeshMod", "Model");
  const uint32_t assetHash =
      ParseHash(ReadIni(ini, section.c_str(), "Model", packageModel.c_str()));
  if (!hasMatch && assetHash == 0) return;

  uint32_t assetPart = 0;
  try {
    const std::string value = ReadIni(ini, section.c_str(), "Submesh", part.c_str());
    const auto parsed = std::stoul(value, nullptr, 10);
    if (parsed <= std::numeric_limits<uint32_t>::max()) {
      assetPart = static_cast<uint32_t>(parsed);
    }
  } catch (...) {
    if (assetHash != 0) return;
  }

  const std::filesystem::path root = ini.parent_path();
  const std::string defaultBase = "mesh/" + part;
  const std::filesystem::path fmt =
      root / ReadIni(ini, section.c_str(), "Format", (defaultBase + ".fmt").c_str());
  const std::filesystem::path vb =
      root / ReadIni(ini, section.c_str(), "VertexBuffer", (defaultBase + ".vb").c_str());
  const std::filesystem::path ib =
      root / ReadIni(ini, section.c_str(), "IndexBuffer", (defaultBase + ".ib").c_str());
  const std::string key = ini.string() + "|" + part;

  MeshMod* slot = FindMeshSlot(key);
  if (slot == nullptr) return;

  const bool matchChanged = assetHash == 0 &&
                            (slot->fromCount.load() != count || slot->fromStride.load() != stride ||
                             slot->fromStart.load() != start);
  const bool changed = slot->key != key || slot->packageRoot != root || slot->fmtPath != fmt ||
                       slot->vbPath != vb || slot->ibPath != ib ||
                       slot->assetHash.load() != assetHash ||
                       slot->assetPart.load() != assetPart || matchChanged;
  if (changed) {
    slot->configured.store(false, std::memory_order_release);
    ResetMeshRuntime(*slot);
    slot->key = key;
    slot->packageRoot = root;
    slot->fmtPath = fmt;
    slot->vbPath = vb;
    slot->ibPath = ib;
    slot->g1mPath.clear();
    slot->g1m.reset();
    slot->assetHash.store(assetHash, std::memory_order_release);
    slot->assetPart.store(assetPart, std::memory_order_release);
    slot->fromCount.store(count, std::memory_order_release);
    slot->fromStride.store(stride, std::memory_order_release);
    slot->fromStart.store(start, std::memory_order_release);
  }
  slot->stamp.store(MeshStamp(fmt, vb, ib), std::memory_order_release);
  slot->enabled.store(enabled, std::memory_order_release);
  slot->seen.store(true, std::memory_order_release);
  slot->configured.store(true, std::memory_order_release);
}

MeshMod* FindMeshSlot(const std::string& key) {
  for (auto& candidate : g_meshStorage) {
    if (candidate.configured.load(std::memory_order_acquire) && candidate.key == key) {
      return &candidate;
    }
  }
  for (auto& candidate : g_meshStorage) {
    if (!candidate.configured.load(std::memory_order_acquire)) return &candidate;
  }
  g_meshStorage.emplace_back();
  return &g_meshStorage.back();
}

void ConfigureG1mPart(const std::filesystem::path& path, uint32_t assetHash,
                      const std::shared_ptr<const G1mModel>& model, const G1mPart& part,
                      uint64_t stamp, bool enabled, bool hide) {
  const std::string key = path.string() + "|" + std::to_string(part.index);
  const std::filesystem::path packageRoot = path.parent_path().parent_path();
  MeshMod* slot = FindMeshSlot(key);
  const bool changed = slot->key != key || slot->packageRoot != packageRoot ||
                       slot->g1mPath != path || slot->g1m != model ||
                       slot->assetHash.load() != assetHash ||
                       slot->assetPart.load() != part.index || slot->hide.load() != hide;
  if (changed) {
    slot->configured.store(false, std::memory_order_release);
    ResetMeshRuntime(*slot);
    slot->key = key;
    slot->packageRoot = packageRoot;
    slot->fmtPath.clear();
    slot->vbPath.clear();
    slot->ibPath.clear();
    slot->g1mPath = path;
    slot->g1m = model;
    slot->assetHash.store(assetHash, std::memory_order_release);
    slot->assetPart.store(part.index, std::memory_order_release);
    slot->fromCount.store(0, std::memory_order_release);
    slot->fromStride.store(0, std::memory_order_release);
    slot->fromStart.store(0, std::memory_order_release);
    slot->hide.store(hide, std::memory_order_release);
  }
  slot->stamp.store(stamp, std::memory_order_release);
  slot->enabled.store(enabled, std::memory_order_release);
  slot->seen.store(true, std::memory_order_release);
  slot->configured.store(true, std::memory_order_release);
}

void ConfigureG1mFile(const std::filesystem::path& path, bool enabled) {
  const uint32_t assetHash = ParseHash(path.stem().string());
  if (assetHash == 0) {
    _MESSAGE("%s: g1m filename must be 0x<asset hash>: %s", kPluginName, path.string().c_str());
    return;
  }
  const uint64_t stamp = FileStamp(path);
  if (stamp == 0) return;

  std::shared_ptr<const G1mModel> model;
  for (auto& candidate : g_meshStorage) {
    if (candidate.configured.load(std::memory_order_acquire) && candidate.g1mPath == path &&
        candidate.stamp.load(std::memory_order_acquire) == stamp && candidate.g1m != nullptr) {
      model = candidate.g1m;
      break;
    }
  }
  if (model == nullptr) {
    auto parsed = std::make_shared<G1mModel>();
    std::string error;
    if (!ParseG1mMesh(path, *parsed, error)) {
      _MESSAGE("%s: g1m parse failed: %s | %s", kPluginName, path.string().c_str(), error.c_str());
      for (auto& candidate : g_meshStorage) {
        if (candidate.configured.load(std::memory_order_acquire) && candidate.g1mPath == path) {
          candidate.seen.store(true, std::memory_order_release);
        }
      }
      return;
    }
    model = std::move(parsed);
    _MESSAGE("%s: g1m parsed: %s | %zu submeshes", kPluginName, path.string().c_str(),
             model->parts.size());
  }

  const std::filesystem::path packageRoot = path.parent_path().parent_path();
  for (const G1mPart& part : model->parts) {
    const bool hide = part.error == "empty submesh";
    if (!part.error.empty() && !hide) {
      _MESSAGE("%s: g1m part skipped: %s part %u | %s", kPluginName, path.string().c_str(),
               part.index, part.error.c_str());
      continue;
    }
    bool overridden = false;
    for (const auto& candidate : g_meshStorage) {
      if (candidate.configured.load(std::memory_order_acquire) &&
          candidate.seen.load(std::memory_order_acquire) && candidate.g1m == nullptr &&
          candidate.packageRoot == packageRoot &&
          candidate.assetHash.load(std::memory_order_acquire) == assetHash &&
          candidate.assetPart.load(std::memory_order_acquire) == part.index) {
        _MESSAGE("%s: g1m part overridden by explicit mesh config: %s part %u | %s", kPluginName,
                 path.string().c_str(), part.index, candidate.key.c_str());
        overridden = true;
        break;
      }
    }
    if (!overridden) ConfigureG1mPart(path, assetHash, model, part, stamp, enabled, hide);
  }
}

bool PackageEnabled(const std::filesystem::path& root) {
  std::error_code error;
  for (const auto& entry : std::filesystem::directory_iterator(root, error)) {
    if (entry.is_regular_file(error) && entry.path().extension() == ".ini") {
      return GetPrivateProfileIntA("MeshMod", "Enabled", 1, entry.path().string().c_str()) != 0;
    }
  }
  return true;
}

void ScanG1mFiles(const std::filesystem::path& root) {
  std::error_code error;
  std::filesystem::recursive_directory_iterator iterator(root, error);
  const std::filesystem::recursive_directory_iterator end;
  while (!error && iterator != end) {
    const auto& entry = *iterator;
    if (entry.is_directory(error) && iterator.depth() >= 3) {
      iterator.disable_recursion_pending();
    }
    if (entry.is_regular_file(error) && entry.path().extension() == ".g1m" &&
        entry.path().parent_path().filename() == "g1m") {
      ConfigureG1mFile(entry.path(), PackageEnabled(entry.path().parent_path().parent_path()));
    }
    iterator.increment(error);
  }
}

void ConfigureG1tFile(const std::filesystem::path& path, bool enabled) {
  const uint32_t hash = ParseHash(path.stem().string());
  if (hash == 0) {
    _MESSAGE("%s: g1t filename must be 0x<asset hash>: %s", kPluginName, path.string().c_str());
    return;
  }
  const std::filesystem::path packageRoot = path.parent_path().parent_path();
  for (const auto& candidate : g_textures) {
    if (candidate.configured.load(std::memory_order_acquire) &&
        candidate.seen.load(std::memory_order_acquire) && !candidate.packed &&
        candidate.packageRoot == packageRoot &&
        candidate.hash.load(std::memory_order_acquire) == hash) {
      _MESSAGE("%s: g1t overridden by explicit DDS: %s | %s", kPluginName,
               path.string().c_str(), candidate.path.string().c_str());
      return;
    }
  }
  ConfigureTexture(path, hash, enabled, packageRoot, true);
}

void ScanG1tFiles(const std::filesystem::path& root) {
  std::error_code error;
  std::filesystem::recursive_directory_iterator iterator(root, error);
  const std::filesystem::recursive_directory_iterator end;
  while (!error && iterator != end) {
    const auto& entry = *iterator;
    if (entry.is_directory(error) && iterator.depth() >= 3) {
      iterator.disable_recursion_pending();
    }
    if (entry.is_regular_file(error) && entry.path().parent_path().filename() == "g1t") {
      const std::string extension = entry.path().extension().string();
      if (extension == ".g1t" || extension == ".g1ts") {
        ConfigureG1tFile(entry.path(), PackageEnabled(entry.path().parent_path().parent_path()));
      }
    }
    iterator.increment(error);
  }
}

void ScanMeshMods() {
  for (auto& slot : g_textures) slot.seen.store(false, std::memory_order_release);
  for (auto& slot : g_meshStorage) slot.seen.store(false, std::memory_order_release);

  const std::filesystem::path root = PluginDirectory().parent_path() / "Mesh_Mods";
  std::error_code error;
  if (std::filesystem::exists(root, error)) {
    std::filesystem::recursive_directory_iterator iterator(root, error);
    const std::filesystem::recursive_directory_iterator end;
    while (!error && iterator != end) {
      const auto& entry = *iterator;
      if (entry.is_directory(error) && iterator.depth() >= 3) {
        iterator.disable_recursion_pending();
      }
      if (entry.is_regular_file(error) && entry.path().extension() == ".ini") {
        const auto& ini = entry.path();
        const bool enabled = GetPrivateProfileIntA("MeshMod", "Enabled", 1, ini.string().c_str()) != 0;
        const std::string textureList = ReadIni(ini, "MeshMod", "Textures");
        std::vector<uint32_t> hashes;
        for (const std::string& token : SplitList(textureList)) {
          const uint32_t hash = ParseHash(token);
          if (hash != 0) hashes.push_back(hash);
        }
        if (hashes.empty()) {
          const auto textureDir = ini.parent_path() / "textures";
          if (std::filesystem::exists(textureDir, error)) {
            for (const auto& texture : std::filesystem::directory_iterator(textureDir, error)) {
              if (!texture.is_regular_file(error) || texture.path().extension() != ".dds") continue;
              const uint32_t hash = ParseHash(texture.path().stem().string());
              if (hash != 0) hashes.push_back(hash);
            }
          }
        }
        for (const uint32_t hash : hashes) {
          ConfigureTexture(ini.parent_path() / "textures" / ("0x" + [&] {
                             char text[16] = {};
                             std::snprintf(text, sizeof(text), "%08X", hash);
                             return std::string(text);
                           }() + ".dds"), hash, enabled, ini.parent_path(), false);
        }

        std::vector<std::string> parts = SplitList(ReadIni(ini, "MeshMod", "Parts"));
        const std::string packageModel = ReadIni(ini, "MeshMod", "Model");
        if (parts.empty()) {
          for (uint32_t i = 0; i < 32; ++i) {
            const std::string part = std::to_string(i);
            const std::string section = "Part" + part;
            const bool noIdentity = ReadIni(ini, section.c_str(), "Match").empty() &&
                                    ReadIni(ini, section.c_str(), "Model").empty();
            const bool packageFile = !packageModel.empty() &&
                                     std::filesystem::exists(
                                         ini.parent_path() / "mesh" / (part + ".fmt"), error);
            if (noIdentity && !packageFile) continue;
            parts.push_back(part);
          }
        }
        for (const std::string& part : parts) ConfigureMesh(ini, part, enabled);
      }
      iterator.increment(error);
    }
  }
  ScanG1mFiles(root);
  ScanG1tFiles(root);

  for (auto& slot : g_meshStorage) {
    if (slot.configured.load(std::memory_order_acquire) &&
        !slot.seen.load(std::memory_order_acquire)) {
      slot.configured.store(false, std::memory_order_release);
      ResetMeshRuntime(slot);
      slot.g1m.reset();
      slot.g1mPath.clear();
    }
  }
  uint32_t textureCount = 0;
  for (auto& slot : g_textures) {
    if (slot.configured.load(std::memory_order_acquire) &&
        !slot.seen.load(std::memory_order_acquire)) {
      slot.configured.store(false, std::memory_order_release);
    }
    if (slot.configured.load(std::memory_order_acquire)) ++textureCount;
  }
  PublishMeshSnapshot();
  g_textureConfigured.store(textureCount, std::memory_order_release);
}

void BuildMesh(MeshMod& slot) {
  if (slot.hide.load(std::memory_order_acquire) ||
      !slot.configured.load(std::memory_order_acquire) ||
      !slot.enabled.load(std::memory_order_acquire)) return;
  const uint64_t stamp = slot.stamp.load(std::memory_order_acquire);
  if (stamp == 0 || (slot.ready.load(std::memory_order_acquire) &&
                     slot.loadedStamp.load(std::memory_order_acquire) == stamp)) return;
  if (g_gfxDevice.load(std::memory_order_acquire) == 0) return;

  uint32_t stride = 0;
  uint32_t indexCount = 0;
  uint32_t topology = 0;
  bool index32 = false;
  const uint8_t* vbData = nullptr;
  const uint8_t* ibData = nullptr;
  size_t vbSize = 0;
  size_t ibSize = 0;
  std::vector<uint8_t> vb;
  std::vector<uint8_t> ib;

  if (slot.g1m != nullptr) {
    const uint32_t wanted = slot.assetPart.load(std::memory_order_acquire);
    const auto found = std::find_if(slot.g1m->parts.begin(), slot.g1m->parts.end(),
                                    [wanted](const G1mPart& part) { return part.index == wanted; });
    if (found == slot.g1m->parts.end() || !found->error.empty()) return;
    stride = found->stride;
    indexCount = found->indexCount;
    topology = found->topology;
    index32 = found->index32;
    vbData = found->vb;
    ibData = found->ib;
    vbSize = found->vbBytes;
    ibSize = found->ibBytes;
  } else {
    if (!ParseFmt(slot.fmtPath, stride, index32)) {
      _MESSAGE("%s: mesh mod fmt invalid: %s", kPluginName, slot.fmtPath.string().c_str());
      return;
    }
    if (!ReadWholeFile(slot.vbPath, vb) || !ReadWholeFile(slot.ibPath, ib)) return;
    const uint32_t indexBytes = index32 ? 4 : 2;
    indexCount = static_cast<uint32_t>(ib.size() / indexBytes);
    vbData = vb.data();
    ibData = ib.data();
    vbSize = vb.size();
    ibSize = ib.size();
  }
  if (indexCount == 0 || vbData == nullptr || ibData == nullptr || vbSize == 0 || ibSize == 0) return;

  const uint32_t expectedStride = slot.fromStride.load(std::memory_order_acquire);
  if (expectedStride != 0 && stride != expectedStride) {
    _MESSAGE("%s: mesh mod stride mismatch: %s has %u, source requires %u", kPluginName,
             slot.key.c_str(), stride, expectedStride);
    return;
  }
  const uint32_t indexBytes = index32 ? 4 : 2;
  void* vertexBuffer = UploadMeshBuffer(vbData, vbSize, stride);
  void* indexBuffer = UploadMeshBuffer(ibData, ibSize, indexBytes);
  if (vertexBuffer == nullptr || indexBuffer == nullptr) {
    _MESSAGE("%s: mesh mod buffer creation failed: %s", kPluginName, slot.key.c_str());
    return;
  }
  slot.vb.store(reinterpret_cast<uintptr_t>(vertexBuffer), std::memory_order_release);
  slot.ib.store(reinterpret_cast<uintptr_t>(indexBuffer), std::memory_order_release);
  slot.vbBytes.store(vbSize, std::memory_order_release);
  slot.ibBytes.store(ibSize, std::memory_order_release);
  slot.indexCount.store(indexCount, std::memory_order_release);
  slot.stride.store(stride, std::memory_order_release);
  slot.index32.store(index32, std::memory_order_release);
  slot.topology.store(topology, std::memory_order_release);
  slot.loadedStamp.store(stamp, std::memory_order_release);
  slot.ready.store(true, std::memory_order_release);
  _MESSAGE("%s: mesh mod ready: %s | %u indices, stride %u, topology %u, vb %zu bytes, "
           "ib %zu bytes", kPluginName, slot.key.c_str(), indexCount, stride, topology, vbSize,
           ibSize);
}

}  // namespace

void InitializeMeshMods() {
  ScanMeshMods();
  _MESSAGE("%s: Mesh_Mods scan: %u mesh parts, %u textures", kPluginName,
           g_meshConfigured.load(std::memory_order_acquire),
           g_textureConfigured.load(std::memory_order_acquire));
}

void PollMeshMods(bool) {
  ScanMeshMods();
  for (auto& slot : g_meshStorage) BuildMesh(slot);
}

bool MeshModsNeedBuffers() {
  for (const auto& slot : g_meshStorage) {
    if (slot.configured.load(std::memory_order_acquire) &&
        slot.enabled.load(std::memory_order_acquire)) return true;
  }
  return false;
}

bool ApplyMeshModReplacement(const DrawSample& sample, uint32_t count, uint32_t start,
                             uint32_t* payload) {
  if (!sample.ok || payload == nullptr) return false;
  for (MeshMod* slotPtr : *GetMeshSnapshot()) {
    MeshMod& slot = *slotPtr;
    const bool hide = slot.hide.load(std::memory_order_acquire);
    if (!slot.configured.load(std::memory_order_acquire) ||
        !slot.enabled.load(std::memory_order_acquire) ||
        (!hide && !slot.ready.load(std::memory_order_acquire))) continue;
    const bool assetMode = slot.assetHash.load(std::memory_order_acquire) != 0;
    if (assetMode && !slot.assetMapped.load(std::memory_order_acquire)) continue;
    if (count != slot.fromCount.load(std::memory_order_acquire)) continue;
    slot.candidateDraws.fetch_add(1, std::memory_order_relaxed);
    if (sample.stride != slot.fromStride.load(std::memory_order_acquire)) continue;
    const uint32_t fromStart = slot.fromStart.load(std::memory_order_acquire);

    if (hide) {
      if (!assetMode || sample.vb0 != slot.fromVb.load(std::memory_order_acquire) ||
          sample.ib != slot.fromIb.load(std::memory_order_acquire) || start != fromStart) continue;
      slot.matchedDraws.fetch_add(1, std::memory_order_relaxed);
      payload[4] = 0;
      slot.swappedDraws.fetch_add(1, std::memory_order_relaxed);
      return true;
    }

    const uintptr_t ownVb = slot.vb.load(std::memory_order_acquire);
    const uintptr_t ownVbView = slot.vbView.view.load(std::memory_order_acquire);
    const uintptr_t ownIb = slot.ib.load(std::memory_order_acquire);
    const uintptr_t ownIbView = slot.ibView.view.load(std::memory_order_acquire);
    if (assetMode) {
      const bool vbBound = sample.vb0 == ownVb || (ownVbView != 0 && sample.vb0 == ownVbView);
      const bool ibBound = sample.ib == ownIb || (ownIbView != 0 && sample.ib == ownIbView);
      if (!vbBound || !ibBound || start != fromStart) continue;
    } else {
      if (fromStart != 0 && start != fromStart) continue;
      if (sample.vb0 != 0 && sample.vb0 != ownVb && sample.vb0 != ownVbView) {
        slot.fromVb.store(sample.vb0, std::memory_order_release);
        slot.fromIb.store(sample.ib, std::memory_order_release);
      }
    }
    slot.matchedDraws.fetch_add(1, std::memory_order_relaxed);
    const uint32_t topology = slot.topology.load(std::memory_order_acquire);
    if (topology != 0) payload[0] = (payload[0] & 0xFFFFu) | (topology << 16);
    payload[3] = 0;
    payload[4] = slot.indexCount.load(std::memory_order_acquire);
    slot.swappedDraws.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  return false;
}

bool ApplyMeshModVertexBinding(uint32_t* payload) {
  if (payload == nullptr || (payload[0] & 0xFF) != 0x3C) return false;
  uint64_t bound = 0;
  std::memcpy(&bound, payload + 2, sizeof(bound));
  for (MeshMod* slotPtr : *GetMeshSnapshot()) {
    MeshMod& slot = *slotPtr;
    const bool assetMode = slot.assetHash.load(std::memory_order_acquire) != 0;
    if (!slot.configured.load(std::memory_order_acquire) ||
        !slot.enabled.load(std::memory_order_acquire) ||
        !slot.ready.load(std::memory_order_acquire) ||
        (assetMode && !slot.assetMapped.load(std::memory_order_acquire)) ||
        bound != slot.fromVb.load(std::memory_order_acquire)) continue;
    uintptr_t replacement = slot.vb.load(std::memory_order_acquire);
    g_ownVbBytes.store(slot.vbBytes.load(std::memory_order_acquire), std::memory_order_release);
    const uintptr_t view = EnsureMeshView(slot.vbView, replacement, static_cast<uintptr_t>(bound));
    if (view != 0) replacement = view;
    const uint64_t value = replacement;
    std::memcpy(payload + 2, &value, sizeof(value));
    payload[1] = 0;
    slot.swappedVb.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  return false;
}

bool ApplyMeshModIndexBinding(uint32_t* payload) {
  if (payload == nullptr || (payload[0] & 0xFF) != 0x3D) return false;
  uint64_t bound = 0;
  std::memcpy(&bound, payload + 1, sizeof(bound));
  for (MeshMod* slotPtr : *GetMeshSnapshot()) {
    MeshMod& slot = *slotPtr;
    const bool assetMode = slot.assetHash.load(std::memory_order_acquire) != 0;
    if (!slot.configured.load(std::memory_order_acquire) ||
        !slot.enabled.load(std::memory_order_acquire) ||
        !slot.ready.load(std::memory_order_acquire) ||
        (assetMode && !slot.assetMapped.load(std::memory_order_acquire)) ||
        bound != slot.fromIb.load(std::memory_order_acquire)) continue;
    uintptr_t replacement = slot.ib.load(std::memory_order_acquire);
    const bool index32 = slot.index32.load(std::memory_order_acquire);
    g_ownIbBytes.store(slot.ibBytes.load(std::memory_order_acquire), std::memory_order_release);
    g_ownIbFormat.store(index32 ? 42u : 57u, std::memory_order_release);
    const uintptr_t view = EnsureMeshIbView(slot.ibView, replacement, static_cast<uintptr_t>(bound));
    if (view != 0) replacement = view;
    const uint64_t value = replacement;
    std::memcpy(payload + 1, &value, sizeof(value));
    slot.swappedIb.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  return false;
}

bool MeshModAssetNeedsMapping(uint32_t assetHash) {
  for (const MeshMod* slotPtr : *GetMeshSnapshot()) {
    const MeshMod& slot = *slotPtr;
    if (slot.configured.load(std::memory_order_acquire) &&
        slot.assetHash.load(std::memory_order_acquire) == assetHash &&
        !slot.assetMapped.load(std::memory_order_acquire)) return true;
  }
  return false;
}

void AppendMeshModModelHashes(std::vector<uint32_t>& hashes) {
  for (const MeshMod* slotPtr : *GetMeshSnapshot()) {
    const MeshMod& slot = *slotPtr;
    const uint32_t hash = slot.assetHash.load(std::memory_order_acquire);
    if (hash != 0 && slot.configured.load(std::memory_order_acquire) &&
        slot.enabled.load(std::memory_order_acquire)) {
      hashes.push_back(hash);
    }
  }
}

void AppendPendingMeshModModelHashes(std::vector<uint32_t>& hashes) {
  const uint64_t now = GetTickCount64();
  for (MeshMod* slotPtr : *GetMeshSnapshot()) {
    MeshMod& slot = *slotPtr;
    const uint32_t hash = slot.assetHash.load(std::memory_order_acquire);
    if (hash == 0 || !slot.configured.load(std::memory_order_acquire) ||
        !slot.enabled.load(std::memory_order_acquire) ||
        slot.assetMapped.load(std::memory_order_acquire) ||
        slot.nextAssetLookup.load(std::memory_order_acquire) > now) continue;
    slot.nextAssetLookup.store(now + 5000, std::memory_order_release);
    hashes.push_back(hash);
  }
}

void ApplyMeshModAssetMapping(uint32_t assetHash, const MeshAssetPart* parts, uint32_t partCount) {
  for (MeshMod* slotPtr : *GetMeshSnapshot()) {
    MeshMod& slot = *slotPtr;
    if (slot.assetHash.load(std::memory_order_acquire) == assetHash) {
      slot.assetMapped.store(false, std::memory_order_release);
      if (parts == nullptr) {
        slot.fromVb.store(0, std::memory_order_release);
        slot.fromIb.store(0, std::memory_order_release);
      }
    }
  }
  if (parts == nullptr) return;

  for (uint32_t i = 0; i < partCount; ++i) {
    const MeshAssetPart& part = parts[i];
    if (part.indexCount == 0) continue;
    for (MeshMod* slotPtr : *GetMeshSnapshot()) {
      MeshMod& slot = *slotPtr;
      if (!slot.configured.load(std::memory_order_acquire) ||
          slot.assetHash.load(std::memory_order_acquire) != assetHash ||
          slot.assetPart.load(std::memory_order_acquire) != part.index) continue;
      const bool hide = slot.hide.load(std::memory_order_acquire);
      if (!hide && (part.vb[1] != 0 || part.vb[2] != 0)) {
        _MESSAGE("%s: model map 0x%08X part %u uses multiple vertex streams; automatic binding "
                 "is not enabled for %s", kPluginName, assetHash, part.index, slot.key.c_str());
        continue;
      }
      if (!hide && slot.ready.load(std::memory_order_acquire) &&
          slot.stride.load(std::memory_order_acquire) != part.stride) {
        _MESSAGE("%s: model map 0x%08X part %u stride mismatch: mod=%u original=%u", kPluginName,
                 assetHash, part.index, slot.stride.load(std::memory_order_acquire), part.stride);
        continue;
      }

      bool shared = false;
      if (!hide) {
        for (const Row& row : g_rows) {
          if (row.state.load(std::memory_order_acquire) != kRowReady) continue;
          if (row.vb[0] != part.vb[0] && row.ib != part.ib) continue;
          const bool exact = row.vb[0] == part.vb[0] && row.ib == part.ib &&
                             row.count == part.indexCount && row.start == part.indexStart &&
                             row.stride == part.stride;
          if (!exact) {
            shared = true;
            break;
          }
        }
      }
      if (!hide && shared) {
        _MESSAGE("%s: model map 0x%08X part %u rejected: its VB or IB is shared with another "
                 "draw range", kPluginName, assetHash, part.index);
        continue;
      }

      slot.fromCount.store(part.indexCount, std::memory_order_release);
      slot.fromStride.store(part.stride, std::memory_order_release);
      slot.fromStart.store(part.indexStart, std::memory_order_release);
      slot.fromVb.store(part.vb[0], std::memory_order_release);
      slot.fromIb.store(part.ib, std::memory_order_release);
      slot.assetMapped.store(true, std::memory_order_release);
      _MESSAGE("%s: model map 0x%08X part %u -> vb=0x%llX ib=0x%llX count=%u start=%u "
               "stride=%u vertices=%u | %s", kPluginName, assetHash, part.index,
               static_cast<unsigned long long>(part.vb[0]),
               static_cast<unsigned long long>(part.ib), part.indexCount, part.indexStart,
               part.stride, part.vertexCount, slot.key.c_str());
    }
  }
}

std::filesystem::path FindMeshModTexture(uint32_t assetHash) {
  for (const auto& slot : g_textures) {
    if (slot.configured.load(std::memory_order_acquire) &&
        slot.enabled.load(std::memory_order_acquire) &&
        slot.hash.load(std::memory_order_acquire) == assetHash) return slot.path;
  }
  return {};
}

void AppendMeshModTextureHashes(std::vector<uint32_t>& hashes) {
  for (const auto& slot : g_textures) {
    if (slot.configured.load(std::memory_order_acquire) &&
        slot.enabled.load(std::memory_order_acquire)) {
      hashes.push_back(slot.hash.load(std::memory_order_acquire));
    }
  }
}

bool MeshModTextureNeedsApply(uint32_t assetHash, uintptr_t texture, uint64_t signature) {
  bool found = false;
  for (const auto& slot : g_textures) {
    if (!slot.configured.load(std::memory_order_acquire) ||
        !slot.enabled.load(std::memory_order_acquire) ||
        slot.hash.load(std::memory_order_acquire) != assetHash) continue;
    found = true;
    if (slot.appliedStamp.load(std::memory_order_acquire) !=
            slot.stamp.load(std::memory_order_acquire) ||
        slot.appliedTexture.load(std::memory_order_acquire) != texture ||
        slot.appliedSignature.load(std::memory_order_acquire) != signature) {
      return true;
    }
  }
  return !found;
}

void MarkMeshModTextureApplied(uint32_t assetHash, uintptr_t texture, uint64_t signature) {
  for (auto& slot : g_textures) {
    if (slot.configured.load(std::memory_order_acquire) &&
        slot.hash.load(std::memory_order_acquire) == assetHash) {
      slot.appliedTexture.store(texture, std::memory_order_release);
      slot.appliedSignature.store(signature, std::memory_order_release);
      slot.appliedStamp.store(slot.stamp.load(std::memory_order_acquire), std::memory_order_release);
    }
  }
}

void LogMeshMods() {
  _MESSAGE("%s: Mesh_Mods active: %u mesh parts, %u textures", kPluginName,
           g_meshConfigured.load(std::memory_order_acquire),
           g_textureConfigured.load(std::memory_order_acquire));
  for (const MeshMod* slotPtr : *GetMeshSnapshot()) {
    const MeshMod& slot = *slotPtr;
    if (!slot.configured.load(std::memory_order_acquire)) continue;
    _MESSAGE("%s: mesh mod %s enabled=%d ready=%d hide=%d Model=0x%08X Part=%u mapped=%d "
             "Source=%u:%u:%u -> %u indices, candidates=%llu matched=%llu draws=%llu "
             "vb=%llu ib=%llu", kPluginName, slot.key.c_str(),
             slot.enabled.load(std::memory_order_acquire) ? 1 : 0,
             slot.ready.load(std::memory_order_acquire) ? 1 : 0,
             slot.hide.load(std::memory_order_acquire) ? 1 : 0,
             slot.assetHash.load(std::memory_order_acquire),
             slot.assetPart.load(std::memory_order_acquire),
             slot.assetMapped.load(std::memory_order_acquire) ? 1 : 0,
             slot.fromCount.load(std::memory_order_acquire),
             slot.fromStride.load(std::memory_order_acquire),
             slot.fromStart.load(std::memory_order_acquire),
             slot.indexCount.load(std::memory_order_acquire),
             static_cast<unsigned long long>(slot.candidateDraws.load(std::memory_order_acquire)),
             static_cast<unsigned long long>(slot.matchedDraws.load(std::memory_order_acquire)),
             static_cast<unsigned long long>(slot.swappedDraws.load(std::memory_order_acquire)),
             static_cast<unsigned long long>(slot.swappedVb.load(std::memory_order_acquire)),
             static_cast<unsigned long long>(slot.swappedIb.load(std::memory_order_acquire)));
  }
}

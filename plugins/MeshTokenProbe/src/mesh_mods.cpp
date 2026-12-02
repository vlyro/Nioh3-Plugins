#include "mesh_mods.h"

#include <algorithm>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>

#include "asset_index.h"
#include "g1m_mesh.h"
#include "ktgl_views.h"
#include "own_mesh.h"

#ifdef NIOH3_MOD_LOADER
#include "geometry_signature.h"
#include "migoto_config.h"
#endif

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
  std::atomic<uint64_t> rejectedStamp{0};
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
  std::atomic<uint64_t> fromVbHash{0};
  std::atomic<uint64_t> fromIbHash{0};
  std::atomic<uint32_t> fromVbFirst{0};
  std::atomic<uint32_t> fromVbVertexCount{0};
  std::atomic<bool> identityVerified{false};
  std::atomic<bool> hashPending{false};
  std::atomic<uintptr_t> hashedVb{0};
  std::atomic<uintptr_t> hashedIb{0};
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
std::mutex g_meshPollMutex;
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

uint64_t ParseHash64(const std::string& text) {
  try {
    const auto value = std::stoull(text, nullptr, 0);
    return value;
  } catch (...) {
    return 0;
  }
}

bool ParseMatch(const std::string& text, uint32_t& count, uint32_t& stride, uint32_t& start,
                uint64_t& vbHash, uint64_t& ibHash, uint32_t& vbFirst, uint32_t& vbVertexCount) {
  count = 0;
  stride = 0;
  start = 0;
  vbHash = 0;
  ibHash = 0;
  vbFirst = 0;
  vbVertexCount = 0;
  std::vector<std::string> fields;
  size_t begin = 0;
  while (begin <= text.size()) {
    const size_t colon = text.find(':', begin);
    fields.push_back(text.substr(begin, colon == std::string::npos ? colon : colon - begin));
    if (colon == std::string::npos) break;
    begin = colon + 1;
  }
  if (fields.size() == 4 || fields.size() == 6 || fields.size() > 7) return false;
  count = ParseHash(fields[0]);
  stride = fields.size() > 1 ? ParseHash(fields[1]) : 0;
  start = fields.size() > 2 ? ParseHash(fields[2]) : 0;
  if (fields.size() >= 5) {
    vbHash = ParseHash64(fields[3]);
    ibHash = ParseHash64(fields[4]);
    if (fields.size() == 7) {
      vbFirst = ParseHash(fields[5]);
      vbVertexCount = ParseHash(fields[6]);
    }
    if (vbHash == 0 || ibHash == 0 || (fields.size() == 7 && vbVertexCount == 0)) return false;
  }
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
  slot.fromVbHash.store(0, std::memory_order_release);
  slot.fromIbHash.store(0, std::memory_order_release);
  slot.fromVbFirst.store(0, std::memory_order_release);
  slot.fromVbVertexCount.store(0, std::memory_order_release);
  slot.identityVerified.store(false, std::memory_order_release);
  slot.hashPending.store(false, std::memory_order_release);
  slot.hashedVb.store(0, std::memory_order_release);
  slot.hashedIb.store(0, std::memory_order_release);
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
  if (slot->key != key || slot->packageRoot != packageRoot || slot->packed != packed ||
      slot->hash.load(std::memory_order_acquire) != hash) {
    slot->configured.store(false, std::memory_order_release);
    slot->path = path;
    slot->packageRoot = packageRoot;
    slot->key = key;
    slot->packed = packed;
    slot->hash.store(hash, std::memory_order_release);
    slot->appliedStamp.store(0, std::memory_order_release);
    slot->appliedTexture.store(0, std::memory_order_release);
    slot->appliedSignature.store(0, std::memory_order_release);
    slot->rejectedStamp.store(0, std::memory_order_release);
    slot->lastAttempt.store(0, std::memory_order_release);
  }
  const uint64_t stamp = FileStamp(path);
  if (slot->stamp.load(std::memory_order_acquire) != stamp) {
    slot->rejectedStamp.store(0, std::memory_order_release);
  }
  slot->stamp.store(stamp, std::memory_order_release);
  slot->enabled.store(enabled, std::memory_order_release);
  slot->seen.store(true, std::memory_order_release);
  slot->configured.store(true, std::memory_order_release);
}

void ConfigureMeshSlot(const MeshModBufferRegistration& registration) {
  MeshMod* slot = FindMeshSlot(registration.key);
  if (slot == nullptr) return;

  const bool matchChanged = registration.assetHash == 0 &&
                            (slot->fromCount.load() != registration.fromCount ||
                             slot->fromStride.load() != registration.fromStride ||
                             slot->fromStart.load() != registration.fromStart ||
                             slot->fromVbHash.load() != registration.fromVbHash ||
                             slot->fromIbHash.load() != registration.fromIbHash ||
                             slot->fromVbFirst.load() != registration.fromVbFirst ||
                             slot->fromVbVertexCount.load() != registration.fromVbVertexCount);
  const bool changed = slot->key != registration.key ||
                       slot->packageRoot != registration.packageRoot ||
                       slot->fmtPath != registration.fmtPath || slot->vbPath != registration.vbPath ||
                       slot->ibPath != registration.ibPath ||
                       slot->assetHash.load() != registration.assetHash ||
                       slot->assetPart.load() != registration.assetPart ||
                       slot->hide.load() != registration.hide || matchChanged;
  if (changed) {
    slot->configured.store(false, std::memory_order_release);
    ResetMeshRuntime(*slot);
    slot->key = registration.key;
    slot->packageRoot = registration.packageRoot;
    slot->fmtPath = registration.fmtPath;
    slot->vbPath = registration.vbPath;
    slot->ibPath = registration.ibPath;
    slot->g1mPath.clear();
    slot->g1m.reset();
    slot->assetHash.store(registration.assetHash, std::memory_order_release);
    slot->assetPart.store(registration.assetPart, std::memory_order_release);
    slot->fromCount.store(registration.fromCount, std::memory_order_release);
    slot->fromStride.store(registration.fromStride, std::memory_order_release);
    slot->fromStart.store(registration.fromStart, std::memory_order_release);
    slot->fromVbHash.store(registration.fromVbHash, std::memory_order_release);
    slot->fromIbHash.store(registration.fromIbHash, std::memory_order_release);
    slot->fromVbFirst.store(registration.fromVbFirst, std::memory_order_release);
    slot->fromVbVertexCount.store(registration.fromVbVertexCount, std::memory_order_release);
    slot->hide.store(registration.hide, std::memory_order_release);
  }
  slot->stamp.store(MeshStamp(registration.fmtPath, registration.vbPath, registration.ibPath),
                    std::memory_order_release);
  slot->enabled.store(registration.enabled, std::memory_order_release);
  slot->seen.store(true, std::memory_order_release);
  slot->configured.store(true, std::memory_order_release);
}

void ConfigureMesh(const std::filesystem::path& ini, const std::string& part, bool enabled) {
  const std::string section = "Part" + part;
  const std::string match = ReadIni(ini, section.c_str(), "Match");
  MeshModBufferRegistration registration;
  registration.enabled = enabled;
  const bool hasMatch = ParseMatch(match, registration.fromCount, registration.fromStride,
                                   registration.fromStart, registration.fromVbHash,
                                   registration.fromIbHash, registration.fromVbFirst,
                                   registration.fromVbVertexCount);
  const std::string packageModel = ReadIni(ini, "MeshMod", "Model");
  registration.assetHash =
      ParseHash(ReadIni(ini, section.c_str(), "Model", packageModel.c_str()));
  if (!hasMatch && registration.assetHash == 0) return;

  try {
    const std::string value = ReadIni(ini, section.c_str(), "Submesh", part.c_str());
    const auto parsed = std::stoul(value, nullptr, 10);
    if (parsed <= std::numeric_limits<uint32_t>::max()) {
      registration.assetPart = static_cast<uint32_t>(parsed);
    }
  } catch (...) {
    if (registration.assetHash != 0) return;
  }

  registration.packageRoot = ini.parent_path();
  const std::string defaultBase = "mesh/" + part;
  registration.fmtPath = registration.packageRoot /
                         ReadIni(ini, section.c_str(), "Format", (defaultBase + ".fmt").c_str());
  registration.vbPath = registration.packageRoot /
                        ReadIni(ini, section.c_str(), "VertexBuffer", (defaultBase + ".vb").c_str());
  registration.ibPath = registration.packageRoot /
                        ReadIni(ini, section.c_str(), "IndexBuffer", (defaultBase + ".ib").c_str());
  registration.key = ini.string() + "|" + part;
  ConfigureMeshSlot(registration);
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
  const std::filesystem::path packageRoot = ModPackageRoot(path);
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

  const std::filesystem::path packageRoot = ModPackageRoot(path);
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
    if (entry.is_regular_file(error) && entry.path().extension() == ".g1m") {
      ConfigureG1mFile(entry.path(), PackageEnabled(ModPackageRoot(entry.path())));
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
  const std::filesystem::path packageRoot = ModPackageRoot(path);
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
    if (entry.is_regular_file(error)) {
      const std::string extension = entry.path().extension().string();
      if (extension == ".g1t" || extension == ".g1ts") {
        ConfigureG1tFile(entry.path(), PackageEnabled(ModPackageRoot(entry.path())));
      }
    }
    iterator.increment(error);
  }
}

void ScanMeshMods() {
  for (auto& slot : g_textures) slot.seen.store(false, std::memory_order_release);
  for (auto& slot : g_meshStorage) slot.seen.store(false, std::memory_order_release);

  const std::filesystem::path root = PluginDirectory().parent_path() / kModsDirectory;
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
#ifdef NIOH3_MOD_LOADER
  ScanMigotoMods(root);
#endif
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

#ifdef NIOH3_MOD_LOADER
struct GeometryCandidate {
  uintptr_t vb = 0;
  uintptr_t ib = 0;
  uint32_t count = 0;
  uint32_t stride = 0;
  uint32_t start = 0;
  uint32_t firstVertex = 0;
  uint32_t vertexCount = 0;
};

bool NeedsMeshSignature(const MeshMod& slot) {
  return slot.configured.load(std::memory_order_acquire) &&
         slot.enabled.load(std::memory_order_acquire) &&
         slot.assetHash.load(std::memory_order_acquire) == 0 &&
         slot.fromVbHash.load(std::memory_order_acquire) != 0 &&
         slot.fromIbHash.load(std::memory_order_acquire) != 0 &&
         slot.hashPending.load(std::memory_order_acquire) &&
         !slot.identityVerified.load(std::memory_order_acquire);
}

void VerifyMeshSignatures() {
  const auto snapshot = GetMeshSnapshot();
  bool anyPending = false;
  for (const MeshMod* slot : *snapshot) anyPending = anyPending || NeedsMeshSignature(*slot);
  if (!anyPending) return;

  const uint64_t now = GetTickCount64();
  std::vector<GeometryCandidate> candidates;
  for (const Row& row : g_rows) {
    if (row.state.load(std::memory_order_acquire) != kRowReady || row.kind != 1 ||
        row.vb[0] == 0 || row.ib == 0 ||
        row.lastSeen.load(std::memory_order_acquire) + 2000 < now) {
      continue;
    }
    for (const MeshMod* slot : *snapshot) {
      if (!NeedsMeshSignature(*slot) ||
          row.count != slot->fromCount.load(std::memory_order_acquire) ||
          row.stride != slot->fromStride.load(std::memory_order_acquire) ||
          row.start != slot->fromStart.load(std::memory_order_acquire)) {
        continue;
      }
      const GeometryCandidate candidate{row.vb[0], row.ib, row.count, row.stride, row.start,
                                        slot->fromVbFirst.load(std::memory_order_acquire),
                                        slot->fromVbVertexCount.load(std::memory_order_acquire)};
      if (std::find_if(candidates.begin(), candidates.end(), [&](const GeometryCandidate& other) {
            return other.vb == candidate.vb && other.ib == candidate.ib &&
                   other.count == candidate.count && other.stride == candidate.stride &&
                   other.start == candidate.start && other.firstVertex == candidate.firstVertex &&
                   other.vertexCount == candidate.vertexCount;
          }) == candidates.end()) {
        candidates.push_back(candidate);
      }
    }
  }

  for (const GeometryCandidate& candidate : candidates) {
    uint64_t vbHash = 0;
    uint64_t ibHash = 0;
    std::string error;
    if (!ReadGeometrySignatures(candidate.vb, candidate.ib, candidate.count, candidate.stride,
                                candidate.start, candidate.firstVertex, candidate.vertexCount, vbHash,
                                ibHash, error)) {
      _MESSAGE("%s: mesh signature readback pending: vb=0x%llX ib=0x%llX count=%u start=%u | %s",
               kPluginName, static_cast<unsigned long long>(candidate.vb),
               static_cast<unsigned long long>(candidate.ib), candidate.count, candidate.start,
               error.c_str());
      continue;
    }
    for (MeshMod* slot : *snapshot) {
      if (!NeedsMeshSignature(*slot) ||
          candidate.count != slot->fromCount.load(std::memory_order_acquire) ||
          candidate.stride != slot->fromStride.load(std::memory_order_acquire) ||
          candidate.start != slot->fromStart.load(std::memory_order_acquire) ||
          candidate.firstVertex != slot->fromVbFirst.load(std::memory_order_acquire) ||
          candidate.vertexCount != slot->fromVbVertexCount.load(std::memory_order_acquire) ||
          vbHash != slot->fromVbHash.load(std::memory_order_acquire) ||
          ibHash != slot->fromIbHash.load(std::memory_order_acquire)) {
        continue;
      }
      slot->fromVb.store(candidate.vb, std::memory_order_release);
      slot->fromIb.store(candidate.ib, std::memory_order_release);
      slot->hashedVb.store(candidate.vb, std::memory_order_release);
      slot->hashedIb.store(candidate.ib, std::memory_order_release);
      slot->identityVerified.store(true, std::memory_order_release);
      slot->hashPending.store(false, std::memory_order_release);
      _MESSAGE("%s: mesh signature verified: %s | vb=0x%016llX ib=0x%016llX | "
               "source vb=0x%llX ib=0x%llX count=%u start=%u vertices=%u+%u",
               kPluginName, slot->key.c_str(), static_cast<unsigned long long>(vbHash),
               static_cast<unsigned long long>(ibHash),
               static_cast<unsigned long long>(candidate.vb),
               static_cast<unsigned long long>(candidate.ib), candidate.count, candidate.start,
               candidate.firstVertex, candidate.vertexCount);
    }
  }
  if (!candidates.empty()) {
    for (const MeshMod* slot : *snapshot) {
      if (NeedsMeshSignature(*slot)) {
        _MESSAGE("%s: mesh signature pending: %s | checked %zu active candidate(s), no match; "
                 "original rendering is preserved", kPluginName, slot->key.c_str(), candidates.size());
      }
    }
  }
}
#endif

}  // namespace

void RegisterMeshModBuffers(const MeshModBufferRegistration& registration) {
  if (!registration.key.empty()) ConfigureMeshSlot(registration);
}

void RegisterMeshModTexture(const std::filesystem::path& path, uint32_t hash, bool enabled,
                            const std::filesystem::path& packageRoot, bool packed) {
  if (hash != 0) ConfigureTexture(path, hash, enabled, packageRoot, packed);
}

void InitializeMeshMods() {
  ScanMeshMods();
  _MESSAGE("%s: %s scan: %u mesh parts, %u textures", kPluginName, kModsDirectory,
           g_meshConfigured.load(std::memory_order_acquire),
           g_textureConfigured.load(std::memory_order_acquire));
}

void PollMeshMods(bool force) {
  std::lock_guard lock(g_meshPollMutex);
  static uint64_t nextScan = 0;
  static uint64_t nextVerification = 0;
  const uint64_t now = GetTickCount64();
  if (force) {
    for (auto& slot : g_meshStorage) {
      if (!slot.configured.load(std::memory_order_acquire) ||
          slot.assetHash.load(std::memory_order_acquire) != 0 ||
          slot.fromVbHash.load(std::memory_order_acquire) == 0 ||
          slot.fromIbHash.load(std::memory_order_acquire) == 0) {
        continue;
      }
      slot.identityVerified.store(false, std::memory_order_release);
      slot.hashPending.store(false, std::memory_order_release);
      slot.fromVb.store(0, std::memory_order_release);
      slot.fromIb.store(0, std::memory_order_release);
      slot.hashedVb.store(0, std::memory_order_release);
      slot.hashedIb.store(0, std::memory_order_release);
    }
  }
  if (force || now >= nextScan) {
    ScanMeshMods();
    nextScan = now + 5000;
  }
  for (auto& slot : g_meshStorage) BuildMesh(slot);
#ifdef NIOH3_MOD_LOADER
  if (force || now >= nextVerification) {
    VerifyMeshSignatures();
    nextVerification = GetTickCount64() + 2000;
  }
#endif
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
    const bool signatureMode = !assetMode &&
                               slot.fromVbHash.load(std::memory_order_acquire) != 0 &&
                               slot.fromIbHash.load(std::memory_order_acquire) != 0;
    if (signatureMode) {
      if (!slot.identityVerified.load(std::memory_order_acquire)) {
        if (!slot.hashPending.load(std::memory_order_acquire)) {
          slot.fromVb.store(sample.vb0, std::memory_order_release);
          slot.fromIb.store(sample.ib, std::memory_order_release);
          slot.hashPending.store(true, std::memory_order_release);
        }
        continue;
      }
      if (start != fromStart) continue;
    }

    if (hide) {
      if (assetMode) {
        if (sample.vb0 != slot.fromVb.load(std::memory_order_acquire) ||
            sample.ib != slot.fromIb.load(std::memory_order_acquire) || start != fromStart) continue;
      } else if (fromStart != 0 && start != fromStart) {
        continue;
      }
      slot.matchedDraws.fetch_add(1, std::memory_order_relaxed);
      payload[4] = 0;
      slot.swappedDraws.fetch_add(1, std::memory_order_relaxed);
      return true;
    }

    const uintptr_t ownVb = slot.vb.load(std::memory_order_acquire);
    const uintptr_t ownVbView = slot.vbView.view.load(std::memory_order_acquire);
    const uintptr_t ownIb = slot.ib.load(std::memory_order_acquire);
    const uintptr_t ownIbView = slot.ibView.view.load(std::memory_order_acquire);
    if (assetMode || signatureMode) {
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
    const bool signatureMode = !assetMode &&
                               slot.fromVbHash.load(std::memory_order_acquire) != 0 &&
                               slot.fromIbHash.load(std::memory_order_acquire) != 0;
    if (!slot.configured.load(std::memory_order_acquire) ||
        !slot.enabled.load(std::memory_order_acquire) ||
        !slot.ready.load(std::memory_order_acquire) ||
        (assetMode && !slot.assetMapped.load(std::memory_order_acquire)) ||
        (signatureMode &&
         (!slot.identityVerified.load(std::memory_order_acquire) ||
          bound != slot.hashedVb.load(std::memory_order_acquire))) ||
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
    const bool signatureMode = !assetMode &&
                               slot.fromVbHash.load(std::memory_order_acquire) != 0 &&
                               slot.fromIbHash.load(std::memory_order_acquire) != 0;
    if (!slot.configured.load(std::memory_order_acquire) ||
        !slot.enabled.load(std::memory_order_acquire) ||
        !slot.ready.load(std::memory_order_acquire) ||
        (assetMode && !slot.assetMapped.load(std::memory_order_acquire)) ||
        (signatureMode &&
         (!slot.identityVerified.load(std::memory_order_acquire) ||
          bound != slot.hashedIb.load(std::memory_order_acquire))) ||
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
      const Row* sharedRow = nullptr;
      const ULONGLONG now = GetTickCount64();
      if (!hide) {
        for (const Row& row : g_rows) {
          if (row.state.load(std::memory_order_acquire) != kRowReady ||
              row.lastSeen.load(std::memory_order_acquire) + 2000 < now) continue;
          if (row.vb[0] != part.vb[0] && row.ib != part.ib) continue;
          const bool exact = row.vb[0] == part.vb[0] && row.ib == part.ib &&
                             row.count == part.indexCount && row.start == part.indexStart &&
                             row.stride == part.stride;
          if (!exact) {
            shared = true;
            sharedRow = &row;
            break;
          }
        }
      }
      if (!hide && shared) {
        _MESSAGE("%s: model map 0x%08X part %u rejected: shared with active draw count=%u "
                 "start=%u stride=%u age=%llu ms", kPluginName, assetHash, part.index,
                 sharedRow->count, sharedRow->start, sharedRow->stride,
                 static_cast<unsigned long long>(
                     now - sharedRow->lastSeen.load(std::memory_order_acquire)));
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
  const std::filesystem::path appliedPath = FindMeshModTexture(assetHash);
  if (appliedPath.empty()) return true;
  for (const auto& slot : g_textures) {
    if (!slot.configured.load(std::memory_order_acquire) ||
        !slot.enabled.load(std::memory_order_acquire) || slot.path != appliedPath) continue;
    const uint64_t rejected = slot.rejectedStamp.load(std::memory_order_acquire);
    if (rejected != 0 && rejected == slot.stamp.load(std::memory_order_acquire)) return false;
    return slot.appliedStamp.load(std::memory_order_acquire) !=
               slot.stamp.load(std::memory_order_acquire) ||
           slot.appliedTexture.load(std::memory_order_acquire) != texture ||
           slot.appliedSignature.load(std::memory_order_acquire) != signature;
  }
  return false;
}

void MarkMeshModTextureApplied(uint32_t assetHash, uintptr_t texture, uint64_t signature) {
  const std::filesystem::path appliedPath = FindMeshModTexture(assetHash);
  for (auto& slot : g_textures) {
    if (slot.configured.load(std::memory_order_acquire) && slot.path == appliedPath) {
      slot.appliedTexture.store(texture, std::memory_order_release);
      slot.appliedSignature.store(signature, std::memory_order_release);
      slot.appliedStamp.store(slot.stamp.load(std::memory_order_acquire), std::memory_order_release);
      slot.rejectedStamp.store(0, std::memory_order_release);
      return;
    }
  }
}

void MarkMeshModTextureRejected(uint32_t assetHash) {
  const std::filesystem::path appliedPath = FindMeshModTexture(assetHash);
  if (appliedPath.empty()) return;
  for (auto& slot : g_textures) {
    if (!slot.configured.load(std::memory_order_acquire) ||
        !slot.enabled.load(std::memory_order_acquire) || slot.path != appliedPath) continue;
    const uint64_t stamp = slot.stamp.load(std::memory_order_acquire);
    if (stamp != 0) slot.rejectedStamp.store(stamp, std::memory_order_release);
    return;
  }
}

void LogMeshMods() {
  _MESSAGE("%s: %s active: %u mesh parts, %u textures", kPluginName, kModsDirectory,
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

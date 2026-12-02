#include "migoto_config.h"

#include <fstream>
#include <iterator>

#include "mesh_mods.h"
#include "migoto_parser.h"
#include "plugin.h"

namespace {

void RegisterMigotoIni(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) return;
  const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
  MigotoModDefinition definition;
  std::string error;
  if (!ParseMigotoIniText(text, path.parent_path(), path.string(), definition, error)) {
    _MESSAGE("%s: 3DMigoto config failed: %s | %s", kPluginName, path.string().c_str(), error.c_str());
    return;
  }
  if (!definition.recognized) return;
  for (const std::string& warning : definition.warnings) {
    _MESSAGE("%s: 3DMigoto config warning: %s", kPluginName, warning.c_str());
  }
  for (const MigotoMeshDefinition& mesh : definition.meshes) {
    MeshModBufferRegistration registration;
    registration.key = mesh.key;
    registration.packageRoot = path.parent_path();
    registration.fmtPath = mesh.fmt;
    registration.vbPath = mesh.vb;
    registration.ibPath = mesh.ib;
    registration.assetHash = mesh.model;
    registration.assetPart = mesh.part;
    registration.fromCount = mesh.count;
    registration.fromStride = mesh.stride;
    registration.fromStart = mesh.start;
    registration.fromVbHash = mesh.vbHash;
    registration.fromIbHash = mesh.ibHash;
    registration.fromVbFirst = mesh.vbFirst;
    registration.fromVbVertexCount = mesh.vbVertexCount;
    registration.enabled = definition.enabled;
    registration.hide = mesh.hide;
    RegisterMeshModBuffers(registration);
  }
  for (const MigotoTextureDefinition& texture : definition.textures) {
    RegisterMeshModTexture(texture.path, texture.asset, definition.enabled, path.parent_path(),
                           texture.packed);
  }
  _MESSAGE("%s: 3DMigoto config: %s | %zu mesh part(s), %zu texture(s), enabled=%d", kPluginName,
           path.string().c_str(), definition.meshes.size(), definition.textures.size(),
           definition.enabled ? 1 : 0);
}

}  // namespace

void ScanMigotoMods(const std::filesystem::path& root) {
  std::error_code error;
  if (!std::filesystem::exists(root, error)) return;
  std::filesystem::recursive_directory_iterator iterator(root, error);
  const std::filesystem::recursive_directory_iterator end;
  while (!error && iterator != end) {
    const auto& entry = *iterator;
    if (entry.is_directory(error) && iterator.depth() >= 3) iterator.disable_recursion_pending();
    if (entry.is_regular_file(error) && entry.path().extension() == ".ini") {
      RegisterMigotoIni(entry.path());
    }
    iterator.increment(error);
  }
  if (error) _MESSAGE("%s: mod scan failed: %s", kPluginName, error.message().c_str());
}

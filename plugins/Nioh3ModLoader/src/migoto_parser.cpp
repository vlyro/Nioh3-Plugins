#include "migoto_parser.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <map>

namespace {

struct IniEntry {
  std::string key;
  std::string value;
};

struct IniSection {
  std::string name;
  std::vector<IniEntry> entries;
};

struct Resource {
  std::filesystem::path filename;
  uint32_t stride = 0;
  uint32_t asset = 0;
  std::string format;
  std::string type;
};

std::string Trim(std::string_view text) {
  size_t begin = 0;
  size_t end = text.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0) ++begin;
  while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) --end;
  return std::string(text.substr(begin, end - begin));
}

std::string Lower(std::string_view text) {
  std::string result(text);
  std::transform(result.begin(), result.end(), result.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return result;
}

bool StartsWith(const std::string& text, const std::string& prefix) {
  return text.size() >= prefix.size() &&
         std::equal(prefix.begin(), prefix.end(), text.begin(), [](char a, char b) {
           return std::tolower(static_cast<unsigned char>(a)) ==
                  std::tolower(static_cast<unsigned char>(b));
         });
}

std::string Get(const IniSection& section, const std::string& key, const std::string& fallback = "") {
  const std::string wanted = Lower(key);
  for (const auto& entry : section.entries) {
    if (Lower(entry.key) == wanted) return entry.value;
  }
  return fallback;
}

uint32_t ParseNumber(const std::string& text, bool bareHex = false) {
  const std::string value = Trim(text);
  if (value.empty()) return 0;
  try {
    size_t used = 0;
    const bool prefixed = value.size() > 2 && value[0] == '0' && (value[1] == 'x' || value[1] == 'X');
    const unsigned long long parsed = std::stoull(value, &used, bareHex && !prefixed ? 16 : 0);
    if (used != value.size() || parsed > std::numeric_limits<uint32_t>::max()) return 0;
    return static_cast<uint32_t>(parsed);
  } catch (...) {
    return 0;
  }
}

uint64_t ParseNumber64(const std::string& text, bool bareHex = false) {
  const std::string value = Trim(text);
  if (value.empty()) return 0;
  try {
    size_t used = 0;
    const bool prefixed = value.size() > 2 && value[0] == '0' && (value[1] == 'x' || value[1] == 'X');
    const unsigned long long parsed = std::stoull(value, &used, bareHex && !prefixed ? 16 : 0);
    return used == value.size() ? parsed : 0;
  } catch (...) {
    return 0;
  }
}

bool ParseBool(const std::string& text, bool fallback) {
  const std::string value = Lower(Trim(text));
  if (value == "1" || value == "true" || value == "yes" || value == "on") return true;
  if (value == "0" || value == "false" || value == "no" || value == "off") return false;
  return fallback;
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
  count = ParseNumber(fields[0]);
  stride = fields.size() > 1 ? ParseNumber(fields[1]) : 0;
  start = fields.size() > 2 ? ParseNumber(fields[2]) : 0;
  if (fields.size() >= 5) {
    vbHash = ParseNumber64(fields[3]);
    ibHash = ParseNumber64(fields[4]);
    if (fields.size() == 7) {
      vbFirst = ParseNumber(fields[5]);
      vbVertexCount = ParseNumber(fields[6]);
    }
    if (vbHash == 0 || ibHash == 0 || (fields.size() == 7 && vbVertexCount == 0)) {
      count = 0;
      stride = 0;
      start = 0;
      vbHash = 0;
      ibHash = 0;
      vbFirst = 0;
      vbVertexCount = 0;
      return false;
    }
  }
  return true;
}

std::vector<IniSection> ParseSections(std::string_view text) {
  std::vector<IniSection> sections;
  IniSection* current = nullptr;
  size_t begin = 0;
  bool firstLine = true;
  while (begin <= text.size()) {
    const size_t end = text.find_first_of("\r\n", begin);
    std::string line = Trim(text.substr(begin, end == std::string_view::npos ? text.size() - begin
                                                                           : end - begin));
    if (firstLine && line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
        static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
      line.erase(0, 3);
    }
    firstLine = false;
    if (!line.empty() && line[0] != ';' && line[0] != '#') {
      if (line.front() == '[' && line.back() == ']') {
        sections.push_back({Trim(std::string_view(line).substr(1, line.size() - 2)), {}});
        current = &sections.back();
      } else if (current != nullptr) {
        const size_t equals = line.find('=');
        if (equals != std::string::npos) {
          current->entries.push_back(
              {Trim(std::string_view(line).substr(0, equals)), Trim(std::string_view(line).substr(equals + 1))});
        }
      }
    }
    if (end == std::string_view::npos) break;
    begin = text.find_first_not_of("\r\n", end);
    if (begin == std::string_view::npos) break;
  }
  return sections;
}

std::filesystem::path ResolvePath(const std::filesystem::path& root, const std::string& filename) {
  const std::filesystem::path path(filename);
  return path.is_absolute() ? path : root / path;
}

bool IsTexture(const Resource& resource) {
  const std::string extension = Lower(resource.filename.extension().string());
  return extension == ".dds" || extension == ".g1t" || extension == ".g1ts";
}

struct OverrideBlock {
  std::string vb;
  std::string ib;
  std::string fmt;
  uint32_t part = 0;
  uint32_t count = 0;
  uint32_t stride = 0;
  uint32_t start = 0;
  uint64_t vbHash = 0;
  uint64_t ibHash = 0;
  uint32_t vbFirst = 0;
  uint32_t vbVertexCount = 0;
  bool hasPart = false;
};

}  // namespace

bool ParseMigotoIniText(std::string_view text, const std::filesystem::path& root,
                        const std::string& sourceKey, MigotoModDefinition& result,
                        std::string& error) {
  result = MigotoModDefinition{};
  error.clear();
  try {
    const std::vector<IniSection> sections = ParseSections(text);
    std::map<std::string, Resource> resources;
    for (const IniSection& section : sections) {
      if (Lower(section.name) == "meshmod") {
        result.enabled = ParseBool(Get(section, "enabled", "1"), true);
      }
      if (!StartsWith(section.name, "Resource")) continue;
      result.recognized = true;
      Resource resource;
      const std::string filename = Get(section, "filename");
      if (!filename.empty()) resource.filename = ResolvePath(root, filename);
      resource.stride = ParseNumber(Get(section, "stride"));
      resource.asset = ParseNumber(Get(section, "asset"), true);
      if (resource.asset == 0) resource.asset = ParseNumber(Get(section, "texture"), true);
      resource.format = Get(section, "format");
      resource.type = Get(section, "type");
      resources[Lower(section.name)] = std::move(resource);
    }

    for (const auto& [name, resource] : resources) {
      if (!IsTexture(resource)) continue;
      if (resource.filename.empty()) {
        result.warnings.push_back("texture resource " + name + " has no filename");
        continue;
      }
      if (resource.asset == 0) {
        result.warnings.push_back("texture resource " + name +
                                  " has no asset=0x<hash>; it was not registered");
        continue;
      }
      const std::string extension = Lower(resource.filename.extension().string());
      result.textures.push_back(
          {resource.asset, resource.filename, extension == ".g1t" || extension == ".g1ts"});
    }

    for (const IniSection& section : sections) {
      if (!StartsWith(section.name, "TextureOverride")) continue;
      result.recognized = true;
      if (!ParseBool(Get(section, "enabled", "1"), true)) continue;
      uint32_t model = ParseNumber(Get(section, "model"), true);
      if (model == 0) model = ParseNumber(Get(section, "hash"), true);
      const bool skip = Lower(Get(section, "handling")) == "skip";
      OverrideBlock current;
      uint32_t nextPart = 0;
      uint32_t blockIndex = 0;

      auto flush = [&]() {
        const bool hasGeometry = !current.vb.empty() || !current.ib.empty();
        if (!hasGeometry && !skip) return;
        const std::string label = sourceKey + "|" + section.name + "|" + std::to_string(blockIndex);
        if (!hasGeometry) {
          if (model == 0 && (current.count == 0 || current.stride == 0)) {
            result.warnings.push_back(label + " needs model= or match=count:stride for skip");
            return;
          }
          const uint32_t part = current.hasPart ? current.part : nextPart;
          nextPart = std::max(nextPart, part + 1);
          result.meshes.push_back({label, model, part, current.count, current.stride, current.start,
                                   current.vbHash, current.ibHash, current.vbFirst,
                                   current.vbVertexCount, {}, {}, {}, true});
          ++blockIndex;
          current = OverrideBlock{};
          return;
        }
        if (current.vb.empty() || current.ib.empty()) {
          result.warnings.push_back(label + " needs both vb0 and ib");
          ++blockIndex;
          current = OverrideBlock{};
          return;
        }
        const auto vb = resources.find(Lower(current.vb));
        const auto ib = resources.find(Lower(current.ib));
        if (vb == resources.end() || ib == resources.end()) {
          result.warnings.push_back(label + " references an unknown VB/IB resource");
          ++blockIndex;
          current = OverrideBlock{};
          return;
        }
        if (model == 0 && (current.count == 0 || current.stride == 0)) {
          result.warnings.push_back(label + " needs model=0x<asset> or match=count:stride[:start]");
          ++blockIndex;
          current = OverrideBlock{};
          return;
        }
        std::filesystem::path fmt;
        if (!current.fmt.empty()) fmt = ResolvePath(root, current.fmt);
        else {
          fmt = vb->second.filename;
          fmt.replace_extension(".fmt");
        }
        const uint32_t part = current.hasPart ? current.part : nextPart;
        nextPart = std::max(nextPart, part + 1);
        result.meshes.push_back({label, model, part, current.count, current.stride, current.start,
                                 current.vbHash, current.ibHash, current.vbFirst,
                                 current.vbVertexCount, fmt, vb->second.filename, ib->second.filename,
                                 false});
        ++blockIndex;
        current = OverrideBlock{};
      };

      for (const IniEntry& entry : section.entries) {
        const std::string key = Lower(entry.key);
        if (key == "vb0" || key == "vb") {
          if (!current.vb.empty() || !current.ib.empty()) flush();
          current.vb = entry.value;
        } else if (key == "ib") {
          if (!current.ib.empty()) flush();
          current.ib = entry.value;
        } else if (key == "part" || key == "submesh") {
          if (!current.vb.empty() && !current.ib.empty()) flush();
          current.part = ParseNumber(entry.value);
          current.hasPart = true;
        } else if (key == "match") {
          ParseMatch(entry.value, current.count, current.stride, current.start, current.vbHash,
                     current.ibHash, current.vbFirst, current.vbVertexCount);
        } else if (key == "match_first_index") {
          current.start = ParseNumber(entry.value);
        } else if ((key == "fmt" || key == "format") &&
                   Lower(std::filesystem::path(entry.value).extension().string()) == ".fmt") {
          current.fmt = entry.value;
        }
      }
      flush();
    }
    return true;
  } catch (const std::exception& exception) {
    error = exception.what();
    return false;
  } catch (...) {
    error = "unknown INI parser exception";
    return false;
  }
}

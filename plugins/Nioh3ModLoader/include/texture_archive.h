#pragma once

#include "dds_export.h"
#include <unordered_map>

// Used only by the export worker. The tail checksum is a lookup hint, not proof of identity.
class TextureArchive {
 public:
  explicit TextureArchive(const std::filesystem::path& package);
  size_t Size() const { return entries.size(); }
  struct Result {
    uint32_t asset = 0, missingTiles = 0;
    bool ambiguous = false;
    std::vector<uint8_t> original;
    DdsImage decoded;
    std::string Stem() const;
    bool SaveOriginal(const std::filesystem::path& root, std::string& error) const;
  };
  Result Match(const DdsImage& image);

 private:
  struct Entry {
    uint32_t asset, container, size;
    uint64_t offset;
  };
  std::filesystem::path Container(uint32_t id) const;
  std::filesystem::path root;
  std::unordered_multimap<uint32_t, Entry> entries;
  std::vector<Entry> arrayCandidates;
  std::unordered_multimap<uint32_t, Entry> arrayEntries;
  void IndexArrays();
};

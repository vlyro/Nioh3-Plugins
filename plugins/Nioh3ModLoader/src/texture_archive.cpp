#include "texture_archive.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <span>
#include <zlib.h>

namespace {
using Bytes = std::span<const uint8_t>;
constexpr size_t kTail = 256;
constexpr size_t kWindow = 65536;
constexpr size_t kMaxTexture = 128 * 1024 * 1024;

template<class T = uint32_t>
T Read(Bytes bytes, size_t pos) {
  T value{};
  if (pos <= bytes.size() && sizeof(T) <= bytes.size() - pos)
    std::memcpy(&value, bytes.data() + pos, sizeof(T));
  return value;
}

bool Load(std::ifstream& file, uint64_t offset, std::span<uint8_t> out) {
  file.clear();
  return file.seekg(offset) && file.read(reinterpret_cast<char*>(out.data()), out.size());
}

uint32_t TailKey(Bytes bytes) {
  return crc32(0, bytes.last(kTail).data(), kTail);
}

// No conversion of BC blocks.
uint32_t Format(uint8_t id) {
  constexpr uint32_t formats[] = {71, 74, 77, 80, 83, 95, 98};
  return id >= 0x59 && id <= 0x66 ? formats[(id - 0x59) % 7] : 0;
}

bool ExpandChunk(Bytes src, uint8_t* dst) {
  if (src.size() == kWindow) {
    std::memcpy(dst, src.data(), kWindow);
    return true;
  }
  if (src.size() <= 4 || src.size() > kWindow || Read(src, 0) != src.size() - 4) return false;
  uLongf written = kWindow;
  return uncompress(dst, &written, src.data() + 4, static_cast<uLong>(src.size() - 4)) == Z_OK &&
         written == kWindow;
}

// The GPU exposes three tiled levels (16 + 4 + 1 tiles per slice).
constexpr size_t kSlice = 21 * kWindow;
struct ArrayLayout {
  size_t layers, mips;
  constexpr size_t Table() const { return 92 + mips * layers * 16; }
  constexpr size_t Chunks() const { return 21 * layers; }
  constexpr size_t Header() const { return Table() + (Chunks() + 1) * 8; }
  constexpr size_t Tail() const { return layers * (mips == 9 ? 21840 : 20480); }
};
constexpr ArrayLayout kLargest{3, 9}, kSmallest{2, 5};

bool ValidArray(Bytes src, size_t size, ArrayLayout layout) {
  return (layout.layers == 2 || layout.layers == 3) && (layout.mips == 5 || layout.mips == 9) &&
         src.size() >= layout.Header() && !std::memcmp(src.data(), "GT1G6600", 8) &&
         Read(src, 8) == size && Read(src, 12) == 32 && Read(src, 16) == 1 &&
         Read(src, 20) == 10 && Read(src, 32) == 4 && src[36] == layout.mips * 16 + 3 &&
         (src[37] == 0x5d || src[37] == 0x5f) && Read<uint16_t>(src, 38) == 0xaa &&
         Read(src, 44) == 12 && Read<uint16_t>(src, 52) == layout.layers * 16 && src[54] == 3 &&
         Read(src, 56) == 0x30303030 && Read(src, 60) == layout.Header() - 56 &&
         Read(src, 68) == kWindow && Read(src, 72) == 3 && Read(src, 76) == layout.Chunks() &&
         Read(src, 80) == layout.mips - 3 && Read(src, 84) == 1 && Read(src, 88) == layout.Tail() &&
         Read(src, layout.Header() - 8) + layout.Tail() == size &&
         Read(src, layout.Header() - 4) == layout.Tail();
}

bool Decode(Bytes src, const DdsImage& image, uint32_t pitch, std::vector<uint8_t>& pixels) {
  if (src.size() < 100 || std::memcmp(src.data(), "GT1G6600", 8) || Read(src, 8) != src.size() ||
      Read(src, 12) != 32 || Read(src, 16) != 1 || Read(src, 20) != 10 || Read(src, 32) != 4 ||
      (src[36] >> 4) != image.mips || Format(src[37]) != image.format ||
      (1u << (src[38] & 15)) != image.width || (1u << (src[38] >> 4)) != image.height ||
      src[39] || Read(src, 44) != 12 || src[54] != 3 ||
      Read(src, 56) != 0x30303030 || Read(src, 68) != kWindow || Read(src, 84) != 1) return false;
  const auto kind = src[36] & 15;
  if (!((kind == 0 && Read<uint16_t>(src, 52) == 0) ||
        (kind == 3 && Read<uint16_t>(src, 52) == 0x10))) return false;
  const size_t tiled = Read(src, 72), chunks = Read(src, 76), tail = Read(src, 88);
  if (!tiled || tiled >= image.mips || Read(src, 80) != image.mips - tiled ||
      tail < kTail || tail > kWindow || chunks * kWindow + tail != image.pixels.size()) return false;
  const size_t table = 92 + image.mips * 16;
  size_t next = table + (chunks + 1) * 8;
  if (next > src.size() || Read(src, 60) != next - 56) return false;
  std::vector<uint8_t> stream(image.pixels.size());
  for (size_t i = 0; i <= chunks; ++i) {
    const size_t offset = Read(src, table + i * 8), size = Read(src, table + i * 8 + 4);
    if (offset != next || size > src.size() - next) return false;
    next += size;
    auto* dst = stream.data() + i * kWindow;
    if (i == chunks) {
      if (size != tail) return false;
      std::memcpy(dst, src.data() + offset, size);
    } else if (!ExpandChunk(src.subspan(offset, size), dst)) return false;
  }
  if (next != src.size()) return false;
  pixels.resize(stream.size());
  size_t pos = 0;
  for (size_t mip = 0; mip < tiled; ++mip) {
    const size_t row = pitch >> mip, rows = (image.height / 4) >> mip;
    if (!row || !rows || row % 1024 || rows % 64 || row * rows > stream.size() - pos) return false;
    const size_t base = pos;
    for (size_t y = 0; y < rows; y += 64)
      for (size_t x = 0; x < row; x += 1024)
        for (size_t r = 0; r < 64; ++r, pos += 1024)
          std::memcpy(pixels.data() + base + (y + r) * row + x, stream.data() + pos, 1024);
  }
  // Require independent evidence from the complete, non-tiled mip suffix.
  if (stream.size() - pos < kTail || !std::equal(stream.begin() + pos, stream.end(), image.pixels.begin() + pos) ||
      std::all_of(stream.begin() + pos, stream.end(), [](uint8_t b) { return !b; })) return false;
  std::copy(stream.begin() + pos, stream.end(), pixels.begin() + pos);
  return true;
}

bool DecodeArray(Bytes src, const DdsImage& image, std::vector<uint8_t>& pixels, uint32_t& missing) {
  const ArrayLayout layout{image.arraySize, size_t(src[36] >> 4)};
  if (!ValidArray(src, src.size(), layout) || Format(src[37]) != image.format) return false;
  const size_t slice = kSlice + layout.Tail() / layout.layers;
  pixels.resize(slice * layout.layers);
  std::array<uint8_t, kWindow> tile;
  size_t next = layout.Header();
  const size_t mip1 = 16 * layout.layers, mip2 = 20 * layout.layers;
  for (size_t i = 0; i < layout.Chunks(); ++i) {
    const size_t offset = Read(src, layout.Table() + i * 8), size = Read(src, layout.Table() + i * 8 + 4);
    if (offset != next || size > src.size() - next || !ExpandChunk(src.subspan(offset, size), tile.data()))
      return false;
    next += size;
    const size_t side = i < mip1 ? 4 : i < mip2 ? 2 : 1;
    const size_t local = i < mip1 ? i : i < mip2 ? i - mip1 : i - mip2;
    const size_t layer = local / (side * side), x = local % side, y = (local / side) % side;
    const size_t base = (i < mip1 ? 0 : i < mip2 ? 16 : 20) * kWindow;
    bool empty = true, different = false;
    for (size_t r = 0; r < 64; ++r) {
      const size_t offsetInSlice = base + ((y * 64 + r) * side + x) * 1024;
      const auto* row = image.pixels.data() + layer * kSlice + offsetInSlice;
      const auto* data = tile.data() + r * 1024;
      if (empty) empty = std::all_of(row, row + 1024, [](uint8_t b) { return !b; });
      different |= std::memcmp(row, data, 1024) != 0;
      if (different && (!empty || i >= mip2)) return false;
      std::memcpy(pixels.data() + layer * slice + offsetInSlice, data, 1024);
    }
    if (i >= mip2 && empty) return false;
    if (different) ++missing;
  }
  if (next != src.size() - layout.Tail()) return false;
  // G1TS stores the linear tail mip-major, DDS stores each layer's entire chain together.
  size_t dst = kSlice;
  for (size_t mip = 3; mip < layout.mips; ++mip) {
    const size_t blocks = 256u >> mip;
    const size_t bytes = blocks * blocks * 16;
    for (size_t layer = 0; layer < layout.layers; ++layer) {
      std::memcpy(pixels.data() + layer * slice + dst, src.data() + next, bytes);
      next += bytes;
    }
    dst += bytes;
  }
  return dst == slice && next == src.size();
}

bool Compatible(Bytes gpu, Bytes original, size_t pitch, size_t rows, uint32_t& restored) {
  for (size_t y = 0; y < rows; y += 64) {
    for (size_t x = 0; x < pitch; x += 1024) {
      bool different = false, empty = true;
      for (size_t r = 0; r < 64; ++r) {
        const size_t offset = (y + r) * pitch + x;
        const auto* row = gpu.data() + offset;
        different |= std::memcmp(row, original.data() + offset, 1024) != 0;
        if (empty) empty = std::all_of(row, row + 1024, [](uint8_t b) { return !b; });
        if (different && !empty) return false;
      }
      if (different) ++restored;
    }
  }
  return true;
}
}  // namespace

std::filesystem::path TextureArchive::Container(uint32_t id) const {
  char name[32];
  std::snprintf(name, sizeof(name), "0x%08x.fdata", id);
  return root / name;
}

TextureArchive::TextureArchive(const std::filesystem::path& package) : root(package) {
  std::ifstream rdx(root / "root.rdx", std::ios::binary), rdb(root / "root.rdb", std::ios::binary | std::ios::ate);
  if (!rdx || !rdb || rdb.tellg() < 32 || rdb.tellg() > kMaxTexture) return;
  std::vector<uint8_t> db(static_cast<size_t>(rdb.tellg()));
  if (!Load(rdb, 0, db) || std::memcmp(db.data(), "_DRK", 4)) return;
  std::unordered_map<uint16_t, uint32_t> containers;
  std::array<uint8_t, 8> record{};
  while (rdx.read(reinterpret_cast<char*>(record.data()), record.size()))
    containers[Read<uint16_t>(record, 0)] = Read(record, 4);
  std::vector<Entry> locations;
  size_t pos = 32;
  for (uint32_t i = 0; i < Read(db, 16); ++i) {
    if (pos > db.size() || db.size() - pos < 48) return;
    const size_t length = Read<uint64_t>(db, pos + 8), meta = Read<uint64_t>(db, pos + 16);
    if (length < 48 || length > db.size() - pos || meta > length - 48) return;
    const size_t end = pos + length;
    if (Read(db, pos + 40) == 0xad57ebba && (meta == 13 || meta == 17) &&
        Read<uint16_t>(db, end - meta) == 0x401) {
      // RDBExplorer's 17-byte locations store the fifth offset byte before the low DWORD.
      const uint64_t high = meta == 17 ? db[end - 15] : 0;
      const uint64_t offset = (high << 32) | Read(db, end - 11);
      const auto file = containers.find(Read<uint16_t>(db, end - 3));
      const uint64_t size = Read<uint64_t>(db, pos + 24);
      if (file != containers.end() && size >= kTail && size <= kMaxTexture && Read(db, end - 7) == size + 88)
        locations.push_back({Read(db, pos + 36), file->second, static_cast<uint32_t>(size), offset + 88});
    }
    pos = (end + 3) & ~size_t{3};
  }
  std::sort(locations.begin(), locations.end(), [](const Entry& a, const Entry& b) {
    return a.container == b.container ? a.offset < b.offset : a.container < b.container;
  });
  std::ifstream file;
  uint32_t current = 0;
  for (const auto& e : locations) {
    if (!file.is_open() || current != e.container) {
      current = e.container;
      file = std::ifstream(Container(current), std::ios::binary);
    }
    std::array<uint8_t, kTail> tail;
    if (!file || !Load(file, e.offset + e.size - kTail, tail)) {
      entries.clear();  // An incomplete index cannot establish uniqueness.
      return;
    }
    entries.emplace(TailKey(tail), e);
    if (e.size >= kSmallest.Header() + kSmallest.Tail() &&
        e.size <= kLargest.Header() + kLargest.Chunks() * kWindow + kLargest.Tail())
      arrayCandidates.push_back(e);
  }
}

void TextureArchive::IndexArrays() {
  std::ifstream file;
  uint32_t current = 0;
  std::array<uint8_t, kLargest.Header()> header;
  std::array<uint8_t, kWindow> packed, tile;
  decltype(arrayEntries) index;
  for (const auto& e : arrayCandidates) {
    if (!file.is_open() || current != e.container) {
      current = e.container;
      file = std::ifstream(Container(current), std::ios::binary);
    }
    if (!file || !Load(file, e.offset, header)) return;
    const ArrayLayout layout{size_t(header[52] >> 4), size_t(header[36] >> 4)};
    if (!ValidArray(header, e.size, layout)) continue;
    const size_t anchor = layout.Table() + 20 * layout.layers * 8;
    const size_t offset = Read(header, anchor);
    const size_t size = Read(header, anchor + 4);
    if (size > kWindow || offset + size > e.size ||
        !Load(file, e.offset + offset, std::span(packed).first(size)) ||
        !ExpandChunk(Bytes(packed).first(size), tile.data())) return;
    index.emplace(crc32(0, tile.data(), kWindow), e);
  }
  arrayEntries.swap(index);
  arrayCandidates.clear();
}

TextureArchive::Result TextureArchive::Match(const DdsImage& image) {
  Result result;
  const bool array = (image.arraySize == 2 || image.arraySize == 3) && image.width == 1024 && image.height == 1024 &&
                     (image.format == 83 || image.format == 98) && image.mips == 3 && image.pixels.size() == image.arraySize * kSlice;
  if (entries.empty() || image.cube || (!array && image.arraySize != 1) || image.mips < 2 || image.mips > 15 ||
      image.width > 16384 || image.height > 16384 || image.pixels.size() > kMaxTexture) return result;
  const uint32_t pitch = image.width / 4 * ((image.format == 71 || image.format == 80) ? 8 : 16);
  const size_t top = size_t(pitch) * (image.height / 4);
  if (!top || pitch % 1024 || image.height % 256 || image.pixels.size() < top + kTail) return result;
  if (array && !arrayCandidates.empty()) IndexArrays();
  const auto& index = array ? arrayEntries : entries;
  const auto key = array ? crc32(0, image.pixels.data() + 20 * kWindow, kWindow) : TailKey(image.pixels);
  if (index.count(key) > 32) return result;
  auto [it, end] = index.equal_range(key);
  for (; it != end; ++it) {
    const auto& e = it->second;
    std::ifstream file(Container(e.container), std::ios::binary);
    std::vector<uint8_t> src(e.size), pixels;
    if (!Load(file, e.offset, src) || (!array && TailKey(src) != key)) return {};
    uint32_t restored = 0;
    if (array) {
      if (!DecodeArray(src, image, pixels, restored)) continue;
    } else {
      if (!Decode(src, image, pitch, pixels)) continue;
      size_t pos = 0;
      bool compatible = true;
      for (uint32_t mip = 0; mip < Read(src, 72); ++mip) {
        const size_t row = pitch >> mip, rows = (image.height / 4) >> mip;
        if (!Compatible(Bytes(image.pixels).subspan(pos), Bytes(pixels).subspan(pos), row, rows, restored)) {
          compatible = false;
          break;
        }
        pos += row * rows;
      }
      if (!compatible) continue;
    }
    // Identical pixels do not prove identical asset identity.
    if (!e.asset || (result.asset && (e.asset != result.asset || src != result.original)))
      return {0, 0, true};
    result.asset = e.asset;
    result.missingTiles = restored;
    result.decoded = {image.width, image.height, uint32_t(src[36] >> 4), image.arraySize, image.format};
    result.decoded.pixels = std::move(pixels);
    result.original = std::move(src);
  }
  return result;
}

std::string TextureArchive::Result::Stem() const {
  char name[11];
  std::snprintf(name, sizeof(name), "0x%08X", asset);
  return name;
}

bool TextureArchive::Result::SaveOriginal(const std::filesystem::path& root, std::string& error) const {
  const auto dir = root / "originals";
  const auto path = dir / (Stem() + ".g1ts");
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) { error = ec.message(); return false; }
  if (std::filesystem::exists(path)) {
    std::ifstream existing(path, std::ios::binary | std::ios::ate);
    if (existing && existing.tellg() == static_cast<std::streamoff>(original.size())) {
      std::vector<uint8_t> bytes(original.size());
      if (Load(existing, 0, bytes) && bytes == original) return true;
    }
    error = "existing G1TS differs for " + Stem();
    return false;
  }
  std::ofstream out(path, std::ios::binary);
  out.write(reinterpret_cast<const char*>(original.data()), original.size());
  out.close();
  if (out) return true;
  error = "cannot write " + path.string();
  return false;
}

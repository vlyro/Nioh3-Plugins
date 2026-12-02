#include "g1t_texture.h"

#include <zlib.h>

#include <algorithm>
#include <limits>

namespace {

constexpr uint64_t kMaxDecodedBytes = 512ull * 1024 * 1024;
constexpr uint32_t kStreamingMagic = 0x30303030;

struct FormatInfo {
  uint32_t dxgi = 0;
  uint32_t blockBytes = 0;
};

class Reader {
 public:
  explicit Reader(const std::vector<uint8_t>& data) : data_(data) {}

  bool Range(size_t offset, size_t length, size_t end) const {
    return end <= data_.size() && offset <= end && length <= end - offset;
  }

  bool U16(size_t offset, size_t end, uint16_t& value) const {
    if (!Range(offset, 2, end)) return false;
    value = static_cast<uint16_t>(data_[offset] | (static_cast<uint16_t>(data_[offset + 1]) << 8));
    return true;
  }

  bool U32(size_t offset, size_t end, uint32_t& value) const {
    if (!Range(offset, 4, end)) return false;
    value = static_cast<uint32_t>(data_[offset]) | (static_cast<uint32_t>(data_[offset + 1]) << 8) |
            (static_cast<uint32_t>(data_[offset + 2]) << 16) |
            (static_cast<uint32_t>(data_[offset + 3]) << 24);
    return true;
  }

 private:
  const std::vector<uint8_t>& data_;
};

bool Fail(std::string& error, const std::string& message) {
  error = message;
  return false;
}

FormatInfo TextureFormat(uint32_t id) {
  switch (id) {
    case 0x06:
    case 0x10:
    case 0x59:
    case 0x60:
      return {71, 8};
    case 0x07:
    case 0x11:
    case 0x5A:
    case 0x61:
      return {74, 16};
    case 0x08:
    case 0x12:
    case 0x5B:
    case 0x62:
      return {77, 16};
    case 0x5C:
    case 0x63:
      return {80, 8};
    case 0x5D:
    case 0x64:
      return {83, 16};
    case 0x5E:
    case 0x65:
      return {95, 16};
    case 0x5F:
    case 0x66:
      return {98, 16};
    default:
      return {};
  }
}

bool MipSize(uint32_t width, uint32_t height, const FormatInfo& format, uint64_t& size) {
  if (width == 0 || height == 0 || width > 65536 || height > 65536) return false;
  const uint64_t blocksWide = (static_cast<uint64_t>(width) + 3) / 4;
  const uint64_t blocksHigh = (static_cast<uint64_t>(height) + 3) / 4;
  size = blocksWide * blocksHigh * format.blockBytes;
  return size <= kMaxDecodedBytes;
}

bool TotalMipSize(uint32_t width, uint32_t height, uint32_t mips, const FormatInfo& format,
                  uint64_t& total) {
  total = 0;
  for (uint32_t mip = 0; mip < mips; ++mip) {
    uint64_t size = 0;
    if (!MipSize(std::max(1u, width >> mip), std::max(1u, height >> mip), format, size) ||
        total > kMaxDecodedBytes - size) {
      return false;
    }
    total += size;
  }
  return true;
}

bool ReadFile(const std::filesystem::path& path, std::vector<uint8_t>& data, std::string& error) {
  FILE* file = nullptr;
  if (fopen_s(&file, path.string().c_str(), "rb") != 0 || file == nullptr) {
    return Fail(error, "cannot open G1T file");
  }
  std::fseek(file, 0, SEEK_END);
  const long size = std::ftell(file);
  std::fseek(file, 0, SEEK_SET);
  if (size <= 0 || static_cast<uint64_t>(size) > kMaxDecodedBytes) {
    std::fclose(file);
    return Fail(error, "invalid G1T file size");
  }
  data.resize(static_cast<size_t>(size));
  const size_t got = std::fread(data.data(), 1, data.size(), file);
  std::fclose(file);
  return got == data.size() ? true : Fail(error, "short G1T file read");
}

bool InflateChunk(const uint8_t* source, size_t sourceBytes, uint8_t* destination,
                  size_t destinationBytes, int windowBits) {
  if (sourceBytes > std::numeric_limits<uInt>::max() ||
      destinationBytes > std::numeric_limits<uInt>::max()) {
    return false;
  }
  z_stream stream{};
  stream.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(source));
  stream.avail_in = static_cast<uInt>(sourceBytes);
  stream.next_out = reinterpret_cast<Bytef*>(destination);
  stream.avail_out = static_cast<uInt>(destinationBytes);
  if (inflateInit2(&stream, windowBits) != Z_OK) return false;
  const int result = inflate(&stream, Z_FINISH);
  const bool ok = result == Z_STREAM_END && stream.total_out == destinationBytes;
  inflateEnd(&stream);
  return ok;
}

bool DecodeStreaming(const std::vector<uint8_t>& data, size_t pos, size_t end,
                     uint32_t& meta1Count, std::vector<uint8_t>& image, std::string& error) {
  const Reader reader(data);
  uint32_t values[9] = {};
  for (uint32_t i = 0; i < 9; ++i) {
    if (!reader.U32(pos + i * 4, end, values[i])) return Fail(error, "truncated streaming header");
  }
  const uint32_t tableSize = values[1];
  const uint32_t windowSize = values[3];
  meta1Count = values[4];
  const uint32_t chunkCount = values[5];
  const uint32_t meta2Count = values[6];
  const uint32_t hasUncompressed = values[7];
  const uint32_t uncompressedSize = values[8];
  if (values[0] != kStreamingMagic || windowSize == 0 || windowSize > 0x1000000 ||
      meta1Count > 1024 || meta2Count > 1024 || chunkCount > 0x100000) {
    return Fail(error, "invalid streaming descriptor");
  }

  size_t cursor = pos + 36;
  const uint64_t metaBytes = (static_cast<uint64_t>(meta1Count) + meta2Count) * 16;
  const uint64_t chunkTableBytes = static_cast<uint64_t>(chunkCount) * 8;
  if (metaBytes > SIZE_MAX || chunkTableBytes > SIZE_MAX ||
      !reader.Range(cursor, static_cast<size_t>(metaBytes + chunkTableBytes), end)) {
    return Fail(error, "streaming metadata is out of range");
  }
  cursor += static_cast<size_t>(metaBytes);

  std::vector<std::pair<uint32_t, uint32_t>> chunks;
  chunks.reserve(chunkCount);
  for (uint32_t i = 0; i < chunkCount; ++i) {
    uint32_t offset = 0, size = 0;
    if (!reader.U32(cursor + i * 8, end, offset) ||
        !reader.U32(cursor + i * 8 + 4, end, size)) {
      return Fail(error, "truncated streaming chunk table");
    }
    chunks.push_back({offset, size});
  }
  cursor += static_cast<size_t>(chunkTableBytes);

  uint32_t uncompressedOffset = 0, storedUncompressedSize = 0;
  if (hasUncompressed != 0) {
    if (!reader.U32(cursor, end, uncompressedOffset) ||
        !reader.U32(cursor + 4, end, storedUncompressedSize)) {
      return Fail(error, "truncated streaming tail entry");
    }
  }

  const uint64_t outputBytes = static_cast<uint64_t>(chunkCount) * windowSize +
                               (hasUncompressed != 0 ? uncompressedSize : 0);
  if (outputBytes > kMaxDecodedBytes || outputBytes > SIZE_MAX) {
    return Fail(error, "decoded streaming texture is too large");
  }
  image.assign(static_cast<size_t>(outputBytes), 0);
  for (uint32_t i = 0; i < chunkCount; ++i) {
    const uint32_t offset = chunks[i].first;
    const uint32_t compressedSize = chunks[i].second;
    uint8_t* destination = image.data() + static_cast<size_t>(i) * windowSize;
    if (compressedSize >= windowSize) {
      if (!reader.Range(offset, windowSize, end)) return Fail(error, "raw stream chunk is truncated");
      std::memcpy(destination, data.data() + offset, windowSize);
      continue;
    }
    uint32_t prefixBytes = 0;
    if (!reader.U32(offset, end, prefixBytes) || prefixBytes == 0 ||
        !reader.Range(offset + 4, prefixBytes, end)) {
      return Fail(error, "compressed stream chunk is truncated");
    }
    const uint8_t* source = data.data() + offset + 4;
    if (!InflateChunk(source, prefixBytes, destination, windowSize, 15) &&
        !InflateChunk(source, prefixBytes, destination, windowSize, -15)) {
      return Fail(error, "zlib stream chunk decompression failed");
    }
  }

  if (hasUncompressed != 0) {
    if (storedUncompressedSize != uncompressedSize ||
        !reader.Range(uncompressedOffset, uncompressedSize, end)) {
      return Fail(error, "invalid uncompressed stream tail");
    }
    std::memcpy(image.data() + static_cast<size_t>(chunkCount) * windowSize,
                data.data() + uncompressedOffset, uncompressedSize);
  } else {
    const uint64_t expectedTable = 36 + metaBytes + chunkTableBytes;
    if (tableSize != expectedTable && tableSize != expectedTable + 8) {
      return Fail(error, "inconsistent streaming table size");
    }
  }
  return true;
}

bool DeswizzleBc(const uint8_t* source, size_t sourceBytes, uint32_t width, uint32_t height,
                 const FormatInfo& format, std::vector<uint8_t>& destination) {
  const uint32_t blockWidth = (width + 3) / 4;
  const uint32_t blockHeight = (height + 3) / 4;
  const uint32_t tileWidth = 1024 / format.blockBytes;
  constexpr uint32_t kTileHeight = 64;
  const uint32_t tilesX = (blockWidth + tileWidth - 1) / tileWidth;
  const uint32_t tilesY = (blockHeight + kTileHeight - 1) / kTileHeight;
  destination.assign(sourceBytes, 0);
  size_t sourcePos = 0;
  for (uint32_t ty = 0; ty < tilesY; ++ty) {
    for (uint32_t tx = 0; tx < tilesX; ++tx) {
      const uint32_t x = tx * tileWidth;
      const uint32_t copyBlocks = std::min(tileWidth, blockWidth - x);
      const size_t copyBytes = static_cast<size_t>(copyBlocks) * format.blockBytes;
      const uint32_t y0 = ty * kTileHeight;
      const uint32_t rows = std::min(kTileHeight, blockHeight - y0);
      for (uint32_t row = 0; row < rows; ++row) {
        const size_t destinationPos =
            (static_cast<size_t>(y0 + row) * blockWidth + x) * format.blockBytes;
        if (sourcePos > sourceBytes || copyBytes > sourceBytes - sourcePos ||
            destinationPos > destination.size() || copyBytes > destination.size() - destinationPos) {
          return false;
        }
        std::memcpy(destination.data() + destinationPos, source + sourcePos, copyBytes);
        sourcePos += copyBytes;
      }
    }
  }
  if (sourcePos < sourceBytes && sourcePos < destination.size()) {
    const size_t tail = std::min(sourceBytes - sourcePos, destination.size() - sourcePos);
    std::memcpy(destination.data() + sourcePos, source + sourcePos, tail);
  }
  return true;
}

uint64_t PlatformAlignment(uint32_t platform) {
  if (platform == 0x0B) return 1024;
  if (platform == 0x0E) return 4096;
  return 0;
}

bool LinearizeTiled(const std::vector<uint8_t>& input, uint32_t width, uint32_t height,
                    uint32_t mips, uint32_t platform, const FormatInfo& format,
                    bool streaming, uint32_t meta1Count, std::vector<uint8_t>& output,
                    std::string& error) {
  const uint64_t alignment = PlatformAlignment(platform);
  output.clear();
  size_t pos = 0;
  for (uint32_t mip = 0; mip < mips; ++mip) {
    const uint32_t mipWidth = std::max(1u, width >> mip);
    const uint32_t mipHeight = std::max(1u, height >> mip);
    uint64_t storedSize = 0;
    if (!MipSize(mipWidth, mipHeight, format, storedSize)) return Fail(error, "invalid tiled mip");
    if (alignment != 0) storedSize = (storedSize + alignment - 1) & ~(alignment - 1);
    if (storedSize > SIZE_MAX || pos > input.size() || storedSize > input.size() - pos) {
      return Fail(error, "tiled mip payload is truncated");
    }
    const bool tiled = streaming ? mip < meta1Count : storedSize > 65536;
    if (tiled) {
      std::vector<uint8_t> linear;
      if (!DeswizzleBc(input.data() + pos, static_cast<size_t>(storedSize), mipWidth, mipHeight,
                       format, linear)) {
        return Fail(error, "invalid DX12 tiled BC layout");
      }
      output.insert(output.end(), linear.begin(), linear.end());
    } else {
      output.insert(output.end(), input.begin() + static_cast<size_t>(pos),
                    input.begin() + static_cast<size_t>(pos + storedSize));
    }
    pos += static_cast<size_t>(storedSize);
  }
  output.insert(output.end(), input.begin() + static_cast<size_t>(pos), input.end());
  return true;
}

void Store32(std::vector<uint8_t>& data, size_t offset, uint32_t value) {
  data[offset] = static_cast<uint8_t>(value);
  data[offset + 1] = static_cast<uint8_t>(value >> 8);
  data[offset + 2] = static_cast<uint8_t>(value >> 16);
  data[offset + 3] = static_cast<uint8_t>(value >> 24);
}

uint32_t LegacyFourCc(uint32_t format) {
  switch (format) {
    case 71: return 0x31545844;
    case 74: return 0x33545844;
    case 77: return 0x35545844;
    case 80: return 0x31495441;
    case 83: return 0x32495441;
    default: return 0;
  }
}

bool BuildDds(uint32_t width, uint32_t height, uint32_t mips, const FormatInfo& format,
              std::vector<uint8_t>& image, std::vector<uint8_t>& dds, std::string& error) {
  uint64_t expected = 0;
  uint64_t topMip = 0;
  if (!TotalMipSize(width, height, mips, format, expected) ||
      !MipSize(width, height, format, topMip) || image.size() < expected) {
    return Fail(error, "decoded texture payload is truncated");
  }
  image.resize(static_cast<size_t>(expected));
  const uint32_t legacy = LegacyFourCc(format.dxgi);
  const size_t headerBytes = legacy != 0 ? 128 : 148;
  dds.assign(headerBytes, 0);
  Store32(dds, 0, 0x20534444);
  Store32(dds, 4, 124);
  uint32_t flags = 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000;
  uint32_t caps = 0x1000;
  if (mips > 1) {
    flags |= 0x20000;
    caps |= 0x8 | 0x400000;
  }
  Store32(dds, 8, flags);
  Store32(dds, 12, height);
  Store32(dds, 16, width);
  Store32(dds, 20, static_cast<uint32_t>(topMip));
  Store32(dds, 24, 0);
  Store32(dds, 28, mips);
  Store32(dds, 76, 32);
  Store32(dds, 80, 0x4);
  Store32(dds, 84, legacy != 0 ? legacy : 0x30315844);
  Store32(dds, 108, caps);
  Store32(dds, 112, 0);
  if (legacy == 0) {
    Store32(dds, 128, format.dxgi);
    Store32(dds, 132, 3);
    Store32(dds, 136, 0);
    Store32(dds, 140, 1);
    Store32(dds, 144, 0);
  }
  dds.insert(dds.end(), image.begin(), image.end());
  return true;
}

}  // namespace

bool DecodeG1tAsDds(const std::vector<uint8_t>& raw, const std::filesystem::path& source,
                    std::vector<uint8_t>& dds, std::string& error) {
  dds.clear();
  error.clear();
  if (raw.size() < 0x1C || std::memcmp(raw.data(), "GT1G", 4) != 0) {
    return Fail(error, "not a GT1G container");
  }
  const Reader reader(raw);
  uint32_t declaredSize = 0, tableOffset = 0, textureCount = 0, platform = 0, metadataSize = 0;
  if (!reader.U32(0x08, raw.size(), declaredSize) ||
      !reader.U32(0x0C, raw.size(), tableOffset) || !reader.U32(0x10, raw.size(), textureCount) ||
      !reader.U32(0x14, raw.size(), platform) || !reader.U32(0x18, raw.size(), metadataSize) ||
      declaredSize < 0x1C || declaredSize > raw.size() || textureCount != 1) {
    return Fail(error, "only a valid single-texture G1T container is supported");
  }
  const size_t end = declaredSize;
  if (tableOffset < 0x20 || !reader.Range(tableOffset, 4, end) ||
      !reader.Range(tableOffset + 4, metadataSize, end)) {
    return Fail(error, "invalid G1T texture table");
  }
  uint32_t relativeStart = 0;
  if (!reader.U32(tableOffset, end, relativeStart)) return Fail(error, "missing texture offset");
  const size_t start = static_cast<size_t>(tableOffset) + relativeStart;
  if (start < tableOffset || start >= end || !reader.Range(start, 8, end)) {
    return Fail(error, "texture entry is out of range");
  }

  const uint8_t mipSys = raw[start];
  const FormatInfo format = TextureFormat(raw[start + 1]);
  const uint8_t packedDimensions = raw[start + 2];
  const uint8_t packedDepth = raw[start + 3];
  const uint8_t extraVersion = raw[start + 7];
  uint32_t mips = std::max(1u, static_cast<uint32_t>((mipSys >> 4) & 0xF));
  const uint32_t loadType = mipSys & 0xF;
  uint32_t width = 1u << (packedDimensions & 0xF);
  uint32_t height = 1u << ((packedDimensions >> 4) & 0xF);
  const uint32_t depth = 1u << (packedDepth & 0xF);
  if (format.dxgi == 0 || loadType != 0 || depth != 1) {
    return Fail(error, "only single-layer 2D BC textures are supported");
  }

  size_t pos = start + 8;
  uint16_t arrayInfo = 0, packedFlags = 0;
  if (extraVersion != 0) {
    uint32_t extraSize = 0;
    if (!reader.U32(pos, end, extraSize) || extraSize < 4 || !reader.Range(pos, extraSize, end)) {
      return Fail(error, "invalid texture extra header");
    }
    if (extraSize >= 0x0C &&
        (!reader.U16(pos + 8, end, arrayInfo) || !reader.U16(pos + 0x0A, end, packedFlags))) {
      return Fail(error, "truncated texture extra flags");
    }
    if (extraSize >= 0x10 && !reader.U32(pos + 0x0C, end, width)) {
      return Fail(error, "truncated texture width");
    }
    if (extraSize >= 0x14 && !reader.U32(pos + 0x10, end, height)) {
      return Fail(error, "truncated texture height");
    }
    pos += extraSize;
  }
  if (arrayInfo != 0) return Fail(error, "texture arrays and cubemaps are not supported");

  const bool streaming = std::memcmp(raw.data() + 4, "6600", 4) == 0 &&
                         ((packedFlags >> 1) & 1) != 0;
  std::vector<uint8_t> image;
  uint32_t meta1Count = 0;
  if (streaming) {
    if (!DecodeStreaming(raw, pos, end, meta1Count, image, error)) return false;
  } else {
    if (pos > end) return Fail(error, "texture payload is out of range");
    image.assign(raw.begin() + static_cast<size_t>(pos), raw.begin() + static_cast<size_t>(end));
    uint64_t expected = 0;
    if (!TotalMipSize(width, height, mips, format, expected)) {
      return Fail(error, "invalid texture dimensions");
    }
    if (image.size() < expected && declaredSize < raw.size()) {
      const size_t needed = static_cast<size_t>(expected - image.size());
      const size_t available = raw.size() - declaredSize;
      const size_t appended = std::min(needed, available);
      image.insert(image.end(), raw.begin() + static_cast<size_t>(declaredSize),
                   raw.begin() + static_cast<size_t>(declaredSize + appended));
    }
  }

  if ((packedFlags & 1) != 0) {
    std::vector<uint8_t> linear;
    if (!LinearizeTiled(image, width, height, mips, platform, format, streaming, meta1Count,
                        linear, error)) {
      return false;
    }
    image = std::move(linear);
  }
  if (!BuildDds(width, height, mips, format, image, dds, error)) return false;
  const uLong crc = crc32(0, reinterpret_cast<const Bytef*>(dds.data()),
                          static_cast<uInt>(dds.size()));
  _MESSAGE("%s: g1t decoded: %s | %ux%u fmt %u mips %u, DDS %zu bytes crc32=%08lX",
           kPluginName, source.string().c_str(), width, height, format.dxgi, mips, dds.size(), crc);
  return true;
}

bool ReadG1tAsDds(const std::filesystem::path& path, std::vector<uint8_t>& dds,
                  std::string& error) {
  std::vector<uint8_t> raw;
  if (!ReadFile(path, raw, error)) return false;
  return DecodeG1tAsDds(raw, path, dds, error);
}

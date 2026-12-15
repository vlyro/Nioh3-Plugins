#include "dds_export.h"

#include <d3d12.h>

#include <fstream>

namespace {

void Put32(std::vector<uint8_t>& data, uint32_t value) {
  data.push_back(static_cast<uint8_t>(value));
  data.push_back(static_cast<uint8_t>(value >> 8));
  data.push_back(static_cast<uint8_t>(value >> 16));
  data.push_back(static_cast<uint8_t>(value >> 24));
}

uint32_t BlockBytes(uint32_t format) {
  switch (static_cast<DXGI_FORMAT>(format)) {
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
      return 8;
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
      return 16;
    default:
      return 0;
  }
}

uint32_t TopLevelSize(const DdsImage& image, uint32_t format) {
  const uint32_t blockBytes = BlockBytes(format);
  uint64_t size = 0;
  if (blockBytes != 0) {
    size = ((static_cast<uint64_t>(image.width) + 3) / 4) *
           ((static_cast<uint64_t>(image.height) + 3) / 4) * blockBytes;
  } else if (format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
             format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
    size = static_cast<uint64_t>(image.width) * image.height * 4;
  }
  return size > UINT32_MAX ? 0 : static_cast<uint32_t>(size);
}

bool Fail(std::string& error, const std::string& message) {
  error = message;
  return false;
}

}  // namespace

void DdsExportCoverage::Add(uint64_t textureResource, const DdsImage& image) {
  if (image.mip0TileCount == 0) return;
  resource = textureResource;
  totalTiles = image.mip0TileCount;
  if (image.zeroMip0Tiles == 0) return;
  ++unverified;
  zeroResource = textureResource;
  zeroTiles = image.zeroMip0Tiles;
  zeroTotalTiles = image.mip0TileCount;
}

void DdsExportCoverage::Fail() {
  ++issues;
}

void DdsExportCoverage::OverlayReport(uint64_t& textureResource, uint32_t& zeroMip0Tiles,
                                      uint32_t& tileCount, bool& failed) const {
  textureResource = 0;
  zeroMip0Tiles = 0;
  tileCount = 0;
  failed = issues != 0;
  if (failed) return;
  if (zeroResource != 0) {
    textureResource = zeroResource;
    zeroMip0Tiles = zeroTiles;
    tileCount = zeroTotalTiles;
  } else if (totalTiles != 0) {
    textureResource = resource;
    tileCount = totalTiles;
  }
}

uint32_t DdsFormatFromResource(uint32_t format) {
  switch (static_cast<DXGI_FORMAT>(format)) {
    case DXGI_FORMAT_BC1_TYPELESS:
      return DXGI_FORMAT_BC1_UNORM;
    case DXGI_FORMAT_BC2_TYPELESS:
      return DXGI_FORMAT_BC2_UNORM;
    case DXGI_FORMAT_BC3_TYPELESS:
      return DXGI_FORMAT_BC3_UNORM;
    case DXGI_FORMAT_BC4_TYPELESS:
      return DXGI_FORMAT_BC4_UNORM;
    case DXGI_FORMAT_BC5_TYPELESS:
      return DXGI_FORMAT_BC5_UNORM;
    case DXGI_FORMAT_BC6H_TYPELESS:
      return DXGI_FORMAT_BC6H_UF16;
    case DXGI_FORMAT_BC7_TYPELESS:
      return DXGI_FORMAT_BC7_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
      return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      return DXGI_FORMAT_B8G8R8A8_UNORM;
    default:
      return format;
  }
}

bool HasAlpha(uint32_t format) {
  switch (static_cast<DXGI_FORMAT>(format)) {
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      return true;
    default:
      return false;
  }
}

bool WriteDdsFile(const std::filesystem::path& path, const DdsImage& image, std::string& error) {
  error.clear();
  if (image.width == 0 || image.height == 0 || image.mips == 0 || image.arraySize == 0 ||
      image.format == 0 || image.pixels.empty()) {
    return Fail(error, "invalid DDS image description or empty pixels");
  }

  const uint32_t format = DdsFormatFromResource(image.format);
  const uint32_t topLevelSize = TopLevelSize(image, format);
  uint32_t flags = 0x00021007;
  if (topLevelSize != 0) flags |= BlockBytes(format) != 0 ? 0x00080000 : 0x00000008;
  std::vector<uint8_t> bytes;
  bytes.reserve(148 + image.pixels.size());
  Put32(bytes, 0x20534444);
  Put32(bytes, 124);
  Put32(bytes, flags);
  Put32(bytes, image.height);
  Put32(bytes, image.width);
  Put32(bytes, topLevelSize);
  Put32(bytes, 0);
  Put32(bytes, image.mips);
  for (uint32_t i = 0; i < 11; ++i) Put32(bytes, 0);
  Put32(bytes, 32);
  Put32(bytes, 0x4);
  Put32(bytes, 0x30315844);
  for (uint32_t i = 0; i < 5; ++i) Put32(bytes, 0);
  Put32(bytes, 0x1000 | (image.mips > 1 || image.arraySize > 1 || image.cube ? 0x400008 : 0));
  Put32(bytes, image.cube ? 0xFE00 : 0);
  Put32(bytes, 0);
  Put32(bytes, 0);
  Put32(bytes, 0);
  Put32(bytes, format);
  Put32(bytes, 3);
  Put32(bytes, image.cube ? 0x4 : 0);
  Put32(bytes, image.arraySize);
  Put32(bytes, HasAlpha(format) ? 1 : 0);
  if (bytes.size() != 148) return Fail(error, "internal DDS header size mismatch");
  bytes.insert(bytes.end(), image.pixels.begin(), image.pixels.end());

  std::error_code filesystemError;
  std::filesystem::create_directories(path.parent_path(), filesystemError);
  if (filesystemError) return Fail(error, filesystemError.message());
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (!stream) return Fail(error, "cannot open DDS for writing");
  stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  stream.close();
  if (!stream) return Fail(error, "short DDS write");
  return true;
}

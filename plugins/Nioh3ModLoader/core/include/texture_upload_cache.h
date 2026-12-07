#pragma once

#include "d3d12_texture.h"
#include "plugin.h"

#include <d3d12.h>

struct TextureUploadRestoreResult {
  uint32_t restoredTiles = 0;
  uint32_t emptyTiles = 0;
};

void CaptureTextureUpload(uintptr_t destination, uint32_t subresource, uint32_t x, uint32_t y,
                          const D3D12_TEXTURE_COPY_LOCATION& source, const TextureInfo& info);
void CaptureTextureResourceCopy(uintptr_t destination, ID3D12Resource* source,
                                const TextureInfo& info);

// The engine streams textures and can overwrite, after the fact, pixels a mod copied into a
// resource in place. The plugin watches these uploads to know when its copy went stale.
// `source` is the resource the pixels are read from (0 for a placed-footprint upload from a
// buffer), so a plugin can tell its own copies apart from the engine's writes.
using TextureUploadObserver = void (*)(uintptr_t destination, uintptr_t source,
                                      uint32_t subresource);
void SetTextureUploadObserver(TextureUploadObserver observer);
TextureUploadRestoreResult RestoreTextureUploads(uintptr_t resource, const D3D12_RESOURCE_DESC& desc,
                                                 uint32_t format, bool cube,
                                                 std::vector<uint8_t>& pixels);
uintptr_t FindTextureUploadSource(uintptr_t destination, uint32_t subresource);
uint32_t MergeTextureTiles(const D3D12_RESOURCE_DESC& desc, uint32_t format, bool cube,
                           const std::vector<uint8_t>& source, std::vector<uint8_t>& destination);

// Diagnostics for the texture export problem: which upload path actually carries the data, and
// whether the destination's tiles were ever mapped. Set the resource that is being exported;
// every capture decision for it is then logged without the usual per-message rate limits.
void SetDiagnosticTextureResource(uintptr_t resource);
uintptr_t DiagnosticTextureResource();

// Residency accounting: ID3D12CommandQueue::UpdateTileMappings tells us how many 64KB tiles of a
// tiled (reserved) resource the engine has actually mapped. A tile that was never mapped cannot
// hold pixels, so this separates "streamed out" from "read back wrong".
void RecordTiledResourceMapping(uintptr_t resource, uint32_t subresource, uint32_t x, uint32_t y,
                                uint32_t width, uint32_t height, bool map);
uint32_t TiledResourceMappedTiles(uintptr_t resource);
uint32_t TiledResourceMappedMip0Tiles(uintptr_t resource);

// The engine creates its streaming textures as D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE (2),
// not 64KB_STANDARD_SWIZZLE (3). Comparing against 3 alone silently disabled the whole upload
// cache, the tile restore and the swizzled read path for every one of them.
bool IsSwizzledTextureLayout(uint32_t layout);

// Streaming textures are tiled: the engine maps only the 64KB tiles it needs and evicts the rest,
// so mip 0 is routinely only partly resident at export time (measured: 22 of 64 tiles for
// 0xC671A7F1). Whatever is not resident cannot be read back, so the upload itself has to be
// captured: when a texture-to-texture copy fills such a texture, the same source region is copied
// a second time into a persistent readback buffer and replayed into the tile cache on export.
ID3D12Resource* BeginTextureSnapshot(uint32_t rowPitch, uint32_t rows, uint64_t& offset);
void CommitTextureSnapshot(uintptr_t destination, uint32_t subresource, uint32_t blockX,
                           uint32_t blockY, uint32_t columns, uint32_t rows, uint32_t rowPitch,
                           uint64_t offset);
void DrainTextureSnapshots();

// Streaming residency is view dependent: rotating the camera from one angle to another moved a
// 2048x2048 mip 0 from 39 missing 64KB tiles down to 14. Every readback therefore contributes its
// non-empty tiles to a per-texture cache, and a later readback fills the tiles it is missing from
// that cache. Repeated exports accumulate coverage until the texture is complete.
uint32_t AccumulateTextureReadback(uintptr_t resource, const D3D12_RESOURCE_DESC& desc, uint32_t format,
                                   bool cube, const std::vector<uint8_t>& pixels);
uint32_t TextureCacheCoveredTiles(uintptr_t resource, const D3D12_RESOURCE_DESC& desc,
                                  uint32_t format, bool cube);

// One line per exported diagnostic texture: upload path counters, cached subresources and the
// mapped tile count. Called from the readback so the numbers land next to the export log.
void LogTextureUploadStats(uintptr_t resource);

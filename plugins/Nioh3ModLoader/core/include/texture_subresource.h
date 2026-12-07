#pragma once

#include <cstdint>

// D3D12 addresses a texture subresource as mip + slice * mipLevels. Getting this wrong is silent:
// writing only `mip` covers array slice 0 and leaves every other slice holding the engine's pixels,
// which is what made part of the weapon keep the original texture.
constexpr uint32_t TextureSubresourceIndex(uint32_t level, uint32_t slice, uint32_t mipLevels) {
  const uint32_t levels = mipLevels == 0 ? 1u : mipLevels;
  return level + slice * levels;
}

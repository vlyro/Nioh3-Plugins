#pragma once

#include <cstddef>
#include <cstdint>

// BC1 and BC4 both store 16 pixels in 8 bytes (4 bits per pixel), but BC1 carries interpolated RGB
// while BC4 carries one interpolated channel. The same material slot can be BC1 in one appearance and
// BC4 in another (measured on the sheath's ps-t3: export BC1, runtime BC4 after a glamour), so the
// mod's pixels have to be re-encoded to be usable in that slot.
constexpr size_t kBlockBytes = 8;
constexpr size_t kBlockPixels = 16;

// Re-encodes `blocks` BC1 blocks into BC4, keeping the luminance of each pixel.
void ConvertBc1ToBc4(const uint8_t* source, size_t blocks, uint8_t* destination);

// Re-encodes BC4 blocks into BC1 by replicating the channel into RGB.
void ConvertBc4ToBc1(const uint8_t* source, size_t blocks, uint8_t* destination);

// Luminance used by both directions (Rec.601 weights), exposed for the tests.
uint8_t Luminance(uint8_t red, uint8_t green, uint8_t blue);

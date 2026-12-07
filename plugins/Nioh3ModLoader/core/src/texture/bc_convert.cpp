#include "bc_convert.h"

#include <algorithm>
#include <cstdlib>

namespace {

uint8_t Clamp8(int value) {
  if (value < 0) return 0;
  if (value > 255) return 255;
  return static_cast<uint8_t>(value);
}

void Unpack565(uint16_t colour, uint8_t& red, uint8_t& green, uint8_t& blue) {
  const uint32_t r = (colour >> 11) & 0x1F;
  const uint32_t g = (colour >> 5) & 0x3F;
  const uint32_t b = colour & 0x1F;
  // Replicate the high bits so full scale stays full scale.
  red = static_cast<uint8_t>((r << 3) | (r >> 2));
  green = static_cast<uint8_t>((g << 2) | (g >> 4));
  blue = static_cast<uint8_t>((b << 3) | (b >> 2));
}

void DecodeBc1Block(const uint8_t* source, uint8_t pixels[kBlockPixels][3]) {
  const uint16_t c0 = static_cast<uint16_t>(source[0] | (source[1] << 8));
  const uint16_t c1 = static_cast<uint16_t>(source[2] | (source[3] << 8));
  uint8_t r0 = 0, g0 = 0, b0 = 0, r1 = 0, g1 = 0, b1 = 0;
  Unpack565(c0, r0, g0, b0);
  Unpack565(c1, r1, g1, b1);
  uint8_t red[4] = {r0, r1, 0, 0};
  uint8_t green[4] = {g0, g1, 0, 0};
  uint8_t blue[4] = {b0, b1, 0, 0};
  if (c0 > c1) {
    red[2] = static_cast<uint8_t>((2 * r0 + r1) / 3);
    green[2] = static_cast<uint8_t>((2 * g0 + g1) / 3);
    blue[2] = static_cast<uint8_t>((2 * b0 + b1) / 3);
    red[3] = static_cast<uint8_t>((r0 + 2 * r1) / 3);
    green[3] = static_cast<uint8_t>((g0 + 2 * g1) / 3);
    blue[3] = static_cast<uint8_t>((b0 + 2 * b1) / 3);
  } else {
    red[2] = static_cast<uint8_t>((r0 + r1) / 2);
    green[2] = static_cast<uint8_t>((g0 + g1) / 2);
    blue[2] = static_cast<uint8_t>((b0 + b1) / 2);
    // Index 3 is transparent black in the three-colour mode.
  }
  uint32_t indices = static_cast<uint32_t>(source[4]) |
                     (static_cast<uint32_t>(source[5]) << 8) |
                     (static_cast<uint32_t>(source[6]) << 16) |
                     (static_cast<uint32_t>(source[7]) << 24);
  for (size_t i = 0; i < kBlockPixels; ++i) {
    const uint32_t index = (indices >> (2 * i)) & 0x3;
    pixels[i][0] = red[index];
    pixels[i][1] = green[index];
    pixels[i][2] = blue[index];
  }
}

// BC4 in the eight-value mode: r0 > r1, the six interpolated values sit between them.
void EncodeBc4Block(const uint8_t values[kBlockPixels], uint8_t* destination) {
  uint8_t low = 255;
  uint8_t high = 0;
  for (size_t i = 0; i < kBlockPixels; ++i) {
    low = std::min(low, values[i]);
    high = std::max(high, values[i]);
  }
  destination[0] = high;
  destination[1] = low;
  if (high == low) {
    for (size_t i = 2; i < kBlockBytes; ++i) destination[i] = 0;
    return;
  }
  uint8_t palette[8] = {high, low, 0, 0, 0, 0, 0, 0};
  for (int i = 2; i < 8; ++i) {
    palette[i] = Clamp8(((8 - i) * static_cast<int>(high) + (i - 1) * static_cast<int>(low)) / 7);
  }
  uint64_t bits = 0;
  for (size_t i = 0; i < kBlockPixels; ++i) {
    int best = 0;
    int bestDistance = 1 << 30;
    for (int p = 0; p < 8; ++p) {
      const int distance = std::abs(static_cast<int>(values[i]) - static_cast<int>(palette[p]));
      if (distance < bestDistance) {
        bestDistance = distance;
        best = p;
      }
    }
    bits |= static_cast<uint64_t>(best) << (3 * i);
  }
  for (size_t i = 0; i < 6; ++i) {
    destination[2 + i] = static_cast<uint8_t>((bits >> (8 * i)) & 0xFF);
  }
}

void DecodeBc4Block(const uint8_t* source, uint8_t values[kBlockPixels]) {
  const uint8_t r0 = source[0];
  const uint8_t r1 = source[1];
  uint8_t palette[8] = {r0, r1, 0, 0, 0, 0, 0, 0};
  if (r0 > r1) {
    for (int i = 2; i < 8; ++i) {
      palette[i] = Clamp8(((8 - i) * static_cast<int>(r0) + (i - 1) * static_cast<int>(r1)) / 7);
    }
  } else {
    for (int i = 2; i < 6; ++i) {
      palette[i] = Clamp8(((6 - i) * static_cast<int>(r0) + (i - 1) * static_cast<int>(r1)) / 5);
    }
    palette[6] = 0;
    palette[7] = 255;
  }
  uint64_t bits = 0;
  for (size_t i = 0; i < 6; ++i) {
    bits |= static_cast<uint64_t>(source[2 + i]) << (8 * i);
  }
  for (size_t i = 0; i < kBlockPixels; ++i) {
    values[i] = palette[(bits >> (3 * i)) & 0x7];
  }
}

}  // namespace

uint8_t Luminance(uint8_t red, uint8_t green, uint8_t blue) {
  const int value = 299 * static_cast<int>(red) + 587 * static_cast<int>(green) +
                    114 * static_cast<int>(blue);
  return static_cast<uint8_t>((value + 500) / 1000);
}

void ConvertBc1ToBc4(const uint8_t* source, size_t blocks, uint8_t* destination) {
  if (source == nullptr || destination == nullptr) return;
  for (size_t block = 0; block < blocks; ++block) {
    uint8_t pixels[kBlockPixels][3] = {};
    DecodeBc1Block(source + block * kBlockBytes, pixels);
    uint8_t values[kBlockPixels] = {};
    for (size_t i = 0; i < kBlockPixels; ++i) {
      values[i] = Luminance(pixels[i][0], pixels[i][1], pixels[i][2]);
    }
    EncodeBc4Block(values, destination + block * kBlockBytes);
  }
}

void ConvertBc4ToBc1(const uint8_t* source, size_t blocks, uint8_t* destination) {
  if (source == nullptr || destination == nullptr) return;
  for (size_t block = 0; block < blocks; ++block) {
    uint8_t values[kBlockPixels] = {};
    DecodeBc4Block(source + block * kBlockBytes, values);
    uint8_t low = 255;
    uint8_t high = 0;
    for (size_t i = 0; i < kBlockPixels; ++i) {
      low = std::min(low, values[i]);
      high = std::max(high, values[i]);
    }
    // Four-colour mode needs c0 > c1; with equal values both endpoints are the same grey.
    const auto pack565 = [](uint8_t value) {
      const uint16_t r = static_cast<uint16_t>((value * 31 + 127) / 255);
      const uint16_t g = static_cast<uint16_t>((value * 63 + 127) / 255);
      const uint16_t b = static_cast<uint16_t>((value * 31 + 127) / 255);
      return static_cast<uint16_t>((r << 11) | (g << 5) | b);
    };
    const uint16_t c0 = pack565(high);
    const uint16_t c1 = pack565(low);
    destination[0] = static_cast<uint8_t>(c0 & 0xFF);
    destination[1] = static_cast<uint8_t>(c0 >> 8);
    destination[2] = static_cast<uint8_t>(c1 & 0xFF);
    destination[3] = static_cast<uint8_t>(c1 >> 8);
    uint32_t indices = 0;
    for (size_t i = 0; i < kBlockPixels; ++i) {
      uint32_t index = 0;
      if (high != low) {
        const int third = (2 * static_cast<int>(high) + static_cast<int>(low)) / 3;
        const int twoThirds = (static_cast<int>(high) + 2 * static_cast<int>(low)) / 3;
        const int value = values[i];
        const int d0 = std::abs(value - static_cast<int>(high));
        const int d1 = std::abs(value - static_cast<int>(low));
        const int d2 = std::abs(value - third);
        const int d3 = std::abs(value - twoThirds);
        index = 0;
        if (d1 < d0 && d1 <= d2 && d1 <= d3) index = 1;
        else if (d2 < d0 && d2 <= d1 && d2 <= d3) index = 2;
        else if (d3 < d0 && d3 < d1 && d3 < d2) index = 3;
      }
      indices |= index << (2 * i);
    }
    for (size_t i = 0; i < 4; ++i) {
      destination[4 + i] = static_cast<uint8_t>((indices >> (8 * i)) & 0xFF);
    }
  }
}

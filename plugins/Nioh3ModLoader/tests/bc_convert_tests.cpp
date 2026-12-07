#include <cstdint>
#include <cstdlib>
#include <iostream>

#include "bc_convert.h"

namespace {

void Check(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAILED: " << message << '\n';
    std::exit(1);
  }
}

// Grey ramp inside one block: 16 distinct values, so a wrong index or endpoint shows up as a
// wrong value rather than as an equal-looking block.
uint8_t DecodedValue(const uint8_t* bc4, size_t pixel) {
  const uint8_t r0 = bc4[0];
  const uint8_t r1 = bc4[1];
  uint8_t palette[8] = {r0, r1, 0, 0, 0, 0, 0, 0};
  for (int i = 2; i < 8; ++i) {
    palette[i] = static_cast<uint8_t>(((8 - i) * static_cast<int>(r0) + (i - 1) * static_cast<int>(r1)) / 7);
  }
  uint64_t bits = 0;
  for (size_t i = 0; i < 6; ++i) bits |= static_cast<uint64_t>(bc4[2 + i]) << (8 * i);
  return palette[(bits >> (3 * pixel)) & 0x7];
}

}  // namespace

void RunBcConvertTests() {
  // A BC1 block of one flat colour: red 0xF800, index 0 everywhere.
  uint8_t flat[8] = {0x00, 0xF8, 0x00, 0xF8, 0x00, 0x00, 0x00, 0x00};
  uint8_t bc4[8] = {};
  ConvertBc1ToBc4(flat, 1, bc4);
  Check(bc4[0] == bc4[1], "a flat block keeps one endpoint value");
  Check(DecodedValue(bc4, 0) == Luminance(255, 0, 0), "flat red becomes its luminance");

  // Two endpoints, four-colour mode (c0 > c1): 0xF800 is red, 0x07E0 is green.
  // Pixel 0 uses index 0 (red), pixel 1 uses index 1 (green): 2 bits per pixel, little endian.
  uint8_t twoColours[8] = {0x00, 0xF8, 0xE0, 0x07, 0x04, 0x00, 0x00, 0x00};
  ConvertBc1ToBc4(twoColours, 1, bc4);
  const uint8_t expectedRed = Luminance(255, 0, 0);
  const uint8_t expectedGreen = Luminance(0, 255, 0);
  const int first = DecodedValue(bc4, 0);
  const int second = DecodedValue(bc4, 1);
  Check(std::abs(first - expectedRed) <= 8, "index 0 keeps the red luminance");
  Check(std::abs(second - expectedGreen) <= 8, "index 1 keeps the green luminance");

  // BC4 -> BC1 keeps the grey level: the endpoints are RGB565, so compare after unpacking.
  // Endpoints 200 and 40, pixel 0 -> index 0, pixel 1 -> index 1 (3 bits per pixel).
  uint8_t ramp[8] = {200, 40, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00};
  uint8_t bicolor[8] = {};
  ConvertBc4ToBc1(ramp, 1, bicolor);
  const uint16_t high565 = static_cast<uint16_t>(bicolor[0] | (bicolor[1] << 8));
  const uint16_t low565 = static_cast<uint16_t>(bicolor[2] | (bicolor[3] << 8));
  Check(high565 > low565, "the brighter endpoint stays the first one");
  const auto unpackGreen = [](uint16_t colour) {
    const uint32_t g = (colour >> 5) & 0x3F;
    return static_cast<int>((g << 2) | (g >> 4));
  };
  Check(std::abs(unpackGreen(high565) - 200) <= 6, "the bright endpoint keeps its level");
  Check(std::abs(unpackGreen(low565) - 40) <= 6, "the dark endpoint keeps its level");

  // A whole block at the minimum stays flat instead of producing a gradient.
  uint8_t blackBc1[8] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  ConvertBc1ToBc4(blackBc1, 1, bc4);
  Check(bc4[0] == 0 && bc4[1] == 0, "black stays black");
}

#include <cstdint>
#include <cstdlib>
#include <iostream>

#include "texture_subresource.h"

namespace {

void CheckSubresource(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAILED: " << message << '\n';
    std::exit(1);
  }
}

}  // namespace

void RunTextureSubresourceTests() {
  // Slice 0 is the mip chain itself.
  CheckSubresource(TextureSubresourceIndex(0, 0, 9) == 0, "mip 0 of slice 0");
  CheckSubresource(TextureSubresourceIndex(8, 0, 9) == 8, "mip 8 of slice 0");

  // Every other slice starts after the whole mip chain, which is the case that used to be missed.
  CheckSubresource(TextureSubresourceIndex(0, 1, 9) == 9, "mip 0 of slice 1");
  CheckSubresource(TextureSubresourceIndex(2, 3, 9) == 29, "mip 2 of slice 3");
  CheckSubresource(TextureSubresourceIndex(11, 11, 12) == 143, "last mip of the last slice");

  // A missing mip count must not collapse every slice onto the same index.
  CheckSubresource(TextureSubresourceIndex(0, 2, 0) == 2, "zero mip count falls back to one level");
}

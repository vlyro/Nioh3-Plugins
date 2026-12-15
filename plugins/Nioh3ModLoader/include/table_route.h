#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <d3d12.h>

namespace table_route {
constexpr uint32_t kRoot = 11;
constexpr uint32_t kMax = 19;
constexpr uint32_t Mask(uint32_t count) {
  return count == 2 ? 3u : count == kMax ? 0x7003fu : 0u;
}

// Only the two observed long-table variants share their exported material.
// Never infer equivalence from the register mask alone.
constexpr uint64_t MaterialPass(uint64_t hash, uint32_t count, uint32_t mask) {
  if (count == kMax && mask == Mask(kMax)) {
    if (hash == 0x1E701BDDB429E429ull) return 0x3235A3E183BC0C3Aull;
    if (hash == 0xA8BAF93C3B8AC47Dull) return 0x5887A9E3DD39FFD4ull;
  }
  return hash;
}

struct TokenBinding {
  void* list = nullptr;
  uintptr_t cpu = 0;

  bool Matches(void* drawList, uintptr_t destination) const {
    return list && list == drawList && cpu && cpu == destination;
  }
};

struct View {
  uintptr_t resource = 0;
  D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
  uint64_t generation = 0;
};

// Consecutive descriptors share a page. A range copy needs two lookups per
// page instead of two hash lookups (and potentially an allocation) per slot.
class ViewPages {
  static constexpr uintptr_t kEntries = 256;
  static constexpr uint64_t kCopied = 1ull << 63;
  using Page = std::array<View, kEntries>;
  std::unordered_map<uintptr_t, Page> pages;
  static uintptr_t Key(uintptr_t handle, uintptr_t step) {
    return handle - (handle / step % kEntries) * step;
  }
 public:
  View* Find(uintptr_t handle, uintptr_t step) {
    auto it = pages.find(Key(handle, step));
    return it == pages.end() ? nullptr : &it->second[handle / step % kEntries];
  }
  void Store(uintptr_t handle, uintptr_t step, const View& view) {
    pages[Key(handle, step)][handle / step % kEntries] = view;
  }
  void ClearCopies() {
    for (auto& [key, page] : pages) {
      for (auto& view : page) {
        if (view.generation & kCopied) view = {};
      }
    }
  }
  void Copy(uintptr_t dst, uintptr_t src, uint32_t count, uintptr_t step) {
    while (count) {
      const auto a = src / step % kEntries, b = dst / step % kEntries;
      const auto n = (std::min)(uintptr_t(count), kEntries - (std::max)(a, b));
      auto* from = Find(src, step);
      if (from) {
        auto* to = &pages[Key(dst, step)][b];
        std::memmove(to, from, n * sizeof(View));
        for (uintptr_t i = 0; i < n; ++i) {
          if (to[i].generation) to[i].generation |= kCopied;
        }
      } else if (auto* to = Find(dst, step)) {
        std::fill_n(to, n, View{});
      }
      dst += n * step;
      src += n * step;
      count -= static_cast<uint32_t>(n);
    }
  }
};

struct Table {
  uintptr_t source = 0;
  uintptr_t destination = 0;
  uint32_t count = 0;
  std::array<View, kMax> views{};

  bool IsMaterial() const {
    if (!Mask(count) || !source || !destination) return false;
    for (uint32_t i = 0; i < count; ++i) {
      if (!(Mask(count) & (1u << i))) continue;
      const auto& v = views[i];
      if (!v.resource || !v.generation) return false;
      const auto dim = v.desc.ViewDimension;
      if (i == 5) {
        if (dim != D3D12_SRV_DIMENSION_BUFFER) return false;
      } else if (dim != D3D12_SRV_DIMENSION_TEXTURE2D &&
                 dim != D3D12_SRV_DIMENSION_TEXTURE2DARRAY) return false;
    }
    return true;
  }

  bool Matches(const Table& other) const {
    const uint32_t mask = Mask(count);
    if (!mask || count != other.count || !source || source != other.source) return false;
    for (uint32_t i = 0; i < count; ++i) {
      if (!(mask & (1u << i))) continue;
      const auto& a = views[i];
      const auto& b = other.views[i];
      if (!a.resource || !a.generation || a.generation != b.generation || a.resource != b.resource ||
          std::memcmp(&a.desc, &b.desc, sizeof(a.desc)) != 0) return false;
    }
    return true;
  }
};

struct Candidate {
  Table table;
  int applied = -1;
};

// A heap rollover may resubmit the same material to a new destination.
// Keep each copy until root 11 identifies the one actually consumed.
struct Candidates {
  std::array<Candidate, 8> entries{};
  uint32_t size = 0;
  bool overflow = false;

  void Reset() { size = 0; overflow = false; }

  Candidate* Add(const Table& table) {
    if (size == entries.size()) {
      overflow = true;
      return nullptr;
    }
    auto& entry = entries[size++];
    entry.table = table;
    entry.applied = -1;
    return &entry;
  }

  const Candidate* Bound(TokenBinding binding, void* list) const {
    if (overflow) return nullptr;
    for (uint32_t i = size; i != 0; --i) {
      const auto& entry = entries[i - 1];
      if (binding.Matches(list, entry.table.destination)) return &entry;
    }
    return nullptr;
  }
};

inline bool Compatible(DXGI_FORMAT resource, DXGI_FORMAT view) {
  if (resource == view) return resource != DXGI_FORMAT_UNKNOWN;
  switch (resource) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return view == DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC7_TYPELESS: return view == resource + 1 || view == resource + 2;
    default: return false;
  }
}

inline bool ReplacementView(D3D12_SHADER_RESOURCE_VIEW_DESC& desc, DXGI_FORMAT format,
                            uint32_t layers, uint32_t mips) {
  if (!mips || !layers || !Compatible(format, desc.Format)) return false;
  if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
    if (layers != 1 || desc.Texture2D.PlaneSlice) return false;
    desc.Texture2D = {0, mips, 0, 0.f};
  } else if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
    if (desc.Texture2DArray.ArraySize != layers || desc.Texture2DArray.FirstArraySlice ||
        desc.Texture2DArray.PlaneSlice) return false;
    desc.Texture2DArray = {0, mips, 0, layers, 0, 0.f};
  } else return false;
  return true;
}
}  // namespace table_route

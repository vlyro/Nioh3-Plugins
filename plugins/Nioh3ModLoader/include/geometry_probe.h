#pragma once

#include <cstdint>
#include <charconv>
#include <cstdio>
#include <string>
#include <iterator>
#include <string_view>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace geometry_probe {
inline bool IsStrideField(std::string_view compactName) {
  return compactName == "stride" || compactName == "vb0stride";
}

inline std::string KeyText(uint64_t key) {
  if (!key) return {};
  char text[19]{};
  std::snprintf(text, sizeof(text), "0x%016llX", static_cast<unsigned long long>(key));
  return text;
}

struct Identity {
  uint64_t key = 0, generation = 0;
  bool operator==(const Identity&) const = default;
};

inline bool Exportable(Identity before, Identity after, bool stable) {
  return stable && before.key && before.generation && before == after;
}

inline bool CanHide(uint64_t owner, uint64_t applied, uint64_t target, uint64_t armed) {
  return owner && owner == applied && target && target == armed;
}

inline uint64_t ParseKey(std::string_view text) {
  if (text.starts_with("0x") || text.starts_with("0X")) text.remove_prefix(2);
  if (text.empty() || text.size() > 16) return 0;
  uint64_t key = 0;
  const auto end = text.data() + text.size();
  auto parsed = std::from_chars(text.data(), end, key, 16);
  return parsed.ec == std::errc{} && parsed.ptr == end ? key : 0;
}

struct Pair {
  uintptr_t vb, ib;
  bool operator==(const Pair&) const = default;
};

inline bool MatchesListSwitch(uintptr_t actualList, uintptr_t currentList, Pair armed, Pair current,
                              uint32_t stride, uint32_t currentStride, uint32_t offset) {
  return actualList && actualList == currentList && armed == current && stride == currentStride && !offset;
}

// A transient draw address, not part of the persistent GeometryKey. Several
// objects can share both views and even have the same local packet ordinal.
struct PacketBinding {
  Pair pair;
  uint32_t start, count;
  bool operator==(const PacketBinding&) const = default;
};

// A view address can be reused after a reload. Check its backing resources
// and layout against the assembly snapshot before using it.
inline uint64_t Field(uintptr_t object, uintptr_t offset, uint32_t bytes) {
  uint64_t value = 0;
  std::memcpy(&value, reinterpret_cast<const void*>(object + offset), bytes);
  return value;
}

struct Fingerprint {
  uintptr_t vbResource;
  uint64_t vbSize;
  uintptr_t ibResource;
  uint32_t ibSize, ibFormat;
  bool operator==(const Fingerprint&) const = default;

  static Fingerprint Capture(Pair p) {
    return {Field(p.vb, 0x10, 8), Field(p.vb, 0x58, 8), Field(p.ib, 0x10, 8),
            static_cast<uint32_t>(Field(p.ib, 0x48, 4)), static_cast<uint32_t>(Field(p.ib, 0x4C, 4))};
  }
};

struct Record {
  Pair pair;
  uint64_t key;
  uint32_t tag, object, packet;
  uint32_t count, start;
  Fingerprint source;
  uint64_t generation;
  PacketBinding Binding() const { return {pair, start, count}; }
  bool Allows(uint32_t drawCount, uint32_t drawStart, uint32_t stride, uint32_t offset) const {
    const auto bytes = source.ibFormat == 42 ? 4u : source.ibFormat == 57 ? 2u : 0u;
    return bytes && count && drawCount == count && drawStart == start && !offset && stride &&
           source.vbResource && source.ibResource && source.vbSize >= stride &&
           source.vbSize <= UINT32_MAX && uint64_t(start) + count <= source.ibSize / bytes;
  }
};

struct Hash {
  size_t operator()(const PacketBinding& b) const noexcept {
    // Fold the aligned pointers and both halves of the range into the low bucket bits.
    uint64_t h = (b.pair.vb >> 4) ^ (b.pair.ib << 13) ^ (uint64_t(b.start) << 32) ^ b.count;
    h = (h ^ (h >> 30)) * 0xBF58476D1CE4E5B9ull;
    h = (h ^ (h >> 27)) * 0x94D049BB133111EBull;
    return h ^ (h >> 31);
  }
};
class Index {
  uint64_t sequence = 0;
  struct Entry { uintptr_t model; Record record; };
  std::unordered_map<uintptr_t, std::vector<Record>> models;
  std::unordered_multimap<PacketBinding, Entry, Hash> bindings;
  std::unordered_multimap<uint64_t, PacketBinding> keys;
 public:
  size_t Size() const { return models.size(); }
  size_t Records() const { return bindings.size(); }
  const Record* Unique(uint64_t key) const {
    auto [i,end] = keys.equal_range(key);
    if (i == end || std::next(i) != end) return nullptr;
    auto [a,b] = bindings.equal_range(i->second);
    if (a == b || std::next(a) != b) return nullptr;
    return &a->second.record;
  }
  bool Present(uint64_t key) const { return keys.contains(key); }
  const Record* Lookup(PacketBinding binding) const {
    auto it = bindings.find(binding);
    return it == bindings.end() ? nullptr : Unique(it->second.record.key);
  }
  bool Remove(uintptr_t model) {
    auto it = models.find(model);
    if (it == models.end()) return false;
    for (const auto& r : it->second) {
      auto [a,b] = bindings.equal_range(r.Binding());
      for (; a != b; ++a) {
        if (a->second.model == model) { bindings.erase(a); break; }
      }
      auto [c,d] = keys.equal_range(r.key);
      for (; c != d; ++c) {
        if (c->second == r.Binding()) { keys.erase(c); break; }
      }
    }
    models.erase(it);
    return true;
  }
  void Publish(uintptr_t model, std::vector<Record> records) {
    Remove(model);
    if (records.empty()) return;
    for (auto& r : records) r.generation = ++sequence;
    const auto& saved = models.emplace(model, std::move(records)).first->second;
    for (const auto& r : saved) {
      bindings.emplace(r.Binding(), Entry{model,r});
      keys.emplace(r.key,r.Binding());
    }
  }
};

void Install() noexcept;
Identity Identify(Pair pair, uint32_t count, uint32_t start, uint32_t stride) noexcept;
using Listener = void (*)(const Index&);
void Watch(Listener listener);
void Log() noexcept;
}  // namespace geometry_probe

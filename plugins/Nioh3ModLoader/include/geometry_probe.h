#pragma once

#include <cstdint>
#include <charconv>
#include <cstdio>
#include <string>
#include <iterator>
#include <string_view>
#include "source_set.h"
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

// A transient draw address, not part of the persistent GeometryKey. Several
// objects can share both views and even have the same local packet ordinal.
struct PacketBinding {
  Pair pair;
  uint32_t start, count;
  bool operator==(const PacketBinding&) const = default;
};

struct Signature {
  uint64_t vb, ib;
  bool operator==(const Signature&) const = default;
};

struct Record {
  Pair pair;
  uint64_t key;
  uint32_t tag, object, packet;
  uint32_t count, start;
  SourcePair source;
  uint64_t generation;
  PacketBinding Binding() const { return {pair, start, count}; }
  bool FitsPackage(uint32_t expectedStride, uint32_t expectedCount, uint32_t expectedStart,
                   uint32_t drawStride) const {
    return expectedStride == drawStride && (!expectedCount || (count == expectedCount && start == expectedStart));
  }
  bool Allows(uint32_t drawCount, uint32_t drawStart, uint32_t stride, uint32_t offset) const {
    const auto bytes = source.ibFormat == 42 ? 4u : source.ibFormat == 57 ? 2u : 0u;
    return bytes && count && drawCount == count && drawStart == start && !offset && stride &&
           source.vbResource && source.ibResource && source.vbSize >= stride &&
           source.vbSize <= UINT32_MAX && uint64_t(start) + count <= source.ibSize / bytes;
  }
};

enum class Result { Missing, Ambiguous, Learned, Match, Changed, Conflict, Different, Untrained };

struct Hash {
  size_t operator()(const Signature& p) const noexcept {
    return p.vb ^ (p.ib + (p.vb << 6) + (p.vb >> 2));
  }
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
  std::unordered_map<Signature, uint64_t, Hash> learned;
  std::unordered_map<uint64_t, Signature> owners;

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
  Result Compare(PacketBinding binding, Signature expected, bool accepted, Record& out) {
    const auto* record = Lookup(binding);
    if (!record) return bindings.contains(binding) ? Result::Ambiguous : Result::Missing;
    out = *record;
    auto found = learned.find(expected);
    if (!accepted) {
      if (found == learned.end()) return Result::Untrained;
      return found->second == out.key ? Result::Conflict : Result::Different;
    }
    if (auto owner = owners.find(out.key); owner != owners.end() && owner->second != expected)
      return Result::Conflict;
    if (found != learned.end()) return found->second == out.key ? Result::Match : Result::Changed;
    learned.emplace(expected,out.key);
    owners.emplace(out.key,expected);
    return Result::Learned;
  }
};

void Install() noexcept;
Identity Identify(Pair pair, uint32_t count, uint32_t start, uint32_t stride) noexcept;
using Listener = void (*)(const Index&);
void Watch(Listener listener);
void Compare(PacketBinding binding, Signature expected, bool accepted) noexcept;
void Log() noexcept;
}  // namespace geometry_probe

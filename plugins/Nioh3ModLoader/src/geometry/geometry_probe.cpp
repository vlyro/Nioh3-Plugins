#include "plugin.h"
#include "config.h"
#include "geometry_probe.h"
#include "geometry_signature.h"
#include <array>
#include <mutex>
#include <safetyhook.hpp>

namespace geometry_probe {
namespace {
Index index;
Listener changed = nullptr;
std::mutex guard;
std::atomic<bool> active{false};
std::atomic<uint64_t> faults{}, built{}, released{}, skipped{}, failed{};
SafetyHookMid assembled, cleanup;
constexpr const char* names[] = {"missing", "ambiguous", "learned", "match", "changed",
                                 "conflict", "different", "untrained"};
uint64_t results[std::size(names)]{};

template<class T = uintptr_t> T Read(uintptr_t address) {
  T value;
  std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
  return value;
}

// Capture while the engine owns the model. No worker dereferences a saved pointer.
std::vector<Record> Capture(uintptr_t model) {
  std::vector<Record> rows;
  const auto base = Read(model + 0xF8), tags = Read(model + 0x160);
  const auto n = Read<uint32_t>(model + 0x15C);
  const auto link = Read(model + 8);
  if (!base || !tags || !link || !n || n >= 512) return rows;
  const auto data = Read(link + 8);
  if (!data) return rows;
  const auto raw = GeometryHashBytes(reinterpret_cast<const void*>(data + 32), 32);
  const auto group = GeometryHashBytes(reinterpret_cast<const void*>(tags), n * 4);
  for (uint32_t j = 0; j < n; ++j) {
    const auto obj = base + j * 0x98;
    const auto is = Read(obj), vs = Read(obj + 16), ps = Read(obj + 0x58);
    const auto tag = Read<uint32_t>(tags + j * 4);
    if (!is || !vs || !ps || !tag || Read<uint32_t>(is + 4) != 0x14D ||
        Read<uint32_t>(vs + 4) != 0x14F) continue;
    const auto header = Read<uint32_t>(ps + 4);
    const auto num = header >> 8;
    if ((header & 0x3F) != 0x16 || !num || num >= 128) continue;
    const auto iv = Read(is + 8), vv = Read(vs + 8), packets = Read(ps + 8);
    if (!iv || !vv || !packets) continue;
    const auto ib = Read(iv), vb = Read(vv);
    if (!ib || !vb) continue;
    const auto vbSize = Read<uint64_t>(vb + 0x58);
    const auto ibSize = Read<uint32_t>(ib + 0x48);
    if (!vbSize || !ibSize) continue;
    for (uint32_t k = 0; k < num; ++k) {
      const auto p = packets + k * 64;
      if ((Read<uint32_t>(p + 12) >> 27) != 16 ||
          (Read<uint32_t>(p + 16) & 0xFFF0) != 0x1000) continue;
      const uint64_t words[] = {tag, j, k, raw, group, vbSize, ibSize};
      rows.push_back({{vb, ib}, GeometryHashBytes(words, sizeof(words)), tag, j, k,
                      Read<uint32_t>(p + 0x20), Read<uint32_t>(p + 0x1C),
                      SourceSet::Capture(vb, ib), 0});
    }
  }
  return rows;
}

void Remove(uintptr_t model) {
  std::lock_guard lock(guard);
  if (index.Remove(model)) {
    ++released;
    if (changed) changed(index);
  }
}

void OnAssembly(SafetyHookContext& ctx) {
  if (!active.load(std::memory_order_relaxed)) return;
  // Both branches converge before RDI is reused. SIL holds the success flag.
  try {
    Remove(ctx.rdi);
    if ((ctx.rsi & 255) != 1) { ++failed; return; }
    auto rows = Capture(ctx.rdi);
    if (rows.empty()) { ++skipped; return; }
    std::lock_guard lock(guard);
    index.Publish(ctx.rdi, std::move(rows));
    if (changed) changed(index);
    ++built;
  } catch (...) { ++faults; }
}

void OnCleanup(SafetyHookContext& ctx) {
  if (!active.load(std::memory_order_relaxed)) return;
  try { Remove(ctx.rcx); } catch (...) { ++faults; }
}
}  // namespace

void Watch(Listener listener) {
  std::lock_guard lock(guard);
  changed = listener;
  changed(index);
}

Identity Identify(Pair pair, uint32_t count, uint32_t start, uint32_t stride) noexcept {
  if (!active.load() || !g_config.geometryKeyRouting) return {};
  try {
    std::lock_guard lock(guard);
    const auto* r = index.Lookup({pair, start, count});
    if (r && r->Allows(count, start, stride, 0) && SourceSet::VbStillLive(r->source) &&
        SourceSet::IbStillLive(r->source)) return {r->key, r->generation};
  } catch (...) { ++faults; }
  return {};
}

void Install() noexcept {
  try {
    const auto finish = ResolveFn("Model assembly result",
        "BB 03 00 00 00 48 8D BD 10 01 00 00 49 2B FC 48 8B CF E8 ?? ?? ?? ?? 49", 0x68D445);
    const auto destroy = ResolveFn("Model cleanup",
        "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 20 BE 03 00 00 00 48 8D 05 38 8A 51 03", 0x68FFC8);
    if (finish && destroy && PatternMatchesAt(finish - 8, "41 8A F4 EB 03 41 8A F2") &&
        PatternMatchesAt(finish - 0x99, "E8 67 01 00 00 4C 8B 4D 18 48 8B D6")) {
      cleanup = safetyhook::create_mid(destroy, OnCleanup);
      if (cleanup) assembled = safetyhook::create_mid(finish, OnAssembly);
      active.store(assembled && cleanup);
    }
    _MESSAGE("%s: geometry probe active=%d GeometryKeyRouting=%d GeometryKeyAudit=%d", kPluginName,
             active.load(), g_config.geometryKeyRouting, g_config.geometryKeyAudit);
  } catch (...) { ++faults; }
}

void Compare(PacketBinding binding, Signature expected, bool accepted) noexcept {
  if (!active.load() || !expected.vb || !expected.ib) return;
  try {
    Record r{};
    Result result;
    uint64_t n;
    {
      std::lock_guard lock(guard);
      result = index.Compare(binding, expected, accepted, r);
      n = ++results[static_cast<size_t>(result)];
    }
    if (n <= 16 || result == Result::Learned || result == Result::Changed)
      _MESSAGE("%s: geometry probe %s accepted=%d tag=%08X:%u:%u key=%016llX vb=%llX ib=%llX expected=%llX:%llX",
               kPluginName, names[static_cast<size_t>(result)], accepted, r.tag, r.object, r.packet,
               r.key, binding.pair.vb, binding.pair.ib, expected.vb, expected.ib);
  } catch (...) { ++faults; }
}

void Log() noexcept {
  try {
    std::lock_guard lock(guard);
    _MESSAGE("%s: geometry probe active=%d built=%llu removed=%llu live=%zu records=%zu skipped=%llu failed=%llu faults=%llu missing=%llu ambiguous=%llu learned=%llu match=%llu changed=%llu conflict=%llu different=%llu untrained=%llu",
             kPluginName, active.load(), built.load(), released.load(), index.Size(), index.Records(),
             skipped.load(), failed.load(), faults.load(), results[0], results[1], results[2], results[3],
             results[4], results[5], results[6], results[7]);
  } catch (...) { ++faults; }
}
}  // namespace geometry_probe

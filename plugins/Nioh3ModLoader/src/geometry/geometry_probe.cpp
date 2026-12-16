#include "plugin.h"
#include "geometry_probe.h"
#include "geometry_signature.h"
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
                      Fingerprint::Capture({vb, ib}), 0});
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
  if (!active.load()) return {};
  try {
    std::lock_guard lock(guard);
    const auto* r = index.Lookup({pair, start, count});
    if (r && r->Allows(count, start, stride, 0) && Fingerprint::Capture(pair) == r->source)
      return {r->key, r->generation};
  } catch (...) { ++faults; }
  return {};
}

void Install() noexcept {
  try {
    const auto finish = ResolveFn("Model assembly result",
        "BB 03 00 00 00 48 8D BD 10 01 00 00 49 2B FC 48 8B CF E8 ?? ?? ?? ?? 49", 0x374F59);
    // RIP-relative addresses move between builds. The +0x270 member distinguishes
    // this destructor from the other three with the same register saves.
    const auto destroy = ResolveFn("Model cleanup",
        "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 20 BE 03 00 00 00 "
        "48 8D 05 ?? ?? ?? ?? 48 8B D9 48 89 01 48 8D 2D ?? ?? ?? ?? 48 81 C1 70 02 00 00", 0x6A1154);
    const bool validAssembly = finish && InsideText(finish - 0x99) &&
        PatternMatchesAt(finish - 8, "41 8A F4 EB 03 41 8A F2") &&
        PatternMatchesAt(finish - 0x99, "E8 ?? ?? ?? ?? 4C 8B 4D 18 48 8B D6 4C 8B 45 C8 48 8B CF E8");
    if (finish && !validAssembly) {
      _MESSAGE("%s: Model assembly result context changed - skipped", kPluginName);
    }
    if (validAssembly && destroy) {
      cleanup = safetyhook::create_mid(destroy, OnCleanup);
      if (cleanup) assembled = safetyhook::create_mid(finish, OnAssembly);
      active.store(assembled && cleanup);
    }
    _MESSAGE("%s: GeometryKey registry active=%d", kPluginName, active.load());
  } catch (...) { ++faults; }
}

void Log() noexcept {
  try {
    std::lock_guard lock(guard);
    _MESSAGE("%s: GeometryKey registry active=%d built=%llu removed=%llu live=%zu records=%zu skipped=%llu failed=%llu faults=%llu",
             kPluginName, active.load(), built.load(), released.load(), index.Size(), index.Records(),
             skipped.load(), failed.load(), faults.load());
  } catch (...) { ++faults; }
}
}  // namespace geometry_probe

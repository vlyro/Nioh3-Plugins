#include "model_identity.h"

#include <algorithm>
#include <memory>

namespace {

struct Entry {
  ModelDrawIdentity identity;
  uint32_t count = 0;
  uint32_t start = 0;
  uint32_t stride = 0;
  uintptr_t ib = 0;
  uintptr_t vb = 0;
};

using Registry = std::vector<Entry>;
std::atomic<std::shared_ptr<const Registry>> g_registry{std::make_shared<const Registry>()};

ModelDrawIdentity Find(uint32_t count, uint32_t start, uint32_t stride, uintptr_t ib, uintptr_t vb) {
  const auto registry = g_registry.load(std::memory_order_acquire);
  for (const Entry& entry : *registry) {
    if (entry.count == count && entry.start == start && entry.stride == stride && entry.ib == ib &&
        entry.vb == vb) {
      return entry.identity;
    }
  }

  ModelDrawIdentity result;
  bool ambiguous = false;
  for (const Entry& entry : *registry) {
    if (entry.count != count || entry.start != start || entry.stride != stride) continue;
    if (result.modelHash == 0) {
      result = entry.identity;
    } else if (result.modelHash != entry.identity.modelHash) {
      ambiguous = true;
      break;
    }
  }
  return ambiguous ? ModelDrawIdentity{} : result;
}

}  // namespace

void RegisterModelDrawIdentity(uint32_t modelHash, const std::vector<MeshAssetPart>& parts) {
  auto next = std::make_shared<Registry>();
  const auto current = g_registry.load(std::memory_order_acquire);
  for (const Entry& entry : *current) {
    if (entry.identity.modelHash != modelHash) next->push_back(entry);
  }
  const uint32_t partCount = static_cast<uint32_t>(parts.size());
  for (const MeshAssetPart& part : parts) {
    if (part.indexCount == 0 || part.vb[0] == 0 || part.ib == 0) continue;
    next->push_back({{modelHash, part.index, partCount}, part.indexCount, part.indexStart, part.stride,
                     part.ib, part.vb[0]});
  }
  g_registry.store(next, std::memory_order_release);
}

ModelDrawIdentity FindModelDrawIdentity(const Row& row) {
  return Find(row.count, row.start, row.stride, row.ib, row.vb[0]);
}

ModelDrawIdentity FindModelDrawIdentity(const DrawSample& sample, uint32_t count, uint32_t start) {
  return Find(count, start, sample.stride, sample.ib, sample.vb0);
}

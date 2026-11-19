#include "mesh_walk.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#include "config.h"
#include "mesh_mods.h"

namespace {

constexpr uint32_t kMaxCandidates = 1024;
constexpr uint64_t kMaxVertexBytes = 64ull * 1024 * 1024;
constexpr uint64_t kMaxIndexBytes = 64ull * 1024 * 1024;

struct Candidate {
  uintptr_t ib = 0;
  uintptr_t vb = 0;
  uint32_t count = 0;
  uint32_t start = 0;
  uint32_t stride = 0;
  uint32_t offset = 0;
  uint32_t hits = 0;
};

Candidate g_candidates[kMaxCandidates];
std::atomic<uint32_t> g_candidateCount{0};
std::atomic<int32_t> g_selected{-1};  // -1 = nothing hidden
DrawSample g_lastSample;

// Reading a live GPU buffer means reading memory the engine owns, so every range is checked
// against the page protection first: a mesh can be unloaded between the frame it was drawn
// and the moment the dump key is pressed.
bool ReadSafe(uintptr_t address, uint64_t size, std::vector<uint8_t>& out) {
  if (address == 0 || size == 0) return false;
  if (size > kMaxVertexBytes) return false;
  uintptr_t cursor = address;
  const uintptr_t end = address + size;
  while (cursor < end) {
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(reinterpret_cast<const void*>(cursor), &info, sizeof(info)) == 0) return false;
    if (info.State != MEM_COMMIT) return false;
    const DWORD protect = info.Protect & 0xFF;
    const bool readable = protect == PAGE_READONLY || protect == PAGE_READWRITE ||
                          protect == PAGE_WRITECOPY || protect == PAGE_EXECUTE_READ ||
                          protect == PAGE_EXECUTE_READWRITE || protect == PAGE_EXECUTE_WRITECOPY;
    if (!readable) return false;
    cursor = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
  }
  out.resize(static_cast<size_t>(size));
  std::memcpy(out.data(), reinterpret_cast<const void*>(address), static_cast<size_t>(size));
  return true;
}

// Largest index in the slice: that is what tells us how many vertices to take.
bool MaxIndex(const std::vector<uint8_t>& indices, bool index32, uint32_t& maxIndex) {
  maxIndex = 0;
  if (index32) {
    const size_t count = indices.size() / 4;
    const auto* data = reinterpret_cast<const uint32_t*>(indices.data());
    for (size_t i = 0; i < count; ++i) {
      if (data[i] > maxIndex) maxIndex = data[i];
    }
    return count != 0;
  }
  const size_t count = indices.size() / 2;
  const auto* data = reinterpret_cast<const uint16_t*>(indices.data());
  for (size_t i = 0; i < count; ++i) {
    if (data[i] > maxIndex) maxIndex = data[i];
  }
  return count != 0;
}

bool WriteFile(const std::filesystem::path& path, const void* data, size_t size) {
  FILE* file = nullptr;
  if (fopen_s(&file, path.string().c_str(), "wb") != 0 || file == nullptr) return false;
  const bool ok = size == 0 || std::fwrite(data, 1, size, file) == size;
  std::fclose(file);
  return ok;
}

std::filesystem::path DumpDirectory() {
  return PluginDirectory().parent_path() / "Mesh_Mods" / "_dump";
}

// Biggest meshes first: a character part has far more vertices than scenery clutter, and the
// index count is the cheapest ordering key available. Only the *order* is derived here - the
// selection itself is always a plain index into g_candidates, so the walk and the hide check
// can never disagree about which mesh is selected.
std::vector<uint32_t> SortedOrder() {
  const uint32_t total = g_candidateCount.load(std::memory_order_relaxed);
  std::vector<uint32_t> order(total);
  for (uint32_t i = 0; i < total; ++i) order[i] = i;
  std::sort(order.begin(), order.end(), [](uint32_t left, uint32_t right) {
    return g_candidates[left].count > g_candidates[right].count;
  });
  return order;
}

}  // namespace

void MeshWalkObserve(const DrawSample& sample, uint32_t count, uint32_t start) {
  if (!sample.ok || count < g_config.minCount) return;
  const uint32_t limit = g_candidateCount.load(std::memory_order_relaxed);
  for (uint32_t i = 0; i < limit; ++i) {
    Candidate& candidate = g_candidates[i];
    if (candidate.ib == sample.ib && candidate.vb == sample.vb0 && candidate.count == count &&
        candidate.start == start && candidate.stride == sample.stride) {
      candidate.hits = candidate.hits + 1;
      g_lastSample = sample;
      return;
    }
  }
  if (limit >= kMaxCandidates) return;
  Candidate& candidate = g_candidates[limit];
  candidate.ib = sample.ib;
  candidate.vb = sample.vb0;
  candidate.count = count;
  candidate.start = start;
  candidate.stride = sample.stride;
  candidate.hits = 1;
  g_lastSample = sample;
  g_candidateCount.store(limit + 1, std::memory_order_release);
}

bool MeshWalkShouldHide(const DrawSample& sample, uint32_t count, uint32_t start) {
  const int32_t selected = g_selected.load(std::memory_order_relaxed);
  if (selected < 0) return false;
  const uint32_t limit = g_candidateCount.load(std::memory_order_relaxed);
  if (static_cast<uint32_t>(selected) >= limit) return false;
  const Candidate& candidate = g_candidates[selected];
  return candidate.ib == sample.ib && candidate.count == count && candidate.start == start &&
         candidate.stride == sample.stride;
}

void MeshWalkStep() {
  const uint32_t total = g_candidateCount.load(std::memory_order_relaxed);
  if (total == 0) {
    _MESSAGE("%s: walk - no candidates yet, enter the scene first", kPluginName);
    return;
  }
  const std::vector<uint32_t> order = SortedOrder();

  const int32_t current = g_selected.load(std::memory_order_relaxed);
  int32_t position = -1;
  if (current >= 0) {
    for (uint32_t i = 0; i < total; ++i) {
      if (order[i] == static_cast<uint32_t>(current)) {
        position = static_cast<int32_t>(i);
        break;
      }
    }
  }
  ++position;
  if (static_cast<uint32_t>(position) >= total) {
    g_selected.store(-1, std::memory_order_relaxed);
    _MESSAGE("%s: walk - nothing hidden (%u candidates)", kPluginName, total);
    return;
  }
  const uint32_t chosen = order[static_cast<size_t>(position)];
  g_selected.store(static_cast<int32_t>(chosen), std::memory_order_relaxed);
  const Candidate& candidate = g_candidates[chosen];
  _MESSAGE("%s: walk %d/%u - count=%u stride=%u start=%u hits=%u", kPluginName, position + 1,
           total, candidate.count, candidate.stride, candidate.start, candidate.hits);
}

void MeshWalkDump() {
  const int32_t selected = g_selected.load(std::memory_order_relaxed);
  const uint32_t total = g_candidateCount.load(std::memory_order_relaxed);
  if (selected < 0 || static_cast<uint32_t>(selected) >= total) {
    _MESSAGE("%s: dump - walk to a candidate first (it has to be the hidden one)", kPluginName);
    return;
  }

  const Candidate& candidate = g_candidates[static_cast<size_t>(selected)];

  const bool index32 = g_config.ownIndex32;
  const uint64_t indexWidth = index32 ? 4ull : 2ull;
  const uint64_t indexBytes = static_cast<uint64_t>(candidate.count) * indexWidth;
  const uintptr_t indexStart = candidate.ib + static_cast<uintptr_t>(candidate.start) * indexWidth;

  std::vector<uint8_t> indices;
  if (indexBytes > kMaxIndexBytes || !ReadSafe(indexStart, indexBytes, indices)) {
    _MESSAGE("%s: dump - index buffer 0x%llX unreadable (%llu bytes)", kPluginName,
             static_cast<unsigned long long>(indexStart),
             static_cast<unsigned long long>(indexBytes));
    return;
  }
  uint32_t maxIndex = 0;
  if (!MaxIndex(indices, index32, maxIndex)) {
    _MESSAGE("%s: dump - index slice empty", kPluginName);
    return;
  }

  const uint64_t vertexCount = static_cast<uint64_t>(maxIndex) + 1;
  const uint64_t vertexBytes = vertexCount * candidate.stride;
  std::vector<uint8_t> vertices;
  if (candidate.stride == 0 || vertexBytes > kMaxVertexBytes ||
      !ReadSafe(candidate.vb, vertexBytes, vertices)) {
    _MESSAGE("%s: dump - vertex buffer 0x%llX unreadable (%llu bytes, stride %u)", kPluginName,
             static_cast<unsigned long long>(candidate.vb),
             static_cast<unsigned long long>(vertexBytes), candidate.stride);
    return;
  }

  const std::filesystem::path root = DumpDirectory();
  std::error_code error;
  std::filesystem::create_directories(root, error);
  const std::filesystem::path base = root / "part0";
  if (!WriteFile(base.string() + ".ib", indices.data(), indices.size()) ||
      !WriteFile(base.string() + ".vb", vertices.data(), vertices.size())) {
    _MESSAGE("%s: dump - could not write into %s", kPluginName, root.string().c_str());
    return;
  }

  // stride + index format, which is what the loader reads back.
  char fmt[128] = {};
  std::snprintf(fmt, sizeof(fmt), "stride: %u\nformat: %s\n", candidate.stride,
                index32 ? "R32_UINT" : "R16_UINT");
  WriteFile(base.string() + ".fmt", fmt, std::strlen(fmt));

  // The ini the modder keeps: Match is already the triple that identifies this mesh, so
  // nothing has to be looked up by hand.
  const std::filesystem::path ini = DumpDirectory().parent_path() / "MyMod" / "MyMod.ini";
  std::filesystem::create_directories(ini.parent_path(), error);
  char text[512] = {};
  std::snprintf(text, sizeof(text),
                "[MeshMod]\nEnabled=1\nParts=0\n\n[Part0]\nMatch=%u:%u:%u\n"
                "VertexBuffer=part0.vb\nIndexBuffer=part0.ib\nFormat=part0.fmt\n",
                candidate.count, candidate.stride, candidate.start);
  if (!WriteFile(ini, text, std::strlen(text))) {
    _MESSAGE("%s: dump - could not write %s", kPluginName, ini.string().c_str());
    return;
  }
  // The buffers are written next to the ini so the mod folder is ready to use.
  std::filesystem::copy_file(base.string() + ".vb", ini.parent_path() / "part0.vb", error);
  std::filesystem::copy_file(base.string() + ".ib", ini.parent_path() / "part0.ib", error);
  std::filesystem::copy_file(base.string() + ".fmt", ini.parent_path() / "part0.fmt", error);

  _MESSAGE("%s: dump - %.1f KB vertices (%llu x %u B), %llu indices -> %s",
           kPluginName, static_cast<double>(vertices.size()) / 1024.0,
           static_cast<unsigned long long>(vertexCount), candidate.stride,
           static_cast<unsigned long long>(indices.size() / indexWidth),
           ini.string().c_str());
}

void MeshWalkLog() {
  const uint32_t total = g_candidateCount.load(std::memory_order_relaxed);
  const int32_t selected = g_selected.load(std::memory_order_relaxed);
  _MESSAGE("%s: walk - %u candidates, hidden %s", kPluginName, total,
           selected < 0 ? "none" : std::to_string(selected + 1).c_str());
}

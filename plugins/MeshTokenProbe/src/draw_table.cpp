#include "draw_table.h"

#include <FileUtils.h>

#include <algorithm>

#include "config.h"
#include "replacement.h"

Row g_rows[kRowCount];
std::atomic<uint64_t> g_droppedSamples{0};
std::atomic<uint64_t> g_totalDraws{0};
std::atomic<uint64_t> g_filteredDraws{0};

std::atomic<uint64_t> g_tokA0{0};
std::atomic<uint64_t> g_tokA1{0};
std::atomic<uint64_t> g_tokA2{0};
std::atomic<uint64_t> g_tokA3{0};
std::atomic<uint64_t> g_tokA4{0};

namespace {

struct MarkerSlot {
  char text[kMarkerChars] = {};
};
MarkerSlot g_markers[kMarkerSlots];
std::atomic<uint32_t> g_markerCount{0};
std::atomic<uint32_t> g_currentMarker{0};  // id + 1, 0 = none

// One field read from the replay context. The caller is responsible for the
// try/catch: a bad pointer raises an access violation, which /EHa turns into a
// catchable exception. Keeping the guard at the caller means one EH frame per
// draw instead of one per field, which matters on the replay thread.
template <class T>
inline T Field(const void* ctx, uintptr_t offset) {
  return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(ctx) + offset);
}

inline uint32_t Mix(uint64_t value) {
  value ^= value >> 33;
  value *= 0xFF51AFD7ED558CCDull;
  value ^= value >> 33;
  value *= 0xC4CEB9FE1A85EC53ull;
  value ^= value >> 33;
  return static_cast<uint32_t>(value);
}

}  // namespace

uint32_t InternMarker(const char* text, size_t length) {
  if (text == nullptr || length == 0) return 0;
  if (length >= kMarkerChars) length = kMarkerChars - 1;

  char local[kMarkerChars] = {};
  for (size_t i = 0; i < length; ++i) {
    const char ch = text[i];
    local[i] = (ch >= 0x20 && ch < 0x7F) ? ch : '?';
  }

  const uint32_t count = g_markerCount.load(std::memory_order_relaxed);
  for (uint32_t i = 0; i < count; ++i) {
    if (std::strncmp(g_markers[i].text, local, kMarkerChars) == 0) return i + 1;
  }
  if (count >= kMarkerSlots) return 0;
  std::memcpy(g_markers[count].text, local, kMarkerChars);
  g_markerCount.store(count + 1, std::memory_order_release);
  return count + 1;
}

const char* MarkerName(uint32_t id) {
  if (id == 0 || id > g_markerCount.load(std::memory_order_acquire)) return "";
  return g_markers[id - 1].text;
}

void SetCurrentMarker(uint32_t id) {
  g_currentMarker.store(id, std::memory_order_relaxed);
}

uint32_t CurrentMarker() {
  return g_currentMarker.load(std::memory_order_relaxed);
}

DrawSample RecordDraw(uint32_t kind, const void* ctx, uint32_t topology, uint32_t start,
                      uint32_t count) {
  DrawSample sample;
  g_totalDraws.fetch_add(1, std::memory_order_relaxed);

  try {
    const uint32_t currentStride = Field<uint32_t>(ctx, kCtxVbStride);
    const uint32_t currentOffset = Field<uint32_t>(ctx, kCtxVbOffset);
    const uintptr_t ib = Field<uintptr_t>(ctx, kCtxBoundIb);

    uintptr_t vb[kStreamSlots] = {};
    uint32_t vbStride[kStreamSlots] = {};
    uint32_t slotCount = 0;
    for (int slot = 0; slot < kStreamSlots; ++slot) {
      vb[slot] = Field<uintptr_t>(ctx, kCtxVertexBuffer + static_cast<uintptr_t>(slot) * 8);
      const uint32_t header = Field<uint32_t>(ctx, kCtxVbHeader + static_cast<uintptr_t>(slot) * 4);
      vbStride[slot] = (header >> 24) & 0xFF;
      if (vb[slot] != 0) slotCount = static_cast<uint32_t>(slot) + 1;
    }

    const uint32_t marker = g_currentMarker.load(std::memory_order_relaxed);
    sample.stride = currentStride;
    sample.marker = marker;
    sample.ib = ib;
    sample.vb0 = vb[0];
    sample.ok = true;

    // UI quads (count 6) are ~80 % of the rows and would bury the meshes we want.
    if (count < g_config.minCount) {
      g_filteredDraws.fetch_add(1, std::memory_order_relaxed);
      return sample;
    }

    // `start` has to be part of the hash: this engine shares one big index buffer
    // across many meshes and uses a huge StartIndex as the offset into it, so rows
    // that differ only by `start` would otherwise pile into the same probe run and
    // exhaust kProbeLimit.
    const uint32_t hash = Mix(ib ^ (vb[0] * 3) ^ (static_cast<uint64_t>(count) << 24) ^
                              (static_cast<uint64_t>(currentStride) << 8) ^
                              (static_cast<uint64_t>(marker) << 48) ^
                              (static_cast<uint64_t>(start) * 0x9E3779B97F4A7C15ull) ^ kind);

    uint32_t index = hash % kRowCount;
    for (uint32_t probe = 0; probe < kProbeLimit; ++probe) {
      Row& row = g_rows[index];
      const uint32_t state = row.state.load(std::memory_order_acquire);

      if (state == kRowReady) {
        if (row.kind == kind && row.ib == ib && row.vb[0] == vb[0] && row.count == count &&
            row.start == start && row.stride == currentStride && row.marker == marker) {
          ++row.hits;
          row.lastSeen.store(GetTickCount64(), std::memory_order_release);
          sample.ok = true;
          return sample;
        }
      } else if (state == kRowEmpty) {
        row.state.store(kRowBuilding, std::memory_order_relaxed);
        row.hits = 1;
        row.lastSeen.store(GetTickCount64(), std::memory_order_release);
        row.kind = kind;
        row.marker = marker;
        row.count = count;
        row.start = start;
        row.topology = topology;
        row.stride = currentStride;
        row.offset = currentOffset;
        row.slotCount = slotCount;
        row.ib = ib;
        for (int slot = 0; slot < kStreamSlots; ++slot) {
          row.vb[slot] = vb[slot];
          row.vbStride[slot] = vbStride[slot];
        }
        row.state.store(kRowReady, std::memory_order_release);
        sample.ok = true;
        return sample;
      }
      index = (index + 1) % kRowCount;
    }
    g_droppedSamples.fetch_add(1, std::memory_order_relaxed);
    sample.ok = true;  // the sample was valid, only the table is full
  } catch (...) {
    sample.ok = false;
  }
  return sample;
}

void DumpDrawTable() {
  std::vector<const Row*> rows;
  rows.reserve(512);
  for (uint32_t i = 0; i < kRowCount; ++i) {
    if (g_rows[i].state.load(std::memory_order_acquire) == kRowReady) rows.push_back(&g_rows[i]);
  }
  std::sort(rows.begin(), rows.end(), [](const Row* a, const Row* b) {
    if (a->hits != b->hits) return a->hits > b->hits;
    return a->count < b->count;
  });

  _MESSAGE("%s: %zu distinct draws, %llu draw tokens, %llu filtered (<%u), %llu samples dropped, "
           "%u markers",
           kPluginName, rows.size(),
           static_cast<unsigned long long>(g_totalDraws.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_filteredDraws.load(std::memory_order_relaxed)),
           g_config.minCount,
           static_cast<unsigned long long>(g_droppedSamples.load(std::memory_order_relaxed)),
           g_markerCount.load(std::memory_order_acquire));
  _MESSAGE("%s: marker tokens A0=%llu A1=%llu A2=%llu A3=%llu A4=%llu", kPluginName,
           static_cast<unsigned long long>(g_tokA0.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_tokA1.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_tokA2.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_tokA3.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_tokA4.load(std::memory_order_relaxed)));
  {
    const int active = g_skipActive.load(std::memory_order_acquire);
    _MESSAGE("%s: skip %s, %u rule(s)", kPluginName, g_config.skipEnabled ? "ON" : "off",
             g_skipCount[active].load(std::memory_order_acquire));
  }
  {
    _MESSAGE("%s: replace %s%s, from %u:%u vb=0x%llX ib=0x%llX -> with %u:%u vb=0x%llX ib=0x%llX, "
             "swapped vb=%llu ib=%llu draws=%llu",
             kPluginName,
             (g_config.replaceEnabled || g_ownActive.load(std::memory_order_acquire)) ? "ON" : "off",
             g_ownActive.load(std::memory_order_acquire) ? " (own geometry)" : "",
             g_config.fromCount,
             g_config.fromStride,
             static_cast<unsigned long long>(g_repl.fromVb.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_repl.fromIb.load(std::memory_order_relaxed)),
             g_config.withCount, g_config.withStride,
             static_cast<unsigned long long>(g_repl.withVb.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_repl.withIb.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_repl.swappedVb.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_repl.swappedIb.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_repl.swappedDraws.load(std::memory_order_relaxed)));
  }
  _MESSAGE("%s: # | kind | hits | count start | stride off | slots | marker | ib | vb0 | vb1 | vb2",
           kPluginName);

  const int shown = std::min<int>(std::max<int>(g_config.topN, 0), static_cast<int>(rows.size()));
  for (int i = 0; i < shown; ++i) {
    const Row& row = *rows[static_cast<size_t>(i)];
    _MESSAGE("%s: %d | %s | %llu | %u %u | %u %u | %u | %s | 0x%llX | 0x%llX | 0x%llX | 0x%llX", kPluginName,
             i, row.kind == 1 ? "6A" : "69", static_cast<unsigned long long>(row.hits), row.count,
             row.start, row.stride, row.offset, row.slotCount, MarkerName(row.marker),
             static_cast<unsigned long long>(row.ib), static_cast<unsigned long long>(row.vb[0]),
             static_cast<unsigned long long>(row.vb[1]), static_cast<unsigned long long>(row.vb[2]));
  }

  std::error_code error;
  const std::filesystem::path csvPath =
      FileUtils::GetExecutableDirectory() / "logs" / (std::string(kPluginName) + "_draws.csv");
  std::filesystem::create_directories(csvPath.parent_path(), error);

  FILE* file = nullptr;
  if (fopen_s(&file, csvPath.string().c_str(), "wb") == 0 && file != nullptr) {
    std::fprintf(file,
                 "rank,kind,hits,count,start,topology,stride,offset,slots,marker,ib,vb0,vb1,vb2,"
                 "stride0,stride1,stride2\n");
    for (size_t i = 0; i < rows.size(); ++i) {
      const Row& row = *rows[i];
      std::fprintf(file, "%zu,%s,%llu,%u,%u,%u,%u,%u,%u,\"%s\",0x%llX,0x%llX,0x%llX,0x%llX,%u,%u,%u\n", i,
                   row.kind == 1 ? "6A" : "69", static_cast<unsigned long long>(row.hits), row.count,
                   row.start, row.topology, row.stride, row.offset, row.slotCount, MarkerName(row.marker),
                   static_cast<unsigned long long>(row.ib), static_cast<unsigned long long>(row.vb[0]),
                   static_cast<unsigned long long>(row.vb[1]), static_cast<unsigned long long>(row.vb[2]),
                   row.vbStride[0], row.vbStride[1], row.vbStride[2]);
    }
    std::fclose(file);
    _MESSAGE("%s: wrote %zu rows to %s", kPluginName, rows.size(), csvPath.string().c_str());
  } else {
    _MESSAGE("%s: could not write %s", kPluginName, csvPath.string().c_str());
  }
}

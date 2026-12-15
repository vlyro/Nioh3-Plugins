#include <cstdlib>
#include "config.h"
#include "table_route.h"
#include "frame_stats.h"
#include "geometry_probe.h"
#include "descriptor_probe.h"

static void RunBatchCaptureTests() {
  DrawBoundTexture a{};
  a.drawCount = 9834;
  a.drawVb = 1;
  a.drawIb = 2;
  a.resource = 3;
  a.pipeline = 4;
  auto b = a;
  if (!a.SameCapture(b)) std::abort();
  b.drawCount = 468;
  if (a.SameCapture(b)) std::abort();
  b = a;
  b.drawStart = 192;
  if (a.SameCapture(b)) std::abort();
  b = a;
  b.drawVb++;
  if (a.SameCapture(b)) std::abort();
  b = a;
  b.drawIb++;
  if (a.SameCapture(b)) std::abort();
  b = a;
  b.shaderRegister++;
  if (a.SameCapture(b)) std::abort();
}

static void RunSharedPacketTests() {
  using namespace geometry_probe;
  const Pair pair{0x1000, 0x2000};
  const Record a{pair, 0xBDD211FE2838412Bull, 0x653FF1CB, 0, 0, 264, 0};
  const Record b{pair, 0x3859C51BE8AB811Aull, 0xC6928E6A, 1, 0, 234, 264};
  const Record c{pair, 0x836C1C6EB757E89Dull, 0x27E52B09, 2, 0, 126, 498};
  Index index;
  index.Publish(1, {a, b, c});
  auto check = [&](const Record& r) {
    const auto* found = index.Lookup(r.Binding());
    if (!found || found->key != r.key || index.Unique(r.key) != found) std::abort();
    return found->generation;
  };
  check(a);
  const auto generation = check(b);
  check(c);
  if (index.Lookup({pair, 264, 126}) || index.Lookup({pair, 0, 624}) ||
      index.Lookup({{pair.vb, 0x3000}, 264, 234})) std::abort();
  Record other = b;
  other.key = 99;
  index.Publish(2, {other});
  if (index.Lookup(b.Binding()) || index.Unique(b.key) || index.Unique(other.key)) std::abort();
  check(a);
  check(c);
  index.Remove(2);
  if (check(b) != generation) std::abort();
  other.start = 0;
  index.Publish(2, {other});
  check(a);
  check(other);
  other.key = a.key;
  index.Publish(2, {other});
  if (index.Lookup(a.Binding()) || index.Lookup(other.Binding())) std::abort();
  index.Remove(2);
  index.Publish(1, {b});
  if (check(b) == generation || index.Lookup(a.Binding()) || index.Lookup(c.Binding())) std::abort();
  index.Remove(1);
  if (index.Records() || index.Present(b.key)) std::abort();
}

static void RunGeometryProbeTests() {
  using namespace geometry_probe;
  static_assert(!Config{}.geometryIdentityProbe);
  static_assert(Config{}.geometryKeyRouting && Config{}.applyGeometry);
  static_assert(!Config{}.geometryKeyAudit);
  if (!IsStrideField("vb0stride") || !IsStrideField("stride") || IsStrideField("vb1stride")) std::abort();
  if (KeyText(0) != "" || KeyText(1) != "0x0000000000000001" ||
      ParseKey(KeyText(0x55103588237F4F35ull)) != 0x55103588237F4F35ull) std::abort();
  if (!CanHide(1946,1946,1945,1945) || CanHide(0,0,1,1) || CanHide(2,1,3,3) ||
      CanHide(2,2,4,3) || CanHide(2,2,0,0)) std::abort();
  if (ParseKey("0xB4D09E2DED2A6812") != 0xB4D09E2DED2A6812ull || ParseKey("ff") != 255 ||
      ParseKey("0x") || ParseKey("1z") || ParseKey("-1") || ParseKey("10000000000000000")) std::abort();
  Index index;
  Record out{};
  const Signature expected{11, 12};
  const Pair a{1, 2}, b{3, 4};
  auto check = [&](Pair p, bool accepted, Result wanted) {
    if (index.Compare({p,0,0}, expected, accepted, out) != wanted) std::abort();
  };
  check(a, true, Result::Missing);
  index.Publish(1, {{a, 42}});
  if (index.Lookup({a,0,0}) != index.Unique(42) || index.Lookup({b,0,0})) std::abort();
  if (!index.Unique(42) || index.Unique(42)->pair != a) std::abort();
  const auto generation = index.Unique(42)->generation;
  check(a, false, Result::Untrained);
  check(a, true, Result::Learned);
  index.Publish(2, {{b, 42}});
  if (index.Lookup({a,0,0}) || index.Lookup({b,0,0})) std::abort();
  if (index.Unique(42)) std::abort();
  check(b, true, Result::Ambiguous);
  index.Remove(1);
  check(b, true, Result::Match);
  check(b, false, Result::Conflict);
  if (index.Compare({b,0,0}, {11, 13}, true, out) != Result::Conflict) std::abort();
  index.Publish(2, {{b, 43}, {b, 44}});
  if (index.Lookup({b,0,0})) std::abort();
  if (index.Unique(43) || index.Unique(44)) std::abort();
  check(b, true, Result::Ambiguous);
  index.Publish(2, {{a, 45}});
  if (index.Unique(42) || !index.Unique(45) || index.Unique(45)->generation == generation) std::abort();
  Record r = *index.Unique(45);
  r.count = 3;
  r.start = 1;
  if (!r.FitsPackage(32,0,0,32) || !r.FitsPackage(32,3,1,32) || r.FitsPackage(32,0,0,116) ||
      r.FitsPackage(32,3,0,32) || r.FitsPackage(32,1,1,32)) std::abort();
  r.source = {1, 2, 3, 96, 4, 8, 57};
  if (!r.Allows(3, 1, 32, 0) || r.Allows(3, 1, 32, 4) || r.Allows(3, 0, 32, 0) ||
      r.Allows(4, 1, 32, 0) || r.Allows(3, 1, 0, 0)) std::abort();
  r.source.ibFormat = 42;
  if (r.Allows(3, 1, 32, 0)) std::abort();
  r.start = UINT32_MAX;
  if (r.Allows(3, UINT32_MAX, 32, 0)) std::abort();
  check(b, true, Result::Missing);
  check(a, false, Result::Different);
  check(a, true, Result::Changed);
  index.Remove(2);
  if (index.Size() || index.Records()) std::abort();
}

static void RunTableRouteTests() {
  using namespace table_route;
  static_assert(Config{}.textureTableRouting && Config{}.applyTextures && !Config{}.frameStats);
  static_assert(BenchTextures(BenchMode::Normal) && BenchTextures(BenchMode::A));
  static_assert(!BenchTextures(BenchMode::B) && !BenchTextures(BenchMode::C));
  static_assert(NextBenchMode(BenchMode::A) == BenchMode::B);
  static_assert(NextBenchMode(BenchMode::B) == BenchMode::C);
  static_assert(NextBenchMode(BenchMode::C) == BenchMode::Normal);
  static_assert(MaterialPass(0x1E701BDDB429E429ull, 19, 0x7003f) == 0x3235A3E183BC0C3Aull);
  static_assert(MaterialPass(0xA8BAF93C3B8AC47Dull, 19, 0x7003f) == 0x5887A9E3DD39FFD4ull);
  static_assert(MaterialPass(0xA8BAF93C3B8AC47Dull, 2, 3) == 0xA8BAF93C3B8AC47Dull);
  static_assert(MaterialPass(0x1E701BDDB429E429ull, 19, 3) == 0x1E701BDDB429E429ull);
  static_assert(MaterialPass(123, 19, 0x7003f) == 123);
  auto check = [](bool ok) { if (!ok) std::abort(); };
  PresentWindow window;
  check(window.Fps(1000) == 0);
  for (int i = 1; i <= 101; ++i) window.Record(i * 10);
  check(window.count == 100 && window.Fps(1000) == 100 && window.P99Ms(1000) == 10);
  window.Record(1040);
  window.Record(1090);
  check(window.P99Ms(1000) == 30);
  ViewPages pages;
  for (uintptr_t i = 0; i < 19; ++i) pages.Store(251 * 32 + 8 + i * 32, 32, {i + 1, {}, 42});
  pages.Copy(510 * 32, 251 * 32 + 8, 19, 32);
  for (uintptr_t i = 0; i < 19; ++i) {
    const auto* view = pages.Find((510 + i) * 32, 32);
    check(view && view->resource == i + 1 && view->generation != 0);
  }
  pages.Copy(510 * 32, 900 * 32, 19, 32);
  check(!pages.Find(510 * 32, 32)->resource && !pages.Find(528 * 32, 32)->resource);
  pages.Copy(510 * 32, 251 * 32 + 8, 19, 32);
  pages.Store(510 * 32, 32, {45, {}, 43});
  pages.ClearCopies();
  check(pages.Find(510 * 32, 32)->resource == 45 && !pages.Find(528 * 32, 32)->resource);
  check(pages.Find(251 * 32 + 8, 32)->generation == 42);
  // The GPU gets the scratch table, but F12 must resolve the engine source.
  ViewPages originals;
  originals.Store(32, 32, {10, {}, 1});
  originals.Store(64, 32, {20, {}, 2});
  originals.Copy(96, 32, 1, 32);
  originals.Copy(128, 96, 1, 32);
  check(originals.Find(128, 32)->resource == 10);
  originals.Store(32, 32, {});
  originals.Copy(96, 32, 1, 32);
  check(!originals.Find(96, 32)->resource && originals.Find(128, 32)->resource == 10);
  Table a{};
  a.source = 1;
  a.destination = 10;
  a.count = 19;
  check(!a.Matches(a));
  for (auto& v : a.views) { v.resource = 2; v.generation = 3; }
  check(!a.IsMaterial());
  for (auto& v : a.views) v.desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  check(!a.IsMaterial());
  a.views[5].desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  check(a.IsMaterial());
  Table b = a;
  TokenBinding binding{&a, a.destination};
  check(binding.Matches(&a, a.destination));
  check(!binding.Matches(&b, a.destination));
  check(!binding.Matches(&a, a.destination + 32));
  binding = {};
  check(!binding.Matches(&a, a.destination));
  b.destination = 100;
  Candidates copies;
  copies.Add(a)->applied = 3;
  copies.Add(b)->applied = 4;
  check(copies.Bound({&a, 100}, &a)->applied == 4);
  check(copies.Bound({&a, 10}, &a)->applied == 3);
  check(!copies.Bound({&a, 100}, &b));
  check(!copies.Bound({&a, 200}, &a));
  copies.Add(b);
  check(copies.Bound({&a, 100}, &a)->applied == -1);
  while (copies.Add(b)) {}
  check(copies.overflow && !copies.Bound({&a, 100}, &a));
  copies.Reset();
  check(!copies.overflow && !copies.Bound({&a, 10}, &a));
  check(a.Matches(b));
  b.views[17].generation++;
  check(!a.Matches(b));
  b.count = 2;
  check(!a.Matches(b));
  a.count = 2;
  check(a.IsMaterial());
  Table cbv{};
  cbv.count = 2;
  cbv.source = 1;
  cbv.destination = 2;
  check(!cbv.IsMaterial());
  check(a.Matches(b));
  b.views[0].resource++;
  check(!a.Matches(b));
  D3D12_SHADER_RESOURCE_VIEW_DESC d{};
  d.Format = DXGI_FORMAT_BC7_UNORM_SRGB;
  d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
  d.Texture2DArray.ArraySize = 1;
  check(ReplacementView(d, DXGI_FORMAT_BC7_TYPELESS, 1, 9));
  check(d.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY && d.Texture2DArray.MipLevels == 9);
  check(!ReplacementView(d, DXGI_FORMAT_BC7_TYPELESS, 12, 9));
  check(!ReplacementView(d, DXGI_FORMAT_BC1_TYPELESS, 1, 9));
  d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  check(!ReplacementView(d, DXGI_FORMAT_BC7_TYPELESS, 1, 9));
}

void RunDrawSelectionTests();
void RunDdsExportCoverageTests();
void RunSourceSetTests();

int main() {
  RunSharedPacketTests();
  RunBatchCaptureTests();
  RunGeometryProbeTests();
  RunTableRouteTests();
  RunDrawSelectionTests();
  RunDdsExportCoverageTests();
  RunSourceSetTests();
  return 0;
}

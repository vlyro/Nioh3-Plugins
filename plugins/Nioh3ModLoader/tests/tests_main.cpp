#include <cstdlib>
#include "config.h"
#include "table_route.h"
#include "frame_stats.h"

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
  RunTableRouteTests();
  RunDrawSelectionTests();
  RunDdsExportCoverageTests();
  RunSourceSetTests();
  return 0;
}

#include <cstdint>
#include <cstdlib>
#include <iostream>

#include "dds_export.h"

namespace {

void CheckCoverage(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAILED: " << message << '\n';
    std::exit(1);
  }
}

}  // namespace

void RunDdsExportCoverageTests() {
  DdsImage complete;
  complete.mip0TileCount = 8;
  DdsImage withZeroTiles = complete;
  withZeroTiles.zeroMip0Tiles = 1;
  CheckCoverage(complete != withZeroTiles, "snapshot equality includes tile coverage");
  DdsImage snapshot = complete;
  snapshot.pixels = {1, 2, 3};
  auto candidate = snapshot;
  CheckCoverage(snapshot == candidate, "identical snapshots are stable");
  candidate.pixels.back() ^= 1;
  CheckCoverage(snapshot != candidate, "a single changed bit prevents snapshot reuse");
  candidate = snapshot;
  ++candidate.mips;
  CheckCoverage(snapshot != candidate, "snapshot equality includes the mip layout");

  uint64_t resource = 0;
  uint32_t zeroTiles = 0;
  uint32_t total = 0;
  bool failed = false;
  DdsExportCoverage coverage;
  coverage.Add(0x1000, withZeroTiles);
  complete.mip0TileCount = 16;
  coverage.Add(0x2000, complete);
  coverage.OverlayReport(resource, zeroTiles, total, failed);
  CheckCoverage(coverage.issues == 0 && !failed, "zero tiles alone are not an export failure");
  CheckCoverage(resource == 0x1000 && zeroTiles == 1 && total == 8,
                "a later complete texture cannot erase the factual zero-tile report");
  coverage.Fail();
  coverage.Add(0x3000, withZeroTiles);
  coverage.Add(0x4000, complete);
  coverage.OverlayReport(resource, zeroTiles, total, failed);
  CheckCoverage(coverage.issues == 1 && coverage.unverified == 2 && failed && total == 0,
                "a batch retains earlier failures and counts unverified textures separately");

  DdsExportCoverage laterZeroTiles;
  laterZeroTiles.Add(0x1000, complete);
  laterZeroTiles.Add(0x2000, withZeroTiles);
  laterZeroTiles.OverlayReport(resource, zeroTiles, total, failed);
  CheckCoverage(laterZeroTiles.issues == 0 && !failed && resource == 0x2000 && zeroTiles == 1 &&
                    total == 8,
                "a later zero-tile texture is reported with its own coverage");

  DdsExportCoverage completeOnly;
  completeOnly.Add(0x1000, complete);
  completeOnly.OverlayReport(resource, zeroTiles, total, failed);
  CheckCoverage(completeOnly.issues == 0 && !failed && resource == 0x1000 && zeroTiles == 0 &&
                    total == 16,
                "a complete export retains its OK coverage report");

  DdsExportCoverage readFailure;
  readFailure.Add(0x1000, complete);
  readFailure.Fail();
  readFailure.OverlayReport(resource, zeroTiles, total, failed);
  CheckCoverage(readFailure.issues == 1 && failed && resource == 0 && zeroTiles == 0 && total == 0,
                "a read or write failure is reported as incomplete");

  DdsExportCoverage empty;
  empty.OverlayReport(resource, zeroTiles, total, failed);
  CheckCoverage(empty.issues == 0 && !failed && resource == 0 && zeroTiles == 0 && total == 0,
                "an export without coverage data does not claim tile completeness");
}

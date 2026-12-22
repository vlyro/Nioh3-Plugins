#pragma once

#include <cstddef>
#include <cstdint>

namespace bossrush {

// AOB first; if AOB has zero matches anywhere, checks exeBase+rva against the
// same pattern (wildcards allow RIP/E8 displacements). Refuses ambiguous AOBs.
// Returns 0 on failure. ambiguous is set true only when AOB matched >1 times.
std::uintptr_t ResolveCodeAddress(const char* name, const char* pattern,
                                  std::uintptr_t fallbackRva, bool& ambiguous);

// Matches an IDA pattern ("48 8B ??") directly at memory address addr.
bool MatchIdaPatternAt(std::uintptr_t addr, const char* pattern);

}  // namespace bossrush

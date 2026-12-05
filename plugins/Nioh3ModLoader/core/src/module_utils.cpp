// Address resolution for the plugin.
//
// Everything the plugin calls or hooks lives at a fixed rva from the game module,
// resolved once at initialize. Two rules keep that honest:
//   * an address is only accepted when it lies inside .text, so a moved rva fails
//     loudly instead of pointing into data;
//   * a byte signature is preferred where one exists (see ResolveFn), because a
//     signature survives a rebuild that shifts the function.
#include "plugin.h"

#include <HookUtils.h>

extern char g_iniPath[MAX_PATH];

std::filesystem::path PluginDirectory() {
  return std::filesystem::path(g_iniPath).parent_path();
}

bool InsideText(uintptr_t address) {
  try {
    const auto range = HookUtils::GetModuleTextSectionRange(GetModuleHandleW(nullptr));
    if (!range.has_value()) return false;
    return address >= range->start && address < range->start + range->size;
  } catch (...) {
    return false;
  }
}

uintptr_t Resolve(uintptr_t rva, const char* name) {
  const uintptr_t address = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) + rva;
  if (!InsideText(address)) {
    _MESSAGE("%s: %s rva 0x%llX is outside .text - skipped", kPluginName, name,
             static_cast<unsigned long long>(rva));
    return 0;
  }
  return address;
}

uintptr_t ResolveFn(const char* name, const char* pattern, uintptr_t rva) {
  if (pattern != nullptr && pattern[0] != 0) {
    const size_t matches = HookUtils::CountIDAPatternMatches(pattern, 2);
    if (matches == 1) {
      const uintptr_t address = HookUtils::ScanIDAPattern(pattern, 0, 0, 0);
      if (address != 0 && InsideText(address)) {
        _MESSAGE("%s: %s via signature at 0x%llX", kPluginName, name,
                 static_cast<unsigned long long>(address));
        return address;
      }
    } else if (matches > 1) {
      _MESSAGE("%s: signature for %s matches %zu times - falling back to rva", kPluginName, name,
               matches);
    }
  }
  if (rva == 0) return 0;  // no fallback: base+0 points at the headers, not at code
  return Resolve(rva, name);
}

uintptr_t ResolveCall(uintptr_t rva, const char* pattern, const char* name) {
  if (pattern != nullptr && pattern[0] != 0) {
    const size_t matches = HookUtils::CountIDAPatternMatches(pattern, 2);
    if (matches == 1) {
      // relOffset 1 / instructionLength 5: the pattern is the `E8 rel32` call, so the
      // resolved address is its target rather than the call site.
      const uintptr_t target = HookUtils::ScanIDAPattern(pattern, 0, 1, 5);
      if (target != 0 && InsideText(target)) {
        _MESSAGE("%s: %s via signature at 0x%llX", kPluginName, name,
                 static_cast<unsigned long long>(target));
        return target;
      }
    } else if (matches > 1) {
      _MESSAGE("%s: signature for %s matches %zu times - falling back to rva", kPluginName, name,
               matches);
    }
  }
  return Resolve(rva, name);
}

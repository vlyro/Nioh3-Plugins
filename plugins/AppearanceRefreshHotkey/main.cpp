#define NOMINMAX
#include <Windows.h>

#include <HookUtils.h>
#include <LogUtils.h>
#include <PluginAPI.h>
#include <Relocation.h>

#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>

namespace {

constexpr const char* kPluginName = "AppearanceRefreshHotkey";
constexpr const char* kConfigSection = "AppearanceRefreshHotkey";
constexpr const char* kConfigKeyHotkey = "Hotkey";
constexpr const char* kConfigKeyToggleModsHotkey = "ToggleModsHotkey";
constexpr const char* kDefaultHotkeyName = "F10";
constexpr const char* kDefaultToggleModsHotkeyName = "F2";

constexpr std::uintptr_t kUpdateContextThunkRva = 0x32A484;
constexpr std::uintptr_t kUpdateSingleObjectRva = 0x32A65C;
constexpr std::uintptr_t kCharacterParentOffset = 0x3A0;
// +0x1A2234, called by RefreshPlayerAppearance, reads the player object from
// [module+0x4EA7BB8] + 0x1360 when invoked with selector zero.
// The data addresses below are also resolved from code patterns at load time
// so that a game update which merely moves code does not require a rebuild.
// The hardcoded values are the last verified ones (game 3.0.1.0) and act as
// fallbacks when a pattern no longer matches.
constexpr std::uintptr_t kPlayerObjectTableGlobalRva = 0x4EA7BB8;
constexpr std::uintptr_t kPlayerObjectTableEntryOffset = 0x1360;

constexpr std::uintptr_t kSetAppearanceStateWordRva = 0x1149464;
constexpr std::uintptr_t kRefreshPlayerAppearanceRva = 0x25D8CD8;
constexpr std::uintptr_t kAppearanceStateTableGlobalRva = 0x4EB3DA0;
constexpr std::uintptr_t kAppearanceStateTableOffset = 0x23F9F0;

std::uintptr_t g_playerObjectTableGlobal = 0;
std::uintptr_t g_playerObjectTableEntryOffset = kPlayerObjectTableEntryOffset;
std::uintptr_t g_appearanceStateTableGlobal = 0;
std::uintptr_t g_appearanceStateTableOffset = kAppearanceStateTableOffset;

constexpr std::uint16_t kNoArmorAppearanceOverride = 0xFFFF;
constexpr ULONGLONG kRefreshGapMs = 1000;

struct AppearanceRefreshEntry {
  std::uint32_t stateSelector;
  std::uint32_t stateWordIndex;
  // Armor: 0xFFFF no-override value. Weapon: primary fallback appearance.
  std::uint16_t transitionValue;
  // Weapon-only alternate fallback when current already equals transitionValue.
  std::uint16_t alternateWeaponFallbackValue;
  bool isWeapon;
};

// Proven state entries. Armor briefly removes its override (0xFFFF). A weapon
// temporarily uses another real appearance of the same type. Both fallback
// IDs were captured from the game's own indexed state writer.
constexpr std::array<AppearanceRefreshEntry, 32> kRefreshEntries{{
    {0, 0x20, kNoArmorAppearanceOverride, 0, false},
    {0, 0x21, kNoArmorAppearanceOverride, 0, false},
    {0, 0x22, kNoArmorAppearanceOverride, 0, false},
    {0, 0x23, kNoArmorAppearanceOverride, 0, false},
    {0, 0x24, kNoArmorAppearanceOverride, 0, false},
    // Katana, dual swords, spear, axe, odachi, switchglaive, fist,
    // shield spear.
    {0, 0x01, 0x27BF, 0x4BF7, true}, {0, 0x02, 0x4167, 0xB446, true},
    {0, 0x03, 0xFB93, 0xE044, true}, {0, 0x04, 0x4007, 0x1C06, true},
    {0, 0x06, 0xD641, 0xCCBB, true}, {0, 0x09, 0x8A92, 0x7993, true},
    {0, 0x0B, 0xCEBB, 0x195C, true}, {0, 0x0F, 0x8146, 0xD7EB, true},
    // Bow, rifle, cannon.
    {0, 0x18, 0xCC31, 0xE575, true}, {0, 0x19, 0xB1CF, 0xE4F8, true},
    {0, 0x1A, 0x5718, 0xBE5B, true},
    // Kusarigama, splitstaff, hand axe, bo staff.
    {1, 0x05, 0xE75F, 0xEAE2, true}, {1, 0x07, 0x275D, 0x2742, true},
    {1, 0x08, 0x4355, 0x18BA, true}, {1, 0x0A, 0xD2FD, 0xDB2A, true},
    {1, 0x20, kNoArmorAppearanceOverride, 0, false},
    {1, 0x21, kNoArmorAppearanceOverride, 0, false},
    {1, 0x22, kNoArmorAppearanceOverride, 0, false},
    {1, 0x23, kNoArmorAppearanceOverride, 0, false},
    {1, 0x24, kNoArmorAppearanceOverride, 0, false},
    // Ninja blade, ninja dual swords, ninja claw, ninja shield spear.
    {1, 0x0C, 0xB9C8, 0xD2C4, true}, {1, 0x0D, 0xA3A1, 0xE31B, true},
    {1, 0x0E, 0x8C65, 0x2F00, true}, {1, 0x10, 0x4645, 0x3D07, true},
    // Ninja bow/rifle/cannon.
    {1, 0x18, 0xCC31, 0x8E1A, true},
    {1, 0x19, 0xB1CF, 0x7C7A, true}, {1, 0x1A, 0x5718, 0x1DC8, true},
}};

using FnUpdateContextThunk = void (*)(void* updateContext);
using FnUpdateSingleObject = void (*)(void* updateObject);
using FnSetAppearanceStateWord = void (*)(void* stateTable,
                                          std::uint32_t stateSelector,
                                          std::uint32_t wordIndex,
                                          std::uint16_t value);
using FnRefreshPlayerAppearance = void (*)();
using FnRescanLooseFileLoader = void (*)();
using FnToggleLooseFileLoader = int (*)();

thread_local void* t_activeUpdateContext = nullptr;
std::atomic<FnSetAppearanceStateWord> g_setAppearanceStateWord{};
std::atomic<FnRefreshPlayerAppearance> g_refreshPlayerAppearance{};
std::atomic<int> g_hotkey{VK_F10};
std::atomic_bool g_hotkeyDown{};
std::atomic<ULONGLONG> g_lastHotkeyTime{};
std::atomic<int> g_toggleHotkey{VK_F2};
std::atomic_bool g_toggleHotkeyDown{};
std::atomic<ULONGLONG> g_lastToggleTime{};
std::atomic_bool g_refreshPending{};
std::atomic<ULONGLONG> g_restoreAfter{};
std::atomic<void*> g_refreshState{};
std::atomic<std::uint32_t> g_refreshMask{};
// Weapons with no active transmog need one additional fallback stage:
// 0x0000 -> fallback A -> fallback B -> 0x0000.
std::atomic<std::uint32_t> g_finalRestoreMask{};
std::atomic_bool g_finalRestorePending{};
std::array<std::atomic<std::uint16_t>, kRefreshEntries.size()>
    g_savedValues{};
std::array<std::atomic<std::uint16_t>, kRefreshEntries.size()>
    g_temporaryValues{};

std::string NormalizeKeyName(std::string_view value) {
  std::string result;
  result.reserve(value.size());
  for (const unsigned char ch : value) {
    if (!std::isspace(ch)) {
      result.push_back(static_cast<char>(std::toupper(ch)));
    }
  }
  return result;
}

int ParseHotkey(std::string_view text) {
  const std::string key = NormalizeKeyName(text);
  if (key.size() >= 2 && key.front() == 'F') {
    int functionNumber = 0;
    const auto [end, error] = std::from_chars(
        key.data() + 1, key.data() + key.size(), functionNumber);
    if (error == std::errc{} && end == key.data() + key.size() &&
        functionNumber >= 1 && functionNumber <= 24) {
      return VK_F1 + functionNumber - 1;
    }
  }

  const bool hexadecimal = key.size() > 2 && key[0] == '0' && key[1] == 'X';
  const char* const first = key.data() + (hexadecimal ? 2 : 0);
  unsigned int virtualKey = 0;
  const auto [end, error] = std::from_chars(
      first, key.data() + key.size(), virtualKey, hexadecimal ? 16 : 10);
  if (error == std::errc{} && end == key.data() + key.size() &&
      virtualKey > 0 && virtualKey <= 0xFF) {
    return static_cast<int>(virtualKey);
  }
  return 0;
}

int LoadHotkey(const std::filesystem::path& configPath, const char* keyName,
               const char* defaultName, int defaultVk) {
  char value[64]{};
  const DWORD length = GetPrivateProfileStringA(
      kConfigSection, keyName, "", value,
      static_cast<DWORD>(std::size(value)), configPath.string().c_str());
  if (length == 0) {
    WritePrivateProfileStringA(kConfigSection, keyName, defaultName,
                               configPath.string().c_str());
    _MESSAGE("%s: created %s=%s in %s", kPluginName, keyName, defaultName,
             configPath.string().c_str());
    return defaultVk;
  }

  const int parsed = ParseHotkey(value);
  if (parsed == 0) {
    _MESSAGE("%s: invalid %s=%s; using %s", kPluginName, keyName, value,
             defaultName);
    return defaultVk;
  }
  _MESSAGE("%s: %s=%s (VK=0x%02X)", kPluginName, keyName, value, parsed);
  return parsed;
}

void LoadConfig(const Nioh3PluginInitializeParam* param) {
  const std::filesystem::path pluginsDirectory =
      (param != nullptr && param->plugins_dir != nullptr)
          ? std::filesystem::path(param->plugins_dir)
          : std::filesystem::path{};
  const std::filesystem::path configPath =
      pluginsDirectory / (std::string(kPluginName) + ".ini");

  g_hotkey.store(
      LoadHotkey(configPath, kConfigKeyHotkey, kDefaultHotkeyName, VK_F10),
      std::memory_order_release);
  g_toggleHotkey.store(
      LoadHotkey(configPath, kConfigKeyToggleModsHotkey,
                 kDefaultToggleModsHotkeyName, VK_F2),
      std::memory_order_release);
}

void* ResolveLiveAppearanceStateTable() {
  __try {
    void* const globalHolder =
        *reinterpret_cast<void* const*>(g_appearanceStateTableGlobal);
    if (globalHolder == nullptr) {
      return nullptr;
    }
    void* const tableOwner = *reinterpret_cast<void* const*>(globalHolder);
    if (tableOwner == nullptr) {
      return nullptr;
    }
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(tableOwner) +
                                   g_appearanceStateTableOffset);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return nullptr;
  }
}

// Resolves the data addresses (globals and structure offsets) from code
// patterns.  Falls back to the last verified hardcoded values when a pattern
// no longer matches, so the plugin keeps working on the verified build and
// self-heals on builds that only moved the code.
void ResolveDataAddresses() {
  const auto moduleBase =
      reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
  g_playerObjectTableGlobal = moduleBase + kPlayerObjectTableGlobalRva;
  g_appearanceStateTableGlobal = moduleBase + kAppearanceStateTableGlobalRva;

  // Player lookup prologue:
  //   mov rdx,[rip+global]; xor eax,eax; test rdx,rdx; je ..; cmp ecx,3;
  //   ja ..; movsxd rax,ecx; then either
  //     2.0.x: add rax,entryBias; lea rax,[rax+rax*2]; mov rax,[rdx+rax*8]
  //     3.0.x: lea rcx,[rax+rax*2]; mov rax,[rdx+rcx*8+entryOffset]
  // The selector-zero player table entry offset is entryBias * 24 in the
  // 2.0.x layout and the disp32 of the final mov in the 3.0.x layout.
  // (The pattern intentionally matches both identical lookup twins; either
  // one resolves the same global and bias.)
  if (const std::uintptr_t match = HookUtils::ScanIDAPattern(
          "48 8B 15 ? ? ? ? 33 C0 48 85 D2 74 ? 83 F9 03 77 ? 48 63 C1")) {
    g_playerObjectTableGlobal = HookUtils::ReadOffsetData(match, 3, 7);
    const auto* const code = reinterpret_cast<const std::uint8_t*>(match);
    if (code[22] == 0x48 && code[23] == 0x05) {
      std::uint32_t entryBias = 0;
      std::memcpy(&entryBias, code + 24, sizeof(entryBias));
      g_playerObjectTableEntryOffset =
          static_cast<std::uintptr_t>(entryBias) * 24;
    } else if (code[22] == 0x48 && code[23] == 0x8D &&
               code[24] == 0x0C && code[25] == 0x40 &&
               code[26] == 0x48 && code[27] == 0x8B &&
               code[28] == 0x84 && code[29] == 0xCA) {
      std::uint32_t entryOffset = 0;
      std::memcpy(&entryOffset, code + 30, sizeof(entryOffset));
      g_playerObjectTableEntryOffset = entryOffset;
    } else {
      _MESSAGE("%s: player entry offset not found; using 0x%zX", kPluginName,
               g_playerObjectTableEntryOffset);
    }
  } else {
    _MESSAGE("%s: player lookup pattern not found; using global RVA 0x%zX",
             kPluginName, kPlayerObjectTableGlobalRva);
  }

  // UI call site of the appearance state bridge:
  //   mov rcx,[rip+global]; <3 bytes>; mov edx,[rdi+..]; mov r8d,eax;
  //   mov rcx,[rcx]; add rcx,tableOffset; call SetAppearanceStateWord
  if (const std::uintptr_t match = HookUtils::ScanIDAPattern(
          "48 8B 0D ? ? ? ? ? ? ? 8B 97 ? ? ? ? 44 8B C0 48 8B 09 48 81 C1")) {
    g_appearanceStateTableGlobal = HookUtils::ReadOffsetData(match, 3, 7);
    const auto* const code = reinterpret_cast<const std::uint8_t*>(match);
    if (code[22] == 0x48 && code[23] == 0x81 && code[24] == 0xC1) {
      std::uint32_t tableOffset = 0;
      std::memcpy(&tableOffset, code + 25, sizeof(tableOffset));
      g_appearanceStateTableOffset = tableOffset;
    } else {
      _MESSAGE("%s: appearance table offset not found; using 0x%zX",
               kPluginName, g_appearanceStateTableOffset);
    }
  } else {
    _MESSAGE("%s: appearance state site pattern not found; using global RVA 0x%zX",
             kPluginName, kAppearanceStateTableGlobalRva);
  }

  _MESSAGE("%s: playerTableGlobal=%p entryOffset=0x%zX stateTableGlobal=%p stateTableOffset=0x%zX",
           kPluginName, reinterpret_cast<void*>(g_playerObjectTableGlobal),
           g_playerObjectTableEntryOffset,
           reinterpret_cast<void*>(g_appearanceStateTableGlobal),
           g_appearanceStateTableOffset);
}

int LogRefreshException(EXCEPTION_POINTERS* exceptionPointers) {
  const EXCEPTION_RECORD* record = exceptionPointers->ExceptionRecord;
  _MESSAGE("%s: refresh SEH code=0x%08lX address=%p", kPluginName,
           record->ExceptionCode, record->ExceptionAddress);
  return EXCEPTION_EXECUTE_HANDLER;
}

void RescanLooseFileLoader() {
  const HMODULE loaderModule = GetModuleHandleW(L"LooseFileLoader.dll");
  if (loaderModule == nullptr) {
    return;
  }

  const auto rescan = reinterpret_cast<FnRescanLooseFileLoader>(
      GetProcAddress(loaderModule, "nioh3_loose_file_loader_rescan"));
  if (rescan != nullptr) {
    rescan();
  }
}

// Returns the new mod-override state (1 enabled, 0 disabled), or -1 when
// LooseFileLoader is not loaded or does not export the toggle function.
int ToggleLooseFileLoader() {
  const HMODULE loaderModule = GetModuleHandleW(L"LooseFileLoader.dll");
  if (loaderModule == nullptr) {
    return -1;
  }

  const auto toggle = reinterpret_cast<FnToggleLooseFileLoader>(
      GetProcAddress(loaderModule, "nioh3_loose_file_loader_toggle"));
  if (toggle == nullptr) {
    return -1;
  }
  return toggle();
}

bool PassDebounce(std::atomic<ULONGLONG>& lastTime, ULONGLONG now) {
  ULONGLONG last = lastTime.load(std::memory_order_acquire);
  do {
    if (now - last < 250) {
      return false;
    }
  } while (!lastTime.compare_exchange_weak(last, now,
                                           std::memory_order_acq_rel,
                                           std::memory_order_acquire));
  return true;
}

void TryRefreshAppearance() {
  const ULONGLONG now = GetTickCount64();
  const auto setState =
      g_setAppearanceStateWord.load(std::memory_order_acquire);
  const auto refresh =
      g_refreshPlayerAppearance.load(std::memory_order_acquire);

  if (g_refreshPending.load(std::memory_order_acquire)) {
    if (now < g_restoreAfter.load(std::memory_order_acquire)) {
      return;
    }
    const void* const state =
        g_refreshState.load(std::memory_order_acquire);
    const std::uint32_t mask = g_refreshMask.load(std::memory_order_acquire);
    if (state != nullptr && setState != nullptr && refresh != nullptr) {
      __try {
        const std::uint32_t finalRestoreMask =
            g_finalRestoreMask.load(std::memory_order_acquire);
        if (g_finalRestorePending.load(std::memory_order_acquire)) {
          for (std::size_t index = 0; index < kRefreshEntries.size(); ++index) {
            if ((finalRestoreMask & (1u << index)) != 0) {
              const auto& entry = kRefreshEntries[index];
              setState(const_cast<void*>(state), entry.stateSelector,
                       entry.stateWordIndex,
                       g_savedValues[index].load(std::memory_order_acquire));
            }
          }
          refresh();
          g_finalRestorePending.store(false, std::memory_order_release);
          g_refreshPending.store(false, std::memory_order_release);
          return;
        }

        for (std::size_t index = 0; index < kRefreshEntries.size(); ++index) {
          if ((mask & (1u << index)) != 0) {
            const auto& entry = kRefreshEntries[index];
            const std::uint16_t nextValue =
                (finalRestoreMask & (1u << index)) != 0
                    ? entry.alternateWeaponFallbackValue
                    : g_savedValues[index].load(std::memory_order_acquire);
            setState(const_cast<void*>(state), entry.stateSelector,
                     entry.stateWordIndex, nextValue);
          }
        }
        refresh();
        if (finalRestoreMask != 0) {
          g_restoreAfter.store(now + kRefreshGapMs, std::memory_order_release);
          g_finalRestorePending.store(true, std::memory_order_release);
          return;
        }
      } __except (LogRefreshException(GetExceptionInformation())) {
      }
    }
    g_refreshPending.store(false, std::memory_order_release);
    return;
  }

  // Do not use GetAsyncKeyState's low transition bit: another component in
  // the same process may consume it.  Track the high "currently down" bit
  // ourselves so the configured keys remain reliable.
  bool refreshRequested = false;

  const int hotkey = g_hotkey.load(std::memory_order_acquire);
  const bool keyDown = (GetAsyncKeyState(hotkey) & 0x8000) != 0;
  const bool wasDown = g_hotkeyDown.exchange(keyDown, std::memory_order_acq_rel);
  if (keyDown && !wasDown && PassDebounce(g_lastHotkeyTime, now)) {
    refreshRequested = true;
  }

  const int toggleHotkey = g_toggleHotkey.load(std::memory_order_acquire);
  const bool toggleDown = (GetAsyncKeyState(toggleHotkey) & 0x8000) != 0;
  const bool toggleWasDown =
      g_toggleHotkeyDown.exchange(toggleDown, std::memory_order_acq_rel);
  if (toggleDown && !toggleWasDown &&
      PassDebounce(g_lastToggleTime, now)) {
    const int newState = ToggleLooseFileLoader();
    if (newState >= 0) {
      _MESSAGE("%s: mod overrides %s", kPluginName,
               newState != 0 ? "enabled" : "disabled");
      // The refresh below forces the game to rebuild the player's appearance,
      // which re-requests the resources and therefore applies the new
      // mod-override state immediately.
      refreshRequested = true;
    } else {
      _MESSAGE("%s: toggle skipped; LooseFileLoader is unavailable",
               kPluginName);
    }
  }

  if (!refreshRequested) {
    return;
  }

  void* const state = ResolveLiveAppearanceStateTable();
  if (state == nullptr || setState == nullptr || refresh == nullptr) {
    _MESSAGE("%s: refresh skipped; live state table is unavailable", kPluginName);
    return;
  }

  // Ensure mods copied after the game started are in LooseFileLoader's
  // override index before the refresh causes the resources to be requested.
  RescanLooseFileLoader();

  __try {
    std::uint32_t mask = 0;
    std::uint32_t finalRestoreMask = 0;
    for (std::size_t index = 0; index < kRefreshEntries.size(); ++index) {
      const auto& entry = kRefreshEntries[index];
      const auto* const words = reinterpret_cast<const std::uint16_t*>(
          reinterpret_cast<std::uintptr_t>(state) + entry.stateSelector * 0x50);
      const std::uint16_t current = words[entry.stateWordIndex];
      // Weapons are always refreshed through a same-family fallback. A 0x0000
      // weapon naturally takes fallback -> 0x0000; an active transmog takes
      // fallback -> its exact saved value. Armor with no override has no work.
      const bool shouldRefresh = entry.isWeapon || current != entry.transitionValue;
      if (shouldRefresh) {
        g_savedValues[index].store(current, std::memory_order_release);
        if (entry.isWeapon && current == 0) {
          finalRestoreMask |= 1u << index;
        }
        const std::uint16_t temporary = entry.isWeapon
                                            ? (current != entry.transitionValue
                                                   ? entry.transitionValue
                                                   : entry.alternateWeaponFallbackValue)
                                            : entry.transitionValue;
        g_temporaryValues[index].store(temporary, std::memory_order_release);
        mask |= 1u << index;
      }
    }
    if (mask == 0) {
      return;
    }

    for (std::size_t index = 0; index < kRefreshEntries.size(); ++index) {
      if ((mask & (1u << index)) != 0) {
        const auto& entry = kRefreshEntries[index];
        setState(state, entry.stateSelector, entry.stateWordIndex,
                 g_temporaryValues[index].load(std::memory_order_acquire));
      }
    }
    refresh();
    g_refreshState.store(state, std::memory_order_release);
    g_refreshMask.store(mask, std::memory_order_release);
    g_finalRestoreMask.store(finalRestoreMask, std::memory_order_release);
    g_finalRestorePending.store(false, std::memory_order_release);
    g_restoreAfter.store(now + kRefreshGapMs, std::memory_order_release);
    g_refreshPending.store(true, std::memory_order_release);
  } __except (LogRefreshException(GetExceptionInformation())) {
  }
}

void* ResolveLivePlayerCharacterParent() {
  __try {
    void* const playerTable =
        *reinterpret_cast<void* const*>(g_playerObjectTableGlobal);
    if (playerTable == nullptr) {
      return nullptr;
    }
    void* const playerObject = *reinterpret_cast<void* const*>(
        reinterpret_cast<std::uintptr_t>(playerTable) +
        g_playerObjectTableEntryOffset);
    if (playerObject == nullptr) {
      return nullptr;
    }
    return *reinterpret_cast<void* const*>(
        reinterpret_cast<std::uintptr_t>(playerObject) +
        kCharacterParentOffset);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return nullptr;
  }
}

bool IsCurrentPlayerUpdateObject(void* updateObject) {
  if (updateObject == nullptr) {
    return false;
  }
  __try {
    void* const characterParent = *reinterpret_cast<void* const*>(
        reinterpret_cast<std::uintptr_t>(updateObject) +
        kCharacterParentOffset);
    return characterParent != nullptr &&
           characterParent == ResolveLivePlayerCharacterParent();
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

bool InstallHooks() {
  ResolveDataAddresses();

  REL::Relocation<FnSetAppearanceStateWord> setStateWord(REL::Pattern(
      kSetAppearanceStateWordRva,
      "48 63 C2 45 8B D8 45 0F B7 C1 41 8B D3 4C 8D 14 80", 0, 0, 0));
  // The short prologue of RefreshPlayerAppearance has several byte-identical
  // sibling clones, so the pattern spans the whole function body and the next
  // function's prologue to stay unique.
  REL::Relocation<FnRefreshPlayerAppearance> refreshPlayerAppearance(
      REL::Pattern(kRefreshPlayerAppearanceRva,
                   "40 53 48 81 EC B0 00 00 00 33 C9 E8 ? ? ? ? 48 85 C0 74 3D "
                   "48 8B 98 A0 03 00 00 48 85 DB 74 31 33 D2 48 8D 4C 24 20 "
                   "41 B8 88 00 00 00 E8 ? ? ? ? 48 8D 4C 24 20 E8 ? ? ? ? "
                   "48 8B D0 48 8B CB E8 ? ? ? ? 48 8D 4C 24 20 E8 ? ? ? ? "
                   "48 81 C4 B0 00 00 00 5B C3 CC 48 8B C4 48 89 58 08",
                   0, 0, 0));
  REL::Relocation<FnUpdateContextThunk> updateContextThunk(REL::Pattern(
      kUpdateContextThunkRva,
      "48 83 EC 28 48 8B D1 48 8B 49 38 E8 ? ? ? ?", 0, 0, 0));
  REL::Relocation<FnUpdateSingleObject> updateSingleObject(REL::Pattern(
      kUpdateSingleObjectRva,
      "48 83 EC 28 E8 ? ? ? ? 84 C0 74 ? 48 8B 81 B0 03 00 00", 0, 0,
      0));
  if (setStateWord.get() == nullptr || refreshPlayerAppearance.get() == nullptr ||
      updateContextThunk.get() == nullptr || updateSingleObject.get() == nullptr) {
    _MESSAGE("%s: required functions were not found", kPluginName);
    return false;
  }

  g_setAppearanceStateWord.store(setStateWord.get(), std::memory_order_release);
  g_refreshPlayerAppearance.store(refreshPlayerAppearance.get(),
                                  std::memory_order_release);

  HookLambda(updateContextThunk.get(), [](void* updateContext) {
    void* const previousContext = t_activeUpdateContext;
    t_activeUpdateContext = updateContext;
    original(updateContext);
    t_activeUpdateContext = previousContext;
  });

  HookLambda(updateSingleObject.get(), [](void* updateObject) {
    if (t_activeUpdateContext != nullptr && IsCurrentPlayerUpdateObject(updateObject)) {
      TryRefreshAppearance();
    }
    original(updateObject);
  });
  return true;
}

}  // namespace

extern "C" __declspec(dllexport) bool nioh3_plugin_initialize(
    const Nioh3PluginInitializeParam* param) {
  LoadConfig(param);
  _MESSAGE("%s initialized for game version %s", kPluginName,
           param->game_version_string);
  return InstallHooks();
}

BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    _MESSAGE("Initializing plugin: %s", kPluginName);
  }
  return TRUE;
}

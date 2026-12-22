// BossRush - sequential boss fights in Nioh 3 Shura battlefield level-boss rooms.
// Code addresses are resolved by unique AOB first, then verified RVA fallback.

#include "bossrush.h"
#include "hooks.h"
#include "loot_clear.h"
#include "records.h"

#include <PluginAPI.h>

#include <cstdlib>
#include <thread>
#include <vector>

namespace {

using namespace bossrush;

int ReadIniInt(const std::string& ini, const char* key, int fallback) {
  char buf[32]{};
  GetPrivateProfileStringA(kConfigSection, key, std::to_string(fallback).c_str(),
                           buf, static_cast<DWORD>(sizeof(buf)), ini.c_str());
  return static_cast<int>(std::strtol(buf, nullptr, 0));
}

bool ReadIniBool(const std::string& ini, const char* key, bool fallback) {
  return ReadIniInt(ini, key, fallback ? 1 : 0) != 0;
}

std::vector<std::uint32_t> ParseKeys(const char* text) {
  std::vector<std::uint32_t> keys;
  const char* p = text;
  while (*p) {
    while (*p == ' ' || *p == '\t' || *p == ',' || *p == ';') ++p;
    if (!*p) break;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(p, &end, 0);
    if (end == p) {
      while (*p && *p != ',' && *p != ';') ++p;
      continue;
    }
    if (value != 0 && value <= 0xFFFFFFFFull && keys.size() < kMaxBossPoolKeys) {
      keys.push_back(static_cast<std::uint32_t>(value));
    }
    p = end;
  }
  return keys;
}

}  // namespace

extern "C" __declspec(dllexport) bool nioh3_plugin_initialize(
    const Nioh3PluginInitializeParam* param) {
  try {
    std::string dir =
        (param != nullptr && param->plugins_dir != nullptr) ? param->plugins_dir
                                                            : "plugins";
    while (!dir.empty() && (dir.back() == '\\' || dir.back() == '/')) {
      dir.pop_back();
    }
    g.logPath = dir + "\\BossRush.log";
    Log("initializing BossRush (game=%s)",
        (param && param->game_version_string) ? param->game_version_string : "?");
    if (param == nullptr) return true;

    const std::string ini = dir + "\\BossRush.ini";
    const bool enabled = ReadIniBool(ini, "Enabled", true);
    const int recordId = ReadIniInt(ini, "SpawnRecordId", 0);
    const int randomPerRoom = ReadIniInt(ini, "RandomPerRoom", 3);
    const int minSec = ReadIniInt(ini, "NextBossDelayMinSec", 5);
    const int maxSec = ReadIniInt(ini, "NextBossDelayMaxSec", 10);

    g.enabled.store(enabled, std::memory_order_release);
    g.recordId.store(static_cast<std::uint32_t>(recordId < 0 ? 0 : recordId),
                     std::memory_order_release);
    g.randomPerRoom.store(
        static_cast<std::uint32_t>(
            std::min(static_cast<int>(kMaxBossKeys), std::max(0, randomPerRoom))),
        std::memory_order_release);
    g.floorMasterOnly.store(ReadIniBool(ini, "FloorMasterOnly", true),
                            std::memory_order_release);
    g.nextDelayMinSec.store(
        static_cast<std::uint32_t>(std::min(300, std::max(0, minSec))),
        std::memory_order_release);
    g.nextDelayMaxSec.store(
        static_cast<std::uint32_t>(std::min(300, std::max(0, maxSec))),
        std::memory_order_release);
    g.clearLootOnNextBoss.store(ReadIniBool(ini, "ClearLootOnNextBoss", true),
                                std::memory_order_release);
    g.ensureLevelBossBuff.store(ReadIniBool(ini, "EnsureLevelBossBuff", true),
                                std::memory_order_release);
    g.exeBase.store(reinterpret_cast<std::uintptr_t>(GetModuleHandleA(nullptr)),
                    std::memory_order_release);

    char keysText[16384]{};
    GetPrivateProfileStringA(kConfigSection, "BossKeys",
                             "0xA263C,0x782F6,0xC76B4", keysText,
                             static_cast<DWORD>(sizeof(keysText)), ini.c_str());
    const std::vector<std::uint32_t> keys = ParseKeys(keysText);
    for (std::size_t i = 0; i < kMaxBossPoolKeys; ++i) {
      g.bossKeys[i].store(i < keys.size() ? keys[i] : 0, std::memory_order_release);
    }
    g.bossKeyCount.store(keys.size(), std::memory_order_release);

    const std::uint64_t seed =
        static_cast<std::uint64_t>(GetTickCount64()) ^
        (static_cast<std::uint64_t>(GetCurrentProcessId()) << 32) ^
        reinterpret_cast<std::uintptr_t>(&g.rngState) ^
        static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
    g.rngState.store(seed != 0 ? seed : 0x9E3779B97F4A7C15ull,
                     std::memory_order_release);

    Log("config=%s enabled=%d recordId=0x%X bossKeys=%zu randomPerRoom=%u "
        "floorMasterOnly=%d nextDelay=%u-%u sec",
        ini.c_str(), enabled ? 1 : 0, g.recordId.load(), keys.size(),
        g.randomPerRoom.load(), g.floorMasterOnly.load() ? 1 : 0,
        g.nextDelayMinSec.load(), g.nextDelayMaxSec.load());

    if (!enabled || keys.empty()) {
      Log(enabled ? "no BossKeys configured; disabled" : "disabled by config");
      return true;
    }

    bossrush_loot::SetLogger(&Log);
    std::thread(InstallerThread).detach();
    std::thread(RecordWorker).detach();
    Log("worker threads started");
    return true;
  } catch (const std::exception& e) {
    _MESSAGE("%s: initialization exception: %s", bossrush::kPluginName, e.what());
    return true;
  } catch (...) {
    _MESSAGE("%s: initialization unknown exception", bossrush::kPluginName);
    return true;
  }
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(module);
  } else if (reason == DLL_PROCESS_DETACH) {
    bossrush::g.shutdown.store(true, std::memory_order_release);
  }
  (void)reserved;
  return TRUE;
}

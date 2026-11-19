// MeshTokenProbe - KTGL token-layer probe for character / mesh draws.
//
// Why tokens and not the D3D12 command list: the engine does not call D3D12 from the
// game thread. It records a token stream (KtglContext + 0x3C40) which the single
// "SynergisticDispatcherTask" replay thread turns into D3D12 calls. Those tokens are
// exactly the D3D11-style calls a 3DMigoto user knows - see tokens.h for the four that
// matter here.
//
// With that the plugin does two things:
//
//   1. PROBE - aggregates every draw into (marker, IB, VB0, stride, counts) rows and
//      dumps them to the log and to logs/MeshTokenProbe_draws.csv. This is the table you
//      need before any substitution: it says how many draw packets a character has, which
//      vertex stream layout it uses and what the index counts are.
//
//   2. REPLACE / SKIP - a skip list that zeroes the count of a matching draw, and a
//      substitution that draws our own vertex/index buffers where a chosen row used to
//      be. See replacement.h and own_mesh.h.
//
// Files: one per feature (module_utils, config, draw_table, replacement, ktgl_views,
// own_mesh, tokens), this one is the entry point and the background worker.
//
// Error handling: every entry point and every game-memory access is wrapped in
// try/catch(...). The target is built with /EHa (see CMakeLists.txt) so that catch(...)
// also covers access violations - with the MSVC default /EHsc it would only cover C++
// exceptions and a bad pointer would take the process down.
//
// Safety rules followed here:
//   * the hot path allocates nothing, takes no lock and calls no logger;
//   * a payload is only trusted after its opcode byte matches the expected token, so a
//     moved RVA (game update) degrades to "no rows" instead of reading garbage as a draw;
//   * only the replay thread writes the table, the background thread only reads rows that
//     were published with release semantics.
#include "plugin.h"

#include <PluginAPI.h>

#include <thread>

#include "asset_index.h"
#include "config.h"
#include "d3d12_texture.h"
#include "descriptor_probe.h"
#include "draw_table.h"
#include "ktgl_views.h"
#include "mesh_mods.h"
#include "mesh_walk.h"
#include "own_mesh.h"
#include "texture_content.h"
#include "tokens.h"

namespace {

std::atomic<bool> g_running{false};
std::atomic<bool> g_dumpRequested{false};
std::thread g_worker;

// One background thread: hotkey polling, the periodic dump and the mesh hot reload.
void WorkerThread() {
  try {
    bool wasDown = false;
    bool wasWalkDown = false;
    bool wasDumpDown = false;
    ULONGLONG lastDump = GetTickCount64();
    while (g_running.load(std::memory_order_relaxed)) {
      Sleep(50);

      const bool down = (GetAsyncKeyState(g_config.hotkey) & 0x8000) != 0;
      if (down && !wasDown) g_dumpRequested.store(true, std::memory_order_relaxed);
      wasDown = down;

      // F8 hides the next candidate mesh, F7 writes the hidden one out with a ready .ini.
      const bool walkDown = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
      if (walkDown && !wasWalkDown) {
        try {
          MeshWalkStep();
        } catch (...) {
          _MESSAGE("%s: walk failed", kPluginName);
        }
      }
      wasWalkDown = walkDown;
      const bool dumpDown = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
      if (dumpDown && !wasDumpDown) {
        try {
          MeshWalkDump();
        } catch (...) {
          _MESSAGE("%s: dump failed", kPluginName);
        }
      }
      wasDumpDown = dumpDown;

      const ULONGLONG now = GetTickCount64();
      const bool manual = g_dumpRequested.exchange(false, std::memory_order_relaxed);
      const bool periodic = g_config.dumpIntervalSec > 0 &&
                            now - lastDump >= static_cast<ULONGLONG>(g_config.dumpIntervalSec) * 1000ull;
      if (manual) {
        try {
          PollMeshMods(true);
          LogMeshMods();
          MeshWalkLog();
        } catch (...) {
          _MESSAGE("%s: Mesh_Mods reload failed", kPluginName);
        }
      }
      if (!manual && !periodic) continue;
      lastDump = now;

      // The live keys are re-read here, so a row can be retargeted by editing the ini and
      // pressing the dump hotkey - no restart.
      try {
        static uint32_t lastRules = 0xFFFFFFFFu;
        static bool lastEnabled = false;
        const uint32_t rules = ReloadSkip();
        if (rules != lastRules || g_config.skipEnabled != lastEnabled) {
          lastRules = rules;
          lastEnabled = g_config.skipEnabled;
          _MESSAGE("%s: skip reloaded - %s, %u rule(s)", kPluginName,
                   g_config.skipEnabled ? "ON" : "off", rules);
        }
      } catch (...) {
        _MESSAGE("%s: skip reload failed", kPluginName);
      }

      try {
        DumpDrawTable();
      } catch (const std::exception& exception) {
        _MESSAGE("%s: dump failed: %s", kPluginName, exception.what());
      } catch (...) {
        _MESSAGE("%s: dump failed: unknown exception", kPluginName);
      }

      // Build our own buffers the first time the device is known, and rebuild them when
      // the dump hotkey was pressed and the two .bin files changed since the last load.
      // Runs off the replay thread because the engine's unmap waits for a GPU copy.
      try {
        MaybeBuildOrReloadOwnMesh(manual);
      } catch (const std::exception& exception) {
        _MESSAGE("%s: own mesh reload failed: %s", kPluginName, exception.what());
      } catch (...) {
        _MESSAGE("%s: own mesh reload failed", kPluginName);
      }

      // Texture inventory: the hook is normally installed from the buffer factory, this
      // is only the fallback for a session where no buffer was created yet. The full list
      // is written on the hotkey (it is long), the summary on every dump.
      try {
        MaybeInstallTextureInventory();
        // The content hook is applied here (worker), never from the replay thread: the
        // patch goes live before the trampoline pointer is published.
        if (g_config.textureContentHash) {
          EnsureTextureContentSet();
          InstallTextureContentHook();
          RetryDeviceHook();
        }
        if (g_config.textureInventory) {
          LogTextureInventorySummary();
          if (manual) {
            LogTextureInventory();
            LogTextureContentTable();
            LogDescriptorProbe();
          }
        }
      } catch (const std::exception& exception) {
        _MESSAGE("%s: texture inventory failed: %s", kPluginName, exception.what());
      } catch (...) {
        _MESSAGE("%s: texture inventory failed", kPluginName);
      }

      // Resolving a texture hash runs engine lookups, so it is handed to the replay
      // thread: this only marks the request.
      if (manual) RequestAssetLookup();
    }
  } catch (const std::exception& exception) {
    _MESSAGE("%s: worker stopped: %s", kPluginName, exception.what());
  } catch (...) {
    _MESSAGE("%s: worker stopped: unknown exception", kPluginName);
  }
}

}  // namespace

extern "C" __declspec(dllexport) bool nioh3_plugin_initialize(
    const Nioh3PluginInitializeParam* param) {
  try {
    _MESSAGE("%s: initialize (game %s)", kPluginName,
             (param != nullptr && param->game_version_string != nullptr) ? param->game_version_string
                                                                         : "unknown");
    LoadConfig(param != nullptr ? param->plugins_dir : nullptr);
    if (!g_config.enabled) {
      _MESSAGE("%s: Enabled=0 - nothing installed", kPluginName);
      return true;
    }
    InitializeMeshMods();
    InstallBufferHooks();
    InstallAssetIndex();
    InstallFileWatch();
    if (g_config.textureContentHash) InstallTextureContentAtDeviceCreation();
    InstallKtglViews();
    if (!InstallTokenHooks()) return false;

    g_running.store(true, std::memory_order_release);
    g_worker = std::thread(WorkerThread);
    g_worker.detach();  // the game exits without unloading plugins; nothing to join on
    return true;
  } catch (const std::exception& exception) {
    _MESSAGE("%s: initialize failed: %s", kPluginName, exception.what());
  } catch (...) {
    _MESSAGE("%s: initialize failed: unknown exception", kPluginName);
  }
  return false;
}

BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    try {
      _MESSAGE("Initializing plugin: %s", kPluginName);
    } catch (...) {
    }
  }
  return TRUE;
}

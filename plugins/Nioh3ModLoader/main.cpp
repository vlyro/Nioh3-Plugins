#include "plugin.h"

#include <PluginAPI.h>

#include <thread>

#include "asset_index.h"
#include "config.h"
#include "d3d12_texture.h"
#include "descriptor_probe.h"
#include "diagnostics.h"
#include "draw_selection.h"
#include "draw_table.h"
#include "ktgl_views.h"
#include "mesh_mods.h"
#include "own_mesh.h"
#include "resource_export.h"
#include "selection_overlay.h"
#include "texture_content.h"
#include "tokens.h"

namespace {

HMODULE g_module = nullptr;
std::atomic<bool> g_running{false};
std::atomic<bool> g_selectedExportRequested{false};
std::thread g_worker;

void ReloadMods() {
  ClearDrawSelection();
  InstallBufferHooks();
  PollMeshMods(true);
  LogMeshMods();
  ReloadSkip();
  MaybeBuildOrReloadOwnMesh(true);
  RequestAssetLookup();
}

void WorkerThread() {
  try {
    InitializeSelectionOverlay();
    bool reloadWasDown = false;
    bool exportWasDown = false;
    bool previousWasDown = false;
    bool nextWasDown = false;
    bool toggleWasDown = false;
    bool batchWasDown = false;
    bool modeWasDown = false;
    ULONGLONG lastDump = GetTickCount64();
    ULONGLONG nextRepeatAt = 0;
    ULONGLONG previousRepeatAt = 0;
    while (g_running.load(std::memory_order_relaxed)) {
      Sleep(50);
      PollAssetExport();
      ProcessPendingTextureWork();
      PollMeshMods(false);
      InstallDrawBindingHooks();

      const bool reloadDown = (GetAsyncKeyState(g_config.hotkey) & 0x8000) != 0;
      const bool exportDown = (GetAsyncKeyState(g_config.exportHotkey) & 0x8000) != 0;
      const bool previousDown = (GetAsyncKeyState(g_config.selectPreviousHotkey) & 0x8000) != 0;
      const bool nextDown = (GetAsyncKeyState(g_config.selectNextHotkey) & 0x8000) != 0;
      const bool toggleDown = (GetAsyncKeyState(g_config.toggleSelectedHotkey) & 0x8000) != 0;
      const bool batchDown = (GetAsyncKeyState(g_config.cycleBatchHotkey) & 0x8000) != 0;
      const bool modeDown = (GetAsyncKeyState(g_config.selectionModeHotkey) & 0x8000) != 0;
      const ULONGLONG now = GetTickCount64();
      const bool periodic = g_config.dumpIntervalSec > 0 &&
                            now - lastDump >= static_cast<ULONGLONG>(g_config.dumpIntervalSec) * 1000ull;
      if (previousDown && (!previousWasDown || now >= previousRepeatAt)) {
        SelectPreviousDraw();
        previousRepeatAt = now + 1000;
      }
      if (!previousDown) previousRepeatAt = 0;
      if (nextDown && (!nextWasDown || now >= nextRepeatAt)) {
        SelectNextDraw();
        nextRepeatAt = now + 1000;
      }
      if (!nextDown) nextRepeatAt = 0;
      if (toggleDown && !toggleWasDown) ToggleSelectedDraw();
      if (batchDown && !batchWasDown) CycleSelectionBatchSize();
      if (modeDown && !modeWasDown) ToggleSelectionMode();
      if (reloadDown && !reloadWasDown) {
        try {
          ReloadMods();
          DumpDrawTable();
        } catch (const std::exception& exception) {
          _MESSAGE("%s: mod reload failed: %s", kPluginName, exception.what());
        } catch (...) {
          _MESSAGE("%s: mod reload failed: unknown exception", kPluginName);
        }
      }
      if (exportDown && !exportWasDown) {
        try {
          if (HasSelectedDraw()) {
            g_selectedExportRequested.store(true, std::memory_order_release);
          } else {
            RequestAssetExport();
            RequestAssetLookup();
          }
        } catch (const std::exception& exception) {
          _MESSAGE("%s: export request failed: %s", kPluginName, exception.what());
        } catch (...) {
          _MESSAGE("%s: export request failed: unknown exception", kPluginName);
        }
      }
      if (g_selectedExportRequested.exchange(false, std::memory_order_acq_rel)) {
        try {
          ExportSelectedModel();
        } catch (const std::exception& exception) {
          _MESSAGE("%s: selected export failed: %s", kPluginName, exception.what());
        } catch (...) {
          _MESSAGE("%s: selected export failed: unknown exception", kPluginName);
        }
      }
      if (periodic) {
        lastDump = now;
        try {
          DumpDrawTable();
        } catch (...) {
        }
      }
      reloadWasDown = reloadDown;
      exportWasDown = exportDown;
      previousWasDown = previousDown;
      nextWasDown = nextDown;
      toggleWasDown = toggleDown;
      batchWasDown = batchDown;
      modeWasDown = modeDown;
      UpdateSelectionFlash();
      UpdateSelectionOverlay();
    }
  } catch (const std::exception& exception) {
    _MESSAGE("%s: worker stopped: %s", kPluginName, exception.what());
  } catch (...) {
    _MESSAGE("%s: worker stopped: unknown exception", kPluginName);
  }
}

}  // namespace

extern "C" __declspec(dllexport) bool nioh3_modloader_select_next() {
  try {
    SelectNextDraw();
    return HasSelectedDraw();
  } catch (...) {
    return false;
  }
}

extern "C" __declspec(dllexport) bool nioh3_modloader_select_previous() {
  try {
    SelectPreviousDraw();
    return HasSelectedDraw();
  } catch (...) {
    return false;
  }
}

extern "C" __declspec(dllexport) bool nioh3_modloader_toggle_mode() {
  try {
    ToggleSelectionMode();
    return HasSelectedDraw();
  } catch (...) {
    return false;
  }
}

extern "C" __declspec(dllexport) bool nioh3_modloader_cycle_batch() {
  try {
    CycleSelectionBatchSize();
    return HasSelectedDraw();
  } catch (...) {
    return false;
  }
}

extern "C" __declspec(dllexport) bool nioh3_modloader_toggle_selected() {
  try {
    ToggleSelectedDraw();
    return HasSelectedDraw();
  } catch (...) {
    return false;
  }
}

extern "C" __declspec(dllexport) bool nioh3_modloader_export_selected() {
  try {
    if (!HasSelectedDraw()) return false;
    g_selectedExportRequested.store(true, std::memory_order_release);
    return true;
  } catch (...) {
    return false;
  }
}

extern "C" __declspec(dllexport) bool nioh3_modloader_reload_mods() {
  try {
    ReloadMods();
    return true;
  } catch (...) {
    return false;
  }
}

extern "C" __declspec(dllexport) bool nioh3_modloader_request_export() {
  try {
    RequestAssetExport();
    if (!AssetExportPending()) return false;
    RequestAssetLookup();
    return true;
  } catch (...) {
    return false;
  }
}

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
    InitializeDiagnostics(g_module);
    InitializeMeshMods();
    InstallBufferHooks();
    InstallAssetIndex();
    InstallFileWatch();
    InstallTextureContentAtDeviceCreation();
    InstallKtglViews();
    if (!InstallTokenHooks()) return false;

    g_running.store(true, std::memory_order_release);
    g_worker = std::thread(WorkerThread);
    g_worker.detach();
    return true;
  } catch (const std::exception& exception) {
    _MESSAGE("%s: initialize failed: %s", kPluginName, exception.what());
  } catch (...) {
    _MESSAGE("%s: initialize failed: unknown exception", kPluginName);
  }
  return false;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    g_module = module;
    try {
      _MESSAGE("Initializing plugin: %s", kPluginName);
    } catch (...) {
    }
  }
  return TRUE;
}

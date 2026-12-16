#include "plugin.h"

#include <PluginAPI.h>

#include <thread>

#include "config.h"
#include "descriptor_probe.h"
#include "diagnostics.h"
#include "draw_selection.h"
#include "draw_table.h"
#include "frame_stats.h"
#include "geometry_probe.h"
#include "mod_loader.h"
#include "own_mesh.h"
#include "resource_export.h"
#include "selection_overlay.h"
#include "texture_content.h"
#include "tokens.h"

namespace {

HMODULE g_module = nullptr;
std::atomic<bool> g_running{false};
std::thread g_worker;

void ReloadMods() {
  CancelBenchmark("reload");
  ClearDrawSelection();
  InstallBufferHooks();
  PollMods(true);
  LogMods();
}

void WorkerThread() {
  if (g_config.frameStats) {
    try { InstallFrameStats(); } catch (...) { _MESSAGE("%s: frame timing unavailable", kPluginName); }
  }
  // One failing step must not take the whole worker down. The worker is what applies the mod,
  // rebuilds after a reload and services every hotkey, so if it exits the plugin keeps running with
  // its hooks installed and silently stops doing anything - the mod appears broken with no symptom
  // beyond "it does not work". Each iteration is guarded instead, and a repeating failure backs off
  // so one broken operation cannot turn into a busy loop or a flood of log lines.
  InitializeSelectionOverlay();
  constexpr ULONGLONG kHoldDelayMs = 450;
  constexpr ULONGLONG kHoldRepeatMs = 150;
  ULONGLONG previousRepeatAt = 0;
  ULONGLONG nextRepeatAt = 0;
  bool reloadWasDown = false;
  bool toggleWasDown = false;
  bool exportWasDown = false;
  bool previousWasDown = false;
  bool nextWasDown = false;
  bool batchWasDown = false;
  bool hideWasDown = false;
  bool copyKeyWasDown = false;
  uint32_t consecutiveFailures = 0;
  while (g_running.load(std::memory_order_relaxed)) {
    try {
      Sleep(50);
      PollMods(false);
      const bool toggleDown = (GetAsyncKeyState(VK_F2) & 0x8000) != 0;
      const bool togglePressed = toggleDown && !toggleWasDown;
      toggleWasDown = toggleDown;
      if (togglePressed) {
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        if (pid == GetCurrentProcessId()) {
          CancelBenchmark("F2 mod toggle");
          ToggleMods();
          ShowModToggleStatus();
        }
      }
      if (g_config.frameStats) PollFrameStats();
      InstallDrawBindingHooks();

      const bool reloadDown = (GetAsyncKeyState(g_config.hotkey) & 0x8000) != 0;
      const bool exportDown = (GetAsyncKeyState(g_config.exportHotkey) & 0x8000) != 0;
      const bool previousDown = (GetAsyncKeyState(g_config.selectPreviousHotkey) & 0x8000) != 0;
      const bool nextDown = (GetAsyncKeyState(g_config.selectNextHotkey) & 0x8000) != 0;
      const bool batchDown = (GetAsyncKeyState(g_config.cycleBatchHotkey) & 0x8000) != 0;
      const bool hideDown = (GetAsyncKeyState(g_config.toggleSelectedHotkey) & 0x8000) != 0;
      const bool copyKeyDown = (GetAsyncKeyState(g_config.copyKeyHotkey) & 0x8000) != 0;
      const ULONGLONG now = GetTickCount64();
      if (previousDown && (!previousWasDown || now >= previousRepeatAt)) {
        SelectPreviousDraw();
        previousRepeatAt = now + (previousWasDown ? kHoldRepeatMs : kHoldDelayMs);
      }
      if (!previousDown) previousRepeatAt = 0;
      if (nextDown && (!nextWasDown || now >= nextRepeatAt)) {
        SelectNextDraw();
        nextRepeatAt = now + (nextWasDown ? kHoldRepeatMs : kHoldDelayMs);
      }
      if (!nextDown) nextRepeatAt = 0;
      if (batchDown && !batchWasDown) CycleSelectionBatchSize();
      if (hideDown && !hideWasDown) ToggleSelectedDraw();
      if (copyKeyDown && !copyKeyWasDown) CopySelectedKeyToClipboard();
      if (reloadDown && !reloadWasDown) {
        try {
          ReloadMods();
        } catch (const std::exception& exception) {
          _MESSAGE("%s: mod reload failed: %s", kPluginName, exception.what());
        } catch (...) {
          _MESSAGE("%s: mod reload failed: unknown exception", kPluginName);
        }
      }
      if (exportDown && !exportWasDown) {
        CancelBenchmark("export");
        try {
          if (HasSelectedDraw()) {
            ExportSelectedDraw();
          } else {
            _MESSAGE("%s: export needs a selected draw; use F7/F8 first", kPluginName);
          }
        } catch (const std::exception& exception) {
          _MESSAGE("%s: export failed: %s", kPluginName, exception.what());
        } catch (...) {
          _MESSAGE("%s: export failed: unknown exception", kPluginName);
        }
      }
      reloadWasDown = reloadDown;
      exportWasDown = exportDown;
      previousWasDown = previousDown;
      nextWasDown = nextDown;
      batchWasDown = batchDown;
      hideWasDown = hideDown;
      copyKeyWasDown = copyKeyDown;
      UpdateSelectionFlash();
      UpdateSelectionOverlay();
      consecutiveFailures = 0;
    } catch (const std::exception& exception) {
      CancelBenchmark("worker error");
      ++consecutiveFailures;
      if (consecutiveFailures <= 5 || consecutiveFailures % 100 == 0) {
        _MESSAGE("%s: worker step failed (%u in a row), continuing: %s", kPluginName,
                 consecutiveFailures, exception.what());
      }
      Sleep(consecutiveFailures >= 5 ? 1000 : 0);
    } catch (...) {
      CancelBenchmark("worker error");
      // /EHa turns a native fault into a catchable exception, so this is also the path a bad
      // pointer from the engine takes.
      ++consecutiveFailures;
      if (consecutiveFailures <= 5 || consecutiveFailures % 100 == 0) {
        _MESSAGE("%s: worker step failed (%u in a row), continuing: unknown exception",
                 kPluginName, consecutiveFailures);
      }
      Sleep(consecutiveFailures >= 5 ? 1000 : 0);
    }
  }
}

}  // namespace

extern "C" __declspec(dllexport) bool nioh3_modloader_select_next() {
  SelectNextDraw();
  return true;
}

extern "C" __declspec(dllexport) bool nioh3_modloader_select_previous() {
  SelectPreviousDraw();
  return true;
}

extern "C" __declspec(dllexport) bool nioh3_modloader_export_selected() {
  if (!HasSelectedDraw()) return false;
  ExportSelectedDraw();
  return true;
}

extern "C" __declspec(dllexport) bool nioh3_modloader_reload_mods() {
  ReloadMods();
  return true;
}

extern "C" __declspec(dllexport) uintptr_t nioh3_debug_draw_rows() {
  return reinterpret_cast<uintptr_t>(g_rows);
}

extern "C" __declspec(dllexport) uint32_t nioh3_debug_row_count() { return kRowCount; }

extern "C" __declspec(dllexport) uint32_t nioh3_debug_row_size() {
  return static_cast<uint32_t>(sizeof(Row));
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
    geometry_probe::Install();
    InitializeModLoader();
    InstallBufferHooks();
    InstallTextureContentAtDeviceCreation();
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

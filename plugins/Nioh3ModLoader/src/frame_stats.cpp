#include "plugin.h"
#include "frame_stats.h"
#include "config.h"
#include "mod_loader.h"
#include "texture_content.h"

#include <dxgi1_3.h>
#include <safetyhook.hpp>
#include <mutex>

extern std::atomic<uint64_t> g_diagDrawApplied;

namespace {
using Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Create = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateHwnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND,
    const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
SafetyHookInline g_presentHook, g_createHook, g_hwndHook;
Present g_present = nullptr;
Create g_create = nullptr;
CreateHwnd g_hwnd = nullptr;
std::mutex g_frameLock, g_installLock;
PresentWindow g_frames;
IDXGISwapChain* g_chain = nullptr;
int64_t g_frequency = 0;
std::mutex g_benchLock;
PresentWindow g_sample;
uint64_t g_phaseStart = 0, g_sampleStart = 0, g_drawStart = 0, g_textureStart = 0;
uint64_t g_chainSerial = 0, g_testChain = 0;
double g_means[3]{};
bool g_sampling = false;

template<class Fn>
bool Install(void* target, Fn callback, Fn& original, SafetyHookInline& hook) {
  hook = safetyhook::create_inline(target, callback, SafetyHookInline::StartDisabled);
  if (!hook) return false;
  original = reinterpret_cast<Fn>(hook.trampoline().address());
  return hook.enable().has_value();
}

HRESULT STDMETHODCALLTYPE OnPresent(IDXGISwapChain* chain, UINT sync, UINT flags) {
  const auto hr = g_present(chain, sync, flags);
  if (hr == S_OK && !(flags & DXGI_PRESENT_TEST)) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    std::lock_guard lock(g_frameLock);
    if (chain == g_chain) {
      g_frames.Record(now.QuadPart);
      if (g_sampling) g_sample.Record(now.QuadPart);
    }
  }
  return hr;
}

void Observe(IDXGISwapChain* chain, UINT width, UINT height) {
  if (!chain || (width && width < 640) || (height && height < 360)) return;
  std::lock_guard install(g_installLock);
  void* target = (*reinterpret_cast<void***>(chain))[8];
  if (!g_presentHook && !Install(target, OnPresent, g_present, g_presentHook)) {
    _MESSAGE("%s: Present timing unavailable", kPluginName);
    return;
  }
  if (g_presentHook.target_address() != reinterpret_cast<uintptr_t>(target)) return;
  std::lock_guard lock(g_frameLock);
  g_chain = chain;
  ++g_chainSerial;
  g_frames = {};
  _MESSAGE("%s: DXGI Present timing active %ux%u", kPluginName, width, height);
}

HRESULT STDMETHODCALLTYPE OnCreate(IDXGIFactory* factory, IUnknown* device,
                                   DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out) {
  const auto hr = g_create(factory, device, desc, out);
  try {
    if (SUCCEEDED(hr) && desc && out) Observe(*out, desc->BufferDesc.Width, desc->BufferDesc.Height);
  } catch (...) {}
  return hr;
}

HRESULT STDMETHODCALLTYPE OnCreateHwnd(IDXGIFactory2* factory, IUnknown* device, HWND hwnd,
    const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,
    IDXGIOutput* output, IDXGISwapChain1** out) {
  const auto hr = g_hwnd(factory, device, hwnd, desc, fullscreen, output, out);
  try {
    if (SUCCEEDED(hr) && desc && out) Observe(*out, desc->Width, desc->Height);
  } catch (...) {}
  return hr;
}
}  // namespace

void InstallFrameStats() {
  LARGE_INTEGER freq;
  QueryPerformanceFrequency(&freq);
  g_frequency = freq.QuadPart;
  const auto dxgi = LoadLibraryW(L"dxgi.dll");
  if (!dxgi) return;
  const auto create = reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
  IDXGIFactory2* factory = nullptr;
  if (!create || FAILED(create(IID_PPV_ARGS(&factory)))) return;
  auto** methods = *reinterpret_cast<void***>(factory);
  const bool legacy = Install(methods[10], OnCreate, g_create, g_createHook);
  const bool hwnd = Install(methods[15], OnCreateHwnd, g_hwnd, g_hwndHook);
  factory->Release();
  _MESSAGE("%s: DXGI frame timing factory=%d hwnd=%d", kPluginName, legacy, hwnd);
}

namespace {
void StopTest(const char* reason) {
  const auto mode = g_benchMode.load();
  if (mode == BenchMode::Normal) return;
  {
    std::lock_guard lock(g_frameLock);
    g_sampling = false;
  }
  if (mode == BenchMode::C) ResumeTableTracking();
  else g_benchMode.store(BenchMode::Normal);
  _MESSAGE("%s: benchmark %s; normal routing restored", kPluginName, reason);
}

void StartPhase(BenchMode mode, uint64_t now) {
  g_phaseStart = now;
  g_sampleStart = 0;
  g_benchMode.store(mode, std::memory_order_release);
  _MESSAGE("%s: benchmark %c warmup=2s sample=10s", kPluginName, 'A' + int(mode) - 1);
}

void PollBenchmark() {
  static bool held = false;
  const bool down = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
  const bool pressed = down && !held;
  held = down;
  std::lock_guard lock(g_benchLock);
  const auto mode = g_benchMode.load();
  if (!pressed && mode == BenchMode::Normal) return;
  DWORD pid = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &pid);
  if (pid != GetCurrentProcessId()) { StopTest("cancelled: focus lost"); return; }
  const auto now = GetTickCount64();
  uint64_t serial;
  {
    std::lock_guard frame(g_frameLock);
    serial = g_chainSerial;
  }
  if (mode == BenchMode::Normal) {
    if (!ModsEnabled() || !serial || !g_config.textureTableRouting || !g_config.applyGeometry ||
        !g_config.applyTextures || !ConfirmedTextureDraws()) {
      _MESSAGE("%s: benchmark not ready: need Present and active geometry + textures", kPluginName);
      return;
    }
    g_testChain = serial;
    StartPhase(BenchMode::A, now);
    return;
  }
  if (pressed || serial != g_testChain) { StopTest("cancelled: F11 or swap chain changed"); return; }
  if (!g_sampleStart) {
    if (now - g_phaseStart < 2000) return;
    std::lock_guard frame(g_frameLock);
    g_sample = {};
    g_drawStart = g_diagDrawApplied.load();
    g_textureStart = ConfirmedTextureDraws();
    g_sampling = true;
    g_sampleStart = now;
    return;
  }
  if (now - g_sampleStart < 10000) return;
  {
    std::lock_guard frame(g_frameLock);
    g_sampling = false;
  }
  const auto draws = g_diagDrawApplied.load() - g_drawStart;
  const auto textures = ConfirmedTextureDraws() - g_textureStart;
  const double seconds = double(g_sample.total) / g_frequency;
  if (seconds < 9.5 || seconds > 10.5 || g_sample.count == g_sample.intervals.size() ||
      !draws || (mode == BenchMode::A ? !textures : textures != 0)) {
    StopTest("invalid: sample coverage or draw activity");
    return;
  }
  const auto i = int(mode) - 1;
  const double fps = g_sample.Fps(g_frequency);
  g_means[i] = 1000.0 / fps;
  _MESSAGE("%s: benchmark %c FPS=%.2f meanMs=%.3f P99ms=%.3f samples=%zu geometry=%llu textures=%llu",
           kPluginName, 'A' + i, fps, g_means[i], g_sample.P99Ms(g_frequency), g_sample.count, draws, textures);
  if (mode != BenchMode::C) {
    StartPhase(NextBenchMode(mode), now);
    return;
  }
  StopTest("complete");
  _MESSAGE("%s: benchmark delta replacementMs=%.3f copyTrackingMs=%.3f totalMs=%.3f",
           kPluginName, g_means[0]-g_means[1], g_means[1]-g_means[2], g_means[0]-g_means[2]);
}
}  // namespace

void CancelBenchmark(const char* reason) {
  std::lock_guard lock(g_benchLock);
  StopTest(reason);
}

void PollFrameStats() {
  PollBenchmark();
  static auto last = GetTickCount64();
  const auto now = GetTickCount64();
  if (now - last < 5000) return;
  last = now;
  PresentWindow sample;
  {
    std::lock_guard lock(g_frameLock);
    if (!g_frames.count) { g_frames.previous = 0; return; }
    sample = g_frames;
    g_frames.count = 0;
    g_frames.total = 0;
  }
  const double fps = sample.Fps(g_frequency);
  _MESSAGE("%s: Present FPS=%.2f meanMs=%.3f P99ms=%.3f samples=%zu", kPluginName,
           fps, 1000.0 / fps, sample.P99Ms(g_frequency), sample.count);
}

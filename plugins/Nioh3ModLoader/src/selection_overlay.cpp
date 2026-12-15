#include "selection_overlay.h"

#include <atomic>
#include <cstring>
#include <cwchar>
#include <string>

#include "draw_selection.h"
#include "geometry_probe.h"
#include "plugin.h"
#include "resource_export.h"

namespace {

constexpr wchar_t kWindowClass[] = L"Nioh3ModLoaderSelectionOverlay";
HWND g_window = nullptr;
HFONT g_font = nullptr;
std::wstring g_text;
ULONGLONG g_lastUpdate = 0;
uint32_t g_matchRow = UINT32_MAX;
std::string g_matchText;

// Aggregate result of the most recent export, so one texture's report cannot be hidden by a
// later one.
std::atomic<uint64_t> g_coverageHash{0};
std::atomic<uint32_t> g_coverageZeroTiles{0};
std::atomic<uint32_t> g_coverageTotal{0};
std::atomic<bool> g_coverageFailed{false};
ULONGLONG g_coverageStamp = 0;

LRESULT CALLBACK OverlayProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
  switch (message) {
    case WM_NCHITTEST:
      return HTTRANSPARENT;
    case WM_PAINT: {
      PAINTSTRUCT paint{};
      HDC device = BeginPaint(window, &paint);
      RECT client{};
      GetClientRect(window, &client);
      FillRect(device, &client, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
      SetBkMode(device, TRANSPARENT);
      SetTextColor(device, RGB(255, 230, 120));
      SelectObject(device, g_font);
      DrawTextW(device, g_text.c_str(), static_cast<int>(g_text.size()), &client,
                DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);
      EndPaint(window, &paint);
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    default:
      return DefWindowProcW(window, message, wParam, lParam);
  }
}

std::wstring CurrentText() {
  SelectedDraw draw;
  if (!GetSelectedDraw(draw)) return L"Nioh3 ModLoader | no valid selection";
  const auto identity = geometry_probe::Identify({draw.vb[0], draw.ib}, draw.count, draw.start, draw.stride);
  if (identity.key) {
    g_matchRow = draw.rowIndex;
    g_matchText.clear();
  } else if (draw.rowIndex != g_matchRow) {
    g_matchRow = draw.rowIndex;
    if (!BuildSelectedDrawMatch(g_matchText)) g_matchText.clear();
  }
  const uint32_t zeroTiles = g_coverageZeroTiles.load(std::memory_order_relaxed);
  const uint32_t total = g_coverageTotal.load(std::memory_order_relaxed);
  const bool exportFailed = g_coverageFailed.load(std::memory_order_relaxed);
  const wchar_t* status = IsSelectionFlashActive()
                              ? L"[FLASH]"
                              : (IsSelectedDrawHidden()
                                     ? L"[HIDDEN]"
                                     : (exportFailed ? L"[INCOMPLETE]"
                                                     : (zeroTiles != 0 ? L"[ZERO TILES]"
                                                                       : L"[VISIBLE]")));
  wchar_t text[512] = {};
  std::swprintf(text, sizeof(text) / sizeof(text[0]),
                L"Nioh3 ModLoader %ls  %u/%u x%u\nrow %u | hits %llu\ncount %u  start %u  stride %u\nF5 batch  F6 hide  F7/F8 switch  F10 copy  F12 export",
                status, draw.selectionPosition + 1, draw.selectionCount, GetSelectedBatchSize(),
                draw.rowIndex, static_cast<unsigned long long>(draw.hits), draw.count, draw.start,
                draw.stride);
  std::wstring combined = text;
  if (identity.key || !g_matchText.empty()) {
    wchar_t matchLine[256] = {};
    std::swprintf(matchLine, sizeof(matchLine) / sizeof(matchLine[0]),
                  identity.key ? L"\nGeometryKey = %hs" : L"\nmatch = %hs",
                  identity.key ? geometry_probe::KeyText(identity.key).c_str() : g_matchText.c_str());
    combined += matchLine;
  }
  if (total != 0) {
    const uint64_t hash = g_coverageHash.load(std::memory_order_relaxed);
    wchar_t coverage[192] = {};
    if (zeroTiles == 0) {
      std::swprintf(coverage, sizeof(coverage) / sizeof(coverage[0]),
                    L"tex 0x%016llX  %u/%u tiles  OK",
                    static_cast<unsigned long long>(hash), total, total);
    } else {
      std::swprintf(coverage, sizeof(coverage) / sizeof(coverage[0]),
                    L"tex 0x%016llX  %u/%u non-zero  ZERO TILES: %u (unverified)",
                    static_cast<unsigned long long>(hash), total - zeroTiles, total, zeroTiles);
    }
    combined += L"\n";
    combined += coverage;
  }
  return combined;
}

}  // namespace

void ResetTextureCoverageReport() {
  g_coverageHash.store(0, std::memory_order_relaxed);
  g_coverageZeroTiles.store(0, std::memory_order_relaxed);
  g_coverageTotal.store(0, std::memory_order_relaxed);
  g_coverageFailed.store(false, std::memory_order_relaxed);
  g_coverageStamp = 0;
}

void SetTextureCoverageReport(uint64_t resource, uint32_t zeroTiles, uint32_t totalTiles,
                              bool failed) {
  g_coverageHash.store(resource, std::memory_order_relaxed);
  g_coverageZeroTiles.store(zeroTiles, std::memory_order_relaxed);
  g_coverageTotal.store(totalTiles, std::memory_order_relaxed);
  g_coverageFailed.store(failed, std::memory_order_relaxed);
  g_coverageStamp = GetTickCount64();
}

void CopySelectedMatchToClipboard() {
  std::string match;
  SelectedDraw draw;
  if (!GetSelectedDraw(draw) || draw.kind != 1) return;
  if (!(GetAsyncKeyState(VK_SHIFT) & 0x8000)) {
    match = geometry_probe::KeyText(geometry_probe::Identify(
        {draw.vb[0], draw.ib}, draw.count, draw.start, draw.stride).key);
  }
  if (match.empty() && !BuildSelectedDrawMatch(match)) return;
  if (!OpenClipboard(g_window)) return;
  EmptyClipboard();
  const SIZE_T bytes = match.size() + 1;
  HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
  if (memory != nullptr) {
    void* data = GlobalLock(memory);
    if (data != nullptr) {
      std::memcpy(data, match.c_str(), bytes);
      GlobalUnlock(memory);
      if (SetClipboardData(CF_TEXT, memory)) memory = nullptr;
    }
  }
  if (memory != nullptr) GlobalFree(memory);
  CloseClipboard();
}

void InitializeSelectionOverlay() {
  if (g_window != nullptr) return;
  WNDCLASSEXW windowClass{};
  windowClass.cbSize = sizeof(windowClass);
  windowClass.hInstance = GetModuleHandleW(nullptr);
  windowClass.lpszClassName = kWindowClass;
  windowClass.lpfnWndProc = OverlayProc;
  windowClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
  windowClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
  if (RegisterClassExW(&windowClass) == 0) return;
  g_font = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_DONTCARE, L"Consolas");
  g_window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                             kWindowClass, L"Nioh3ModLoader Selection", WS_POPUP, 0, 0, 780, 196,
                             nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (g_window == nullptr) return;
  SetLayeredWindowAttributes(g_window, 0, 220, LWA_ALPHA);
}

void UpdateSelectionOverlay() {
  MSG message{};
  while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  if (g_window == nullptr) return;
  const ULONGLONG now = GetTickCount64();
  if (now - g_lastUpdate < 200) return;
  g_lastUpdate = now;

  if (!HasSelectedDraw()) {
    ShowWindow(g_window, SW_HIDE);
    return;
  }
  const std::wstring text = CurrentText();
  if (text != g_text) {
    g_text = text;
    InvalidateRect(g_window, nullptr, TRUE);
  }
  HWND game = FindWindowW(nullptr, L"Nioh 3");
  if (game == nullptr || IsIconic(game)) {
    ShowWindow(g_window, SW_HIDE);
    return;
  }
  RECT client{};
  GetClientRect(game, &client);
  POINT origin{client.left, client.top};
  ClientToScreen(game, &origin);
  SetWindowPos(g_window, HWND_TOPMOST, origin.x + 20, origin.y + 20, 780, 176,
               SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

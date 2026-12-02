#include "selection_overlay.h"

#include <atomic>
#include <cwchar>

#include "draw_selection.h"
#include "plugin.h"

namespace {

constexpr wchar_t kWindowClass[] = L"Nioh3ModLoaderSelectionOverlay";
HWND g_window = nullptr;
HFONT g_font = nullptr;
std::wstring g_text;
ULONGLONG g_lastUpdate = 0;

// Most recent texture readback, so a short fall in mip 0 coverage is visible while playing instead
// of only in the log.
std::atomic<uint32_t> g_coverageHash{0};
std::atomic<uint32_t> g_coverageMissing{0};
std::atomic<uint32_t> g_coverageTotal{0};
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
      SetTextColor(device, IsSelectedDrawHidden() ? RGB(255, 100, 100) : RGB(255, 230, 120));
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
  wchar_t text[768] = {};
  if (draw.modelHash != 0) {
    std::swprintf(text, sizeof(text) / sizeof(text[0]),
                  L"Nioh3 ModLoader %ls [%ls] %u/%u x%u\nModel 0x%08X | row %u | part %u/%u | draws %u\ncount %u  start %u  stride %u  | skip %llu\nF7/F8 switch   F6 hide/show   F12 export",
                  IsG1mSelectionMode() ? L"G1M" : L"VB",
                  IsSelectionFlashActive() ? L"FLASH" : IsSelectedDrawHidden() ? L"HIDDEN" : L"VISIBLE",
                  draw.selectionPosition, draw.selectionCount, GetSelectedBatchSize(), draw.modelHash,
                  draw.rowIndex, draw.modelPart + 1, draw.modelPartCount, draw.groupDrawCount,
                  draw.count, draw.start, draw.stride,
                  static_cast<unsigned long long>(GetSelectedSkipCount()));
  } else {
    std::swprintf(text, sizeof(text) / sizeof(text[0]),
                  L"Nioh3 ModLoader %ls [%ls] %u/%u x%u\nUnmatched draw %u | hits %llu\ncount %u  start %u  stride %u  | skip %llu\nF7/F8 switch   F6 hide/show   F12 export",
                  IsG1mSelectionMode() ? L"G1M" : L"VB",
                  IsSelectionFlashActive() ? L"FLASH" : IsSelectedDrawHidden() ? L"HIDDEN" : L"VISIBLE",
                  draw.selectionPosition, draw.selectionCount, GetSelectedBatchSize(), draw.rowIndex,
                  static_cast<unsigned long long>(draw.hits), draw.count, draw.start, draw.stride,
                  static_cast<unsigned long long>(GetSelectedSkipCount()));
  }
  const uint32_t missing = g_coverageMissing.load(std::memory_order_relaxed);
  const uint32_t total = g_coverageTotal.load(std::memory_order_relaxed);
  if (total != 0) {
    const uint32_t hash = g_coverageHash.load(std::memory_order_relaxed);
    const bool recent = GetTickCount64() - g_coverageStamp < 20000;
    std::wstring combined = text;
    wchar_t coverage[192] = {};
    if (missing == 0) {
      std::swprintf(coverage, sizeof(coverage) / sizeof(coverage[0]),
                    L"tex 0x%08X  %u/%u tiles  OK", hash, total, total);
      combined += L"\n";
      combined += coverage;
    } else {
      std::swprintf(coverage, sizeof(coverage) / sizeof(coverage[0]),
                    L"tex 0x%08X  %u/%u tiles  INCOMPLETE: %u unmapped%ls",
                    hash, total - missing, total, missing, recent ? L"" : L" (old)");
      combined += L"\n";
      combined += coverage;
      combined += L"\nre-export with the item close-up / at the main menu for full mip0";
    }
    return combined;
  }
  return text;
}

}  // namespace

void SetTextureCoverageReport(uint32_t assetHash, uint32_t missingTiles, uint32_t totalTiles) {
  g_coverageHash.store(assetHash, std::memory_order_relaxed);
  g_coverageMissing.store(missingTiles, std::memory_order_relaxed);
  g_coverageTotal.store(totalTiles, std::memory_order_relaxed);
  g_coverageStamp = GetTickCount64();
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
                             kWindowClass, L"Nioh3ModLoader Selection", WS_POPUP, 0, 0, 780, 176,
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

#include "diagnostics.h"

namespace {

struct Text {
  char data[4096];
  size_t size = 0;
};

void Append(Text& text, const char* value) {
  if (value == nullptr) value = "<null>";
  while (*value != '\0' && text.size + 1 < sizeof(text.data)) {
    text.data[text.size++] = *value++;
  }
}

void AppendNumber(Text& text, uint64_t value, uint32_t base = 10, uint32_t width = 0) {
  char digits[32];
  uint32_t count = 0;
  do {
    const uint32_t digit = static_cast<uint32_t>(value % base);
    digits[count++] = static_cast<char>(digit < 10 ? '0' + digit : 'A' + digit - 10);
    value /= base;
  } while (value != 0 && count < sizeof(digits));
  while (count < width && count < sizeof(digits)) digits[count++] = '0';
  while (count != 0 && text.size + 1 < sizeof(text.data)) {
    text.data[text.size++] = digits[--count];
  }
}

void AppendHex(Text& text, uint64_t value) {
  Append(text, "0x");
  AppendNumber(text, value, 16);
}

struct ModuleEntry {
  const wchar_t* moduleName;
  const char* label;
  uintptr_t base = 0;
  size_t size = 0;
};

ModuleEntry g_modules[] = {
    {nullptr, kPluginName},
    {L"Nioh3.exe", "Nioh3.exe"},
    {L"d3d12.dll", "d3d12.dll"},
    {L"D3D12Core.dll", "D3D12Core.dll"},
    {L"dxgi.dll", "dxgi.dll"},
    {L"nvwgf2umx.dll", "nvwgf2umx.dll"},
    {L"win32u.dll", "win32u.dll"},
    {L"ntdll.dll", "ntdll.dll"},
    {L"KERNELBASE.dll", "KERNELBASE.dll"},
    {L"kernel32.dll", "kernel32.dll"},
};

HANDLE g_file = INVALID_HANDLE_VALUE;
std::atomic<const char*> g_phase{"startup"};
std::atomic<uint32_t> g_assetHash{0};
std::atomic<uintptr_t> g_detail{0};
LPTOP_LEVEL_EXCEPTION_FILTER g_previousFilter = nullptr;
thread_local bool g_recordingException = false;

void AppendAddress(Text& text, uintptr_t address) {
  for (const ModuleEntry& module : g_modules) {
    if (module.base == 0 || address < module.base || address - module.base >= module.size) continue;
    Append(text, module.label);
    Append(text, "+");
    AppendHex(text, address - module.base);
    return;
  }
  AppendHex(text, address);
}

void Write(Text& text) {
  Append(text, "\r\n");
  if (g_file == INVALID_HANDLE_VALUE) return;
  DWORD written = 0;
  WriteFile(g_file, text.data, static_cast<DWORD>(text.size), &written, nullptr);
}

void Begin(Text& text, const char* kind) {
  SYSTEMTIME time{};
  GetSystemTime(&time);
  AppendNumber(text, time.wYear, 10, 4);
  Append(text, "-");
  AppendNumber(text, time.wMonth, 10, 2);
  Append(text, "-");
  AppendNumber(text, time.wDay, 10, 2);
  Append(text, "T");
  AppendNumber(text, time.wHour, 10, 2);
  Append(text, ":");
  AppendNumber(text, time.wMinute, 10, 2);
  Append(text, ":");
  AppendNumber(text, time.wSecond, 10, 2);
  Append(text, ".");
  AppendNumber(text, time.wMilliseconds, 10, 3);
  Append(text, "Z [");
  Append(text, kind);
  Append(text, "] tid=");
  AppendNumber(text, GetCurrentThreadId());
}

bool ShouldRecord(DWORD code) {
  switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case EXCEPTION_DATATYPE_MISALIGNMENT:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_STACK_OVERFLOW:
    case EXCEPTION_BREAKPOINT:
    case EXCEPTION_SINGLE_STEP:
    case 0xC0000025:  // STATUS_NONCONTINUABLE_EXCEPTION
    case 0xC0000374:  // STATUS_HEAP_CORRUPTION
    case 0xC0000409:  // STATUS_STACK_BUFFER_OVERRUN
    case 0xC0000602:  // STATUS_FAIL_FAST_EXCEPTION
      return true;
    default:
      return false;
  }
}

void RecordException(EXCEPTION_POINTERS* info, const char* kind) {
  if (info == nullptr || info->ExceptionRecord == nullptr || g_recordingException) return;
  g_recordingException = true;
  Text text{};
  Begin(text, kind);
  const EXCEPTION_RECORD& exception = *info->ExceptionRecord;
  Append(text, " code=");
  AppendHex(text, exception.ExceptionCode);
  Append(text, " flags=");
  AppendHex(text, exception.ExceptionFlags);
  Append(text, " address=");
  AppendAddress(text, reinterpret_cast<uintptr_t>(exception.ExceptionAddress));
  Append(text, " phase=");
  Append(text, g_phase.load(std::memory_order_acquire));
  Append(text, " asset=");
  AppendHex(text, g_assetHash.load(std::memory_order_acquire));
  Append(text, " detail=");
  AppendHex(text, g_detail.load(std::memory_order_acquire));
  for (ULONG i = 0; i < exception.NumberParameters && i < 4; ++i) {
    Append(text, " param");
    AppendNumber(text, i);
    Append(text, "=");
    AppendHex(text, exception.ExceptionInformation[i]);
  }
  if (info->ContextRecord != nullptr) {
    const CONTEXT& context = *info->ContextRecord;
    Append(text, " RIP=");
    AppendAddress(text, context.Rip);
    Append(text, " RSP=");
    AppendHex(text, context.Rsp);
    Append(text, " RBP=");
    AppendHex(text, context.Rbp);
  }
  void* stack[32] = {};
  const USHORT frames = RtlCaptureStackBackTrace(1, 32, stack, nullptr);
  Append(text, " stack:");
  for (USHORT i = 0; i < frames; ++i) {
    Append(text, " ");
    AppendAddress(text, reinterpret_cast<uintptr_t>(stack[i]));
  }
  Write(text);
  g_recordingException = false;
}

LONG CALLBACK VectoredHandler(EXCEPTION_POINTERS* info) {
  if (info != nullptr && info->ExceptionRecord != nullptr &&
      ShouldRecord(info->ExceptionRecord->ExceptionCode)) {
    RecordException(info, "native");
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI UnhandledHandler(EXCEPTION_POINTERS* info) {
  RecordException(info, "unhandled");
  if (g_previousFilter != nullptr && g_previousFilter != &UnhandledHandler) {
    return g_previousFilter(info);
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

void RefreshDiagnosticModules() {
  for (ModuleEntry& module : g_modules) {
    HMODULE handle = nullptr;
    if (module.moduleName == nullptr) {
      handle = reinterpret_cast<HMODULE>(module.base);
    } else {
      handle = GetModuleHandleW(module.moduleName);
      module.base = reinterpret_cast<uintptr_t>(handle);
    }
    if (handle == nullptr) continue;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(handle);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) continue;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        reinterpret_cast<const uint8_t*>(handle) + dos->e_lfanew);
    if (nt->Signature == IMAGE_NT_SIGNATURE) module.size = nt->OptionalHeader.SizeOfImage;
  }
}

bool InitializeDiagnostics(HMODULE pluginModule) {
  for (ModuleEntry& module : g_modules) {
    if (module.moduleName == nullptr) module.base = reinterpret_cast<uintptr_t>(pluginModule);
  }
  RefreshDiagnosticModules();
  const std::filesystem::path path =
      PluginDirectory().parent_path() / "logs" / (std::string(kPluginName) + "_diagnostics.log");
  std::error_code error;
  std::filesystem::create_directories(path.parent_path(), error);
  g_file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                       OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  AddVectoredExceptionHandler(1, &VectoredHandler);
  g_previousFilter = SetUnhandledExceptionFilter(&UnhandledHandler);
  DiagnosticCheckpoint("diagnostics.ready");
  _MESSAGE("%s: native diagnostics: %s", kPluginName, path.string().c_str());
  return g_file != INVALID_HANDLE_VALUE;
}

void DiagnosticStage(const char* phase, uint32_t assetHash, uintptr_t detail) {
  g_phase.store(phase, std::memory_order_release);
  g_assetHash.store(assetHash, std::memory_order_release);
  g_detail.store(detail, std::memory_order_release);
}

void DiagnosticCheckpoint(const char* phase, uint32_t assetHash, uintptr_t detail) {
  DiagnosticStage(phase, assetHash, detail);
  Text text{};
  Begin(text, "checkpoint");
  Append(text, " phase=");
  Append(text, phase);
  Append(text, " asset=");
  AppendHex(text, assetHash);
  Append(text, " detail=");
  AppendHex(text, detail);
  Append(text, " tick=");
  AppendNumber(text, GetTickCount64());
  Write(text);
}

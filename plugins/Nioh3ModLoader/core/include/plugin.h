// Shared constants and module helpers for the single-draw mod loader.
//
// The plugin only needs three things:
//   module_utils.cpp      address resolution and .text validation
//   config.*              Nioh3ModLoader.ini entry points
//   draw_table.*          the aggregated draw table used by F7/F8
//   ktgl_views.*          KTGL vertex / index views built around our own buffers
//   own_mesh.*            GpuBufferCreate/MapMode hooks and our buffer upload
//   tokens.*              the token handler hooks (3C/3D/6A/69)
//   main.cpp              plugin entry point and the background worker
#pragma once

#define NOMINMAX
#include <Windows.h>

#include <LogUtils.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#ifndef NIOH3_PLUGIN_NAME
#define NIOH3_PLUGIN_NAME "Nioh3ModLoader"
#endif
#ifndef NIOH3_CONFIG_SECTION
#define NIOH3_CONFIG_SECTION "Nioh3ModLoader"
#endif
#ifndef NIOH3_MODS_DIRECTORY
#define NIOH3_MODS_DIRECTORY "mods"
#endif
#ifndef NIOH3_TEXTURE_DIRECTORY
#define NIOH3_TEXTURE_DIRECTORY "Nioh3ModLoader_textures"
#endif

constexpr const char* kPluginName = NIOH3_PLUGIN_NAME;
constexpr const char* kConfigSection = NIOH3_CONFIG_SECTION;
constexpr const char* kModsDirectory = NIOH3_MODS_DIRECTORY;
constexpr const char* kTextureDirectory = NIOH3_TEXTURE_DIRECTORY;

// A buffer returned by the engine's GpuBufferCreate keeps its ID3D12Resource here. That
// object is a real D3D12 object (vtable inside D3D12Core.dll), which is what makes it the
// safe handle for anything D3D12-side: the engine's own wrappers are not.
constexpr uintptr_t kGpuBufferResourceOffset = 0x18;

// ID3D12DeviceChild::GetDevice, i.e. slot 7 of a real D3D12 object's vtable.
constexpr uintptr_t kVtableGetDevice = 0x38;

// Path of the loaded ini, set once at initialize. Every feature resolves its own
// files next to it, so the plugin keeps working when the game directory moves.
extern char g_iniPath[MAX_PATH];
std::filesystem::path PluginDirectory();

// Address helpers. Every engine address is validated against .text before it is used:
// a game update that moves a function then degrades to "not hooked" instead of
// calling into the middle of something else.
bool InsideText(uintptr_t address);
uintptr_t Resolve(uintptr_t rva, const char* name);
uintptr_t ResolveFn(const char* name, const char* pattern, uintptr_t rva);

// The signature half of ResolveFn, on its own: 0 when the pattern is missing or does not match
// exactly once. Callers that have another way in (the token table) try this first and fall back.
uintptr_t ResolveBySignature(const char* name, const char* pattern);

// True when the pattern matches at exactly this address (used to check a function did not move).
bool PatternMatchesAt(uintptr_t address, const char* pattern);

// Resolve by rva and keep the result only if the function still starts with the pattern's bytes.
// A moved rva almost always lands inside .text, pointing at whatever took that spot.
uintptr_t ResolveGuarded(uintptr_t rva, const char* name, const char* pattern);

// Logs the first bytes at a resolved function, before it is hooked. Called only when the signature
// stopped matching, so a game update prints exactly what a new pattern is built from - the exe's
// .text is encrypted on disk, so the bytes can only come from the live process.
void LogEntryBytes(const char* name, uintptr_t address);

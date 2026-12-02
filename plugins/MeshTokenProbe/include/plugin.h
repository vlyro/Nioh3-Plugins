// Shared constants and module helpers for MeshTokenProbe and derived mod loaders.
//
// The plugin is split one file per feature:
//   module_utils.cpp  address resolution and .text validation
//   config.*          ini parsing (live keys are re-read on every dump)
//   draw_table.*      the aggregated draw table, marker interning and the CSV dump
//   replacement.*     skip rules and the from/with buffer substitution
//   ktgl_views.*      KTGL vertex / index views built around our own buffers
//   own_mesh.*        GpuBufferCreate/MapMode hooks, upload and hot reload
//   asset_index.*     replay-thread asset lookup and background texture work
//   replay_task.*     small tasks marshalled back to the replay thread
//   runtime_texture.* verified GameAsset -> runtime Tex links
//   mesh_asset.*      ModelData -> per-submesh VB/IB descriptors
//   g1m_mesh.*        bounded G1M/G1MG geometry extraction
//   g1t_texture.*     G1T/G1TS stream decode and linear DDS generation
//   mesh_mods.*       Mesh_Mods packages, per-part buffers/views and F9 reload
//   texture_replace.* DDS upload, GPU completion and mip-0 readback verification
//   diagnostics.*     native exception context and F9 phase checkpoints
//   tokens.*          the token handler hooks (3C/3D/6A/69 and the markers)
//   main.cpp          plugin entry point and the background worker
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
#define NIOH3_PLUGIN_NAME "MeshTokenProbe"
#endif
#ifndef NIOH3_CONFIG_SECTION
#define NIOH3_CONFIG_SECTION "MeshTokenProbe"
#endif
#ifndef NIOH3_MODS_DIRECTORY
#define NIOH3_MODS_DIRECTORY "Mesh_Mods"
#endif
#ifndef NIOH3_TEXTURE_DIRECTORY
#define NIOH3_TEXTURE_DIRECTORY "MeshTokenProbe_textures"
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

// Same, but for a pattern that matches a `call` instruction: the rva fallback then names
// the callee while the signature names a call site, and the returned pointer is the
// callee either way.
uintptr_t ResolveCall(uintptr_t rva, const char* pattern, const char* name);

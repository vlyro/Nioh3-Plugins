#include "mod_loader.h"
#include "texture_write.h"

#include <d3d12.h>

#include <string>

#include "config.h"
#include "plugin.h"


bool ApplyTextureOverride(const TextureOverrideArm& arm, uintptr_t descriptor, uintptr_t original,
                          std::string& error) {
  auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
  if (device == nullptr || arm.resource == 0 || descriptor == 0) {
    error = "device or resource missing";
    return false;
  }
  if (original == arm.resource) return true;  // already points at our replacement
  if (original == 0) g_diagTextureUnknown.fetch_add(1, std::memory_order_relaxed);
  if (arm.shaderRegister == 3) {
    static std::atomic<uint64_t> t3Log{0};
    if (t3Log.fetch_add(1, std::memory_order_relaxed) < 24) {
      _MESSAGE("%s: t3 descriptor=0x%llX current=0x%llX ours=0x%llX", kPluginName,
               static_cast<unsigned long long>(descriptor),
               static_cast<unsigned long long>(original),
               static_cast<unsigned long long>(arm.resource));
    }
  }
  D3D12_RESOURCE_DESC originalDesc{};
  bool haveOriginal = false;
  if (arm.hasOriginal) {
    if (original == 0) {
      error = "original texture is not tracked";
      return false;
    }
    originalDesc = reinterpret_cast<ID3D12Resource*>(original)->GetDesc();
    haveOriginal = true;
    if (arm.shaderRegister != 0 &&
        originalDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
      error = "original is not a 2D texture";
      return false;
    }
    // The recorded properties guard the in-place copy, not the SRV override: a reload can hand the
    // same material slot a different mip chain, and refusing to override then leaves the original.
    const bool shapeMatches =
        (arm.originalWidth == 0 || originalDesc.Width == arm.originalWidth) &&
        (arm.originalHeight == 0 || originalDesc.Height == arm.originalHeight) &&
        (arm.originalMips == 0 || originalDesc.MipLevels == arm.originalMips) &&
        (arm.originalArraySize == 0 || originalDesc.DepthOrArraySize == arm.originalArraySize);
    if (!shapeMatches) {
      static std::atomic<uint64_t> shapeLog{0};
      if (shapeLog.fetch_add(1, std::memory_order_relaxed) < 24) {
        _MESSAGE("%s: texture override ps=t%u: original differs from export (fmt=%u %llux%llu mips=%u array=%u vs fmt=%u %ux%u mips=%u array=%u) - using SRV override",
                 kPluginName, arm.shaderRegister, static_cast<uint32_t>(originalDesc.Format),
                 static_cast<unsigned long long>(originalDesc.Width),
                 static_cast<unsigned long long>(originalDesc.Height), originalDesc.MipLevels,
                 originalDesc.DepthOrArraySize, arm.originalFormat, arm.originalWidth,
                 arm.originalHeight, arm.originalMips, arm.originalArraySize);
      }
    }
  }
  // The resource -> replacement map is what makes the engine build its own SRVs from the mod's
  // texture, and it is keyed by a raw resource address. It must therefore only ever hold a resource
  // that could *not* be written in place: registering a written one is both pointless (the engine's
  // own resource already holds the mod's pixels) and dangerous, because the address outlives the
  // resource - the engine frees a weapon texture, hands the same address to a level texture, and
  // then every SRV created for that level texture is silently pointed at the weapon's replacement.
  // That is the "the mod's texture appeared on a wall" report. The write paths clear the entry.
  const auto forgetSubstitution = [&]() {
    if (!haveOriginal) return;
    std::lock_guard lock(g_textureMutex);
    g_textureTargets.erase(original);
  };
  if (haveOriginal && arm.shaderRegister == 3) {
    static std::atomic<uint64_t> copyCheckLog{0};
    if (copyCheckLog.fetch_add(1, std::memory_order_relaxed) < 8) {
      _MESSAGE("%s: copy check ps=t3 original fmt=%u %llux%llu mips=%u array=%u | replacement fmt=%u %ux%u mips=%u array=%u",
               kPluginName, static_cast<uint32_t>(originalDesc.Format),
               static_cast<unsigned long long>(originalDesc.Width),
               static_cast<unsigned long long>(originalDesc.Height), originalDesc.MipLevels,
               originalDesc.DepthOrArraySize, arm.replaceFormat, arm.replaceWidth,
               arm.replaceHeight, arm.replaceMips, arm.replaceArraySize);
    }
  }
  // A typeless original and a concrete replacement of the same family have identical block layout,
  // so they can be written in place too; comparing the raw enum would send those to the SRV
  // override, which is the path that flickers.
  const auto familyOf = [](uint32_t format) {
    const uint32_t concrete = ConcreteFormat(format);
    return concrete != 0 ? concrete : format;
  };
  const bool sameShape =
      haveOriginal &&
      familyOf(static_cast<uint32_t>(originalDesc.Format)) == familyOf(arm.replaceFormat) &&
      originalDesc.Width == arm.replaceWidth && originalDesc.Height == arm.replaceHeight &&
      originalDesc.MipLevels == arm.replaceMips &&
      originalDesc.DepthOrArraySize == arm.replaceArraySize;
  const bool swizzled = haveOriginal && IsSwizzledTextureLayout(originalDesc.Layout);
  const bool copyWorks = original != 0;
  // The buffer write fills mip 0 only, so it does not need matching mip/array counts: those come
  // from the engine's own mip chain and our extra layers simply go unused. Requiring them sent
  // half of the slots to the per-draw SRV override, which is the path that flickers.
  const bool convertible =
      haveOriginal &&
      CanAdaptFormat(static_cast<uint32_t>(originalDesc.Format), arm.replaceFormat) &&
      originalDesc.Width == arm.replaceWidth && originalDesc.Height == arm.replaceHeight &&
      originalDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  const bool writableShape =
      haveOriginal &&
      (familyOf(static_cast<uint32_t>(originalDesc.Format)) == familyOf(arm.replaceFormat) ||
       convertible) &&
      originalDesc.Width == arm.replaceWidth && originalDesc.Height == arm.replaceHeight &&
      originalDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  // The buffer write is what replaces the useless texture-to-texture copy for swizzled resources, so
  // it must not be gated on the copy path: a resource where the copy was measured to do nothing is
  // exactly the one that needs the buffer write, not the SRV override.
  const bool bufferWrite =
      writableShape && haveOriginal && original != 0 && (swizzled || g_config.textureTileWrite);
  const bool copyable = sameShape && copyWorks && !bufferWrite;
  if (bufferWrite) {
    std::string writeError;
    if (EnsureTiledWrite(original, arm, originalDesc, writeError)) {
      static std::atomic<uint64_t> writeLog{0};
      if (writeLog.fetch_add(1, std::memory_order_relaxed) < 16) {
        _MESSAGE("%s: texture written into original resource ps=t%u resource=0x%llX", kPluginName,
                 arm.shaderRegister, static_cast<unsigned long long>(original));
      }
      // The write is trusted on purpose: reading a 64KB swizzled resource back is not a defined
      // operation, so the comparison cannot say whether the write or the read failed, and a false
      // "did not land" falls back to the per-draw SRV override, which is what flickers. Measured in
      // game: the buffer write does put the mod's pixels on screen, while the readback disagrees.
      g_diagTextureWrites.fetch_add(1, std::memory_order_relaxed);
      forgetSubstitution();
      return true;
    }
    static std::atomic<uint64_t> writeFailLog{0};
    if (writeFailLog.fetch_add(1, std::memory_order_relaxed) < 8) {
      _MESSAGE("%s: texture write unavailable ps=t%u: %s - using SRV override", kPluginName,
               arm.shaderRegister, writeError.c_str());
    }
  }
  if (copyable) {
    const uintptr_t boundResource = original;
    if (boundResource == 0) {
      error = "original texture is not tracked";
      return false;
    }
    const uint64_t now = GetTickCount64();
    uint32_t uploads = 0;
    bool upToDate = false;
    bool throttled = false;
    {
      std::lock_guard lock(g_textureMutex);
      const bool fresh = g_copiedTextures.find(boundResource) == g_copiedTextures.end();
      CopiedTexture& state = g_copiedTextures[boundResource];
      if (fresh) {
        g_copiedTextureCount.store(static_cast<uint32_t>(g_copiedTextures.size()),
                                   std::memory_order_release);
      }
      // A recycled address can carry a different texture now; the recorded shape tells us.
      if (state.width != originalDesc.Width || state.height != originalDesc.Height ||
          state.format != static_cast<uint32_t>(originalDesc.Format) ||
          state.mips != originalDesc.MipLevels ||
          state.arraySize != originalDesc.DepthOrArraySize) {
        state = CopiedTexture{};
        state.width = originalDesc.Width;
        state.height = originalDesc.Height;
        state.format = static_cast<uint32_t>(originalDesc.Format);
        state.mips = originalDesc.MipLevels;
        state.arraySize = originalDesc.DepthOrArraySize;
      }
      uploads = state.uploads;
      upToDate = state.copied && state.copiedUploads == state.uploads;
      throttled = !upToDate && now < state.nextCopy;
    }
    if (upToDate || throttled) return true;
    std::string copyError;
    if (CopyReplacementIntoOriginal(reinterpret_cast<ID3D12Resource*>(boundResource),
                                    reinterpret_cast<ID3D12Resource*>(arm.resource),
                                    originalDesc, copyError)) {
      {
        std::lock_guard lock(g_textureMutex);
        CopiedTexture& state = g_copiedTextures[boundResource];
        state.copied = true;
        state.copiedUploads = uploads;  // an upload during the copy leaves uploads ahead
        state.nextCopy = now + 400;
      }
      _MESSAGE("%s: texture copied into original resource ps=t%u resource=0x%llX (uploads=%u layout=%u)",
               kPluginName, arm.shaderRegister, static_cast<unsigned long long>(boundResource),
               uploads, static_cast<uint32_t>(originalDesc.Layout));
      g_diagTextureCopies.fetch_add(1, std::memory_order_relaxed);
      forgetSubstitution();
      return true;
    }
    error = "in-place copy failed: " + copyError;
    static std::atomic<uint64_t> copyFailLog{0};
    if (copyFailLog.fetch_add(1, std::memory_order_relaxed) < 8) {
      _MESSAGE("%s: in-place copy failed ps=t%u: %s", kPluginName, arm.shaderRegister,
               copyError.c_str());
    }
  }
  // The view override has to describe a shape the engine's material can sample: the layer count and
  // the dimension. Binding a 9-layer view where the shader indexes 12 reads past the end of the
  // array (measured on the sheath's t17: export BC6H array 9, runtime BC7 array 12) and shows up as
  // garbage, and a non-2D slot cannot take a 2D view at all.
  //
  // The format family is *not* part of that: the view describes our own texture, so a BC7
  // replacement on a BC1 slot is a legal SRV (the shader decodes both to float). Refusing it dropped
  // the slot whenever a glamour round trip handed the same material another appearance's textures -
  // measured as "runtime fmt=71 (BC1) array=1, export fmt=97 (BC7) array=1" for 716 draws, and the
  // reason part of the weapon went back to vanilla after switching appearances and back.
  if (haveOriginal &&
      (originalDesc.DepthOrArraySize != std::max(1u, arm.replaceArraySize) ||
       originalDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)) {
    static std::atomic<uint64_t> mismatchLog{0};
    if (mismatchLog.fetch_add(1, std::memory_order_relaxed) < 16) {
      _MESSAGE("%s: leaving the engine's texture for ps=t%u: layer count or dimension differs from the export (runtime fmt=%u array=%u dim=%u, export fmt=%u array=%u)",
               kPluginName, arm.shaderRegister, static_cast<uint32_t>(originalDesc.Format),
               originalDesc.DepthOrArraySize, static_cast<uint32_t>(originalDesc.Dimension),
               arm.replaceFormat, arm.replaceArraySize);
    }
    // The caller logs this, so it has to name the reason: an empty string made a skipped slot
    // indistinguishable from a slot that was never reached.
    error = "layer count or dimension differs from the export";
    return false;
  }
  // The engine creates the SRV for this resource itself (measured: hundreds of creations within
  // seconds), and the substitution callback hands it the mod's texture when it does. Writing the
  // descriptor here as well is what raced with the engine, so leave the descriptor to the engine.
  if (g_config.textureSrvSubstitute && haveOriginal) {
    // The one case the map exists for: the pixels could not be written, so the engine's next SRV
    // for this resource has to be built from ours. Registered here, not on entry, so only slots that
    // really need it are remembered (see the note at the top of this function).
    {
      std::lock_guard lock(g_textureMutex);
      g_textureTargets[original] = arm;
    }
    static std::atomic<uint64_t> substituteOnlyLog{0};
    if (substituteOnlyLog.fetch_add(1, std::memory_order_relaxed) < 8) {
      _MESSAGE("%s: texture ps=t%u left to the engine's own SRV creation (resource=0x%llX fmt=%u %llux%llu mips=%u array=%u)",
               kPluginName, arm.shaderRegister, static_cast<unsigned long long>(original),
               static_cast<uint32_t>(originalDesc.Format),
               static_cast<unsigned long long>(originalDesc.Width),
               static_cast<unsigned long long>(originalDesc.Height), originalDesc.MipLevels,
               originalDesc.DepthOrArraySize);
    }
    return true;
  }
  D3D12_SHADER_RESOURCE_VIEW_DESC view{};
  if (!BuildReplacementViewDesc(arm, view, error)) return false;
  {
    // Why the resource write was not used: this is the only path that writes into a descriptor the
    // engine also writes, so every occurrence is worth naming.
    const char* reason = "no original resource";    if (haveOriginal) {
      if (!writableShape) reason = "shape or format cannot be written";
      else if (!swizzled && !g_config.textureTileWrite) reason = "original is linear";
      else reason = "no original";
    }
    static std::atomic<uint64_t> srvLog{0};
    if (srvLog.fetch_add(1, std::memory_order_relaxed) < 32) {
      _MESSAGE("%s: SRV override ps=t%u (%s) resource=0x%llX fmt=%u %llux%llu mips=%u array=%u",
               kPluginName, arm.shaderRegister, reason,
               static_cast<unsigned long long>(original),
               static_cast<uint32_t>(originalDesc.Format),
               static_cast<unsigned long long>(originalDesc.Width),
               static_cast<unsigned long long>(originalDesc.Height), originalDesc.MipLevels,
               originalDesc.DepthOrArraySize);
    }
  }
  device->CreateShaderResourceView(reinterpret_cast<ID3D12Resource*>(arm.resource), &view,
                                   D3D12_CPU_DESCRIPTOR_HANDLE{descriptor});
  {
    std::lock_guard lock(g_textureMutex);
    if (g_overriddenDescriptors.size() < 512 &&
        g_overriddenDescriptors.find(descriptor) == g_overriddenDescriptors.end()) {
      g_overriddenDescriptors[descriptor] = arm;
      g_overriddenCount.store(static_cast<uint32_t>(g_overriddenDescriptors.size()),
                              std::memory_order_release);
      const uintptr_t low = g_overriddenLow.load(std::memory_order_relaxed);
      if (low == 0 || descriptor < low) g_overriddenLow.store(descriptor, std::memory_order_relaxed);
      if (descriptor > g_overriddenHigh.load(std::memory_order_relaxed)) {
        g_overriddenHigh.store(descriptor, std::memory_order_relaxed);
      }
    }
  }
  g_diagTextureRewrites.fetch_add(1, std::memory_order_relaxed);
  g_diagTextureViews.fetch_add(1, std::memory_order_relaxed);
  return true;
}

bool SubstituteModTexture(uintptr_t resource, D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                          uintptr_t& replacement) {
  if (resource == 0) return false;
  TextureOverrideArm arm;
  {
    std::lock_guard lock(g_textureMutex);
    const auto found = g_textureTargets.find(resource);
    if (found == g_textureTargets.end()) return false;
    arm = found->second;
  }
  if (arm.resource == 0) return false;
  std::string error;
  D3D12_SHADER_RESOURCE_VIEW_DESC view{};
  if (!BuildReplacementViewDesc(arm, view, error)) return false;
  desc = view;
  replacement = arm.resource;
  return true;
}

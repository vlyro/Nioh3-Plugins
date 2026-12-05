#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct PixelSrvBinding {
  uint32_t rootParameter = 0;
  uint32_t descriptorOffset = 0;
  uint32_t shaderRegister = 0;
  uint32_t registerSpace = 0;
  std::string resourceName;
};

struct PixelShaderLayout {
  std::vector<PixelSrvBinding> bindings;
  void* rootSignature = nullptr;
  // FNV-1a 64 of the pixel shader bytecode: stable across sessions and distinguishes
  // the depth / shadow / main passes that share one geometry row.
  uint64_t pixelShaderHash = 0;
  bool known = false;
  bool complete = false;
  uint32_t reflectedSrvCount = 0;
};

void InstallRootSignatureCaptureHooks(void* device);
std::shared_ptr<const PixelShaderLayout> FindPixelShaderLayout(void* pipeline);
void LogRootSignatureCapture();

// Vertex input layout of a PSO, as 3DMigoto .fmt element[N] blocks (empty when the PSO was not
// created while the hook was installed, or when its format is not in the table). Blender's
// importer needs these to build the vertex layout; the plugin's own replacement path does not.
std::string InputLayoutFmtForPipeline(uintptr_t pipeline);

// How many pipeline input layouts were captured at all, and how many elements the layout of one
// PSO has (0 when that PSO was never seen). Used to tell "the hook missed this PSO" apart from
// "the PSO was captured but carries no input layout".
uint32_t InputLayoutRecordCount();
uint32_t InputLayoutElementCountForPipeline(uintptr_t pipeline);

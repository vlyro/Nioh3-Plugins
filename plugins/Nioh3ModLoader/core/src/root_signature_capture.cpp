#include "root_signature_capture.h"

#include <d3d12.h>
#include <d3d12shader.h>
#include <d3d11shader.h>
#include <dxcapi.h>
#include <safetyhook.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <mutex>
#include <unordered_map>

#include "plugin.h"

namespace {

constexpr uintptr_t kVtableCreateGraphicsPipelineState = 0x50;
constexpr uintptr_t kVtableCreateRootSignature = 0x80;
constexpr uint32_t kMaxShaderRegisterArray = 64;

struct RootSrvRange {
  uint32_t rootParameter = 0;
  uint32_t baseRegister = 0;
  uint32_t registerSpace = 0;
  uint32_t descriptorOffset = 0;
  uint32_t descriptorCount = 0;
};

struct RootSignatureInfo {
  std::vector<RootSrvRange> pixelSrvRanges;
};

using FnCreateRootSignature = long (*)(void* self, uint32_t nodeMask, const void* blob,
                                       uintptr_t blobLength, const GUID& iid, void** output);
using FnCreateGraphicsPipelineState =
    long (*)(void* self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, const GUID& iid,
             void** output);
using FnCreateVersionedRootSignatureDeserializer =
    long (*)(const void* data, uintptr_t size, const GUID& iid, void** output);
using FnReflect = long (*)(const void* data, uintptr_t size, const GUID& iid, void** output);
using FnDxcCreateInstance = long (*)(const GUID& clsid, const GUID& iid, void** output);

SafetyHookInline g_rootSignatureHook;
SafetyHookInline g_pipelineHook;
FnCreateRootSignature g_origCreateRootSignature = nullptr;
FnCreateGraphicsPipelineState g_origCreateGraphicsPipelineState = nullptr;
std::mutex g_mutex;
std::unordered_map<void*, std::shared_ptr<const RootSignatureInfo>> g_rootSignatures;
std::unordered_map<void*, std::shared_ptr<const PixelShaderLayout>> g_pipelines;
uint32_t g_rootSignatureCount = 0;
uint32_t g_pipelineCount = 0;
std::atomic<uint32_t> g_reflectionFailures{0};

bool PixelVisible(D3D12_SHADER_VISIBILITY visibility) {
  return visibility == D3D12_SHADER_VISIBILITY_ALL || visibility == D3D12_SHADER_VISIBILITY_PIXEL;
}

template <class Range>
void AppendRange(uint32_t rootParameter, const Range& range, uint32_t& nextOffset,
                 std::vector<RootSrvRange>& output) {
  if (range.RangeType != D3D12_DESCRIPTOR_RANGE_TYPE_SRV || range.NumDescriptors == 0) return;
  uint32_t offset = range.OffsetInDescriptorsFromTableStart;
  if (offset == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND) offset = nextOffset;
  RootSrvRange parsed;
  parsed.rootParameter = rootParameter;
  parsed.baseRegister = range.BaseShaderRegister;
  parsed.registerSpace = range.RegisterSpace;
  parsed.descriptorOffset = offset;
  parsed.descriptorCount = range.NumDescriptors;
  output.push_back(parsed);
  if (range.NumDescriptors != UINT_MAX &&
      offset <= (std::numeric_limits<uint32_t>::max)() - range.NumDescriptors) {
    nextOffset = offset + range.NumDescriptors;
  }
}

void ParseRootSignature(const D3D12_ROOT_SIGNATURE_DESC& desc, RootSignatureInfo& info) {
  for (uint32_t root = 0; root < desc.NumParameters; ++root) {
    const D3D12_ROOT_PARAMETER& parameter = desc.pParameters[root];
    if (parameter.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
        !PixelVisible(parameter.ShaderVisibility)) {
      continue;
    }
    uint32_t nextOffset = 0;
    const auto& table = parameter.DescriptorTable;
    for (uint32_t index = 0; index < table.NumDescriptorRanges; ++index) {
      AppendRange(root, table.pDescriptorRanges[index], nextOffset, info.pixelSrvRanges);
    }
  }
}

void ParseRootSignature(const D3D12_ROOT_SIGNATURE_DESC1& desc, RootSignatureInfo& info) {
  for (uint32_t root = 0; root < desc.NumParameters; ++root) {
    const D3D12_ROOT_PARAMETER1& parameter = desc.pParameters[root];
    if (parameter.ParameterType != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
        !PixelVisible(parameter.ShaderVisibility)) {
      continue;
    }
    uint32_t nextOffset = 0;
    const auto& table = parameter.DescriptorTable;
    for (uint32_t index = 0; index < table.NumDescriptorRanges; ++index) {
      AppendRange(root, table.pDescriptorRanges[index], nextOffset, info.pixelSrvRanges);
    }
  }
}

std::shared_ptr<const RootSignatureInfo> ReadRootSignature(const void* blob, uintptr_t size) {
  if (blob == nullptr || size == 0) return nullptr;
  HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
  if (d3d12 == nullptr) return nullptr;
  auto create = reinterpret_cast<FnCreateVersionedRootSignatureDeserializer>(
      GetProcAddress(d3d12, "D3D12CreateVersionedRootSignatureDeserializer"));
  if (create == nullptr) return nullptr;
  ID3D12VersionedRootSignatureDeserializer* deserializer = nullptr;
  if (create(blob, size, __uuidof(ID3D12VersionedRootSignatureDeserializer),
             reinterpret_cast<void**>(&deserializer)) < 0 ||
      deserializer == nullptr) {
    return nullptr;
  }
  auto info = std::make_shared<RootSignatureInfo>();
  const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* versioned =
      deserializer->GetUnconvertedRootSignatureDesc();
  if (versioned != nullptr) {
    if (versioned->Version == D3D_ROOT_SIGNATURE_VERSION_1_0) {
      ParseRootSignature(versioned->Desc_1_0, *info);
    } else if (versioned->Version == D3D_ROOT_SIGNATURE_VERSION_1_1 ||
               versioned->Version == D3D_ROOT_SIGNATURE_VERSION_1_2) {
      ParseRootSignature(versioned->Desc_1_1, *info);
    }
  }
  deserializer->Release();
  return info;
}

bool ShaderResourceType(D3D_SHADER_INPUT_TYPE type) {
  return type == D3D_SIT_TEXTURE || type == D3D_SIT_BYTEADDRESS || type == D3D_SIT_STRUCTURED;
}

uint32_t SpaceOf(const D3D12_SHADER_INPUT_BIND_DESC& binding) {
  return binding.Space;
}

uint32_t SpaceOf(const D3D11_SHADER_INPUT_BIND_DESC&) {
  return 0;
}

template <class ShaderDesc, class BindingDesc, class Reflection>
void AppendShaderBindings(Reflection* shader, const RootSignatureInfo& root,
                          PixelShaderLayout& layout) {
  ShaderDesc shaderDesc{};
  if (shader->GetDesc(&shaderDesc) < 0) {
    shader->Release();
    layout.complete = false;
    ++g_reflectionFailures;
    return;
  }
  for (uint32_t index = 0; index < shaderDesc.BoundResources; ++index) {
    BindingDesc binding{};
    if (shader->GetResourceBindingDesc(index, &binding) < 0 || !ShaderResourceType(binding.Type)) {
      continue;
    }
    ++layout.reflectedSrvCount;
    if (binding.BindCount == 0 || binding.BindCount > kMaxShaderRegisterArray) {
      layout.complete = false;
      continue;
    }
    for (uint32_t element = 0; element < binding.BindCount; ++element) {
      const uint32_t shaderRegister = binding.BindPoint + element;
      const uint32_t space = SpaceOf(binding);
      bool mapped = false;
      for (const RootSrvRange& range : root.pixelSrvRanges) {
        if (range.registerSpace != space || shaderRegister < range.baseRegister) continue;
        const uint32_t relativeRegister = shaderRegister - range.baseRegister;
        if (range.descriptorCount != UINT_MAX && relativeRegister >= range.descriptorCount) continue;
        if (range.descriptorOffset <= UINT32_MAX - relativeRegister) {
          layout.bindings.push_back({range.rootParameter, range.descriptorOffset + relativeRegister,
                                     shaderRegister, range.registerSpace,
                                     binding.Name != nullptr ? binding.Name : ""});
          mapped = true;
        }
        break;
      }
      if (!mapped) layout.complete = false;
    }
  }
  shader->Release();
}

uint32_t ContainerWord(const void* data, size_t offset) {
  uint32_t value = 0;
  std::memcpy(&value, static_cast<const uint8_t*>(data) + offset, sizeof(value));
  return value;
}

size_t ContainerSize(const void* data, size_t size) {
  if (data == nullptr || size < 32 || ContainerWord(data, 0) != 0x43425844) return size;
  const uint32_t declared = ContainerWord(data, 24);
  return declared >= 32 && declared % 4 == 0 && declared <= size ? declared : size;
}

bool HasDxilPart(const void* data, size_t size) {
  if (data == nullptr || size < 32) return false;
  const uint32_t chunks = ContainerWord(data, 28);
  if (chunks == 0 || chunks > 64 || size < 32 + static_cast<size_t>(chunks) * 4) return false;
  for (uint32_t index = 0; index < chunks; ++index) {
    const uint32_t offset = ContainerWord(data, 32 + static_cast<size_t>(index) * 4);
    if (offset <= size && size - offset >= 8 && ContainerWord(data, offset) == DXC_PART_DXIL) {
      return true;
    }
  }
  return false;
}

class ReadOnlyBlob final : public IDxcBlob {
 public:
  ReadOnlyBlob(const void* data, size_t size) : data_(data), size_(size) {}
  LPVOID GetBufferPointer() override { return const_cast<void*>(data_); }
  size_t GetBufferSize() override { return size_; }
  HRESULT QueryInterface(REFIID iid, void** output) override {
    if (output == nullptr) return E_POINTER;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IDxcBlob)) {
      *output = this;
      return S_OK;
    }
    *output = nullptr;
    return E_NOINTERFACE;
  }
  ULONG AddRef() override { return 1; }
  ULONG Release() override { return 1; }

 private:
  const void* data_;
  size_t size_;
};

bool ReflectWithDxc(const void* data, size_t size, const RootSignatureInfo& root,
                    PixelShaderLayout& layout) {
  static HMODULE dxcompiler = LoadLibraryW(L"dxcompiler.dll");
  if (dxcompiler == nullptr) return false;
  auto create = reinterpret_cast<FnDxcCreateInstance>(GetProcAddress(dxcompiler, "DxcCreateInstance"));
  if (create == nullptr) return false;
  IDxcContainerReflection* container = nullptr;
  long result = create(CLSID_DxcContainerReflection, __uuidof(IDxcContainerReflection),
                       reinterpret_cast<void**>(&container));
  if (result >= 0 && container != nullptr) {
    ReadOnlyBlob blob(data, size);
    uint32_t part = 0;
    result = container->Load(&blob);
    if (result >= 0) {
      result = container->FindFirstPartKind(DXC_PART_DXIL, &part);
    }
    if (result >= 0) {
      ID3D12ShaderReflection* shader = nullptr;
      result = container->GetPartReflection(part, __uuidof(ID3D12ShaderReflection),
                                            reinterpret_cast<void**>(&shader));
      if (result >= 0 && shader != nullptr) {
        static uint32_t logged = 0;
        if (logged++ < 4) _MESSAGE("%s: pixel SRV reflection uses DXC/DXIL", kPluginName);
        AppendShaderBindings<D3D12_SHADER_DESC, D3D12_SHADER_INPUT_BIND_DESC>(shader, root, layout);
        container->Release();
        return true;
      }
      if (shader != nullptr) shader->Release();
    }
    container->Release();
  }
  static uint32_t loggedFailures = 0;
  if (loggedFailures++ < 8) {
    _MESSAGE("%s: DXC/DXIL reflection failed: hr=0x%08lX bytes=%zu", kPluginName,
             static_cast<unsigned long>(result), size);
  }
  return false;
}

std::shared_ptr<const PixelShaderLayout> BuildPipelineLayout(
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) {
  auto layout = std::make_shared<PixelShaderLayout>();
  layout->rootSignature = desc.pRootSignature;
  std::shared_ptr<const RootSignatureInfo> root;
  {
    std::lock_guard lock(g_mutex);
    const auto found = g_rootSignatures.find(desc.pRootSignature);
    if (found != g_rootSignatures.end()) root = found->second;
  }
  if (root == nullptr) return layout;
  layout->known = true;
  layout->complete = true;
  if (desc.PS.pShaderBytecode == nullptr || desc.PS.BytecodeLength == 0) return layout;
  {
    uint64_t hash = 0xCBF29CE484222325ull;
    const auto* bytes = static_cast<const uint8_t*>(desc.PS.pShaderBytecode);
    for (size_t i = 0; i < desc.PS.BytecodeLength; ++i) {
      hash ^= bytes[i];
      hash *= 0x100000001B3ull;
    }
    layout->pixelShaderHash = hash;
  }
  const size_t reflectionSize = ContainerSize(desc.PS.pShaderBytecode, desc.PS.BytecodeLength);
  if (HasDxilPart(desc.PS.pShaderBytecode, reflectionSize) &&
      ReflectWithDxc(desc.PS.pShaderBytecode, reflectionSize, *root, *layout)) {
    return layout;
  }

  static HMODULE compiler = LoadLibraryW(L"D3DCompiler_47.dll");
  if (compiler == nullptr) {
    layout->complete = false;
    return layout;
  }
  auto reflect = reinterpret_cast<FnReflect>(GetProcAddress(compiler, "D3DReflect"));
  if (reflect == nullptr) {
    layout->complete = false;
    return layout;
  }
  ID3D12ShaderReflection* shader = nullptr;
  const long reflectionError =
      reflect(desc.PS.pShaderBytecode, reflectionSize, __uuidof(ID3D12ShaderReflection),
              reinterpret_cast<void**>(&shader));
  if (reflectionError >= 0 && shader != nullptr) {
    AppendShaderBindings<D3D12_SHADER_DESC, D3D12_SHADER_INPUT_BIND_DESC>(shader, *root, *layout);
    return layout;
  }

  ID3D11ShaderReflection* legacyShader = nullptr;
  const long legacyError =
      reflect(desc.PS.pShaderBytecode, reflectionSize, __uuidof(ID3D11ShaderReflection),
              reinterpret_cast<void**>(&legacyShader));
  if (legacyError >= 0 && legacyShader != nullptr) {
    static uint32_t logged = 0;
    if (logged++ < 4) {
      _MESSAGE("%s: pixel SRV reflection uses the D3D11 compatibility interface", kPluginName);
    }
    layout->complete = true;
    AppendShaderBindings<D3D11_SHADER_DESC, D3D11_SHADER_INPUT_BIND_DESC>(legacyShader, *root,
                                                                          *layout);
    return layout;
  }

  static uint32_t loggedFailures = 0;
  if (loggedFailures++ < 8) {
    uint32_t magic = 0;
    if (desc.PS.BytecodeLength >= sizeof(magic)) {
      std::memcpy(&magic, desc.PS.pShaderBytecode, sizeof(magic));
    }
    _MESSAGE("%s: pixel shader reflection failed: magic=0x%08X bytes=%llu d3d12_hr=0x%08lX "
             "d3d11_hr=0x%08lX", kPluginName, magic,
             static_cast<unsigned long long>(desc.PS.BytecodeLength),
             static_cast<unsigned long>(reflectionError), static_cast<unsigned long>(legacyError));
  }
  layout->complete = false;
  ++g_reflectionFailures;
  return layout;
}

long HookCreateRootSignature(void* self, uint32_t nodeMask, const void* blob, uintptr_t blobLength,
                             const GUID& iid, void** output) {
  const auto original = g_origCreateRootSignature;
  if (original == nullptr) return E_FAIL;
  const long result = original(self, nodeMask, blob, blobLength, iid, output);
  if (result >= 0 && output != nullptr && *output != nullptr) {
    auto info = ReadRootSignature(blob, blobLength);
    if (info != nullptr) {
      std::lock_guard lock(g_mutex);
      g_rootSignatures[*output] = std::move(info);
      ++g_rootSignatureCount;
    }
  }
  return result;
}

void StoreInputLayout(uintptr_t pipeline, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc);

long HookCreateGraphicsPipelineState(void* self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
                                     const GUID& iid, void** output) {
  const auto original = g_origCreateGraphicsPipelineState;
  if (original == nullptr) return E_FAIL;
  const long result = original(self, desc, iid, output);
  if (result >= 0 && desc != nullptr && output != nullptr && *output != nullptr) {
    StoreInputLayout(reinterpret_cast<uintptr_t>(*output), *desc);
    auto layout = BuildPipelineLayout(*desc);
    std::lock_guard lock(g_mutex);
    g_pipelines[*output] = std::move(layout);
    ++g_pipelineCount;
  }
  return result;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// Vertex input layout. A .fmt written for mesh replacement only needs stride + index format, but
// Blender's 3DMigoto importer builds the vertex layout exclusively from element[N] blocks, so a
// .fmt without them imports as geometry with no attributes and nothing appears. The layout is in
// the pipeline desc we already hook, so record it per PSO and let the exporter write it out.
// ---------------------------------------------------------------------------------------------
namespace {

constexpr uint32_t kMaxInputLayouts = 4096;
constexpr uint32_t kMaxInputElements = 8;

struct StoredInputElement {
  char semantic[24] = {};
  uint32_t semanticIndex = 0;
  uint32_t format = 0;
  uint32_t slot = 0;
  uint32_t offset = 0;
  uint32_t slotClass = 0;
  uint32_t stepRate = 0;
};

struct StoredInputLayout {
  uintptr_t pipeline = 0;
  uint32_t count = 0;
  StoredInputElement elements[kMaxInputElements];
};

// A flat table filled up within one level load (the session creates tens of thousands of PSOs), so
// every layout after the first 4096 was dropped - including the one belonging to the selected draw.
// Layouts are few and repeated, so distinct element sets are stored once and PSOs map into them.
std::mutex g_inputLayoutMutex;
std::vector<StoredInputLayout> g_distinctInputLayouts;
std::unordered_map<uintptr_t, uint32_t> g_inputLayoutByPipeline;

void StoreInputLayout(uintptr_t pipeline, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) {
  if (pipeline == 0 || desc.InputLayout.NumElements == 0 ||
      desc.InputLayout.pInputElementDescs == nullptr) {
    return;
  }
  StoredInputLayout candidate;
  candidate.pipeline = pipeline;
  candidate.count = desc.InputLayout.NumElements < kMaxInputElements
                        ? desc.InputLayout.NumElements
                        : kMaxInputElements;
  for (uint32_t i = 0; i < candidate.count; ++i) {
    const D3D12_INPUT_ELEMENT_DESC& source = desc.InputLayout.pInputElementDescs[i];
    StoredInputElement& element = candidate.elements[i];
    if (source.SemanticName != nullptr) {
      std::strncpy(element.semantic, source.SemanticName, sizeof(element.semantic) - 1);
    }
    element.semanticIndex = source.SemanticIndex;
    element.format = static_cast<uint32_t>(source.Format);
    element.slot = source.InputSlot;
    element.offset = source.AlignedByteOffset;
    element.slotClass = static_cast<uint32_t>(source.InputSlotClass);
    element.stepRate = source.InstanceDataStepRate;
  }
  std::lock_guard lock(g_inputLayoutMutex);
  if (g_inputLayoutByPipeline.find(pipeline) != g_inputLayoutByPipeline.end()) return;
  for (size_t index = 0; index < g_distinctInputLayouts.size(); ++index) {
    const StoredInputLayout& existing = g_distinctInputLayouts[index];
    if (existing.count == candidate.count &&
        std::memcmp(existing.elements, candidate.elements,
                    sizeof(StoredInputElement) * candidate.count) == 0) {
      g_inputLayoutByPipeline.emplace(pipeline, static_cast<uint32_t>(index));
      return;
    }
  }
  if (g_distinctInputLayouts.size() >= 4096) return;
  g_distinctInputLayouts.push_back(candidate);
  g_inputLayoutByPipeline.emplace(pipeline, static_cast<uint32_t>(g_distinctInputLayouts.size() - 1));
}

const char* FormatName(uint32_t format) {
  switch (format) {
    case 2: return "DXGI_FORMAT_R32G32B32A32_FLOAT";
    case 3: return "DXGI_FORMAT_R32G32B32A32_UINT";
    case 4: return "DXGI_FORMAT_R32G32B32A32_SINT";
    case 6: return "DXGI_FORMAT_R32G32B32_FLOAT";
    case 7: return "DXGI_FORMAT_R32G32B32_UINT";
    case 8: return "DXGI_FORMAT_R32G32B32_SINT";
    case 10: return "DXGI_FORMAT_R16G16B16A16_FLOAT";
    case 11: return "DXGI_FORMAT_R16G16B16A16_UNORM";
    case 12: return "DXGI_FORMAT_R16G16B16A16_UINT";
    case 13: return "DXGI_FORMAT_R16G16B16A16_SNORM";
    case 14: return "DXGI_FORMAT_R16G16B16A16_SINT";
    case 16: return "DXGI_FORMAT_R32G32_FLOAT";
    case 17: return "DXGI_FORMAT_R32G32_UINT";
    case 18: return "DXGI_FORMAT_R32G32_SINT";
    case 24: return "DXGI_FORMAT_R10G10B10A2_UNORM";
    case 26: return "DXGI_FORMAT_R11G11B10_FLOAT";
    case 28: return "DXGI_FORMAT_R8G8B8A8_UNORM";
    case 29: return "DXGI_FORMAT_R8G8B8A8_UNORM_SRGB";
    case 30: return "DXGI_FORMAT_R8G8B8A8_UINT";
    case 31: return "DXGI_FORMAT_R8G8B8A8_SNORM";
    case 32: return "DXGI_FORMAT_R8G8B8A8_SINT";
    case 34: return "DXGI_FORMAT_R16G16_FLOAT";
    case 35: return "DXGI_FORMAT_R16G16_UNORM";
    case 36: return "DXGI_FORMAT_R16G16_UINT";
    case 37: return "DXGI_FORMAT_R16G16_SNORM";
    case 38: return "DXGI_FORMAT_R16G16_SINT";
    case 41: return "DXGI_FORMAT_R32_FLOAT";
    case 42: return "DXGI_FORMAT_R32_UINT";
    case 43: return "DXGI_FORMAT_R32_SINT";
    case 49: return "DXGI_FORMAT_R8G8_UNORM";
    case 50: return "DXGI_FORMAT_R8G8_UINT";
    case 51: return "DXGI_FORMAT_R8G8_SNORM";
    case 52: return "DXGI_FORMAT_R8G8_SINT";
    case 54: return "DXGI_FORMAT_R16_FLOAT";
    case 55: return "DXGI_FORMAT_R16_UNORM";
    case 56: return "DXGI_FORMAT_R16_UINT";
    case 57: return "DXGI_FORMAT_R16_SNORM";
    case 58: return "DXGI_FORMAT_R16_SINT";
    case 61: return "DXGI_FORMAT_R8_UNORM";
    case 62: return "DXGI_FORMAT_R8_UINT";
    case 63: return "DXGI_FORMAT_R8_SNORM";
    case 64: return "DXGI_FORMAT_R8_SINT";
    default: return nullptr;
  }
}

bool CopyInputLayout(uintptr_t pipeline, StoredInputLayout& out) {
  if (pipeline == 0) return false;
  std::lock_guard lock(g_inputLayoutMutex);
  const auto found = g_inputLayoutByPipeline.find(pipeline);
  if (found == g_inputLayoutByPipeline.end()) return false;
  if (found->second >= g_distinctInputLayouts.size()) return false;
  out = g_distinctInputLayouts[found->second];
  return true;
}

}  // namespace

uint32_t InputLayoutRecordCount() {
  std::lock_guard lock(g_inputLayoutMutex);
  return static_cast<uint32_t>(g_distinctInputLayouts.size());
}

uint32_t InputLayoutElementCountForPipeline(uintptr_t pipeline) {
  StoredInputLayout layout;
  return CopyInputLayout(pipeline, layout) ? layout.count : 0;
}

std::string InputLayoutFmtForPipeline(uintptr_t pipeline) {
  StoredInputLayout stored;
  if (!CopyInputLayout(pipeline, stored)) return std::string();
  std::string text;
  for (uint32_t e = 0; e < stored.count; ++e) {
    const StoredInputElement& element = stored.elements[e];
    const char* format = FormatName(element.format);
    if (format == nullptr) continue;
    text += "element[" + std::to_string(e) + "]:\n";
    text += "  SemanticName: ";
    text += element.semantic[0] != '\0' ? element.semantic : "TEXCOORD";
    text += "\n  SemanticIndex: " + std::to_string(element.semanticIndex);
    text += "\n  Format: " + std::string(format);
    text += "\n  InputSlot: " + std::to_string(element.slot);
    text += "\n  AlignedByteOffset: " + std::to_string(element.offset);
    // Blender's importer reads the fields in this exact order and compares the class against the
    // lowercase hyphenated spelling, then requires an explicit step rate (0 for per-vertex data).
    text += "\n  InputSlotClass: ";
    text += element.slotClass == 1 ? "per-instance" : "per-vertex";
    text += "\n  InstanceDataStepRate: " + std::to_string(element.stepRate) + "\n";
  }
  return text;
}

void InstallRootSignatureCaptureHooks(void* device) {
  if (device == nullptr) return;
  static std::mutex installMutex;
  std::lock_guard lock(installMutex);
  try {
    void** vtable = *reinterpret_cast<void***>(device);
    if (vtable == nullptr) return;
    if (!g_rootSignatureHook) {
      void* target = vtable[kVtableCreateRootSignature / sizeof(void*)];
      auto hook = safetyhook::create_inline(target, reinterpret_cast<void*>(&HookCreateRootSignature));
      if (hook) {
        g_origCreateRootSignature =
            reinterpret_cast<FnCreateRootSignature>(hook.trampoline().address());
        g_rootSignatureHook = std::move(hook);
      }
    }
    if (!g_pipelineHook) {
      void* target = vtable[kVtableCreateGraphicsPipelineState / sizeof(void*)];
      auto hook = safetyhook::create_inline(
          target, reinterpret_cast<void*>(&HookCreateGraphicsPipelineState));
      if (hook) {
        g_origCreateGraphicsPipelineState =
            reinterpret_cast<FnCreateGraphicsPipelineState>(hook.trampoline().address());
        g_pipelineHook = std::move(hook);
      }
    }
    static bool logged = false;
    if (!logged && g_rootSignatureHook && g_pipelineHook) {
      logged = true;
      _MESSAGE("%s: pixel SRV reflection hooks installed", kPluginName);
    }
  } catch (...) {
  }
}

std::shared_ptr<const PixelShaderLayout> FindPixelShaderLayout(void* pipeline) {
  std::lock_guard lock(g_mutex);
  const auto found = g_pipelines.find(pipeline);
  return found == g_pipelines.end() ? nullptr : found->second;
}

void LogRootSignatureCapture() {
  std::lock_guard lock(g_mutex);
  _MESSAGE("%s: pixel SRV reflection: %u root signatures, %u pipelines, %u reflection failures",
           kPluginName, g_rootSignatureCount, g_pipelineCount, g_reflectionFailures.load());
}

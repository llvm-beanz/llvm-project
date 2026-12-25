//===- WarpTables.cpp - Fail-closed W0 diagnostic tables
//-------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpTables.h"

#include "BootstrapAudit.h"
#include "WarpBindingStorage.h"
#include "WarpHeap.h"

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
#include "WarpRayTracingABI.h"
#include "WarpShaderCompilerABI.h"
#ifdef FEME_BOOTSTRAP_WARP_COMPILER_SERVICE
#include "WarpCompilerServiceABI.h"
#endif
#include "feme/Image/CopyWalk.h"
#include <d3d12.h>
#endif

#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
struct feme::probe::WarpStaticSamplerBudget {
  struct Entry {
    FeMeWarpSamplerBinding Sampler;
    SIZE_T References = 0;
  };
  feme::probe::WarpMemoryReservation Charge{};
  std::array<Entry, D3D12_MAX_LIVE_STATIC_SAMPLERS> Entries{};
  UINT Live = 0;

  static auto samplerKey(const FeMeWarpSamplerBinding &S) {
    return std::tie(S.Filter, S.AddressU, S.AddressV, S.AddressW, S.MipLODBias,
                    S.MaxAnisotropy, S.ComparisonFunc, S.BorderColor[0],
                    S.BorderColor[1], S.BorderColor[2], S.BorderColor[3],
                    S.MinLOD, S.MaxLOD, S.Flags, S.UintBorderColor[0],
                    S.UintBorderColor[1], S.UintBorderColor[2],
                    S.UintBorderColor[3]);
  }

  HRESULT retain(const FeMeWarpSamplerBinding &Sampler) {
    Entry *Free = nullptr;
    for (auto &Slot : Entries) {
      if (!Slot.References) {
        if (!Free)
          Free = &Slot;
      } else if (samplerKey(Slot.Sampler) == samplerKey(Sampler)) {
        if (Slot.References == std::numeric_limits<SIZE_T>::max())
          return E_OUTOFMEMORY;
        ++Slot.References;
        return S_OK;
      }
    }
    if (!Free)
      return E_OUTOFMEMORY;
    *Free = {Sampler, 1};
    ++Live;
    return S_OK;
  }

  void release(const FeMeWarpSamplerBinding &Sampler) {
    for (auto &Slot : Entries)
      if (Slot.References && samplerKey(Slot.Sampler) == samplerKey(Sampler)) {
        if (!--Slot.References)
          --Live;
        return;
      }
    assert(false && "root static sampler was not retained");
  }
};

void feme::probe::destroyWarpStaticSamplerBudget(
    WarpStaticSamplerBudget *Budget) {
  delete Budget;
}

// Compiled shaders depend only on their bytecode and hull phase. Each device
// keeps its most recent compiles, so recreating an identical shader (HLK GBV
// tests rebuild their instrumented pipelines per case) skips the JIT. Entries
// hold a reference until evicted or the device is destroyed.
// FEME_WARP_SHADER_CACHE=0 disables the cache.
struct feme::probe::WarpShaderCache {
  struct Entry {
    std::unique_ptr<UINT[]> Words;
    UINT Count = 0;
    UINT Phase = 0;
    UINT64 LastUse = 0;
    void *Compiled = nullptr;
    FeMeWarpCompiledShaderInfo Info{};
    WarpMemoryReservation Charge{};

    void clear() {
      if (Compiled)
        FeMeWarpDestroyCompiledShader(Compiled);
      Compiled = nullptr;
      Words.reset();
      Count = 0;
      WarpMemoryReservation().swap(Charge);
    }
  };
  static constexpr UINT Capacity = 32;
  std::array<Entry, Capacity> Entries;
  UINT64 Clock = 0;

  ~WarpShaderCache() { flush(); }

  void flush() {
    for (auto &Slot : Entries)
      Slot.clear();
  }

  // Returns a new reference to a cached compile of Words, or null.
  void *find(const UINT *Words, UINT Phase, FeMeWarpCompiledShaderInfo &Info) {
    UINT Count = Words[1];
    for (auto &Slot : Entries)
      if (Slot.Compiled && Slot.Count == Count && Slot.Phase == Phase &&
          !std::memcmp(Slot.Words.get(), Words, Count * sizeof(UINT))) {
        Slot.LastUse = ++Clock;
        FeMeWarpRetainCompiledShader(Slot.Compiled);
        const FeMeWarpMemoryCallbacks *Memory = Info.Memory;
        Info = Slot.Info;
        Info.Memory = Memory;
        return Slot.Compiled;
      }
    return nullptr;
  }

  // Retains a reference to Compiled, evicting the least recently used entry.
  void insert(const UINT *Words, UINT Phase, void *Compiled,
              const FeMeWarpCompiledShaderInfo &Info) {
    UINT Count = Words[1];
    WarpMemoryReservation Charge;
    if (FAILED(Charge.reserve(UINT64(Count) * sizeof(UINT))))
      return;
    std::unique_ptr<UINT[]> Copy(new (std::nothrow) UINT[Count]);
    if (!Copy)
      return;
    std::memcpy(Copy.get(), Words, Count * sizeof(UINT));
    Entry *Victim = &Entries[0];
    for (auto &Slot : Entries) {
      if (!Slot.Compiled) {
        Victim = &Slot;
        break;
      }
      if (Slot.LastUse < Victim->LastUse)
        Victim = &Slot;
    }
    Victim->clear();
    FeMeWarpRetainCompiledShader(Compiled);
    Victim->Words = std::move(Copy);
    Victim->Count = Count;
    Victim->Phase = Phase;
    Victim->LastUse = ++Clock;
    Victim->Compiled = Compiled;
    Victim->Info = Info;
    Victim->Charge.swap(Charge);
  }
};

void feme::probe::destroyWarpShaderCache(WarpShaderCache *Cache) {
  delete Cache;
}

namespace {
std::atomic<int> ShaderCacheEnabled{-1};
std::atomic<UINT> ShaderCacheHits{0};

bool shaderCacheEnabled() {
  int Enabled = ShaderCacheEnabled.load(std::memory_order_relaxed);
  if (Enabled < 0) {
    wchar_t Value[4]{};
    DWORD Length = GetEnvironmentVariableW(L"FEME_WARP_SHADER_CACHE", Value,
                                           ARRAYSIZE(Value));
    Enabled = !(Length == 1 && Value[0] == L'0');
    int Unset = -1;
    ShaderCacheEnabled.compare_exchange_strong(Unset, Enabled);
    Enabled = ShaderCacheEnabled.load(std::memory_order_relaxed);
  }
  return Enabled;
}

void flushShaderCache(feme::probe::WarpDeviceState &Owner) {
  AcquireSRWLockExclusive(&Owner.ShaderCacheLock);
  if (Owner.ShaderCache)
    Owner.ShaderCache->flush();
  ReleaseSRWLockExclusive(&Owner.ShaderCacheLock);
}

// Compiles Words for Phase through Compile, reusing and filling the device's
// shader cache. An out-of-memory compile flushes the cache and retries once.
template <typename CompileFn>
HRESULT compileCached(feme::probe::WarpDeviceState &Owner, const UINT *Words,
                      UINT Phase, void **Compiled,
                      FeMeWarpCompiledShaderInfo &Info, CompileFn &&Compile) {
  bool Enabled = shaderCacheEnabled();
  if (Enabled) {
    AcquireSRWLockExclusive(&Owner.ShaderCacheLock);
    *Compiled = Owner.ShaderCache ? Owner.ShaderCache->find(Words, Phase, Info)
                                  : nullptr;
    ReleaseSRWLockExclusive(&Owner.ShaderCacheLock);
    if (*Compiled) {
      ++ShaderCacheHits;
      return S_OK;
    }
  }
  FeMeWarpCompiledShaderInfo Input = Info;
  HRESULT Result = Compile(Compiled, &Info);
  if (Result == E_OUTOFMEMORY && Enabled) {
    flushShaderCache(Owner);
    Info = Input;
    Result = Compile(Compiled, &Info);
  }
  if (FAILED(Result) || !Enabled)
    return Result;
  AcquireSRWLockExclusive(&Owner.ShaderCacheLock);
  if (!Owner.ShaderCache)
    Owner.ShaderCache = new (std::nothrow) feme::probe::WarpShaderCache;
  if (Owner.ShaderCache)
    Owner.ShaderCache->insert(Words, Phase, *Compiled, Info);
  ReleaseSRWLockExclusive(&Owner.ShaderCacheLock);
  return Result;
}
} // namespace

namespace feme::probe {
// Owned fixtures that audit compiler storage after destroying shaders disable
// the cache, which would otherwise retain it until device destruction.
void setWarpShaderCacheForTest(bool Enabled) { ShaderCacheEnabled = Enabled; }
UINT getWarpShaderCacheHitsForTest() { return ShaderCacheHits.load(); }
} // namespace feme::probe
#endif

namespace {
std::atomic<const char *> LastUnsupported{nullptr};
std::atomic<UINT> PublishedTables[4]{};
std::atomic<UINT> ExecutableShaderQueries{0};
std::atomic<UINT> UnsupportedCalls{0};
std::atomic<UINT> CompiledShadersCreated{0};
std::atomic<UINT> CompiledShadersDestroyed{0};
std::atomic<UINT> PipelinesCreated{0};
std::atomic<UINT> PipelinesDestroyed{0};
std::atomic<UINT> DispatchesExecuted{0};
std::atomic<UINT> CopiesExecuted{0};

void reportError(D3D12DDI_HDEVICE Device, HRESULT Result) {
  auto *State = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  HRESULT Wake = feme::probe::retainWarpDeviceRemoval(State, Result);
  if (FAILED(Wake))
    reportError(Device, Wake);
  std::fprintf(stderr, "FeMe WARP DDI error: 0x%08lx\n",
               static_cast<unsigned long>(Result));
  if (State && State->UMCallbacks && State->UMCallbacks->pfnSetErrorCb &&
      State->RTDevice) {
    D3D12DDI_HRTDEVICE RTDevice{};
    RTDevice.handle = State->RTDevice;
    State->UMCallbacks->pfnSetErrorCb(RTDevice, Result);
  } else {
    OutputDebugStringA(
        "FeMe WARP DDI error without a runtime error callback.\n");
  }
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
void reportObjectError(D3D12DDI_HCOMMANDQUEUE Queue, HRESULT Result);
void reportObjectError(D3D12DDI_HCOMMANDLIST List, HRESULT Result);
#endif

// Preserve every public callback's calling convention and return type.
// Unsupported operations must fail, including void and private-size DDIs.
template <typename Function, typename Entry> struct UnsupportedDDI;
template <typename Entry, typename Result, typename Handle, typename... Args>
struct UnsupportedDDI<Result(APIENTRY *)(Handle, Args...), Entry> {
  static Result APIENTRY call(Handle Owner, Args...) {
    LastUnsupported.store(Entry::Name);
    ++UnsupportedCalls;
    std::fprintf(stderr, "FeMe WARP unavailable DDI: %s\n", Entry::Name);
    if constexpr (std::is_same_v<Handle, D3D12DDI_HDEVICE>)
      reportError(Owner, E_NOTIMPL);
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    else if constexpr (std::is_same_v<Handle, D3D12DDI_HCOMMANDQUEUE> ||
                       std::is_same_v<Handle, D3D12DDI_HCOMMANDLIST>)
      reportObjectError(Owner, E_NOTIMPL);
#endif
    // Non-device callbacks belong to objects whose creation is rejected.
    // They cannot have a legitimate owner until that feature is implemented.
    if constexpr (std::is_same_v<Result, HRESULT>)
      return E_NOTIMPL;
    else if constexpr (std::is_same_v<
                           Result, D3D12DDI_DRIVER_MATCHING_IDENTIFIER_STATUS>)
      return D3D12DDI_DRIVER_MATCHING_IDENTIFIER_UNSUPPORTED_TYPE;
    else if constexpr (!std::is_void_v<Result>)
      return {};
  }
};

#define WARP_CORE_DDI(Slot)                                                    \
  struct Slot##Entry {                                                         \
    static constexpr const char *Name = #Slot;                                 \
  };
#define WARP_LIST_DDI(Name)
#include "WarpTableEntries.def"
#undef WARP_CORE_DDI
#undef WARP_LIST_DDI

// Use separate tags because core and command-list tables share entry names.
#define WARP_CORE_DDI(Name)
#define WARP_LIST_DDI(Slot)                                                    \
  struct Slot##ListEntry {                                                     \
    static constexpr const char *Name = #Slot;                                 \
  };
#include "WarpTableEntries.def"
#undef WARP_CORE_DDI
#undef WARP_LIST_DDI

#define QUEUE_ENTRY(Slot)                                                      \
  struct Slot##QueueEntry {                                                    \
    static constexpr const char *Name = #Slot;                                 \
  };
QUEUE_ENTRY(pfnExecuteCommandLists)
QUEUE_ENTRY(pfnUpdateTileMappings)
QUEUE_ENTRY(pfnCopyTileMappings)
QUEUE_ENTRY(pfnSignalFence)
QUEUE_ENTRY(pfnWaitForFence)
#undef QUEUE_ENTRY

#define DXGI_ENTRY(Slot)                                                       \
  struct Slot##DxgiEntry {                                                     \
    static constexpr const char *Name = "DXGI " #Slot;                         \
  };
DXGI_ENTRY(pfnSetDisplayMode)
DXGI_ENTRY(pfnRotateResourceIdentities)
DXGI_ENTRY(pfnBlt)
DXGI_ENTRY(pfnResolveSharedResource)
DXGI_ENTRY(pfnBlt1)
DXGI_ENTRY(pfnOfferResources)
DXGI_ENTRY(pfnReclaimResources)
DXGI_ENTRY(pfnPresent1)
#undef DXGI_ENTRY

// Gamma control follows the desktop device's capability, like stock WARP.
HRESULT APIENTRY dxgiGammaCaps(DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS *Args) {
  if (!Args || !Args->pGammaCapabilities)
    return E_INVALIDARG;
  auto &Caps = *Args->pGammaCapabilities;
  Caps.ScaleAndOffsetSupported = FALSE;
  Caps.MaxConvertedValue = 1.0f;
  Caps.MinConvertedValue = 0.0f;
  Caps.NumGammaControlPoints = 0;
  HDC Desktop = GetDC(nullptr);
  if (Desktop && (GetDeviceCaps(Desktop, COLORMGMTCAPS) & CM_GAMMA_RAMP)) {
    Caps.NumGammaControlPoints = 256;
    for (UINT I = 0; I < Caps.NumGammaControlPoints; ++I)
      Caps.ControlPointPositions[I] = float(I) / 255.0f;
  }
  if (Desktop)
    ReleaseDC(nullptr, Desktop);
  return S_OK;
}

// Priorities only steer eviction, and every FeMe allocation is system memory
// that stays resident.
HRESULT APIENTRY dxgiResourcePriority(DXGI_DDI_ARG_SETRESOURCEPRIORITY *Args) {
  return Args ? S_OK : E_INVALIDARG;
}

HRESULT APIENTRY
dxgiResourceResidency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *Args) {
  if (!Args || (Args->Resources && !Args->pStatus))
    return E_INVALIDARG;
  for (SIZE_T I = 0; I < Args->Resources; ++I)
    Args->pStatus[I] = DXGI_DDI_RESIDENCY_RESIDENT_IN_SHARED_MEMORY;
  return S_OK;
}

HRESULT APIENTRY dxgiTrimResidencySet(DXGI_DDI_ARG_TRIMRESIDENCYSET *Args) {
  return Args ? S_OK : E_INVALIDARG;
}

void APIENTRY queryNodeMap(D3D12DDI_HDEVICE Device, UINT Count, UINT *Map) {
  if (!Map || Count != 1) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  Map[0] = 0;
}

UINT APIENTRY implicitAdapterMask(D3D12DDI_HDEVICE) { return 0; }

// Shader comments carry no disassembly; like stock, every pipeline answers
// with the same placeholder naming each stage. The size is in bytes and ends
// with two null characters.
HRESULT APIENTRY retrieveShaderComment(D3D12DDI_HDEVICE,
                                       D3D12DDI_HPIPELINESTATE, WCHAR *Buffer,
                                       SIZE_T *Size) {
  static const char Comment[] =
      "<comments>\n"
      "<shader ilsource=\"DXBC\" stage=\"VS\"><comment><![CDATA[WARP does "
      "not support shader comments (VS)\n]]></comment>\n</shader>\n"
      "<shader ilsource=\"DXBC\" stage=\"HS\"><comment><![CDATA[WARP does "
      "not support shader comments (HS)\n]]></comment>\n</shader>\n"
      "<shader ilsource=\"DXBC\" stage=\"DS\"><comment><![CDATA[WARP does "
      "not support shader comments (DS)\n]]></comment>\n</shader>\n"
      "<shader ilsource=\"DXBC\" stage=\"GS\"><comment><![CDATA[WARP does "
      "not support shader comments (GS)\n]]></comment>\n</shader>\n"
      "<shader ilsource=\"DXBC\" stage=\"PS\"><comment><![CDATA[WARP does "
      "not support shader comments (PS)\n]]></comment>\n</shader>\n"
      "<shader ilsource=\"DXBC\" stage=\"CS\"><comment><![CDATA[WARP does "
      "not support shader comments (CS)\n]]></comment>\n</shader>\n"
      "</comments>\n\0\0\0";
  SIZE_T Bytes = (sizeof(Comment) - 2) & ~SIZE_T(1);
  HRESULT Result = S_OK;
  if (*Size < Bytes)
    Result = DXGI_ERROR_MORE_DATA;
  else if (Buffer)
    std::memcpy(Buffer, Comment, Bytes);
  *Size = Bytes;
  return Result;
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
static_assert(FeMeWarpDefaultComponentMapping ==
              D3D12DDI_DEFAULT_SHADER_4_COMPONENT_MAPPING);
using feme::probe::warpFormatElementSize;
using feme::probe::warpTextureBlockExtent;
using feme::probe::warpTextureElementSize;

bool isOneOf(UINT Value, std::initializer_list<UINT> Values) {
  for (UINT Candidate : Values)
    if (Value == Candidate)
      return true;
  return false;
}

bool typedBufferUAVSupported(DXGI_FORMAT Format) {
  return feme::probe::warpTypedUAVFormat(Format);
}

// Formats the conventional graphics path renders and fetches, matching the
// compiler runtime's admitted sets. Render targets follow stock's format
// table, less its video formats.
bool renderTargetFormat(DXGI_FORMAT Format) {
  return feme::probe::warpRenderTargetFormat(Format);
}

// Integer targets never blend; only unsigned ones take logic ops.
bool blendableFormat(DXGI_FORMAT Format) {
  return renderTargetFormat(Format) &&
         feme::probe::warpFormatComponentType(Format) == 1;
}

bool logicOpFormat(DXGI_FORMAT Format) {
  return renderTargetFormat(Format) &&
         feme::probe::warpFormatComponentType(Format) == 2;
}

// Whether a view's format serves a declaration's component type. Like stock
// WARP, signed and unsigned integer views pass their bits to either integer
// declaration.
bool viewComponentTypeMatches(UINT Declared, DXGI_FORMAT Format) {
  UINT Type = feme::probe::warpFormatComponentType(Format);
  return Declared != 0 && (Declared == Type || (Declared >= 2 && Type >= 2));
}

// Depth-stencil view formats conventional draws test, write and clear.
bool depthStencilFormat(DXGI_FORMAT Format) {
  return Format == DXGI_FORMAT_D16_UNORM ||
         Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
         Format == DXGI_FORMAT_D32_FLOAT ||
         Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}

UINT depthStencilTexelSize(DXGI_FORMAT Format) {
  return Format == DXGI_FORMAT_D16_UNORM              ? 2
         : Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ? 8
                                                      : 4;
}

/// Stock WARP's vertex-buffer formats, which the compiler runtime's
/// isGraphicsVertexFormat also accepts.
bool vertexBufferFormat(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_R32G32B32A32_FLOAT:
  case DXGI_FORMAT_R32G32B32A32_UINT:
  case DXGI_FORMAT_R32G32B32A32_SINT:
  case DXGI_FORMAT_R32G32B32_FLOAT:
  case DXGI_FORMAT_R32G32B32_UINT:
  case DXGI_FORMAT_R32G32B32_SINT:
  case DXGI_FORMAT_R16G16B16A16_FLOAT:
  case DXGI_FORMAT_R16G16B16A16_UNORM:
  case DXGI_FORMAT_R16G16B16A16_UINT:
  case DXGI_FORMAT_R16G16B16A16_SNORM:
  case DXGI_FORMAT_R16G16B16A16_SINT:
  case DXGI_FORMAT_R32G32_FLOAT:
  case DXGI_FORMAT_R32G32_UINT:
  case DXGI_FORMAT_R32G32_SINT:
  case DXGI_FORMAT_R10G10B10A2_UNORM:
  case DXGI_FORMAT_R10G10B10A2_UINT:
  case DXGI_FORMAT_R11G11B10_FLOAT:
  case DXGI_FORMAT_R8G8B8A8_UNORM:
  case DXGI_FORMAT_R8G8B8A8_UINT:
  case DXGI_FORMAT_R8G8B8A8_SNORM:
  case DXGI_FORMAT_R8G8B8A8_SINT:
  case DXGI_FORMAT_R16G16_FLOAT:
  case DXGI_FORMAT_R16G16_UNORM:
  case DXGI_FORMAT_R16G16_UINT:
  case DXGI_FORMAT_R16G16_SNORM:
  case DXGI_FORMAT_R16G16_SINT:
  case DXGI_FORMAT_R32_FLOAT:
  case DXGI_FORMAT_R32_UINT:
  case DXGI_FORMAT_R32_SINT:
  case DXGI_FORMAT_R8G8_UNORM:
  case DXGI_FORMAT_R8G8_UINT:
  case DXGI_FORMAT_R8G8_SNORM:
  case DXGI_FORMAT_R8G8_SINT:
  case DXGI_FORMAT_R16_FLOAT:
  case DXGI_FORMAT_R16_UNORM:
  case DXGI_FORMAT_R16_UINT:
  case DXGI_FORMAT_R16_SNORM:
  case DXGI_FORMAT_R16_SINT:
  case DXGI_FORMAT_R8_UNORM:
  case DXGI_FORMAT_R8_UINT:
  case DXGI_FORMAT_R8_SNORM:
  case DXGI_FORMAT_R8_SINT:
  case DXGI_FORMAT_B5G6R5_UNORM:
  case DXGI_FORMAT_B5G5R5A1_UNORM:
  case DXGI_FORMAT_B8G8R8A8_UNORM:
  case DXGI_FORMAT_B8G8R8X8_UNORM:
  case DXGI_FORMAT_B4G4R4A4_UNORM:
  case DXGI_FORMAT_A4B4G4R4_UNORM:
    return true;
  default:
    return false;
  }
}

constexpr UINT MaxViewports = 16;
#endif

void APIENTRY checkFormat(D3D12DDI_HDEVICE Device, DXGI_FORMAT Format,
                          UINT *Support) {
  if (!Support) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  *Support = 0;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  // Like stock, planar and palettized-alpha formats WARP cannot create report
  // no support at all so the runtime does not derive texture or view bits.
  if (Format == DXGI_FORMAT_NV11 || Format == DXGI_FORMAT_P208 ||
      Format == DXGI_FORMAT_V208 || Format == DXGI_FORMAT_V408 ||
      Format == DXGI_FORMAT_AI44 || Format == DXGI_FORMAT_IA44) {
    *Support = D3D12DDI_FORMAT_SUPPORT_NOT_SUPPORTED;
    return;
  }
  // Report only capabilities this driver executes; display bits stay clear,
  // multisample bits follow stock's columns, and render-target, blend,
  // logic-op bits cover only the formats conventional draws write, and
  // vertex-buffer bits match stock's. Like
  // stock, gather follows filtered sampling: integer formats keep it clear.
  if (Format == DXGI_FORMAT_UNKNOWN || warpFormatElementSize(Format))
    *Support = D3D12DDI_FORMAT_SUPPORT_BUFFER;
  if (typedBufferUAVSupported(Format))
    *Support |=
        D3D12DDI_FORMAT_SUPPORT_UAV_READS | D3D12DDI_FORMAT_SUPPORT_UAV_WRITES;
  if (feme::probe::warpTextureViewFormatCompatible(Format, Format) &&
      feme::probe::warpFormatComponentType(Format) == 1)
    *Support |= D3D12DDI_FORMAT_SUPPORT_SHADER_SAMPLE |
                D3D12DDI_FORMAT_SUPPORT_SHADER_GATHER;
  if (renderTargetFormat(Format))
    *Support |= D3D12DDI_FORMAT_SUPPORT_RENDERTARGET;
  if (blendableFormat(Format))
    *Support |= D3D12DDI_FORMAT_SUPPORT_BLENDABLE;
  if (logicOpFormat(Format))
    *Support |= D3D12DDI_FORMAT_SUPPORT_OUTPUT_MERGER_LOGIC_OP;
  if (vertexBufferFormat(Format))
    *Support |= D3D12DDI_FORMAT_SUPPORT_VERTEX_BUFFER;
  if (feme::probe::warpMultisampleRenderTargetFormat(Format))
    *Support |= D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;
  if (feme::probe::warpMultisampleLoadFormat(Format))
    *Support |= D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD;
#else
  (void)Format;
#endif
}

void APIENTRY checkMultisample(D3D12DDI_HDEVICE Device, DXGI_FORMAT Format,
                               UINT SampleCount,
                               D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAGS,
                               UINT *QualityLevels) {
  if (!QualityLevels) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  *QualityLevels = 0;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  *QualityLevels =
      feme::probe::warpMultisampleQualityLevels(Format, SampleCount);
#else
  (void)Format;
  (void)SampleCount;
#endif
}

// The runtime enforces the API's 64-DWORD cost, but layers such as GPU-based
// validation append parameters, so the DDI admits D3D12DDI_MAX_ROOT_COST like
// stock WARP (HW\misc.cpp's 128-DWORD compressed root arguments). Every
// parameter costs at least one DWORD.
constexpr UINT MaxRootDwords = D3D12DDI_MAX_ROOT_COST;
constexpr UINT MaxRootParameters = MaxRootDwords;
struct BufferRootParameter {
  UINT Namespace = 0;
  UINT Space = 0;
  UINT Register = 0;
  UINT ConstantOffset = 0;
  UINT ConstantCount = 0;
  UINT RangeBase = 0;
  UINT RangeCount = 0;
  D3D12DDI_SHADER_VISIBILITY Visibility = D3D12DDI_SHADER_VISIBILITY_ALL;
};

struct BufferTableRange {
  UINT Namespace = 0;
  UINT Space = 0;
  UINT Register = 0;
  UINT Offset = 0;
  UINT Count = 0;
};

UINT rangeNamespace(D3D12DDI_DESCRIPTOR_RANGE_TYPE Type) {
  switch (Type) {
  case D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV:
    return 1;
  case D3D12DDI_DESCRIPTOR_RANGE_TYPE_UAV:
    return 2;
  case D3D12DDI_DESCRIPTOR_RANGE_TYPE_CBV:
    return 3;
  case D3D12DDI_DESCRIPTOR_RANGE_TYPE_SAMPLER:
    return 4;
  }
  return 0;
}

BufferRootParameter
getRootParameter(const D3D12DDI_ROOT_PARAMETER_0013 &Parameter) {
  if (Parameter.ParameterType ==
      D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
    BufferRootParameter Result;
    Result.RangeCount = Parameter.DescriptorTable.NumDescriptorRanges;
    Result.Visibility = Parameter.ShaderVisibility;
    if (Result.RangeCount && Parameter.DescriptorTable.pDescriptorRanges)
      Result.Namespace = rangeNamespace(
          Parameter.DescriptorTable.pDescriptorRanges[0].RangeType);
    return Result;
  }
  bool Constants =
      Parameter.ParameterType == D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  return {Parameter.ParameterType == D3D12DDI_ROOT_PARAMETER_TYPE_SRV   ? 1u
          : Parameter.ParameterType == D3D12DDI_ROOT_PARAMETER_TYPE_UAV ? 2u
                                                                        : 3u,
          Constants ? Parameter.Constants.RegisterSpace
                    : Parameter.Descriptor.RegisterSpace,
          Constants ? Parameter.Constants.ShaderRegister
                    : Parameter.Descriptor.ShaderRegister,
          0,
          Constants ? Parameter.Constants.Num32BitValues : 0,
          0,
          0,
          Parameter.ShaderVisibility};
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
template <typename NativeSampler>
FeMeWarpSamplerBinding nativeSamplerState(const NativeSampler &Desc) {
  FeMeWarpSamplerBinding Sampler;
  Sampler.Filter = Desc.Filter;
  Sampler.AddressU = Desc.AddressU;
  Sampler.AddressV = Desc.AddressV;
  Sampler.AddressW = Desc.AddressW;
  Sampler.MipLODBias = Desc.MipLODBias;
  // The runtime can zero fields that are unused by the selected filter, and
  // an anisotropic filter with no anisotropy takes one sample, as stock does.
  Sampler.MaxAnisotropy =
      (Sampler.Filter & 0x40) ? std::max<UINT>(Desc.MaxAnisotropy, 1) : 1;
  Sampler.ComparisonFunc = (Sampler.Filter & 0x180) == 0x80
                               ? Desc.ComparisonFunc
                               : D3D12DDI_COMPARISON_FUNC_NEVER;
  Sampler.MinLOD = Desc.MinLOD;
  Sampler.MaxLOD = Desc.MaxLOD;
  return Sampler;
}

struct StaticSamplerState {
  FeMeWarpSamplerBinding Sampler;
  D3D12DDI_SHADER_VISIBILITY Visibility = D3D12DDI_SHADER_VISIBILITY_ALL;
};

HRESULT staticSamplerState(const D3D12DDI_STATIC_SAMPLER_0100 &Desc,
                           StaticSamplerState &State) {
  if ((Desc.Flags & ~(D3D12DDI_SAMPLER_FLAG_UINT_BORDER_COLOR |
                      D3D12DDI_SAMPLER_FLAG_NON_NORMALIZED_COORDINATES)) ||
      static_cast<UINT>(Desc.ShaderVisibility) >
          D3D12DDI_SHADER_VISIBILITY_MESH ||
      static_cast<UINT>(Desc.BorderColor) >
          D3D12DDI_STATIC_BORDER_COLOR_OPAQUE_WHITE_UINT)
    return E_NOTIMPL;
  State.Sampler = nativeSamplerState(Desc);
  State.Sampler.Space = Desc.RegisterSpace;
  State.Sampler.Register = Desc.ShaderRegister;
  State.Visibility = Desc.ShaderVisibility;
  State.Sampler.Flags = Desc.Flags;
  // Each static color has a float and a UINT form; the flag picks one.
  bool UintColor =
      Desc.BorderColor == D3D12DDI_STATIC_BORDER_COLOR_OPAQUE_BLACK_UINT ||
      Desc.BorderColor == D3D12DDI_STATIC_BORDER_COLOR_OPAQUE_WHITE_UINT;
  if (UintColor)
    State.Sampler.Flags |= FeMeWarpSamplerUintBorderColor;
  bool White =
      Desc.BorderColor == D3D12DDI_STATIC_BORDER_COLOR_OPAQUE_WHITE ||
      Desc.BorderColor == D3D12DDI_STATIC_BORDER_COLOR_OPAQUE_WHITE_UINT;
  if (Desc.BorderColor != D3D12DDI_STATIC_BORDER_COLOR_TRANSPARENT_BLACK)
    for (UINT C = White ? 0 : 3; C < 4; ++C) {
      State.Sampler.BorderColor[C] = 1;
      State.Sampler.UintBorderColor[C] = 1;
    }
  return FeMeWarpValidSampler(State.Sampler) ? S_OK : E_INVALIDARG;
}

HRESULT retainStaticSamplers(
    feme::probe::WarpDeviceState &Owner,
    const FeMeWarpBindingStorage<StaticSamplerState> &Samplers) {
  if (!Samplers.size())
    return S_OK;
  AcquireSRWLockExclusive(&Owner.StaticSamplerBudgetLock);
  auto &Budget = Owner.StaticSamplerBudget;
  HRESULT Result = S_OK;
  if (!Budget) {
    feme::probe::WarpMemoryReservation Charge;
    Result = Charge.reserve(sizeof(feme::probe::WarpStaticSamplerBudget));
    if (SUCCEEDED(Result)) {
      Budget = new (std::nothrow) feme::probe::WarpStaticSamplerBudget;
      if (Budget)
        Budget->Charge.swap(Charge);
      else
        Result = E_OUTOFMEMORY;
    }
  }
  UINT Count = 0;
  while (SUCCEEDED(Result) && Count < Samplers.size()) {
    Result = Budget->retain(Samplers[Count].Sampler);
    if (SUCCEEDED(Result))
      ++Count;
  }
  if (FAILED(Result))
    while (Count)
      Budget->release(Samplers[--Count].Sampler);
  if (Budget && !Budget->Live) {
    delete Budget;
    Budget = nullptr;
  }
  ReleaseSRWLockExclusive(&Owner.StaticSamplerBudgetLock);
  return Result;
}
#endif

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
std::atomic<UINT64> RootSignatureGeneration{0};
#endif

struct RootSignature {
  D3D12DDI_ROOT_SIGNATURE_FLAGS Flags;
  feme::probe::WarpMemoryReservation Charge{};
  RootSignature *Next = nullptr;
  UINT Count = 0;
  std::array<BufferRootParameter, MaxRootParameters> Parameters{};
  UINT RangeCount = 0;
  FeMeWarpBindingStorage<BufferTableRange> Ranges{};
  // Where each parameter's argument sits in a shader record's local root
  // arguments: constants 4-byte and descriptors and tables 8-byte aligned.
  std::array<UINT, MaxRootParameters> RecordOffsets{};
  UINT RecordSize = 0;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  UINT64 Identity = 0;
  UINT StaticSamplerCount = 0;
  FeMeWarpBindingStorage<StaticSamplerState> StaticSamplers{};
#endif
};

// The caller holds RootSignatureLock through lookup and use.
const RootSignature *findRoot(const feme::probe::WarpDeviceState &Owner,
                              D3D12DDI_HROOTSIGNATURE Root) {
  for (auto *State = static_cast<RootSignature *>(Owner.RootSignatureList);
       State; State = State->Next)
    if (State == Root.pDrvPrivate)
      return State;
  return nullptr;
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
class RegistryReadAccess {
  SRWLOCK &Lock;

public:
  explicit RegistryReadAccess(SRWLOCK &Lock) : Lock(Lock) {
    AcquireSRWLockShared(&Lock);
  }
  ~RegistryReadAccess() { ReleaseSRWLockShared(&Lock); }
  RegistryReadAccess(const RegistryReadAccess &) = delete;
  RegistryReadAccess &operator=(const RegistryReadAccess &) = delete;
};
#endif

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
/// Count table rows separately from the normative root parameter/DWORD budget.
HRESULT rootRangeCount(const D3D12DDI_ROOT_SIGNATURE_0100 &Root, UINT &Count) {
  Count = 0;
  for (UINT I = 0; I < Root.NumParameters; ++I) {
    const auto &Parameter = Root.pRootParameters[I];
    if (Parameter.ParameterType !=
        D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
      continue;
    const auto &Table = Parameter.DescriptorTable;
    if (!Table.NumDescriptorRanges || !Table.pDescriptorRanges ||
        Table.NumDescriptorRanges > std::numeric_limits<UINT>::max() - Count)
      return E_INVALIDARG;
    Count += Table.NumDescriptorRanges;
  }
  return S_OK;
}

FeMeWarpRootSignatureView rootView(const RootSignature &Root) {
  FeMeWarpRootSignatureView View;
  View.Flags = Root.Flags;
  View.Context = &Root;
  View.BindingCount = Root.RangeCount;
  for (UINT I = 0; I < Root.Count; ++I)
    if (!Root.Parameters[I].RangeCount)
      ++View.BindingCount;
  View.StaticSamplerCount = Root.StaticSamplerCount;
  View.GetBinding = [](const void *Context, std::uint32_t Index,
                       FeMeWarpRootBinding *Output) -> std::int32_t {
    const auto &Root = *static_cast<const RootSignature *>(Context);
    for (UINT I = 0; I < Root.Count; ++I) {
      const auto &Parameter = Root.Parameters[I];
      if (Parameter.RangeCount) {
        if (Index < Parameter.RangeCount) {
          const auto &Range = Root.Ranges[Parameter.RangeBase + Index];
          *Output = {sizeof(*Output),
                     Range.Namespace,
                     Range.Space,
                     Range.Register,
                     Range.Count,
                     0,
                     std::uint32_t(Parameter.Visibility)};
          return S_OK;
        }
        Index -= Parameter.RangeCount;
        continue;
      }
      if (Index) {
        --Index;
        continue;
      }
      *Output = {sizeof(*Output),
                 Parameter.Namespace,
                 Parameter.Space,
                 Parameter.Register,
                 1,
                 Parameter.ConstantCount    ? 1u
                 : Parameter.Namespace == 1 ? 3u
                 : Parameter.Namespace == 2 ? 4u
                                            : 2u,
                 std::uint32_t(Parameter.Visibility)};
      return S_OK;
    }
    return E_INVALIDARG;
  };
  View.GetStaticSampler =
      [](const void *Context, std::uint32_t Index,
         FeMeWarpRootStaticSampler *Output) -> std::int32_t {
    const auto &Root = *static_cast<const RootSignature *>(Context);
    if (Index >= Root.StaticSamplerCount)
      return E_INVALIDARG;
    const auto &State = Root.StaticSamplers[Index];
    *Output = {sizeof(*Output), State.Sampler.Space, State.Sampler.Register,
               State.Sampler.Filter, std::uint32_t(State.Visibility)};
    return S_OK;
  };
  return View;
}
#endif

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
/// A pipeline library. Like stock WARP, FeMe keeps no compiled code in it:
/// the runtime serializes the application's descriptors, and every load from
/// a library or cached blob recompiles them, so the driver blob is empty.
struct PipelineLibrary {
  PipelineLibrary *Next;
  feme::probe::WarpDeviceState *Owner;
  feme::probe::WarpMemoryReservation Charge{};
};

SRWLOCK PipelineLibraryLock = SRWLOCK_INIT;
PipelineLibrary *PipelineLibraries = nullptr;

PipelineLibrary **findPipelineLibrary(const void *Handle) {
  auto **Entry = &PipelineLibraries;
  while (*Entry && *Entry != Handle)
    Entry = &(*Entry)->Next;
  return Entry;
}

bool isLivePipelineLibrary(const feme::probe::WarpDeviceState *Owner,
                           D3D12DDI_HPIPELINELIBRARY Library) {
  RegistryReadAccess Access(PipelineLibraryLock);
  const auto *Entry =
      Library.pDrvPrivate ? *findPipelineLibrary(Library.pDrvPrivate) : nullptr;
  return Entry && Entry->Owner == Owner;
}
#endif

// The runtime names the library an object is loaded from; the object is still
// created from its full descriptor.
HRESULT
validateLibraryReference(
    [[maybe_unused]] const feme::probe::WarpDeviceState *Owner,
    const D3D12DDI_LIBRARY_REFERENCE_0010 &Reference) {
  if (!Reference.hLibrary.pDrvPrivate && !Reference.PipelineIndex)
    return S_OK;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  return isLivePipelineLibrary(Owner, Reference.hLibrary) ? S_OK : E_INVALIDARG;
#else
  return E_NOTIMPL;
#endif
}

enum class ImmutableStateKind { Blend, Depth, Raster, ElementLayout };

struct ImmutableStateEntry {
  ImmutableStateEntry *Next;
  const void *Private;
  feme::probe::WarpDeviceState *Owner;
  ImmutableStateKind Type;
};

SRWLOCK ImmutableStateLock = SRWLOCK_INIT;
ImmutableStateEntry *ImmutableStates = nullptr;

ImmutableStateEntry **findImmutableState(const void *Handle) {
  auto **Entry = &ImmutableStates;
  while (*Entry && (*Entry)->Private != Handle)
    Entry = &(*Entry)->Next;
  return Entry;
}

template <typename Descriptor, typename Handle, ImmutableStateKind Kind>
struct ImmutableState : ImmutableStateEntry {
  Descriptor Desc;

  static const ImmutableState *find(const feme::probe::WarpDeviceState *Owner,
                                    Handle Object) {
    auto *Entry = *findImmutableState(Object.pDrvPrivate);
    if (!Entry || Entry->Owner != Owner || Entry->Type != Kind)
      return nullptr;
    return static_cast<const ImmutableState *>(Entry);
  }

  static HRESULT validate(D3D12DDI_HDEVICE Device, const Descriptor *Args) {
    if (!Args)
      return E_INVALIDARG;
    return validateLibraryReference(
        static_cast<const feme::probe::WarpDeviceState *>(Device.pDrvPrivate),
        Args->LibraryReference);
  }

  static SIZE_T APIENTRY size(D3D12DDI_HDEVICE Device, const Descriptor *Args) {
    HRESULT Result = validate(Device, Args);
    if (FAILED(Result)) {
      reportError(Device, Result);
      return 0;
    }
    return sizeof(ImmutableState);
  }

  static void APIENTRY create(D3D12DDI_HDEVICE Device, const Descriptor *Args,
                              Handle Object) {
    HRESULT Result = validate(Device, Args);
    auto *Owner =
        static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
    if (SUCCEEDED(Result) && (!Owner || !Object.pDrvPrivate))
      Result = E_INVALIDARG;
    if (FAILED(Result)) {
      reportError(Device, Result);
      return;
    }
    AcquireSRWLockExclusive(&ImmutableStateLock);
    if (*findImmutableState(Object.pDrvPrivate)) {
      ReleaseSRWLockExclusive(&ImmutableStateLock);
      reportError(Device, E_INVALIDARG);
      return;
    }
    ImmutableStates = new (Object.pDrvPrivate) ImmutableState{
        {ImmutableStates, Object.pDrvPrivate, Owner, Kind}, *Args};
    ++Owner->LiveImmutableStates;
    ReleaseSRWLockExclusive(&ImmutableStateLock);
  }

  static void APIENTRY destroy(D3D12DDI_HDEVICE Device, Handle Object) {
    auto *Owner =
        static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
    AcquireSRWLockExclusive(&ImmutableStateLock);
    auto **Entry = findImmutableState(Object.pDrvPrivate);
    auto *State = *Entry;
    if (!Owner || !State || State->Owner != Owner || State->Type != Kind) {
      ReleaseSRWLockExclusive(&ImmutableStateLock);
      reportError(Device, E_INVALIDARG);
      return;
    }
    *Entry = State->Next;
    static_cast<ImmutableState *>(State)->~ImmutableState();
    --Owner->LiveImmutableStates;
    ReleaseSRWLockExclusive(&ImmutableStateLock);
  }
};

using BlendState =
    ImmutableState<D3D12DDI_BLEND_DESC_0010, D3D12DDI_HBLENDSTATE,
                   ImmutableStateKind::Blend>;
using DepthState =
    ImmutableState<D3D12DDI_DEPTH_STENCIL_DESC_0095,
                   D3D12DDI_HDEPTHSTENCILSTATE, ImmutableStateKind::Depth>;
using RasterState =
    ImmutableState<D3D12DDI_RASTERIZER_DESC_0102, D3D12DDI_HRASTERIZERSTATE,
                   ImmutableStateKind::Raster>;

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
/// An input layout copied out of the runtime's transient element array, with
/// D3D12_APPEND_ALIGNED_ELEMENT offsets resolved per slot in element order.
struct ElementLayoutState : ImmutableStateEntry {
  UINT Count = 0;
  std::array<FeMeWarpInputElement, FeMeWarpMaxInputElements> Elements{};

  static const ElementLayoutState *
  find(const feme::probe::WarpDeviceState *Owner,
       D3D12DDI_HELEMENTLAYOUT Object) {
    auto *Entry = *findImmutableState(Object.pDrvPrivate);
    if (!Entry || Entry->Owner != Owner ||
        Entry->Type != ImmutableStateKind::ElementLayout)
      return nullptr;
    return static_cast<const ElementLayoutState *>(Entry);
  }

  static HRESULT resolve(D3D12DDI_HDEVICE Device,
                         const D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *Args,
                         ElementLayoutState *Output) {
    if (!Args || (Args->NumElements && !Args->pVertexElements))
      return E_INVALIDARG;
    if (HRESULT Result = validateLibraryReference(
            static_cast<const feme::probe::WarpDeviceState *>(
                Device.pDrvPrivate),
            Args->LibraryReference);
        FAILED(Result))
      return Result;
    return translate(Args->NumElements, Args->pVertexElements, Output);
  }

  // Also resolves a state object's INPUT_LAYOUT subobject.
  static HRESULT translate(UINT NumElements,
                           const D3D12DDIARG_INPUT_ELEMENT_DESC *Elements,
                           ElementLayoutState *Output) {
    if (NumElements && !Elements)
      return E_INVALIDARG;
    if (NumElements > FeMeWarpMaxInputElements)
      return E_NOTIMPL;
    std::array<UINT64, FeMeWarpMaxVertexBuffers> Next{};
    for (UINT I = 0; I < NumElements; ++I) {
      const auto &Element = Elements[I];
      UINT Size = warpFormatElementSize(Element.Format);
      if (Element.InputSlot >= FeMeWarpMaxVertexBuffers ||
          (Element.InputSlotClass !=
               D3D12DDI_INPUT_CLASSIFICIATION_PER_VERTEX_DATA &&
           Element.InputSlotClass !=
               D3D12DDI_INPUT_CLASSIFICIATION_PER_INSTANCE_DATA))
        return E_INVALIDARG;
      if (!Size)
        return E_NOTIMPL;
      UINT64 Offset = Element.AlignedByteOffset;
      if (Offset == D3D12_APPEND_ALIGNED_ELEMENT)
        Offset = (Next[Element.InputSlot] + 3) & ~UINT64(3);
      if (Offset + Size > 2048)
        return E_INVALIDARG;
      Next[Element.InputSlot] = Offset + Size;
      if (Output)
        Output->Elements[I] = {
            Element.InputRegister,
            static_cast<std::uint32_t>(Element.Format),
            Element.InputSlot,
            static_cast<std::uint32_t>(Offset),
            Element.InputSlotClass ==
                D3D12DDI_INPUT_CLASSIFICIATION_PER_INSTANCE_DATA,
            Element.InstanceDataStepRate};
    }
    if (Output)
      Output->Count = NumElements;
    return S_OK;
  }

  static SIZE_T APIENTRY
  size(D3D12DDI_HDEVICE Device,
       const D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *Args) {
    HRESULT Result = resolve(Device, Args, nullptr);
    if (FAILED(Result)) {
      reportError(Device, Result);
      return 0;
    }
    return sizeof(ElementLayoutState);
  }

  static void APIENTRY create(D3D12DDI_HDEVICE Device,
                              const D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *Args,
                              D3D12DDI_HELEMENTLAYOUT Object) {
    auto *Owner =
        static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
    ElementLayoutState Layout;
    HRESULT Result = resolve(Device, Args, &Layout);
    if (SUCCEEDED(Result) && (!Owner || !Object.pDrvPrivate))
      Result = E_INVALIDARG;
    if (FAILED(Result)) {
      reportError(Device, Result);
      return;
    }
    AcquireSRWLockExclusive(&ImmutableStateLock);
    if (*findImmutableState(Object.pDrvPrivate)) {
      ReleaseSRWLockExclusive(&ImmutableStateLock);
      reportError(Device, E_INVALIDARG);
      return;
    }
    auto *State = new (Object.pDrvPrivate) ElementLayoutState(Layout);
    *static_cast<ImmutableStateEntry *>(State) = {
        ImmutableStates, Object.pDrvPrivate, Owner,
        ImmutableStateKind::ElementLayout};
    ImmutableStates = State;
    ++Owner->LiveImmutableStates;
    ReleaseSRWLockExclusive(&ImmutableStateLock);
  }

  static void APIENTRY destroy(D3D12DDI_HDEVICE Device,
                               D3D12DDI_HELEMENTLAYOUT Object) {
    auto *Owner =
        static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
    AcquireSRWLockExclusive(&ImmutableStateLock);
    auto **Entry = findImmutableState(Object.pDrvPrivate);
    auto *State = *Entry;
    if (!Owner || !State || State->Owner != Owner ||
        State->Type != ImmutableStateKind::ElementLayout) {
      ReleaseSRWLockExclusive(&ImmutableStateLock);
      reportError(Device, E_INVALIDARG);
      return;
    }
    *Entry = State->Next;
    static_cast<ElementLayoutState *>(State)->~ElementLayoutState();
    --Owner->LiveImmutableStates;
    ReleaseSRWLockExclusive(&ImmutableStateLock);
  }
};
#endif

HRESULT validateRoot(const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 *Args) {
  // Like stock, the 0100 entry takes only version 1.2 descriptions; the
  // runtime converts earlier versions.
  // Like stock, the node mask is not checked; the runtime owns it.
  if (!Args || !Args->pRootSignature_1_2)
    return E_INVALIDARG;
  if (Args->Version != D3D12DDI_ROOT_SIGNATURE_VERSION_1_2)
    return E_NOTIMPL;
  const auto &Root = *Args->pRootSignature_1_2;
#ifndef FEME_BOOTSTRAP_WARP_COMPILER
  if (Root.NumParameters || Root.NumStaticSamplers)
    return E_NOTIMPL;
#else
  constexpr UINT KnownFlags =
      D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
      D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS |
      D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
      D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
      D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS |
      D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS |
      D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT |
      D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE |
      D3D12_ROOT_SIGNATURE_FLAG_DENY_AMPLIFICATION_SHADER_ROOT_ACCESS |
      D3D12_ROOT_SIGNATURE_FLAG_DENY_MESH_SHADER_ROOT_ACCESS |
      D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
      D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
  UINT RootFlags = Root.Flags;
  if ((RootFlags & ~KnownFlags) ||
      ((RootFlags & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE) &&
       RootFlags != D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE))
    return E_INVALIDARG;
  if (Root.NumParameters > MaxRootParameters ||
      (Root.NumParameters && !Root.pRootParameters) ||
      (Root.NumStaticSamplers && !Root.pStaticSamplers))
    return E_INVALIDARG;
  UINT RangeCount = 0;
  HRESULT RangeResult = rootRangeCount(Root, RangeCount);
  if (FAILED(RangeResult))
    return RangeResult;
  UINT64 Capacity =
      UINT64{RangeCount} + Root.NumParameters + Root.NumStaticSamplers;
  if (Capacity > std::numeric_limits<UINT>::max())
    return E_INVALIDARG;
  UINT Cost = 0, BindingCount = 0;
  struct BindingExtent {
    BufferRootParameter Binding;
    UINT64 End;
  };
  auto Extent = [](BufferRootParameter Binding, UINT Count = 1) {
    UINT64 End = Count == std::numeric_limits<UINT>::max()
                     ? UINT64{1} << 32
                     : UINT64{Binding.Register} + Count;
    return BindingExtent{Binding, End};
  };
  struct BindingCursor {
    UINT Parameter = 0;
    UINT Range = 0;
    UINT Sampler = 0;
  };
  auto ReadBinding = [&](BindingCursor &Cursor) {
    while (Cursor.Parameter < Root.NumParameters) {
      const auto &Parameter = Root.pRootParameters[Cursor.Parameter];
      auto Binding = getRootParameter(Parameter);
      if (Parameter.ParameterType !=
          D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
        ++Cursor.Parameter;
        return Extent(Binding);
      }
      const auto &Table = Parameter.DescriptorTable;
      if (Cursor.Range < Table.NumDescriptorRanges) {
        const auto &Range = Table.pDescriptorRanges[Cursor.Range++];
        Binding.Namespace = rangeNamespace(Range.RangeType);
        Binding.Space = Range.RegisterSpace;
        Binding.Register = Range.BaseShaderRegister;
        return Extent(Binding, Range.NumDescriptors);
      }
      ++Cursor.Parameter;
      Cursor.Range = 0;
    }
    const auto &Sampler = Root.pStaticSamplers[Cursor.Sampler++];
    BufferRootParameter Binding;
    Binding.Namespace = 4;
    Binding.Space = Sampler.RegisterSpace;
    Binding.Register = Sampler.ShaderRegister;
    Binding.Visibility = Sampler.ShaderVisibility;
    return Extent(Binding);
  };
  auto AddBinding = [&](BufferRootParameter Binding, UINT Count = 1) {
    auto Candidate = Extent(Binding, Count);
    if (BindingCount == Capacity)
      return false;
    // Replay only the already validated input prefix, without heap scratch.
    BindingCursor Cursor;
    for (UINT I = 0; I < BindingCount; ++I) {
      auto Previous = ReadBinding(Cursor);
      const auto &Other = Previous.Binding;
      if (Binding.Namespace == Other.Namespace &&
          Binding.Space == Other.Space && Binding.Register < Previous.End &&
          Other.Register < Candidate.End &&
          (Binding.Visibility == Other.Visibility ||
           Binding.Visibility == D3D12DDI_SHADER_VISIBILITY_ALL ||
           Other.Visibility == D3D12DDI_SHADER_VISIBILITY_ALL))
        return false;
    }
    ++BindingCount;
    return true;
  };
  for (UINT I = 0; I < Root.NumParameters; ++I) {
    const auto &Parameter = Root.pRootParameters[I];
    if ((Parameter.ParameterType != D3D12DDI_ROOT_PARAMETER_TYPE_SRV &&
         Parameter.ParameterType != D3D12DDI_ROOT_PARAMETER_TYPE_UAV &&
         Parameter.ParameterType != D3D12DDI_ROOT_PARAMETER_TYPE_CBV &&
         Parameter.ParameterType !=
             D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
         Parameter.ParameterType !=
             D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) ||
        static_cast<UINT>(Parameter.ShaderVisibility) >
            D3D12DDI_SHADER_VISIBILITY_MESH)
      return E_NOTIMPL;
    bool Constants =
        Parameter.ParameterType == D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    bool Table = Parameter.ParameterType ==
                 D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    const auto Binding = getRootParameter(Parameter);
    UINT ParameterCost = Table ? 1 : Constants ? Binding.ConstantCount : 2;
    if (!ParameterCost || ParameterCost > MaxRootDwords - Cost)
      return E_INVALIDARG;
    Cost += ParameterCost;
    if (Table) {
      const auto &Ranges = Parameter.DescriptorTable;
      UINT64 Cursor = 0;
      for (UINT J = 0; J < Ranges.NumDescriptorRanges; ++J) {
        const auto &Range = Ranges.pDescriptorRanges[J];
        UINT Namespace = rangeNamespace(Range.RangeType);
        if (!Namespace)
          return E_NOTIMPL;
        if ((Namespace == 4) != (Binding.Namespace == 4))
          return E_INVALIDARG;
        bool Unbounded =
            Range.NumDescriptors == std::numeric_limits<UINT>::max();
        if (!Range.NumDescriptors ||
            (!Unbounded &&
             Range.BaseShaderRegister >
                 std::numeric_limits<UINT>::max() - (Range.NumDescriptors - 1)))
          return E_INVALIDARG;
        constexpr UINT DataMask =
            D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DATA_VOLATILE |
            D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DATA_STATIC_WHILE_SET_AT_EXECUTE |
            D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DATA_STATIC;
        constexpr UINT Volatile =
            D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DESCRIPTORS_VOLATILE;
        constexpr UINT KeepingBounds =
            D3D12DDI_DESCRIPTOR_RANGE_FLAG_0052_DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS;
        UINT Flags = Range.Flags;
        UINT DataFlags = Flags & DataMask;
        if ((Flags & ~(DataMask | Volatile | KeepingBounds)) ||
            (DataFlags && (DataFlags & (DataFlags - 1))) ||
            ((Flags & Volatile) &&
             (Flags & D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DATA_STATIC)) ||
            ((Flags & Volatile) && (Flags & KeepingBounds)) ||
            (Namespace == 4 && (Flags & (DataMask | KeepingBounds))))
          return E_INVALIDARG;
        UINT64 Offset = Range.OffsetInDescriptorsFromTableStart ==
                                std::numeric_limits<UINT>::max()
                            ? Cursor
                            : Range.OffsetInDescriptorsFromTableStart;
        if (Offset == std::numeric_limits<UINT>::max() ||
            (!Unbounded &&
             Offset > std::numeric_limits<UINT>::max() - Range.NumDescriptors))
          return E_INVALIDARG;
        UINT64 End = Unbounded ? std::numeric_limits<UINT>::max()
                               : Offset + Range.NumDescriptors;
        // Like stock, ranges of different types may alias the same table
        // offsets; a descriptor is only checked when a shader reads it.
        auto Element = Binding;
        Element.Namespace = Namespace;
        Element.Space = Range.RegisterSpace;
        Element.Register = Range.BaseShaderRegister;
        if (!AddBinding(Element, Range.NumDescriptors))
          return E_INVALIDARG;
        Cursor = End;
      }
      continue;
    }
    auto Flags = Constants ? D3D12DDI_ROOT_DESCRIPTOR_FLAG_0013_NONE
                           : Parameter.Descriptor.Flags;
    if (Flags != D3D12DDI_ROOT_DESCRIPTOR_FLAG_0013_NONE &&
        Flags != D3D12DDI_ROOT_DESCRIPTOR_FLAG_0013_DATA_VOLATILE &&
        Flags !=
            D3D12DDI_ROOT_DESCRIPTOR_FLAG_0013_DATA_STATIC_WHILE_SET_AT_EXECUTE &&
        Flags != D3D12DDI_ROOT_DESCRIPTOR_FLAG_0013_DATA_STATIC)
      return E_INVALIDARG;
    if (!AddBinding(Binding))
      return E_INVALIDARG;
  }
  for (UINT I = 0; I < Root.NumStaticSamplers; ++I) {
    StaticSamplerState State;
    HRESULT Result = staticSamplerState(Root.pStaticSamplers[I], State);
    if (FAILED(Result))
      return Result;
    BufferRootParameter Binding;
    Binding.Namespace = 4;
    Binding.Space = State.Sampler.Space;
    Binding.Register = State.Sampler.Register;
    Binding.Visibility = State.Visibility;
    if (!AddBinding(Binding))
      return E_INVALIDARG;
  }
#endif
  return S_OK;
}

SIZE_T APIENTRY rootSize(D3D12DDI_HDEVICE Device,
                         const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 *Args) {
  HRESULT Result = validateRoot(Args);
  if (FAILED(Result)) {
    reportError(Device, Result);
    return 0;
  }
  return sizeof(RootSignature);
}

HRESULT APIENTRY createRoot(D3D12DDI_HDEVICE Device,
                            const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 *Args,
                            D3D12DDI_HROOTSIGNATURE Root) {
  HRESULT Result = validateRoot(Args);
  if (FAILED(Result)) {
    std::fprintf(stderr, "FeMe WARP root rejected: 0x%08lx\n", Result);
    return Result;
  }
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Root.pDrvPrivate)
    return E_INVALIDARG;
  Result = Owner->QueueRemovalResult.load();
  if (FAILED(Result))
    return Result;
  feme::probe::WarpMemoryReservation Charge;
  UINT64 MetadataBytes = sizeof(RootSignature);
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  UINT RangeCount = 0;
  Result = rootRangeCount(*Args->pRootSignature_1_2, RangeCount);
  if (FAILED(Result))
    return Result;
  MetadataBytes += UINT64(RangeCount) * sizeof(BufferTableRange) +
                   UINT64(Args->pRootSignature_1_2->NumStaticSamplers) *
                       sizeof(StaticSamplerState);
#endif
  Result = Charge.reserve(MetadataBytes);
  if (FAILED(Result))
    return Result;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  FeMeWarpBindingStorage<BufferTableRange> Ranges;
  if (!Ranges.allocate(RangeCount))
    return E_OUTOFMEMORY;
  FeMeWarpBindingStorage<StaticSamplerState> Samplers;
  if (!Samplers.allocate(Args->pRootSignature_1_2->NumStaticSamplers))
    return E_OUTOFMEMORY;
  for (UINT I = 0; I < Samplers.size(); ++I) {
    Result = staticSamplerState(Args->pRootSignature_1_2->pStaticSamplers[I],
                                Samplers[I]);
    if (FAILED(Result))
      return Result;
  }
  UINT64 Generation = RootSignatureGeneration.load(std::memory_order_relaxed);
  do {
    if (Generation == std::numeric_limits<UINT64>::max()) {
      std::fprintf(stderr, "FeMe WARP root identity exhausted\n");
      return E_OUTOFMEMORY;
    }
  } while (!RootSignatureGeneration.compare_exchange_weak(
      Generation, Generation + 1, std::memory_order_relaxed));
#endif
  AcquireSRWLockExclusive(&Owner->RootSignatureLock);
  if (findRoot(*Owner, Root)) {
    ReleaseSRWLockExclusive(&Owner->RootSignatureLock);
    return E_INVALIDARG;
  }
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  Result = retainStaticSamplers(*Owner, Samplers);
  if (FAILED(Result)) {
    ReleaseSRWLockExclusive(&Owner->RootSignatureLock);
    std::fprintf(stderr, "FeMe WARP root static sampler budget: 0x%08lx\n",
                 Result);
    return Result;
  }
#endif
  auto *State =
      new (Root.pDrvPrivate) RootSignature{Args->pRootSignature_1_2->Flags};
  State->Charge.swap(Charge);
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  State->Identity = Generation + 1;
  State->Ranges = std::move(Ranges);
  State->StaticSamplers = std::move(Samplers);
#endif
  State->Count = Args->pRootSignature_1_2->NumParameters;
  UINT ConstantOffset = 0;
  for (UINT I = 0; I < State->Count; ++I) {
    const auto &Parameter = Args->pRootSignature_1_2->pRootParameters[I];
    State->Parameters[I] = getRootParameter(Parameter);
    if (State->Parameters[I].RangeCount) {
      State->Parameters[I].RangeBase = State->RangeCount;
      UINT Cursor = 0;
      for (UINT J = 0; J < Parameter.DescriptorTable.NumDescriptorRanges; ++J) {
        const auto &Range = Parameter.DescriptorTable.pDescriptorRanges[J];
        UINT Offset = Range.OffsetInDescriptorsFromTableStart ==
                              std::numeric_limits<UINT>::max()
                          ? Cursor
                          : Range.OffsetInDescriptorsFromTableStart;
        State->Ranges[State->RangeCount++] = {
            rangeNamespace(Range.RangeType), Range.RegisterSpace,
            Range.BaseShaderRegister, Offset, Range.NumDescriptors};
        Cursor = Range.NumDescriptors == std::numeric_limits<UINT>::max()
                     ? std::numeric_limits<UINT>::max()
                     : Offset + Range.NumDescriptors;
      }
    }
    if (State->Parameters[I].ConstantCount) {
      State->Parameters[I].ConstantOffset = ConstantOffset;
      ConstantOffset += Parameter.Constants.Num32BitValues;
    }
    bool Constants =
        Parameter.ParameterType == D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    UINT Offset = Constants ? State->RecordSize : (State->RecordSize + 7) & ~7u;
    State->RecordOffsets[I] = Offset;
    State->RecordSize =
        Offset + (Constants ? Parameter.Constants.Num32BitValues * 4 : 8);
  }
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  State->StaticSamplerCount = Args->pRootSignature_1_2->NumStaticSamplers;
#endif
  State->Next = static_cast<RootSignature *>(Owner->RootSignatureList);
  Owner->RootSignatureList = State;
  ++Owner->LiveRootSignatures;
  ReleaseSRWLockExclusive(&Owner->RootSignatureLock);
  return S_OK;
}

void APIENTRY destroyRoot(D3D12DDI_HDEVICE Device,
                          D3D12DDI_HROOTSIGNATURE Root) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Root.pDrvPrivate) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  AcquireSRWLockExclusive(&Owner->RootSignatureLock);
  auto *First = static_cast<RootSignature *>(Owner->RootSignatureList);
  auto **Entry = &First;
  while (*Entry && *Entry != Root.pDrvPrivate)
    Entry = &(*Entry)->Next;
  auto *State = *Entry;
  if (!State) {
    ReleaseSRWLockExclusive(&Owner->RootSignatureLock);
    reportError(Device, E_INVALIDARG);
    return;
  }
  *Entry = State->Next;
  Owner->RootSignatureList = First;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  if (State->StaticSamplerCount) {
    AcquireSRWLockExclusive(&Owner->StaticSamplerBudgetLock);
    for (UINT I = 0; I < State->StaticSamplerCount; ++I)
      Owner->StaticSamplerBudget->release(State->StaticSamplers[I].Sampler);
    if (!Owner->StaticSamplerBudget->Live) {
      delete Owner->StaticSamplerBudget;
      Owner->StaticSamplerBudget = nullptr;
    }
    ReleaseSRWLockExclusive(&Owner->StaticSamplerBudgetLock);
  }
#endif
  State->~RootSignature();
  --Owner->LiveRootSignatures;
  ReleaseSRWLockExclusive(&Owner->RootSignatureLock);
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
/// A shader's stream-output declaration, translated from DDI registers.
struct ShaderStreamOutput {
  std::array<FeMeWarpStreamOutputEntry, FeMeWarpMaxStreamOutputEntries>
      Entries{};
  UINT Count = 0;
  UINT Strides[4] = {};
  UINT RasterizedStream = 0;
};
#endif

struct ShaderObject {
  feme::probe::WarpDeviceState *Owner;
  ShaderObject *Next = nullptr;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  void *Compiled = nullptr;
  FeMeWarpCompiledShaderInfo Info{};
  // A hull shader's patch-constant function, compiled as its own phase.
  void *PatchConstant = nullptr;
  std::unique_ptr<ShaderStreamOutput> StreamOutput;
  feme::probe::WarpMemoryReservation StreamOutputCharge{};
#endif
  feme::probe::WarpMemoryReservation Charge{};
};

SRWLOCK ShaderLock = SRWLOCK_INIT;
ShaderObject *Shaders = nullptr;

ShaderObject **findShader(D3D12DDI_HSHADER Handle) {
  auto **Entry = &Shaders;
  while (*Entry && *Entry != Handle.pDrvPrivate)
    Entry = &(*Entry)->Next;
  return Entry;
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
const ShaderObject *findOwnedShader(const feme::probe::WarpDeviceState &Owner,
                                    D3D12DDI_HSHADER Handle) {
  const auto *State = Handle.pDrvPrivate ? *findShader(Handle) : nullptr;
  return State && State->Owner == &Owner ? State : nullptr;
}
#endif

// A stream-output geometry shader may have no code: the runtime declares
// vertex-only stream output as a null geometry shader carrying the vertex
// shader's output signature.
HRESULT validateShader([[maybe_unused]] D3D12DDI_HDEVICE Device,
                       const D3D12DDIARG_CREATE_SHADER_0026 *Args,
                       [[maybe_unused]] bool StreamOutput = false) {
  if (!Args)
    return E_INVALIDARG;
  bool Referenced = Args->LibraryReference.hLibrary.pDrvPrivate ||
                    Args->LibraryReference.PipelineIndex;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  // A shader loaded from a library still carries its full code.
  if (Referenced && !Args->Flags) {
    if (HRESULT Result = validateLibraryReference(
            static_cast<const feme::probe::WarpDeviceState *>(
                Device.pDrvPrivate),
            Args->LibraryReference);
        FAILED(Result))
      return Result;
    Referenced = false;
  }
  if (Args->pShaderCode && !Args->Flags) {
    std::fprintf(stderr, "FeMe WARP raw shader: version=0x%08x tokens=%u\n",
                 Args->pShaderCode[0], Args->pShaderCode[1]);
    // The public tokenized-bytecode contract bounds the buffer by word 1.
    if (Args->pShaderCode[1] < 2 || Args->pShaderCode[1] > 4 * 1024 * 1024)
      return E_INVALIDARG;
    return S_OK;
  }
  if (StreamOutput && !Args->pShaderCode && !Args->Flags)
    return S_OK;
#endif
  if (Args->pShaderCode || Referenced || Args->Flags ||
      Args->IOSignatures.Standard) {
    std::fprintf(stderr,
                 "FeMe WARP only implements null-stage shader objects.\n");
    return E_NOTIMPL;
  }
  return S_OK;
}

SIZE_T shaderObjectSize(D3D12DDI_HDEVICE Device,
                        const D3D12DDIARG_CREATE_SHADER_0026 *Args,
                        bool StreamOutput) {
  HRESULT Result = validateShader(Device, Args, StreamOutput);
  if (Args && Args->pShaderCode)
    ++ExecutableShaderQueries;
  if (FAILED(Result)) {
    if (Args && Args->pShaderCode) {
      LastUnsupported.store("pfnCalcPrivateShaderSize");
    }
    reportError(Device, Result);
    return 0;
  }
  return sizeof(ShaderObject);
}

SIZE_T APIENTRY shaderSize(D3D12DDI_HDEVICE Device,
                           const D3D12DDIARG_CREATE_SHADER_0026 *Args) {
  return shaderObjectSize(Device, Args, false);
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
// Sets Entry's register and components from a DDI declaration entry, which
// carries a contiguous component mask in its low nibble.
HRESULT streamOutputEntry(const D3D12DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY &In,
                          FeMeWarpStreamOutputEntry &Entry) {
  UINT Mask = In.RegisterMask & 0xf;
  if (!Mask && (In.RegisterMask >> 4))
    Mask = In.RegisterMask >> 4;
  if (!Mask)
    return E_INVALIDARG;
  UINT Start = 0;
  while (!(Mask & (1u << Start)))
    ++Start;
  UINT Count = 0;
  while (Start + Count < 4 && (Mask & (1u << (Start + Count))))
    ++Count;
  if (Mask != ((1u << Count) - 1) << Start)
    return E_INVALIDARG;
  Entry.Stream = In.Stream;
  Entry.OutputSlot = In.OutputSlot;
  Entry.Register = In.RegisterIndex;
  Entry.StartComponent = Start;
  Entry.ComponentCount = Count;
  return S_OK;
}

// Translates a DDI stream-output declaration, which names output registers,
// into entries the runtime matches against the compiled output signature.
HRESULT translateStreamOutput(
    const D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 &Args,
    ShaderStreamOutput &Out) {
  if (!Args.NumEntries || Args.NumEntries > FeMeWarpMaxStreamOutputEntries ||
      !Args.pOutputStreamDecl || Args.NumStrides > 4 ||
      (Args.NumStrides && !Args.BufferStridesInBytes))
    return E_INVALIDARG;
  const D3D12DDIARG_STAGE_IO_SIGNATURES *Signatures =
      Args.CreateShader.IOSignatures.Standard;
  const D3D12DDIARG_SIGNATURE_ENTRY_0012 *Outputs =
      Signatures ? Signatures->pOutputSignature : nullptr;
  UINT OutputCount = Outputs ? Signatures->NumOutputSignatureEntries : 0;
  for (UINT I = 0; I < Args.NumEntries; ++I) {
    const auto &In = Args.pOutputStreamDecl[I];
    auto &Entry = Out.Entries[I];
    if (HRESULT Result = streamOutputEntry(In, Entry); FAILED(Result))
      return Result;
    UINT Mask = 0xfu >> (4 - Entry.ComponentCount) << Entry.StartComponent;
    if (In.RegisterIndex == FeMeWarpStreamOutputGap)
      continue;
    const D3D12DDIARG_SIGNATURE_ENTRY_0012 *Match = nullptr;
    for (UINT J = 0; J < OutputCount && !Match; ++J)
      if (Outputs[J].Register == In.RegisterIndex &&
          Outputs[J].Stream == In.Stream && (Outputs[J].Mask & Mask))
        Match = &Outputs[J];
    if (!Match) {
      std::fprintf(stderr,
                   "FeMe WARP stream output: register %u stream %u has no "
                   "output signature entry\n",
                   In.RegisterIndex, In.Stream);
      return E_INVALIDARG;
    }
    Entry.SystemValue = static_cast<UINT>(Match->SystemValue);
    // A multi-register system value (clip and cull distances) is selected by
    // its register's position among the registers that carry it.
    if (Entry.SystemValue) {
      for (UINT J = 0; J < OutputCount; ++J) {
        const auto &Other = Outputs[J];
        if (Other.SystemValue != Match->SystemValue ||
            Other.Stream != In.Stream || Other.Register >= In.RegisterIndex)
          continue;
        bool Seen = false;
        for (UINT K = 0; K < J && !Seen; ++K)
          Seen = Outputs[K].SystemValue == Match->SystemValue &&
                 Outputs[K].Stream == In.Stream &&
                 Outputs[K].Register == Other.Register;
        if (!Seen)
          ++Entry.SystemValueRow;
      }
    }
  }
  Out.Count = Args.NumEntries;
  for (UINT I = 0; I < Args.NumStrides; ++I)
    Out.Strides[I] = Args.BufferStridesInBytes[I];
  Out.RasterizedStream = Args.RasterizedStream;
  return S_OK;
}
#endif

// Creates a shader object for one of the stages in StageMask (bit per
// program-version stage), with an optional stream-output declaration.
void createShaderObject(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATE_SHADER_0026 *Args,
    D3D12DDI_HSHADER Shader, UINT StageMask,
    [[maybe_unused]] const D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026
        *StreamOutput = nullptr) {
  HRESULT Result = validateShader(Device, Args, StreamOutput != nullptr);
  if (FAILED(Result)) {
    reportError(Device, Result);
    return;
  }
  if (Args->pShaderCode &&
      !(StageMask & (1u << std::min(Args->pShaderCode[0] >> 16, 31u)))) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Shader.pDrvPrivate) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  Result = Owner->QueueRemovalResult.load();
  if (FAILED(Result)) {
    reportError(Device, Result);
    return;
  }
  AcquireSRWLockShared(&ShaderLock);
  bool Exists = *findShader(Shader) != nullptr;
  ReleaseSRWLockShared(&ShaderLock);
  if (Exists) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  ShaderObject Input{Owner};
  Result = Input.Charge.reserve(sizeof(ShaderObject));
  if (FAILED(Result)) {
    reportError(Device, Result);
    return;
  }
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  if (Args->pShaderCode) {
    Input.Info.Memory = &feme::probe::getWarpCompilerMemoryCallbacks();
#ifdef FEME_BOOTSTRAP_WARP_COMPILER_SERVICE
    feme::probe::WarpMemoryReservation PathCharge;
    FeMeWarpBindingStorage<wchar_t> WorkerPath;
    constexpr UINT PathCapacity = 32768;
    if (!WorkerPath.allocate(PathCapacity, [&](SIZE_T Bytes) {
          Result = PathCharge.reserve(Bytes);
          return SUCCEEDED(Result);
        })) {
      if (SUCCEEDED(Result))
        Result = E_OUTOFMEMORY;
      std::fprintf(stderr,
                   "FeMe WARP compiler worker path allocation failed: 0x%08x\n",
                   unsigned(Result));
    } else {
      Result = FeMeWarpGetCompilerWorkerPath(WorkerPath.data(), PathCapacity);
    }
    auto Compile = [&](void **Compiled, FeMeWarpCompiledShaderInfo *Info) {
      FeMeWarpCompilerRequest Request;
      Request.Words = Args->pShaderCode;
      Request.Count = Args->pShaderCode[1];
      Request.Flags = ((Args->pShaderCode[0] >> 4) & 0xf) == 6
                          ? FeMeWarpCompilerInputDXIL
                          : 0;
      Request.WorkerPath = WorkerPath.data();
      Request.Transfer = feme::probe::transferWarpMemory;
      return HRESULT(FeMeWarpCompileShaderWorker(&Request, Compiled, Info));
    };
#else
    auto Compile = [&](void **Compiled, FeMeWarpCompiledShaderInfo *Info) {
      auto Function = ((Args->pShaderCode[0] >> 4) & 0xf) == 6
                          ? FeMeWarpCompileDXILProgram
                          : FeMeWarpCompileRawDXBC;
      return HRESULT(
          Function(Args->pShaderCode, Args->pShaderCode[1], Compiled, Info));
    };
#endif
    if (SUCCEEDED(Result))
      Result = compileCached(*Owner, Args->pShaderCode, 0, &Input.Compiled,
                             Input.Info, Compile);
    // A hull shader's patch-constant function compiles as a second phase.
    if (SUCCEEDED(Result) && (Args->pShaderCode[0] >> 16) == 3) {
      FeMeWarpCompiledShaderInfo PatchInfo{};
      PatchInfo.Memory = &feme::probe::getWarpCompilerMemoryCallbacks();
      PatchInfo.Phase = 1;
      Result = compileCached(*Owner, Args->pShaderCode, 1, &Input.PatchConstant,
                             PatchInfo, Compile);
    }
    // The runtime turns any other shader or pipeline creation error into
    // device removal, so a refused feature reports E_OUTOFMEMORY.
    if (Result == DXGI_ERROR_UNSUPPORTED)
      Result = E_OUTOFMEMORY;
    if (FAILED(Result)) {
      if (Input.Compiled)
        FeMeWarpDestroyCompiledShader(Input.Compiled);
      LastUnsupported.store("pfnCreateShader: FeMe compilation failed");
      reportError(Device, Result);
      return;
    }
  }
  if (StreamOutput) {
    Result = Input.StreamOutputCharge.reserve(sizeof(ShaderStreamOutput));
    if (SUCCEEDED(Result)) {
      Input.StreamOutput.reset(new (std::nothrow) ShaderStreamOutput);
      Result = Input.StreamOutput
                   ? translateStreamOutput(*StreamOutput, *Input.StreamOutput)
                   : E_OUTOFMEMORY;
    }
    if (FAILED(Result)) {
      if (Input.Compiled)
        FeMeWarpDestroyCompiledShader(Input.Compiled);
      if (Input.PatchConstant)
        FeMeWarpDestroyCompiledShader(Input.PatchConstant);
      LastUnsupported.store("pfnCreateGeometryShaderWithStreamOutput");
      reportError(Device, Result);
      return;
    }
  }
#endif
  AcquireSRWLockExclusive(&ShaderLock);
  if (*findShader(Shader)) {
    ReleaseSRWLockExclusive(&ShaderLock);
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    if (Input.Compiled)
      FeMeWarpDestroyCompiledShader(Input.Compiled);
    if (Input.PatchConstant)
      FeMeWarpDestroyCompiledShader(Input.PatchConstant);
#endif
    reportError(Device, E_INVALIDARG);
    return;
  }
  Input.Next = Shaders;
  Shaders = new (Shader.pDrvPrivate) ShaderObject(std::move(Input));
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  if (Shaders->Compiled) {
    ++Owner->LiveCompiledShaders;
    ++CompiledShadersCreated;
  } else
#endif
    ++Owner->LiveNullShaders;
  ReleaseSRWLockExclusive(&ShaderLock);
}

template <UINT Stage>
void APIENTRY createShader(D3D12DDI_HDEVICE Device,
                           const D3D12DDIARG_CREATE_SHADER_0026 *Args,
                           D3D12DDI_HSHADER Shader) {
  createShaderObject(Device, Args, Shader, 1u << Stage);
}

SIZE_T APIENTRY streamOutputShaderSize(
    D3D12DDI_HDEVICE Device,
    const D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 *Args) {
  if (!Args) {
    reportError(Device, E_INVALIDARG);
    return 0;
  }
  return shaderObjectSize(Device, &Args->CreateShader, true);
}

// The runtime passes the vertex shader here for vertex-only stream output.
void APIENTRY createStreamOutputShader(
    D3D12DDI_HDEVICE Device,
    const D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0026 *Args,
    D3D12DDI_HSHADER Shader) {
  if (!Args) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  createShaderObject(Device, &Args->CreateShader, Shader, 0b10110, Args);
}

void APIENTRY destroyShader(D3D12DDI_HDEVICE Device, D3D12DDI_HSHADER Shader) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Shader.pDrvPrivate) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  AcquireSRWLockExclusive(&ShaderLock);
  auto **Entry = findShader(Shader);
  auto *State = *Entry;
  if (!State || State->Owner != Owner) {
    ReleaseSRWLockExclusive(&ShaderLock);
    reportError(Device, E_INVALIDARG);
    return;
  }
  *Entry = State->Next;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  void *Compiled = State->Compiled;
  void *PatchConstant = State->PatchConstant;
  if (Compiled) {
    --Owner->LiveCompiledShaders;
    ++CompiledShadersDestroyed;
  } else
#endif
    --Owner->LiveNullShaders;
  State->~ShaderObject();
  ReleaseSRWLockExclusive(&ShaderLock);
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  if (Compiled)
    FeMeWarpDestroyCompiledShader(Compiled);
  if (PatchConstant)
    FeMeWarpDestroyCompiledShader(PatchConstant);
#endif
}

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
struct PoolEpoch {
  feme::probe::WarpMemoryReservation Charge{};
  std::atomic<UINT> References{1};
  UINT64 Generation = 0;
  UINT Recording = 0;
  bool Alive = true;
};

void releaseEpoch(PoolEpoch *Epoch) {
  if (Epoch && --Epoch->References == 0)
    delete Epoch;
}

struct QuerySlot {
  UINT64 Value = 0;
  bool Initialized = false;
  bool Active = false;
  D3D12DDI_QUERY_TYPE Type = D3D12DDI_QUERY_TYPE_TIMESTAMP;
  // Stream-output statistics: PrimitivesStorageNeeded beside Value's
  // NumPrimitivesWritten.
  UINT64 Storage = 0;
};

/// Recorded commands retain storage independently of runtime private memory.
struct QueryData {
  std::atomic<UINT> References{1};
  SRWLOCK Lock = SRWLOCK_INIT;
  UINT Count = 0;
  bool CopyQueue = false;
  bool Statistics = false;
  // A PIPELINE_STATISTICS1 heap, which adds the mesh-pipeline counters.
  bool Statistics1 = false;
  bool Occlusion = false;
  bool StreamOutput = false;
  feme::probe::WarpMemoryReservation Charge{};
  std::unique_ptr<QuerySlot[]> Slots;
  // Pipeline-statistics heaps: each slot's counters at Begin, then its
  // interval.
  std::unique_ptr<D3D12DDI_QUERY_DATA_PIPELINE_STATISTICS1[]> Pipeline;

  UINT resultSize() const {
    if (Statistics1)
      return sizeof(D3D12DDI_QUERY_DATA_PIPELINE_STATISTICS1);
    if (Statistics)
      return sizeof(D3D12DDI_QUERY_DATA_PIPELINE_STATISTICS);
    if (StreamOutput)
      return sizeof(D3D12DDI_QUERY_DATA_SO_STATISTICS);
    return sizeof(UINT64);
  }

  bool isInterval() const { return Statistics || Occlusion || StreamOutput; }
};

bool isStreamOutputQuery(D3D12DDI_QUERY_TYPE Type) {
  return Type >= D3D12DDI_QUERY_TYPE_SO_STATISTICS_STREAM0 &&
         Type <= D3D12DDI_QUERY_TYPE_SO_STATISTICS_STREAM3;
}

void releaseQueryData(QueryData *Data) {
  if (Data && --Data->References == 0)
    delete Data;
}

struct QueryHeap {
  feme::probe::WarpCpuPageableRegistration Registration;
  QueryData *Data;
};

HRESULT validateQueryHeap(const D3D12DDIARG_CREATE_QUERY_HEAP_0001 *Args) {
  if (!Args || !Args->Count || Args->NodeMask != 1)
    return E_INVALIDARG;
  if constexpr (sizeof(SIZE_T) <= sizeof(UINT))
    if (Args->Count > std::numeric_limits<SIZE_T>::max() /
                          (sizeof(QuerySlot) +
                           sizeof(D3D12DDI_QUERY_DATA_PIPELINE_STATISTICS1)))
      return E_OUTOFMEMORY;
  return Args->Type == D3D12DDI_QUERY_HEAP_TYPE_PIPELINE_STATISTICS ||
                 Args->Type == D3D12DDI_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1 ||
                 Args->Type == D3D12DDI_QUERY_HEAP_TYPE_OCCLUSION ||
                 Args->Type == D3D12DDI_QUERY_HEAP_TYPE_SO_STATISTICS ||
                 Args->Type == D3D12DDI_QUERY_HEAP_TYPE_TIMESTAMP ||
                 Args->Type ==
                     D3D12DDI_QUERY_HEAP_TYPE_0032_COPY_QUEUE_TIMESTAMP
             ? S_OK
             : E_NOTIMPL;
}

SIZE_T APIENTRY queryHeapSize(D3D12DDI_HDEVICE Device,
                              const D3D12DDIARG_CREATE_QUERY_HEAP_0001 *Args) {
  HRESULT Result = validateQueryHeap(Args);
  if (FAILED(Result)) {
    reportError(Device, Result);
    return 0;
  }
  return sizeof(QueryHeap);
}

HRESULT APIENTRY createQueryHeap(D3D12DDI_HDEVICE Device,
                                 const D3D12DDIARG_CREATE_QUERY_HEAP_0001 *Args,
                                 D3D12DDI_HQUERYHEAP Handle) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  HRESULT Result = validateQueryHeap(Args);
  if (FAILED(Result))
    return Result;
  if (!Owner || !Handle.pDrvPrivate)
    return E_INVALIDARG;
  Result = Owner->QueueRemovalResult.load();
  if (FAILED(Result))
    return Result;
  bool Statistics1 =
      Args->Type == D3D12DDI_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1;
  bool Statistics =
      Statistics1 || Args->Type == D3D12DDI_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
  UINT64 SlotSize =
      sizeof(QuerySlot) +
      (Statistics ? sizeof(D3D12DDI_QUERY_DATA_PIPELINE_STATISTICS1) : 0);
  feme::probe::WarpMemoryReservation Charge;
  Result = Charge.reserve(sizeof(QueryHeap) + sizeof(QueryData) +
                          UINT64(Args->Count) * SlotSize);
  if (FAILED(Result))
    return Result;
  auto *Data = new (std::nothrow) QueryData;
  if (!Data)
    return E_OUTOFMEMORY;
  Data->Charge.swap(Charge);
  Data->Slots.reset(new (std::nothrow) QuerySlot[Args->Count]);
  if (Statistics)
    Data->Pipeline.reset(new (
        std::nothrow) D3D12DDI_QUERY_DATA_PIPELINE_STATISTICS1[Args->Count]);
  if (!Data->Slots || (Statistics && !Data->Pipeline)) {
    delete Data;
    return E_OUTOFMEMORY;
  }
  Data->Count = Args->Count;
  Data->CopyQueue =
      Args->Type == D3D12DDI_QUERY_HEAP_TYPE_0032_COPY_QUEUE_TIMESTAMP;
  Data->Statistics = Statistics;
  Data->Statistics1 = Statistics1;
  Data->Occlusion = Args->Type == D3D12DDI_QUERY_HEAP_TYPE_OCCLUSION;
  Data->StreamOutput = Args->Type == D3D12DDI_QUERY_HEAP_TYPE_SO_STATISTICS;
  // Like stock, every query heap owns a raw KMD allocation. The results stay
  // in Data, which command lists may keep alive past the heap. Devices
  // without allocation callbacks (unit-test devices) skip it.
  feme::probe::WarpCpuPageableRegistration Storage{};
  if (Owner->UMCallbacks && Owner->UMCallbacks->pfnAllocateCb) {
    Result = feme::probe::allocateWarpRawMemory(
        Owner, UINT64(Args->Count) * SlotSize, Storage);
    if (FAILED(Result)) {
      delete Data;
      return Result;
    }
  }
  AcquireSRWLockExclusive(&Owner->CpuPageableLock);
  for (auto *Entry = Owner->CpuPageableList; Entry; Entry = Entry->Next)
    if (Entry->Handle == Handle.pDrvPrivate) {
      ReleaseSRWLockExclusive(&Owner->CpuPageableLock);
      delete Data;
      feme::probe::releaseWarpRawMemory(Owner, Storage);
      return E_INVALIDARG;
    }
  Storage.Next = Owner->CpuPageableList;
  Storage.Handle = Handle.pDrvPrivate;
  Storage.Type = D3D12DDI_HT_QUERY_HEAP;
  auto *Heap = new (Handle.pDrvPrivate) QueryHeap{Storage, Data};
  Owner->CpuPageableList = &Heap->Registration;
  ++Owner->LiveImmutableStates;
  ReleaseSRWLockExclusive(&Owner->CpuPageableLock);
  return S_OK;
}

void APIENTRY destroyQueryHeap(D3D12DDI_HDEVICE Device,
                               D3D12DDI_HQUERYHEAP Handle) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  AcquireSRWLockExclusive(&Owner->CpuPageableLock);
  auto **Entry = &Owner->CpuPageableList;
  while (*Entry && ((*Entry)->Handle != Handle.pDrvPrivate ||
                    (*Entry)->Type != D3D12DDI_HT_QUERY_HEAP))
    Entry = &(*Entry)->Next;
  if (!*Entry) {
    ReleaseSRWLockExclusive(&Owner->CpuPageableLock);
    reportError(Device, E_INVALIDARG);
    return;
  }
  auto *Heap = static_cast<QueryHeap *>((*Entry)->Handle);
  *Entry = (*Entry)->Next;
  --Owner->LiveImmutableStates;
  ReleaseSRWLockExclusive(&Owner->CpuPageableLock);
  releaseQueryData(Heap->Data);
  feme::probe::releaseWarpRawMemory(Owner, Heap->Registration);
  Heap->~QueryHeap();
}

QueryData *retainQueryData(feme::probe::WarpDeviceState *Owner,
                           D3D12DDI_HQUERYHEAP Handle) {
  QueryData *Data = nullptr;
  AcquireSRWLockShared(&Owner->CpuPageableLock);
  for (auto *Entry = Owner->CpuPageableList; Entry; Entry = Entry->Next)
    if (Entry->Handle == Handle.pDrvPrivate &&
        Entry->Type == D3D12DDI_HT_QUERY_HEAP) {
      Data = static_cast<QueryHeap *>(Entry->Handle)->Data;
      ++Data->References;
      break;
    }
  ReleaseSRWLockShared(&Owner->CpuPageableLock);
  return Data;
}

SRWLOCK CommandObjectLock = SRWLOCK_INIT;

class CommandObjectAccess {
  bool Locked = true;

public:
  CommandObjectAccess() { AcquireSRWLockExclusive(&CommandObjectLock); }
  ~CommandObjectAccess() {
    if (Locked)
      unlock();
  }
  void unlock() {
    ReleaseSRWLockExclusive(&CommandObjectLock);
    Locked = false;
  }
};

template <typename Object>
Object **findCommandObject(Object *&Head, const void *Handle) {
  auto **Entry = &Head;
  while (*Entry && *Entry != Handle)
    Entry = &(*Entry)->Next;
  return Entry;
}

// A raw KMD allocation standing for a command pool's command buffer, which
// allocation-info queries report like stock's. Commands themselves stay in
// CPU nodes.
struct CommandBuffer {
  feme::probe::WarpCpuPageableRegistration Storage{};
  feme::probe::WarpMemoryReservation Charge{};
};

struct CommandPool {
  feme::probe::WarpDeviceState *Owner;
  PoolEpoch *Epoch;
  CommandPool *Next;
  feme::probe::WarpMemoryReservation Charge{};
  std::vector<CommandBuffer> Buffers{};
  // Command bytes recorded since the last reset, and the buffers' total size.
  UINT64 Used = 0;
  UINT64 Capacity = 0;
};

CommandPool *CommandPools = nullptr;

CommandPool *findEpochPool(const PoolEpoch *Epoch) {
  for (auto *Pool = CommandPools; Pool; Pool = Pool->Next)
    if (Pool->Epoch == Epoch)
      return Epoch->Alive ? Pool : nullptr;
  return nullptr;
}

/// Add a command buffer of at least \p Need bytes to the epoch's pool, if it
/// is still alive. Takes the command object lock; releases one reference to
/// \p Epoch.
void growCommandPool(feme::probe::WarpDeviceState *Owner, PoolEpoch *Epoch,
                     UINT64 Need) {
  constexpr UINT64 Granule = 64 * 1024;
  UINT64 Size = (Need + Granule - 1) & ~(Granule - 1);
  CommandBuffer Buffer;
  bool Allocated = SUCCEEDED(Buffer.Charge.reserve(Size)) &&
                   SUCCEEDED(feme::probe::allocateWarpRawMemory(
                       Owner, Size, Buffer.Storage));
  {
    CommandObjectAccess Access;
    auto *Pool = findEpochPool(Epoch);
    releaseEpoch(Epoch);
    if (Allocated && Pool) {
      Pool->Capacity += Buffer.Storage.AllocationSize;
      Pool->Buffers.push_back(std::move(Buffer));
      return;
    }
  }
  feme::probe::releaseWarpRawMemory(Owner, Buffer.Storage);
}

SIZE_T APIENTRY commandPoolSize(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATE_COMMAND_POOL_0040 *Args) {
  if (!Args || Args->PoolFlags != D3D12DDI_COMMAND_POOL_FLAG_NONE) {
    reportError(Device, E_INVALIDARG);
    return 0;
  }
  return sizeof(CommandPool);
}

HRESULT APIENTRY createCommandPool(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATE_COMMAND_POOL_0040 *Args,
    D3D12DDI_HCOMMANDPOOL_0040 Pool) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Pool.pDrvPrivate || !Args ||
      Args->PoolFlags != D3D12DDI_COMMAND_POOL_FLAG_NONE)
    return E_INVALIDARG;
  HRESULT Result = Owner->QueueRemovalResult.load();
  if (FAILED(Result))
    return Result;
  CommandObjectAccess Access;
  if (*findCommandObject(CommandPools, Pool.pDrvPrivate))
    return E_INVALIDARG;
  feme::probe::WarpMemoryReservation Charge, EpochCharge;
  Result = Charge.reserve(sizeof(CommandPool));
  if (SUCCEEDED(Result))
    Result = EpochCharge.reserve(sizeof(PoolEpoch));
  if (FAILED(Result))
    return Result;
  auto *Epoch = new (std::nothrow) PoolEpoch;
  if (!Epoch)
    return E_OUTOFMEMORY;
  Epoch->Charge.swap(EpochCharge);
  CommandPools = new (Pool.pDrvPrivate) CommandPool{Owner, Epoch, CommandPools};
  CommandPools->Charge.swap(Charge);
  ++Owner->LiveCommandPools;
  return S_OK;
}

void APIENTRY destroyCommandPool(D3D12DDI_HDEVICE Device,
                                 D3D12DDI_HCOMMANDPOOL_0040 Pool) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  CommandObjectAccess Access;
  auto **Entry = findCommandObject(CommandPools, Pool.pDrvPrivate);
  auto *State = *Entry;
  if (!Owner || !State || State->Owner != Owner || State->Epoch->Recording) {
    Access.unlock();
    reportError(Device, E_INVALIDARG);
    return;
  }
  *Entry = State->Next;
  State->Epoch->Alive = false;
  releaseEpoch(State->Epoch);
  std::vector<CommandBuffer> Buffers = std::move(State->Buffers);
  State->~CommandPool();
  --Owner->LiveCommandPools;
  Access.unlock();
  for (auto &Buffer : Buffers)
    feme::probe::releaseWarpRawMemory(Owner, Buffer.Storage);
}

void APIENTRY resetCommandPool(D3D12DDI_HDEVICE Device,
                               D3D12DDI_HCOMMANDPOOL_0040 Pool) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  CommandObjectAccess Access;
  auto *State = *findCommandObject(CommandPools, Pool.pDrvPrivate);
  if (!Owner || !State || State->Owner != Owner || State->Epoch->Recording) {
    Access.unlock();
    reportError(Device, E_INVALIDARG);
    return;
  }
  State->Used = 0;
  ++State->Epoch->Generation;
}

struct DescriptorSlot {
  // Equal descriptors must have equal bytes, padding included, since heaps are
  // copied and compared bytewise; members are therefore set after zeroing.
  DescriptorSlot() {
    std::memset(static_cast<void *>(this), 0, sizeof(*this));
    Shader4ComponentMapping = FeMeWarpDefaultComponentMapping;
    TargetSlices = 1;
    TargetSamples = 1;
    Sampler = FeMeWarpSamplerBinding{};
  }

  UINT Namespace;
  UINT Stride;
  DXGI_FORMAT Format;
  D3D12DDI_HRESOURCE Resource;
  UINT64 ByteOffset;
  UINT64 ByteSize;
  UINT64 Address;
  D3D12DDI_HRESOURCE CounterResource;
  UINT64 CounterOffset;
  UINT Shader4ComponentMapping;
  bool Image;
  // A RAYTRACING_ACCELERATION_STRUCTURE SRV: Address holds its location.
  bool AccelerationStructure;
  // A sampler feedback map's paired UAV, which binds only to feedback texture
  // shader resources.
  bool Feedback;
  // Render-target and depth-stencil views: the selected subresource's texel
  // extent.
  UINT TargetWidth;
  UINT TargetHeight;
  // Render-target views: the selected mip and slices. A nonzero slice pitch
  // steps 3D W slices within one subresource; array slices are separate
  // subresources.
  UINT TargetMip;
  UINT TargetFirstSlice;
  UINT TargetSlices;
  UINT TargetSlicePitch;
  // Render-target and depth-stencil views: the resource's sample count, with
  // samples interleaved within each texel.
  UINT TargetSamples;
  // Render-target views: the selected plane of a planar video resource.
  UINT TargetPlane;
  union {
    D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 ImageView;
    D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 UAVImageView;
    D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 TargetView;
    D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW DepthView;
  };
  FeMeWarpSamplerBinding Sampler;
};
// A copy need not carry tail padding, so the slot must have none.
static_assert(sizeof(DescriptorSlot) == offsetof(DescriptorSlot, Sampler) +
                                            sizeof(FeMeWarpSamplerBinding));

// Shader-visible heaps keep their slots in the heap's KMD allocation, which
// the heap frees itself; other heaps own an array.
struct DescriptorSlotRelease {
  bool Array = true;
  void operator()(DescriptorSlot *Slots) const {
    if (Array)
      delete[] Slots;
  }
};
static_assert(std::is_trivially_destructible_v<DescriptorSlot>);

struct DescriptorHeap {
  DescriptorHeap *Next;
  feme::probe::WarpDeviceState *Owner;
  D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 Desc;
  feme::probe::WarpMemoryReservation Charge{};
  std::unique_ptr<DescriptorSlot[], DescriptorSlotRelease> Slots;
  feme::probe::WarpCpuPageableRegistration Registration{};
  // One past the highest slot any descriptor write or copy has targeted.
  std::atomic<UINT> WrittenSlots{0};
  // One bit per slot any descriptor write or copy has targeted, so runtime-
  // sized table ranges visit only written slots rather than their extent.
  std::unique_ptr<std::atomic<UINT64>[]> Written;

  static UINT64 writtenWords(UINT Slots) { return (UINT64{Slots} + 63) / 64; }

  void markWritten(UINT64 First, UINT64 Count) {
    for (UINT64 Slot = First, End = First + Count; Slot < End;) {
      UINT64 Bits = std::min<UINT64>(64 - Slot % 64, End - Slot);
      UINT64 Mask =
          Bits == 64 ? ~UINT64{0} : ((UINT64{1} << Bits) - 1) << (Slot % 64);
      Written[Slot / 64].fetch_or(Mask, std::memory_order_relaxed);
      Slot += Bits;
    }
  }

  // Calls Visit(Slot) for each written slot in [First, First + Count), in
  // order, stopping at the first failure.
  template <typename Fn>
  HRESULT forEachWritten(UINT64 First, UINT64 Count, Fn &&Visit) const {
    for (UINT64 Slot = First, End = First + Count; Slot < End;) {
      UINT64 Bits = std::min<UINT64>(64 - Slot % 64, End - Slot);
      UINT64 Word =
          Written[Slot / 64].load(std::memory_order_relaxed) >> (Slot % 64);
      if (Bits != 64)
        Word &= (UINT64{1} << Bits) - 1;
      while (Word) {
        unsigned long Bit = 0;
        _BitScanForward64(&Bit, Word);
        UINT64 Index = Slot + Bit;
        Word &= Word - 1;
        if (HRESULT Result = Visit(static_cast<UINT>(Index)); FAILED(Result))
          return Result;
      }
      Slot += Bits;
    }
    return S_OK;
  }
};

bool imageKindMatches(UINT Kind, const DescriptorSlot &Slot) {
  UINT Dimension = Slot.Namespace == 2 ? Slot.UAVImageView.ResourceDimension
                                       : Slot.ImageView.ResourceDimension;
  if (Slot.Feedback != (Kind == 17 || Kind == 18))
    return false;
  // The DDI erases singleton arrayness, but not a view's layer/cube count.
  switch (Kind) {
  case 17:
  case 18:
    return Kind == 18 || Slot.UAVImageView.Tex2D.ArraySize == 1;
  case 1:
  case 6:
    return Dimension == D3D12DDI_RD_TEXTURE1D &&
           (Kind == 6 ||
            (Slot.Namespace == 2 ? Slot.UAVImageView.Tex1D.ArraySize
                                 : Slot.ImageView.Tex1D.ArraySize) == 1);
  case 2:
  case 7:
    return Dimension == D3D12DDI_RD_TEXTURE2D && Slot.TargetSamples == 1 &&
           (Kind == 7 ||
            (Slot.Namespace == 2 ? Slot.UAVImageView.Tex2D.ArraySize
                                 : Slot.ImageView.Tex2D.ArraySize) == 1);
  case 3:
  case 8:
    // Shader model 6.7 adds writeable multisampled textures.
    return Dimension == D3D12DDI_RD_TEXTURE2D && Slot.TargetSamples > 1 &&
           (Kind == 8 ||
            (Slot.Namespace == 2 ? Slot.UAVImageView.Tex2D.ArraySize
                                 : Slot.ImageView.Tex2D.ArraySize) == 1);
  case 4:
    return Dimension == D3D12DDI_RD_TEXTURE3D;
  case 5:
  case 9:
    return Dimension == D3D12DDI_RD_TEXTURECUBE && Slot.Namespace == 1 &&
           (Kind == 9 || Slot.ImageView.TexCube.NumCubes == 1);
  default:
    return false;
  }
}

SRWLOCK DescriptorLock = SRWLOCK_INIT;
DescriptorHeap *DescriptorHeaps = nullptr;

class DescriptorAccess {
public:
  DescriptorAccess() { AcquireSRWLockExclusive(&DescriptorLock); }
  ~DescriptorAccess() { ReleaseSRWLockExclusive(&DescriptorLock); }
};

DescriptorHeap **findDescriptorHeap(D3D12DDI_HDESCRIPTORHEAP Heap) {
  auto **Entry = &DescriptorHeaps;
  while (*Entry && *Entry != Heap.pDrvPrivate)
    Entry = &(*Entry)->Next;
  return Entry;
}

DescriptorSlot *descriptorTableSlot(DescriptorHeap *Heap, UINT64 Address,
                                    UINT Offset) {
  UINT64 Base = reinterpret_cast<UINT64>(Heap->Slots.get());
  if (!(Heap->Desc.Flags & D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) ||
      Address < Base || (Address - Base) % sizeof(DescriptorSlot))
    return nullptr;
  UINT64 Index = (Address - Base) / sizeof(DescriptorSlot);
  if (Index >= Heap->Desc.NumDescriptors ||
      Offset >= Heap->Desc.NumDescriptors - Index)
    return nullptr;
  return Heap->Slots.get() + Index + Offset;
}

// Stock WARP binds a descriptor table by its address alone, so a table stays
// usable after SetDescriptorHeaps unbinds or replaces its heap. Find the
// device's shader-visible heap of the table's type that holds the address.
DescriptorHeap *tableHeap(feme::probe::WarpDeviceState *Owner, UINT64 Address,
                          bool Sampler) {
  auto Type = Sampler ? D3D12DDI_DESCRIPTOR_HEAP_TYPE_SAMPLER
                      : D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  for (auto *Heap = DescriptorHeaps; Heap; Heap = Heap->Next)
    if (Heap->Owner == Owner && Heap->Desc.Type == Type &&
        descriptorTableSlot(Heap, Address, 0))
      return Heap;
  return nullptr;
}

DescriptorSlot *descriptorRange(feme::probe::WarpDeviceState *Owner,
                                UINT64 Address, UINT Count,
                                bool CopySource = false,
                                D3D12DDI_DESCRIPTOR_HEAP_TYPE Type =
                                    D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
  for (auto *Heap = DescriptorHeaps; Heap; Heap = Heap->Next) {
    UINT64 Base = reinterpret_cast<UINT64>(Heap->Slots.get());
    if (Heap->Owner != Owner || Heap->Desc.Type != Type || Address < Base ||
        (Address - Base) % sizeof(DescriptorSlot) ||
        !(Heap->Desc.Flags & D3D12DDI_DESCRIPTOR_HEAP_FLAG_CPU_VISIBLE) ||
        (CopySource &&
         (Heap->Desc.Flags & D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)))
      continue;
    UINT64 Index = (Address - Base) / sizeof(DescriptorSlot);
    if (Index <= Heap->Desc.NumDescriptors &&
        Count <= Heap->Desc.NumDescriptors - Index) {
      if (!CopySource && Count) {
        auto End = static_cast<UINT>(Index + Count);
        UINT Written = Heap->WrittenSlots.load(std::memory_order_relaxed);
        while (Written < End && !Heap->WrittenSlots.compare_exchange_weak(
                                    Written, End, std::memory_order_relaxed))
          ;
        Heap->markWritten(Index, Count);
      }
      return Heap->Slots.get() + Index;
    }
  }
  return nullptr;
}

HRESULT
validateDescriptorHeap(const D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *Args) {
  if (!Args || Args->NodeMask != 1 || !Args->NumDescriptors ||
      Args->NumDescriptors > 1000000 ||
      (Args->Flags & ~(D3D12DDI_DESCRIPTOR_HEAP_FLAG_CPU_VISIBLE |
                       D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)))
    return E_INVALIDARG;
  if (Args->Type == D3D12DDI_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
    // The runtime requires at least 4000 shader-visible samplers at DDI 0110;
    // OPTIONS_0102 reports exactly this limit.
    if ((Args->Flags & D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) &&
        Args->NumDescriptors > 4000)
      return E_INVALIDARG;
    return S_OK;
  }
  if (Args->Type == D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV ||
      Args->Type == D3D12DDI_DESCRIPTOR_HEAP_TYPE_DSV)
    return Args->Flags & D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
               ? E_INVALIDARG
               : S_OK;
  return Args->Type == D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ? S_OK
                                                                 : E_NOTIMPL;
}

SIZE_T APIENTRY
descriptorHeapSize(D3D12DDI_HDEVICE Device,
                   const D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *Args) {
  HRESULT Result = validateDescriptorHeap(Args);
  if (FAILED(Result)) {
    if (Args)
      std::fprintf(stderr,
                   "FeMe descriptor heap rejected: type=%u count=%u flags=%u "
                   "nodes=%u result=0x%08lx\n",
                   Args->Type, Args->NumDescriptors, Args->Flags,
                   Args->NodeMask, static_cast<unsigned long>(Result));
    reportError(Device, Result);
    return 0;
  }
  return sizeof(DescriptorHeap);
}

HRESULT APIENTRY
createDescriptorHeap(D3D12DDI_HDEVICE Device,
                     const D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 *Args,
                     D3D12DDI_HDESCRIPTORHEAP Heap) {
  HRESULT Result = validateDescriptorHeap(Args);
  if (FAILED(Result))
    return Result;
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Heap.pDrvPrivate)
    return E_INVALIDARG;
  Result = Owner->QueueRemovalResult.load();
  if (FAILED(Result))
    return Result;
  DescriptorHeap *State;
  feme::probe::WarpMemoryReservation Charge;
  UINT64 Words = DescriptorHeap::writtenWords(Args->NumDescriptors);
  UINT64 SlotBytes = UINT64(Args->NumDescriptors) * sizeof(DescriptorSlot);
  Result = Charge.reserve(sizeof(DescriptorHeap) +
                          ((SlotBytes + 4095) & ~UINT64{4095}) +
                          Words * sizeof(std::atomic<UINT64>));
  if (FAILED(Result))
    return Result;
  // Like stock, a shader-visible heap lives in a raw KMD allocation. Devices
  // without allocation callbacks (unit-test devices) use CPU storage.
  feme::probe::WarpCpuPageableRegistration Storage{};
  std::unique_ptr<DescriptorSlot[], DescriptorSlotRelease> Slots;
  if ((Args->Flags & D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) &&
      Owner->UMCallbacks && Owner->UMCallbacks->pfnAllocateCb) {
    Result = feme::probe::allocateWarpRawMemory(Owner, SlotBytes, Storage);
    if (FAILED(Result))
      return Result;
    auto *First = static_cast<DescriptorSlot *>(Storage.Memory);
    std::uninitialized_default_construct_n(First, Args->NumDescriptors);
    Slots = std::unique_ptr<DescriptorSlot[], DescriptorSlotRelease>(
        First, DescriptorSlotRelease{false});
  } else {
    Slots.reset(new (std::nothrow) DescriptorSlot[Args->NumDescriptors]);
  }
  std::unique_ptr<std::atomic<UINT64>[]> Written(
      new (std::nothrow) std::atomic<UINT64>[Words]());
  if (!Slots || !Written) {
    Slots.reset();
    feme::probe::releaseWarpRawMemory(Owner, Storage);
    return E_OUTOFMEMORY;
  }
  {
    DescriptorAccess Access;
    if (*findDescriptorHeap(Heap)) {
      Slots.reset();
      feme::probe::releaseWarpRawMemory(Owner, Storage);
      return E_INVALIDARG;
    }
    State = new (Heap.pDrvPrivate) DescriptorHeap{
        DescriptorHeaps, Owner, *Args, std::move(Charge), std::move(Slots)};
    State->Written = std::move(Written);
    DescriptorHeaps = State;
  }
  // The handle is not yet visible to the application, so registering it
  // after the descriptor lock is released (see the device lock order) is
  // safe.
  AcquireSRWLockExclusive(&Owner->CpuPageableLock);
  State->Registration = Storage;
  State->Registration.Next = Owner->CpuPageableList;
  State->Registration.Handle = Heap.pDrvPrivate;
  Owner->CpuPageableList = &State->Registration;
  ReleaseSRWLockExclusive(&Owner->CpuPageableLock);
  ++Owner->LiveImmutableStates;
  return S_OK;
}

void APIENTRY destroyDescriptorHeap(D3D12DDI_HDEVICE Device,
                                    D3D12DDI_HDESCRIPTORHEAP Heap) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  DescriptorHeap *State;
  {
    DescriptorAccess Access;
    auto **Entry = findDescriptorHeap(Heap);
    if (!Owner || !*Entry || (*Entry)->Owner != Owner) {
      reportError(Device, E_INVALIDARG);
      return;
    }
    State = *Entry;
    *Entry = State->Next;
  }
  // Unlinked under the descriptor lock, so no descriptor access can reach
  // the heap any more.
  AcquireSRWLockExclusive(&Owner->CpuPageableLock);
  auto **Registration = &Owner->CpuPageableList;
  while (*Registration != &State->Registration)
    Registration = &(*Registration)->Next;
  *Registration = State->Registration.Next;
  ReleaseSRWLockExclusive(&Owner->CpuPageableLock);
  feme::probe::WarpCpuPageableRegistration Storage = State->Registration;
  State->~DescriptorHeap();
  feme::probe::releaseWarpRawMemory(Owner, Storage);
  --Owner->LiveImmutableStates;
}

D3D12DDI_CPU_DESCRIPTOR_HANDLE APIENTRY
descriptorCPUStart(D3D12DDI_HDEVICE Device, D3D12DDI_HDESCRIPTORHEAP Heap) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  DescriptorAccess Access;
  auto *State = *findDescriptorHeap(Heap);
  if (!Owner || !State || State->Owner != Owner) {
    reportError(Device, E_INVALIDARG);
    return {};
  }
  if (!(State->Desc.Flags & D3D12DDI_DESCRIPTOR_HEAP_FLAG_CPU_VISIBLE))
    return {};
  return {reinterpret_cast<SIZE_T>(State->Slots.get())};
}

D3D12DDI_GPU_DESCRIPTOR_HANDLE APIENTRY
descriptorGPUStart(D3D12DDI_HDEVICE Device, D3D12DDI_HDESCRIPTORHEAP Heap) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  DescriptorAccess Access;
  auto *State = *findDescriptorHeap(Heap);
  if (!Owner || !State || State->Owner != Owner) {
    reportError(Device, E_INVALIDARG);
    return {};
  }
  if (!(State->Desc.Flags & D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))
    return {};
  return {reinterpret_cast<UINT64>(State->Slots.get())};
}

void APIENTRY createCBV(D3D12DDI_HDEVICE Device,
                        const D3D12DDI_CONSTANT_BUFFER_VIEW_DESC *Desc,
                        D3D12DDI_CPU_DESCRIPTOR_HANDLE Destination) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  DescriptorSlot Value;
  Value.Namespace = 3;
  // Like stock, a zero BufferLocation is a null CBV whatever its size; the
  // runtime passes a zeroed desc for CreateConstantBufferView(nullptr).
  if (Desc && Desc->BufferLocation) {
    if (!Desc->SizeInBytes || Desc->SizeInBytes > 65536 ||
        Desc->SizeInBytes % 256 || Desc->BufferLocation % 256) {
      reportError(Device, E_INVALIDARG);
      return;
    }
    Value.Address = Desc->BufferLocation;
    Value.ByteSize = Desc->SizeInBytes;
    if (Value.Address) {
      void *Data = nullptr;
      UINT64 Extent = 0;
      HRESULT Result =
          feme::probe::getWarpBufferAddress(Owner, Value.Address, Data, Extent);
      if (FAILED(Result) || Value.ByteSize > Extent) {
        reportError(Device, E_INVALIDARG);
        return;
      }
    }
  }
  DescriptorAccess Access;
  auto *Slot = descriptorRange(Owner, Destination.ptr, 1);
  if (!Owner || !Slot) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  *Slot = Value;
}

HRESULT makeBufferView(feme::probe::WarpDeviceState *Owner,
                       D3D12DDI_HRESOURCE Resource, DXGI_FORMAT Format,
                       UINT64 First, UINT Count, UINT Stride, UINT Flags,
                       UINT Namespace, DescriptorSlot &Value,
                       const UINT64 *Bytes = nullptr) {
  // Stock accepts zero-element views of a null resource. A byte-offset view
  // (DDI 0121) passes its byte offset in First and byte size in *Bytes.
  if (((Bytes ? !*Bytes : !Count) && Resource.pDrvPrivate) || Flags > 1 ||
      (Flags && (Format != DXGI_FORMAT_R32_TYPELESS || Stride)) ||
      (Stride &&
       (Format != DXGI_FORMAT_UNKNOWN || Stride % 4 || Stride > 2048 || Flags)))
    return E_INVALIDARG;
  UINT ElementSize = Stride  ? Stride
                     : Flags ? 4
                             : warpFormatElementSize(Format);
  if (!Flags && !Stride) {
    if (!ElementSize || (Namespace == 2 && !typedBufferUAVSupported(Format)))
      return E_NOTIMPL;
    Value.Format = Format;
  }
  if (!Bytes && First > std::numeric_limits<UINT64>::max() / ElementSize)
    return E_INVALIDARG;
  Value.Namespace = Namespace;
  Value.Stride = Stride;
  Value.Resource = Resource;
  Value.ByteOffset = Bytes ? First : First * ElementSize;
  // As stock, a typed or raw byte-offset view holds the whole elements its
  // size covers, and a structured one its byte size.
  Value.ByteSize = !Bytes   ? UINT64(Count) * ElementSize
                   : Stride ? *Bytes
                            : *Bytes / ElementSize * ElementSize;
  if (Value.ByteSize > std::numeric_limits<UINT64>::max() - Value.ByteOffset)
    return E_INVALIDARG;
  if (!Resource.pDrvPrivate)
    return S_OK;
  void *Data = nullptr;
  return feme::probe::getWarpBufferRange(Owner, Resource, Value.ByteOffset,
                                         Value.ByteSize, Data, Namespace == 2);
}

// Buffer views count elements, or (DDI 0121) bytes from a byte offset.
bool isBufferViewDimension(D3D12DDI_RESOURCE_DIMENSION Dimension) {
#ifdef FEME_WARP_PREVIEW_DDI
  if (Dimension == D3D12DDI_RD_BUFFER_BYTE_OFFSET_0121)
    return true;
#endif
  return Dimension == D3D12DDI_RD_BUFFER;
}

HRESULT makeBufferSRV(feme::probe::WarpDeviceState *Owner,
                      const D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 &Desc,
                      DescriptorSlot &Value) {
#ifdef FEME_WARP_PREVIEW_DDI
  if (Desc.ResourceDimension == D3D12DDI_RD_BUFFER_BYTE_OFFSET_0121) {
    const auto &View = Desc.BufferByteOffset;
    return makeBufferView(Owner, Desc.hDrvResource, Desc.Format, View.Offset, 0,
                          View.StructureByteStride, View.Flags, 1, Value,
                          &View.Size);
  }
#endif
  return makeBufferView(Owner, Desc.hDrvResource, Desc.Format,
                        Desc.Buffer.FirstElement, Desc.Buffer.NumElements,
                        Desc.Buffer.StructureByteStride, Desc.Buffer.Flags, 1,
                        Value);
}

void APIENTRY
createSRV(D3D12DDI_HDEVICE Device,
          const D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 *Desc,
          D3D12DDI_CPU_DESCRIPTOR_HANDLE Destination) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Desc) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  if (!FeMeWarpValidComponentMapping(Desc->Shader4ComponentMapping)) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  DescriptorSlot Value;
  HRESULT Result;
  if (isBufferViewDimension(Desc->ResourceDimension)) {
    Result = makeBufferSRV(Owner, *Desc, Value);
  } else if (Desc->ResourceDimension ==
             D3D12DDI_RD_RAYTRACING_ACCELERATION_STRUCTURE_0042) {
    // The view is its GPU address, like stock; the resource handle is null.
    // The structure is validated when a ray query reads it.
    UINT64 Location = Desc->RaytracingAccelerationStructure.Location;
    void *Data = nullptr;
    UINT64 Size = 0;
    Result = Location % D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT
                 ? E_INVALIDARG
             : Location ? feme::probe::getWarpBufferAddress(Owner, Location,
                                                            Data, Size)
                        : S_OK;
    Value.Namespace = 1;
    Value.Address = Location;
    Value.AccelerationStructure = true;
  } else {
    feme::probe::WarpBufferAccess Access(Owner);
    FeMeWarpImageBinding Image;
    std::array<FeMeWarpImageMipLayout, FeMeWarpMaxImageMipLevels> Layouts{};
    Result = Access.imageView(*Desc, Image, Layouts);
    Value.Image = true;
    Value.ImageView = *Desc;
    Value.Namespace = 1;
    Value.TargetSamples = Image.SampleCount;
  }
  if (FAILED(Result)) {
    reportError(Device, Result);
    return;
  }
  if (Desc->Shader4ComponentMapping != FeMeWarpDefaultComponentMapping &&
      !Value.Image && !Value.AccelerationStructure &&
      Value.Format == DXGI_FORMAT_UNKNOWN) {
    reportError(Device, E_NOTIMPL);
    return;
  }
  Value.Shader4ComponentMapping = Desc->Shader4ComponentMapping;
  DescriptorAccess Access;
  auto *Slot = descriptorRange(Owner, Destination.ptr, 1);
  if (!Slot) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  *Slot = Value;
}

void storeUAV(D3D12DDI_HDEVICE Device, feme::probe::WarpDeviceState *Owner,
              DescriptorSlot &Value, HRESULT Result,
              D3D12DDI_HRESOURCE Resource, D3D12DDI_HRESOURCE CounterResource,
              UINT64 CounterOffset, D3D12DDI_CPU_DESCRIPTOR_HANDLE Destination);

void APIENTRY
createUAV(D3D12DDI_HDEVICE Device,
          const D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 *Desc,
          D3D12DDI_CPU_DESCRIPTOR_HANDLE Destination) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Desc) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  DescriptorSlot Value;
  HRESULT Result;
  if (Desc->ResourceDimension == D3D12DDI_RD_BUFFER)
    Result = makeBufferView(Owner, Desc->hDrvResource, Desc->Format,
                            Desc->Buffer.FirstElement, Desc->Buffer.NumElements,
                            Desc->Buffer.StructureByteStride,
                            Desc->Buffer.Flags, 2, Value);
  else {
    feme::probe::WarpBufferAccess Access(Owner);
    FeMeWarpImageBinding Image;
    std::array<FeMeWarpImageMipLayout, FeMeWarpMaxImageMipLevels> Layouts{};
    Result = Access.imageView(*Desc, Image, Layouts);
    Value.Image = true;
    Value.UAVImageView = *Desc;
    Value.Namespace = 2;
    Value.TargetSamples = Image.SampleCount;
  }
  storeUAV(Device, Owner, Value, Result, Desc->hDrvResource,
           Desc->Buffer.hDrvCounterResource, Desc->Buffer.CounterOffsetInBytes,
           Destination);
}

void storeUAV(D3D12DDI_HDEVICE Device, feme::probe::WarpDeviceState *Owner,
              DescriptorSlot &Value, HRESULT Result,
              D3D12DDI_HRESOURCE Resource, D3D12DDI_HRESOURCE CounterResource,
              UINT64 CounterOffset,
              D3D12DDI_CPU_DESCRIPTOR_HANDLE Destination) {
  if (FAILED(Result)) {
    reportError(Device, Result);
    return;
  }
  if (!Value.Image && CounterResource.pDrvPrivate) {
    if (!Resource.pDrvPrivate || !Value.Stride || CounterOffset % 4096) {
      reportError(Device, E_INVALIDARG);
      return;
    }
    void *Counter = nullptr;
    Result = feme::probe::getWarpBufferRange(
        Owner, CounterResource, CounterOffset, sizeof(UINT), Counter, true);
    if (FAILED(Result)) {
      reportError(Device, Result);
      return;
    }
    Value.CounterResource = CounterResource;
    Value.CounterOffset = CounterOffset;
  } else if (!Value.Image && CounterOffset) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  DescriptorAccess Access;
  auto *Slot = descriptorRange(Owner, Destination.ptr, 1);
  if (!Slot) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  *Slot = Value;
}

// The paired UAV of a sampler feedback map binds the map's mip-region masks;
// the shader's write ops take the paired texture from their SRV operand.
void APIENTRY createFeedbackUAV(D3D12DDI_HDEVICE Device,
                                D3D12DDI_HRESOURCE Targeted,
                                D3D12DDI_HRESOURCE Feedback,
                                D3D12DDI_CPU_DESCRIPTOR_HANDLE Destination) {
  (void)Targeted;
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 View{};
  View.hDrvResource = Feedback;
  View.Format = DXGI_FORMAT_R32_UINT;
  View.ResourceDimension = D3D12DDI_RD_TEXTURE2D;
  View.Tex2D.ArraySize = 1;
  HRESULT Result = S_OK;
  {
    feme::probe::WarpBufferAccess Access(Owner);
    D3D12DDIARG_CREATERESOURCE_0003 Desc{};
    if (Feedback.pDrvPrivate) {
      Result = Access.description(Feedback, Desc);
      if (SUCCEEDED(Result) && !feme::probe::isWarpFeedbackFormat(Desc.Format))
        Result = E_INVALIDARG;
      View.Tex2D.ArraySize = Desc.DepthOrArraySize;
    }
    FeMeWarpImageBinding Image;
    std::array<FeMeWarpImageMipLayout, FeMeWarpMaxImageMipLevels> Layouts{};
    if (SUCCEEDED(Result))
      Result = Access.imageView(View, Image, Layouts);
  }
  DescriptorSlot Value;
  Value.Image = true;
  Value.Feedback = true;
  Value.UAVImageView = View;
  Value.Namespace = 2;
  DescriptorAccess Access;
  auto *Slot =
      FAILED(Result) ? nullptr : descriptorRange(Owner, Destination.ptr, 1);
  if (!Slot) {
    if (SUCCEEDED(Result))
      Result = E_INVALIDARG;
    reportError(Device, Result);
    return;
  }
  *Slot = Value;
}

void APIENTRY createSampler(D3D12DDI_HDEVICE Device,
                            const D3D12DDIARG_CREATE_SAMPLER_0096 *Args,
                            D3D12DDI_CPU_DESCRIPTOR_HANDLE Destination) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Args || !Args->pSamplerDesc) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  const auto &Desc = *Args->pSamplerDesc;
  if (Desc.Flags & ~(D3D12DDI_SAMPLER_FLAG_UINT_BORDER_COLOR |
                     D3D12DDI_SAMPLER_FLAG_NON_NORMALIZED_COORDINATES)) {
    reportError(Device, E_NOTIMPL);
    return;
  }
  DescriptorSlot Value;
  Value.Namespace = 4;
  auto &Sampler = Value.Sampler;
  Sampler = nativeSamplerState(Desc);
  Sampler.Flags = Desc.Flags;
  if (Desc.Flags & D3D12DDI_SAMPLER_FLAG_UINT_BORDER_COLOR)
    std::copy(std::begin(Desc.UintBorderColor), std::end(Desc.UintBorderColor),
              std::begin(Sampler.UintBorderColor));
  else
    std::copy(std::begin(Desc.FloatBorderColor),
              std::end(Desc.FloatBorderColor), std::begin(Sampler.BorderColor));
  if (!FeMeWarpValidSampler(Sampler)) {
    std::fprintf(stderr,
                 "FeMe sampler rejected: filter=%u address=%u/%u/%u "
                 "anisotropy=%u comparison=%u bias=%g lod=%g/%g\n",
                 Sampler.Filter, Sampler.AddressU, Sampler.AddressV,
                 Sampler.AddressW, Sampler.MaxAnisotropy,
                 Sampler.ComparisonFunc, Sampler.MipLODBias, Sampler.MinLOD,
                 Sampler.MaxLOD);
    reportError(Device, E_INVALIDARG);
    return;
  }
  DescriptorAccess Access;
  auto *Slot = descriptorRange(Owner, Destination.ptr, 1, false,
                               D3D12DDI_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  if (!Slot) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  *Slot = Value;
}

// The typeless storage of a planar video format's plane, or UNKNOWN.
DXGI_FORMAT videoPlaneFamily(DXGI_FORMAT Format, UINT Plane) {
  if (Plane > 1)
    return DXGI_FORMAT_UNKNOWN;
  switch (Format) {
  case DXGI_FORMAT_NV12:
    return Plane ? DXGI_FORMAT_R8G8_TYPELESS : DXGI_FORMAT_R8_TYPELESS;
  case DXGI_FORMAT_P010:
  case DXGI_FORMAT_P016:
    return Plane ? DXGI_FORMAT_R16G16_TYPELESS : DXGI_FORMAT_R16_TYPELESS;
  default:
    return DXGI_FORMAT_UNKNOWN;
  }
}

// The runtime admits an sRGB render-target view of a swap chain's UNORM back
// buffer, because flip-model buffers cannot themselves be sRGB.
bool srgbBackBufferView(DXGI_FORMAT Resource, DXGI_FORMAT View) {
  return (Resource == DXGI_FORMAT_R8G8B8A8_UNORM &&
          View == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) ||
         (Resource == DXGI_FORMAT_B8G8R8A8_UNORM &&
          View == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
}

// Render-target views snapshot one tightly pitched subresource row range: a
// buffer element range or the first selected slice of a 1D, 2D or 3D
// texture. Draws write that slice; clears write every slice in the view. The
// view is consumed by OMSetRenderTargets and ClearRenderTargetView at record
// time.
HRESULT renderTargetSlot(feme::probe::WarpDeviceState *Owner,
                         const D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 &Desc,
                         DescriptorSlot &Value) {
  Value.Namespace = 5;
  Value.Image = true;
  Value.TargetView = Desc;
  Value.Resource = Desc.hDrvResource;
  Value.Format = Desc.Format;
  if (!Desc.hDrvResource.pDrvPrivate)
    return renderTargetFormat(Desc.Format) ? S_OK : E_NOTIMPL;
  feme::probe::WarpBufferAccess Access(Owner);
  D3D12DDIARG_CREATERESOURCE_0003 Resource{};
  feme::probe::WarpCastableFormats Castable{};
  HRESULT Result = Access.description(Desc.hDrvResource, Resource, &Castable);
  if (FAILED(Result))
    return Result;
  DXGI_FORMAT Format =
      Desc.Format == DXGI_FORMAT_UNKNOWN ? Resource.Format : Desc.Format;
  if (!renderTargetFormat(Format))
    return E_NOTIMPL;
  UINT Element = warpTextureElementSize(Format);
  Value.Format = Format;
  Value.TargetView.Format = Format;
  if (Desc.ResourceDimension == D3D12DDI_RD_BUFFER) {
    UINT64 First = Desc.Buffer.FirstElement, Count = Desc.Buffer.NumElements;
    if (Resource.ResourceType != D3D12DDI_RT_BUFFER || !Count ||
        First > Resource.Width / Element ||
        Count > Resource.Width / Element - First)
      return E_INVALIDARG;
    Value.ByteOffset = First * Element;
    Value.ByteSize = Count * Element;
    Value.Stride = static_cast<UINT>(Count * Element);
    Value.TargetWidth = static_cast<UINT>(Count);
    Value.TargetHeight = 1;
    return S_OK;
  }
  UINT Mip = 0, First = 0, Slices = 1, Plane = 0;
  bool Volume = false;
  switch (Desc.ResourceDimension) {
  case D3D12DDI_RD_TEXTURE1D:
    Mip = Desc.Tex1D.MipSlice;
    First = Desc.Tex1D.FirstArraySlice;
    Slices = Desc.Tex1D.ArraySize;
    break;
  case D3D12DDI_RD_TEXTURE2D:
    Plane = Desc.Tex2D.PlaneSlice;
    Mip = Desc.Tex2D.MipSlice;
    First = Desc.Tex2D.FirstArraySlice;
    Slices = Desc.Tex2D.ArraySize;
    break;
  case D3D12DDI_RD_TEXTURE3D:
    Mip = Desc.Tex3D.MipSlice;
    First = Desc.Tex3D.FirstW;
    Slices = Desc.Tex3D.WSize;
    Volume = true;
    break;
  default:
    return E_NOTIMPL;
  }
  D3D12DDI_RESOURCE_TYPE ResourceType =
      Desc.ResourceDimension == D3D12DDI_RD_TEXTURE1D ? D3D12DDI_RT_TEXTURE1D
      : Volume                                        ? D3D12DDI_RT_TEXTURE3D
                                                      : D3D12DDI_RT_TEXTURE2D;
  // Video planes take the unsigned view of their storage, as in SRVs.
  DXGI_FORMAT PlaneFamily = videoPlaneFamily(Resource.Format, Plane);
  bool Compatible =
      PlaneFamily != DXGI_FORMAT_UNKNOWN
          ? feme::probe::warpTextureFormatFamily(Format) == PlaneFamily &&
                (Format == DXGI_FORMAT_R8_UNORM ||
                 Format == DXGI_FORMAT_R8_UINT ||
                 Format == DXGI_FORMAT_R8G8_UNORM ||
                 Format == DXGI_FORMAT_R8G8_UINT ||
                 Format == DXGI_FORMAT_R16_UNORM ||
                 Format == DXGI_FORMAT_R16_UINT ||
                 Format == DXGI_FORMAT_R16G16_UNORM ||
                 Format == DXGI_FORMAT_R16G16_UINT)
          : !Plane && (feme::probe::warpTextureViewFormatCompatible(
                           Resource.Format, Format) ||
                       feme::probe::warpCastableTo(Castable, Format) ||
                       srgbBackBufferView(Resource.Format, Format));
  if (Resource.ResourceType != ResourceType || Mip >= Resource.MipLevels ||
      !Compatible)
    return E_INVALIDARG;
  D3D12DDI_SUBRESOURCE_INFO Info{};
  D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT Layout{};
  Result = Access.subresource(Desc.hDrvResource,
                              Mip + (Volume ? 0 : First * Resource.MipLevels) +
                                  Plane * Resource.MipLevels *
                                      Resource.DepthOrArraySize,
                              Info, &Layout);
  if (FAILED(Result))
    return Result;
  UINT Extent = Volume ? Layout.PhysicalDepth : Resource.DepthOrArraySize;
  if (Slices == UINT_MAX && First < Extent)
    Slices = Extent - First;
  Slices = std::max(Slices, 1u);
  if (First >= Extent || Slices > Extent - First)
    return E_INVALIDARG;
  // A view of a block-compressed resource writes one texel per block.
  UINT Block = feme::probe::warpTextureBlockExtent(Resource.Format);
  Layout.PhysicalWidth = (Layout.PhysicalWidth + Block - 1) / Block;
  Layout.PhysicalHeight = (Layout.PhysicalHeight + Block - 1) / Block;
  UINT Samples = Resource.SampleDesc.Count;
  if (Layout.Pitch < UINT64(Layout.PhysicalWidth) * Element * Samples)
    return E_INVALIDARG;
  Value.ByteOffset =
      Info.Offset + (Volume ? UINT64(First) * Layout.SlicePitch : 0);
  Value.ByteSize = UINT64(Layout.Pitch) * Layout.PhysicalHeight;
  Value.Stride = Layout.Pitch;
  Value.TargetWidth = Layout.PhysicalWidth;
  Value.TargetHeight = Layout.PhysicalHeight;
  Value.TargetMip = Mip;
  Value.TargetFirstSlice = First;
  Value.TargetSlices = Slices;
  Value.TargetSlicePitch = Volume ? Layout.SlicePitch : 0;
  Value.TargetSamples = Samples;
  Value.TargetPlane = Plane;
  return S_OK;
}
void APIENTRY createRTV(D3D12DDI_HDEVICE Device,
                        const D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 *Desc,
                        D3D12DDI_CPU_DESCRIPTOR_HANDLE Destination) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Desc) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  DescriptorSlot Value;
  HRESULT Result = renderTargetSlot(Owner, *Desc, Value);
  if (FAILED(Result)) {
    std::fprintf(stderr,
                 "FeMe render-target view rejected: format=%u dimension=%u "
                 "result=0x%08lx\n",
                 Desc->Format, Desc->ResourceDimension,
                 static_cast<unsigned long>(Result));
    reportError(Device, Result);
    return;
  }
  DescriptorAccess Access;
  auto *Slot = descriptorRange(Owner, Destination.ptr, 1, false,
                               D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV);
  if (!Slot) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  *Slot = Value;
}

// Depth-stencil views snapshot one tightly pitched 2D subresource with the
// interleaved depth-stencil texel layout, consumed by OMSetRenderTargets and
// ClearDepthStencilView at record time.
HRESULT depthStencilSlot(feme::probe::WarpDeviceState *Owner,
                         const D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW &Desc,
                         DescriptorSlot &Value) {
  Value.Namespace = 6;
  Value.Image = true;
  Value.DepthView = Desc;
  Value.Resource = Desc.hDrvResource;
  Value.Format = Desc.Format;
  if (Desc.Flags & ~UINT(D3D12DDI_CREATE_DSV_FLAG_MASK))
    return E_INVALIDARG;
  if (!depthStencilFormat(Desc.Format))
    return E_NOTIMPL;
  if (!Desc.hDrvResource.pDrvPrivate)
    return S_OK;
  if (Desc.ResourceDimension != D3D12DDI_RD_TEXTURE2D)
    return E_NOTIMPL;
  feme::probe::WarpBufferAccess Access(Owner);
  D3D12DDIARG_CREATERESOURCE_0003 Resource{};
  feme::probe::WarpCastableFormats Castable{};
  HRESULT Result = Access.description(Desc.hDrvResource, Resource, &Castable);
  if (FAILED(Result))
    return Result;
  // Draws write the first slice; clears write every slice in the view.
  auto &Slices = Value.DepthView.Tex2D.ArraySize;
  if (Slices == UINT_MAX &&
      Desc.Tex2D.FirstArraySlice < Resource.DepthOrArraySize)
    Slices = Resource.DepthOrArraySize - Desc.Tex2D.FirstArraySlice;
  Slices = std::max(Slices, 1u);
  if (Resource.ResourceType != D3D12DDI_RT_TEXTURE2D ||
      Desc.Tex2D.MipSlice >= Resource.MipLevels ||
      Desc.Tex2D.FirstArraySlice >= Resource.DepthOrArraySize ||
      Slices > Resource.DepthOrArraySize - Desc.Tex2D.FirstArraySlice ||
      (feme::probe::warpTextureFormatFamily(Resource.Format) !=
           feme::probe::warpTextureFormatFamily(Desc.Format) &&
       !feme::probe::warpCastableTo(Castable, Desc.Format)))
    return E_INVALIDARG;
  D3D12DDI_SUBRESOURCE_INFO Info{};
  D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT Layout{};
  Result = Access.subresource(Desc.hDrvResource,
                              Desc.Tex2D.MipSlice + Desc.Tex2D.FirstArraySlice *
                                                        Resource.MipLevels,
                              Info, &Layout);
  if (FAILED(Result))
    return Result;
  UINT Samples = Resource.SampleDesc.Count;
  UINT TexelBytes = depthStencilTexelSize(Desc.Format);
  // Output storage rounds widths up to even texels, so a single-sample view
  // of an odd-width resource covers the resource's padding as well.
  if (Samples == 1 && Layout.Pitch > Layout.PhysicalWidth * TexelBytes &&
      Layout.Pitch % TexelBytes == 0)
    Layout.PhysicalWidth = Layout.Pitch / TexelBytes;
  if (Layout.Pitch != Layout.PhysicalWidth * TexelBytes * Samples)
    return E_NOTIMPL;
  Value.TargetSamples = Samples;
  Value.ByteOffset = Info.Offset;
  Value.ByteSize = UINT64(Layout.Pitch) * Layout.PhysicalHeight;
  Value.Stride = Layout.Pitch;
  Value.TargetWidth = Layout.PhysicalWidth;
  Value.TargetHeight = Layout.PhysicalHeight;
  return S_OK;
}

void APIENTRY createDSV(D3D12DDI_HDEVICE Device,
                        const D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW *Desc,
                        D3D12DDI_CPU_DESCRIPTOR_HANDLE Destination) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Desc) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  DescriptorSlot Value;
  HRESULT Result = depthStencilSlot(Owner, *Desc, Value);
  if (FAILED(Result)) {
    std::fprintf(stderr,
                 "FeMe depth-stencil view rejected: format=%u dimension=%u "
                 "result=0x%08lx\n",
                 Desc->Format, Desc->ResourceDimension,
                 static_cast<unsigned long>(Result));
    reportError(Device, Result);
    return;
  }
  DescriptorAccess Access;
  auto *Slot = descriptorRange(Owner, Destination.ptr, 1, false,
                               D3D12DDI_DESCRIPTOR_HEAP_TYPE_DSV);
  if (!Slot) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  *Slot = Value;
}

void APIENTRY
copyDescriptors(D3D12DDI_HDEVICE Device, UINT DestinationCount,
                const D3D12DDI_CPU_DESCRIPTOR_HANDLE *Destinations,
                const UINT *DestinationSizes, UINT SourceCount,
                const D3D12DDI_CPU_DESCRIPTOR_HANDLE *Sources,
                const UINT *SourceSizes, D3D12DDI_DESCRIPTOR_HEAP_TYPE Type) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner ||
      (Type != D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
       Type != D3D12DDI_DESCRIPTOR_HEAP_TYPE_SAMPLER &&
       Type != D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV &&
       Type != D3D12DDI_DESCRIPTOR_HEAP_TYPE_DSV) ||
      (DestinationCount && !Destinations) || (SourceCount && !Sources)) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  DescriptorAccess Access;
  UINT64 DestinationTotal = 0, SourceTotal = 0;
  for (UINT I = 0; I < DestinationCount; ++I) {
    UINT Count = DestinationSizes ? DestinationSizes[I] : 1;
    if (!descriptorRange(Owner, Destinations[I].ptr, Count, false, Type)) {
      reportError(Device, E_INVALIDARG);
      return;
    }
    DestinationTotal += Count;
  }
  for (UINT I = 0; I < SourceCount; ++I) {
    UINT Count = SourceSizes ? SourceSizes[I] : 1;
    if (!descriptorRange(Owner, Sources[I].ptr, Count, true, Type)) {
      reportError(Device, E_INVALIDARG);
      return;
    }
    SourceTotal += Count;
  }
  if (DestinationTotal != SourceTotal ||
      SourceTotal >
          std::numeric_limits<SIZE_T>::max() / sizeof(DescriptorSlot)) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  // The binding contract forbids overlapping source and destination ranges.
  // Keep the registry lock across validation and copying so ranges stay live.
  UINT SourceIndex = 0, DestinationIndex = 0;
  UINT SourceLeft = 0, DestinationLeft = 0;
  const DescriptorSlot *Source = nullptr;
  DescriptorSlot *Destination = nullptr;
  for (UINT64 Remaining = SourceTotal; Remaining;) {
    while (!SourceLeft) {
      UINT I = SourceIndex++;
      SourceLeft = SourceSizes ? SourceSizes[I] : 1;
      if (SourceLeft)
        Source = descriptorRange(Owner, Sources[I].ptr, SourceLeft, true, Type);
    }
    while (!DestinationLeft) {
      UINT I = DestinationIndex++;
      DestinationLeft = DestinationSizes ? DestinationSizes[I] : 1;
      if (DestinationLeft)
        Destination = descriptorRange(Owner, Destinations[I].ptr,
                                      DestinationLeft, false, Type);
    }
    UINT Count = std::min(SourceLeft, DestinationLeft);
    std::memmove(Destination, Source, SIZE_T(Count) * sizeof(DescriptorSlot));
    Source += Count;
    Destination += Count;
    SourceLeft -= Count;
    DestinationLeft -= Count;
    Remaining -= Count;
  }
}

void APIENTRY copyDescriptorsSimple(D3D12DDI_HDEVICE Device, UINT Count,
                                    D3D12DDI_CPU_DESCRIPTOR_HANDLE Destination,
                                    D3D12DDI_CPU_DESCRIPTOR_HANDLE Source,
                                    D3D12DDI_DESCRIPTOR_HEAP_TYPE Type) {
  copyDescriptors(Device, 1, &Destination, &Count, 1, &Source, &Count, Type);
}

UINT APIENTRY descriptorSize(D3D12DDI_HDEVICE Device,
                             D3D12DDI_DESCRIPTOR_HEAP_TYPE Type) {
  if (Type < D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
      Type >= D3D12DDI_DESCRIPTOR_HEAP_TYPE_NUM_TYPES) {
    reportError(Device, E_INVALIDARG);
    return 0;
  }
  return sizeof(DescriptorSlot);
}

struct PipelineObject {
  PipelineObject *Next;
  feme::probe::WarpDeviceState *Owner;
  void *Compiled;
  bool Compute;
  UINT64 ThreadsPerGroup;
  bool Graphics = false;
  bool StreamOutput = false;
  bool Mesh = false;
  feme::probe::WarpMemoryReservation Charge{};
  // The depth bias and strip cut that binding the pipeline sets.
  float DepthBias[3] = {};
  UINT StripCut = 0;
};

PipelineObject *Pipelines = nullptr;

void releaseCompiledPipeline(void *Compiled, bool Compute, bool Graphics) {
  if (Compute)
    FeMeWarpDestroyComputePipeline(Compiled);
  else if (Graphics)
    FeMeWarpDestroyGraphicsPipeline(Compiled);
  else
    FeMeWarpDestroyVertexPipeline(Compiled);
}

/// The vertex plus pixel half of a conventional pipeline request.
struct GraphicsPipelineRequest {
  void *Pixel = nullptr;
  bool Graphics = false;
  bool Mesh = false;
  bool VertexOnly = false, HasLayout = false;
  FeMeWarpGraphicsPipelineDesc Desc;
  std::array<FeMeWarpInputElement, FeMeWarpMaxInputElements> Elements{};
};

/// One compiled stage of a pipeline: a shader object's or a state object
/// export's code.
struct PipelineShader {
  void *Compiled = nullptr;
  UINT Stage = 0;
  void *PatchConstant = nullptr;
  UINT64 ThreadsPerGroup = 0;
  explicit operator bool() const { return Compiled != nullptr; }
};

/// What a pipeline is built from: CreatePipelineState's arguments with their
/// handles resolved, or a generic program's exports and subobjects.
struct PipelineInputs {
  UINT NodeMask = 1;
  UINT Flags = 0;
  DXGI_FORMAT DSVFormat = DXGI_FORMAT_UNKNOWN;
  DXGI_SAMPLE_DESC SampleDesc{1, 0};
  UINT SampleMask = UINT_MAX;
  D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE Topology =
      D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED;
  UINT NumRenderTargets = 0;
  DXGI_FORMAT RTVFormats[8] = {};
  UINT StripCut = 0;
  D3D12DDI_VIEW_INSTANCING_DESC Views{};
  // Without a root signature the stages' bindings are not validated.
  const RootSignature *Root = nullptr;
  PipelineShader Compute, Vertex, Pixel, Hull, Domain, Geometry, Mesh,
      Amplification;
  const ShaderStreamOutput *StreamOutput = nullptr;
  const D3D12DDI_RASTERIZER_DESC_0102 *Raster = nullptr;
  const D3D12DDI_DEPTH_STENCIL_DESC_0095 *Depth = nullptr;
  bool HasBlend = false;
  D3D12DDI_BLEND_DESC Blend{};
  const ElementLayoutState *Layout = nullptr;
  bool LayoutMissing = false;
  // A handle that names no object, reported after the description's own
  // checks.
  HRESULT ResolveError = S_OK;
};

// The rasterizer state of a pipeline or generic program.
HRESULT rasterizerState(const D3D12DDI_RASTERIZER_DESC_0102 &Raster,
                        FeMeWarpVertexPipelineDesc &Desc) {
  if (Raster.ConservativeRasterizationMode !=
          D3D12DDI_CONSERVATIVE_RASTERIZATION_MODE_OFF &&
      Raster.ConservativeRasterizationMode !=
          D3D12DDI_CONSERVATIVE_RASTERIZATION_MODE_ON)
    return E_INVALIDARG;
  switch (Raster.CullMode) {
  case D3D12DDI_CULL_MODE_NONE:
    Desc.Cull = 0;
    break;
  case D3D12DDI_CULL_MODE_FRONT:
    Desc.Cull = 1;
    break;
  case D3D12DDI_CULL_MODE_BACK:
    Desc.Cull = 2;
    break;
  default:
    return E_INVALIDARG;
  }
  if (Raster.FillMode != D3D12DDI_FILL_MODE_WIREFRAME &&
      Raster.FillMode != D3D12DDI_FILL_MODE_SOLID)
    return E_INVALIDARG;
  Desc.Wireframe = Raster.FillMode == D3D12DDI_FILL_MODE_WIREFRAME;
  Desc.FrontCounterClockwise = Raster.FrontCounterClockwise != FALSE;
  Desc.DepthClamp = Raster.DepthClipEnable == FALSE;
  // Wide quadrilateral lines are the legacy multisample-enabled lines.
  switch (Raster.LineRasterizationMode) {
  case D3D12DDI_LINE_RASTERIZATION_MODE_ALIASED:
    Desc.LineMode = 0;
    break;
  case D3D12DDI_LINE_RASTERIZATION_MODE_ALPHA_ANTIALIASED:
    Desc.LineMode = 1;
    break;
  case D3D12DDI_LINE_RASTERIZATION_MODE_QUADRILATERAL_WIDE:
    Desc.LineMode = 2;
    break;
  case D3D12DDI_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW:
    Desc.LineMode = 3;
    break;
  default:
    return E_INVALIDARG;
  }
  if (!isOneOf(Raster.ForcedSampleCount, {0u, 1u, 2u, 4u, 8u, 16u}))
    return E_INVALIDARG;
  Desc.ForcedSampleCount = Raster.ForcedSampleCount;
  Desc.Conservative = Raster.ConservativeRasterizationMode ==
                      D3D12DDI_CONSERVATIVE_RASTERIZATION_MODE_ON;
  return S_OK;
}

// The targets' formats and blend state; without independent blending every
// target uses the first target's state. Blend is a D3D12DDI_BLEND_DESC or
// its _0010 extension.
template <typename BlendDesc>
void blendTargets(const BlendDesc &Blend, UINT Count,
                  const DXGI_FORMAT *Formats,
                  FeMeWarpGraphicsPipelineDesc &Desc) {
  for (UINT I = 0; I < Count; ++I) {
    const auto &Source =
        Blend.RenderTarget[Blend.IndependentBlendEnable ? I : 0];
    auto &Out = Desc.Blend[I];
    Desc.RenderTargetFormats[I] = Formats[I];
    Out.BlendEnable = Source.BlendEnable != FALSE;
    Out.SrcBlend = Source.SrcBlend;
    Out.DestBlend = Source.DestBlend;
    Out.BlendOp = Source.BlendOp;
    Out.SrcBlendAlpha = Source.SrcBlendAlpha;
    Out.DestBlendAlpha = Source.DestBlendAlpha;
    Out.BlendOpAlpha = Source.BlendOpAlpha;
    Out.LogicOpEnable = Source.LogicOpEnable != FALSE;
    Out.LogicOp = Source.LogicOp;
    Out.WriteMask = Source.RenderTargetWriteMask & 0xf;
  }
  Desc.AlphaToCoverage = Blend.AlphaToCoverageEnable != FALSE;
}

// The depth-stencil state and depth bias with a depth-stencil target.
void depthStencilState(const D3D12DDI_DEPTH_STENCIL_DESC_0095 &State,
                       const D3D12DDI_RASTERIZER_DESC_0102 &Raster,
                       DXGI_FORMAT Format, FeMeWarpGraphicsPipelineDesc &Out) {
  Out.DepthStencilFormat = Format;
  Out.DepthEnable = State.DepthEnable != FALSE;
  Out.DepthWrite =
      State.DepthWriteMask == D3D12DDI_DEPTH_WRITE_MASK_ALL ? 1 : 0;
  Out.DepthFunc = State.DepthFunc;
  Out.DepthBoundsTestEnable = State.DepthBoundsTestEnable != FALSE;
  Out.StencilEnable = State.StencilEnable != FALSE;
  Out.StencilReadMask = State.FrontFaceStencilReadMask;
  Out.StencilWriteMask = State.FrontFaceStencilWriteMask;
  Out.BackStencilReadMask = State.BackFaceStencilReadMask;
  Out.BackStencilWriteMask = State.BackFaceStencilWriteMask;
  // A disabled face keeps its stencil value and always passes.
  auto Face = [&](BOOL Enable, const D3D12DDI_DEPTH_STENCILOP_DESC &Op) {
    FeMeWarpStencilFace Result;
    if (Enable)
      Result = {static_cast<std::uint32_t>(Op.StencilFailOp),
                static_cast<std::uint32_t>(Op.StencilDepthFailOp),
                static_cast<std::uint32_t>(Op.StencilPassOp),
                static_cast<std::uint32_t>(Op.StencilFunc)};
    return Result;
  };
  Out.FrontFace = Face(State.FrontEnable, State.FrontFace);
  Out.BackFace = Face(State.BackEnable, State.BackFace);
  Out.DepthBias = Raster.DepthBias;
  Out.DepthBiasClamp = Raster.DepthBiasClamp;
  Out.SlopeScaledDepthBias = Raster.SlopeScaledDepthBias;
}

// D3D12DDI_PIPELINE_STATE_FLAG_RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS
// (preview DDI headers only): inline ray queries of shaders below SM 6.9
// honor opacity micromaps. Stock bakes it into every stage of the pipeline;
// FeMe passes it to the compiler bridge's pipeline objects.
#ifdef FEME_WARP_DDI_0122
constexpr UINT PipelineRayQueryPreSM69Flag =
    D3D12DDI_PIPELINE_STATE_FLAG_RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS_0127;
constexpr UINT StateObjectRayQueryPreSM69Flag =
    D3D12DDI_STATE_OBJECT_FLAG_RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS_0127;
#else
constexpr UINT PipelineRayQueryPreSM69Flag = 0;
constexpr UINT StateObjectRayQueryPreSM69Flag = 0;
#endif

/// The FeMeWarpPipeline* bits of pipeline-state \p Flags.
std::uint32_t bridgePipelineFlags(UINT Flags) {
  return (Flags & PipelineRayQueryPreSM69Flag)
             ? FeMeWarpPipelineRayQueryPreSM69OpacityMicromaps
             : 0;
}

/// The FeMeWarpPipeline* bits of state-object \p Flags; stock treats the
/// state-object flag as the pipeline-state one for every program it links.
std::uint32_t bridgeStateObjectFlags(UINT Flags) {
  return (Flags & StateObjectRayQueryPreSM69Flag)
             ? FeMeWarpPipelineRayQueryPreSM69OpacityMicromaps
             : 0;
}

// Describes a pipeline from its inputs. The caller holds the locks that keep
// the inputs alive (ShaderLock, the root signature and immutable state
// locks for CreatePipelineState) through validation and pipeline creation.
HRESULT pipelineDesc(const PipelineInputs &In, FeMeWarpVertexPipelineDesc &Desc,
                     PipelineShader &Stage, bool &Compute,
                     GraphicsPipelineRequest *Graphics = nullptr) {
  if (In.NodeMask != 1 || In.NumRenderTargets > FeMeWarpMaxRenderTargets)
    return E_INVALIDARG;
  std::fprintf(stderr,
               "FeMe WARP pipeline: targets=%u depth=%u samples=%u quality=%u "
               "topology=%u views=%u\n",
               In.NumRenderTargets, In.DSVFormat, In.SampleDesc.Count,
               In.SampleDesc.Quality, In.Topology, In.Views.ViewInstanceCount);
  // Like stock, the dynamic depth bias and strip cut need no flag: binding a
  // pipeline sets both and the list's setters override them either way.
  constexpr UINT KnownFlags =
      D3D12DDI_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS |
      D3D12DDI_PIPELINE_STATE_FLAG_DYNAMIC_INDEX_BUFFER_STRIP_CUT |
      PipelineRayQueryPreSM69Flag;
  if (In.Flags & ~KnownFlags)
    return E_INVALIDARG;
  if (In.DSVFormat != DXGI_FORMAT_UNKNOWN && !depthStencilFormat(In.DSVFormat))
    return E_NOTIMPL;
  const auto &Views = In.Views;
  if (Views.ViewInstanceCount > 4 ||
      (Views.ViewInstanceCount && !Views.pViewInstanceLocations))
    return E_INVALIDARG;
  // WARP's one quality level per count, or a standard or center pattern.
  if (!isOneOf(In.SampleDesc.Count, {1u, 2u, 4u, 8u, 16u}) ||
      (In.SampleDesc.Quality &&
       In.SampleDesc.Quality != feme::probe::WarpStandardSamplePattern &&
       In.SampleDesc.Quality != feme::probe::WarpCenterSamplePattern))
    return E_INVALIDARG;
  if (FAILED(In.ResolveError))
    return In.ResolveError;
  const auto &Vertex = In.Vertex, &Pixel = In.Pixel, &Hull = In.Hull,
             &Domain = In.Domain, &Geometry = In.Geometry, &Mesh = In.Mesh,
             &Amplification = In.Amplification;
  const ShaderStreamOutput *StreamOutput = In.StreamOutput;
  bool OtherGraphics = Hull || Domain;
  if ((Hull && (Hull.Stage != 1 || !Hull.PatchConstant)) ||
      (Domain && Domain.Stage != 2) || bool(Hull) != bool(Domain))
    return E_INVALIDARG;
  // A mesh pipeline replaces the vertex stage with an optional amplification
  // stage and a mesh stage.
  if ((Mesh && Mesh.Stage != 7) ||
      (Amplification && (Amplification.Stage != 6 || !Mesh)))
    return E_INVALIDARG;
  if (In.Compute) {
    if (In.Compute.Stage != 5 || OtherGraphics || Pixel || Geometry ||
        StreamOutput || Vertex || Mesh)
      return E_INVALIDARG;
    Stage = In.Compute;
    Compute = true;
    if (!In.Root)
      return S_OK;
    auto View = rootView(*In.Root);
    return FeMeWarpValidateNormalizedComputeRoot(Stage.Compiled, &View);
  }
  // A pipeline without attachments or a pixel stage is vertex-only; one with
  // a pixel stage but no attachments renders only through UAVs.
  // Depth-stencil-only pipelines may omit the pixel stage. Like stock, render
  // targets without a pixel stage are accepted and never written.
  bool HasDepth = In.DSVFormat != DXGI_FORMAT_UNKNOWN;
  UINT TargetCount = Pixel ? In.NumRenderTargets : 0;
  const auto *Layout = In.Layout;
  if (Mesh ? Vertex || Geometry || StreamOutput || OtherGraphics
           : !Vertex || Vertex.Stage != 0)
    return E_INVALIDARG;
  if (!In.Raster || !In.Depth || !In.HasBlend || In.LayoutMissing ||
      (Pixel && Pixel.Stage != 4))
    return E_INVALIDARG;
  // Depth and stencil state and bias only matter with a depth-stencil target;
  // like stock, a pipeline without one accepts and ignores them.
  // A mesh pipeline's topology comes from the mesh shader.
  switch (Mesh ? D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE : In.Topology) {
  case D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_POINT:
    Desc.Topology = 0;
    break;
  case D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_LINE:
    Desc.Topology = 1;
    break;
  case D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE:
    Desc.Topology = 2;
    break;
  case D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_PATCH:
    if (!Hull)
      return E_INVALIDARG;
    break;
  default:
    return E_NOTIMPL;
  }
  if (Hull && In.Topology != D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_PATCH)
    return E_INVALIDARG;
  if (HRESULT Result = rasterizerState(*In.Raster, Desc); FAILED(Result))
    return Result;
  Desc.SampleMask = In.SampleMask;
  Desc.SampleCount = In.SampleDesc.Count;
  Desc.CenterPattern =
      In.SampleDesc.Quality == feme::probe::WarpCenterSamplePattern;
  Stage = Mesh ? Mesh : Vertex;
  // Each stage must find its bindings among the parameters visible to it.
  if (In.Root) {
    auto View = rootView(*In.Root);
    for (void *Shader :
         {Stage.Compiled, Geometry.Compiled, Pixel.Compiled, Hull.Compiled,
          Hull.PatchConstant, Domain.Compiled, Amplification.Compiled})
      if (Shader)
        if (HRESULT Result =
                FeMeWarpValidateNormalizedComputeRoot(Shader, &View);
            FAILED(Result))
          return Result;
  }
  // A vertex-only pipeline draws as a graphics pipeline that rasterizes
  // nothing: stock counts its input assembly and vertex invocations but
  // never clips. One without an input layout keeps the vertex-only
  // pipeline object if the graphics runtime cannot build it.
  bool VertexOnly =
      !Pixel && !HasDepth && !Geometry && !StreamOutput && !Hull && !Mesh;
  for (UINT I = 0; I < TargetCount; ++I)
    if (In.RTVFormats[I] != DXGI_FORMAT_UNKNOWN &&
        !renderTargetFormat(In.RTVFormats[I]))
      return E_NOTIMPL;
  if (Graphics) {
    Graphics->Pixel = Pixel.Compiled;
    Graphics->Graphics = true;
    Graphics->Desc.Raster = Desc;
    Graphics->Desc.GeometryShader = Geometry.Compiled;
    if (Mesh) {
      Graphics->Mesh = true;
      Graphics->Desc.MeshShader = Mesh.Compiled;
      Graphics->Desc.AmplificationShader = Amplification.Compiled;
    }
    if (Hull) {
      Graphics->Desc.HullShader = Hull.Compiled;
      Graphics->Desc.HullPatchConstantShader = Hull.PatchConstant;
      Graphics->Desc.DomainShader = Domain.Compiled;
    }
    if (StreamOutput) {
      Graphics->Desc.StreamOutputEntryCount = StreamOutput->Count;
      Graphics->Desc.StreamOutputEntries = StreamOutput->Entries.data();
      for (UINT I = 0; I < 4; ++I)
        Graphics->Desc.StreamOutputStrides[I] = StreamOutput->Strides[I];
      Graphics->Desc.RasterizedStream = StreamOutput->RasterizedStream;
    }
    if (VertexOnly) {
      Graphics->Desc.RasterizedStream = FeMeWarpNoRasterizedStream;
      Graphics->VertexOnly = true;
      Graphics->HasLayout = Layout && Layout->Count;
    }
    blendTargets(In.Blend, TargetCount, In.RTVFormats, Graphics->Desc);
    Graphics->Desc.StripCut = In.StripCut;
    Graphics->Desc.ViewInstanceCount = Views.ViewInstanceCount;
    for (UINT I = 0; I < Views.ViewInstanceCount; ++I) {
      const auto &Location = Views.pViewInstanceLocations[I];
      Graphics->Desc.ViewInstanceLocations[I][0] = Location.ViewportArrayIndex;
      Graphics->Desc.ViewInstanceLocations[I][1] =
          Location.RenderTargetArrayIndex;
    }
    Graphics->Desc.ViewInstanceMasking =
        (Views.Flags &
         D3D12DDI_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING) != 0;

    // A mesh pipeline has no input assembler.
    if (Mesh)
      Layout = nullptr;
    Graphics->Desc.ElementCount = Layout ? Layout->Count : 0;
    if (Layout)
      Graphics->Elements = Layout->Elements;
    Graphics->Desc.Elements = Graphics->Elements.data();
    if (HasDepth)
      depthStencilState(*In.Depth, *In.Raster, In.DSVFormat, Graphics->Desc);
  }
  return S_OK;
}

PipelineShader pipelineShader(const ShaderObject *Shader) {
  PipelineShader Out;
  if (Shader && Shader->Compiled) {
    Out.Compiled = Shader->Compiled;
    Out.Stage = Shader->Info.Stage;
    Out.PatchConstant = Shader->PatchConstant;
    Out.ThreadsPerGroup = UINT64(Shader->Info.GroupSize[0]) *
                          Shader->Info.GroupSize[1] * Shader->Info.GroupSize[2];
  }
  return Out;
}

// Resolves CreatePipelineState's handles into pipeline inputs and passes
// them to Use while the objects they name stay locked.
template <typename Function>
HRESULT withPipelineInputs(feme::probe::WarpDeviceState &Owner,
                           const D3D12DDIARG_CREATE_PIPELINE_STATE_0099 *Args,
                           Function &&Use) {
  if (!Args)
    return E_INVALIDARG;
  if (HRESULT Result = validateLibraryReference(&Owner, Args->LibraryReference);
      FAILED(Result))
    return Result;
  PipelineInputs In;
  In.NodeMask = Args->NodeMask;
  In.Flags = static_cast<UINT>(Args->Flags);
  In.DSVFormat = Args->DSVFormat;
  In.SampleDesc = Args->SampleDesc;
  In.SampleMask = Args->SampleMask;
  In.Topology = Args->PrimitiveTopologyType;
  In.NumRenderTargets = Args->NumRenderTargets;
  std::copy(std::begin(Args->RTVFormats), std::end(Args->RTVFormats),
            In.RTVFormats);
  In.StripCut = Args->IBStripCutValue;
  In.Views = Args->ViewInstancingDesc;
  RegistryReadAccess ShaderAccess(ShaderLock);
  RegistryReadAccess RootAccess(Owner.RootSignatureLock);
  In.Root = findRoot(Owner, Args->hRootSignature);
  if (!In.Root)
    In.ResolveError = E_INVALIDARG;
  auto Find = [&](D3D12DDI_HSHADER Handle) {
    const auto *Shader = findOwnedShader(Owner, Handle);
    if (Handle.pDrvPrivate && !Shader)
      In.ResolveError = E_INVALIDARG;
    return Shader;
  };
  In.Compute = pipelineShader(Find(Args->hComputeShader));
  In.Vertex = pipelineShader(Find(Args->hVertexShader));
  In.Pixel = pipelineShader(Find(Args->hPixelShader));
  In.Hull = pipelineShader(Find(Args->hHullShader));
  In.Domain = pipelineShader(Find(Args->hDomainShader));
  // A vertex shader created with a stream-output declaration stands in for
  // the geometry stage; it only contributes that declaration.
  if (const auto *Geometry = Find(Args->hGeometryShader)) {
    In.StreamOutput = Geometry->StreamOutput.get();
    if (Geometry->Info.Stage == 3)
      In.Geometry = pipelineShader(Geometry);
  }
  const auto *Mesh = Find(Args->hMeshShader);
  const auto *Amplification = Find(Args->hAmplificationShader);
  if ((Mesh && !Mesh->Compiled) || (Amplification && !Amplification->Compiled))
    In.ResolveError = E_INVALIDARG;
  In.Mesh = pipelineShader(Mesh);
  In.Amplification = pipelineShader(Amplification);
  RegistryReadAccess ImmutableAccess(ImmutableStateLock);
  if (const auto *Raster = RasterState::find(&Owner, Args->hRasterizerState))
    In.Raster = &Raster->Desc;
  if (const auto *Depth = DepthState::find(&Owner, Args->hDepthStencilState))
    In.Depth = &Depth->Desc;
  if (const auto *Blend = BlendState::find(&Owner, Args->hBlendState)) {
    In.HasBlend = true;
    In.Blend.AlphaToCoverageEnable = Blend->Desc.AlphaToCoverageEnable;
    In.Blend.IndependentBlendEnable = Blend->Desc.IndependentBlendEnable;
    std::copy(std::begin(Blend->Desc.RenderTarget),
              std::end(Blend->Desc.RenderTarget), In.Blend.RenderTarget);
  }
  In.Layout = ElementLayoutState::find(&Owner, Args->hElementLayout);
  In.LayoutMissing = Args->hElementLayout.pDrvPrivate && !In.Layout;
  return Use(In);
}

SIZE_T APIENTRY
pipelineSize(D3D12DDI_HDEVICE Device,
             const D3D12DDIARG_CREATE_PIPELINE_STATE_0099 *Args) {
  HRESULT Result = E_INVALIDARG;
  if (auto *Owner =
          static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate))
    Result = withPipelineInputs(*Owner, Args, [](const PipelineInputs &In) {
      FeMeWarpVertexPipelineDesc Desc;
      PipelineShader Stage;
      bool Compute = false;
      return pipelineDesc(In, Desc, Stage, Compute);
    });
  if (FAILED(Result)) {
    LastUnsupported.store("pfnCalcPrivatePipelineStateSize");
    reportError(Device, Result);
    return 0;
  }
  return sizeof(PipelineObject);
}

/// A compiled pipeline and the state that binding it sets.
struct PipelineBinding {
  void *Compiled = nullptr;
  bool Compute = false, Graphics = false, StreamOutput = false, Mesh = false;
  UINT64 ThreadsPerGroup = 0;
  float DepthBias[3] = {};
  UINT StripCut = 0;
};

// Builds a pipeline from its inputs, reserving Charge (if any) once they
// validate.
HRESULT buildPipeline(const PipelineInputs &In, std::uint32_t BridgeFlags,
                      PipelineBinding &Out,
                      feme::probe::WarpMemoryReservation *Charge = nullptr) {
  FeMeWarpVertexPipelineDesc Desc;
  GraphicsPipelineRequest Request;
  PipelineShader Stage;
  bool Compute = false;
  HRESULT Result = pipelineDesc(In, Desc, Stage, Compute, &Request);
  if (FAILED(Result))
    return Result;
  bool Graphics = Request.Graphics;
  Request.Desc.Flags = BridgeFlags;
  if (Charge) {
    Result = Charge->reserve(sizeof(PipelineObject));
    if (FAILED(Result))
      return Result;
  }
  void *Compiled = nullptr;
  Result = Compute ? FeMeWarpCreateComputePipelineWithFlags(
                         Stage.Compiled, BridgeFlags, &Compiled)
           : Graphics
               ? FeMeWarpCreateGraphicsPipeline(
                     Request.Mesh ? nullptr : Stage.Compiled, Request.Pixel,
                     &Request.Desc, &Compiled)
               : FeMeWarpCreateVertexPipeline(Stage.Compiled, &Desc, &Compiled);
  if (FAILED(Result) && Request.VertexOnly && !Request.HasLayout) {
    Graphics = false;
    Result = FeMeWarpCreateVertexPipeline(Stage.Compiled, &Desc, &Compiled);
  }
  if (FAILED(Result))
    return Result;
  Out.Compiled = Compiled;
  Out.Compute = Compute;
  Out.Graphics = Graphics;
  Out.Mesh = Request.Mesh;
  Out.StreamOutput = Request.Desc.StreamOutputEntryCount != 0;
  Out.DepthBias[0] = Request.Desc.DepthBias;
  Out.DepthBias[1] = Request.Desc.DepthBiasClamp;
  Out.DepthBias[2] = Request.Desc.SlopeScaledDepthBias;
  Out.StripCut = Request.Desc.StripCut;
  if (Compute)
    Out.ThreadsPerGroup = Stage.ThreadsPerGroup;
  return S_OK;
}

HRESULT APIENTRY createPipeline(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATE_PIPELINE_STATE_0099 *Args,
    D3D12DDI_HPIPELINESTATE Pipeline, D3D12DDI_HRTPIPELINESTATE) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Pipeline.pDrvPrivate)
    return E_INVALIDARG;
  if (HRESULT Result = Owner->QueueRemovalResult.load(); FAILED(Result))
    return Result;
  {
    CommandObjectAccess Access;
    if (*findCommandObject(Pipelines, Pipeline.pDrvPrivate))
      return E_INVALIDARG;
  }
  feme::probe::WarpMemoryReservation Charge;
  PipelineBinding Binding;
  HRESULT Result =
      withPipelineInputs(*Owner, Args, [&](const PipelineInputs &In) {
        return buildPipeline(In, bridgePipelineFlags(In.Flags), Binding,
                             &Charge);
      });
  if (FAILED(Result))
    return Result;
  CommandObjectAccess Access;
  if (*findCommandObject(Pipelines, Pipeline.pDrvPrivate)) {
    Access.unlock();
    releaseCompiledPipeline(Binding.Compiled, Binding.Compute,
                            Binding.Graphics);
    return E_INVALIDARG;
  }
  Pipelines = new (Pipeline.pDrvPrivate) PipelineObject{Pipelines,
                                                        Owner,
                                                        Binding.Compiled,
                                                        Binding.Compute,
                                                        Binding.ThreadsPerGroup,
                                                        Binding.Graphics,
                                                        Binding.StreamOutput,
                                                        Binding.Mesh};
  Pipelines->Charge.swap(Charge);
  std::copy(std::begin(Binding.DepthBias), std::end(Binding.DepthBias),
            Pipelines->DepthBias);
  Pipelines->StripCut = Binding.StripCut;
  ++Owner->LivePipelines;
  ++PipelinesCreated;
  return S_OK;
}

void APIENTRY destroyPipeline(D3D12DDI_HDEVICE Device,
                              D3D12DDI_HPIPELINESTATE Pipeline) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  CommandObjectAccess Access;
  auto **Entry = findCommandObject(Pipelines, Pipeline.pDrvPrivate);
  auto *State = *Entry;
  if (!Owner || !State || State->Owner != Owner) {
    Access.unlock();
    reportError(Device, E_INVALIDARG);
    return;
  }
  *Entry = State->Next;
  void *Compiled = State->Compiled;
  bool Compute = State->Compute;
  bool Graphics = State->Graphics;
  State->~PipelineObject();
  --Owner->LivePipelines;
  ++PipelinesDestroyed;
  Access.unlock();
  releaseCompiledPipeline(Compiled, Compute, Graphics);
}

// DXR state objects (experimental ray tracing gate). A collection or ray
// tracing pipeline owns its compiled library exports and hit groups; a
// pipeline also links them into a runtime ray pipeline for DispatchRays.

// Compiles one DXIL program (a shader or a library export by ordinal). A
// library's Count may include the other libraries that it links with.
HRESULT compileDXILProgram(const UINT *Words, UINT Phase, void **Compiled,
                           FeMeWarpCompiledShaderInfo &Info, UINT Count = 0) {
  *Compiled = nullptr;
  if (!Words || Words[1] < 2)
    return E_INVALIDARG;
  if (!Count)
    Count = Words[1];
  Info.Memory = &feme::probe::getWarpCompilerMemoryCallbacks();
  Info.Phase = Phase;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER_SERVICE
  feme::probe::WarpMemoryReservation PathCharge;
  FeMeWarpBindingStorage<wchar_t> WorkerPath;
  constexpr UINT PathCapacity = 32768;
  HRESULT Result = S_OK;
  if (!WorkerPath.allocate(PathCapacity, [&](SIZE_T Bytes) {
        Result = PathCharge.reserve(Bytes);
        return SUCCEEDED(Result);
      }))
    return FAILED(Result) ? Result : E_OUTOFMEMORY;
  Result = FeMeWarpGetCompilerWorkerPath(WorkerPath.data(), PathCapacity);
  if (FAILED(Result))
    return Result;
  FeMeWarpCompilerRequest Request;
  Request.Words = Words;
  Request.Count = Count;
  Request.Flags = FeMeWarpCompilerInputDXIL;
  Request.WorkerPath = WorkerPath.data();
  Request.Transfer = feme::probe::transferWarpMemory;
  return HRESULT(FeMeWarpCompileShaderWorker(&Request, Compiled, &Info));
#else
  return HRESULT(FeMeWarpCompileDXILProgram(Words, Count, Compiled, &Info));
#endif
}

constexpr UINT RayStageRayGeneration = 9, RayStageIntersection = 10,
               RayStageAnyHit = 11, RayStageClosestHit = 12, RayStageMiss = 13,
               RayStageCallable = 14;

struct RayExportCode {
  void *Compiled = nullptr;
  UINT Stage = 0;
  // A hull shader's patch-constant function, compiled as its own phase.
  void *PatchConstant = nullptr;
  UINT64 ThreadsPerGroup = 0;
  RayExportCode() = default;
  RayExportCode(const RayExportCode &) = delete;
  RayExportCode &operator=(const RayExportCode &) = delete;
  ~RayExportCode() {
    if (Compiled)
      FeMeWarpDestroyCompiledShader(Compiled);
    if (PatchConstant)
      FeMeWarpDestroyCompiledShader(PatchConstant);
  }
};

using RayIdentifier = std::array<UINT8, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES>;

// Identifiers name a shader or hit group wherever it is included, so a
// collection's exports keep theirs in every pipeline and child built on it.
std::atomic<UINT64> NextRayIdentifier{1};

RayIdentifier newRayIdentifier() {
  RayIdentifier Identifier{};
  UINT64 Key = NextRayIdentifier.fetch_add(1);
  std::memcpy(Identifier.data(), &Key, sizeof(Key));
  std::memcpy(Identifier.data() + sizeof(Key), "FeMe", 4);
  return Identifier;
}

UINT64 rayIdentifierKey(const RayIdentifier &Identifier) {
  UINT64 Key;
  std::memcpy(&Key, Identifier.data(), sizeof(Key));
  return Key;
}

// A snapshot of the local root signature associated with a shader export:
// its parameters and where each argument sits after a record's identifier.
struct RayLocalRoot {
  UINT Count = 0;
  std::array<BufferRootParameter, MaxRootParameters> Parameters{};
  std::array<UINT, MaxRootParameters> RecordOffsets{};
  UINT RecordSize = 0;
  std::vector<BufferTableRange> Ranges;
  std::vector<StaticSamplerState> StaticSamplers;
};

// Ray generation, miss, callable and hit group identifier keys whose
// records carry local root arguments.
using RayLocalRoots =
    std::vector<std::pair<UINT64, std::shared_ptr<const RayLocalRoot>>>;

struct StateObjectShader {
  std::wstring Name;
  std::shared_ptr<RayExportCode> Code;
  RayIdentifier Identifier{};
  std::shared_ptr<const RayLocalRoot> LocalRoot;
};

struct StateObjectHitGroup {
  std::wstring Name;
  UINT Type = 0;
  // Closest-hit, any-hit and intersection imports; empty when absent.
  std::array<std::wstring, 3> Imports;
  // The imports' code once resolved, which an importer of just this group
  // keeps even when it does not import the shaders themselves.
  std::array<std::shared_ptr<RayExportCode>, 3> Code;
  RayIdentifier Identifier{};
  std::shared_ptr<const RayLocalRoot> LocalRoot;
};

// A WORK_GRAPH program of an EXECUTABLE state object: its linked runtime
// graph, the node, record size and node ID of each entrypoint and the nodes
// that take local root arguments.
struct WorkGraphProgram {
  std::wstring Name;
  UINT64 Key = 0;
  void *Pipeline = nullptr;
  FeMeWarpWorkGraphMemory Memory{};
  UINT NodeCount = 0;
  std::vector<std::pair<UINT, UINT>> Entrypoints;
  std::vector<std::pair<std::wstring, UINT>> EntrypointIDs;
  // DispatchGraph draws mesh nodes with the list's render state.
  bool HasMeshNodes = false;
  struct LocalNode {
    UINT Node = 0;
    UINT TableIndex = 0;
    std::shared_ptr<const RayLocalRoot> Root;
  };
  std::vector<LocalNode> LocalNodes;

  WorkGraphProgram() = default;
  WorkGraphProgram(const WorkGraphProgram &) = delete;
  WorkGraphProgram &operator=(const WorkGraphProgram &) = delete;
  ~WorkGraphProgram() {
    if (Pipeline)
      FeMeWarpDestroyComputePipeline(Pipeline);
  }
};

// A GENERIC_PROGRAM of an EXECUTABLE: its exports and the graphics
// subobjects they draw with, linked into a pipeline that SetProgram binds
// and, for a mesh program, that work graph mesh nodes naming it launch.
struct GenericProgram {
  std::wstring Name;
  UINT64 Key = 0;
  // The mesh export of a mesh program.
  std::wstring MeshExport;
  PipelineBinding Pipeline;

  GenericProgram() = default;
  GenericProgram(const GenericProgram &) = delete;
  GenericProgram &operator=(const GenericProgram &) = delete;
  ~GenericProgram() {
    if (Pipeline.Compiled)
      releaseCompiledPipeline(Pipeline.Compiled, Pipeline.Compute,
                              Pipeline.Graphics);
  }
};

// Program identifiers carry the program's key and FeMe's tag; zeros name no
// program.
constexpr UINT64 WorkGraphIdentifierTag = 0x4645'4d45'5747'0001;
constexpr UINT64 GenericProgramIdentifierTag = 0x4645'4d45'4750'0001;

D3D12DDI_PROGRAM_IDENTIFIER_0108
programIdentifier(const WorkGraphProgram &Program) {
  D3D12DDI_PROGRAM_IDENTIFIER_0108 Identifier{};
  Identifier.OpaqueData[0] = Program.Key;
  Identifier.OpaqueData[1] = WorkGraphIdentifierTag;
  return Identifier;
}

D3D12DDI_PROGRAM_IDENTIFIER_0108
programIdentifier(const GenericProgram &Program) {
  D3D12DDI_PROGRAM_IDENTIFIER_0108 Identifier{};
  Identifier.OpaqueData[0] = Program.Key;
  Identifier.OpaqueData[1] = GenericProgramIdentifierTag;
  return Identifier;
}

struct StateObject {
  StateObject *Next = nullptr;
  feme::probe::WarpDeviceState *Owner = nullptr;
  D3D12DDI_STATE_OBJECT_TYPE Type = D3D12DDI_STATE_OBJECT_TYPE_COLLECTION;
  UINT Flags = 0;
  std::vector<StateObjectShader> Shaders;
  std::vector<StateObjectHitGroup> HitGroups;
  bool HasShaderConfig = false, HasPipelineConfig = false;
  UINT MaxPayloadSize = 0, MaxAttributeSize = 0;
  UINT MaxRecursionDepth = 0, PipelineFlags = 0;
  // The linked runtime ray pipeline of a RAYTRACING_PIPELINE.
  void *Pipeline = nullptr;
  std::shared_ptr<const RayLocalRoots> LocalRoots;
  // The work graphs of an EXECUTABLE.
  std::vector<std::shared_ptr<const WorkGraphProgram>> Programs;
  std::vector<std::shared_ptr<const GenericProgram>> GenericPrograms;
  // Every DXIL library of the object, its collections and its parent; a
  // library links the functions it calls from them.
  std::vector<std::shared_ptr<const std::vector<UINT>>> Libraries;
  std::atomic<UINT> StackSize{0};
  feme::probe::WarpMemoryReservation Charge{};

  ~StateObject() {
    if (Pipeline)
      FeMeWarpDestroyComputePipeline(Pipeline);
  }
};

StateObject *StateObjects = nullptr;

// The caller holds CommandObjectLock.
StateObject *findStateObject(const void *Handle) {
  return Handle ? *findCommandObject(StateObjects, Handle) : nullptr;
}

// The unmangled form of an export name: "\x01?Name@@..." and "?Name@@..."
// name the function Name.
std::wstring unmangledExportName(LPCWSTR Name) {
  std::wstring Result = Name ? Name : L"";
  if (!Result.empty() && Result[0] == L'\x01')
    Result.erase(0, 1);
  if (!Result.empty() && Result[0] == L'?') {
    auto End = Result.find(L'@');
    Result = Result.substr(1, End == std::wstring::npos ? End : End - 1);
  }
  return Result;
}

// Applies an export list: with none every export is kept; otherwise each
// entry keeps the export ExportToRename (or Name) names, renamed to Name.
// Entries that name no shader or hit group are plain functions.
template <typename Entry>
std::vector<Entry> selectExports(const std::vector<Entry> &All, UINT Count,
                                 const D3D12DDI_EXPORT_DESC_0054 *Exports) {
  if (!Count)
    return All;
  std::vector<Entry> Selected;
  std::vector<bool> Used(All.size());
  for (UINT I = 0; I < Count; ++I) {
    auto Source = unmangledExportName(Exports[I].ExportToRename
                                          ? Exports[I].ExportToRename
                                          : Exports[I].Name);
    for (size_t J = 0; J < All.size(); ++J)
      if (All[J].Name == Source) {
        Selected.push_back(All[J]);
        Selected.back().Name = unmangledExportName(Exports[I].Name);
        // Each export of the same code is a distinct shader with its own
        // identifier, and so its own local root signature.
        if (Used[J])
          Selected.back().Identifier = newRayIdentifier();
        Used[J] = true;
      }
  }
  return Selected;
}

HRESULT addLibraryExports(const D3D12DDI_DXIL_LIBRARY_DESC_0054 &Library,
                          const std::vector<UINT> &Self, StateObject &Out) {
  if (!Library.pDXILLibrary || (Library.NumExports && !Library.pExports))
    return E_INVALIDARG;
  auto Threads = [](const FeMeWarpCompiledShaderInfo &Info) {
    return UINT64(Info.GroupSize[0]) * Info.GroupSize[1] * Info.GroupSize[2];
  };
  // A shader that is not a library (as generic programs use) has one export,
  // its entry point, which the export list names. A hull shader's
  // patch-constant function compiles as a second phase.
  if ((Self[0] >> 16) != 6) {
    auto Code = std::make_shared<RayExportCode>();
    FeMeWarpCompiledShaderInfo Info{};
    HRESULT Result = compileDXILProgram(Self.data(), 0, &Code->Compiled, Info,
                                        UINT(Self.size()));
    if (SUCCEEDED(Result) && (Self[0] >> 16) == 3) {
      FeMeWarpCompiledShaderInfo PatchInfo{};
      Result = compileDXILProgram(Self.data(), 1, &Code->PatchConstant,
                                  PatchInfo, UINT(Self.size()));
    }
    if (FAILED(Result)) {
      std::fprintf(stderr,
                   "FeMe WARP state object: shader of kind %u failed to "
                   "compile: 0x%08x\n",
                   Self[0] >> 16, unsigned(Result));
      return Result == DXGI_ERROR_UNSUPPORTED ? E_OUTOFMEMORY : Result;
    }
    Code->Stage = Info.Stage;
    Code->ThreadsPerGroup = Threads(Info);
    if (!Library.NumExports)
      std::fprintf(stderr,
                   "FeMe WARP state object: a shader of kind %u has "
                   "no export name\n",
                   Self[0] >> 16);
    for (UINT I = 0; I < Library.NumExports; ++I) {
      StateObjectShader Shader;
      Shader.Name = unmangledExportName(Library.pExports[I].Name);
      Shader.Code = Code;
      Shader.Identifier = newRayIdentifier();
      Out.Shaders.push_back(std::move(Shader));
    }
    return S_OK;
  }
  // The library, followed by the others it may link with.
  std::vector<UINT> Linked(Self);
  for (const auto &Other : Out.Libraries)
    if (Other.get() != &Self)
      Linked.insert(Linked.end(), Other->begin(), Other->end());
  if (Linked.size() > UINT_MAX)
    return E_OUTOFMEMORY;
  std::vector<StateObjectShader> All;
  // A collection that allows dependencies on external definitions keeps the
  // exports that compile; one that calls a function defined elsewhere has no
  // code, so pipelines cannot resolve it (stock's runtime refuses them).
  bool Deferred =
      Out.Type == D3D12DDI_STATE_OBJECT_TYPE_COLLECTION &&
      (Out.Flags &
       D3D12DDI_STATE_OBJECT_FLAG_ALLOW_LOCAL_DEPENDENCIES_ON_EXTERNAL_DEFINITIONS);
  bool Counted = false;
  UINT Count = 1;
  for (UINT Phase = 0; Phase < Count; ++Phase) {
    auto Code = std::make_shared<RayExportCode>();
    FeMeWarpCompiledShaderInfo Info{};
    HRESULT Result = compileDXILProgram(Linked.data(), Phase, &Code->Compiled,
                                        Info, UINT(Linked.size()));
    if (Deferred && Result == E_FAIL) {
      if (!Counted && Count < 4096)
        Count = Phase + 2;
      continue;
    }
    if (Deferred && !Counted && Phase && Result == E_INVALIDARG)
      break;
    if (FAILED(Result)) {
      std::fprintf(stderr,
                   "FeMe WARP state object: library export %u failed to "
                   "compile: 0x%08x\n",
                   Phase, unsigned(Result));
      return Result == DXGI_ERROR_UNSUPPORTED ? E_OUTOFMEMORY : Result;
    }
    Count = Info.ExportCount;
    Counted = true;
    Code->Stage = Info.Stage;
    Code->ThreadsPerGroup = Threads(Info);
    StateObjectShader Shader;
    for (const char *Name = Info.ExportName; *Name; ++Name)
      Shader.Name.push_back(static_cast<wchar_t>(*Name));
    Shader.Code = std::move(Code);
    Shader.Identifier = newRayIdentifier();
    All.push_back(std::move(Shader));
  }
  for (auto &Shader : selectExports(All, Library.NumExports, Library.pExports))
    Out.Shaders.push_back(std::move(Shader));
  return S_OK;
}

void mergeConfig(StateObject &Out, const StateObject &From) {
  if (!Out.HasShaderConfig && From.HasShaderConfig) {
    Out.HasShaderConfig = true;
    Out.MaxPayloadSize = From.MaxPayloadSize;
    Out.MaxAttributeSize = From.MaxAttributeSize;
  }
  if (!Out.HasPipelineConfig && From.HasPipelineConfig) {
    Out.HasPipelineConfig = true;
    Out.MaxRecursionDepth = From.MaxRecursionDepth;
    Out.PipelineFlags = From.PipelineFlags;
  }
  Out.Flags |= From.Flags;
}

const StateObjectShader *findRayShader(const StateObject &Object,
                                       const std::wstring &Name) {
  for (const auto &Shader : Object.Shaders)
    if (Shader.Name == Name)
      return &Shader;
  return nullptr;
}

constexpr UINT HitGroupImportStages[] = {RayStageClosestHit, RayStageAnyHit,
                                         RayStageIntersection};

// Resolves hit group imports against the object's shaders; a collection
// may leave some for the pipeline that includes it.
HRESULT resolveHitGroups(StateObject &Object, bool Complete) {
  for (auto &HitGroup : Object.HitGroups)
    for (UINT I = 0; I < 3; ++I) {
      if (HitGroup.Imports[I].empty() || HitGroup.Code[I])
        continue;
      const auto *Shader = findRayShader(Object, HitGroup.Imports[I]);
      if (Shader && Shader->Code->Stage == HitGroupImportStages[I]) {
        HitGroup.Code[I] = Shader->Code;
        continue;
      }
      if (!Shader && !Complete)
        continue;
      std::fprintf(stderr,
                   "FeMe WARP state object: hit group %ls import %ls is "
                   "missing or of the wrong kind\n",
                   HitGroup.Name.c_str(), HitGroup.Imports[I].c_str());
      return E_INVALIDARG;
    }
  return S_OK;
}

// Links a RAYTRACING_PIPELINE's ray generation, miss and callable shaders
// and its hit groups into a runtime ray pipeline.
HRESULT linkRayPipeline(StateObject &Object) {
  std::vector<FeMeWarpRayGroupDesc> Groups;
  auto Roots = std::make_shared<RayLocalRoots>();
  auto Add = [&](FeMeWarpRayGroupDesc Group,
                 const std::shared_ptr<const RayLocalRoot> &Root) {
    for (const auto &Existing : Groups)
      if (Existing.Identifier == Group.Identifier)
        return;
    Group.LocalArguments = Root != nullptr;
    if (Root)
      Roots->emplace_back(Group.Identifier, Root);
    Groups.push_back(Group);
  };
  for (const auto &Shader : Object.Shaders) {
    UINT Stage = Shader.Code->Stage;
    if (Stage != RayStageRayGeneration && Stage != RayStageMiss &&
        Stage != RayStageCallable)
      continue;
    FeMeWarpRayGroupDesc Group;
    Group.Identifier = rayIdentifierKey(Shader.Identifier);
    Group.General = Shader.Code->Compiled;
    Add(Group, Shader.LocalRoot);
  }
  for (const auto &HitGroup : Object.HitGroups) {
    FeMeWarpRayGroupDesc Group;
    Group.Identifier = rayIdentifierKey(HitGroup.Identifier);
    void **Slots[] = {&Group.ClosestHit, &Group.AnyHit, &Group.Intersection};
    for (UINT I = 0; I < 3; ++I)
      if (HitGroup.Code[I])
        *Slots[I] = HitGroup.Code[I]->Compiled;
    bool Procedural =
        HitGroup.Type == D3D12DDI_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE;
    if (Procedural != bool(Group.Intersection))
      return E_INVALIDARG;
    // A hit group with no shaders still names a valid (empty) record.
    if (!Group.ClosestHit && !Group.AnyHit && !Group.Intersection)
      continue;
    Add(Group, HitGroup.LocalRoot);
  }
  if (!Roots->empty())
    Object.LocalRoots = std::move(Roots);
  if (Groups.empty())
    return S_OK;
  FeMeWarpRayPipelineDesc Desc;
  Desc.GroupCount = static_cast<std::uint32_t>(Groups.size());
  Desc.Groups = Groups.data();
  // Like stock, the declared recursion depth is not enforced: the runtime
  // allows the API maximum and its native-stack budget guards deeper calls.
  Desc.MaxRecursionDepth =
      D3D12_RAYTRACING_MAX_DECLARABLE_TRACE_RECURSION_DEPTH;
  Desc.MaxAttributeSize = D3D12_RAYTRACING_MAX_ATTRIBUTE_SIZE_IN_BYTES;
  Desc.RayFlags =
      Object.PipelineFlags &
      (D3D12DDI_RAYTRACING_PIPELINE_FLAG_SKIP_TRIANGLES |
       D3D12DDI_RAYTRACING_PIPELINE_FLAG_SKIP_PROCEDURAL_PRIMITIVES);
  if (Object.PipelineFlags &
      D3D12DDI_RAYTRACING_PIPELINE_FLAG_ALLOW_OPACITY_MICROMAPS_0110)
    Desc.Flags |= FeMeWarpRayPipelineAllowOpacityMicromaps;
  if (bridgeStateObjectFlags(Object.Flags))
    Desc.Flags |= FeMeWarpRayPipelineRayQueryPreSM69OpacityMicromaps;
  return HRESULT(FeMeWarpCreateRayPipeline(&Desc, &Object.Pipeline));
}

// The properties every node launch type shares.
struct WorkGraphNodeCommon {
  const D3D12DDI_NODE_ID_0108 *FinalName = nullptr;
  UINT InputRecordSize = 0;
  UINT MaxRecursionDepth = 0;
  const UINT *LocalRootIndex = nullptr;
  const D3D12DDI_NODE_0108 *ShareInputOf = nullptr;
  UINT NumOutputs = 0;
  const D3D12DDI_NODE_OUTPUT_0108 *Outputs = nullptr;
};

// Work graphs tier 1.1 (mesh nodes) comes with the preview DDI headers.
constexpr bool meshNodesEnabled() {
#ifdef FEME_WARP_DDI_0122
  return true;
#else
  return false;
#endif
}

// Mesh nodes are PROGRAM nodes (feme::probe::WarpMeshLaunchNodeProperties).
// The graph flag D3D12DDI_WORK_GRAPH_FLAG_ENTRYPOINT_GRAPHICS_NODES_RASTERIZE
// _IN_ORDER (0x2) needs nothing: each mesh launch rasterizes to completion
// before the scheduler runs another.
using MeshLaunchNodeProperties = feme::probe::WarpMeshLaunchNodeProperties;
constexpr UINT NodeTypeProgram = feme::probe::WarpNodeTypeProgram;
constexpr UINT ProgramNodeMeshLaunch = feme::probe::WarpProgramNodeMeshLaunch;

const MeshLaunchNodeProperties *
meshLaunchProperties(const D3D12DDI_NODE_0108 &Node) {
  if (UINT(Node.NodeType) != NodeTypeProgram ||
      UINT(Node.Shader.PropertiesType) != ProgramNodeMeshLaunch)
    return nullptr;
  return reinterpret_cast<const MeshLaunchNodeProperties *>(
      Node.Shader.pBroadcastingLaunchNodeProperties);
}

bool workGraphNodeCommon(const D3D12DDI_NODE_0108 &Node,
                         WorkGraphNodeCommon &Out) {
  // A mesh node has no outputs and no recursion.
  if (UINT(Node.NodeType) == NodeTypeProgram) {
    const auto *Mesh =
        meshNodesEnabled() ? meshLaunchProperties(Node) : nullptr;
    if (!Mesh)
      return false;
    Out.FinalName = &Mesh->FinalName;
    Out.InputRecordSize = Mesh->InputRecordSizeInBytes;
    Out.LocalRootIndex = Mesh->LocalRootArgumentsTableIndex;
    Out.ShareInputOf = Mesh->ShareInputOfNode;
    return true;
  }
  if (Node.NodeType != D3D12DDI_NODE_TYPE_SHADER_0108)
    return false;
  auto Copy = [&](const auto *Properties) {
    if (!Properties || (Properties->NumOutputs && !Properties->pOutputs))
      return false;
    Out.FinalName = &Properties->FinalName;
    Out.InputRecordSize = Properties->InputRecordSizeInBytes;
    Out.MaxRecursionDepth = Properties->MaxRecursionDepth;
    Out.LocalRootIndex = Properties->pLocalRootArgumentsTableIndex;
    Out.ShareInputOf = Properties->pShareInputOfNode;
    Out.NumOutputs = Properties->NumOutputs;
    Out.Outputs = Properties->pOutputs;
    return true;
  };
  switch (Node.Shader.PropertiesType) {
  case D3D12DDI_NODE_PROPERTIES_TYPE_BROADCASTING_LAUNCH_0108:
    return Copy(Node.Shader.pBroadcastingLaunchNodeProperties);
  case D3D12DDI_NODE_PROPERTIES_TYPE_COALESCING_LAUNCH_0108:
    return Copy(Node.Shader.pCoalescingLaunchNodeProperties);
  case D3D12DDI_NODE_PROPERTIES_TYPE_THREAD_LAUNCH_0108:
    return Copy(Node.Shader.pThreadLaunchNodeProperties);
  default:
    return false;
  }
}

// Links a WORK_GRAPH subobject's nodes, which name node exports of the
// object, into a runtime work graph. An addition to Base, the parent's graph
// of the same name, lists the whole extended graph; Base's entrypoints keep
// their indices and new ones follow (B6).
HRESULT linkWorkGraph(const StateObject &Object,
                      const D3D12DDI_WORK_GRAPH_DESC_0108 &Desc,
                      const WorkGraphProgram *Base,
                      std::shared_ptr<const WorkGraphProgram> &Out) {
  if (!Desc.ProgramName || !Desc.NumNodes)
    return E_INVALIDARG;
  std::vector<const D3D12DDI_NODE_0108 *> Nodes;
  const auto *Link = Desc.pNodes;
  for (UINT I = 0; I < Desc.NumNodes; ++I, Link = Link->pNext) {
    if (!Link || !Link->pNode)
      return E_INVALIDARG;
    Nodes.push_back(Link->pNode);
  }
  auto IndexOf = [&](const D3D12DDI_NODE_0108 *Node) {
    auto It = std::find(Nodes.begin(), Nodes.end(), Node);
    return It == Nodes.end() ? UINT32_MAX : UINT32(It - Nodes.begin());
  };
  std::vector<WorkGraphNodeCommon> Common(Nodes.size());
  for (size_t I = 0; I < Nodes.size(); ++I)
    if (!workGraphNodeCommon(*Nodes[I], Common[I]))
      return E_INVALIDARG;
  auto Program = std::make_shared<WorkGraphProgram>();
  Program->Name = Desc.ProgramName;
  Program->NodeCount = Desc.NumNodes;
  std::vector<FeMeWarpWorkGraphNodeDesc> Descs(Nodes.size());
  std::vector<std::vector<FeMeWarpWorkGraphOutputDesc>> Outputs(Nodes.size());
  std::vector<std::vector<std::vector<std::uint32_t>>> Targets(Nodes.size());
  for (size_t I = 0; I < Nodes.size(); ++I) {
    const auto &Node = Nodes[I]->Shader;
    const auto &Properties = Common[I];
    auto &Graph = Descs[I];
    // A mesh node launches its generic program's mesh export.
    const auto *Mesh = meshLaunchProperties(*Nodes[I]);
    const GenericProgram *MeshProgram = nullptr;
    if (Mesh) {
      for (const auto &Candidate : Object.GenericPrograms)
        if (Node.Shader && Candidate->Name == Node.Shader &&
            Candidate->Pipeline.Mesh)
          MeshProgram = Candidate.get();
      if (!MeshProgram) {
        std::fprintf(stderr,
                     "FeMe WARP work graph %ls: node program %ls is missing\n",
                     Desc.ProgramName, Node.Shader ? Node.Shader : L"");
        return E_INVALIDARG;
      }
    }
    const auto *Export =
        findRayShader(Object, MeshProgram ? MeshProgram->MeshExport
                                          : unmangledExportName(Node.Shader));
    if (!Export || !Export->Code || !Export->Code->Compiled) {
      std::fprintf(stderr,
                   "FeMe WARP work graph %ls: node shader %ls is missing\n",
                   Desc.ProgramName, Node.Shader ? Node.Shader : L"");
      return E_INVALIDARG;
    }
    Graph.Shader = Export->Code->Compiled;
    Graph.Launch = static_cast<FeMeWarpNodeLaunch>(Node.PropertiesType);
    Graph.InputRecordSize = Properties.InputRecordSize;
    Graph.MaxRecursionDepth = Properties.MaxRecursionDepth;
    if (Properties.ShareInputOf) {
      Graph.ShareInputOf = IndexOf(Properties.ShareInputOf);
      if (Graph.ShareInputOf == UINT32_MAX)
        return E_INVALIDARG;
    }
    // Mesh and broadcasting nodes read their grids alike.
    auto Grid = [&](const UINT *Fixed, const UINT *Max,
                    const D3D12DDI_RECORD_DISPATCH_GRID_0108 *Record) {
      if (Fixed)
        std::copy_n(Fixed, 3, Graph.DispatchGrid);
      if (Max)
        std::copy_n(Max, 3, Graph.MaxDispatchGrid);
      if (Record) {
        Graph.GridOffset = Record->ByteOffset;
        Graph.GridComponents = Record->NumComponents;
        Graph.GridBits = Record->b16BitsPerComponent ? 16 : 32;
      }
    };
    if (Mesh) {
      Graph.Launch = FeMeWarpNodeLaunch::Mesh;
      Graph.GraphicsPipeline = MeshProgram->Pipeline.Compiled;
      Grid(Mesh->DispatchGrid, Mesh->MaxDispatchGrid, Mesh->RecordDispatchGrid);
      Program->HasMeshNodes = true;
    } else if (Node.PropertiesType ==
               D3D12DDI_NODE_PROPERTIES_TYPE_BROADCASTING_LAUNCH_0108) {
      const auto &Broadcasting = *Node.pBroadcastingLaunchNodeProperties;
      Grid(Broadcasting.pDispatchGrid, Broadcasting.pMaxDispatchGrid,
           Broadcasting.pRecordDispatchGrid);
    } else if (Node.PropertiesType ==
               D3D12DDI_NODE_PROPERTIES_TYPE_COALESCING_LAUNCH_0108) {
      Graph.InputMaxRecords =
          Node.pCoalescingLaunchNodeProperties->InputMaxRecordArraySize;
    }
    // Outputs in the shader's order.
    Outputs[I].resize(Properties.NumOutputs);
    Targets[I].resize(Properties.NumOutputs);
    std::vector<bool> Seen(Properties.NumOutputs);
    for (UINT O = 0; O < Properties.NumOutputs; ++O) {
      const auto &Output = Properties.Outputs[O];
      UINT Index = Output.OutputIndex;
      if (Index >= Properties.NumOutputs || Seen[Index])
        return E_INVALIDARG;
      Seen[Index] = true;
      auto &Result = Outputs[I][Index];
      Result.RecordSize =
          (Output.NodeIOKind & D3D12DDI_NODE_IO_FLAG_EMPTY_RECORD)
              ? 0
              : Output.RecordSizeInBytes;
      Result.MaxRecords = Output.pMaxRecords ? *Output.pMaxRecords : 0;
      if (Output.pMaxRecordsSharedWithOutputIndex)
        Result.SharedWith = *Output.pMaxRecordsSharedWithOutputIndex;
      // Each target fills the slot of its array index past the output's
      // own; like stock, a large sparse array holds only its bound slots.
      UINT ArraySize = std::max(Output.ArraySize, 1u);
      std::vector<std::pair<UINT, std::uint32_t>> Bound;
      UINT Used = 0;
      for (const auto *Target = Output.pOutputs; Target;
           Target = Target->pNext) {
        std::uint32_t TargetIndex = IndexOf(Target->pNode);
        if (TargetIndex == UINT32_MAX)
          return E_INVALIDARG;
        UINT TargetName = Common[TargetIndex].FinalName->ArrayIndex;
        if (TargetName < Output.FinalName.ArrayIndex ||
            TargetName - Output.FinalName.ArrayIndex >= ArraySize)
          return E_INVALIDARG;
        UINT Slot = TargetName - Output.FinalName.ArrayIndex;
        Bound.emplace_back(Slot, TargetIndex);
        Used = std::max(Used, Slot + 1);
      }
      UINT Allocated = ArraySize <= 0x100 ? ArraySize : std::max(Used, 1u);
      auto &Slots = Targets[I][Index];
      Slots.assign(Allocated, UINT32_MAX);
      for (auto [Slot, TargetIndex] : Bound)
        Slots[Slot] = TargetIndex;
      Result.ArraySize = Allocated;
      Result.Targets = Slots.data();
    }
    Graph.OutputCount = Properties.NumOutputs;
    Graph.Outputs = Outputs[I].data();
    if (Properties.LocalRootIndex && Export->LocalRoot)
      Program->LocalNodes.push_back(
          {UINT(I), *Properties.LocalRootIndex, Export->LocalRoot});
  }
  std::vector<std::uint32_t> Entries;
  Link = Desc.pEntrypoints;
  for (UINT I = 0; I < Desc.NumEntrypoints; ++I, Link = Link->pNext) {
    std::uint32_t Node = Link ? IndexOf(Link->pNode) : UINT32_MAX;
    if (Node == UINT32_MAX || !Common[Node].FinalName->Name)
      return E_INVALIDARG;
    Entries.push_back(Node);
  }
  auto IDOf = [&](std::uint32_t Node) {
    const auto &ID = *Common[Node].FinalName;
    return std::pair<std::wstring, UINT>(ID.Name, ID.ArrayIndex);
  };
  if (Base) {
    std::vector<std::uint32_t> Ordered;
    for (const auto &ID : Base->EntrypointIDs) {
      auto It =
          std::find_if(Entries.begin(), Entries.end(),
                       [&](std::uint32_t Node) { return IDOf(Node) == ID; });
      if (It == Entries.end())
        return E_INVALIDARG;
      Ordered.push_back(*It);
      Entries.erase(It);
    }
    Ordered.insert(Ordered.end(), Entries.begin(), Entries.end());
    Entries = std::move(Ordered);
  }
  for (std::uint32_t Node : Entries) {
    Program->Entrypoints.emplace_back(Node, Common[Node].InputRecordSize);
    Program->EntrypointIDs.push_back(IDOf(Node));
  }
  FeMeWarpWorkGraphDesc Graph;
  Graph.NodeCount = Desc.NumNodes;
  Graph.Nodes = Descs.data();
  Graph.Flags = bridgeStateObjectFlags(Object.Flags);
  void *Pipeline = nullptr;
  HRESULT Result = HRESULT(FeMeWarpCreateWorkGraph(&Graph, &Pipeline));
  if (FAILED(Result)) {
    std::fprintf(stderr, "FeMe WARP work graph %ls failed to link: 0x%08x\n",
                 Desc.ProgramName, unsigned(Result));
    return Result;
  }
  Program->Pipeline = Pipeline;
  Result = HRESULT(FeMeWarpGetWorkGraphMemory(Pipeline, &Program->Memory));
  if (FAILED(Result))
    return Result;
  Program->Key = NextRayIdentifier.fetch_add(1);
  Out = std::move(Program);
  return S_OK;
}

// The caller holds RootSignatureLock. Root signatures without parameters or
// static samplers take no local arguments and snapshot as null.
std::shared_ptr<const RayLocalRoot>
snapshotLocalRoot(const RootSignature &Root) {
  if (!Root.Count && !Root.StaticSamplerCount)
    return nullptr;
  auto Local = std::make_shared<RayLocalRoot>();
  Local->Count = Root.Count;
  Local->Parameters = Root.Parameters;
  Local->RecordOffsets = Root.RecordOffsets;
  Local->RecordSize = Root.RecordSize;
  Local->Ranges.assign(Root.Ranges.data(),
                       Root.Ranges.data() + Root.RangeCount);
  Local->StaticSamplers.assign(Root.StaticSamplers.data(),
                               Root.StaticSamplers.data() +
                                   Root.StaticSamplerCount);
  return Local;
}

bool isGraphicsSubobject(D3D12DDI_STATE_SUBOBJECT_TYPE Type) {
  switch (Type) {
  case D3D12DDI_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
  case D3D12DDI_STATE_SUBOBJECT_TYPE_BLEND:
  case D3D12DDI_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
  case D3D12DDI_STATE_SUBOBJECT_TYPE_RASTERIZER:
  case D3D12DDI_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
  case D3D12DDI_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
  case D3D12DDI_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
  case D3D12DDI_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
  case D3D12DDI_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
  case D3D12DDI_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
  case D3D12DDI_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
  case D3D12DDI_STATE_SUBOBJECT_TYPE_FLAGS:
  case D3D12DDI_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
    return true;
  default:
    return false;
  }
}

// A generic program's stream output names registers only; the runtime
// resolves them against the last pre-rasterization stage's outputs.
HRESULT programStreamOutput(const D3D12DDI_STREAM_OUTPUT_DESC_0108 &Desc,
                            ShaderStreamOutput &Out) {
  if (Desc.NumEntries > FeMeWarpMaxStreamOutputEntries ||
      !Desc.pSODeclaration || Desc.NumStrides > 4 ||
      (Desc.NumStrides && !Desc.pBufferStrides))
    return E_INVALIDARG;
  for (UINT I = 0; I < Desc.NumEntries; ++I) {
    auto &Entry = Out.Entries[I];
    if (HRESULT Result = streamOutputEntry(Desc.pSODeclaration[I], Entry);
        FAILED(Result))
      return Result;
    Entry.SystemValue = FeMeWarpStreamOutputSystemValueUnknown;
  }
  Out.Count = Desc.NumEntries;
  for (UINT I = 0; I < Desc.NumStrides; ++I)
    Out.Strides[I] = Desc.pBufferStrides[I];
  Out.RasterizedStream = Desc.RasterizedStream;
  return S_OK;
}

// The global root signature associated with each export, by export name.
using GlobalRootAssociations =
    std::vector<std::pair<std::wstring, D3D12DDI_HROOTSIGNATURE>>;

// Links a GENERIC_PROGRAM into a pipeline as CreatePipelineState would. Like
// stock, its exports fill the stages their kinds name and its subobjects the
// pipeline state, and a missing subobject takes the API's default.
HRESULT buildGenericProgram(const StateObject &Object,
                            const D3D12DDI_GENERIC_PROGRAM_DESC_0108 &Desc,
                            const GlobalRootAssociations &GlobalRoots,
                            std::shared_ptr<const GenericProgram> &Out) {
  if (!Desc.ProgramName || (Desc.NumExports && !Desc.pExports) ||
      (Desc.NumSubobjects && !Desc.pSubobjects))
    return E_INVALIDARG;
  auto Program = std::make_shared<GenericProgram>();
  Program->Name = Desc.ProgramName;
  PipelineInputs In;
  D3D12DDI_HROOTSIGNATURE RootHandle{};
  for (UINT I = 0; I < Desc.NumExports; ++I) {
    auto Name = unmangledExportName(Desc.pExports[I]);
    const auto *Export = findRayShader(Object, Name);
    if (!Export || !Export->Code || !Export->Code->Compiled) {
      std::fprintf(stderr,
                   "FeMe WARP generic program %ls: export %ls is missing\n",
                   Desc.ProgramName, Desc.pExports[I]);
      return E_INVALIDARG;
    }
    const auto &Code = *Export->Code;
    PipelineShader *Slot = nullptr;
    switch (Code.Stage) {
    case 0:
      Slot = &In.Vertex;
      break;
    case 1:
      Slot = &In.Hull;
      break;
    case 2:
      Slot = &In.Domain;
      break;
    case 3:
      Slot = &In.Geometry;
      break;
    case 4:
      Slot = &In.Pixel;
      break;
    case 5:
      Slot = &In.Compute;
      break;
    case 6:
      Slot = &In.Amplification;
      break;
    case 7:
      Slot = &In.Mesh;
      Program->MeshExport = Export->Name;
      break;
    default:
      std::fprintf(stderr,
                   "FeMe WARP generic program %ls: export %ls of stage %u is "
                   "not a pipeline stage\n",
                   Desc.ProgramName, Desc.pExports[I], Code.Stage);
      return E_INVALIDARG;
    }
    if (*Slot)
      return E_INVALIDARG;
    *Slot = {Code.Compiled, Code.Stage, Code.PatchConstant,
             Code.ThreadsPerGroup};
    if (!RootHandle.pDrvPrivate)
      for (const auto &[Associated, Root] : GlobalRoots)
        if (Associated == Name)
          RootHandle = Root;
  }
  In.HasBlend = true;
  for (auto &Target : In.Blend.RenderTarget) {
    Target.SrcBlend = Target.SrcBlendAlpha = D3D12DDI_BLEND_ONE;
    Target.DestBlend = Target.DestBlendAlpha = D3D12DDI_BLEND_ZERO;
    Target.BlendOp = Target.BlendOpAlpha = D3D12DDI_BLEND_OP_ADD;
    Target.LogicOp = D3D12DDI_LOGIC_OP_NOOP;
    Target.RenderTargetWriteMask = D3D12DDI_COLOR_WRITE_ENABLE_ALL;
  }
  D3D12DDI_DEPTH_STENCIL_DESC_0095 Depth{};
  Depth.DepthEnable = TRUE;
  Depth.DepthWriteMask = D3D12DDI_DEPTH_WRITE_MASK_ALL;
  Depth.DepthFunc = D3D12DDI_COMPARISON_FUNC_LESS;
  Depth.FrontFaceStencilReadMask = Depth.FrontFaceStencilWriteMask = 0xff;
  Depth.BackFaceStencilReadMask = Depth.BackFaceStencilWriteMask = 0xff;
  for (auto *Face : {&Depth.FrontFace, &Depth.BackFace})
    *Face = {D3D12DDI_STENCIL_OP_KEEP, D3D12DDI_STENCIL_OP_KEEP,
             D3D12DDI_STENCIL_OP_KEEP, D3D12DDI_COMPARISON_FUNC_ALWAYS};
  D3D12DDI_RASTERIZER_DESC_0102 Raster{};
  Raster.FillMode = D3D12DDI_FILL_MODE_SOLID;
  Raster.CullMode = D3D12DDI_CULL_MODE_BACK;
  Raster.DepthClipEnable = TRUE;
  In.Raster = &Raster;
  In.Depth = &Depth;
  ElementLayoutState Layout;
  std::unique_ptr<ShaderStreamOutput> StreamOutput;
  for (UINT I = 0; I < Desc.NumSubobjects; ++I) {
    const auto *Subobject = Desc.pSubobjects[I];
    if (!Subobject || !Subobject->pDesc)
      return E_INVALIDARG;
    const void *State = Subobject->pDesc;
    switch (Subobject->Type) {
    case D3D12DDI_STATE_SUBOBJECT_TYPE_BLEND:
      In.Blend = *static_cast<const D3D12DDI_BLEND_DESC *>(State);
      break;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
      In.SampleMask =
          static_cast<const D3D12DDI_SAMPLE_MASK_0084 *>(State)->SampleMask;
      break;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_RASTERIZER:
      Raster = *static_cast<const D3D12DDI_RASTERIZER_DESC_0102 *>(State);
      break;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
      Depth = *static_cast<const D3D12DDI_DEPTH_STENCIL_DESC_0095 *>(State);
      break;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: {
      const auto &Targets =
          *static_cast<const D3D12DDI_RT_FORMAT_ARRAY *>(State);
      In.NumRenderTargets = Targets.NumRenderTargets;
      std::copy(std::begin(Targets.RTFormats), std::end(Targets.RTFormats),
                In.RTVFormats);
      break;
    }
    case D3D12DDI_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
      In.DSVFormat =
          static_cast<const D3D12DDI_DEPTH_STENCIL_FORMAT_0084 *>(State)
              ->DepthStencilFormat;
      break;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
      In.SampleDesc = *static_cast<const DXGI_SAMPLE_DESC *>(State);
      break;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_FLAGS:
      In.Flags = static_cast<UINT>(
          *static_cast<const D3D12DDI_PIPELINE_STATE_FLAGS *>(State));
      break;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
      In.Views = *static_cast<const D3D12DDI_VIEW_INSTANCING_DESC *>(State);
      break;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: {
      const auto &Declaration =
          *static_cast<const D3D12DDI_STREAM_OUTPUT_DESC_0108 *>(State);
      if (!Declaration.NumEntries) {
        StreamOutput.reset();
        break;
      }
      StreamOutput.reset(new (std::nothrow) ShaderStreamOutput);
      if (!StreamOutput)
        return E_OUTOFMEMORY;
      if (HRESULT Result = programStreamOutput(Declaration, *StreamOutput);
          FAILED(Result))
        return Result;
      break;
    }
    case D3D12DDI_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: {
      const auto &Elements =
          *static_cast<const D3D12DDIARG_CREATEELEMENTLAYOUT *>(State);
      if (HRESULT Result = ElementLayoutState::translate(
              Elements.NumElements, Elements.pVertexElements, &Layout);
          FAILED(Result))
        return Result;
      In.Layout = &Layout;
      break;
    }
    case D3D12DDI_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
      In.StripCut = static_cast<UINT>(
          *static_cast<const D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE *>(State));
      break;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
      In.Topology =
          *static_cast<const D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE *>(State);
      break;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_NODE_MASK:
      if (UINT Mask =
              static_cast<const D3D12DDI_NODE_MASK_0054 *>(State)->NodeMask)
        In.NodeMask = Mask;
      break;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE:
      RootHandle =
          static_cast<const D3D12DDI_GLOBAL_ROOT_SIGNATURE_0054 *>(State)
              ->hGlobalRootSignature;
      break;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE:
      break;
    default:
      std::fprintf(stderr,
                   "FeMe WARP generic program %ls: unsupported subobject type "
                   "%u\n",
                   Desc.ProgramName, unsigned(Subobject->Type));
      return E_NOTIMPL;
    }
  }
  In.StreamOutput = StreamOutput.get();
  // Stock passes an undefined topology through; FeMe draws such a program's
  // patches or triangles.
  if (In.Topology == D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED)
    In.Topology = In.Hull ? D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_PATCH
                          : D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  auto Build = [&] {
    return buildPipeline(In,
                         bridgePipelineFlags(In.Flags) |
                             bridgeStateObjectFlags(Object.Flags),
                         Program->Pipeline);
  };
  HRESULT Result;
  // Like stock, a program needs no root signature; with one, its stages
  // must find their bindings there.
  if (RootHandle.pDrvPrivate && Object.Owner) {
    RegistryReadAccess Access(Object.Owner->RootSignatureLock);
    In.Root = findRoot(*Object.Owner, RootHandle);
    Result = In.Root ? Build() : E_INVALIDARG;
  } else {
    Result = Build();
  }
  if (FAILED(Result)) {
    std::fprintf(stderr,
                 "FeMe WARP generic program %ls failed to link: 0x%08x\n",
                 Desc.ProgramName, unsigned(Result));
    return Result;
  }
  Program->Key = NextRayIdentifier.fetch_add(1);
  Out = std::move(Program);
  return S_OK;
}

HRESULT buildStateObject(D3D12DDI_STATE_OBJECT_TYPE Type, UINT NumSubobjects,
                         const D3D12DDI_STATE_SUBOBJECT_0054 *Subobjects,
                         const StateObject *Parent, StateObject &Out) {
  if (Type != D3D12DDI_STATE_OBJECT_TYPE_COLLECTION &&
      Type != D3D12DDI_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE &&
      Type != D3D12DDI_STATE_OBJECT_TYPE_EXECUTABLE)
    return E_NOTIMPL;
  if (NumSubobjects && !Subobjects)
    return E_INVALIDARG;
  Out.Type = Type;
  std::vector<std::pair<std::wstring, std::shared_ptr<const RayLocalRoot>>>
      LocalRoots;
  std::vector<const D3D12DDI_WORK_GRAPH_DESC_0108 *> WorkGraphs;
  std::vector<const D3D12DDI_GENERIC_PROGRAM_DESC_0108 *> Generic;
  GlobalRootAssociations GlobalRoots;
  if (Parent) {
    Out.Shaders = Parent->Shaders;
    Out.HitGroups = Parent->HitGroups;
    Out.Libraries = Parent->Libraries;
    Out.Programs = Parent->Programs;
    Out.GenericPrograms = Parent->GenericPrograms;
    mergeConfig(Out, *Parent);
  }
  // Library copies are indexed by subobject, so each library can link with
  // every other one before any of them compiles.
  std::vector<const std::vector<UINT> *> LibraryCopies(NumSubobjects);
  std::vector<std::shared_ptr<const std::vector<UINT>>> ShaderCopies;
  // Configuration first, so collections only fill what the object omits.
  for (UINT I = 0; I < NumSubobjects; ++I) {
    const auto &Subobject = Subobjects[I];
    if (!Subobject.pDesc &&
        Subobject.Type != D3D12DDI_STATE_SUBOBJECT_TYPE_SHADER_EXPORT_SUMMARY)
      return E_INVALIDARG;
    switch (Subobject.Type) {
    case D3D12DDI_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG:
      Out.Flags |= static_cast<UINT>(
          static_cast<const D3D12DDI_STATE_OBJECT_CONFIG_0054 *>(
              Subobject.pDesc)
              ->Flags);
      break;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG: {
      const auto &Config =
          *static_cast<const D3D12DDI_RAYTRACING_SHADER_CONFIG_0054 *>(
              Subobject.pDesc);
      if (Config.MaxAttributeSizeInBytes >
          D3D12_RAYTRACING_MAX_ATTRIBUTE_SIZE_IN_BYTES)
        return E_INVALIDARG;
      Out.HasShaderConfig = true;
      Out.MaxPayloadSize = Config.MaxPayloadSizeInBytes;
      Out.MaxAttributeSize = Config.MaxAttributeSizeInBytes;
      break;
    }
    case D3D12DDI_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG: {
      const auto &Config =
          *static_cast<const D3D12DDI_RAYTRACING_PIPELINE_CONFIG_0075 *>(
              Subobject.pDesc);
      if (Config.MaxTraceRecursionDepth >
          D3D12_RAYTRACING_MAX_DECLARABLE_TRACE_RECURSION_DEPTH)
        return E_INVALIDARG;
      Out.HasPipelineConfig = true;
      Out.MaxRecursionDepth = Config.MaxTraceRecursionDepth;
      Out.PipelineFlags = static_cast<UINT>(Config.Flags);
      break;
    }
    case D3D12DDI_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY: {
      const UINT *Words =
          static_cast<const D3D12DDI_DXIL_LIBRARY_DESC_0054 *>(Subobject.pDesc)
              ->pDXILLibrary;
      if (!Words || Words[1] < 2)
        return E_INVALIDARG;
      auto Copy =
          std::make_shared<const std::vector<UINT>>(Words, Words + Words[1]);
      LibraryCopies[I] = Copy.get();
      // Only libraries link with each other.
      if ((Words[0] >> 16) == 6)
        Out.Libraries.push_back(std::move(Copy));
      else
        ShaderCopies.push_back(std::move(Copy));
      break;
    }
    case D3D12DDI_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION: {
      const auto *Collection = static_cast<const StateObject *>(
          static_cast<const D3D12DDI_EXISTING_COLLECTION_DESC_0054 *>(
              Subobject.pDesc)
              ->hExistingCollection.pDrvPrivate);
      if (Collection && findStateObject(Collection) == Collection)
        Out.Libraries.insert(Out.Libraries.end(), Collection->Libraries.begin(),
                             Collection->Libraries.end());
      break;
    }
    default:
      break;
    }
  }
  for (UINT I = 0; I < NumSubobjects; ++I) {
    const auto &Subobject = Subobjects[I];
    switch (Subobject.Type) {
    case D3D12DDI_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG:
    case D3D12DDI_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG:
    case D3D12DDI_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG:
    case D3D12DDI_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE:
    case D3D12DDI_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE:
    case D3D12DDI_STATE_SUBOBJECT_TYPE_NODE_MASK:
      break;
    case D3D12DDI_STATE_SUBOBJECT_TYPE_SHADER_EXPORT_SUMMARY: {
      // The runtime resolves associations (explicit, default and from
      // collections) into one summary entry per export.
      const auto *Summary =
          static_cast<const D3D12DDI_FUNCTION_SUMMARY_0054 *>(Subobject.pDesc);
      if (!Summary || !Out.Owner)
        break;
      if (Summary->NumExportedFunctions && !Summary->pSummaries)
        return E_INVALIDARG;
      RegistryReadAccess Access(Out.Owner->RootSignatureLock);
      for (UINT J = 0; J < Summary->NumExportedFunctions; ++J) {
        const auto &Node = Summary->pSummaries[J];
        if (Node.NumAssociatedSubobjects && !Node.ppAssociatedSubobjects)
          return E_INVALIDARG;
        for (UINT K = 0; K < Node.NumAssociatedSubobjects; ++K) {
          const auto *Associated = Node.ppAssociatedSubobjects[K];
          if (Associated && Associated->pDesc &&
              Associated->Type ==
                  D3D12DDI_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE)
            GlobalRoots.emplace_back(
                unmangledExportName(Node.ExportNameUnmangled),
                static_cast<const D3D12DDI_GLOBAL_ROOT_SIGNATURE_0054 *>(
                    Associated->pDesc)
                    ->hGlobalRootSignature);
          if (!Associated || !Associated->pDesc ||
              Associated->Type !=
                  D3D12DDI_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE)
            continue;
          const auto *Root =
              findRoot(*Out.Owner,
                       static_cast<const D3D12DDI_LOCAL_ROOT_SIGNATURE_0054 *>(
                           Associated->pDesc)
                           ->hLocalRootSignature);
          if (!Root)
            return E_INVALIDARG;
          LocalRoots.emplace_back(unmangledExportName(Node.ExportNameUnmangled),
                                  snapshotLocalRoot(*Root));
        }
      }
      break;
    }
    case D3D12DDI_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY: {
      HRESULT Result = addLibraryExports(
          *static_cast<const D3D12DDI_DXIL_LIBRARY_DESC_0054 *>(
              Subobject.pDesc),
          *LibraryCopies[I], Out);
      if (FAILED(Result))
        return Result;
      break;
    }
    case D3D12DDI_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION: {
      const auto &Desc =
          *static_cast<const D3D12DDI_EXISTING_COLLECTION_DESC_0054 *>(
              Subobject.pDesc);
      if (Desc.NumExports && !Desc.pExports)
        return E_INVALIDARG;
      const auto *Collection = static_cast<const StateObject *>(
          Desc.hExistingCollection.pDrvPrivate);
      // The caller holds CommandObjectLock, so the collection stays alive.
      if (!Collection || findStateObject(Collection) != Collection ||
          Collection->Type != D3D12DDI_STATE_OBJECT_TYPE_COLLECTION)
        return E_INVALIDARG;
      for (auto &Shader :
           selectExports(Collection->Shaders, Desc.NumExports, Desc.pExports))
        Out.Shaders.push_back(std::move(Shader));
      for (auto &Group :
           selectExports(Collection->HitGroups, Desc.NumExports, Desc.pExports))
        Out.HitGroups.push_back(std::move(Group));
      mergeConfig(Out, *Collection);
      break;
    }
    case D3D12DDI_STATE_SUBOBJECT_TYPE_HIT_GROUP: {
      const auto &Desc =
          *static_cast<const D3D12DDI_HIT_GROUP_DESC_0054 *>(Subobject.pDesc);
      if (!Desc.HitGroupExport ||
          Desc.Type > D3D12DDI_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE)
        return E_INVALIDARG;
      StateObjectHitGroup Group;
      Group.Name = unmangledExportName(Desc.HitGroupExport);
      Group.Type = Desc.Type;
      Group.Imports = {unmangledExportName(Desc.ClosestHitShaderImport),
                       unmangledExportName(Desc.AnyHitShaderImport),
                       unmangledExportName(Desc.IntersectionShaderImport)};
      Group.Identifier = newRayIdentifier();
      Out.HitGroups.push_back(std::move(Group));
      break;
    }
    case D3D12DDI_STATE_SUBOBJECT_TYPE_WORK_GRAPH:
      // Like the runtime, only executables hold work graphs (A3).
      if (Type != D3D12DDI_STATE_OBJECT_TYPE_EXECUTABLE)
        return E_INVALIDARG;
      WorkGraphs.push_back(
          static_cast<const D3D12DDI_WORK_GRAPH_DESC_0108 *>(Subobject.pDesc));
      break;
    // Generic programs link the graphics state their subobjects reference
    // into pipelines; only executables hold them.
    case D3D12DDI_STATE_SUBOBJECT_TYPE_GENERIC_PROGRAM:
      if (Type != D3D12DDI_STATE_OBJECT_TYPE_EXECUTABLE)
        return E_INVALIDARG;
      Generic.push_back(static_cast<const D3D12DDI_GENERIC_PROGRAM_DESC_0108 *>(
          Subobject.pDesc));
      break;
    default:
      if (isGraphicsSubobject(Subobject.Type))
        break;
      std::fprintf(stderr,
                   "FeMe WARP state object: unsupported subobject type %u\n",
                   unsigned(Subobject.Type));
      return E_NOTIMPL;
    }
  }
  // Export names are unique across shaders and hit groups.
  std::vector<const std::wstring *> Names;
  for (const auto &Shader : Out.Shaders)
    Names.push_back(&Shader.Name);
  for (const auto &Group : Out.HitGroups)
    Names.push_back(&Group.Name);
  for (size_t I = 0; I < Names.size(); ++I)
    for (size_t J = I + 1; J < Names.size(); ++J)
      if (*Names[I] == *Names[J]) {
        std::fprintf(stderr, "FeMe WARP state object: duplicate export %ls\n",
                     Names[I]->c_str());
        return E_INVALIDARG;
      }
  bool Pipeline = Type == D3D12DDI_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
  if (HRESULT Result = resolveHitGroups(Out, Pipeline); FAILED(Result))
    return Result;
  // Exports keep the local root signature associated with them; a hit group
  // takes its own association or else its shaders'.
  auto Associated = [&](const std::wstring &Name)
      -> const std::shared_ptr<const RayLocalRoot> * {
    for (const auto &[Export, Root] : LocalRoots)
      if (Export == Name)
        return &Root;
    return nullptr;
  };
  for (auto &Shader : Out.Shaders)
    if (const auto *Root = Associated(Shader.Name))
      Shader.LocalRoot = *Root;
  for (auto &Group : Out.HitGroups) {
    if (const auto *Root = Associated(Group.Name); Root && *Root) {
      Group.LocalRoot = *Root;
      continue;
    }
    for (const auto &Import : Group.Imports)
      if (const auto *Shader =
              Import.empty() ? nullptr : findRayShader(Out, Import);
          Shader && Shader->LocalRoot && !Group.LocalRoot)
        Group.LocalRoot = Shader->LocalRoot;
  }
  for (const auto *Desc : Generic) {
    std::shared_ptr<const GenericProgram> Program;
    if (HRESULT Result = buildGenericProgram(Out, *Desc, GlobalRoots, Program);
        FAILED(Result))
      return Result;
    for (const auto &Other : Out.GenericPrograms)
      if (Other->Name == Program->Name)
        return E_INVALIDARG;
    Out.GenericPrograms.push_back(std::move(Program));
  }
  for (const auto *Desc : WorkGraphs) {
    if (!Desc->ProgramName)
      return E_INVALIDARG;
    // An addition replaces the parent's graph of its name in the child; the
    // parent's program stays unchanged (B6).
    auto Existing = std::find_if(Out.Programs.begin(), Out.Programs.end(),
                                 [&](const auto &Program) {
                                   return Program->Name == Desc->ProgramName;
                                 });
    bool Adding =
        Desc->Flags & D3D12DDI_WORK_GRAPH_FLAG_ADD_TO_EXISTING_WORK_GRAPH;
    if (Adding != (Existing != Out.Programs.end()))
      return E_INVALIDARG;
    std::shared_ptr<const WorkGraphProgram> Program;
    if (HRESULT Result = linkWorkGraph(
            Out, *Desc, Adding ? Existing->get() : nullptr, Program);
        FAILED(Result))
      return Result;
    if (Adding)
      *Existing = std::move(Program);
    else
      Out.Programs.push_back(std::move(Program));
  }
  return Pipeline ? linkRayPipeline(Out) : S_OK;
}

SIZE_T APIENTRY stateObjectSize(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATE_STATE_OBJECT_0054 *Args) {
  if (!Args) {
    reportError(Device, E_INVALIDARG);
    return 0;
  }
  return sizeof(StateObject);
}

SIZE_T APIENTRY addToStateObjectSize(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_ADD_TO_STATE_OBJECT_0072 *Args) {
  if (!Args) {
    reportError(Device, E_INVALIDARG);
    return 0;
  }
  return sizeof(StateObject);
}

HRESULT createStateObjectFrom(D3D12DDI_HDEVICE Device,
                              D3D12DDI_STATE_OBJECT_TYPE Type,
                              UINT NumSubobjects,
                              const D3D12DDI_STATE_SUBOBJECT_0054 *Subobjects,
                              const void *ParentHandle,
                              D3D12DDI_HSTATEOBJECT_0054 Handle) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Handle.pDrvPrivate)
    return E_INVALIDARG;
  if (HRESULT Result = Owner->QueueRemovalResult.load(); FAILED(Result))
    return Result;
  feme::probe::WarpMemoryReservation Charge;
  if (HRESULT Result = Charge.reserve(sizeof(StateObject)); FAILED(Result))
    return Result;
  auto Pending = std::make_unique<StateObject>();
  Pending->Owner = Owner;
  {
    // Holding the lock keeps parents and collections alive while their
    // exports are shared.
    CommandObjectAccess Access;
    if (findStateObject(Handle.pDrvPrivate))
      return E_INVALIDARG;
    const StateObject *Parent = nullptr;
    if (ParentHandle) {
      Parent = findStateObject(ParentHandle);
      if (!Parent || Parent->Owner != Owner || Parent->Type != Type ||
          !(Parent->Flags &
            D3D12DDI_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS))
        return E_INVALIDARG;
    }
    HRESULT Result =
        buildStateObject(Type, NumSubobjects, Subobjects, Parent, *Pending);
    if (FAILED(Result)) {
      std::fprintf(stderr, "FeMe WARP state object creation failed: 0x%08x\n",
                   unsigned(Result));
      return Result;
    }
    auto *Object = new (Handle.pDrvPrivate) StateObject;
    Object->Owner = Owner;
    Object->Type = Pending->Type;
    Object->Flags = Pending->Flags;
    Object->Shaders = std::move(Pending->Shaders);
    Object->GenericPrograms = std::move(Pending->GenericPrograms);
    Object->HitGroups = std::move(Pending->HitGroups);
    Object->HasShaderConfig = Pending->HasShaderConfig;
    Object->HasPipelineConfig = Pending->HasPipelineConfig;
    Object->MaxPayloadSize = Pending->MaxPayloadSize;
    Object->MaxAttributeSize = Pending->MaxAttributeSize;
    Object->MaxRecursionDepth = Pending->MaxRecursionDepth;
    Object->PipelineFlags = Pending->PipelineFlags;
    Object->Pipeline = std::exchange(Pending->Pipeline, nullptr);
    Object->LocalRoots = std::move(Pending->LocalRoots);
    Object->Programs = std::move(Pending->Programs);
    Object->Libraries = std::move(Pending->Libraries);
    Object->Charge.swap(Charge);
    Object->Next = StateObjects;
    StateObjects = Object;
  }
  ++Owner->LivePipelines;
  return S_OK;
}

HRESULT APIENTRY createStateObject(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATE_STATE_OBJECT_0054 *Args,
    D3D12DDI_HSTATEOBJECT_0054 Handle, D3D12DDI_HRTSTATEOBJECT_0054) {
  if (!Args)
    return E_INVALIDARG;
  return createStateObjectFrom(Device, Args->Type, Args->NumSubobjects,
                               Args->pSubobjects, nullptr, Handle);
}

HRESULT APIENTRY addToStateObject(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_ADD_TO_STATE_OBJECT_0072 *Args,
    D3D12DDI_HSTATEOBJECT_0054 Handle, D3D12DDI_HRTSTATEOBJECT_0054) {
  if (!Args || !Args->StateObjectToGrowFrom.pDrvPrivate)
    return E_INVALIDARG;
  return createStateObjectFrom(Device, Args->Type, Args->NumSubobjects,
                               Args->pSubobjects,
                               Args->StateObjectToGrowFrom.pDrvPrivate, Handle);
}

void APIENTRY destroyStateObject(D3D12DDI_HDEVICE Device,
                                 D3D12DDI_HSTATEOBJECT_0054 Handle) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  CommandObjectAccess Access;
  auto **Entry = findCommandObject(StateObjects, Handle.pDrvPrivate);
  auto *State = *Entry;
  if (!Owner || !State || State->Owner != Owner) {
    Access.unlock();
    reportError(Device, E_INVALIDARG);
    return;
  }
  *Entry = State->Next;
  // Recorded work retains the runtime pipeline, so destruction is safe
  // while the object is still in flight.
  State->~StateObject();
  --Owner->LivePipelines;
}

void *APIENTRY getShaderIdentifier(D3D12DDI_HSTATEOBJECT_0054 Handle,
                                   LPCWSTR Name) {
  CommandObjectAccess Access;
  auto *State = findStateObject(Handle.pDrvPrivate);
  if (!State || !Name)
    return nullptr;
  auto Wanted = unmangledExportName(Name);
  for (auto &Shader : State->Shaders)
    if (Shader.Name == Wanted)
      return Shader.Identifier.data();
  for (auto &Group : State->HitGroups)
    if (Group.Name == Wanted)
      return Group.Identifier.data();
  return nullptr;
}

const WorkGraphProgram *findProgram(const StateObject *State, LPCWSTR Name) {
  if (!State || !Name)
    return nullptr;
  for (const auto &Program : State->Programs)
    if (Program->Name == Name)
      return Program.get();
  return nullptr;
}

// Like stock, an unknown program has an all-zero identifier (B7).
D3D12DDI_PROGRAM_IDENTIFIER_0108 APIENTRY
getProgramIdentifier(D3D12DDI_HSTATEOBJECT_0054 Handle, LPCWSTR Name) {
  CommandObjectAccess Access;
  const auto *Object = findStateObject(Handle.pDrvPrivate);
  if (const auto *Program = findProgram(Object, Name))
    return programIdentifier(*Program);
  if (Object && Name)
    for (const auto &Program : Object->GenericPrograms)
      if (Program->Name == Name)
        return programIdentifier(*Program);
  return D3D12DDI_PROGRAM_IDENTIFIER_0108{};
}

// FeMe's own sizes (WG-D3, B8): every graph runs at the minimum, and an
// unknown program reports zeros.
void APIENTRY getWorkGraphMemoryRequirements(
    D3D12DDI_HSTATEOBJECT_0054 Handle, LPCWSTR Name,
    D3D12DDI_WORK_GRAPH_MEMORY_REQUIREMENTS_0108 *Requirements) {
  if (!Requirements)
    return;
  *Requirements = {};
  CommandObjectAccess Access;
  if (const auto *Program =
          findProgram(findStateObject(Handle.pDrvPrivate), Name)) {
    Requirements->MinSizeInBytes = Program->Memory.MinSizeInBytes;
    Requirements->MaxSizeInBytes = Program->Memory.MaxSizeInBytes;
    Requirements->SizeGranularityInBytes =
        static_cast<UINT>(Program->Memory.SizeInBytesGranularity);
  }
}

// Like stock, FeMe needs no application-managed stack: shader stack sizes
// are 0 and the pipeline stack size is whatever was last set.
UINT APIENTRY getShaderStackSize(D3D12DDI_HSTATEOBJECT_0054, LPCWSTR) {
  return 0;
}

UINT APIENTRY getPipelineStackSize(D3D12DDI_HSTATEOBJECT_0054 Handle) {
  CommandObjectAccess Access;
  auto *State = findStateObject(Handle.pDrvPrivate);
  return State ? State->StackSize.load() : 0;
}

void APIENTRY setPipelineStackSize(D3D12DDI_HSTATEOBJECT_0054 Handle,
                                   UINT Bytes) {
  CommandObjectAccess Access;
  if (auto *State = findStateObject(Handle.pDrvPrivate))
    State->StackSize = Bytes;
}

SIZE_T APIENTRY
pipelineLibrarySize(D3D12DDI_HDEVICE Device,
                    const D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *Args) {
  if (!Args || (Args->InitialDataSize && !Args->pInitialData)) {
    reportError(Device, E_INVALIDARG);
    return 0;
  }
  return sizeof(PipelineLibrary);
}

// FeMe serializes no driver data and, like stock, ignores any driver blob it
// is handed; the runtime validates and replays the library contents itself.
HRESULT APIENTRY
createPipelineLibrary(D3D12DDI_HDEVICE Device,
                      const D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *Args,
                      D3D12DDI_HPIPELINELIBRARY Library) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Args || !Library.pDrvPrivate ||
      (Args->InitialDataSize && !Args->pInitialData))
    return E_INVALIDARG;
  if (HRESULT Result = Owner->QueueRemovalResult.load(); FAILED(Result))
    return Result;
  feme::probe::WarpMemoryReservation Charge;
  if (HRESULT Result = Charge.reserve(sizeof(PipelineLibrary)); FAILED(Result))
    return Result;
  AcquireSRWLockExclusive(&PipelineLibraryLock);
  if (*findPipelineLibrary(Library.pDrvPrivate)) {
    ReleaseSRWLockExclusive(&PipelineLibraryLock);
    return E_INVALIDARG;
  }
  auto *State =
      new (Library.pDrvPrivate) PipelineLibrary{PipelineLibraries, Owner};
  State->Charge.swap(Charge);
  PipelineLibraries = State;
  ++Owner->LiveImmutableStates;
  ReleaseSRWLockExclusive(&PipelineLibraryLock);
  return S_OK;
}

void APIENTRY destroyPipelineLibrary(D3D12DDI_HDEVICE Device,
                                     D3D12DDI_HPIPELINELIBRARY Library) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  AcquireSRWLockExclusive(&PipelineLibraryLock);
  auto **Entry = findPipelineLibrary(Library.pDrvPrivate);
  auto *State = *Entry;
  if (!Owner || !State || State->Owner != Owner) {
    ReleaseSRWLockExclusive(&PipelineLibraryLock);
    reportError(Device, E_INVALIDARG);
    return;
  }
  *Entry = State->Next;
  State->~PipelineLibrary();
  --Owner->LiveImmutableStates;
  ReleaseSRWLockExclusive(&PipelineLibraryLock);
}

// Stock WARP records nothing for a stored pipeline; the runtime keeps the
// descriptor and recreates the pipeline on load.
HRESULT APIENTRY addPipelineToLibrary(D3D12DDI_HDEVICE Device,
                                      D3D12DDI_HPIPELINELIBRARY Library,
                                      D3D12DDI_HPIPELINESTATE Pipeline, UINT) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !isLivePipelineLibrary(Owner, Library))
    return E_INVALIDARG;
  CommandObjectAccess Access;
  const auto *State = *findCommandObject(Pipelines, Pipeline.pDrvPrivate);
  return State && State->Owner == Owner ? S_OK : E_INVALIDARG;
}

SIZE_T APIENTRY serializedLibrarySize(D3D12DDI_HDEVICE Device,
                                      D3D12DDI_HPIPELINELIBRARY Library) {
  if (!isLivePipelineLibrary(
          static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate),
          Library))
    reportError(Device, E_INVALIDARG);
  return 0;
}

HRESULT APIENTRY serializeLibrary(D3D12DDI_HDEVICE Device,
                                  D3D12DDI_HPIPELINELIBRARY Library, void *) {
  return isLivePipelineLibrary(
             static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate),
             Library)
             ? S_OK
             : E_INVALIDARG;
}

HRESULT validateFence(const D3D12DDIARG_CREATE_FENCE *Args) {
  if (!Args || Args->FenceCount != 1 || !Args->Fences)
    return E_INVALIDARG;
  const auto &Fence = Args->Fences[0];
  if ((Fence.FenceValue.BaseAddress & 7) ||
      (Fence.FenceMonitoredValue.BaseAddress & 7) ||
      (Fence.Flags != D3D12DDI_FENCE_FLAG_NONE &&
       Fence.Flags != D3D12DDI_FENCE_FLAG_BOTTOM_OF_PIPE))
    return E_INVALIDARG;
  return S_OK;
}

SIZE_T APIENTRY fenceSize(D3D12DDI_HDEVICE Device,
                          const D3D12DDIARG_CREATE_FENCE *Args) {
  HRESULT Result = validateFence(Args);
  if (FAILED(Result)) {
    reportError(Device, Result);
    return 0;
  }
  // The runtime owns the monitored placements and all fence operations.
  return 0;
}

HRESULT APIENTRY createFence(D3D12DDI_HDEVICE Device, D3D12DDI_HFENCE,
                             const D3D12DDIARG_CREATE_FENCE *Args) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner)
    return E_INVALIDARG;
  HRESULT Result = validateFence(Args);
  if (FAILED(Result))
    return Result;
  CommandObjectAccess Access;
  ++Owner->LiveFences;
  return S_OK;
}

void APIENTRY destroyFence(D3D12DDI_HDEVICE Device, D3D12DDI_HFENCE) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  CommandObjectAccess Access;
  if (!Owner || !Owner->LiveFences.load()) {
    Access.unlock();
    reportError(Device, E_INVALIDARG);
    return;
  }
  --Owner->LiveFences;
}

struct SubmissionCell;
struct CommandQueue {
  feme::probe::WarpDeviceState *Owner;
  D3D12DDI_COMMAND_QUEUE_FLAGS Flags;
  SRWLOCK Lock = SRWLOCK_INIT;
  D3D12DDI_HRTCOMMANDQUEUE Runtime{};
  HANDLE Context = nullptr;
  UINT64 Buffer = 0;
  UINT64 BufferSize = 0;
  D3DKMT_HANDLE ReadyFence = 0;
  D3DKMT_HANDLE DoneFence = 0;
  volatile UINT64 *ReadyValue = nullptr;
  volatile UINT64 *DoneValue = nullptr;
  HANDLE ReadyEvent = nullptr;
  HANDLE RemovalEvent = nullptr;
  HANDLE Worker = nullptr;
  CONDITION_VARIABLE WorkAvailable = CONDITION_VARIABLE_INIT;
  SubmissionCell *Cells = nullptr;
  UINT64 Submitted = 0;
  UINT64 Completed = 0;
  bool Stopping = false;
  std::atomic<HRESULT> Failure{S_OK};
  UINT64 ComputeInvocations = 0;
  FeMeWarpGraphicsStatistics GraphicsStatistics{};
  // Open occlusion and pipeline-statistics queries; draws gather graphics
  // statistics only while one is open.
  UINT ActiveGraphicsQueries = 0;
  std::array<FeMeWarpStreamOutputStatistics, 4> StreamOutputStatistics{};
  // SetViewInstanceMask's value: like stock, queue state that each list
  // inherits from the lists executed before it.
  UINT ViewInstanceMask = 0;
  CommandQueue *Next = nullptr;
  feme::probe::WarpMemoryReservation Charge{};
};

CommandQueue *CommandQueues = nullptr;

CommandQueue **findCommandQueue(D3D12DDI_HCOMMANDQUEUE Handle) {
  return findCommandObject(CommandQueues, Handle.pDrvPrivate);
}

CommandQueue *lookupCommandQueue(D3D12DDI_HCOMMANDQUEUE Handle) {
  AcquireSRWLockShared(&CommandObjectLock);
  auto *State = *findCommandQueue(Handle);
  ReleaseSRWLockShared(&CommandObjectLock);
  return State;
}

DWORD WINAPI runQueue(void *Argument);

struct CommandRecorder {
  feme::probe::WarpDeviceState *Owner;
  D3D12DDI_COMMAND_QUEUE_FLAGS Flags;
  PoolEpoch *Target = nullptr;
  bool InUse = false;
  CommandRecorder *Next = nullptr;
  feme::probe::WarpMemoryReservation Charge{};
};

CommandRecorder *CommandRecorders = nullptr;

struct PredicationState {
  D3D12DDI_HRESOURCE Resource{};
  UINT64 Offset = 0;
  D3D12DDI_PREDICATION_OP Operation = D3D12DDI_PREDICATION_OP_EQUAL_ZERO;
};

/// Immutable recording identities; execution rebuilds descriptors from live
/// slots without overwriting these addresses, registers or constant offsets.
struct RecordedBinding {
  UINT Namespace = 0;
  UINT Space = 0;
  UINT Register = 0;
  UINT64 TableDescriptor = 0;
  UINT64 Address = 0;
  UINT ConstantOffset = 0;
  UINT ConstantCount = 0;
  bool IndirectAddress = false;
  UINT IndirectOffset = 0;
  UINT Class = UINT_MAX;
  UINT Kind = UINT_MAX;
  UINT StructuredStride = 0;
  UINT ImageKind = 0;
  UINT SamplerMode = UINT_MAX;
  UINT ComponentType = 0;
  bool RuntimeExtent = false;
  // A runtime-sized table range of this many registers from Register, whose
  // TableDescriptor is the first slot. Execution binds only its written slots.
  UINT RangeCount = 0;
  // One slot of the heap seen by SM 6.6 heap-direct indexing (see
  // FeMeWarpDescriptorHeapSpace).
  bool HeapEntry = false;
  // A table register past the end of its bound heap, with TableDescriptor
  // the table's base. Like stock WARP, this is only an error if the shader
  // reads it, which sees an invalid descriptor.
  bool OutOfHeap = false;
  // Root constants read from elsewhere than the command's RootConstants:
  // a shader record's local arguments.
  const UINT *ConstantData = nullptr;
};

struct BufferAccessSpan {
  D3D12DDI_HRESOURCE Resource{};
  UINT64 Address = 0;
  UINT64 Offset = 0;
  D3D12DDI_HRESOURCE CounterResource{};
  UINT64 CounterOffset = 0;
  bool UnorderedAccess = false;
  bool InlineConstants = false;
  // An acceleration-structure binding's one element: its GPU address.
  UINT64 AccelerationStructure = 0;
};

struct DispatchBindings {
  FeMeWarpDispatchDesc Dispatch;
  FeMeWarpBindingStorage<FeMeWarpBufferBinding> Buffers;
  FeMeWarpBindingStorage<FeMeWarpImageBinding> Images;
  FeMeWarpBindingStorage<D3D12DDI_HRESOURCE> ImageResources;
  FeMeWarpBindingStorage<FeMeWarpSamplerBinding> Samplers;
  std::array<FeMeWarpBindingStorage<HRESULT>, 3> DescriptorErrors;
  std::array<UINT, MaxRootDwords> RootConstants{};
  feme::probe::WarpBufferAccess *Access = nullptr;
  feme::probe::WarpDeviceState *Owner = nullptr;
  // Pixel-shader reads require PIXEL_SHADER_RESOURCE instead.
  bool PixelStage = false;
  FeMeWarpRTResolver RayResolver;
  FeMeWarpBindingStorage<BufferAccessSpan> BufferAccess;
  FeMeWarpBindingStorage<
      std::array<FeMeWarpImageMipLayout, FeMeWarpMaxImageMipLevels>>
      ImageLayouts;

  void reset() {
    std::array<UINT, 3> Groups{Dispatch.GroupCount[0], Dispatch.GroupCount[1],
                               Dispatch.GroupCount[2]};
    Dispatch = {};
    std::copy(Groups.begin(), Groups.end(), Dispatch.GroupCount);
    auto Clear = [](auto &Storage) {
      for (std::size_t I = 0; I < Storage.size(); ++I)
        Storage[I] = {};
    };
    Clear(Buffers);
    Clear(Images);
    Clear(ImageResources);
    Clear(Samplers);
    Clear(BufferAccess);
    Clear(ImageLayouts);
    for (auto &Errors : DescriptorErrors)
      Clear(Errors);
    RootConstants = {};
    Access = nullptr;
    Owner = nullptr;
    PixelStage = false;
  }

  static std::int32_t validateExecutionState(void *Context) {
    auto &Prepared = *static_cast<DispatchBindings *>(Context);
    return Prepared.Owner ? Prepared.Owner->QueueRemovalResult.load()
                          : E_INVALIDARG;
  }

  static std::int32_t validateDescriptorBinding(void *Context,
                                                std::uint32_t Class,
                                                std::uint32_t Index) {
    auto &Prepared = *static_cast<DispatchBindings *>(Context);
    if (auto Result = validateExecutionState(Context))
      return Result;
    if (Class >= Prepared.DescriptorErrors.size() ||
        Index >= Prepared.DescriptorErrors[Class].size())
      return E_INVALIDARG;
    return Prepared.DescriptorErrors[Class][Index];
  }

  static std::int32_t validateBufferAccess(void *Context, std::uint32_t Index,
                                           std::uint64_t Offset,
                                           std::uint64_t Size,
                                           std::uint32_t Flags) {
    auto &Prepared = *static_cast<DispatchBindings *>(Context);
    if (!Prepared.Access || Index >= Prepared.Dispatch.BufferCount ||
        (Flags & ~1u))
      return E_INVALIDARG;
    if (auto Result = validateExecutionState(Context))
      return Result;
    const auto &Span = Prepared.BufferAccess[Index];
    auto Usage = Prepared.Buffers[Index].Namespace == 3
                     ? D3D12DDI_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER
                 : Prepared.Buffers[Index].Namespace == 2
                     ? D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS
                 : Prepared.PixelStage
                     ? D3D12DDI_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
                     : D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    void *Data = nullptr;
    if (Flags & 1u) {
      if (!Span.CounterResource.pDrvPrivate ||
          Offset > std::numeric_limits<UINT64>::max() - Span.CounterOffset)
        return E_INVALIDARG;
      return Prepared.Access->range(
          Span.CounterResource, Span.CounterOffset + Offset, Size, Data, true,
          true, D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (Span.Resource.pDrvPrivate) {
      if (Offset > std::numeric_limits<UINT64>::max() - Span.Offset)
        return E_INVALIDARG;
      return Prepared.Access->range(Span.Resource, Span.Offset + Offset, Size,
                                    Data, Span.UnorderedAccess, true, Usage);
    }
    if (Span.Address) {
      if (Offset > std::numeric_limits<UINT64>::max() - Span.Address)
        return E_INVALIDARG;
      UINT64 Extent = 0;
      return Prepared.Access->address(Span.Address + Offset, Data, Extent,
                                      Span.UnorderedAccess, Size, Usage);
    }
    return Span.InlineConstants ? S_OK : E_INVALIDARG;
  }

  static std::int32_t validateImageAccess(void *Context, std::uint32_t Index,
                                          std::uint64_t Offset,
                                          std::uint64_t Size,
                                          std::uint32_t Flags) {
    auto &Prepared = *static_cast<DispatchBindings *>(Context);
    if (!Prepared.Access || Index >= Prepared.Dispatch.ImageCount || Flags ||
        !Prepared.ImageResources[Index].pDrvPrivate)
      return E_INVALIDARG;
    if (auto Result = validateExecutionState(Context))
      return Result;
    void *Data = nullptr;
    return Prepared.Access->resourceRange(
        Prepared.ImageResources[Index], Offset, Size, Data, true,
        Prepared.Images[Index].Namespace == 2
            ? D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS
        : Prepared.PixelStage
            ? D3D12DDI_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
            : D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  }
};

// One descriptor an execution binds: a fixed binding, or one written slot of
// a runtime-sized range binding.
struct BindingEntry {
  UINT Binding = 0;
  UINT Register = 0;
  DescriptorSlot *Slot = nullptr;
};

struct DispatchWorkspace {
  feme::probe::WarpMemoryReservation Charge{};
  std::atomic<UINT> References{1};
  SRWLOCK Lock = SRWLOCK_INIT;
  DispatchBindings Prepared;
  FeMeWarpBindingStorage<BindingEntry> Entries;
  // Runtime-sized ranges grow Entries and Prepared's arrays at execution.
  bool RangeBindings = false;
  feme::probe::WarpMemoryReservation EntriesCharge{}, RangeCharge{};
  void *CompilerWorkspace = nullptr;

  ~DispatchWorkspace() {
    FeMeWarpDestroyComputeDispatchWorkspace(CompilerWorkspace);
  }
};

void releaseDispatchWorkspace(DispatchWorkspace *Workspace) {
  if (!Workspace || --Workspace->References)
    return;
  feme::probe::WarpMemoryReservation Charge;
  Charge.swap(Workspace->Charge);
  delete Workspace;
}

class DispatchWorkspaceAccess {
  DispatchWorkspace *Workspace;

public:
  explicit DispatchWorkspaceAccess(DispatchWorkspace *Storage)
      : Workspace(Storage) {
    if (Workspace)
      AcquireSRWLockExclusive(&Workspace->Lock);
  }
  DispatchWorkspaceAccess(const DispatchWorkspaceAccess &) = delete;
  DispatchWorkspaceAccess &operator=(const DispatchWorkspaceAccess &) = delete;
  ~DispatchWorkspaceAccess() {
    if (Workspace)
      ReleaseSRWLockExclusive(&Workspace->Lock);
  }
};

/// A root-constant argument. An incrementing constant reads no argument
/// bytes; it takes the command's index within the ExecuteIndirect call.
struct IndirectConstantArgument {
  UINT SourceOffset = 0;
  UINT ConstantOffset = 0;
  UINT ConstantCount = 0;
  bool Incrementing = false;
};

struct IndirectBufferArgument {
  UINT RootParameterIndex = 0;
  UINT SourceOffset = 0;
};

struct IndirectVertexBufferArgument {
  UINT Slot = 0;
  UINT SourceOffset = 0;
};

/// A command signature's packed record. DispatchOffset locates the terminal
/// DISPATCH, DRAW, DRAW_INDEXED, DISPATCH_MESH or DISPATCH_RAYS arguments named
/// by Terminal.
struct IndirectDispatchLayout {
  UINT64 RootIdentity = 0;
  D3D12DDI_INDIRECT_ARGUMENT_TYPE Terminal =
      D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH;
  UINT DispatchOffset = 0;
  UINT ConstantArgumentCount = 0;
  std::array<IndirectConstantArgument, MaxRootParameters> Constants{};
  UINT BufferArgumentCount = 0;
  std::array<IndirectBufferArgument, MaxRootParameters> Buffers{};
  UINT VertexBufferArgumentCount = 0;
  std::array<IndirectVertexBufferArgument, FeMeWarpMaxVertexBuffers>
      VertexBuffers{};
  bool HasIndexBuffer = false;
  UINT IndexBufferOffset = 0;
};

struct RecordedCommand;

template <typename T>
HRESULT allocateBindingStorage(FeMeWarpBindingStorage<T> &Storage,
                               feme::probe::WarpMemoryReservation &Charge,
                               std::size_t Count) {
  feme::probe::WarpMemoryReservation Pending;
  HRESULT Result = S_OK;
  if (!Storage.allocate(Count, [&](std::size_t Bytes) {
        if (Bytes)
          Result = Pending.reserve(Bytes);
        return SUCCEEDED(Result);
      }))
    return FAILED(Result) ? Result : E_OUTOFMEMORY;
  Charge.swap(Pending);
  return S_OK;
}

template <typename T>
HRESULT growBindingStorage(FeMeWarpBindingStorage<T> &Storage,
                           feme::probe::WarpMemoryReservation &Charge,
                           std::size_t Used) {
  feme::probe::WarpMemoryReservation Pending;
  HRESULT Result = S_OK;
  if (!Storage.grow(Used, [&](std::size_t Bytes) {
        if (Bytes)
          Result = Pending.reserve(Bytes);
        return SUCCEEDED(Result);
      }))
    return FAILED(Result) ? Result : E_OUTOFMEMORY;
  Charge.swap(Pending);
  return S_OK;
}

struct UAVClear {
  D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 View{};
  UINT64 BufferOffset = 0;
  UINT64 BufferSize = 0;
  std::array<std::uint8_t, 16> Value{};
  UINT ElementSize = sizeof(UINT32);
  FeMeWarpBindingStorage<D3D12DDI_RECT> Rects;
};

HRESULT clearPayloadBytes(std::size_t Count, UINT64 &Bytes) {
  if (Count > (std::numeric_limits<SIZE_T>::max() - sizeof(UAVClear)) /
                  sizeof(D3D12DDI_RECT))
    return E_OUTOFMEMORY;
  Bytes = sizeof(UAVClear) + Count * sizeof(D3D12DDI_RECT);
  return S_OK;
}

/// One tightly pitched render-target or depth-stencil subresource,
/// snapshotted from an RTV or DSV. ReadOnly holds DSV read-only flags.
struct RenderTargetBinding {
  D3D12DDI_HRESOURCE Resource{};
  DXGI_FORMAT Format = DXGI_FORMAT_UNKNOWN;
  UINT Width = 0;
  UINT Height = 0;
  UINT RowPitch = 0;
  UINT64 Offset = 0;
  UINT ReadOnly = 0;
  // The selected mip and slices. A nonzero SlicePitch steps 3D W slices
  // within one subresource.
  UINT Mip = 0;
  UINT FirstSlice = 0;
  UINT Slices = 1;
  UINT SlicePitch = 0;
  // Samples interleave within each texel of RowPitch.
  UINT Samples = 1;
  // The selected plane of a planar video resource.
  UINT Plane = 0;
};

/// Conventional-draw state captured at record time.
struct GraphicsBindings {
  D3D12DDI_PRIMITIVE_TOPOLOGY Topology = D3D12DDI_PRIMITIVE_TOPOLOGY_UNDEFINED;
  std::array<D3D12DDI_VERTEX_BUFFER_VIEW, FeMeWarpMaxVertexBuffers>
      VertexBuffers{};
  D3D12DDI_INDEX_BUFFER_VIEW IndexBuffer{};
  UINT ViewportCount = 0;
  std::array<D3D12DDI_VIEWPORT, FeMeWarpMaxViewports> Viewports{};
  UINT ScissorCount = 0;
  std::array<D3D12DDI_RECT, FeMeWarpMaxViewports> Scissors{};
  UINT TargetCount = 0;
  std::array<RenderTargetBinding, FeMeWarpMaxRenderTargets> Targets{};
  std::array<float, 4> BlendFactor{1.0f, 1.0f, 1.0f, 1.0f};
  bool HasDepth = false;
  RenderTargetBinding Depth{};
  UINT StencilRef = 0;
  UINT BackStencilRef = 0;
  // The bound pipeline's depth bias and strip cut, or RSSetDepthBias' and
  // IASetIndexBufferStripCutValue's values when they were set after it.
  float DepthBias[3] = {};
  UINT StripCut = 0;
  // OMSetDepthBounds' values; the runtime initializes each list to [0, 1].
  float DepthBounds[2] = {0.0f, 1.0f};
  // RSSetShadingRate's base rate. Like stock at tier 1, the combiners are
  // ignored.
  UINT ShadingRate = 0;
  std::array<D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW, 4> StreamOutput{};
  // SetSamplePositions' pattern; a zero count keeps the pipeline's.
  UINT SamplePositionCount = 0;
  UINT SamplePositionPixels = 0;
  std::int8_t SamplePositions[4 * FeMeWarpMaxSamplePositions][2] = {};
};

/// A recorded draw or render-target or depth-stencil clear. Draws retain their
/// pipeline. Depth-stencil clears hold the float depth and the stencil byte
/// in Value.
struct GraphicsCommand {
  GraphicsBindings Bindings{};
  void *Pipeline = nullptr;
  bool StreamOutput = false;
  bool Indexed = false;
  // A DispatchMesh and its thread-group counts.
  bool Mesh = false;
  UINT MeshGroups[3] = {};
  UINT CountPerInstance = 0;
  UINT InstanceCount = 0;
  UINT StartVertexOrIndex = 0;
  INT BaseVertex = 0;
  UINT StartInstance = 0;
  std::array<std::uint8_t, 16> Value{};
  UINT ElementSize = 0;
  UINT ClearFlags = 0;
  FeMeWarpBindingStorage<D3D12DDI_RECT> Rects;

  ~GraphicsCommand() {
    if (Pipeline)
      FeMeWarpDestroyGraphicsPipeline(Pipeline);
  }
};

#ifdef FEME_WARP_DDI_0122
// ConvertLinearAlgebraMatrix with the preview stock WARP's semantics: FP8 in
// an optimal layout is stored as FP16, floats convert through FP32 with
// round-to-nearest-even, float-to-integer rounds to nearest even, and integer
// results saturate. Offsets and extents are computed in 64 bits and checked
// against the resources before anything is touched.
namespace linalg {
using DataType = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_0115;
using MatrixLayout = D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_0115;

UINT componentBytes(DataType Type) {
  switch (Type) {
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT8:
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT8:
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E4M3FN:
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E5M2:
    return 1;
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT16:
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT16:
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT16:
    return 2;
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT32:
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT32:
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT32:
    return 4;
  default:
    return 0;
  }
}

bool validLayout(MatrixLayout Layout) {
  return UINT(Layout) <=
         UINT(D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_OUTER_PRODUCT_OPTIMAL);
}

bool optimalLayout(MatrixLayout Layout) {
  return Layout == D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_MUL_OPTIMAL ||
         Layout == D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_OUTER_PRODUCT_OPTIMAL;
}

bool isF8(DataType Type) {
  return Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E4M3FN ||
         Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E5M2;
}

bool isFloat(DataType Type) {
  return isF8(Type) || Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT16 ||
         Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT32;
}

bool isUnsigned(DataType Type) {
  return Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT8 ||
         Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT16 ||
         Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT32;
}

// Optimal layouts hold FP8 matrices as FP16.
DataType storedType(DataType Type, MatrixLayout Layout) {
  return isF8(Type) && optimalLayout(Layout)
             ? D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT16
             : Type;
}

/// A sign, ExpBits exponent and FracBits fraction format. HasInf is false for
/// E4M3FN, whose top exponent holds normal numbers and whose only NaN is
/// S.1111.111.
template <unsigned FracBits, unsigned ExpBits, bool HasInf> struct SmallFloat {
  static constexpr UINT32 Bias = (1u << (ExpBits - 1)) - 1;
  static constexpr UINT32 FracMask = (1u << FracBits) - 1;
  static constexpr UINT32 ExpMask = ((1u << ExpBits) - 1) << FracBits;
  static constexpr unsigned SignBit = FracBits + ExpBits;
  static constexpr unsigned Shift = 23 - FracBits;
  static constexpr UINT32 Rebias = (127 - Bias) << 23;
  static constexpr UINT32 MaxN = HasInf
                                     ? (ExpMask - (1u << FracBits)) | FracMask
                                     : ExpMask | (FracMask - 1);
  // The largest finite narrow value and the narrow minimum normal, as FP32.
  static constexpr UINT32 MaxW = (MaxN << Shift) + Rebias;
  static constexpr UINT32 MinNormW = (128 - Bias) << 23;

  static UINT32 pack(UINT32 Wide) {
    UINT32 Sign = (Wide >> 31) << SignBit;
    UINT32 Abs = Wide & 0x7FFFFFFF;
    if (Abs > 0x7F800000) {
      if constexpr (!HasInf) {
        return Sign | ExpMask | FracMask;
      } else {
        // Fold the fraction so that narrow-wide-narrow keeps the payload.
        UINT32 Frac = Abs & 0x7FFFFF, Folded = Frac;
        for (int Bits = int(Shift); Bits > 0; Bits -= int(FracBits))
          Folded |= Frac >> Bits;
        return Sign | ExpMask | (Folded & FracMask);
      }
    }
    if (Abs > MaxW) {
      if constexpr (!HasInf) {
        return Sign | MaxN;
      } else {
        // Round to nearest even past the maximum: ties go to infinity.
        constexpr UINT32 NextBinadeW = ((ExpMask >> FracBits) - Bias + 127)
                                       << 23;
        constexpr UINT32 TieW = MaxW + ((NextBinadeW - MaxW) >> 1);
        return Sign | (Abs >= TieW ? ExpMask : MaxN);
      }
    }
    if (Abs >= MinNormW) {
      UINT32 Narrow = (Abs >> Shift) - (Rebias >> Shift);
      UINT32 Guard = (Abs >> (Shift - 1)) & 1;
      UINT32 Sticky = (Abs & ((1u << (Shift - 1)) - 1)) != 0;
      return Sign | (Narrow + (Guard & (Sticky | Narrow)));
    }
    // Denormal or zero: the value is ValueW * 2^PowerW.
    int PowerW = -149;
    UINT32 ValueW = Abs;
    if (Abs > 0x7FFFFF) {
      PowerW = int(Abs >> 23) - 150;
      ValueW = (Abs & 0x7FFFFF) | 0x800000;
    }
    constexpr int PowerN = 1 - int(Bias) - int(FracBits);
    int Diff = PowerN - PowerW;
    UINT32 Narrow = Diff <= 23 ? ValueW >> Diff : 0;
    UINT32 Guard = 0, Sticky = 0;
    if (Diff >= 1 && Diff <= 24) {
      Guard = (ValueW >> (Diff - 1)) & 1;
      Sticky = (ValueW & ((1u << (Diff - 1)) - 1)) != 0;
    }
    return Sign | (Narrow + (Guard & (Sticky | Narrow)));
  }

  static UINT32 unpack(UINT32 Narrow) {
    UINT32 Sign = ((Narrow >> SignBit) & 1) << 31;
    UINT32 Abs = Narrow & (ExpMask | FracMask);
    if (!Abs)
      return Sign;
    if (Abs <= FracMask) {
      unsigned Msb = 0;
      while (Abs >> (Msb + 1))
        ++Msb;
      UINT32 Exponent = UINT32(int(Msb) + 1 - int(Bias) - int(FracBits) + 127);
      return Sign | (Exponent << 23) | ((Abs << (23 - Msb)) & 0x7FFFFF);
    }
    if constexpr (!HasInf) {
      if (Abs == (ExpMask | FracMask))
        return Sign | 0x7FFFFFFF;
    } else if (Abs >= ExpMask) {
      return Sign | 0x7F800000 | ((Abs & FracMask) << Shift);
    }
    return Sign | ((Abs << Shift) + Rebias);
  }
};
using Half = SmallFloat<10, 5, true>;
using E4M3 = SmallFloat<3, 4, false>;
using E5M2 = SmallFloat<2, 5, true>;

template <typename T> T load(const unsigned char *Data) {
  T Value;
  std::memcpy(&Value, Data, sizeof(T));
  return Value;
}

template <typename T> void store(unsigned char *Data, T Value) {
  std::memcpy(Data, &Value, sizeof(T));
}

UINT32 readFloat(const unsigned char *Data, DataType Type) {
  switch (Type) {
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT16:
    return Half::unpack(load<UINT16>(Data));
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E4M3FN:
    return E4M3::unpack(load<UINT8>(Data));
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E5M2:
    return E5M2::unpack(load<UINT8>(Data));
  default:
    return load<UINT32>(Data);
  }
}

void writeFloat(unsigned char *Data, DataType Type, UINT32 Bits) {
  switch (Type) {
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT16:
    store(Data, UINT16(Half::pack(Bits)));
    break;
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E4M3FN:
    store(Data, UINT8(E4M3::pack(Bits)));
    break;
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E5M2:
    store(Data, UINT8(E5M2::pack(Bits)));
    break;
  default:
    store(Data, Bits);
    break;
  }
}

// Integers widen to 64 bits; UINT32 sources keep their unsigned value.
INT64 readInt(const unsigned char *Data, DataType Type) {
  switch (Type) {
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT8:
    return load<INT8>(Data);
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT8:
    return load<UINT8>(Data);
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT16:
    return load<INT16>(Data);
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT16:
    return load<UINT16>(Data);
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT32:
    return load<INT32>(Data);
  default:
    return load<UINT32>(Data);
  }
}

void writeIntSaturated(unsigned char *Data, DataType Type, INT64 Value) {
  auto Clamp = [&](INT64 Low, INT64 High) {
    return Value < Low ? Low : Value > High ? High : Value;
  };
  switch (Type) {
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT8:
    store(Data, INT8(Clamp(INT8_MIN, INT8_MAX)));
    break;
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT8:
    store(Data, UINT8(Clamp(0, UINT8_MAX)));
    break;
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT16:
    store(Data, INT16(Clamp(INT16_MIN, INT16_MAX)));
    break;
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT16:
    store(Data, UINT16(Clamp(0, UINT16_MAX)));
    break;
  case D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT32:
    store(Data, INT32(Clamp(INT32_MIN, INT32_MAX)));
    break;
  default:
    store(Data, UINT32(Clamp(0, UINT32_MAX)));
    break;
  }
}

// Round to nearest even and saturate to 32 bits; NaN becomes 0. Narrower
// destinations then saturate again.
INT64 floatToInt(UINT32 Bits, bool Unsigned) {
  float Value;
  std::memcpy(&Value, &Bits, sizeof(Value));
  if (std::isnan(Value))
    return 0;
  Value = std::nearbyint(Value);
  if (Unsigned) {
    if (Value <= 0.0f)
      return 0;
    if (Value >= 4294967296.0f)
      return UINT32_MAX;
    return INT64(UINT32(Value));
  }
  if (Value >= 2147483648.0f)
    return INT32_MAX;
  if (Value <= -2147483648.0f)
    return INT32_MIN;
  return INT32(Value);
}

bool checkedMulAdd(UINT64 A, UINT64 B, UINT64 C, UINT64 &Result) {
  if (A && B > (UINT64_MAX - C) / A)
    return false;
  Result = A * B + C;
  return true;
}

/// The strides and touched extents of one conversion.
struct Plan {
  DataType Source{}, Destination{};
  UINT SourceComponent = 0, DestinationComponent = 0;
  UINT64 SourceRow = 0, SourceColumn = 0, DestinationRow = 0,
         DestinationColumn = 0;
  // Whole rows or columns are copied when the stored types match and both
  // layouts are column major or neither is.
  bool Copy = false;
  bool ByColumn = false;
  UINT64 SourceExtent = 0, DestinationExtent = 0;
};

bool validConversion(
    const D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115 &Info) {
  return componentBytes(Info.DestInfo.DestDataType) &&
         componentBytes(Info.SrcInfo.SrcDataType) &&
         validLayout(Info.DestInfo.DestLayout) &&
         validLayout(Info.SrcInfo.SrcLayout);
}

HRESULT
planConversion(const D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115 &Info,
               Plan &P) {
  if (!validConversion(Info))
    return E_INVALIDARG;
  const auto &Dst = Info.DestInfo;
  const auto &Src = Info.SrcInfo;
  P.Source = storedType(Src.SrcDataType, Src.SrcLayout);
  P.Destination = storedType(Dst.DestDataType, Dst.DestLayout);
  P.SourceComponent = componentBytes(P.Source);
  P.DestinationComponent = componentBytes(P.Destination);
  // Optimal rows are packed to 4 bytes; like stock, the source rows also
  // use the destination's column count.
  auto RowStride = [&](UINT Component, MatrixLayout Layout, UINT Stride) {
    switch (Layout) {
    case D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_ROW_MAJOR:
      return UINT64(Stride);
    case D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_COLUMN_MAJOR:
      return UINT64(Component);
    default:
      return (UINT64(Component) * Dst.NumColumns + 3) & ~UINT64(3);
    }
  };
  auto ColumnStride = [](UINT Component, MatrixLayout Layout, UINT Stride) {
    return UINT64(Layout == D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_COLUMN_MAJOR
                      ? Stride
                      : Component);
  };
  P.SourceRow = RowStride(P.SourceComponent, Src.SrcLayout, Src.SrcStride);
  P.SourceColumn =
      ColumnStride(P.SourceComponent, Src.SrcLayout, Src.SrcStride);
  P.DestinationRow =
      RowStride(P.DestinationComponent, Dst.DestLayout, Dst.DestStride);
  P.DestinationColumn =
      ColumnStride(P.DestinationComponent, Dst.DestLayout, Dst.DestStride);
  bool SourceColumns =
      Src.SrcLayout == D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_COLUMN_MAJOR;
  bool DestinationColumns =
      Dst.DestLayout == D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_COLUMN_MAJOR;
  P.Copy = P.Source == P.Destination && SourceColumns == DestinationColumns;
  P.ByColumn = SourceColumns;
  P.SourceExtent = P.DestinationExtent = 0;
  if (P.Copy) {
    UINT Count = P.ByColumn ? Dst.NumColumns : Dst.NumRows;
    UINT64 SourceStep = P.ByColumn ? P.SourceColumn : P.SourceRow;
    UINT64 DestinationStep =
        P.ByColumn ? P.DestinationColumn : P.DestinationRow;
    UINT64 Bytes = SourceStep < DestinationStep ? SourceStep : DestinationStep;
    if (!Count || !Bytes)
      return S_OK;
    if (!checkedMulAdd(SourceStep, Count - 1, Bytes, P.SourceExtent) ||
        !checkedMulAdd(DestinationStep, Count - 1, Bytes, P.DestinationExtent))
      return E_INVALIDARG;
    return S_OK;
  }
  if (!Dst.NumRows || !Dst.NumColumns)
    return S_OK;
  UINT64 SourceLast = 0, DestinationLast = 0;
  if (!checkedMulAdd(P.SourceColumn, Dst.NumColumns - 1, P.SourceComponent,
                     SourceLast) ||
      !checkedMulAdd(P.SourceRow, Dst.NumRows - 1, SourceLast,
                     P.SourceExtent) ||
      !checkedMulAdd(P.DestinationColumn, Dst.NumColumns - 1,
                     P.DestinationComponent, DestinationLast) ||
      !checkedMulAdd(P.DestinationRow, Dst.NumRows - 1, DestinationLast,
                     P.DestinationExtent))
    return E_INVALIDARG;
  return S_OK;
}

HRESULT convert(const D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115 &Info,
                const Plan &P, const void *Source, UINT64 SourceBytes,
                void *Destination, UINT64 DestinationBytes) {
  if (P.SourceExtent > SourceBytes || P.DestinationExtent > DestinationBytes)
    return E_INVALIDARG;
  if (!P.SourceExtent && !P.DestinationExtent)
    return S_OK;
  const auto *In = static_cast<const unsigned char *>(Source);
  auto *Out = static_cast<unsigned char *>(Destination);
  const auto &Dst = Info.DestInfo;
  if (P.Copy) {
    UINT Count = P.ByColumn ? Dst.NumColumns : Dst.NumRows;
    UINT64 SourceStep = P.ByColumn ? P.SourceColumn : P.SourceRow;
    UINT64 DestinationStep =
        P.ByColumn ? P.DestinationColumn : P.DestinationRow;
    UINT64 Bytes = SourceStep < DestinationStep ? SourceStep : DestinationStep;
    for (UINT64 I = 0; I < Count; ++I)
      std::memmove(Out + DestinationStep * I, In + SourceStep * I,
                   size_t(Bytes));
    return S_OK;
  }
  bool SourceFloat = isFloat(P.Source);
  bool DestinationFloat = isFloat(P.Destination);
  bool DestinationUnsigned = isUnsigned(P.Destination);
  for (UINT64 Row = 0; Row < Dst.NumRows; ++Row) {
    for (UINT64 Column = 0; Column < Dst.NumColumns; ++Column) {
      unsigned char *To =
          Out + P.DestinationRow * Row + P.DestinationColumn * Column;
      const unsigned char *From =
          In + P.SourceRow * Row + P.SourceColumn * Column;
      if (P.Source == P.Destination) {
        std::memmove(To, From, P.SourceComponent);
      } else if (SourceFloat && DestinationFloat) {
        writeFloat(To, P.Destination, readFloat(From, P.Source));
      } else if (!SourceFloat && !DestinationFloat) {
        writeIntSaturated(To, P.Destination, readInt(From, P.Source));
      } else if (SourceFloat) {
        writeIntSaturated(
            To, P.Destination,
            floatToInt(readFloat(From, P.Source), DestinationUnsigned));
      } else {
        // Integers round to FP32 first, as stock does, even when the
        // destination is narrower.
        INT64 Value = readInt(From, P.Source);
        float Wide = float(Value);
        UINT32 Bits;
        std::memcpy(&Bits, &Wide, sizeof(Bits));
        writeFloat(To, P.Destination, Bits);
      }
    }
  }
  return S_OK;
}

HRESULT executeConversion(
    feme::probe::WarpBufferAccess &Access,
    const D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115 &Info) {
  Plan P;
  HRESULT Result = planConversion(Info, P);
  void *Source = nullptr, *Destination = nullptr;
  UINT64 SourceBytes = 0, DestinationBytes = 0;
  // Like stock, the conversion does not require particular resource states.
  if (SUCCEEDED(Result) && P.SourceExtent)
    Result = Access.address(Info.DataDesc.SrcVA, Source, SourceBytes);
  if (SUCCEEDED(Result) && P.DestinationExtent)
    Result =
        Access.address(Info.DataDesc.DestVA, Destination, DestinationBytes);
  if (FAILED(Result))
    return Result;
  return convert(Info, P, Source, SourceBytes, Destination, DestinationBytes);
}

// Stock computes the size in 32 bits and wraps; FeMe saturates instead, and
// reports 0 for layouts and data types it cannot size.
void destinationInfo(
    D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_DEST_INFO_0115 &Info) {
  UINT64 Size = 0;
  switch (Info.DestLayout) {
  case D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_ROW_MAJOR:
    Size = UINT64(Info.DestStride) * Info.NumRows;
    break;
  case D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_COLUMN_MAJOR:
    Size = UINT64(Info.DestStride) * Info.NumColumns;
    break;
  case D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_MUL_OPTIMAL:
  case D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_OUTER_PRODUCT_OPTIMAL: {
    UINT64 Component =
        componentBytes(storedType(Info.DestDataType, Info.DestLayout));
    UINT64 Stride = (Component * Info.NumColumns + 3) & ~UINT64(3);
    if (!checkedMulAdd(Stride, Info.NumRows, 0, Size))
      Size = UINT64_MAX;
    break;
  }
  default:
    break;
  }
  Info.DestSize = Size > UINT_MAX ? UINT_MAX : UINT(Size);
}
} // namespace linalg
#endif

struct RecordedCommandData {
  enum class Kind {
    Dispatch,
    IndirectDispatch,
    IndirectDraw,
    Copy,
    AtomicCopy,
    UAVClear,
    Barrier,
    Predication,
    ImmediateWrite,
    Timestamp,
    BeginQuery,
    EndQuery,
    ResolveQueries,
    Draw,
    TargetClear,
    DepthClear,
    Resolve,
    ViewInstanceMask,
    TileMapping,
    CopyTiles,
    FeedbackTranscode,
    AccelerationStructureBuild,
    AccelerationStructurePostbuild,
    AccelerationStructureCopy,
    DispatchRays,
    IndirectDispatchRays,
    DispatchGraph,
    ConvertLinearAlgebraMatrix
  } Type = Kind::Dispatch;
  RecordedCommand *Next = nullptr;
  void *Pipeline = nullptr;
  // Graphics stage bindings: the borrowed draw pipeline and 0 VS, 1 PS,
  // 2 GS, 3 HS, 4 the patch-constant function, 5 DS, 6 AS and 7 MS.
  void *GraphicsPipeline = nullptr;
  UINT Stage = 0;
  UINT64 ThreadsPerGroup = 0;
  FeMeWarpDispatchDesc Dispatch;
  UINT BindingCount = 0;
  UINT RuntimeExtentCount = 0;
  UINT StaticSamplerCount = 0;
  std::array<UINT, MaxRootDwords> RootConstants{};
  D3D12DDI_HDESCRIPTORHEAP DescriptorHeap{};
  D3D12DDI_HDESCRIPTORHEAP SamplerHeap{};
  D3D12DDIARG_BUFFER_PLACEMENT Destination{};
  D3D12DDIARG_BUFFER_PLACEMENT Source{};
  UINT64 Bytes = 0;
  // Texture copies: source row bytes when they differ from Bytes, and an
  // optional per-texel walk for interleaved depth-stencil planes.
  UINT64 SourceBytes = 0;
  UINT Texels = 0;
  UINT SourceTexelStride = 0;
  UINT DestinationTexelStride = 0;
  UINT TexelBytes = 0;
  UINT TexelZeroBytes = 0;
  UINT CopyRows = 1;
  UINT CopySlices = 1;
  UINT SourceRowPitch = 0;
  UINT DestinationRowPitch = 0;
  UINT SourceSlicePitch = 0;
  UINT DestinationSlicePitch = 0;
  // Multisample resolves: the typed format, D3D12 mode, source sample count
  // and pixel width of each of CopyRows rows.
  DXGI_FORMAT ResolveFormat = DXGI_FORMAT_UNKNOWN;
  UINT ResolveMode = 0;
  UINT ResolveSamples = 0;
  UINT ResolveWidth = 0;
  // A decompressing resolve copies between resolve-state resources.
  bool ResolveStates = false;
  D3D12DDI_HRESOURCE BarrierResource{};
  D3D12DDIARG_RESOURCE_BARRIER_0022 Barrier{};
  // Enhanced (DDI 0094) barriers keep their own payload instead of Barrier.
  bool EnhancedBarrier = false;
  D3D12DDIARG_BARRIER_0094 Enhanced{};
  D3D12DDIARG_BUFFER_PLACEMENT ArgumentBuffer{};
  D3D12DDIARG_BUFFER_PLACEMENT CountBuffer{};
  UINT MaxCommandCount = 0;
  UINT ByteStride = 0;
  IndirectDispatchLayout IndirectLayout{};
  // DispatchRays: the shader tables (GPU addresses) and launch size.
  D3D12DDIARG_DISPATCH_RAYS_0054 Rays{};
  PredicationState Predicate{};
  QueryData *Queries = nullptr;
  UINT FirstQuery = 0;
  UINT QueryCount = 0;
  D3D12DDI_QUERY_TYPE QueryType = D3D12DDI_QUERY_TYPE_TIMESTAMP;
  UINT64 ImmediateAddress = 0;
  UINT32 ImmediateValue = 0;
  D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032 ImmediateMode =
      D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_DEFAULT;
#ifdef FEME_WARP_DDI_0122
  D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115 LinearAlgebra{};
#endif
  // CopyTiles: the tiled resource, its region and the copy direction; the
  // linear buffer is Destination.
  D3D12DDI_HRESOURCE TiledResource{};
  D3D12DDI_TILED_RESOURCE_COORDINATE TileStart{};
  D3D12DDI_TILE_REGION_SIZE TileSize{};
  UINT TileFlags = 0;
  // FeedbackTranscode: one subresource of a sampler feedback decode or
  // encode. Source and Destination address the map slice and the decoded
  // subresource, each accessible to the end of its resource (Bytes and
  // SourceBytes), as stock's unchecked walks run over.
  struct {
    bool Encode = false;
    bool MinMip = false;
    bool DecodedBuffer = false;
    UINT Mip = 0;
    UINT MapWidth = 0, MapHeight = 0, MapPitch = 0;
    UINT DecodedWidth = 0, DecodedHeight = 0, DecodedPitch = 0;
    D3D12DDI_RECT Rect{};
    UINT DstX = 0, DstY = 0;
  } Feedback;
};

// An OMM-linked geometry's triangles and linkage, which its desc borrows.
struct OmmTrianglesInput {
  D3D12DDI_RAYTRACING_GEOMETRY_TRIANGLES_DESC_0054 Triangles;
  D3D12DDI_RAYTRACING_GEOMETRY_OMM_LINKAGE_DESC_0110 Linkage;
};

// Acceleration-structure work: the DDI arguments with the CPU arrays they
// borrow copied into owned storage (geometry descs with their OMM triangle
// and linkage descs, the OMM array desc and histogram, postbuild descs and
// emitted source addresses).
struct AccelerationStructureCommand {
  D3D12DDIARG_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_0054 Build{};
  D3D12DDIARG_COPY_RAYTRACING_ACCELERATION_STRUCTURE_0054 Copy{};
  D3D12DDI_RAYTRACING_OPACITY_MICROMAP_ARRAY_DESC_0110 OmmArray{};
  FeMeWarpBindingStorage<
      D3D12DDI_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY_0110>
      Histogram;
  FeMeWarpBindingStorage<OmmTrianglesInput> OmmTriangles;
  FeMeWarpBindingStorage<D3D12DDI_RAYTRACING_GEOMETRY_DESC_0054> Geometries;
  FeMeWarpBindingStorage<
      D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC_0054>
      Postbuild;
  FeMeWarpBindingStorage<D3D12DDI_GPU_VIRTUAL_ADDRESS> Sources;
};

// DispatchGraph: the program and its SetProgram memory, and the inputs. CPU
// inputs are copied when recorded, compacted to the entry's record size;
// GPU inputs are read when the command executes.
struct GraphCommand {
  std::shared_ptr<const WorkGraphProgram> Program;
  D3D12DDI_GPU_VIRTUAL_ADDRESS_RANGE Backing{};
  D3D12DDI_GPU_VIRTUAL_ADDRESS_RANGE_AND_STRIDE LocalTable{};
  D3D12DDI_DISPATCH_MODE_0108 Mode = D3D12DDI_DISPATCH_MODE_NODE_CPU_INPUT_0108;
  D3D12DDI_GPU_VIRTUAL_ADDRESS GPUInput = 0;
  struct Input {
    UINT Entrypoint = 0;
    UINT Count = 0;
    size_t Offset = 0;
  };
  std::vector<Input> Inputs;
  std::vector<std::uint8_t> Records;
  // A graph with mesh nodes draws to the list's render targets.
  std::unique_ptr<GraphicsBindings> Graphics;
  feme::probe::WarpMemoryReservation Charge{};
};

struct RecordedCommand : RecordedCommandData {
  // Retire retained payloads before returning the node allowance.
  feme::probe::WarpMemoryReservation Charge{};
  feme::probe::WarpMemoryReservation BindingsCharge{}, ExtentsCharge{},
      SamplersCharge{};
  DispatchWorkspace *Workspace = nullptr;
  FeMeWarpBindingStorage<RecordedBinding> Bindings;
  FeMeWarpBindingStorage<FeMeWarpRuntimeBindingExtent> RuntimeExtents;
  FeMeWarpBindingStorage<FeMeWarpSamplerBinding> StaticSamplers{};
  std::unique_ptr<UAVClear> Clear;
  std::unique_ptr<GraphicsCommand> Graphics;
  std::unique_ptr<feme::probe::WarpTileMappingOp> Mapping;
  std::unique_ptr<AccelerationStructureCommand> RayTracing;
  std::unique_ptr<GraphCommand> Graph;
  // DispatchRays: the local root signatures of the pipeline's records.
  std::shared_ptr<const RayLocalRoots> LocalRoots;
  // Draws snapshot root bindings per graphics stage.
  // Vertex, pixel, geometry, then for patch-list draws the hull
  // control-point phase, hull patch-constant function and domain stage.
  // Mesh draws use the pixel, amplification (6) and mesh (7) entries.
  std::array<std::unique_ptr<RecordedCommand>, 8> StageBindings;

  ~RecordedCommand() {
    releaseDispatchWorkspace(Workspace);
    if (Pipeline)
      FeMeWarpDestroyComputePipeline(Pipeline);
    releaseQueryData(Queries);
  }
};

HRESULT allocateDispatchWorkspace(RecordedCommand *Command) {
  if (!Command->BindingCount && !Command->StaticSamplerCount &&
      !Command->RuntimeExtentCount)
    return S_OK;
  std::array<UINT64, 3> Counts{0, 0, Command->StaticSamplerCount};
  bool RangeBindings = false;
  for (UINT I = 0; I < Command->BindingCount; ++I) {
    const auto &Binding = Command->Bindings[I];
    UINT Class = Binding.TableDescriptor ? Binding.Class : 0;
    if (Class >= Counts.size())
      return E_INVALIDARG;
    // A runtime-sized range's written slots are only known at execution.
    if (Binding.RangeCount) {
      RangeBindings = true;
      continue;
    }
    ++Counts[Class];
  }
  for (UINT64 Count : Counts)
    if (Count > std::numeric_limits<UINT>::max())
      return E_INVALIDARG;
  SIZE_T Bytes = sizeof(DispatchWorkspace);
  auto Add = [&](UINT64 Count, SIZE_T ElementSize) {
    if (Count > (std::numeric_limits<SIZE_T>::max() - Bytes) / ElementSize)
      return false;
    Bytes += static_cast<SIZE_T>(Count) * ElementSize;
    return true;
  };
  if (!Add(Command->BindingCount, sizeof(BindingEntry)) ||
      !Add(Counts[0], sizeof(FeMeWarpBufferBinding)) ||
      !Add(Counts[0], sizeof(BufferAccessSpan)) ||
      !Add(Counts[1], sizeof(FeMeWarpImageBinding)) ||
      !Add(Counts[1], sizeof(D3D12DDI_HRESOURCE)) ||
      !Add(
          Counts[1],
          sizeof(
              std::array<FeMeWarpImageMipLayout, FeMeWarpMaxImageMipLevels>)) ||
      !Add(Counts[2], sizeof(FeMeWarpSamplerBinding)) ||
      !Add(Counts[0], sizeof(HRESULT)) || !Add(Counts[1], sizeof(HRESULT)) ||
      !Add(Counts[2], sizeof(HRESULT))) {
    std::fprintf(stderr, "FeMe WARP dispatch workspace extent overflow\n");
    return E_OUTOFMEMORY;
  }
  feme::probe::WarpMemoryReservation Charge;
  HRESULT Result = Charge.reserve(Bytes);
  if (FAILED(Result)) {
    std::fprintf(stderr, "FeMe WARP dispatch workspace admission failed\n");
    return Result;
  }
  std::unique_ptr<DispatchWorkspace, decltype(&releaseDispatchWorkspace)>
      Pending(new (std::nothrow) DispatchWorkspace, releaseDispatchWorkspace);
  if (!Pending) {
    std::fprintf(stderr,
                 "FeMe WARP dispatch workspace owner allocation failed\n");
    return E_OUTOFMEMORY;
  }
  Pending->Charge.swap(Charge);
  Pending->RangeBindings = RangeBindings;
  auto &Prepared = Pending->Prepared;
  if (!Pending->Entries.allocate(Command->BindingCount) ||
      !Prepared.Buffers.allocate(Counts[0]) ||
      !Prepared.BufferAccess.allocate(Counts[0]) ||
      !Prepared.Images.allocate(Counts[1]) ||
      !Prepared.ImageResources.allocate(Counts[1]) ||
      !Prepared.ImageLayouts.allocate(Counts[1]) ||
      !Prepared.Samplers.allocate(Counts[2]) ||
      !Prepared.DescriptorErrors[0].allocate(Counts[0]) ||
      !Prepared.DescriptorErrors[1].allocate(Counts[1]) ||
      !Prepared.DescriptorErrors[2].allocate(Counts[2])) {
    std::fprintf(stderr,
                 "FeMe WARP dispatch workspace array allocation failed\n");
    return E_OUTOFMEMORY;
  }
  FeMeWarpDispatchWorkspaceDesc Desc;
  Desc.BufferCount = static_cast<UINT>(Counts[0]);
  Desc.ImageCount = static_cast<UINT>(Counts[1]);
  Desc.SamplerCount = static_cast<UINT>(Counts[2]);
  Desc.RuntimeExtentCount = Command->RuntimeExtentCount;
  Desc.RuntimeExtents = Command->RuntimeExtents.data();
  // Graphics stages bind fixed extents without a compiler workspace, as do
  // stages whose runtime-sized ranges bind a varying number of descriptors.
  if (!Command->GraphicsPipeline && !RangeBindings) {
    Result = FeMeWarpCreateComputeDispatchWorkspace(
        Command->Pipeline, &Desc, &Pending->CompilerWorkspace);
    if (FAILED(Result))
      return Result;
  }
  Command->Workspace = Pending.release();
  return S_OK;
}

// Prepared compiler workspaces fix their input counts; stages binding
// runtime-sized ranges prepare their varying descriptors per dispatch.
std::int32_t dispatchRecordedCompute(const RecordedCommand &Command,
                                     const FeMeWarpDispatchDesc &Desc) {
  if (Command.Workspace && Command.Workspace->RangeBindings)
    return FeMeWarpDispatchCompute(Command.Pipeline, &Desc);
  return FeMeWarpDispatchComputeWithWorkspace(
      Command.Pipeline,
      Command.Workspace ? Command.Workspace->CompilerWorkspace : nullptr,
      &Desc);
}

HRESULT allocateRecordedCommand(std::unique_ptr<RecordedCommand> &Command,
                                UINT64 ExtraBytes = 0) {
  if (ExtraBytes > std::numeric_limits<SIZE_T>::max() - sizeof(RecordedCommand))
    return E_OUTOFMEMORY;
  feme::probe::WarpMemoryReservation Charge;
  HRESULT Result = Charge.reserve(sizeof(RecordedCommand) + ExtraBytes);
  if (FAILED(Result)) {
    std::fprintf(stderr, "FeMe WARP command node admission failed\n");
    return Result;
  }
  Command.reset(new (std::nothrow) RecordedCommand);
  if (!Command)
    return E_OUTOFMEMORY;
  Command->Charge.swap(Charge);
  return S_OK;
}

void clearCommands(RecordedCommand *&First, RecordedCommand *&Last) {
  while (First) {
    auto *Next = First->Next;
    feme::probe::WarpMemoryReservation Charge;
    Charge.swap(First->Charge);
    delete First;
    First = Next;
  }
  Last = nullptr;
}

void appendCommand(RecordedCommand *&First, RecordedCommand *&Last,
                   RecordedCommand *Command) {
  if (Last)
    Last->Next = Command;
  else
    First = Command;
  Last = Command;
}

struct CommandChain {
  RecordedCommand *First = nullptr;
  RecordedCommand *Last = nullptr;
  ~CommandChain() { clearCommands(First, Last); }
};

struct ImmutableRecording;

// CommandObjectLock protects structural links and recording references.
struct SubmissionCell {
  feme::probe::WarpMemoryReservation Charge{};
  CommandQueue *Queue = nullptr;
  ImmutableRecording *Recording = nullptr;
  SubmissionCell *QueueNext = nullptr;
  SubmissionCell *RecordingNext = nullptr;
  UINT64 Identity = 0;
  UINT64 Pending = 0;
};

struct ImmutableRecording {
  feme::probe::WarpMemoryReservation Charge{};
  UINT64 References = 1;
  CommandChain Commands;
  SubmissionCell *Cells = nullptr;
};

void destroySubmissionCell(SubmissionCell *Cell) {
  assert(!Cell->Pending);
  auto **QueueEntry = &Cell->Queue->Cells;
  while (*QueueEntry != Cell)
    QueueEntry = &(*QueueEntry)->QueueNext;
  *QueueEntry = Cell->QueueNext;
  auto **RecordingEntry = &Cell->Recording->Cells;
  while (*RecordingEntry != Cell)
    RecordingEntry = &(*RecordingEntry)->RecordingNext;
  *RecordingEntry = Cell->RecordingNext;
  feme::probe::WarpMemoryReservation Charge;
  Charge.swap(Cell->Charge);
  delete Cell;
}

void releaseRecording(ImmutableRecording *Recording) {
  if (!Recording || --Recording->References)
    return;
  while (Recording->Cells)
    destroySubmissionCell(Recording->Cells);
  feme::probe::WarpMemoryReservation Charge;
  Charge.swap(Recording->Charge);
  delete Recording;
}

SubmissionCell *findSubmissionCell(CommandQueue *Queue,
                                   ImmutableRecording *Recording) {
  for (auto *Cell = Recording->Cells; Cell; Cell = Cell->RecordingNext)
    if (Cell->Queue == Queue)
      return Cell;
  return nullptr;
}

HRESULT createSubmissionCell(CommandQueue *Queue,
                             ImmutableRecording *Recording) {
  UINT64 Identity = 0;
  auto **Entry = &Queue->Cells;
  while (*Entry && (*Entry)->Identity == Identity) {
    if (Identity >= (std::numeric_limits<UINT64>::max() - 2) / 2)
      return E_OUTOFMEMORY;
    ++Identity;
    Entry = &(*Entry)->QueueNext;
  }
  feme::probe::WarpMemoryReservation Charge;
  HRESULT Result = Charge.reserve(sizeof(SubmissionCell));
  if (FAILED(Result))
    return Result;
  auto *Cell = new (std::nothrow) SubmissionCell;
  if (!Cell)
    return E_OUTOFMEMORY;
  Cell->Charge.swap(Charge);
  Cell->Queue = Queue;
  Cell->Recording = Recording;
  Cell->Identity = Identity;
  Cell->QueueNext = *Entry;
  *Entry = Cell;
  Cell->RecordingNext = Recording->Cells;
  Recording->Cells = Cell;
  return S_OK;
}

void cancelQueueRecordings(CommandQueue *Queue) {
  for (;;) {
    auto *Cell = Queue->Cells;
    while (Cell && !Cell->Pending)
      Cell = Cell->QueueNext;
    if (!Cell)
      return;
    Cell->Pending = 0;
    releaseRecording(Cell->Recording);
  }
}

void destroyQueueCells(CommandQueue *Queue) {
  cancelQueueRecordings(Queue);
  while (Queue->Cells)
    destroySubmissionCell(Queue->Cells);
}

/// The root signature and arguments bound for the compute or graphics slot.
struct RootBindingState {
  feme::probe::WarpMemoryReservation RangesCharge{}, SamplersCharge{};
  UINT64 RootIdentity = 0;
  UINT RootCount = 0;
  std::array<BufferRootParameter, MaxRootParameters> RootParameters{};
  std::array<UINT64, MaxRootParameters> RootAddresses{};
  std::array<UINT, MaxRootDwords> RootConstants{};
  FeMeWarpBindingStorage<BufferTableRange> RootRanges{};
  UINT StaticSamplerCount = 0;
  FeMeWarpBindingStorage<StaticSamplerState> StaticSamplers{};
  std::array<UINT64, MaxRootParameters> RootTables{};

  void clearArguments() {
    RootAddresses.fill(0);
    RootConstants.fill(0);
    RootTables.fill(0);
  }

  void reset() {
    RootIdentity = 0;
    RootCount = 0;
    StaticSamplerCount = 0;
    clearArguments();
  }
};

/// A bundle's logged DDI calls. ExecuteBundle replays them through the direct
/// list's own DDIs, so bundle commands see and leave the caller's state
/// exactly as inline recording would.
struct BundleReader {
  const std::uint64_t *Words;
  std::size_t Offset = 0;

  template <typename T> T value() {
    static_assert(std::is_trivially_copyable_v<T>);
    T Value;
    std::memcpy(&Value, Words + Offset, sizeof(T));
    Offset += (sizeof(T) + 7) / 8;
    return Value;
  }

  template <typename T> const T *array(std::size_t Count) {
    static_assert(alignof(T) <= alignof(std::uint64_t));
    if (!value<bool>())
      return nullptr;
    const T *Data = reinterpret_cast<const T *>(Words + Offset);
    Offset += (Count * sizeof(T) + 7) / 8;
    return Data;
  }
};

using BundleReplay = void (*)(D3D12DDI_HCOMMANDLIST, BundleReader &);

struct BundleOp {
  BundleReplay Replay = nullptr;
  std::size_t Offset = 0;
};

struct BundleRecording {
  std::atomic<UINT64> References{1};
  feme::probe::WarpMemoryReservation Charge{}, OpsCharge{}, WordsCharge{};
  FeMeWarpBindingStorage<BundleOp> Ops;
  FeMeWarpBindingStorage<std::uint64_t> Words;
  std::size_t OpCount = 0, WordCount = 0;
};

void releaseBundle(BundleRecording *Bundle) {
  if (!Bundle || --Bundle->References)
    return;
  feme::probe::WarpMemoryReservation Charge;
  Charge.swap(Bundle->Charge);
  delete Bundle;
}

struct CommandList {
  feme::probe::WarpDeviceState *Owner;
  D3D12DDI_COMMAND_QUEUE_FLAGS Flags;
  D3D12DDI_COMMAND_LIST_TYPE Type = D3D12DDI_COMMAND_LIST_TYPE_DIRECT;
  D3D12DDI_HRTCOMMANDLIST Runtime{};
  HRESULT RecordingError = S_OK;
  CommandList *Next = nullptr;
  CommandRecorder *Recorder = nullptr;
  PoolEpoch *Epoch = nullptr;
  UINT64 Generation = 0;
  bool Open = false;
  void *Pipeline = nullptr;
  UINT64 ThreadsPerGroup = 0;
  void *GraphicsPipeline = nullptr;
  bool GraphicsStreamOutput = false;
  bool GraphicsMesh = false;
  // Pipeline is a ray tracing pipeline set by SetPipelineState1.
  bool RayPipeline = false;
  std::shared_ptr<const RayLocalRoots> LocalRoots;
  // Pipeline is this work graph, set by SetProgram with its memory.
  std::shared_ptr<const WorkGraphProgram> Program;
  D3D12DDI_SET_WORK_GRAPH_DESC_0108 ProgramDesc{};
  GraphicsBindings Graphics{};
  UINT ActiveQueries = 0;
  RootBindingState ComputeRoot{}, GraphicsRoot{};
  D3D12DDI_HDESCRIPTORHEAP DescriptorHeap{};
  D3D12DDI_HDESCRIPTORHEAP SamplerHeap{};
  UINT64 Marker = 0;
  RecordedCommand *First = nullptr;
  RecordedCommand *Last = nullptr;
  ImmutableRecording *Closed = nullptr;
  BundleRecording *Bundle = nullptr;
  feme::probe::WarpMemoryReservation Charge{};

  void clear() {
    releaseRecording(std::exchange(Closed, nullptr));
    releaseBundle(std::exchange(Bundle, nullptr));
    clearCommands(First, Last);
    if (Pipeline)
      FeMeWarpDestroyComputePipeline(Pipeline);
    Pipeline = nullptr;
    if (GraphicsPipeline)
      FeMeWarpDestroyGraphicsPipeline(GraphicsPipeline);
    GraphicsPipeline = nullptr;
    GraphicsStreamOutput = false;
    GraphicsMesh = false;
    RayPipeline = false;
    LocalRoots.reset();
    Program.reset();
    Graphics = {};
    ThreadsPerGroup = 0;
    ActiveQueries = 0;
    RecordingError = S_OK;
  }

  void append(RecordedCommand *Command) { appendCommand(First, Last, Command); }
};

CommandList *CommandLists = nullptr;

HRESULT closeRecording(CommandList *List) {
  feme::probe::WarpMemoryReservation Charge;
  HRESULT Result = Charge.reserve(sizeof(ImmutableRecording));
  if (FAILED(Result))
    return Result;
  auto *Recording = new (std::nothrow) ImmutableRecording;
  if (!Recording)
    return E_OUTOFMEMORY;
  Recording->Charge.swap(Charge);
  for (auto *Queue = CommandQueues; Queue; Queue = Queue->Next)
    if (Queue->Owner == List->Owner && Queue->Flags == List->Flags) {
      Result = createSubmissionCell(Queue, Recording);
      if (FAILED(Result)) {
        releaseRecording(Recording);
        return Result;
      }
    }
  Recording->Commands.First = std::exchange(List->First, nullptr);
  Recording->Commands.Last = std::exchange(List->Last, nullptr);
  List->Closed = Recording;
  return S_OK;
}

HRESULT createQueueCells(CommandQueue *Queue) {
  for (auto *List = CommandLists; List; List = List->Next)
    if (List->Closed && List->Owner == Queue->Owner &&
        List->Flags == Queue->Flags) {
      HRESULT Result = createSubmissionCell(Queue, List->Closed);
      if (FAILED(Result)) {
        std::fprintf(stderr,
                     "FeMe WARP queue recording cell admission failed\n");
        return Result;
      }
    }
  return S_OK;
}

CommandList **findCommandList(D3D12DDI_HCOMMANDLIST Handle) {
  return findCommandObject(CommandLists, Handle.pDrvPrivate);
}

CommandList *lookupCommandList(D3D12DDI_HCOMMANDLIST Handle) {
  AcquireSRWLockShared(&CommandObjectLock);
  auto *State = *findCommandList(Handle);
  ReleaseSRWLockShared(&CommandObjectLock);
  return State;
}

struct CommandSignature {
  CommandSignature *Next;
  feme::probe::WarpDeviceState *Owner;
  UINT ByteStride;
  IndirectDispatchLayout Layout;
  feme::probe::WarpMemoryReservation Charge{};
};

SRWLOCK CommandSignatureLock = SRWLOCK_INIT;
CommandSignature *CommandSignatures = nullptr;

class CommandSignatureAccess {
public:
  CommandSignatureAccess() { AcquireSRWLockExclusive(&CommandSignatureLock); }
  ~CommandSignatureAccess() { ReleaseSRWLockExclusive(&CommandSignatureLock); }
};

CommandSignature **findCommandSignature(D3D12DDI_HCOMMANDSIGNATURE Handle) {
  auto **Entry = &CommandSignatures;
  while (*Entry && *Entry != Handle.pDrvPrivate)
    Entry = &(*Entry)->Next;
  return Entry;
}

HRESULT
validateCommandSignature(feme::probe::WarpDeviceState *Owner,
                         const D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *Args,
                         IndirectDispatchLayout &Layout) {
  if (!Args || Args->NodeMask != 1 || !Args->NumArgumentDescs ||
      !Args->pArgumentDescs || Args->ByteStride < 3 * sizeof(UINT) ||
      Args->ByteStride % sizeof(UINT))
    return E_INVALIDARG;
  if (Args->NumArgumentDescs > MaxRootParameters + FeMeWarpMaxVertexBuffers + 2)
    return E_NOTIMPL;
  Layout = {};
  Layout.Terminal = Args->pArgumentDescs[Args->NumArgumentDescs - 1].Type;
  UINT TerminalBytes = 0;
  switch (Layout.Terminal) {
  case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH:
    TerminalBytes = 3 * sizeof(UINT);
    break;
  case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW:
    TerminalBytes = 4 * sizeof(UINT);
    break;
  case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
    TerminalBytes = 5 * sizeof(UINT);
    break;
  case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH:
    TerminalBytes = 3 * sizeof(UINT);
    break;
  case D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS:
    TerminalBytes = sizeof(D3D12DDIARG_DISPATCH_RAYS_0054);
    break;
  default:
    return E_NOTIMPL;
  }
  bool Draw = Layout.Terminal != D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH &&
              Layout.Terminal != D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
  bool ChangesRoot = false;
  for (UINT I = 0; I + 1 < Args->NumArgumentDescs; ++I)
    ChangesRoot |= Args->pArgumentDescs[I].Type !=
                       D3D12DDI_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW &&
                   Args->pArgumentDescs[I].Type !=
                       D3D12DDI_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW;
  // Only signatures that change root arguments name a root signature.
  if (!ChangesRoot && Args->hRootSignature.pDrvPrivate)
    return E_INVALIDARG;
  if (ChangesRoot && !Owner)
    return E_INVALIDARG;
  std::optional<RegistryReadAccess> Access;
  const RootSignature *Root = nullptr;
  if (ChangesRoot) {
    Access.emplace(Owner->RootSignatureLock);
    Root = findRoot(*Owner, Args->hRootSignature);
    if (!Root)
      return E_INVALIDARG;
    Layout.RootIdentity = Root->Identity;
  }
  constexpr UINT WordBytes = sizeof(UINT);
  bool HasPreviousRoot = false;
  UINT PreviousRoot = 0, PreviousConstantEnd = 0;
  // Graphics signatures may target any stage's root parameters; compute
  // sees only ALL visibility.
  auto Visible = [&](D3D12DDI_SHADER_VISIBILITY Visibility) {
    return Draw || Visibility == D3D12DDI_SHADER_VISIBILITY_ALL;
  };
  for (UINT I = 0; I + 1 < Args->NumArgumentDescs; ++I) {
    const auto &Argument = Args->pArgumentDescs[I];
    if (Argument.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH ||
        Argument.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW ||
        Argument.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED ||
        Argument.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH ||
        Argument.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS)
      return E_INVALIDARG;
    if (Argument.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW) {
      UINT Slot = Argument.VertexBuffer.Slot;
      if (!Draw || Slot >= FeMeWarpMaxVertexBuffers)
        return E_INVALIDARG;
      for (UINT J = 0; J < Layout.VertexBufferArgumentCount; ++J)
        if (Layout.VertexBuffers[J].Slot == Slot)
          return E_INVALIDARG;
      Layout.VertexBuffers[Layout.VertexBufferArgumentCount++] = {
          Slot, Layout.DispatchOffset};
      Layout.DispatchOffset += sizeof(D3D12DDI_VERTEX_BUFFER_VIEW);
      continue;
    }
    if (Argument.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW) {
      if (!Draw || Layout.HasIndexBuffer)
        return E_INVALIDARG;
      Layout.HasIndexBuffer = true;
      Layout.IndexBufferOffset = Layout.DispatchOffset;
      Layout.DispatchOffset += sizeof(D3D12DDI_INDEX_BUFFER_VIEW);
      continue;
    }
    if (Layout.ConstantArgumentCount + Layout.BufferArgumentCount >=
        MaxRootParameters)
      return E_NOTIMPL;
    bool Incrementing =
        Argument.Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT;
    if (Argument.Type != D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT &&
        !Incrementing) {
      UINT Index = 0, Namespace = 0;
      switch (Argument.Type) {
      case D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
        Index = Argument.ConstantBufferView.RootParameterIndex;
        Namespace = 3;
        break;
      case D3D12DDI_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
        Index = Argument.ShaderResourceView.RootParameterIndex;
        Namespace = 1;
        break;
      case D3D12DDI_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
        Index = Argument.UnorderedAccessView.RootParameterIndex;
        Namespace = 2;
        break;
      default:
        return E_NOTIMPL;
      }
      if (Index >= Root->Count || (HasPreviousRoot && Index <= PreviousRoot))
        return E_INVALIDARG;
      const auto &Parameter = Root->Parameters[Index];
      if (Parameter.Namespace != Namespace || Parameter.ConstantCount ||
          Parameter.RangeCount || !Visible(Parameter.Visibility))
        return E_INVALIDARG;
      Layout.Buffers[Layout.BufferArgumentCount++] = {Index,
                                                      Layout.DispatchOffset};
      Layout.DispatchOffset += 2 * WordBytes;
      HasPreviousRoot = true;
      PreviousRoot = Index;
      PreviousConstantEnd = std::numeric_limits<UINT>::max();
      continue;
    }
    // An incrementing constant sets one value and reads no argument bytes.
    auto Constant = Argument.Constant;
    if (Incrementing)
      Constant = {Argument.IncrementingConstant.RootParameterIndex,
                  Argument.IncrementingConstant.DestOffsetIn32BitValues, 1};
    if (Constant.RootParameterIndex >= Root->Count ||
        !Constant.Num32BitValuesToSet)
      return E_INVALIDARG;
    const auto &Parameter = Root->Parameters[Constant.RootParameterIndex];
    if (!Parameter.ConstantCount || !Visible(Parameter.Visibility) ||
        Constant.DestOffsetIn32BitValues > Parameter.ConstantCount ||
        Constant.Num32BitValuesToSet >
            Parameter.ConstantCount - Constant.DestOffsetIn32BitValues)
      return E_INVALIDARG;
    if (HasPreviousRoot &&
        (Constant.RootParameterIndex < PreviousRoot ||
         (Constant.RootParameterIndex == PreviousRoot &&
          Constant.DestOffsetIn32BitValues < PreviousConstantEnd)))
      return E_INVALIDARG;
    Layout.Constants[Layout.ConstantArgumentCount++] = {
        Layout.DispatchOffset,
        Parameter.ConstantOffset + Constant.DestOffsetIn32BitValues,
        Constant.Num32BitValuesToSet, Incrementing};
    if (!Incrementing)
      Layout.DispatchOffset += Constant.Num32BitValuesToSet * WordBytes;
    HasPreviousRoot = true;
    PreviousRoot = Constant.RootParameterIndex;
    PreviousConstantEnd =
        Constant.DestOffsetIn32BitValues + Constant.Num32BitValuesToSet;
  }
  return Args->ByteStride >= Layout.DispatchOffset + TerminalBytes
             ? S_OK
             : E_INVALIDARG;
}

SIZE_T APIENTRY
commandSignatureSize(D3D12DDI_HDEVICE Device,
                     const D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *Args) {
  IndirectDispatchLayout Layout;
  HRESULT Result = validateCommandSignature(
      static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate), Args,
      Layout);
  if (FAILED(Result)) {
    reportError(Device, Result);
    return 0;
  }
  return sizeof(CommandSignature);
}

HRESULT APIENTRY
createCommandSignature(D3D12DDI_HDEVICE Device,
                       const D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *Args,
                       D3D12DDI_HCOMMANDSIGNATURE Handle) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  IndirectDispatchLayout Layout;
  HRESULT Result = validateCommandSignature(Owner, Args, Layout);
  if (FAILED(Result))
    return Result;
  if (!Owner || !Handle.pDrvPrivate)
    return E_INVALIDARG;
  CommandSignatureAccess Access;
  if (*findCommandSignature(Handle))
    return E_INVALIDARG;
  feme::probe::WarpMemoryReservation Charge;
  Result = Charge.reserve(sizeof(CommandSignature));
  if (FAILED(Result))
    return Result;
  auto *Signature = new (Handle.pDrvPrivate)
      CommandSignature{CommandSignatures, Owner, Args->ByteStride, Layout};
  Signature->Charge.swap(Charge);
  CommandSignatures = Signature;
  ++Owner->LiveImmutableStates;
  return S_OK;
}

void APIENTRY destroyCommandSignature(D3D12DDI_HDEVICE Device,
                                      D3D12DDI_HCOMMANDSIGNATURE Handle) {
  CommandSignatureAccess Access;
  auto **Entry = findCommandSignature(Handle);
  if (!*Entry || (*Entry)->Owner != Device.pDrvPrivate) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  auto *Signature = *Entry;
  *Entry = Signature->Next;
  --Signature->Owner->LiveImmutableStates;
  Signature->~CommandSignature();
}

void reportObjectError(D3D12DDI_HCOMMANDQUEUE Queue, HRESULT Result) {
  AcquireSRWLockShared(&CommandObjectLock);
  auto *State = *findCommandQueue(Queue);
  D3D12DDI_HDEVICE Device{State ? State->Owner : nullptr};
  ReleaseSRWLockShared(&CommandObjectLock);
  reportError(Device, Result);
}

void reportObjectError(D3D12DDI_HCOMMANDLIST List, HRESULT Result) {
  AcquireSRWLockShared(&CommandObjectLock);
  auto *State = *findCommandList(List);
  D3D12DDI_HDEVICE Device{State ? State->Owner : nullptr};
  ReleaseSRWLockShared(&CommandObjectLock);
  reportError(Device, Result);
}

bool validQueueFlags(D3D12DDI_COMMAND_QUEUE_FLAGS Flags) {
  return Flags == (D3D12DDI_COMMAND_QUEUE_FLAG_3D |
                   D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE |
                   D3D12DDI_COMMAND_QUEUE_FLAG_COPY) ||
         Flags == (D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE |
                   D3D12DDI_COMMAND_QUEUE_FLAG_COPY) ||
         Flags == D3D12DDI_COMMAND_QUEUE_FLAG_COPY;
}

HRESULT validateQueue(const D3D12DDIARG_CREATECOMMANDQUEUE_0050 *Args) {
  if (!Args || Args->NodeMask != 1 || !validQueueFlags(Args->QueueFlags))
    return E_INVALIDARG;
  if (Args->QueueCreationFlags != D3D12DDI_COMMAND_QUEUE_CREATION_FLAG_NONE ||
      Args->SchedulingGroup.pDrvPrivate)
    return E_NOTIMPL;
  return S_OK;
}

SIZE_T APIENTRY queueSize(D3D12DDI_HDEVICE Device,
                          const D3D12DDIARG_CREATECOMMANDQUEUE_0050 *Args) {
  HRESULT Result = validateQueue(Args);
  if (FAILED(Result)) {
    reportError(Device, Result);
    return 0;
  }
  return sizeof(CommandQueue);
}

HRESULT checkedCallbackResult(feme::probe::WarpDeviceState *Owner,
                              HRESULT Result) {
  HRESULT Wake = feme::probe::retainWarpDeviceRemoval(Owner, Result);
  if (FAILED(Wake))
    reportError({Owner}, Wake);
  return Result == S_OK || FAILED(Result) ? Result : E_UNEXPECTED;
}

HRESULT lastWindowsError() {
  DWORD Error = GetLastError();
  return Error ? HRESULT_FROM_WIN32(Error) : E_UNEXPECTED;
}

HRESULT createQueueFence(CommandQueue *State, D3DKMT_HANDLE &Handle,
                         volatile UINT64 *&Value) {
  D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 Create{};
  Create.Info.Type = D3DDDI_MONITORED_FENCE;
  HRESULT Result = checkedCallbackResult(
      State->Owner,
      State->Owner->KTCallbacks->pfnCreateSynchronizationObject2Cb(
          State->Owner->RTDevice, &Create));
  Handle = Create.hSyncObject;
  Value = static_cast<volatile UINT64 *>(
      Create.Info.MonitoredFence.FenceValueCPUVirtualAddress);
  if (FAILED(Result))
    return Result;
  return Handle && Value && !(reinterpret_cast<UINT64>(Value) & 7)
             ? S_OK
             : E_UNEXPECTED;
}

HRESULT acquireQueueRemovalEvent(CommandQueue *State) {
  auto *Owner = State->Owner;
  AcquireSRWLockExclusive(&Owner->CommandQueueLock);
  HRESULT Result = Owner->QueueRemovalResult.load();
  if (SUCCEEDED(Result) && !Owner->QueueRemovalEvent) {
    Owner->QueueRemovalEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!Owner->QueueRemovalEvent)
      Result = lastWindowsError();
  }
  if (SUCCEEDED(Result)) {
    State->RemovalEvent = Owner->QueueRemovalEvent;
    ++Owner->LiveCommandQueues;
  }
  ReleaseSRWLockExclusive(&Owner->CommandQueueLock);
  return Result;
}

HRESULT releaseQueueResources(CommandQueue *State) {
  auto *Owner = State->Owner;
  if (State->Context) {
    D3DDDICB_DESTROYCONTEXT Destroy{State->Context};
    HRESULT Result = checkedCallbackResult(
        Owner,
        Owner->UMCallbacks->pfnDestroyContextCb(State->Runtime, &Destroy));
    if (FAILED(Result))
      return Result;
    State->Context = nullptr;
  }
  for (auto *Fence : {&State->ReadyFence, &State->DoneFence}) {
    if (!*Fence)
      continue;
    D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT Destroy{};
    Destroy.hSyncObject = *Fence;
    HRESULT Result = checkedCallbackResult(
        Owner, Owner->KTCallbacks->pfnDestroySynchronizationObjectCb(
                   Owner->RTDevice, &Destroy));
    if (FAILED(Result))
      return Result;
    *Fence = 0;
  }
  State->ReadyValue = State->DoneValue = nullptr;
  if (State->ReadyEvent) {
    if (!CloseHandle(State->ReadyEvent))
      return lastWindowsError();
    State->ReadyEvent = nullptr;
  }
  if (State->RemovalEvent) {
    AcquireSRWLockExclusive(&Owner->CommandQueueLock);
    if (Owner->LiveCommandQueues == 1) {
      if (!CloseHandle(Owner->QueueRemovalEvent)) {
        HRESULT Result = lastWindowsError();
        ReleaseSRWLockExclusive(&Owner->CommandQueueLock);
        return Result;
      }
      Owner->QueueRemovalEvent = nullptr;
    }
    --Owner->LiveCommandQueues;
    State->RemovalEvent = nullptr;
    ReleaseSRWLockExclusive(&Owner->CommandQueueLock);
  }
  return S_OK;
}

HRESULT queueStackReservation(SIZE_T &Size) {
  auto Image = GetModuleHandleW(nullptr);
  if (!Image)
    return lastWindowsError();
  IMAGE_DOS_HEADER DOS{};
  SIZE_T Read = 0;
  if (!ReadProcessMemory(GetCurrentProcess(), Image, &DOS, sizeof(DOS), &Read))
    return lastWindowsError();
  if (Read != sizeof(DOS) || DOS.e_magic != IMAGE_DOS_SIGNATURE ||
      DOS.e_lfanew < 0)
    return HRESULT_FROM_WIN32(ERROR_BAD_EXE_FORMAT);
  auto Base = reinterpret_cast<ULONG_PTR>(Image);
  constexpr auto Maximum = std::numeric_limits<SIZE_T>::max();
  if (static_cast<SIZE_T>(DOS.e_lfanew) > Maximum - Base)
    return HRESULT_FROM_WIN32(ERROR_BAD_EXE_FORMAT);
  auto Address = Base + DOS.e_lfanew;
  IMAGE_NT_HEADERS Headers{};
  if (Address > Maximum - sizeof(Headers))
    return HRESULT_FROM_WIN32(ERROR_BAD_EXE_FORMAT);
  if (!ReadProcessMemory(GetCurrentProcess(),
                         reinterpret_cast<const void *>(Address), &Headers,
                         sizeof(Headers), &Read))
    return lastWindowsError();
  if (Read != sizeof(Headers) || Headers.Signature != IMAGE_NT_SIGNATURE ||
      Headers.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC ||
      Headers.FileHeader.SizeOfOptionalHeader <
          sizeof(Headers.OptionalHeader) ||
      !Headers.OptionalHeader.SizeOfStackReserve)
    return HRESULT_FROM_WIN32(ERROR_BAD_EXE_FORMAT);
  SYSTEM_INFO Info{};
  GetSystemInfo(&Info);
  SIZE_T Reserve = Headers.OptionalHeader.SizeOfStackReserve;
  SIZE_T Commit = Headers.OptionalHeader.SizeOfStackCommit;
  SIZE_T Alignment = Info.dwAllocationGranularity;
  if (!Alignment || !Info.dwPageSize ||
      Commit > Maximum - (Info.dwPageSize - 1))
    return E_OUTOFMEMORY;
  Commit = ((Commit + Info.dwPageSize - 1) / Info.dwPageSize) * Info.dwPageSize;
  // Match CreateThread's executable defaults, including its large-commit rule.
  if (Commit >= Reserve) {
    Reserve = Commit;
    if (Alignment < 1024 * 1024)
      Alignment = 1024 * 1024;
  }
  if (Reserve > Maximum - (Alignment - 1))
    return E_OUTOFMEMORY;
  Size = ((Reserve + Alignment - 1) / Alignment) * Alignment;
  return S_OK;
}

HRESULT APIENTRY createQueue(D3D12DDI_HDEVICE Device,
                             const D3D12DDIARG_CREATECOMMANDQUEUE_0050 *Args,
                             D3D12DDI_HCOMMANDQUEUE Queue,
                             D3D12DDI_HRTCOMMANDQUEUE Runtime) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Queue.pDrvPrivate || !Runtime.handle)
    return E_INVALIDARG;
  if (!Owner->UMCallbacks || !Owner->UMCallbacks->pfnCreateContextVirtualCb ||
      !Owner->UMCallbacks->pfnDestroyContextCb || !Owner->KTCallbacks ||
      !Owner->KTCallbacks->pfnCreateSynchronizationObject2Cb ||
      !Owner->KTCallbacks->pfnDestroySynchronizationObjectCb ||
      !Owner->KTCallbacks->pfnSignalSynchronizationObjectFromGpuCb ||
      !Owner->KTCallbacks->pfnWaitForSynchronizationObjectFromGpuCb ||
      !Owner->KTCallbacks->pfnSignalSynchronizationObjectFromCpuCb ||
      !Owner->KTCallbacks->pfnWaitForSynchronizationObjectFromCpuCb)
    return E_NOINTERFACE;
  HRESULT Result = validateQueue(Args);
  if (FAILED(Result))
    return Result;
  Result = Owner->QueueRemovalResult.load();
  if (FAILED(Result))
    return Result;
  if (lookupCommandQueue(Queue))
    return E_INVALIDARG;
  SIZE_T StackSize = 0;
  Result = queueStackReservation(StackSize);
  if (FAILED(Result)) {
    std::fprintf(stderr, "FeMe queue stack sizing failed: 0x%08lx\n",
                 static_cast<unsigned long>(Result));
    return Result;
  }
  if (StackSize > std::numeric_limits<SIZE_T>::max() - sizeof(CommandQueue))
    return E_OUTOFMEMORY;
  feme::probe::WarpMemoryReservation Charge;
  Result = Charge.reserve(sizeof(CommandQueue) + StackSize);
  if (FAILED(Result)) {
    std::fprintf(stderr, "FeMe WARP queue worker stack admission failed\n");
    return Result;
  }
  auto *State = new (Queue.pDrvPrivate) CommandQueue{Owner, Args->QueueFlags};
  State->Charge.swap(Charge);
  State->Runtime = Runtime;
  State->BufferSize = sizeof(State->Buffer);
  feme::probe::WarpPrivateContextBuffer Private{&State->Buffer,
                                                &State->BufferSize};
  D3DDDICB_CREATECONTEXTVIRTUAL Context{};
  // WARP's virtual GPU uses the software node; the physical path queries
  // its preferred node during device initialization.
  Context.NodeOrdinal = Owner->VirtualGpu ? 3 : Owner->NodeOrdinal;
  Context.EngineAffinity = Owner->EngineAffinity ? Owner->EngineAffinity : 1;
  Context.pPrivateDriverData = &Private;
  Context.PrivateDriverDataSize = sizeof(Private);
  Result = Owner->UMCallbacks->pfnCreateContextVirtualCb(Runtime, &Context);
  State->Context = Context.hContext;
  Result = checkedCallbackResult(Owner, Result);
  if (SUCCEEDED(Result) && (!State->Context || !State->BufferSize))
    Result = E_UNEXPECTED;
  if (SUCCEEDED(Result))
    Result = createQueueFence(State, State->ReadyFence, State->ReadyValue);
  if (SUCCEEDED(Result))
    Result = createQueueFence(State, State->DoneFence, State->DoneValue);
  if (SUCCEEDED(Result)) {
    State->ReadyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!State->ReadyEvent)
      Result = lastWindowsError();
  }
  if (SUCCEEDED(Result))
    Result = acquireQueueRemovalEvent(State);
  if (SUCCEEDED(Result)) {
    CommandObjectAccess Access;
    Result = createQueueCells(State);
    if (SUCCEEDED(Result)) {
      State->Worker = CreateThread(nullptr, StackSize, runQueue, State,
                                   STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
      if (!State->Worker)
        Result = lastWindowsError();
    }
    if (SUCCEEDED(Result)) {
      State->Next = CommandQueues;
      CommandQueues = State;
    } else
      destroyQueueCells(State);
  }
  if (FAILED(Result)) {
    std::fprintf(stderr, "FeMe queue creation failed: 0x%08lx\n",
                 static_cast<unsigned long>(Result));
    HRESULT Cleanup = releaseQueueResources(State);
    if (FAILED(Cleanup)) {
      Owner->HeapCleanupResult = Cleanup;
      reportError(Device, Cleanup);
    }
    State->~CommandQueue();
    return Result;
  }
  return S_OK;
}

void APIENTRY destroyQueue(D3D12DDI_HDEVICE Device,
                           D3D12DDI_HCOMMANDQUEUE Queue) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  CommandQueue *State;
  {
    CommandObjectAccess Access;
    auto **Entry = findCommandQueue(Queue);
    State = *Entry;
    if (!Owner || !State || State->Owner != Owner) {
      Access.unlock();
      reportError(Device, E_INVALIDARG);
      return;
    }
    *Entry = State->Next;
  }
  AcquireSRWLockExclusive(&State->Lock);
  State->Stopping = true;
  WakeConditionVariable(&State->WorkAvailable);
  ReleaseSRWLockExclusive(&State->Lock);
  if (WaitForSingleObject(State->Worker, INFINITE) != WAIT_OBJECT_0) {
    reportError(Device, lastWindowsError());
    return;
  }
  if (!CloseHandle(State->Worker)) {
    reportError(Device, lastWindowsError());
    return;
  }
  State->Worker = nullptr;
  {
    CommandObjectAccess Access;
    destroyQueueCells(State);
  }
  HRESULT Result = releaseQueueResources(State);
  if (FAILED(Result)) {
    Owner->HeapCleanupResult = Result;
    reportError(Device, Result);
    return;
  }
  State->~CommandQueue();
}

SIZE_T APIENTRY
recorderSize(D3D12DDI_HDEVICE Device,
             const D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *Args) {
  if (!Args || !validQueueFlags(Args->QueueFlags) ||
      Args->RecorderFlags != D3D12DDI_COMMAND_RECORDER_FLAG_NONE) {
    reportError(Device, E_INVALIDARG);
    return 0;
  }
  return sizeof(CommandRecorder);
}

HRESULT APIENTRY
createRecorder(D3D12DDI_HDEVICE Device,
               const D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *Args,
               D3D12DDI_HCOMMANDRECORDER_0040 Recorder) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !Recorder.pDrvPrivate || !Args ||
      !validQueueFlags(Args->QueueFlags) ||
      Args->RecorderFlags != D3D12DDI_COMMAND_RECORDER_FLAG_NONE)
    return E_INVALIDARG;
  HRESULT Result = Owner->QueueRemovalResult.load();
  if (FAILED(Result))
    return Result;
  CommandObjectAccess Access;
  if (*findCommandObject(CommandRecorders, Recorder.pDrvPrivate))
    return E_INVALIDARG;
  feme::probe::WarpMemoryReservation Charge;
  Result = Charge.reserve(sizeof(CommandRecorder));
  if (FAILED(Result))
    return Result;
  auto *State =
      new (Recorder.pDrvPrivate) CommandRecorder{Owner, Args->QueueFlags};
  State->Charge.swap(Charge);
  State->Next = CommandRecorders;
  CommandRecorders = State;
  ++Owner->LiveCommandRecorders;
  return S_OK;
}

void APIENTRY destroyRecorder(D3D12DDI_HDEVICE Device,
                              D3D12DDI_HCOMMANDRECORDER_0040 Recorder) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  CommandObjectAccess Access;
  auto **Entry = findCommandObject(CommandRecorders, Recorder.pDrvPrivate);
  auto *State = *Entry;
  if (!Owner || !State || State->Owner != Owner || State->InUse) {
    Access.unlock();
    reportError(Device, E_INVALIDARG);
    return;
  }
  *Entry = State->Next;
  releaseEpoch(State->Target);
  State->~CommandRecorder();
  --Owner->LiveCommandRecorders;
}

void APIENTRY recorderTarget(D3D12DDI_HDEVICE Device,
                             D3D12DDI_HCOMMANDRECORDER_0040 Recorder,
                             D3D12DDI_HCOMMANDPOOL_0040 Pool) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  CommandObjectAccess Access;
  auto *State = *findCommandObject(CommandRecorders, Recorder.pDrvPrivate);
  auto *Target = *findCommandObject(CommandPools, Pool.pDrvPrivate);
  if (!Owner || !State || State->Owner != Owner || State->InUse ||
      (Pool.pDrvPrivate && (!Target || Target->Owner != Owner))) {
    Access.unlock();
    reportError(Device, E_INVALIDARG);
    return;
  }
  releaseEpoch(State->Target);
  State->Target = Target ? Target->Epoch : nullptr;
  if (State->Target)
    ++State->Target->References;
}

SIZE_T APIENTRY listSize(D3D12DDI_HDEVICE Device,
                         const D3D12DDIARG_CREATE_COMMAND_LIST_0040 *Args) {
  // The runtime does not initialize creation-only flags in size queries.
  if (!Args || Args->NodeMask != 1 ||
      (Args->Type != D3D12DDI_COMMAND_LIST_TYPE_DIRECT &&
       Args->Type != D3D12DDI_COMMAND_LIST_TYPE_BUNDLE) ||
      !validQueueFlags(Args->QueueFlags) ||
      (Args->Type == D3D12DDI_COMMAND_LIST_TYPE_BUNDLE &&
       !(Args->QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_3D))) {
    reportError(Device, E_INVALIDARG);
    return 0;
  }
  return sizeof(CommandList);
}

HRESULT APIENTRY createList(D3D12DDI_HDEVICE Device,
                            const D3D12DDIARG_CREATE_COMMAND_LIST_0040 *Args,
                            D3D12DDI_HCOMMANDLIST List,
                            D3D12DDI_HRTCOMMANDLIST Runtime) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  if (!Owner || !List.pDrvPrivate)
    return E_INVALIDARG;
  if (!listSize(Device, Args))
    return E_INVALIDARG;
  if (Args->CommandListFlags &
      ~(D3D12DDI_COMMAND_LIST_FLAG_ENABLE_MARKERS |
        D3D12DDI_COMMAND_LIST_FLAG_0010_ENABLE_FULLPIPELINE_MARKERS))
    return E_INVALIDARG;
  if (HRESULT Result = Owner->QueueRemovalResult.load(); FAILED(Result))
    return Result;
  if (!Runtime.handle || !Owner->UMCallbacks ||
      !Owner->UMCallbacks->pfnSetCommandListErrorCb ||
      !Owner->UMCallbacks->pfnSetCommandListDDITableCb ||
      !Owner->CommandListTables || !Owner->CommandListTables[Args->Type].handle)
    return E_NOINTERFACE;
  {
    CommandObjectAccess Access;
    if (*findCommandList(List))
      return E_INVALIDARG;
    feme::probe::WarpMemoryReservation Charge;
    HRESULT Result = Charge.reserve(sizeof(CommandList));
    if (FAILED(Result))
      return Result;
    auto *State =
        new (List.pDrvPrivate) CommandList{Owner, Args->QueueFlags, Args->Type};
    State->Charge.swap(Charge);
    State->Runtime = Runtime;
    State->Next = CommandLists;
    CommandLists = State;
    ++Owner->LiveCommandLists;
  }
  Owner->UMCallbacks->pfnSetCommandListDDITableCb(
      Runtime, Owner->CommandListTables[Args->Type]);
  return S_OK;
}

void closeListState(CommandList *State) {
  State->Open = false;
  if (State->Recorder) {
    State->Recorder->InUse = false;
    State->Recorder = nullptr;
    --State->Epoch->Recording;
  }
}

void APIENTRY destroyList(D3D12DDI_HDEVICE Device, D3D12DDI_HCOMMANDLIST List) {
  auto *Owner = static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  CommandObjectAccess Access;
  auto **Entry = findCommandList(List);
  auto *State = *Entry;
  if (!Owner || !State || State->Owner != Owner) {
    Access.unlock();
    reportError(Device, E_INVALIDARG);
    return;
  }
  *Entry = State->Next;
  closeListState(State);
  State->clear();
  releaseEpoch(State->Epoch);
  State->~CommandList();
  --Owner->LiveCommandLists;
}

void APIENTRY resetList(D3D12DDI_HCOMMANDLIST List,
                        const D3D12DDIARG_RESETCOMMANDLIST_0040 *Args) {
  CommandObjectAccess Access;
  auto *State = *findCommandList(List);
  auto *Recorder =
      Args ? *findCommandObject(CommandRecorders,
                                Args->hDrvCommandRecorder.pDrvPrivate)
           : nullptr;
  if (!State || State->Open || !Recorder || Recorder->Owner != State->Owner ||
      (Recorder->Flags & State->Flags) != State->Flags || Recorder->InUse ||
      !Recorder->Target || !Recorder->Target->Alive ||
      (Args->CommandListFlags &
       ~(D3D12DDI_COMMAND_LIST_FLAG_ENABLE_MARKERS |
         D3D12DDI_COMMAND_LIST_FLAG_0010_ENABLE_FULLPIPELINE_MARKERS))) {
    D3D12DDI_HDEVICE Device{State ? State->Owner : nullptr};
    Access.unlock();
    reportError(Device, E_INVALIDARG);
    return;
  }
  State->clear();
  releaseEpoch(State->Epoch);
  State->Epoch = Recorder->Target;
  ++State->Epoch->References;
  State->Generation = State->Epoch->Generation;
  State->Recorder = Recorder;
  Recorder->InUse = true;
  ++State->Epoch->Recording;
  State->Open = true;
  State->ComputeRoot.reset();
  State->GraphicsRoot.reset();
  State->DescriptorHeap = {};
  State->SamplerHeap = {};
}

void reportRecordingError(CommandList *State, HRESULT Result);

void APIENTRY closeList(D3D12DDI_HCOMMANDLIST List) {
  CommandObjectAccess Access;
  auto *State = *findCommandList(List);
  if (!State || !State->Open ||
      (State->ActiveQueries && SUCCEEDED(State->RecordingError))) {
    D3D12DDI_HDEVICE Device{State ? State->Owner : nullptr};
    Access.unlock();
    reportError(Device, E_INVALIDARG);
    return;
  }
  // Like stock's command buffers, the pool's KMD allocations cover what its
  // lists recorded since the last reset.
  UINT64 Need = 0;
  if (auto *Pool = findEpochPool(State->Epoch);
      Pool && State->Generation == State->Epoch->Generation) {
    for (auto *Command = State->First; Command; Command = Command->Next)
      Pool->Used += Command->Charge.size();
    if (Pool->Used > Pool->Capacity) {
      Need = Pool->Used - Pool->Capacity;
      ++State->Epoch->References;
    }
  }
  PoolEpoch *Epoch = State->Epoch;
  feme::probe::WarpDeviceState *Owner = State->Owner;
  if (SUCCEEDED(State->RecordingError) &&
      State->Type == D3D12DDI_COMMAND_LIST_TYPE_DIRECT) {
    HRESULT Result = closeRecording(State);
    if (FAILED(Result)) {
      std::fprintf(stderr, "FeMe WARP immutable recording admission failed\n");
      reportRecordingError(State, Result);
    }
  }
  closeListState(State);
  if (Need) {
    Access.unlock();
    growCommandPool(Owner, Epoch, Need);
  }
}

void reportRecordingError(CommandList *State, HRESULT Result) {
  if (Result != E_OUTOFMEMORY) {
    reportError({State->Owner}, Result);
    return;
  }
  if (SUCCEEDED(State->RecordingError)) {
    State->RecordingError = Result;
    State->Owner->UMCallbacks->pfnSetCommandListErrorCb(State->Runtime, Result);
  }
}

CommandList *recordingList(D3D12DDI_HCOMMANDLIST List) {
  // The runtime serializes recording and destruction of the destination list.
  auto *State = lookupCommandList(List);
  if (!State || !State->Open) {
    reportObjectError(List, E_INVALIDARG);
    return nullptr;
  }
  return FAILED(State->RecordingError) ? nullptr : State;
}

// Work that this driver does not implement (work graphs, and barriers in
// bundles) reports E_NOTIMPL and invalidates the list,
// so a later execution refuses it instead of running without that work.
template <typename Function, typename Entry> struct RefusedListWork;
template <typename Entry, typename... Args>
struct RefusedListWork<void(APIENTRY *)(D3D12DDI_HCOMMANDLIST, Args...),
                       Entry> {
  static void APIENTRY call(D3D12DDI_HCOMMANDLIST List, Args...) {
    LastUnsupported.store(Entry::Name);
    ++UnsupportedCalls;
    std::fprintf(stderr, "FeMe WARP unavailable DDI: %s\n", Entry::Name);
    reportObjectError(List, E_NOTIMPL);
    if (auto *State = lookupCommandList(List);
        State && State->Open && SUCCEEDED(State->RecordingError))
      State->RecordingError = E_NOTIMPL;
  }
};

// Binds a pipeline into the list's state. Access keeps the pipeline's owner
// alive until its compiled pipeline is retained. Like stock, any list type
// accepts any pipeline: the runtime passes a compute list's initial graphics
// pipeline through, and that list has no draw that could use it.
void bindPipeline(CommandList *State, D3D12DDI_HCOMMANDLIST List,
                  const PipelineBinding &Binding, CommandObjectAccess &Access) {
  if (!Binding.Compute) {
    if (!Binding.Graphics) {
      // The runtime's neutral pipeline clears both pipeline slots.
      Access.unlock();
      if (State->Pipeline)
        FeMeWarpDestroyComputePipeline(State->Pipeline);
      State->Pipeline = nullptr;
      State->ThreadsPerGroup = 0;
      if (State->GraphicsPipeline)
        FeMeWarpDestroyGraphicsPipeline(State->GraphicsPipeline);
      State->GraphicsPipeline = nullptr;
      return;
    }
    void *Retained = nullptr;
    HRESULT Result =
        FeMeWarpRetainGraphicsPipeline(Binding.Compiled, &Retained);
    std::copy(std::begin(Binding.DepthBias), std::end(Binding.DepthBias),
              State->Graphics.DepthBias);
    State->Graphics.StripCut = Binding.StripCut;
    Access.unlock();
    if (FAILED(Result)) {
      reportObjectError(List, Result);
      return;
    }
    if (State->Pipeline)
      FeMeWarpDestroyComputePipeline(State->Pipeline);
    State->Pipeline = nullptr;
    State->ThreadsPerGroup = 0;
    if (State->GraphicsPipeline)
      FeMeWarpDestroyGraphicsPipeline(State->GraphicsPipeline);
    State->GraphicsPipeline = Retained;
    State->GraphicsStreamOutput = Binding.StreamOutput;
    State->GraphicsMesh = Binding.Mesh;
    return;
  }
  void *Retained = nullptr;
  HRESULT Result = FeMeWarpRetainComputePipeline(Binding.Compiled, &Retained);
  Access.unlock();
  if (FAILED(Result)) {
    reportObjectError(List, Result);
    return;
  }
  if (State->Pipeline)
    FeMeWarpDestroyComputePipeline(State->Pipeline);
  State->Pipeline = Retained;
  State->ThreadsPerGroup = Binding.ThreadsPerGroup;
  if (State->GraphicsPipeline)
    FeMeWarpDestroyGraphicsPipeline(State->GraphicsPipeline);
  State->GraphicsPipeline = nullptr;
}

void APIENTRY setPipeline(D3D12DDI_HCOMMANDLIST List,
                          D3D12DDI_HPIPELINESTATE Pipeline) {
  auto *State = recordingList(List);
  if (!State)
    return;
  State->RayPipeline = false;
  State->Program.reset();
  CommandObjectAccess Access;
  auto *Object = *findCommandObject(Pipelines, Pipeline.pDrvPrivate);
  if (!Object || Object->Owner != State->Owner) {
    Access.unlock();
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  PipelineBinding Binding;
  Binding.Compiled = Object->Compiled;
  Binding.Compute = Object->Compute;
  Binding.Graphics = Object->Graphics;
  Binding.StreamOutput = Object->StreamOutput;
  Binding.Mesh = Object->Mesh;
  Binding.ThreadsPerGroup = Object->ThreadsPerGroup;
  std::copy(std::begin(Object->DepthBias), std::end(Object->DepthBias),
            Binding.DepthBias);
  Binding.StripCut = Object->StripCut;
  bindPipeline(State, List, Binding, Access);
}

HRESULT bindRoot(CommandList &State, RootBindingState &Bound,
                 D3D12DDI_HROOTSIGNATURE Root) {
  RegistryReadAccess Access(State.Owner->RootSignatureLock);
  auto *Signature = findRoot(*State.Owner, Root);
  if (!Signature && Root.pDrvPrivate)
    return E_INVALIDARG;
  UINT64 Identity = Signature ? Signature->Identity : 0;
  if (Bound.RootIdentity == Identity)
    return S_OK;
  feme::probe::WarpMemoryReservation RangesCharge;
  FeMeWarpBindingStorage<BufferTableRange> Ranges;
  HRESULT Result = allocateBindingStorage(
      Ranges, RangesCharge, Signature ? Signature->RangeCount : 0);
  if (FAILED(Result)) {
    std::fprintf(stderr, "FeMe WARP root snapshot admission failed\n");
    return Result;
  }
  if (Signature && Signature->RangeCount)
    std::copy_n(Signature->Ranges.data(), Signature->RangeCount, Ranges.data());
  feme::probe::WarpMemoryReservation SamplersCharge;
  FeMeWarpBindingStorage<StaticSamplerState> Samplers;
  Result = allocateBindingStorage(
      Samplers, SamplersCharge, Signature ? Signature->StaticSamplerCount : 0);
  if (FAILED(Result)) {
    std::fprintf(stderr, "FeMe WARP root snapshot admission failed\n");
    return Result;
  }
  if (Signature && Signature->StaticSamplerCount)
    std::copy_n(Signature->StaticSamplers.data(), Signature->StaticSamplerCount,
                Samplers.data());
  Bound.RootRanges = std::move(Ranges);
  Bound.RangesCharge.swap(RangesCharge);
  Bound.StaticSamplers = std::move(Samplers);
  Bound.SamplersCharge.swap(SamplersCharge);
  Bound.RootIdentity = Identity;
  Bound.RootCount = Signature ? Signature->Count : 0;
  Bound.StaticSamplerCount = Signature ? Signature->StaticSamplerCount : 0;
  if (Signature)
    Bound.RootParameters = Signature->Parameters;
  Bound.clearArguments();
  return S_OK;
}

void APIENTRY setComputeRoot(D3D12DDI_HCOMMANDLIST List,
                             D3D12DDI_HROOTSIGNATURE Root) {
  if (auto *State = recordingList(List)) {
    HRESULT Result = bindRoot(*State, State->ComputeRoot, Root);
    if (FAILED(Result))
      reportRecordingError(State, Result);
  }
}

void APIENTRY setGraphicsRoot(D3D12DDI_HCOMMANDLIST List,
                              D3D12DDI_HROOTSIGNATURE Root) {
  if (auto *State = recordingList(List)) {
    HRESULT Result = bindRoot(*State, State->GraphicsRoot, Root);
    if (FAILED(Result))
      reportRecordingError(State, Result);
  }
}

void setRootBuffer(D3D12DDI_HCOMMANDLIST List, bool Graphics, UINT Index,
                   UINT64 Address, UINT Namespace) {
  auto *Recording = recordingList(List);
  if (!Recording)
    return;
  auto *State = Graphics ? &Recording->GraphicsRoot : &Recording->ComputeRoot;
  void *Data = nullptr;
  UINT64 Size = 0;
  HRESULT Result =
      Address ? feme::probe::getWarpBufferAddress(Recording->Owner, Address,
                                                  Data, Size, Namespace == 2)
              : S_OK;
  if (Index >= State->RootCount || Address % (Namespace == 3 ? 256 : 4) ||
      State->RootParameters[Index].Namespace != Namespace ||
      State->RootParameters[Index].ConstantCount ||
      State->RootParameters[Index].RangeCount || FAILED(Result)) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  State->RootAddresses[Index] = Address;
}

template <bool Graphics, UINT Namespace>
void APIENTRY setRootView(D3D12DDI_HCOMMANDLIST List, UINT Index,
                          D3D12DDI_GPU_VIRTUAL_ADDRESS Address) {
  setRootBuffer(List, Graphics, Index, Address, Namespace);
}

void setRootConstants(D3D12DDI_HCOMMANDLIST List, bool Graphics, UINT Index,
                      UINT Count, const void *Data, UINT Offset) {
  auto *Recording = recordingList(List);
  if (!Recording)
    return;
  auto *State = Graphics ? &Recording->GraphicsRoot : &Recording->ComputeRoot;
  if (Index >= State->RootCount ||
      !State->RootParameters[Index].ConstantCount || (Count && !Data)) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  const auto &Parameter = State->RootParameters[Index];
  if (Offset > Parameter.ConstantCount ||
      Count > Parameter.ConstantCount - Offset) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  if (Count)
    std::memcpy(State->RootConstants.data() + Parameter.ConstantOffset + Offset,
                Data, Count * sizeof(UINT));
}

template <bool Graphics>
void APIENTRY setRootConstantsFor(D3D12DDI_HCOMMANDLIST List, UINT Index,
                                  UINT Count, const void *Data, UINT Offset) {
  setRootConstants(List, Graphics, Index, Count, Data, Offset);
}

template <bool Graphics>
void APIENTRY setRootConstant(D3D12DDI_HCOMMANDLIST List, UINT Index, UINT Data,
                              UINT Offset) {
  setRootConstants(List, Graphics, Index, 1, &Data, Offset);
}

template <bool Graphics>
void APIENTRY setRootTable(D3D12DDI_HCOMMANDLIST List, UINT Index,
                           D3D12DDI_GPU_DESCRIPTOR_HANDLE Address) {
  auto *Recording = recordingList(List);
  if (!Recording)
    return;
  auto *State = Graphics ? &Recording->GraphicsRoot : &Recording->ComputeRoot;
  DescriptorAccess Access;
  if (Index >= State->RootCount || !State->RootParameters[Index].RangeCount) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  if (!tableHeap(Recording->Owner, Address.ptr,
                 State->RootParameters[Index].Namespace == 4)) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  State->RootTables[Index] = Address.ptr;
}

// Root parameters reach compute shaders only with ALL visibility; a graphics
// stage also sees its own VERTEX or PIXEL parameters.
bool visibleTo(const RecordedCommand &Command,
               D3D12DDI_SHADER_VISIBILITY Visibility) {
  if (Visibility == D3D12DDI_SHADER_VISIBILITY_ALL)
    return true;
  if (!Command.GraphicsPipeline)
    return false;
  constexpr D3D12DDI_SHADER_VISIBILITY Stages[] = {
      D3D12DDI_SHADER_VISIBILITY_VERTEX,
      D3D12DDI_SHADER_VISIBILITY_PIXEL,
      D3D12DDI_SHADER_VISIBILITY_GEOMETRY,
      D3D12DDI_SHADER_VISIBILITY_HULL,
      D3D12DDI_SHADER_VISIBILITY_HULL,
      D3D12DDI_SHADER_VISIBILITY_DOMAIN,
      D3D12DDI_SHADER_VISIBILITY_AMPLIFICATION,
      D3D12DDI_SHADER_VISIBILITY_MESH};
  return Command.Stage < std::size(Stages) &&
         Visibility == Stages[Command.Stage];
}

HRESULT bindingRequirement(const RecordedCommand &Command, UINT Index,
                           FeMeWarpBindingRequirement &Requirement) {
  return Command.GraphicsPipeline
             ? FeMeWarpGetGraphicsBindingRequirement(
                   Command.GraphicsPipeline, Command.Stage, Index, &Requirement)
             : FeMeWarpGetComputeBindingRequirement(Command.Pipeline, Index,
                                                    &Requirement);
}

HRESULT validateRootAddress(const RecordedCommand &Command, UINT Namespace,
                            UINT Space, UINT Register, UINT64 Address) {
  return Command.GraphicsPipeline
             ? FeMeWarpValidateGraphicsRootBufferAddress(
                   Command.GraphicsPipeline, Command.Stage, Namespace, Space,
                   Register, Address)
             : FeMeWarpValidateComputeRootBufferAddress(
                   Command.Pipeline, Namespace, Space, Register, Address);
}

// Snapshot the root arguments visible to the command's shader stage. Without
// HeapEntries, SM 6.6 heap-direct indexing entries are left to the caller.
HRESULT prepareBindings(feme::probe::WarpDeviceState *Owner,
                        D3D12DDI_HDESCRIPTORHEAP DescriptorHeap,
                        D3D12DDI_HDESCRIPTORHEAP SamplerHeap,
                        const RootBindingState &Root, RecordedCommand *Command,
                        const IndirectDispatchLayout *Indirect,
                        bool HeapEntries = true) {
  HRESULT Result = S_OK;
  Command->RootConstants = Root.RootConstants;
  Command->DescriptorHeap = DescriptorHeap;
  Command->SamplerHeap = SamplerHeap;
  for (UINT I = 0; I < Root.RootCount; ++I) {
    const auto &Parameter = Root.RootParameters[I];
    if (!visibleTo(*Command, Parameter.Visibility))
      continue;
    if (Parameter.RangeCount) {
      if (!Root.RootTables[I])
        continue;
      DescriptorAccess Access;
      auto *Heap =
          tableHeap(Owner, Root.RootTables[I], Parameter.Namespace == 4);
      if (!Heap)
        return E_INVALIDARG;
      for (UINT J = 0; J < Parameter.RangeCount; ++J) {
        const auto &Range = Root.RootRanges[Parameter.RangeBase + J];
        for (UINT RequirementIndex = 0;; ++RequirementIndex) {
          FeMeWarpBindingRequirement Requirement;
          Result = bindingRequirement(*Command, RequirementIndex, Requirement);
          if (Result == S_FALSE)
            break;
          if (FAILED(Result))
            return Result;
          // A zero count marks an SM 6.6 heap-direct-indexing requirement,
          // which names no register range.
          if (!Requirement.Count)
            continue;
          bool Runtime = Requirement.Count == UINT_MAX;
          UINT64 End = Range.Count == std::numeric_limits<UINT>::max()
                           ? UINT64{1} << 32
                           : UINT64{Range.Register} + Range.Count;
          if (Requirement.Namespace != Range.Namespace ||
              Requirement.Space != Range.Space ||
              Requirement.Register < Range.Register ||
              Requirement.Register >= End ||
              (!Runtime &&
               UINT64{Requirement.Register} + Requirement.Count > End))
            continue;
          UINT Count = Requirement.Count;
          if (Runtime) {
            auto *Base = descriptorTableSlot(Heap, Root.RootTables[I], 0);
            UINT64 Offset =
                UINT64{Range.Offset} + Requirement.Register - Range.Register;
            if (!Base || Requirement.Class > 2)
              return E_INVALIDARG;
            UINT64 Available =
                Heap->Desc.NumDescriptors - (Base - Heap->Slots.get());
            if (Offset > Available)
              return E_INVALIDARG;
            // Slots past the heap's highest write hold no descriptor, and
            // reading one is undefined; leave them out of the extent, where
            // indexing reads a null descriptor. Binding every slot of a
            // large heap (e.g. GPU-based validation's) per stage would cost
            // gigabytes.
            UINT64 First = UINT64(Base - Heap->Slots.get()) + Offset;
            UINT64 Written = Heap->WrittenSlots.load(std::memory_order_relaxed);
            Count = static_cast<UINT>(
                std::min({Available - Offset, End - Requirement.Register,
                          Written > First ? Written - First : 0}));
            FeMeWarpRuntimeBindingExtent Extent{
                sizeof(Extent),    Requirement.Class,    Requirement.Namespace,
                Requirement.Space, Requirement.Register, Count};
            UINT Existing = 0;
            for (; Existing != Command->RuntimeExtentCount; ++Existing) {
              const auto &Other = Command->RuntimeExtents[Existing];
              if (std::tie(Other.Class, Other.Namespace, Other.Space,
                           Other.Register) ==
                  std::tie(Extent.Class, Extent.Namespace, Extent.Space,
                           Extent.Register)) {
                if (Other.Count != Count)
                  return E_INVALIDARG;
                break;
              }
            }
            if (Existing == Command->RuntimeExtentCount) {
              if (Existing == UINT_MAX)
                return E_INVALIDARG;
              if (Existing == Command->RuntimeExtents.size()) {
                Result = growBindingStorage(Command->RuntimeExtents,
                                            Command->ExtentsCharge, Existing);
                if (FAILED(Result))
                  return Result;
              }
              Command->RuntimeExtents[Command->RuntimeExtentCount++] = Extent;
            }
          }
          if (Runtime && !Count)
            continue;
          // A runtime-sized range records one binding for its extent; the
          // bound heap may hold far more slots than the shader indexes.
          for (UINT K = 0; K < (Runtime ? 1 : Count); ++K) {
            UINT Register = Requirement.Register + K;
            UINT64 Offset = UINT64{Range.Offset} + Register - Range.Register;
            if (Offset > std::numeric_limits<UINT>::max())
              return E_INVALIDARG;
            auto *Slot = descriptorTableSlot(Heap, Root.RootTables[I],
                                             static_cast<UINT>(Offset));
            if (!Slot && Runtime)
              return E_INVALIDARG;
            if (Command->BindingCount == std::numeric_limits<UINT>::max())
              return E_INVALIDARG;
            if (Command->BindingCount == Command->Bindings.size()) {
              Result =
                  growBindingStorage(Command->Bindings, Command->BindingsCharge,
                                     Command->BindingCount);
              if (FAILED(Result))
                return Result;
            }
            auto &Binding = Command->Bindings[Command->BindingCount++];
            Binding.TableDescriptor =
                Slot ? reinterpret_cast<UINT64>(Slot) : Root.RootTables[I];
            Binding.OutOfHeap = !Slot;
            Binding.Namespace = Range.Namespace;
            Binding.Space = Range.Space;
            Binding.Register = Register;
            Binding.Class = Requirement.Class;
            Binding.Kind = Requirement.Kind;
            Binding.StructuredStride = Requirement.StructuredStride;
            Binding.ImageKind = Requirement.ImageKind;
            Binding.SamplerMode = Requirement.SamplerMode;
            Binding.ComponentType = Requirement.ComponentType;
            Binding.RuntimeExtent = Runtime;
            Binding.RangeCount = Runtime ? Count : 0;
          }
        }
      }
      continue;
    }
    const IndirectBufferArgument *IndirectBuffer = nullptr;
    if (Indirect)
      for (UINT J = 0; J < Indirect->BufferArgumentCount; ++J)
        if (Indirect->Buffers[J].RootParameterIndex == I)
          IndirectBuffer = &Indirect->Buffers[J];
    if (!Parameter.ConstantCount && !Root.RootAddresses[I] && !IndirectBuffer)
      continue;
    if (Command->BindingCount == std::numeric_limits<UINT>::max())
      return E_INVALIDARG;
    if (Command->BindingCount == Command->Bindings.size()) {
      Result = growBindingStorage(Command->Bindings, Command->BindingsCharge,
                                  Command->BindingCount);
      if (FAILED(Result))
        return Result;
    }
    auto &Binding = Command->Bindings[Command->BindingCount++];
    if (Parameter.ConstantCount) {
      Binding.ConstantOffset = Parameter.ConstantOffset;
      Binding.ConstantCount = Parameter.ConstantCount;
    } else if (IndirectBuffer) {
      Binding.IndirectAddress = true;
      Binding.IndirectOffset = IndirectBuffer->SourceOffset;
    } else {
      // Like stock, an invalid root address (e.g. an unwritten shader record
      // argument) is only an error if the shader reads it; execution checks
      // it again.
      Binding.Address = Root.RootAddresses[I];
    }
    Binding.Namespace = Parameter.Namespace;
    Binding.Space = Parameter.Space;
    Binding.Register = Parameter.Register;
    // A root SRV a shader declares as an acceleration structure binds its
    // address instead of buffer memory.
    for (UINT Index = 0; !Parameter.ConstantCount && Parameter.Namespace == 1;
         ++Index) {
      FeMeWarpBindingRequirement Requirement;
      Result = bindingRequirement(*Command, Index, Requirement);
      if (Result == S_FALSE)
        break;
      if (FAILED(Result))
        return Result;
      if (Requirement.Kind == 3 && Requirement.Namespace == 1 &&
          Requirement.Space == Parameter.Space &&
          Requirement.Register <= Parameter.Register &&
          UINT64{Parameter.Register} <
              UINT64{Requirement.Register} + Requirement.Count)
        Binding.Kind = 3;
    }
    Result = S_OK;
  }
  Result =
      allocateBindingStorage(Command->StaticSamplers, Command->SamplersCharge,
                             Root.StaticSamplerCount);
  if (FAILED(Result))
    return Result;
  for (UINT I = 0; I < Root.StaticSamplerCount; ++I) {
    const auto &Sampler = Root.StaticSamplers[I];
    if (!visibleTo(*Command, Sampler.Visibility))
      continue;
    Command->StaticSamplers[Command->StaticSamplerCount++] = Sampler.Sampler;
  }
  if (Command->BindingCount) {
    // Aliased shader declarations share one recorded identity.
    auto Key = [](const RecordedBinding &Binding) {
      return std::tuple{Binding.Namespace, Binding.Space, Binding.Register};
    };
    auto *First = Command->Bindings.data();
    auto *End = First + Command->BindingCount;
    std::sort(First, End,
              [&](const auto &A, const auto &B) { return Key(A) < Key(B); });
    auto Target = [](const RecordedBinding &Binding) {
      return std::tuple{Binding.TableDescriptor,
                        Binding.Address,
                        Binding.ConstantOffset,
                        Binding.ConstantCount,
                        Binding.IndirectAddress,
                        Binding.IndirectOffset,
                        Binding.Class,
                        Binding.Kind,
                        Binding.StructuredStride,
                        Binding.ImageKind,
                        Binding.SamplerMode,
                        Binding.ComponentType,
                        Binding.RuntimeExtent,
                        Binding.RangeCount};
    };
    for (UINT I = 1; I < Command->BindingCount; ++I)
      if (Key(First[I - 1]) == Key(First[I]) &&
          Target(First[I - 1]) != Target(First[I]))
        return E_INVALIDARG;
    Command->BindingCount =
        static_cast<UINT>(std::unique(First, End,
                                      [&](const auto &A, const auto &B) {
                                        return Key(A) == Key(B);
                                      }) -
                          First);
  }
  if (!HeapEntries)
    return S_OK;
  // SM 6.6 heap-direct indexing sees the whole bound heap: one entry per slot
  // in FeMeWarpDescriptorHeapSpace for each heap class the shader indexes,
  // resolved from the live slot at execution.
  std::array<bool, 3> HeapClasses{};
  for (UINT Index = 0;; ++Index) {
    FeMeWarpBindingRequirement Requirement;
    Result = bindingRequirement(*Command, Index, Requirement);
    if (Result == S_FALSE)
      break;
    if (FAILED(Result))
      return Result;
    if (Requirement.Count)
      continue;
    if (Requirement.Class > 2)
      return E_INVALIDARG;
    HeapClasses[Requirement.Class] = true;
  }
  for (UINT Class = 0; Class != 3; ++Class) {
    if (!HeapClasses[Class])
      continue;
    auto *Heap = *findDescriptorHeap(Class == 2 ? SamplerHeap : DescriptorHeap);
    if (!Heap || Heap->Owner != Owner)
      return E_INVALIDARG;
    auto Base = reinterpret_cast<UINT64>(Heap->Slots.get());
    if (Heap->Desc.NumDescriptors && !descriptorTableSlot(Heap, Base, 0))
      return E_INVALIDARG;
    for (UINT Slot = 0, Slots = std::min<UINT>(
                            Heap->Desc.NumDescriptors,
                            Heap->WrittenSlots.load(std::memory_order_relaxed));
         Slot < Slots; ++Slot) {
      if (Command->BindingCount == std::numeric_limits<UINT>::max())
        return E_INVALIDARG;
      if (Command->BindingCount == Command->Bindings.size()) {
        Result = growBindingStorage(Command->Bindings, Command->BindingsCharge,
                                    Command->BindingCount);
        if (FAILED(Result))
          return Result;
      }
      auto &Binding = Command->Bindings[Command->BindingCount++];
      Binding = {};
      Binding.TableDescriptor = Base + UINT64{Slot} * sizeof(DescriptorSlot);
      Binding.Namespace = Class == 2 ? 4 : 0;
      Binding.Space = FeMeWarpDescriptorHeapSpace;
      Binding.HeapEntry = true;
      Binding.Register = Slot;
      Binding.Class = Class;
    }
  }
  return S_OK;
}

HRESULT prepareBindings(const CommandList &List, const RootBindingState &Root,
                        RecordedCommand *Command,
                        const IndirectDispatchLayout *Indirect) {
  return prepareBindings(List.Owner, List.DescriptorHeap, List.SamplerHeap,
                         Root, Command, Indirect);
}

// Each dimension holds at most 65535 groups, but a one-dimensional grid may
// reach Max1DDispatchSize (UINT32_MAX), as stock reports.
bool dispatchInRange(UINT X, UINT Y, UINT Z) {
  return (Y == 1 && Z == 1) || (X <= 65535 && Y <= 65535 && Z <= 65535);
}

HRESULT prepareDispatch(CommandList *State,
                        std::unique_ptr<RecordedCommand> &Command,
                        const IndirectDispatchLayout *Indirect = nullptr,
                        bool Rays = false, bool Graph = false) {
  if (!State->Pipeline || State->RayPipeline != Rays ||
      bool(State->Program) != Graph)
    return E_INVALIDARG;
  HRESULT Result = allocateRecordedCommand(Command);
  if (FAILED(Result))
    return Result;
  Result = FeMeWarpRetainComputePipeline(State->Pipeline, &Command->Pipeline);
  if (FAILED(Result))
    return Result;
  Command->ThreadsPerGroup = State->ThreadsPerGroup;
  Result = prepareBindings(*State, State->ComputeRoot, Command.get(), Indirect);
  if (FAILED(Result))
    return Result;
  return allocateDispatchWorkspace(Command.get());
}

// Graphics stage bindings borrow the draw's retained pipeline.
HRESULT prepareGraphicsStage(CommandList &State, RecordedCommand &Draw,
                             UINT Stage,
                             const IndirectDispatchLayout *Indirect) {
  auto &Command = Draw.StageBindings[Stage];
  HRESULT Result = allocateRecordedCommand(Command);
  if (FAILED(Result))
    return Result;
  Command->GraphicsPipeline = Draw.Graphics->Pipeline;
  Command->Stage = Stage;
  Result = prepareBindings(State, State.GraphicsRoot, Command.get(), Indirect);
  if (FAILED(Result))
    return Result;
  return allocateDispatchWorkspace(Command.get());
}

HRESULT prepareDraw(CommandList &State,
                    std::unique_ptr<RecordedCommand> &Command,
                    const IndirectDispatchLayout *Indirect);

void APIENTRY dispatch(D3D12DDI_HCOMMANDLIST List, UINT X, UINT Y, UINT Z) {
  auto *State = recordingList(List);
  if (!State)
    return;
  // Dispatching with no compute pipeline bound, such as after binding a
  // graphics pipeline, dispatches nothing.
  if (!State->Pipeline && dispatchInRange(X, Y, Z))
    return;
  std::unique_ptr<RecordedCommand> Command;
  HRESULT Result =
      dispatchInRange(X, Y, Z) ? prepareDispatch(State, Command) : E_INVALIDARG;
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  Command->Dispatch.GroupCount[0] = X;
  Command->Dispatch.GroupCount[1] = Y;
  Command->Dispatch.GroupCount[2] = Z;
  State->append(Command.release());
}

void APIENTRY setPipelineState1(D3D12DDI_HCOMMANDLIST List,
                                D3D12DDI_HSTATEOBJECT_0054 Handle) {
  auto *State = recordingList(List);
  if (!State)
    return;
  CommandObjectAccess Access;
  auto *Object = findStateObject(Handle.pDrvPrivate);
  if (!Object || Object->Owner != State->Owner ||
      Object->Type != D3D12DDI_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE ||
      !(State->Flags & D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE)) {
    Access.unlock();
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  void *Retained = nullptr;
  HRESULT Result =
      Object->Pipeline
          ? FeMeWarpRetainComputePipeline(Object->Pipeline, &Retained)
          : S_OK;
  auto LocalRoots = Object->LocalRoots;
  Access.unlock();
  if (FAILED(Result)) {
    reportObjectError(List, Result);
    return;
  }
  if (State->Pipeline)
    FeMeWarpDestroyComputePipeline(State->Pipeline);
  State->Pipeline = Retained;
  State->ThreadsPerGroup = 0;
  State->RayPipeline = true;
  State->LocalRoots = std::move(LocalRoots);
  State->Program.reset();
  if (State->GraphicsPipeline)
    FeMeWarpDestroyGraphicsPipeline(State->GraphicsPipeline);
  State->GraphicsPipeline = nullptr;
}

void APIENTRY dispatchRays(D3D12DDI_HCOMMANDLIST List,
                           const D3D12DDIARG_DISPATCH_RAYS_0054 *Args) {
  auto *State = recordingList(List);
  if (!State)
    return;
  std::unique_ptr<RecordedCommand> Command;
  HRESULT Result =
      Args ? prepareDispatch(State, Command, nullptr, true) : E_INVALIDARG;
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  Command->Type = RecordedCommand::Kind::DispatchRays;
  Command->Rays = *Args;
  Command->LocalRoots = State->LocalRoots;
  State->append(Command.release());
}

// The owner's work graph with this identifier; the caller holds
// CommandObjectAccess.
std::shared_ptr<const WorkGraphProgram>
findGraphProgram(const feme::probe::WarpDeviceState *Owner,
                 const D3D12DDI_SET_WORK_GRAPH_DESC_0108 &Desc) {
  for (auto *Object = StateObjects; Object; Object = Object->Next)
    if (Object->Owner == Owner)
      for (const auto &Candidate : Object->Programs)
        if (auto Other = programIdentifier(*Candidate);
            !std::memcmp(&Desc.ProgramIdentifier, &Other, sizeof(Other)))
          return Candidate;
  return nullptr;
}
// The owner's generic program with this identifier; the caller holds
// CommandObjectAccess.
const GenericProgram *
findGenericProgram(const feme::probe::WarpDeviceState *Owner,
                   const D3D12DDI_PROGRAM_IDENTIFIER_0108 &Identifier) {
  for (auto *Object = StateObjects; Object; Object = Object->Next)
    if (Object->Owner == Owner)
      for (const auto &Candidate : Object->GenericPrograms)
        if (auto Other = programIdentifier(*Candidate);
            !std::memcmp(&Identifier, &Other, sizeof(Other)))
          return Candidate.get();
  return nullptr;
}

void APIENTRY setProgram(D3D12DDI_HCOMMANDLIST List,
                         const D3D12DDI_SET_PROGRAM_DESC_0108 *Desc) {
  auto *State = recordingList(List);
  if (!State)
    return;
  // Like stock, SetProgram has no ray tracing pipeline branch (G5).
  if (Desc && Desc->Type == D3D12DDI_PROGRAM_TYPE_RAYTRACING_PIPELINE_0108)
    return;
  // Like stock, a generic program binds its pipeline as SetPipelineState
  // would, leaving the root signature alone.
  if (Desc && Desc->Type == D3D12DDI_PROGRAM_TYPE_GENERIC_PIPELINE_0108) {
    State->RayPipeline = false;
    State->Program.reset();
    State->LocalRoots.reset();
    CommandObjectAccess Access;
    if (const auto *Program = findGenericProgram(
            State->Owner, Desc->GenericPipeline.ProgramIdentifier)) {
      bindPipeline(State, List, Program->Pipeline, Access);
      return;
    }
    Access.unlock();
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  if (Desc && Desc->Type != D3D12DDI_PROGRAM_TYPE_WORK_GRAPH_0108) {
    reportRecordingError(State, E_NOTIMPL);
    return;
  }
  // Like stock, backing memory of 4 GiB or more is refused (G1).
  if (!Desc || !(State->Flags & D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE) ||
      Desc->WorkGraph.BackingMemory.SizeInBytes > UINT_MAX) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  void *Retained = nullptr;
  HRESULT Result = E_INVALIDARG;
  std::shared_ptr<const WorkGraphProgram> Program;
  {
    CommandObjectAccess Access;
    Program = findGraphProgram(State->Owner, Desc->WorkGraph);
    if (Program)
      Result = FeMeWarpRetainComputePipeline(Program->Pipeline, &Retained);
  }
  if (FAILED(Result)) {
    reportObjectError(List, Result);
    return;
  }
  if (State->Pipeline)
    FeMeWarpDestroyComputePipeline(State->Pipeline);
  State->Pipeline = Retained;
  State->ThreadsPerGroup = 0;
  State->RayPipeline = false;
  State->LocalRoots.reset();
  State->Program = std::move(Program);
  State->ProgramDesc = Desc->WorkGraph;
  if (State->GraphicsPipeline)
    FeMeWarpDestroyGraphicsPipeline(State->GraphicsPipeline);
  State->GraphicsPipeline = nullptr;
}

// Inputs bigger than this are refused when recorded.
constexpr UINT64 MaxGraphInputBytes = UINT64{1} << 32;

HRESULT recordGraphInputs(const D3D12DDI_DISPATCH_GRAPH_DESC_0108 &Desc,
                          GraphCommand &Out) {
  const auto &Program = *Out.Program;
  Out.Mode = Desc.Mode;
  auto Add = [&](const D3D12DDI_NODE_CPU_INPUT_0108 &Input) {
    // Like stock's unchecked index, an entrypoint past the program's is
    // bounded: FeMe drops the input (G3, WG-D3).
    if (Input.EntrypointIndex >= Program.Entrypoints.size() ||
        !Input.NumRecords)
      return S_OK;
    UINT Size = Program.Entrypoints[Input.EntrypointIndex].second;
    UINT64 Bytes = UINT64{Input.NumRecords} * Size;
    if (Bytes && !Input.pRecords)
      return E_INVALIDARG;
    if (Bytes > MaxGraphInputBytes - Out.Records.size())
      return E_OUTOFMEMORY;
    size_t Offset = Out.Records.size();
    Out.Records.resize(Offset + size_t(Bytes));
    Out.Inputs.push_back({Input.EntrypointIndex, Input.NumRecords, Offset});
    const auto *Source = static_cast<const std::uint8_t *>(Input.pRecords);
    for (UINT I = 0; Size && I < Input.NumRecords; ++I)
      std::memcpy(Out.Records.data() + Offset + size_t(I) * Size,
                  Source + I * Input.RecordStrideInBytes, Size);
    return S_OK;
  };
  switch (Desc.Mode) {
  case D3D12DDI_DISPATCH_MODE_NODE_CPU_INPUT_0108:
    return Add(Desc.NodeCPUInput);
  case D3D12DDI_DISPATCH_MODE_MULTI_NODE_CPU_INPUT_0108: {
    const auto &Multi = Desc.MultiNodeCPUInput;
    if (Multi.NumNodeInputs && !Multi.pNodeInputs)
      return E_INVALIDARG;
    const auto *Inputs =
        reinterpret_cast<const std::uint8_t *>(Multi.pNodeInputs);
    for (UINT I = 0; I < Multi.NumNodeInputs; ++I) {
      D3D12DDI_NODE_CPU_INPUT_0108 Input;
      std::memcpy(&Input, Inputs + I * Multi.NodeInputStrideInBytes,
                  sizeof(Input));
      if (HRESULT Result = Add(Input); FAILED(Result))
        return Result;
    }
    return S_OK;
  }
  case D3D12DDI_DISPATCH_MODE_NODE_GPU_INPUT_0108:
    Out.GPUInput = Desc.NodeGPUInput;
    return S_OK;
  case D3D12DDI_DISPATCH_MODE_MULTI_NODE_GPU_INPUT_0108:
    Out.GPUInput = Desc.MultiNodeGPUInput;
    return S_OK;
  default:
    return E_INVALIDARG;
  }
}

void APIENTRY dispatchGraph(D3D12DDI_HCOMMANDLIST List,
                            const D3D12DDI_DISPATCH_GRAPH_DESC_0108 *Desc) {
  auto *State = recordingList(List);
  if (!State)
    return;
  std::unique_ptr<RecordedCommand> Command;
  std::unique_ptr<GraphCommand> Graph(new (std::nothrow) GraphCommand);
  HRESULT Result = !Graph ? E_OUTOFMEMORY
                   : Desc && State->Program
                       ? prepareDispatch(State, Command, nullptr, false, true)
                       : E_INVALIDARG;
  if (SUCCEEDED(Result)) {
    Graph->Program = State->Program;
    Graph->Backing = State->ProgramDesc.BackingMemory;
    Graph->LocalTable = State->ProgramDesc.NodeLocalRootArgumentsTable;
    Result = recordGraphInputs(*Desc, *Graph);
  }
  // Mesh nodes rasterize, so their graphs need a direct list.
  if (SUCCEEDED(Result) && Graph->Program->HasMeshNodes) {
    if (State->Type != D3D12DDI_COMMAND_LIST_TYPE_DIRECT ||
        !(State->Flags & D3D12DDI_COMMAND_QUEUE_FLAG_3D))
      Result = E_INVALIDARG;
    else
      Graph->Graphics.reset(new (std::nothrow)
                                GraphicsBindings(State->Graphics));
    if (SUCCEEDED(Result) && !Graph->Graphics)
      Result = E_OUTOFMEMORY;
  }
  if (SUCCEEDED(Result) && !Graph->Records.empty())
    Result = Graph->Charge.reserve(Graph->Records.size());
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  Command->Type = RecordedCommand::Kind::DispatchGraph;
  Command->Graph = std::move(Graph);
  State->append(Command.release());
}

void APIENTRY executeIndirect(D3D12DDI_HCOMMANDLIST List,
                              D3D12DDI_HCOMMANDSIGNATURE Signature,
                              UINT MaxCommandCount,
                              D3D12DDIARG_BUFFER_PLACEMENT ArgumentBuffer,
                              D3D12DDIARG_BUFFER_PLACEMENT CountBuffer) {
  auto *State = recordingList(List);
  if (!State)
    return;
  UINT ByteStride = 0;
  IndirectDispatchLayout Layout;
  {
    CommandSignatureAccess Access;
    auto *Object = *findCommandSignature(Signature);
    if (Object && Object->Owner == State->Owner) {
      ByteStride = Object->ByteStride;
      Layout = Object->Layout;
    }
  }
  bool Rays = Layout.Terminal == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
  bool Draw =
      Layout.Terminal != D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH && !Rays;
  auto &Root = Draw ? State->GraphicsRoot : State->ComputeRoot;
  if (!ByteStride ||
      (Layout.RootIdentity && Layout.RootIdentity != Root.RootIdentity) ||
      ArgumentBuffer.BaseAddress.UMD.Offset % sizeof(UINT) ||
      CountBuffer.BaseAddress.UMD.Offset % sizeof(UINT) ||
      (!CountBuffer.BaseAddress.UMD.hResource.pDrvPrivate &&
       CountBuffer.BaseAddress.UMD.Offset)) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  void *Data = nullptr;
  HRESULT Result = feme::probe::getWarpBufferRange(
      State->Owner, ArgumentBuffer.BaseAddress.UMD.hResource,
      ArgumentBuffer.BaseAddress.UMD.Offset,
      UINT64(MaxCommandCount) * ByteStride, Data);
  if (SUCCEEDED(Result) && CountBuffer.BaseAddress.UMD.hResource.pDrvPrivate)
    Result = feme::probe::getWarpBufferRange(
        State->Owner, CountBuffer.BaseAddress.UMD.hResource,
        CountBuffer.BaseAddress.UMD.Offset, sizeof(UINT), Data);
  std::unique_ptr<RecordedCommand> Command;
  // DISPATCH_MESH needs a mesh pipeline and DRAW* a conventional one.
  if (SUCCEEDED(Result) && Draw &&
      State->GraphicsMesh !=
          (Layout.Terminal == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH))
    Result = E_INVALIDARG;
  if (SUCCEEDED(Result))
    Result = Draw ? prepareDraw(*State, Command, &Layout)
                  : prepareDispatch(State, Command, &Layout, Rays);
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  Command->Type = Draw   ? RecordedCommand::Kind::IndirectDraw
                  : Rays ? RecordedCommand::Kind::IndirectDispatchRays
                         : RecordedCommand::Kind::IndirectDispatch;
  if (Rays)
    Command->LocalRoots = State->LocalRoots;
  if (Draw)
    Command->Graphics->Indexed =
        Layout.Terminal == D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
  Command->ArgumentBuffer = ArgumentBuffer;
  Command->CountBuffer = CountBuffer;
  Command->MaxCommandCount = MaxCommandCount;
  Command->ByteStride = ByteStride;
  Command->IndirectLayout = Layout;
  State->append(Command.release());
  // State the signature changes is reset after the call, even when no
  // command executes.
  for (UINT I = 0; I < Layout.ConstantArgumentCount; ++I) {
    const auto &Constant = Layout.Constants[I];
    std::fill_n(Root.RootConstants.data() + Constant.ConstantOffset,
                Constant.ConstantCount, 0);
  }
  for (UINT I = 0; I < Layout.BufferArgumentCount; ++I)
    Root.RootAddresses[Layout.Buffers[I].RootParameterIndex] = 0;
  for (UINT I = 0; I < Layout.VertexBufferArgumentCount; ++I)
    State->Graphics.VertexBuffers[Layout.VertexBuffers[I].Slot] = {};
  if (Layout.HasIndexBuffer)
    State->Graphics.IndexBuffer = {};
}

void recordBufferCopy(D3D12DDI_HCOMMANDLIST List, CommandList &State,
                      D3D12DDIARG_BUFFER_PLACEMENT Destination,
                      D3D12DDIARG_BUFFER_PLACEMENT Source, UINT64 Bytes,
                      bool Atomic) {
  if (Atomic && Bytes != sizeof(UINT32) && Bytes != sizeof(UINT64)) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  auto Validate = [&](D3D12DDIARG_BUFFER_PLACEMENT Placement) {
    void *Data = nullptr;
    HRESULT Result = feme::probe::getWarpBufferRange(
        State.Owner, Placement.BaseAddress.UMD.hResource,
        Placement.BaseAddress.UMD.Offset, Bytes, Data);
    if (SUCCEEDED(Result) && Atomic && reinterpret_cast<UINT_PTR>(Data) % Bytes)
      Result = E_INVALIDARG;
    return Result;
  };
  HRESULT Result = Validate(Destination);
  if (SUCCEEDED(Result))
    Result = Validate(Source);
  if (FAILED(Result)) {
    reportObjectError(List, Result);
    return;
  }
  std::unique_ptr<RecordedCommand> Command;
  Result = allocateRecordedCommand(Command);
  if (FAILED(Result)) {
    reportRecordingError(&State, Result);
    return;
  }
  Command->Type =
      Atomic ? RecordedCommand::Kind::AtomicCopy : RecordedCommand::Kind::Copy;
  Command->Destination = Destination;
  Command->Source = Source;
  Command->Bytes = Bytes;
  State.append(Command.release());
}

void APIENTRY copyBuffer(D3D12DDI_HCOMMANDLIST List,
                         D3D12DDIARG_BUFFER_PLACEMENT Destination,
                         D3D12DDIARG_BUFFER_PLACEMENT Source, UINT64 Bytes) {
  if (auto *State = recordingList(List))
    recordBufferCopy(List, *State, Destination, Source, Bytes, false);
}

void APIENTRY atomicCopyBuffer(D3D12DDI_HCOMMANDLIST List,
                               D3D12DDIARG_BUFFER_PLACEMENT Destination,
                               D3D12DDIARG_BUFFER_PLACEMENT Source,
                               UINT64 Bytes) {
  if (auto *State = recordingList(List))
    recordBufferCopy(List, *State, Destination, Source, Bytes, true);
}

void APIENTRY copyTiles(D3D12DDI_HCOMMANDLIST List, D3D12DDI_HRESOURCE Resource,
                        const D3D12DDI_TILED_RESOURCE_COORDINATE *Start,
                        const D3D12DDI_TILE_REGION_SIZE *Size,
                        D3D12DDI_HRESOURCE Buffer, UINT64 Offset,
                        D3D12DDI_TILE_COPY_FLAGS Flags) {
  auto *State = recordingList(List);
  if (!State)
    return;
  HRESULT Result = Start && Size ? feme::probe::validateWarpTileCopy(
                                       State->Owner, Resource, *Start, *Size,
                                       Buffer, Offset, static_cast<UINT>(Flags))
                                 : E_INVALIDARG;
  if (FAILED(Result)) {
    reportObjectError(List, Result);
    return;
  }
  std::unique_ptr<RecordedCommand> Command;
  Result = allocateRecordedCommand(Command);
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  Command->Type = RecordedCommand::Kind::CopyTiles;
  Command->TiledResource = Resource;
  Command->TileStart = *Start;
  Command->TileSize = *Size;
  Command->Destination.BaseAddress.UMD.hResource = Buffer;
  Command->Destination.BaseAddress.UMD.Offset = Offset;
  Command->TileFlags = static_cast<UINT>(Flags);
  State->append(Command.release());
}

HRESULT validateImmediateWrites(
    CommandList *State, UINT Count,
    const D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 *Parameters,
    const D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032 *Modes) {
  if (Count && !Parameters)
    return E_INVALIDARG;
  for (UINT I = 0; I < Count; ++I) {
    auto Mode = Modes ? Modes[I] : D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_DEFAULT;
    if (Parameters[I].Dst % sizeof(UINT32) ||
        (Mode != D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_DEFAULT &&
         Mode != D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN &&
         Mode != D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT))
      return E_INVALIDARG;
    void *Data = nullptr;
    UINT64 Size = 0;
    HRESULT Result = feme::probe::getWarpBufferAddress(
        State->Owner, Parameters[I].Dst, Data, Size);
    if (SUCCEEDED(Result) && Size < sizeof(UINT32))
      Result = E_INVALIDARG;
    if (FAILED(Result))
      return Result;
  }
  return S_OK;
}

void APIENTRY writeBufferImmediate(
    D3D12DDI_HCOMMANDLIST List, UINT Count,
    const D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 *Parameters,
    const D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032 *Modes) {
  auto *State = recordingList(List);
  if (!State)
    return;
  HRESULT Result = validateImmediateWrites(State, Count, Parameters, Modes);
  if (FAILED(Result)) {
    reportObjectError(List, Result);
    return;
  }
  CommandChain Prepared;
  for (UINT I = 0; I < Count; ++I) {
    auto Mode = Modes ? Modes[I] : D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_DEFAULT;
    std::unique_ptr<RecordedCommand> Command;
    Result = allocateRecordedCommand(Command);
    if (FAILED(Result)) {
      reportRecordingError(State, Result);
      return;
    }
    Command->Type = RecordedCommand::Kind::ImmediateWrite;
    Command->ImmediateAddress = Parameters[I].Dst;
    Command->ImmediateValue = Parameters[I].Value;
    Command->ImmediateMode = Mode;
    appendCommand(Prepared.First, Prepared.Last, Command.release());
  }
  if (Prepared.First) {
    State->append(Prepared.First);
    State->Last = Prepared.Last;
    Prepared.First = Prepared.Last = nullptr;
  }
}

void APIENTRY executeBundle(D3D12DDI_HCOMMANDLIST List,
                            D3D12DDI_HCOMMANDLIST Bundle) {
  auto *State = recordingList(List);
  if (!State)
    return;
  CommandObjectAccess Access;
  auto *Source = *findCommandList(Bundle);
  if (State->Type != D3D12DDI_COMMAND_LIST_TYPE_DIRECT ||
      !(State->Flags & D3D12DDI_COMMAND_QUEUE_FLAG_3D) || !Source ||
      Source->Owner != State->Owner ||
      Source->Type != D3D12DDI_COMMAND_LIST_TYPE_BUNDLE || Source->Open ||
      FAILED(Source->RecordingError) || !Source->Epoch ||
      !Source->Epoch->Alive ||
      Source->Generation != Source->Epoch->Generation) {
    Access.unlock();
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  BundleRecording *Log = Source->Bundle;
  if (Log)
    ++Log->References;
  Access.unlock();
  if (!Log)
    return;
  for (std::size_t I = 0; I < Log->OpCount; ++I) {
    BundleReader Reader{Log->Words.data(), Log->Ops[I].Offset};
    Log->Ops[I].Replay(List, Reader);
  }
  releaseBundle(Log);
}

std::unique_ptr<RecordedCommand> prepareQuery(CommandList *State,
                                              D3D12DDI_HQUERYHEAP Heap,
                                              D3D12DDI_QUERY_TYPE Type,
                                              UINT First, UINT Count,
                                              HRESULT &Result) {
  auto *Data = retainQueryData(State->Owner, Heap);
  if (!Data) {
    Result = E_INVALIDARG;
    return nullptr;
  }
  bool Statistics1 = Type == D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS1;
  bool Statistics =
      Statistics1 || Type == D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS;
  bool Occlusion = Type == D3D12DDI_QUERY_TYPE_OCCLUSION ||
                   Type == D3D12DDI_QUERY_TYPE_BINARY_OCCLUSION;
  bool StreamOutput = isStreamOutputQuery(Type);
  if ((Type != D3D12DDI_QUERY_TYPE_TIMESTAMP && !Statistics && !Occlusion &&
       !StreamOutput) ||
      Statistics != Data->Statistics || Statistics1 != Data->Statistics1 ||
      Occlusion != Data->Occlusion || StreamOutput != Data->StreamOutput ||
      ((Occlusion || StreamOutput) &&
       State->Type != D3D12DDI_COMMAND_LIST_TYPE_DIRECT) ||
      First > Data->Count || Count > Data->Count - First ||
      (Data->isInterval()
           ? !(State->Flags & D3D12DDI_COMMAND_QUEUE_FLAG_3D)
           : Data->CopyQueue !=
                 (State->Flags == D3D12DDI_COMMAND_QUEUE_FLAG_COPY))) {
    releaseQueryData(Data);
    Result = E_INVALIDARG;
    return nullptr;
  }
  std::unique_ptr<RecordedCommand> Command;
  Result = allocateRecordedCommand(Command);
  if (FAILED(Result)) {
    std::fprintf(stderr, "FeMe WARP query recording admission failed\n");
    releaseQueryData(Data);
    return nullptr;
  }
  Command->Queries = Data;
  Command->FirstQuery = First;
  Command->QueryCount = Count;
  Command->QueryType = Type;
  Result = S_OK;
  return Command;
}

bool isQueryActive(CommandList *State, QueryData *Data, UINT Index,
                   D3D12DDI_QUERY_TYPE *Type = nullptr) {
  bool Active = false;
  for (auto *Command = State->First; Command; Command = Command->Next)
    if (Command->Queries == Data && Command->FirstQuery == Index) {
      if (Command->Type == RecordedCommand::Kind::BeginQuery) {
        Active = true;
        if (Type)
          *Type = Command->QueryType;
      } else if (Command->Type == RecordedCommand::Kind::EndQuery)
        Active = false;
    }
  return Active;
}

void APIENTRY beginQuery(D3D12DDI_HCOMMANDLIST List, D3D12DDI_HQUERYHEAP Heap,
                         D3D12DDI_QUERY_TYPE Type, UINT Index) {
  auto *State = recordingList(List);
  if (!State)
    return;
  if (Type != D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS &&
      Type != D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS1 &&
      Type != D3D12DDI_QUERY_TYPE_OCCLUSION &&
      Type != D3D12DDI_QUERY_TYPE_BINARY_OCCLUSION &&
      !isStreamOutputQuery(Type)) {
    reportObjectError(List, Type == D3D12DDI_QUERY_TYPE_TIMESTAMP ? E_INVALIDARG
                                                                  : E_NOTIMPL);
    return;
  }
  HRESULT Result = S_OK;
  auto Command = prepareQuery(State, Heap, Type, Index, 1, Result);
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  if (isQueryActive(State, Command->Queries, Index)) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  Command->Type = RecordedCommand::Kind::BeginQuery;
  ++State->ActiveQueries;
  State->append(Command.release());
}

void APIENTRY endQuery(D3D12DDI_HCOMMANDLIST List, D3D12DDI_HQUERYHEAP Heap,
                       D3D12DDI_QUERY_TYPE Type, UINT Index) {
  auto *State = recordingList(List);
  if (!State)
    return;
  HRESULT Result = S_OK;
  auto Command = prepareQuery(State, Heap, Type, Index, 1, Result);
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  bool Interval = Command->Queries->isInterval();
  if (Interval) {
    D3D12DDI_QUERY_TYPE ActiveType{};
    if (!isQueryActive(State, Command->Queries, Index, &ActiveType) ||
        ActiveType != Type) {
      reportObjectError(List, E_INVALIDARG);
      return;
    }
    --State->ActiveQueries;
  }
  Command->Type = Interval ? RecordedCommand::Kind::EndQuery
                           : RecordedCommand::Kind::Timestamp;
  State->append(Command.release());
}

void APIENTRY resolveQueries(D3D12DDI_HCOMMANDLIST List,
                             D3D12DDI_HQUERYHEAP Heap, D3D12DDI_QUERY_TYPE Type,
                             UINT First, UINT Count,
                             D3D12DDI_HRESOURCE Destination, UINT64 Offset) {
  auto *State = recordingList(List);
  if (!State)
    return;
  HRESULT Result = S_OK;
  auto Command = prepareQuery(State, Heap, Type, First, Count, Result);
  void *Memory = nullptr;
  if (SUCCEEDED(Result))
    Result = Offset % sizeof(UINT64)
                 ? E_INVALIDARG
                 : feme::probe::getWarpBufferRange(
                       State->Owner, Destination, Offset,
                       UINT64(Count) * Command->Queries->resultSize(), Memory);
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  Command->Type = RecordedCommand::Kind::ResolveQueries;
  Command->Destination.BaseAddress.UMD = {Destination, Offset};
  State->append(Command.release());
}

struct PitchedCopyLayout {
  DXGI_FORMAT Format;
  UINT Width, Height, Depth, RowPitch, SlicePitch;
  feme::probe::WarpTexelAccess Texel;
  bool Selected;
  // A selected multisample subresource stores its samples as adjacent texels.
  UINT Samples;
};

HRESULT normalizeCopyLayout(D3D12DDIARG_PLACED_RESOURCE Placed,
                            PitchedCopyLayout &Layout,
                            feme::probe::WarpBufferAccess &Access,
                            D3D12DDIARG_BUFFER_PLACEMENT &Placement) {
  D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT Selected{};
  feme::probe::WarpTexelAccess Texel{};
  UINT Samples = 1;
  bool IsSelected = Placed.Layout == D3D12DDI_RL_SELECT_SUBRESOURCE;
  if (IsSelected) {
    // This placement carries a subresource index rather than a byte offset.
    if (Placement.BaseAddress.UMD.Offset > std::numeric_limits<UINT>::max())
      return E_INVALIDARG;
    D3D12DDI_SUBRESOURCE_INFO Info{};
    HRESULT Result =
        Access.subresource(Placement.BaseAddress.UMD.hResource,
                           static_cast<UINT>(Placement.BaseAddress.UMD.Offset),
                           Info, &Selected, &Texel);
    if (FAILED(Result))
      return Result;
    D3D12DDIARG_CREATERESOURCE_0003 Desc{};
    Result = Access.description(Placement.BaseAddress.UMD.hResource, Desc);
    if (FAILED(Result))
      return Result;
    Samples = Desc.SampleDesc.Count;
    Placement.BaseAddress.UMD.Offset = Info.Offset;
    Placed = {D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED, &Selected};
  }
  if (!Placed.pLayout)
    return E_INVALIDARG;
  if (Placed.Layout == D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED) {
    const auto &Input =
        *static_cast<const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *>(
            Placed.pLayout);
    Layout = {Input.Format,        Input.PhysicalWidth, Input.PhysicalHeight,
              Input.PhysicalDepth, Input.Pitch,         Input.SlicePitch};
  } else if (Placed.Layout == D3D12DDI_RL_PLACED_VIRTUAL_SUBRESOURCE_PITCHED) {
    const auto &Input =
        *static_cast<const D3D12DDIARG_VIRTUAL_SUBRESOURCE_PITCHED_LAYOUT *>(
            Placed.pLayout);
    if (Input.VirtualWidth != Input.PhysicalWidth ||
        Input.VirtualHeight != Input.PhysicalHeight ||
        Input.VirtualDepth != Input.PhysicalDepth)
      return E_NOTIMPL;
    Layout = {Input.Format,       Input.VirtualWidth, Input.VirtualHeight,
              Input.VirtualDepth, Input.Pitch,        Input.SlicePitch};
  } else
    return E_NOTIMPL;
  UINT ElementSize = warpTextureElementSize(Layout.Format);
  UINT Block = warpTextureBlockExtent(Layout.Format);
  UINT BlockWidth = feme::probe::warpTextureBlockWidth(Layout.Format);
  if (!ElementSize)
    return E_NOTIMPL;
  Layout.Selected = IsSelected;
  Layout.Samples = Samples;
  Layout.Texel =
      IsSelected ? Texel
                 : feme::probe::WarpTexelAccess{ElementSize, 0, ElementSize};
  if (!Layout.Texel.Stride || !Layout.Texel.Bytes ||
      Layout.Texel.Offset + Layout.Texel.Bytes > Layout.Texel.Stride)
    return E_INVALIDARG;
  ElementSize = Layout.Texel.Stride;
  if (!Layout.Width || !Layout.Height || !Layout.Depth ||
      Layout.Width > static_cast<UINT>(std::numeric_limits<LONG>::max()) ||
      Layout.Height > static_cast<UINT>(std::numeric_limits<LONG>::max()) ||
      Layout.Depth > static_cast<UINT>(std::numeric_limits<LONG>::max()) ||
      ((UINT64(Layout.Width) + BlockWidth - 1) / BlockWidth) * ElementSize >
          Layout.RowPitch ||
      ((UINT64(Layout.Height) + Block - 1) / Block) * Layout.RowPitch >
          Layout.SlicePitch)
    return E_INVALIDARG;
  return S_OK;
}

HRESULT prepareTextureCopy(feme::probe::WarpBufferAccess &Access,
                           D3D12DDIARG_BUFFER_PLACEMENT DstPlacement,
                           D3D12DDIARG_PLACED_RESOURCE DestinationLayout,
                           UINT X, UINT Y, UINT Z,
                           D3D12DDIARG_BUFFER_PLACEMENT SrcPlacement,
                           D3D12DDIARG_PLACED_RESOURCE SourceLayout,
                           const D3D12DDI_BOX *Box, RecordedCommand *&Copy) {
  PitchedCopyLayout Src{}, Dst{};
  HRESULT Result = normalizeCopyLayout(SourceLayout, Src, Access, SrcPlacement);
  if (SUCCEEDED(Result))
    Result = normalizeCopyLayout(DestinationLayout, Dst, Access, DstPlacement);
  if (FAILED(Result))
    return Result;
  // A footprint in an interleaved depth-stencil family addresses the other
  // side's selected plane bytes within its own texels, as stock WARP does.
  auto InheritPlane = [](PitchedCopyLayout &Footprint,
                         const PitchedCopyLayout &Plane) {
    auto Family = feme::probe::warpTextureFormatFamily(Footprint.Format);
    if (!Footprint.Selected && Plane.Selected &&
        (Family == DXGI_FORMAT_R24G8_TYPELESS ||
         Family == DXGI_FORMAT_R32G8X24_TYPELESS) &&
        Plane.Texel.Bytes != Plane.Texel.Stride &&
        Plane.Texel.Stride == Footprint.Texel.Stride) {
      Footprint.Format = Plane.Format;
      Footprint.Texel = Plane.Texel;
    }
  };
  InheritPlane(Src, Dst);
  InheritPlane(Dst, Src);
  if (!feme::probe::warpTextureCopyFormatsCompatible(Src.Format, Dst.Format))
    return E_NOTIMPL;
  D3D12DDI_BOX Region = Box ? *Box
                            : D3D12DDI_BOX{0,
                                           0,
                                           0,
                                           static_cast<LONG>(Src.Width),
                                           static_cast<LONG>(Src.Height),
                                           static_cast<LONG>(Src.Depth)};
  if (Region.Left < 0 || Region.Top < 0 || Region.Front < 0 ||
      Region.Left > Region.Right || Region.Top > Region.Bottom ||
      Region.Front > Region.Back ||
      static_cast<UINT>(Region.Right) > Src.Width ||
      static_cast<UINT>(Region.Bottom) > Src.Height ||
      static_cast<UINT>(Region.Back) > Src.Depth || X > Dst.Width ||
      Y > Dst.Height || Z > Dst.Depth ||
      static_cast<UINT>(Region.Right - Region.Left) > Dst.Width - X ||
      static_cast<UINT>(Region.Bottom - Region.Top) > Dst.Height - Y ||
      static_cast<UINT>(Region.Back - Region.Front) > Dst.Depth - Z)
    return E_INVALIDARG;
  // Multisample copies keep each sample: like stock, they move any region
  // between subresources of matching sample counts, stepping across a
  // pixel's adjacent samples.
  if (Src.Samples != Dst.Samples)
    return E_INVALIDARG;
  if (Src.Samples > 1) {
    Src.Width *= Src.Samples;
    Dst.Width *= Dst.Samples;
    Region.Left *= static_cast<LONG>(Src.Samples);
    Region.Right *= static_cast<LONG>(Src.Samples);
    X *= Src.Samples;
  }
  UINT Block = warpTextureBlockExtent(Src.Format);
  UINT BlockWidth = feme::probe::warpTextureBlockWidth(Src.Format);
  UINT Width = static_cast<UINT>(Region.Right - Region.Left);
  UINT Height = static_cast<UINT>(Region.Bottom - Region.Top);
  if (static_cast<UINT>(Region.Left) % BlockWidth ||
      static_cast<UINT>(Region.Top) % Block || X % BlockWidth || Y % Block ||
      (Width % BlockWidth && (static_cast<UINT>(Region.Right) != Src.Width ||
                              X + Width != Dst.Width)) ||
      (Height % Block && (static_cast<UINT>(Region.Bottom) != Src.Height ||
                          Y + Height != Dst.Height)))
    return E_INVALIDARG;
  auto Walk = feme::image::computeImageCopyRegionWalk(
      BlockWidth, Block, BlockWidth, Block, Src.Texel.Stride, 1, true, true,
      static_cast<UINT>(Region.Right - Region.Left),
      static_cast<UINT>(Region.Bottom - Region.Top),
      static_cast<UINT>(Region.Back - Region.Front),
      static_cast<UINT>(Region.Left), static_cast<UINT>(Region.Top), X, Y, 1);
  void *Data = nullptr;
  Result = Access.resourceRange(
      SrcPlacement.BaseAddress.UMD.hResource,
      SrcPlacement.BaseAddress.UMD.Offset,
      UINT64(Src.Depth - 1) * Src.SlicePitch +
          UINT64((Src.Height + Block - 1) / Block - 1) * Src.RowPitch +
          UINT64((Src.Width + BlockWidth - 1) / BlockWidth) * Src.Texel.Stride,
      Data);
  if (SUCCEEDED(Result))
    Result = Access.resourceRange(
        DstPlacement.BaseAddress.UMD.hResource,
        DstPlacement.BaseAddress.UMD.Offset,
        UINT64(Dst.Depth - 1) * Dst.SlicePitch +
            UINT64((Dst.Height + Block - 1) / Block - 1) * Dst.RowPitch +
            UINT64((Dst.Width + BlockWidth - 1) / BlockWidth) *
                Dst.Texel.Stride,
        Data);
  if (FAILED(Result))
    return Result;
  if (!Walk.WidthUnits || !Walk.HeightUnits || !Walk.SliceCount)
    return S_OK;
  // Interleaved depth-stencil planes move a byte range of each texel. A
  // narrower source plane zero-fills the rest of a wider destination texel.
  bool Strided = Src.Texel.Stride != Src.Texel.Bytes ||
                 Dst.Texel.Stride != Dst.Texel.Bytes ||
                 Src.Texel.Bytes != Dst.Texel.Bytes;
  UINT TexelBytes = std::min(Src.Texel.Bytes, Dst.Texel.Bytes);
  UINT64 SrcRowBytes =
      Strided ? UINT64(Walk.WidthUnits - 1) * Src.Texel.Stride + TexelBytes
              : Walk.RowBytes;
  UINT64 DstRowBytes =
      Strided ? UINT64(Walk.WidthUnits - 1) * Dst.Texel.Stride + Dst.Texel.Bytes
              : Walk.RowBytes;
  UINT64 SrcOffset = UINT64(Region.Front) * Src.SlicePitch +
                     UINT64(Walk.SrcOffsetYUnits) * Src.RowPitch +
                     UINT64(Walk.SrcOffsetXUnits) * Src.Texel.Stride +
                     Src.Texel.Offset;
  UINT64 DstOffset =
      UINT64(Z) * Dst.SlicePitch + UINT64(Walk.DstOffsetYUnits) * Dst.RowPitch +
      UINT64(Walk.DstOffsetXUnits) * Dst.Texel.Stride + Dst.Texel.Offset;
  UINT64 SrcBytes = UINT64(Walk.SliceCount - 1) * Src.SlicePitch +
                    UINT64(Walk.HeightUnits - 1) * Src.RowPitch + SrcRowBytes;
  UINT64 DstBytes = UINT64(Walk.SliceCount - 1) * Dst.SlicePitch +
                    UINT64(Walk.HeightUnits - 1) * Dst.RowPitch + DstRowBytes;
  if (SrcOffset > std::numeric_limits<UINT64>::max() -
                      SrcPlacement.BaseAddress.UMD.Offset ||
      DstOffset > std::numeric_limits<UINT64>::max() -
                      DstPlacement.BaseAddress.UMD.Offset)
    Result = E_INVALIDARG;
  else {
    SrcOffset += SrcPlacement.BaseAddress.UMD.Offset;
    DstOffset += DstPlacement.BaseAddress.UMD.Offset;
    Result = Access.resourceRange(SrcPlacement.BaseAddress.UMD.hResource,
                                  SrcOffset, SrcBytes, Data);
    if (SUCCEEDED(Result))
      Result = Access.resourceRange(DstPlacement.BaseAddress.UMD.hResource,
                                    DstOffset, DstBytes, Data);
  }
  if (FAILED(Result))
    return Result;
  std::unique_ptr<RecordedCommand> Command;
  Result = allocateRecordedCommand(Command);
  if (FAILED(Result))
    return Result;
  Command->Type = RecordedCommand::Kind::Copy;
  Command->Source = SrcPlacement;
  Command->Destination = DstPlacement;
  Command->Source.BaseAddress.UMD.Offset = SrcOffset;
  Command->Destination.BaseAddress.UMD.Offset = DstOffset;
  Command->Bytes = DstRowBytes;
  Command->SourceBytes = SrcRowBytes;
  Command->CopyRows = Walk.HeightUnits;
  Command->CopySlices = Walk.SliceCount;
  Command->SourceRowPitch = Src.RowPitch;
  Command->DestinationRowPitch = Dst.RowPitch;
  Command->SourceSlicePitch = Src.SlicePitch;
  Command->DestinationSlicePitch = Dst.SlicePitch;
  if (Strided) {
    Command->Texels = Walk.WidthUnits;
    Command->SourceTexelStride = Src.Texel.Stride;
    Command->DestinationTexelStride = Dst.Texel.Stride;
    Command->TexelBytes = TexelBytes;
    Command->TexelZeroBytes = Dst.Texel.Bytes - TexelBytes;
  }
  Copy = Command.release();
  return S_OK;
}

// Copies that involve a sampler feedback map: stock copies only the first
// min(4, regions) mip-region masks (16 bytes) of each row, of one slice or,
// for a whole-resource copy, of every slice. Returns S_FALSE when neither
// resource is a feedback map.
HRESULT prepareFeedbackCopy(feme::probe::WarpBufferAccess &Access,
                            D3D12DDI_HRESOURCE Destination, UINT DstSub,
                            D3D12DDI_HRESOURCE Source, UINT SrcSub, bool Whole,
                            RecordedCommand *&Copy) {
  D3D12DDIARG_CREATERESOURCE_0003 DstDesc{}, SrcDesc{};
  HRESULT Result = Access.description(Destination, DstDesc);
  if (SUCCEEDED(Result))
    Result = Access.description(Source, SrcDesc);
  if (FAILED(Result))
    return Result;
  bool DstMap = feme::probe::isWarpFeedbackFormat(DstDesc.Format);
  bool SrcMap = feme::probe::isWarpFeedbackFormat(SrcDesc.Format);
  if (!DstMap && !SrcMap)
    return S_FALSE;
  UINT DstRW = 0, DstRH = 0, SrcRW = 0, SrcRH = 0;
  if (!DstMap || !SrcMap ||
      !feme::probe::warpFeedbackRegion(DstDesc, DstRW, DstRH) ||
      !feme::probe::warpFeedbackRegion(SrcDesc, SrcRW, SrcRH))
    return E_INVALIDARG;
  UINT DstW = UINT((DstDesc.Width + DstRW - 1) / DstRW);
  UINT DstH = (DstDesc.Height + DstRH - 1) / DstRH;
  UINT SrcW = UINT((SrcDesc.Width + SrcRW - 1) / SrcRW);
  UINT SrcH = (SrcDesc.Height + SrcRH - 1) / SrcRH;
  UINT Slices = 1, DstSlice = 0, SrcSlice = 0;
  if (Whole) {
    Slices = std::min(DstDesc.DepthOrArraySize, SrcDesc.DepthOrArraySize);
  } else {
    if (DstSub >= UINT(DstDesc.MipLevels) * DstDesc.DepthOrArraySize ||
        SrcSub >= UINT(SrcDesc.MipLevels) * SrcDesc.DepthOrArraySize)
      return E_INVALIDARG;
    DstSlice = DstSub / DstDesc.MipLevels;
    SrcSlice = SrcSub / SrcDesc.MipLevels;
  }
  UINT Rows = std::min(DstH, SrcH);
  UINT64 DstPitch = UINT64(DstW) * 4, SrcPitch = UINT64(SrcW) * 4;
  UINT64 DstSlicePitch = DstPitch * DstH, SrcSlicePitch = SrcPitch * SrcH;
  UINT64 RowBytes = std::min<UINT64>(16, std::min(DstPitch, SrcPitch));
  if (!Rows || !Slices)
    return S_OK;
  UINT64 DstOffset = DstSlice * DstSlicePitch;
  UINT64 SrcOffset = SrcSlice * SrcSlicePitch;
  void *Data = nullptr;
  Result = Access.resourceRange(Source, SrcOffset,
                                UINT64(Slices - 1) * SrcSlicePitch +
                                    UINT64(Rows - 1) * SrcPitch + RowBytes,
                                Data);
  if (SUCCEEDED(Result))
    Result = Access.resourceRange(Destination, DstOffset,
                                  UINT64(Slices - 1) * DstSlicePitch +
                                      UINT64(Rows - 1) * DstPitch + RowBytes,
                                  Data);
  if (FAILED(Result))
    return Result;
  std::unique_ptr<RecordedCommand> Command;
  Result = allocateRecordedCommand(Command);
  if (FAILED(Result))
    return Result;
  Command->Type = RecordedCommand::Kind::Copy;
  Command->Source.BaseAddress.UMD = {Source, SrcOffset};
  Command->Destination.BaseAddress.UMD = {Destination, DstOffset};
  Command->Bytes = RowBytes;
  Command->CopyRows = Rows;
  Command->CopySlices = Slices;
  Command->SourceRowPitch = UINT(SrcPitch);
  Command->DestinationRowPitch = UINT(DstPitch);
  Command->SourceSlicePitch = UINT(SrcSlicePitch);
  Command->DestinationSlicePitch = UINT(DstSlicePitch);
  Copy = Command.release();
  return S_OK;
}

void APIENTRY copyTextureRegion(D3D12DDI_HCOMMANDLIST List,
                                const D3D12DDIARG_BUFFER_PLACEMENT *Destination,
                                D3D12DDIARG_PLACED_RESOURCE DestinationLayout,
                                UINT X, UINT Y, UINT Z,
                                const D3D12DDIARG_BUFFER_PLACEMENT *Source,
                                D3D12DDIARG_PLACED_RESOURCE SourceLayout,
                                const D3D12DDI_BOX *Box) {
  auto *State = recordingList(List);
  if (!State)
    return;
  RecordedCommand *Copy = nullptr;
  HRESULT Result = E_INVALIDARG;
  if (Destination && Source) {
    feme::probe::WarpBufferAccess Access(State->Owner);
    Result = S_FALSE;
    if (DestinationLayout.Layout == D3D12DDI_RL_SELECT_SUBRESOURCE &&
        SourceLayout.Layout == D3D12DDI_RL_SELECT_SUBRESOURCE) {
      Result = prepareFeedbackCopy(
          Access, Destination->BaseAddress.UMD.hResource,
          UINT(Destination->BaseAddress.UMD.Offset),
          Source->BaseAddress.UMD.hResource,
          UINT(Source->BaseAddress.UMD.Offset), false, Copy);
      if (Result == S_OK && (X || Y || Z || Box))
        Result = E_NOTIMPL;
    }
    if (Result == S_FALSE)
      Result = prepareTextureCopy(Access, *Destination, DestinationLayout, X, Y,
                                  Z, *Source, SourceLayout, Box, Copy);
  }
  if (FAILED(Result)) {
    if (Copy) {
      RecordedCommand *Last = Copy;
      clearCommands(Copy, Last);
    }
    reportRecordingError(State, Result);
  } else if (Copy)
    State->append(Copy);
}

void APIENTRY copyResource(D3D12DDI_HCOMMANDLIST List,
                           D3D12DDI_HRESOURCE Destination,
                           D3D12DDI_HRESOURCE Source) {
  auto *State = recordingList(List);
  if (!State)
    return;
  UINT64 BufferBytes = 0;
  UINT Subresources = 0;
  D3D12DDIARG_BUFFER_PLACEMENT Dst{}, Src{};
  Dst.BaseAddress.UMD.hResource = Destination;
  Src.BaseAddress.UMD.hResource = Source;
  CommandChain Prepared;
  HRESULT Result;
  {
    feme::probe::WarpBufferAccess Access(State->Owner);
    RecordedCommand *FeedbackCopy = nullptr;
    Result = prepareFeedbackCopy(Access, Destination, 0, Source, 0, true,
                                 FeedbackCopy);
    if (FeedbackCopy)
      appendCommand(Prepared.First, Prepared.Last, FeedbackCopy);
    if (Result == S_FALSE)
      Result = Access.wholeCopyGeometry(Destination, Source, BufferBytes,
                                        Subresources);
    const D3D12DDIARG_PLACED_RESOURCE Layout{D3D12DDI_RL_SELECT_SUBRESOURCE,
                                             nullptr};
    for (UINT I = 0; SUCCEEDED(Result) && I < Subresources; ++I) {
      Dst.BaseAddress.UMD.Offset = Src.BaseAddress.UMD.Offset = I;
      RecordedCommand *Copy = nullptr;
      Result = prepareTextureCopy(Access, Dst, Layout, 0, 0, 0, Src, Layout,
                                  nullptr, Copy);
      if (Copy)
        appendCommand(Prepared.First, Prepared.Last, Copy);
    }
  }
  if (FAILED(Result))
    reportRecordingError(State, Result);
  else if (BufferBytes)
    recordBufferCopy(List, *State, Dst, Src, BufferBytes, false);
  else if (Prepared.First) {
    State->append(Prepared.First);
    State->Last = Prepared.Last;
    Prepared.First = Prepared.Last = nullptr;
  }
}

// Stock's resolve formats: the color render-target formats, and depth
// families mapped to their combined formats.
// Any other format fails like stock, with E_OUTOFMEMORY.
DXGI_FORMAT resolveFormat(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_D24_UNORM_S8_UINT:
  case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
  case DXGI_FORMAT_D16_UNORM:
    return Format;
  case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
  case DXGI_FORMAT_R24G8_TYPELESS:
  case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    return DXGI_FORMAT_D24_UNORM_S8_UINT;
  case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
  case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
  case DXGI_FORMAT_R16_TYPELESS:
    return DXGI_FORMAT_D16_UNORM;
  default:
    return feme::probe::warpRenderTargetFormat(Format) ? Format
                                                       : DXGI_FORMAT_UNKNOWN;
  }
}

// Sampler feedback transcodes, stock's per subresource of the decoded
// texture: MinMip to and from one R8_UINT mip per slice, MipRegionUsed to and
// from a mip chain. Stock walks the map and the decoded storage without bounds,
// so a rectangle or offset past a row runs on through linear storage.
HRESULT prepareFeedbackResolve(CommandList &State,
                               D3D12DDI_HRESOURCE Destination, UINT DstSub,
                               UINT DstX, UINT DstY, D3D12DDI_HRESOURCE Source,
                               UINT SrcSub, const D3D12DDI_RECT *Rect,
                               DXGI_FORMAT Format, bool Encode,
                               CommandChain &Prepared) {
  if (Format != DXGI_FORMAT_R8_UINT)
    return E_INVALIDARG;
  D3D12DDI_HRESOURCE Map = Encode ? Destination : Source;
  D3D12DDI_HRESOURCE Decoded = Encode ? Source : Destination;
  UINT MapSub = Encode ? DstSub : SrcSub;
  UINT DecodedSub = Encode ? SrcSub : DstSub;
  feme::probe::WarpBufferAccess Access(State.Owner);
  D3D12DDIARG_CREATERESOURCE_0003 MapDesc{}, DecodedDesc{};
  HRESULT Result = Access.description(Map, MapDesc);
  if (SUCCEEDED(Result))
    Result = Access.description(Decoded, DecodedDesc);
  if (FAILED(Result))
    return Result;
  UINT RW = 0, RH = 0;
  bool MinMip = MapDesc.Format == DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE;
  bool Buffer = DecodedDesc.ResourceType == D3D12DDI_RT_BUFFER;
  if (!feme::probe::warpFeedbackRegion(MapDesc, RW, RH) ||
      (MapSub != UINT_MAX && MapSub != DecodedSub) ||
      (Buffer ? !MinMip || MapDesc.DepthOrArraySize != 1
              : DecodedDesc.ResourceType != D3D12DDI_RT_TEXTURE2D ||
                    DecodedDesc.DepthOrArraySize != MapDesc.DepthOrArraySize ||
                    (MinMip && DecodedDesc.MipLevels != 1) ||
                    DecodedDesc.SampleDesc.Count != 1 ||
                    warpTextureElementSize(DecodedDesc.Format) != 1))
    return E_INVALIDARG;
  // Reserved decoded textures resolve through their tiled shadow.
  UINT MapWidth = UINT((MapDesc.Width + RW - 1) / RW);
  UINT MapHeight = (MapDesc.Height + RH - 1) / RH;
  UINT MapPitch = MapWidth * 4;
  UINT64 MapSlice = UINT64(MapPitch) * MapHeight;
  UINT64 MapBytes = 0, DecodedBytes = 0;
  Result = Access.storageBytes(Map, MapBytes);
  if (SUCCEEDED(Result))
    Result = Access.storageBytes(Decoded, DecodedBytes);
  if (FAILED(Result))
    return Result;
  UINT Mips = Buffer ? 1 : DecodedDesc.MipLevels;
  UINT Count = Buffer ? 1 : Mips * DecodedDesc.DepthOrArraySize;
  if (DecodedSub != UINT_MAX && DecodedSub >= Count)
    return E_INVALIDARG;
  UINT First = DecodedSub == UINT_MAX ? 0 : DecodedSub;
  UINT Last = DecodedSub == UINT_MAX ? Count : DecodedSub + 1;
  CommandChain Built;
  for (UINT Sub = First; Sub < Last; ++Sub) {
    UINT Slice = Sub / Mips, Mip = Sub % Mips;
    UINT64 MapOffset = Slice * MapSlice;
    UINT64 DecodedOffset = 0;
    UINT DecodedWidth = 0, DecodedHeight = 1, DecodedPitch = 0;
    if (Buffer) {
      DecodedWidth = UINT(std::min<UINT64>(DecodedDesc.Width, UINT_MAX));
      DecodedPitch = MapWidth;
    } else {
      D3D12DDI_SUBRESOURCE_INFO Info{};
      Result = Access.subresource(Decoded, Sub, Info);
      if (FAILED(Result))
        return Result;
      DecodedOffset = Info.Offset;
      DecodedPitch = UINT(Info.RowStride);
      DecodedWidth = std::max(1u, UINT(DecodedDesc.Width) >> Mip);
      DecodedHeight = std::max(1u, DecodedDesc.Height >> Mip);
    }
    if (MapOffset >= MapBytes || DecodedOffset >= DecodedBytes)
      return E_INVALIDARG;
    D3D12DDI_RECT Region{};
    if (Rect)
      Region = *Rect;
    else if (Buffer)
      Region = {0, 0, LONG(MapWidth), LONG(MapHeight)};
    else
      Region = {0, 0, LONG(std::min(MapWidth, DecodedWidth)),
                LONG(std::min(MapHeight, DecodedHeight))};
    if (Region.left < 0 || Region.top < 0 || Region.left > Region.right ||
        Region.top > Region.bottom)
      return E_INVALIDARG;
    void *Data = nullptr;
    Result = Access.resourceRange(Map, MapOffset, MapBytes - MapOffset, Data);
    if (SUCCEEDED(Result))
      Result = Access.resourceRange(Decoded, DecodedOffset,
                                    DecodedBytes - DecodedOffset, Data);
    if (FAILED(Result))
      return Result;
    std::unique_ptr<RecordedCommand> Command;
    Result = allocateRecordedCommand(Command);
    if (FAILED(Result))
      return Result;
    Command->Type = RecordedCommand::Kind::FeedbackTranscode;
    Command->Source.BaseAddress.UMD = {Encode ? Decoded : Map,
                                       Encode ? DecodedOffset : MapOffset};
    Command->Destination.BaseAddress.UMD = {Encode ? Map : Decoded,
                                            Encode ? MapOffset : DecodedOffset};
    Command->SourceBytes =
        Encode ? DecodedBytes - DecodedOffset : MapBytes - MapOffset;
    Command->Bytes =
        Encode ? MapBytes - MapOffset : DecodedBytes - DecodedOffset;
    auto &F = Command->Feedback;
    F.Encode = Encode;
    F.MinMip = MinMip;
    F.DecodedBuffer = Buffer;
    F.Mip = Mip;
    F.MapWidth = MapWidth;
    F.MapHeight = MapHeight;
    F.MapPitch = MapPitch;
    F.DecodedWidth = DecodedWidth;
    F.DecodedHeight = DecodedHeight;
    F.DecodedPitch = DecodedPitch;
    F.Rect = Region;
    F.DstX = DstX;
    F.DstY = DstY;
    appendCommand(Built.First, Built.Last, Command.release());
  }
  if (Built.First) {
    appendCommand(Prepared.First, Prepared.Last, Built.First);
    Prepared.Last = Built.Last;
    Built.First = Built.Last = nullptr;
  }
  return S_OK;
}

HRESULT prepareResolve(CommandList &State, D3D12DDI_HRESOURCE Destination,
                       UINT DstSubresource, UINT DstX, UINT DstY,
                       D3D12DDI_HRESOURCE Source, UINT SrcSubresource,
                       const D3D12DDI_RECT *Rect, DXGI_FORMAT Format,
                       D3D12DDI_RESOLVE_MODE Mode, CommandChain &Prepared) {
  if (State.Type != D3D12DDI_COMMAND_LIST_TYPE_DIRECT ||
      !(State.Flags & D3D12DDI_COMMAND_QUEUE_FLAG_3D))
    return E_INVALIDARG;
  if (Mode == D3D12DDI_RESOLVE_MODE_ENCODE_SAMPLER_FEEDBACK_0073 ||
      Mode == D3D12DDI_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK_0073)
    return prepareFeedbackResolve(
        State, Destination, DstSubresource, DstX, DstY, Source, SrcSubresource,
        Rect, Format,
        Mode == D3D12DDI_RESOLVE_MODE_ENCODE_SAMPLER_FEEDBACK_0073, Prepared);
  if (Mode != D3D12DDI_RESOLVE_MODE_DECOMPRESS &&
      Mode != D3D12DDI_RESOLVE_MODE_MIN && Mode != D3D12DDI_RESOLVE_MODE_MAX &&
      Mode != D3D12DDI_RESOLVE_MODE_AVERAGE)
    return E_INVALIDARG;
  feme::probe::WarpBufferAccess Access(State.Owner);
  D3D12DDIARG_CREATERESOURCE_0003 SrcDesc{}, DstDesc{};
  HRESULT Result = Access.description(Source, SrcDesc);
  if (SUCCEEDED(Result))
    Result = Access.description(Destination, DstDesc);
  if (FAILED(Result))
    return Result;
  // Like stock, decompression is a copy and a resolve in place does nothing.
  if (Mode == D3D12DDI_RESOLVE_MODE_DECOMPRESS) {
    if (Source.pDrvPrivate == Destination.pDrvPrivate &&
        SrcSubresource == DstSubresource)
      return S_OK;
    D3D12DDI_BOX Box{};
    if (Rect)
      Box = {Rect->left, Rect->top, 0, Rect->right, Rect->bottom, 1};
    D3D12DDIARG_BUFFER_PLACEMENT Dst{}, Src{};
    Dst.BaseAddress.UMD = {Destination, DstSubresource};
    Src.BaseAddress.UMD = {Source, SrcSubresource};
    const D3D12DDIARG_PLACED_RESOURCE Layout{D3D12DDI_RL_SELECT_SUBRESOURCE,
                                             nullptr};
    RecordedCommand *Copy = nullptr;
    Result = prepareTextureCopy(Access, Dst, Layout, DstX, DstY, 0, Src, Layout,
                                Rect ? &Box : nullptr, Copy);
    if (Copy) {
      Copy->ResolveStates = true;
      appendCommand(Prepared.First, Prepared.Last, Copy);
    }
    return Result;
  }
  UINT Samples = SrcDesc.SampleDesc.Count;
  if (DstDesc.SampleDesc.Count != 1 ||
      SrcDesc.ResourceType != D3D12DDI_RT_TEXTURE2D ||
      DstDesc.ResourceType != D3D12DDI_RT_TEXTURE2D)
    return E_INVALIDARG;
  DXGI_FORMAT Typed = resolveFormat(Format);
  if (Typed == DXGI_FORMAT_UNKNOWN)
    return E_OUTOFMEMORY;
  UINT Texel = warpTextureElementSize(Typed);
  if (warpTextureElementSize(SrcDesc.Format) != Texel ||
      warpTextureElementSize(DstDesc.Format) != Texel)
    return E_INVALIDARG;
  D3D12DDI_SUBRESOURCE_INFO SrcInfo{}, DstInfo{};
  D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT SrcLayout{}, DstLayout{};
  Result = Access.subresource(Source, SrcSubresource, SrcInfo, &SrcLayout);
  if (SUCCEEDED(Result))
    Result =
        Access.subresource(Destination, DstSubresource, DstInfo, &DstLayout);
  if (FAILED(Result))
    return Result;
  UINT SrcWidth = std::max(1u, static_cast<UINT>(SrcDesc.Width) >>
                                   (SrcSubresource % SrcDesc.MipLevels));
  UINT SrcHeight =
      std::max(1u, SrcDesc.Height >> (SrcSubresource % SrcDesc.MipLevels));
  UINT DstWidth = std::max(1u, static_cast<UINT>(DstDesc.Width) >>
                                   (DstSubresource % DstDesc.MipLevels));
  UINT DstHeight =
      std::max(1u, DstDesc.Height >> (DstSubresource % DstDesc.MipLevels));
  // Without a rectangle, stock fills the destination from (DstX, DstY).
  D3D12DDI_RECT Region =
      Rect ? *Rect
           : D3D12DDI_RECT{
                 0, 0, static_cast<LONG>(DstWidth) - static_cast<LONG>(DstX),
                 static_cast<LONG>(DstHeight) - static_cast<LONG>(DstY)};
  if (DstX > DstWidth || DstY > DstHeight || Region.left < 0 ||
      Region.top < 0 || Region.left > Region.right ||
      Region.top > Region.bottom ||
      static_cast<UINT>(Region.right) > SrcWidth ||
      static_cast<UINT>(Region.bottom) > SrcHeight ||
      static_cast<UINT>(Region.right - Region.left) > DstWidth - DstX ||
      static_cast<UINT>(Region.bottom - Region.top) > DstHeight - DstY)
    return E_INVALIDARG;
  UINT Width = static_cast<UINT>(Region.right - Region.left);
  UINT Height = static_cast<UINT>(Region.bottom - Region.top);
  if (!Width || !Height)
    return S_OK;
  UINT64 SrcOffset = SrcInfo.Offset + UINT64(Region.top) * SrcLayout.Pitch +
                     UINT64(Region.left) * Texel * Samples;
  UINT64 DstOffset =
      DstInfo.Offset + UINT64(DstY) * DstLayout.Pitch + UINT64(DstX) * Texel;
  UINT64 SrcRowBytes = UINT64(Width) * Texel * Samples;
  UINT64 DstRowBytes = UINT64(Width) * Texel;
  void *Data = nullptr;
  Result = Access.resourceRange(
      Source, SrcOffset, UINT64(Height - 1) * SrcLayout.Pitch + SrcRowBytes,
      Data);
  if (SUCCEEDED(Result))
    Result = Access.resourceRange(
        Destination, DstOffset,
        UINT64(Height - 1) * DstLayout.Pitch + DstRowBytes, Data);
  if (FAILED(Result))
    return Result;
  std::unique_ptr<RecordedCommand> Command;
  Result = allocateRecordedCommand(Command);
  if (FAILED(Result))
    return Result;
  Command->Type = RecordedCommand::Kind::Resolve;
  Command->Source.BaseAddress.UMD = {Source, SrcOffset};
  Command->Destination.BaseAddress.UMD = {Destination, DstOffset};
  Command->Bytes = DstRowBytes;
  Command->SourceBytes = SrcRowBytes;
  Command->CopyRows = Height;
  Command->SourceRowPitch = SrcLayout.Pitch;
  Command->DestinationRowPitch = DstLayout.Pitch;
  Command->ResolveFormat = Typed;
  Command->ResolveMode = static_cast<UINT>(Mode);
  Command->ResolveSamples = Samples;
  Command->ResolveWidth = Width;
  appendCommand(Prepared.First, Prepared.Last, Command.release());
  return S_OK;
}

void recordResolve(D3D12DDI_HCOMMANDLIST List, D3D12DDI_HRESOURCE Destination,
                   UINT DstSubresource, UINT DstX, UINT DstY,
                   D3D12DDI_HRESOURCE Source, UINT SrcSubresource,
                   const D3D12DDI_RECT *Rect, DXGI_FORMAT Format,
                   D3D12DDI_RESOLVE_MODE Mode) {
  auto *State = recordingList(List);
  if (!State)
    return;
  CommandChain Prepared;
  HRESULT Result =
      prepareResolve(*State, Destination, DstSubresource, DstX, DstY, Source,
                     SrcSubresource, Rect, Format, Mode, Prepared);
  if (FAILED(Result))
    reportRecordingError(State, Result);
  else if (Prepared.First) {
    State->append(Prepared.First);
    State->Last = Prepared.Last;
    Prepared.First = Prepared.Last = nullptr;
  }
}

void APIENTRY resolveSubresource(D3D12DDI_HCOMMANDLIST List,
                                 D3D12DDI_HRESOURCE Destination,
                                 UINT DstSubresource, D3D12DDI_HRESOURCE Source,
                                 UINT SrcSubresource, DXGI_FORMAT Format) {
  recordResolve(List, Destination, DstSubresource, 0, 0, Source, SrcSubresource,
                nullptr, Format, D3D12DDI_RESOLVE_MODE_AVERAGE);
}

void APIENTRY resolveSubresourceRegion(D3D12DDI_HCOMMANDLIST List,
                                       D3D12DDI_HRESOURCE Destination,
                                       UINT DstSubresource, UINT DstX,
                                       UINT DstY, D3D12DDI_HRESOURCE Source,
                                       UINT SrcSubresource, D3D12DDI_RECT *Rect,
                                       DXGI_FORMAT Format,
                                       D3D12DDI_RESOLVE_MODE Mode) {
  recordResolve(List, Destination, DstSubresource, DstX, DstY, Source,
                SrcSubresource, Rect, Format, Mode);
}

void recordUAVClear(D3D12DDI_HCOMMANDLIST List,
                    D3D12DDI_GPU_DESCRIPTOR_HANDLE GPU,
                    D3D12DDI_CPU_DESCRIPTOR_HANDLE CPU,
                    D3D12DDI_HRESOURCE Resource, const void *Values, UINT Count,
                    const D3D12DDI_RECT *Rects, DXGI_FORMAT Format) {
  auto *State = recordingList(List);
  if (!State)
    return;
  if (State->Type != D3D12DDI_COMMAND_LIST_TYPE_DIRECT ||
      !(State->Flags & D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE) ||
      !Resource.pDrvPrivate || !Values || (Count && !Rects)) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 View{};
  UINT64 BufferOffset = 0, BufferSize = 0;
  std::array<std::uint8_t, 16> Value{};
  UINT ElementSize = sizeof(UINT32);
  HRESULT Result = S_OK;
  {
    DescriptorAccess Access;
    auto *Heap = *findDescriptorHeap(State->DescriptorHeap);
    auto *Slot = descriptorRange(State->Owner, CPU.ptr, 1, true);
    if (!Heap || Heap->Owner != State->Owner ||
        !descriptorTableSlot(Heap, GPU.ptr, 0) || !Slot || Slot->Namespace != 2)
      Result = E_INVALIDARG;
    else if (Slot->Image) {
      const auto Dimension = Slot->UAVImageView.ResourceDimension;
      if ((Dimension != D3D12DDI_RD_TEXTURE1D &&
           Dimension != D3D12DDI_RD_TEXTURE2D &&
           Dimension != D3D12DDI_RD_TEXTURE3D) ||
          !typedBufferUAVSupported(Slot->UAVImageView.Format))
        Result = E_NOTIMPL;
      else {
        View = Slot->UAVImageView;
        Result =
            FeMeWarpPackUAVClear(View.Format, Format == DXGI_FORMAT_R32_FLOAT,
                                 Values, Value.data(), &ElementSize);
      }
    } else if (Slot->Format == DXGI_FORMAT_UNKNOWN ||
               (!Slot->Stride && typedBufferUAVSupported(Slot->Format))) {
      View.hDrvResource = Slot->Resource;
      BufferOffset = Slot->ByteOffset;
      BufferSize = Slot->ByteSize;
      if (Slot->Format == DXGI_FORMAT_UNKNOWN) {
        // Stock WARP clears raw and structured views as R32_UINT.
        if (Format != DXGI_FORMAT_R32_UINT)
          Result = FeMeWarpPackUAVClear(DXGI_FORMAT_R32_UINT, 1, Values,
                                        Value.data(), &ElementSize);
        else
          std::memcpy(Value.data(), Values, sizeof(UINT32));
      } else
        Result =
            FeMeWarpPackUAVClear(Slot->Format, Format == DXGI_FORMAT_R32_FLOAT,
                                 Values, Value.data(), &ElementSize);
    } else
      Result = E_NOTIMPL;
  }
  if (FAILED(Result)) {
    reportObjectError(List, Result);
    return;
  }
  if (View.hDrvResource.pDrvPrivate != Resource.pDrvPrivate) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  // Like stock, clearing a sampler feedback map empties all of it, whatever
  // the values and rectangles.
  if (View.hDrvResource.pDrvPrivate) {
    feme::probe::WarpBufferAccess Access(State->Owner);
    D3D12DDIARG_CREATERESOURCE_0003 Desc{};
    if (SUCCEEDED(Access.description(View.hDrvResource, Desc)) &&
        feme::probe::isWarpFeedbackFormat(Desc.Format)) {
      Value = {};
      Count = 0;
    }
  }
  UINT64 ExtraBytes = 0;
  Result = clearPayloadBytes(Count, ExtraBytes);
  std::unique_ptr<RecordedCommand> Command;
  if (SUCCEEDED(Result))
    Result = allocateRecordedCommand(Command, ExtraBytes);
  if (SUCCEEDED(Result))
    Command->Clear.reset(new (std::nothrow) UAVClear);
  if (FAILED(Result) || !Command->Clear ||
      !Command->Clear->Rects.allocate(Count)) {
    reportRecordingError(State, FAILED(Result) ? Result : E_OUTOFMEMORY);
    return;
  }
  Command->Type = RecordedCommand::Kind::UAVClear;
  Command->Clear->View = View;
  Command->Clear->BufferOffset = BufferOffset;
  Command->Clear->BufferSize = BufferSize;
  Command->Clear->Value = Value;
  Command->Clear->ElementSize = ElementSize;
  if (Count)
    std::copy_n(Rects, Count, Command->Clear->Rects.data());
  State->append(Command.release());
}

void APIENTRY clearUAVFloat(D3D12DDI_HCOMMANDLIST List,
                            D3D12DDI_GPU_DESCRIPTOR_HANDLE GPU,
                            D3D12DDI_CPU_DESCRIPTOR_HANDLE CPU,
                            D3D12DDI_HRESOURCE Resource, const FLOAT *Values,
                            UINT Count, const D3D12DDI_RECT *Rects) {
  recordUAVClear(List, GPU, CPU, Resource, Values, Count, Rects,
                 DXGI_FORMAT_R32_FLOAT);
}

void APIENTRY clearUAVUint(D3D12DDI_HCOMMANDLIST List,
                           D3D12DDI_GPU_DESCRIPTOR_HANDLE GPU,
                           D3D12DDI_CPU_DESCRIPTOR_HANDLE CPU,
                           D3D12DDI_HRESOURCE Resource, const UINT *Values,
                           UINT Count, const D3D12DDI_RECT *Rects) {
  recordUAVClear(List, GPU, CPU, Resource, Values, Count, Rects,
                 DXGI_FORMAT_R32_UINT);
}

void APIENTRY
resourceBarrier(D3D12DDI_HCOMMANDLIST List, UINT Count,
                const D3D12DDIARG_RESOURCE_BARRIER_0022 *Barriers) {
  auto *State = recordingList(List);
  if (!State)
    return;
  if (Count && !Barriers) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  for (UINT I = 0; I < Count; ++I) {
    const auto &Barrier = Barriers[I];
    D3D12DDI_HRESOURCE Resource{};
    bool Ranged = Barrier.Type == D3D12DDI_RESOURCE_BARRIER_TYPE_0022_RANGED;
    bool SplitTransition =
        Barrier.Type == D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION &&
        (Barrier.Flags == D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY ||
         Barrier.Flags == D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY);
    if ((Barrier.Flags & D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) &&
        (Barrier.Flags & D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY)) {
      reportObjectError(List, E_INVALIDARG);
      return;
    }
    if (!Ranged && !SplitTransition &&
        Barrier.Flags != D3D12DDI_RESOURCE_BARRIER_FLAG_NONE) {
      reportObjectError(List, E_NOTIMPL);
      return;
    }
    if (Barrier.Type == D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION) {
      if (!Barrier.Transition.hResource.pDrvPrivate) {
        reportObjectError(List, E_INVALIDARG);
        return;
      }
      Resource = Barrier.Transition.hResource;
      feme::probe::WarpBufferAccess Access(State->Owner);
      HRESULT Result = Access.validateTransition(Barrier.Transition);
      if (FAILED(Result)) {
        reportObjectError(List, Result);
        return;
      }
    } else if (Barrier.Type == D3D12DDI_RESOURCE_BARRIER_TYPE_UAV)
      Resource = Barrier.UAV.hResource;
    else if (Ranged) {
      constexpr UINT QualifierMask =
          D3D12DDI_RESOURCE_BARRIER_FLAG_0022_ALIASING |
          D3D12DDI_RESOURCE_BARRIER_FLAG_0022_ATOMIC_COPY;
      UINT Flags = Barrier.Flags & ~QualifierMask;
      if ((Flags != D3D12DDI_RESOURCE_BARRIER_FLAG_NONE &&
           Flags != D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY &&
           Flags != D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) ||
          Barrier.Ranged.Range.Begin >= Barrier.Ranged.Range.End) {
        reportObjectError(List, E_INVALIDARG);
        return;
      }
      Resource = Barrier.Ranged.hResource;
      if (Resource.pDrvPrivate) {
        feme::probe::WarpBufferAccess Access(State->Owner);
        HRESULT Result = Access.validateBarrierRange(
            Resource, Barrier.Ranged.Subresource, Barrier.Ranged.Range);
        if (FAILED(Result)) {
          reportObjectError(List, Result);
          return;
        }
      }
    } else {
      reportObjectError(List, E_NOTIMPL);
      return;
    }
    void *Data = nullptr;
    if (Resource.pDrvPrivate) {
      feme::probe::WarpBufferAccess Access(State->Owner);
      HRESULT Result = Access.resourceRange(Resource, 0, 0, Data);
      if (FAILED(Result)) {
        reportObjectError(List, Result);
        return;
      }
    }
    std::unique_ptr<RecordedCommand> Command;
    HRESULT Result = allocateRecordedCommand(Command);
    if (FAILED(Result)) {
      std::fprintf(stderr, "FeMe WARP barrier recording admission failed\n");
      reportRecordingError(State, Result);
      return;
    }
    Command->Type = RecordedCommand::Kind::Barrier;
    Command->BarrierResource = Resource;
    Command->Barrier = Barrier;
    State->append(Command.release());
  }
}

void APIENTRY setMarker(D3D12DDI_HCOMMANDLIST List, UINT64 Marker) {
  if (auto *State = recordingList(List))
    State->Marker = Marker;
}

// Validates one enhanced barrier against the device's live resources; a
// batched Access also applies its legacy state history.
HRESULT enhancedBarrier(feme::probe::WarpBufferAccess &Access,
                        const D3D12DDIARG_BARRIER_0094 &Barrier,
                        D3D12DDI_HRESOURCE &Resource) {
  switch (Barrier.Type) {
  case D3D12DDI_BARRIER_TYPE_GLOBAL:
    Resource = {};
    Access.executeGlobalBarrier();
    return S_OK;
  case D3D12DDI_BARRIER_TYPE_TEXTURE: {
    const auto &Texture = Barrier.TextureBarrier;
    if (Texture.Flags & ~D3D12DDI_TEXTURE_BARRIER_FLAG_DISCARD)
      return E_INVALIDARG;
    Resource = Texture.hResource;
    return Access.executeEnhancedBarrier(Resource, &Texture.Subresources,
                                         Texture.LayoutBefore,
                                         Texture.LayoutAfter);
  }
  case D3D12DDI_BARRIER_TYPE_BUFFER:
    Resource = Barrier.BufferBarrier.hResource;
    return Access.executeEnhancedBarrier(Resource, nullptr,
                                         D3D12DDI_BARRIER_LAYOUT_UNDEFINED,
                                         D3D12DDI_BARRIER_LAYOUT_UNDEFINED);
  case D3D12DDI_BARRIER_TYPE_RANGED: {
    const auto &Ranged = Barrier.RangedBarrier;
    constexpr UINT Flags = D3D12DDI_RANGED_BARRIER_FLAG_ATOMIC_COPY_0094 |
                           D3D12DDI_RANGED_BARRIER_FLAG_ACQUIRE_0094 |
                           D3D12DDI_RANGED_BARRIER_FLAG_RELEASE_0094;
    if ((Ranged.Flags & ~Flags) || Ranged.Range.Begin >= Ranged.Range.End)
      return E_INVALIDARG;
    Resource = Ranged.hResource;
    return Resource.pDrvPrivate
               ? Access.validateBarrierRange(Resource, Ranged.Subresource,
                                             Ranged.Range)
               : S_OK;
  }
  default:
    return E_INVALIDARG;
  }
}

// Enhanced barriers. Stock WARP folds a group into one full serialization
// point and keeps no layouts; FeMe records one ordering point per barrier
// and maps texture layouts onto the legacy state history, so lists may mix
// both barrier styles. DISCARD leaves contents intact, like DiscardResource.
// Split halves (SYNC_SPLIT) each serialize, so either half orders the work.
void APIENTRY barrier(D3D12DDI_HCOMMANDLIST List, UINT32 Count,
                      const D3D12DDIARG_BARRIER_0094 *Barriers) {
  auto *State = recordingList(List);
  if (!State)
    return;
  if (Count && !Barriers) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  for (UINT I = 0; I < Count; ++I) {
    D3D12DDI_HRESOURCE Resource{};
    HRESULT Result = S_OK;
    {
      feme::probe::WarpBufferAccess Access(State->Owner);
      Result = enhancedBarrier(Access, Barriers[I], Resource);
    }
    if (FAILED(Result)) {
      reportObjectError(List, Result);
      return;
    }
    std::unique_ptr<RecordedCommand> Command;
    Result = allocateRecordedCommand(Command);
    if (FAILED(Result)) {
      std::fprintf(stderr, "FeMe WARP barrier recording admission failed\n");
      reportRecordingError(State, Result);
      return;
    }
    Command->Type = RecordedCommand::Kind::Barrier;
    Command->BarrierResource = Resource;
    Command->EnhancedBarrier = true;
    Command->Enhanced = Barriers[I];
    State->append(Command.release());
  }
}

// Stock WARP leaves discarded contents intact, so discard is a no-op.
void APIENTRY discardResource(D3D12DDI_HCOMMANDLIST, D3D10DDI_HRESOURCE,
                              const D3D12DDIARG_DISCARD_RESOURCE_0003 *) {}

void APIENTRY clearRootArguments(D3D12DDI_HCOMMANDLIST List) {
  if (auto *State = recordingList(List)) {
    State->ComputeRoot.clearArguments();
    State->GraphicsRoot.clearArguments();
  }
}

// Direct-list initialization clears graphics bindings even for compute-only
// execution. Accept only their neutral state; graphics work remains
// unsupported.
void validateNeutralState(D3D12DDI_HCOMMANDLIST List, bool Neutral) {
  if (recordingList(List) && !Neutral)
    reportObjectError(List, E_NOTIMPL);
}

// Direct lists record conventional input-assembler, rasterizer and output
// state. Bundles still admit only the runtime's neutral initialization.
CommandList *graphicsList(D3D12DDI_HCOMMANDLIST List, bool Neutral) {
  auto *State = recordingList(List);
  if (!State)
    return nullptr;
  if (State->Type == D3D12DDI_COMMAND_LIST_TYPE_DIRECT &&
      (State->Flags & D3D12DDI_COMMAND_QUEUE_FLAG_3D))
    return State;
  if (!Neutral)
    reportObjectError(List, E_NOTIMPL);
  return nullptr;
}

void APIENTRY setTopology(D3D12DDI_HCOMMANDLIST List,
                          D3D12DDI_PRIMITIVE_TOPOLOGY Topology) {
  if (auto *State =
          graphicsList(List, Topology == D3D12DDI_PRIMITIVE_TOPOLOGY_UNDEFINED))
    State->Graphics.Topology = Topology;
}

void APIENTRY setDescriptorHeaps(D3D12DDI_HCOMMANDLIST List, UINT Count,
                                 D3D12DDI_HDESCRIPTORHEAP *Heaps) {
  auto *State = recordingList(List);
  if (!State)
    return;
  if (Count > 2 || (Count && !Heaps)) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  D3D12DDI_HDESCRIPTORHEAP Selected{}, Samplers{};
  {
    DescriptorAccess Access;
    for (UINT I = 0; I < Count; ++I) {
      auto *Heap = *findDescriptorHeap(Heaps[I]);
      if (!Heap || Heap->Owner != State->Owner ||
          !(Heap->Desc.Flags & D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) {
        reportObjectError(List, E_INVALIDARG);
        return;
      }
      auto &Target = Heap->Desc.Type == D3D12DDI_DESCRIPTOR_HEAP_TYPE_SAMPLER
                         ? Samplers
                         : Selected;
      if (Target.pDrvPrivate) {
        reportObjectError(List, E_INVALIDARG);
        return;
      }
      Target = Heaps[I];
    }
  }
  // Like stock WARP, unlisted heap types become unbound, and root tables
  // stay bound by address (see tableHeap).
  State->DescriptorHeap = Selected;
  State->SamplerHeap = Samplers;
}

void APIENTRY setViewports(D3D12DDI_HCOMMANDLIST List, UINT Count,
                           const D3D12DDI_VIEWPORT *Viewports) {
  auto *State = graphicsList(List, Count == 0);
  if (!State)
    return;
  if (Count > MaxViewports || (Count && !Viewports)) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  State->Graphics.ViewportCount = Count;
  std::copy_n(Viewports, Count, State->Graphics.Viewports.begin());
}

void APIENTRY setScissors(D3D12DDI_HCOMMANDLIST List, UINT Count,
                          const D3D12DDI_RECT *Rects) {
  auto *State = graphicsList(List, Count == 0);
  if (!State)
    return;
  if (Count > MaxViewports || (Count && !Rects)) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  State->Graphics.ScissorCount = Count;
  std::copy_n(Rects, Count, State->Graphics.Scissors.begin());
}

void APIENTRY setBlend(D3D12DDI_HCOMMANDLIST List, const FLOAT Factor[4]) {
  bool Neutral = !Factor || (Factor[0] == 1 && Factor[1] == 1 &&
                             Factor[2] == 1 && Factor[3] == 1);
  auto *State = graphicsList(List, Neutral);
  if (!State)
    return;
  // The runtime passes null to restore the default factor of ones.
  if (Factor)
    std::copy_n(Factor, 4, State->Graphics.BlendFactor.begin());
  else
    State->Graphics.BlendFactor = {1.0f, 1.0f, 1.0f, 1.0f};
}

void APIENTRY setSamplePositions(D3D12DDI_HCOMMANDLIST List, UINT Samples,
                                 UINT Pixels,
                                 D3D12DDI_SAMPLE_POSITION *Positions) {
  auto *State = graphicsList(List, Samples == 0);
  if (!State)
    return;
  // Like stock, any call drops the previous pattern, and a count it cannot
  // hold leaves the pipeline's pattern in place.
  auto &Graphics = State->Graphics;
  Graphics.SamplePositionCount = 0;
  Graphics.SamplePositionPixels = 0;
  if (!Positions || !isOneOf(Pixels, {1u, 4u}) ||
      !isOneOf(Samples, {1u, 2u, 4u, 8u, 16u}) ||
      Samples * Pixels > FeMeWarpMaxSamplePositions)
    return;
  for (UINT I = 0; I != Samples * Pixels; ++I) {
    Graphics.SamplePositions[I][0] = Positions[I].X;
    Graphics.SamplePositions[I][1] = Positions[I].Y;
  }
  Graphics.SamplePositionCount = Samples;
  Graphics.SamplePositionPixels = Pixels;
}

void APIENTRY setStencil(D3D12DDI_HCOMMANDLIST List, UINT Reference) {
  auto *State = graphicsList(List, Reference == 0);
  if (!State)
    return;
  // The runtime masks the reference to the stencil width.
  State->Graphics.StencilRef = Reference & 0xff;
  State->Graphics.BackStencilRef = Reference & 0xff;
}

void APIENTRY setFrontAndBackStencil(D3D12DDI_HCOMMANDLIST List, UINT Front,
                                     UINT Back) {
  auto *State = graphicsList(List, Front == 0 && Back == 0);
  if (!State)
    return;
  State->Graphics.StencilRef = Front & 0xff;
  State->Graphics.BackStencilRef = Back & 0xff;
}

// Like stock, the bounds are stored unvalidated.
void APIENTRY setDepthBounds(D3D12DDI_HCOMMANDLIST List, FLOAT Min, FLOAT Max) {
  auto *State = graphicsList(List, Min == 0.0f && Max == 1.0f);
  if (!State)
    return;
  State->Graphics.DepthBounds[0] = Min;
  State->Graphics.DepthBounds[1] = Max;
}

void APIENTRY
setShadingRate(D3D12DDI_HCOMMANDLIST List, D3D12DDI_SHADING_RATE_0062 Rate,
               const D3D12DDI_SHADING_RATE_COMBINER_0062 *Combiners) {
  bool NeutralCombiners =
      !Combiners ||
      (Combiners[0] == D3D12DDI_SHADING_RATE_COMBINER_0062_PASSTHROUGH &&
       Combiners[1] == D3D12DDI_SHADING_RATE_COMBINER_0062_PASSTHROUGH);
  auto *State = graphicsList(List, Rate == 0 && NeutralCombiners);
  if (!State)
    return;
  State->Graphics.ShadingRate = static_cast<UINT>(Rate);
}

// Like stock, the mask is applied in submission order to the queue's state,
// and a mask naming views past the fourth is ignored.
void APIENTRY setViewInstanceMask(D3D12DDI_HCOMMANDLIST List, UINT Mask) {
  auto *State = graphicsList(List, Mask == 0);
  if (!State || Mask >= 1u << 4)
    return;
  std::unique_ptr<RecordedCommand> Command;
  HRESULT Result = allocateRecordedCommand(Command);
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  Command->Type = RecordedCommand::Kind::ViewInstanceMask;
  Command->ImmediateValue = Mask;
  State->append(Command.release());
}

// Like stock, the dynamic depth bias and strip cut replace the bound
// pipeline's whether or not it has the dynamic flags, until the next
// SetPipelineState.
void APIENTRY setDepthBias(D3D12DDI_HCOMMANDLIST List, FLOAT Bias, FLOAT Clamp,
                           FLOAT Slope) {
  auto *State =
      graphicsList(List, Bias == 0.0f && Clamp == 0.0f && Slope == 0.0f);
  if (!State)
    return;
  State->Graphics.DepthBias[0] = Bias;
  State->Graphics.DepthBias[1] = Clamp;
  State->Graphics.DepthBias[2] = Slope;
}

void APIENTRY setStripCut(D3D12DDI_HCOMMANDLIST List,
                          D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE Value) {
  auto *State = graphicsList(
      List, Value == D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED);
  if (!State || static_cast<UINT>(Value) > 2)
    return;
  State->Graphics.StripCut = static_cast<UINT>(Value);
}

void APIENTRY setIndexBuffer(D3D12DDI_HCOMMANDLIST List,
                             const D3D12DDI_INDEX_BUFFER_VIEW *View) {
  auto *State = graphicsList(
      List, !View || (!View->BufferLocation && !View->SizeInBytes &&
                      View->Format == DXGI_FORMAT_UNKNOWN));
  if (!State)
    return;
  if (View && View->BufferLocation && View->Format != DXGI_FORMAT_R16_UINT &&
      View->Format != DXGI_FORMAT_R32_UINT) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  State->Graphics.IndexBuffer = View ? *View : D3D12DDI_INDEX_BUFFER_VIEW{};
}

void APIENTRY setVertexBuffers(D3D12DDI_HCOMMANDLIST List, UINT Start,
                               UINT Count,
                               const D3D12DDI_VERTEX_BUFFER_VIEW *Views) {
  bool InRange = Start <= FeMeWarpMaxVertexBuffers &&
                 Count <= FeMeWarpMaxVertexBuffers - Start;
  bool Neutral = InRange;
  for (UINT I = 0; Neutral && Views && I < Count; ++I)
    Neutral = !Views[I].BufferLocation && !Views[I].SizeInBytes &&
              !Views[I].StrideInBytes;
  auto *State = graphicsList(List, Neutral);
  if (!State)
    return;
  if (!InRange) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  for (UINT I = 0; I < Count; ++I)
    State->Graphics.VertexBuffers[Start + I] =
        Views ? Views[I] : D3D12DDI_VERTEX_BUFFER_VIEW{};
}

void APIENTRY setStreamOutput(D3D12DDI_HCOMMANDLIST List, UINT Start,
                              UINT Count,
                              const D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW *Views) {
  bool InRange = Start <= 4 && Count <= 4 - Start;
  bool Neutral = InRange;
  for (UINT I = 0; Neutral && Views && I < Count; ++I)
    Neutral = !Views[I].BufferLocation && !Views[I].SizeInBytes &&
              !Views[I].BufferFilledSizeLocation;
  auto *State = graphicsList(List, Neutral);
  if (!State)
    return;
  if (!InRange) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  for (UINT I = 0; I < Count; ++I)
    State->Graphics.StreamOutput[Start + I] =
        Views ? Views[I] : D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW{};
}

RenderTargetBinding targetBinding(const DescriptorSlot &Slot) {
  RenderTargetBinding Binding{Slot.Resource,     Slot.Format, Slot.TargetWidth,
                              Slot.TargetHeight, Slot.Stride, Slot.ByteOffset};
  Binding.Samples = Slot.TargetSamples;
  if (Slot.Namespace == 6) {
    Binding.ReadOnly = Slot.DepthView.Flags;
    Binding.Mip = Slot.DepthView.Tex2D.MipSlice;
    Binding.FirstSlice = Slot.DepthView.Tex2D.FirstArraySlice;
    Binding.Slices = Slot.DepthView.Tex2D.ArraySize;
  } else {
    Binding.Mip = Slot.TargetMip;
    Binding.FirstSlice = Slot.TargetFirstSlice;
    Binding.Slices = Slot.TargetSlices;
    Binding.SlicePitch = Slot.TargetSlicePitch;
    Binding.Plane = Slot.TargetPlane;
  }
  return Binding;
}

void APIENTRY setRenderTargets(D3D12DDI_HCOMMANDLIST List, UINT Count,
                               const D3D12DDI_CPU_DESCRIPTOR_HANDLE *Targets,
                               BOOL,
                               const D3D12DDI_CPU_DESCRIPTOR_HANDLE *Depth) {
  auto *State = graphicsList(List, !Count && !Depth);
  if (!State)
    return;
  if (Count > FeMeWarpMaxRenderTargets || (Count && !Targets)) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  std::array<RenderTargetBinding, FeMeWarpMaxRenderTargets> Bound{};
  RenderTargetBinding DepthTarget{};
  bool Valid = true;
  {
    DescriptorAccess Access;
    // A zero handle leaves its slot unbound.
    for (UINT I = 0; Valid && I < Count; ++I) {
      if (!Targets[I].ptr)
        continue;
      auto *Slot = descriptorRange(State->Owner, Targets[I].ptr, 1, false,
                                   D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV);
      Valid = Slot && Slot->Namespace == 5;
      if (Valid)
        Bound[I] = targetBinding(*Slot);
    }
    if (Valid && Depth) {
      auto *Slot = descriptorRange(State->Owner, Depth->ptr, 1, false,
                                   D3D12DDI_DESCRIPTOR_HEAP_TYPE_DSV);
      Valid = Slot && Slot->Namespace == 6;
      if (Valid)
        DepthTarget = targetBinding(*Slot);
    }
  }
  if (!Valid) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  State->Graphics.TargetCount = Count;
  State->Graphics.Targets = Bound;
  State->Graphics.HasDepth = Depth != nullptr;
  State->Graphics.Depth = DepthTarget;
}

// Snapshot the bound conventional state into an admitted command node.
HRESULT recordGraphicsCommand(CommandList &State, UINT64 RectCount,
                              std::unique_ptr<RecordedCommand> &Command) {
  if (RectCount >
      (std::numeric_limits<SIZE_T>::max() - sizeof(GraphicsCommand)) /
          sizeof(D3D12DDI_RECT))
    return E_OUTOFMEMORY;
  HRESULT Result = allocateRecordedCommand(
      Command, sizeof(GraphicsCommand) + RectCount * sizeof(D3D12DDI_RECT));
  if (FAILED(Result))
    return Result;
  Command->Graphics.reset(new (std::nothrow) GraphicsCommand);
  if (!Command->Graphics ||
      !Command->Graphics->Rects.allocate(static_cast<std::size_t>(RectCount)))
    return E_OUTOFMEMORY;
  Command->Graphics->Bindings = State.Graphics;
  return S_OK;
}

// Snapshot the bound pipeline, conventional state and per-stage root
// bindings of a direct or indirect draw.
HRESULT prepareDraw(CommandList &State,
                    std::unique_ptr<RecordedCommand> &Command,
                    const IndirectDispatchLayout *Indirect) {
  if (State.Type != D3D12DDI_COMMAND_LIST_TYPE_DIRECT ||
      !(State.Flags & D3D12DDI_COMMAND_QUEUE_FLAG_3D) ||
      !State.GraphicsPipeline)
    return E_INVALIDARG;
  bool Patch = State.Graphics.Topology >=
                   D3D12DDI_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST &&
               State.Graphics.Topology <=
                   D3D12DDI_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST;
  // A mesh draw ignores the input assembler's topology.
  switch (Patch || State.GraphicsMesh ? D3D12DDI_PRIMITIVE_TOPOLOGY_POINTLIST
                                      : State.Graphics.Topology) {
  case D3D12DDI_PRIMITIVE_TOPOLOGY_POINTLIST:
  case D3D12DDI_PRIMITIVE_TOPOLOGY_LINELIST:
  case D3D12DDI_PRIMITIVE_TOPOLOGY_LINESTRIP:
  case D3D12DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
  case D3D12DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
  case D3D12DDI_PRIMITIVE_TOPOLOGY_TRIANGLEFAN:
  case D3D12DDI_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
  case D3D12DDI_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
  case D3D12DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
  case D3D12DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
    break;
  default:
    return E_NOTIMPL;
  }
  HRESULT Result = recordGraphicsCommand(State, 0, Command);
  if (SUCCEEDED(Result))
    Result = FeMeWarpRetainGraphicsPipeline(State.GraphicsPipeline,
                                            &Command->Graphics->Pipeline);
  if (FAILED(Result))
    return Result;
  Command->Type = RecordedCommand::Kind::Draw;
  Command->Graphics->StreamOutput = State.GraphicsStreamOutput;
  Command->Graphics->Mesh = State.GraphicsMesh;
  if (State.GraphicsMesh) {
    for (UINT Stage : {1u, 6u, 7u})
      if (SUCCEEDED(Result))
        Result = prepareGraphicsStage(State, *Command, Stage, Indirect);
    return Result;
  }
  for (UINT Stage = 0; Stage != (Patch ? 6u : 3u) && SUCCEEDED(Result); ++Stage)
    Result = prepareGraphicsStage(State, *Command, Stage, Indirect);
  return Result;
}

void recordDraw(D3D12DDI_HCOMMANDLIST List, bool Indexed, UINT Count,
                UINT Instances, UINT Start, INT BaseVertex,
                UINT StartInstance) {
  auto *State = recordingList(List);
  if (!State)
    return;
  // Drawing with no graphics pipeline bound, such as after binding a compute
  // pipeline, draws nothing.
  if (!State->GraphicsPipeline &&
      State->Type == D3D12DDI_COMMAND_LIST_TYPE_DIRECT)
    return;
  std::unique_ptr<RecordedCommand> Command;
  // A mesh pipeline draws only through DispatchMesh.
  HRESULT Result = State->GraphicsMesh ? E_INVALIDARG
                                       : prepareDraw(*State, Command, nullptr);
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  auto &Draw = *Command->Graphics;
  Draw.Indexed = Indexed;
  Draw.CountPerInstance = Count;
  Draw.InstanceCount = Instances;
  Draw.StartVertexOrIndex = Start;
  Draw.BaseVertex = BaseVertex;
  Draw.StartInstance = StartInstance;
  State->append(Command.release());
}

void APIENTRY drawInstanced(D3D12DDI_HCOMMANDLIST List, UINT VertexCount,
                            UINT InstanceCount, UINT StartVertex,
                            UINT StartInstance) {
  recordDraw(List, false, VertexCount, InstanceCount, StartVertex, 0,
             StartInstance);
}

void APIENTRY dispatchMesh(D3D12DDI_HCOMMANDLIST List, UINT X, UINT Y, UINT Z) {
  auto *State = recordingList(List);
  if (!State)
    return;
  std::unique_ptr<RecordedCommand> Command;
  // Like stock, the group counts are not range-checked here; the runtime
  // validates them and a zero dimension draws nothing.
  HRESULT Result = State->GraphicsMesh ? prepareDraw(*State, Command, nullptr)
                                       : E_INVALIDARG;
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  auto &Draw = *Command->Graphics;
  Draw.MeshGroups[0] = X;
  Draw.MeshGroups[1] = Y;
  Draw.MeshGroups[2] = Z;
  State->append(Command.release());
}

void APIENTRY drawIndexedInstanced(D3D12DDI_HCOMMANDLIST List, UINT IndexCount,
                                   UINT InstanceCount, UINT StartIndex,
                                   INT BaseVertex, UINT StartInstance) {
  recordDraw(List, true, IndexCount, InstanceCount, StartIndex, BaseVertex,
             StartInstance);
}

void APIENTRY clearRTV(D3D12DDI_HCOMMANDLIST List,
                       D3D12DDI_CPU_DESCRIPTOR_HANDLE View,
                       const FLOAT Color[4], UINT Count,
                       const D3D12DDI_RECT *Rects) {
  auto *State = recordingList(List);
  if (!State)
    return;
  if (State->Type != D3D12DDI_COMMAND_LIST_TYPE_DIRECT ||
      !(State->Flags & D3D12DDI_COMMAND_QUEUE_FLAG_3D) || !Color ||
      (Count && !Rects)) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  RenderTargetBinding Target{};
  bool Valid = true;
  {
    DescriptorAccess Access;
    auto *Slot = descriptorRange(State->Owner, View.ptr, 1, false,
                                 D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV);
    Valid = Slot && Slot->Namespace == 5;
    if (Valid)
      Target = targetBinding(*Slot);
  }
  if (!Valid) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  // Clearing a null view writes nothing.
  if (!Target.Resource.pDrvPrivate)
    return;
  std::array<std::uint8_t, 16> Value{};
  std::uint32_t ElementSize = 0;
  HRESULT Result =
      FeMeWarpPackUAVClear(Target.Format, 2, Color, Value.data(), &ElementSize);
  if (FAILED(Result)) {
    reportObjectError(List, Result);
    return;
  }
  std::unique_ptr<RecordedCommand> Command;
  Result = recordGraphicsCommand(*State, Count, Command);
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  auto &Clear = *Command->Graphics;
  Command->Type = RecordedCommand::Kind::TargetClear;
  Clear.Bindings.TargetCount = 1;
  Clear.Bindings.Targets[0] = Target;
  Clear.Value = Value;
  Clear.ElementSize = ElementSize;
  if (Count)
    std::copy_n(Rects, Count, Clear.Rects.data());
  State->append(Command.release());
}

// Flags are D3D12_CLEAR_FLAG_DEPTH (1) and D3D12_CLEAR_FLAG_STENCIL (2).
void APIENTRY clearDSV(D3D12DDI_HCOMMANDLIST List,
                       D3D12DDI_CPU_DESCRIPTOR_HANDLE View, UINT Flags,
                       FLOAT Depth, UINT8 Stencil, UINT Count,
                       const D3D12DDI_RECT *Rects) {
  auto *State = recordingList(List);
  if (!State)
    return;
  if (State->Type != D3D12DDI_COMMAND_LIST_TYPE_DIRECT ||
      !(State->Flags & D3D12DDI_COMMAND_QUEUE_FLAG_3D) || (Flags & ~3u) ||
      (Count && !Rects)) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  RenderTargetBinding Target{};
  bool Valid = true;
  {
    DescriptorAccess Access;
    auto *Slot = descriptorRange(State->Owner, View.ptr, 1, false,
                                 D3D12DDI_DESCRIPTOR_HEAP_TYPE_DSV);
    Valid = Slot && Slot->Namespace == 6;
    if (Valid)
      Target = targetBinding(*Slot);
  }
  if (!Valid) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  // A clear of a null view, or of a plane the format lacks, writes nothing.
  if (Target.Format == DXGI_FORMAT_D16_UNORM ||
      Target.Format == DXGI_FORMAT_D32_FLOAT)
    Flags &= 1;
  if (!Target.Resource.pDrvPrivate || !Flags)
    return;
  std::unique_ptr<RecordedCommand> Command;
  HRESULT Result = recordGraphicsCommand(*State, Count, Command);
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  auto &Clear = *Command->Graphics;
  Command->Type = RecordedCommand::Kind::DepthClear;
  Clear.Bindings.HasDepth = true;
  Clear.Bindings.Depth = Target;
  Clear.ClearFlags = Flags;
  std::memcpy(Clear.Value.data(), &Depth, sizeof(Depth));
  Clear.Value[sizeof(Depth)] = Stencil;
  if (Count)
    std::copy_n(Rects, Count, Clear.Rects.data());
  State->append(Command.release());
}

void APIENTRY setPredication(D3D12DDI_HCOMMANDLIST List,
                             D3D12DDI_HRESOURCE Resource, UINT64 Offset,
                             D3D12DDI_PREDICATION_OP Operation) {
  auto *State = recordingList(List);
  if (!State)
    return;
  if ((Operation != D3D12DDI_PREDICATION_OP_EQUAL_ZERO &&
       Operation != D3D12DDI_PREDICATION_OP_NOT_EQUAL_ZERO) ||
      (!Resource.pDrvPrivate &&
       (Offset || Operation != D3D12DDI_PREDICATION_OP_EQUAL_ZERO))) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  void *Data = nullptr;
  HRESULT Result = S_OK;
  if (Resource.pDrvPrivate)
    Result = Offset % sizeof(UINT64)
                 ? E_INVALIDARG
                 : feme::probe::getWarpBufferRange(
                       State->Owner, Resource, Offset, sizeof(UINT64), Data);
  if (FAILED(Result)) {
    reportObjectError(List, Result);
    return;
  }
  std::unique_ptr<RecordedCommand> Command;
  Result = allocateRecordedCommand(Command);
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  Command->Type = RecordedCommand::Kind::Predication;
  Command->Predicate = {Resource, Offset, Operation};
  State->append(Command.release());
}

FeMeWarpRTResolver asResolver(feme::probe::WarpBufferAccess &Access);

HRESULT resolveDispatchBindings(CommandQueue *State,
                                const RecordedCommand *Command,
                                feme::probe::WarpBufferAccess &Buffers,
                                DispatchBindings &Prepared,
                                const char *Arguments) {
  DescriptorAccess Descriptors;
  Prepared.reset();
  auto *Workspace = Command->Workspace;
  auto *Entries = Workspace ? &Workspace->Entries : nullptr;
  bool RangeBindings = Workspace && Workspace->RangeBindings;
  if (!RangeBindings &&
      (Entries ? Entries->size() : 0) != Command->BindingCount)
    return E_INVALIDARG;
  std::array<UINT64, 3> Counts{0, 0, Command->StaticSamplerCount};
  bool ValidateDescriptors = false;
  bool RootAddressErrors = false;
  std::size_t EntryCount = 0;
  auto AddEntry = [&](UINT J, UINT Register, DescriptorSlot *Slot) -> HRESULT {
    if (EntryCount == Entries->size()) {
      HRESULT Result =
          growBindingStorage(*Entries, Workspace->EntriesCharge, EntryCount);
      if (FAILED(Result))
        return Result;
    }
    (*Entries)[EntryCount++] = {J, Register, Slot};
    return S_OK;
  };
  for (UINT J = 0; J < Command->BindingCount; ++J) {
    const auto &Binding = Command->Bindings[J];
    DescriptorSlot *Slot = nullptr;
    if (Binding.OutOfHeap)
      ValidateDescriptors = true;
    if (Binding.TableDescriptor && !Binding.OutOfHeap) {
      ValidateDescriptors = true;
      auto *Heap = tableHeap(State->Owner, Binding.TableDescriptor,
                             Binding.Namespace == 4);
      if (!Heap)
        return E_INVALIDARG;
      Slot = descriptorTableSlot(Heap, Binding.TableDescriptor, 0);
      if (!Slot)
        return E_INVALIDARG;
      if (Binding.RangeCount) {
        // Bind only the range's written slots; the shader reads the others
        // as invalid descriptors, like slots past the heap's written extent.
        UINT First = static_cast<UINT>(Slot - Heap->Slots.get());
        HRESULT Result = Heap->forEachWritten(
            First, Binding.RangeCount, [&](UINT Index) -> HRESULT {
              ++Counts[Binding.Class];
              return AddEntry(J, Binding.Register + (Index - First),
                              Heap->Slots.get() + Index);
            });
        if (FAILED(Result))
          return Result;
        continue;
      }
    }
    UINT Class = Binding.TableDescriptor        ? Binding.Class
                 : Slot && Slot->Namespace == 4 ? 2
                 : Slot && Slot->Image          ? 1
                                                : 0;
    if (Class > 2)
      return E_INVALIDARG;
    ++Counts[Class];
    HRESULT Result = AddEntry(J, Binding.Register, Slot);
    if (FAILED(Result))
      return Result;
  }
  for (auto Count : Counts)
    if (Count > std::numeric_limits<UINT>::max())
      return E_INVALIDARG;
  if (RangeBindings && (Prepared.Buffers.size() < Counts[0] ||
                        Prepared.BufferAccess.size() < Counts[0] ||
                        Prepared.Images.size() < Counts[1] ||
                        Prepared.ImageResources.size() < Counts[1] ||
                        Prepared.ImageLayouts.size() < Counts[1] ||
                        Prepared.Samplers.size() < Counts[2] ||
                        Prepared.DescriptorErrors[0].size() < Counts[0] ||
                        Prepared.DescriptorErrors[1].size() < Counts[1] ||
                        Prepared.DescriptorErrors[2].size() < Counts[2])) {
    // Size the arrays to this execution's written slots, with headroom so
    // a slowly growing heap does not reallocate on every execution.
    std::array<std::size_t, 3> Sizes{};
    UINT64 Bytes = 0;
    for (UINT Class = 0; Class != 3; ++Class) {
      Sizes[Class] =
          static_cast<std::size_t>(Counts[Class] + Counts[Class] / 2);
      Bytes += UINT64(Sizes[Class]) * sizeof(HRESULT);
    }
    Bytes += UINT64(Sizes[0]) *
                 (sizeof(FeMeWarpBufferBinding) + sizeof(BufferAccessSpan)) +
             UINT64(Sizes[1]) *
                 (sizeof(FeMeWarpImageBinding) + sizeof(D3D12DDI_HRESOURCE) +
                  sizeof(Prepared.ImageLayouts[0])) +
             UINT64(Sizes[2]) * sizeof(FeMeWarpSamplerBinding);
    feme::probe::WarpMemoryReservation Pending;
    if (Bytes > std::numeric_limits<SIZE_T>::max())
      return E_OUTOFMEMORY;
    HRESULT Result = Pending.reserve(static_cast<SIZE_T>(Bytes));
    if (FAILED(Result))
      return Result;
    if (!Prepared.Buffers.allocate(Sizes[0]) ||
        !Prepared.BufferAccess.allocate(Sizes[0]) ||
        !Prepared.Images.allocate(Sizes[1]) ||
        !Prepared.ImageResources.allocate(Sizes[1]) ||
        !Prepared.ImageLayouts.allocate(Sizes[1]) ||
        !Prepared.Samplers.allocate(Sizes[2]))
      return E_OUTOFMEMORY;
    for (UINT Class = 0; Class != 3; ++Class)
      if (!Prepared.DescriptorErrors[Class].allocate(Sizes[Class]))
        return E_OUTOFMEMORY;
    Workspace->RangeCharge.swap(Pending);
  }
  if (RangeBindings) {
    if (Prepared.Buffers.size() < Counts[0] ||
        Prepared.BufferAccess.size() < Counts[0] ||
        Prepared.Images.size() < Counts[1] ||
        Prepared.ImageResources.size() < Counts[1] ||
        Prepared.ImageLayouts.size() < Counts[1] ||
        Prepared.Samplers.size() < Counts[2])
      return E_INVALIDARG;
    for (UINT Class = 0; Class != 3; ++Class)
      if (Prepared.DescriptorErrors[Class].size() < Counts[Class])
        return E_INVALIDARG;
  } else {
    if (Prepared.Buffers.size() != Counts[0] ||
        Prepared.BufferAccess.size() != Counts[0] ||
        Prepared.Images.size() != Counts[1] ||
        Prepared.ImageResources.size() != Counts[1] ||
        Prepared.ImageLayouts.size() != Counts[1] ||
        Prepared.Samplers.size() != Counts[2])
      return E_INVALIDARG;
    for (UINT Class = 0; Class != 3; ++Class)
      if (Prepared.DescriptorErrors[Class].size() != Counts[Class])
        return E_INVALIDARG;
  }
  Prepared.Dispatch.Buffers = Prepared.Buffers.data();
  Prepared.Dispatch.Images = Prepared.Images.data();
  Prepared.Dispatch.Samplers = Prepared.Samplers.data();
  Prepared.Dispatch.BufferCount = Prepared.Dispatch.ImageCount =
      Prepared.Dispatch.SamplerCount = 0;
  Prepared.Access = &Buffers;
  Prepared.Owner = State->Owner;
  Prepared.RayResolver = asResolver(Buffers);
  Prepared.Dispatch.RayResolver = &Prepared.RayResolver;
  Prepared.PixelStage = Command->GraphicsPipeline && Command->Stage == 1;
  Prepared.Dispatch.ValidateExecutionState =
      DispatchBindings::validateExecutionState;
  Prepared.Dispatch.ExecutionStateContext = &Prepared;
  Prepared.Dispatch.ExecutionFlags =
      FeMeWarpDispatchCooperativeExecution | FeMeWarpDispatchConcurrentGroups |
      FeMeWarpDispatchBindingScopedBufferValidation;
  Prepared.Dispatch.RuntimeExtentCount = Command->RuntimeExtentCount;
  Prepared.Dispatch.RuntimeExtents = Command->RuntimeExtents.data();
  if (ValidateDescriptors) {
    Prepared.Dispatch.ValidateDescriptorBinding =
        DispatchBindings::validateDescriptorBinding;
    Prepared.Dispatch.DescriptorBindingContext = &Prepared;
  }
  Prepared.Dispatch.ValidateBufferAccess =
      DispatchBindings::validateBufferAccess;
  Prepared.Dispatch.BufferAccessContext = &Prepared;
  Prepared.Dispatch.ValidateImageAccess = DispatchBindings::validateImageAccess;
  Prepared.Dispatch.ImageAccessContext = &Prepared;
  Prepared.RootConstants = Command->RootConstants;
  for (std::size_t E = 0; E < EntryCount; ++E) {
    const auto &Entry = (*Entries)[E];
    const auto &Binding = Command->Bindings[Entry.Binding];
    const UINT Register = Entry.Register;
    auto *Slot = Entry.Slot;
    UINT Class = Binding.TableDescriptor        ? Binding.Class
                 : Slot && Slot->Namespace == 4 ? 2
                 : Slot && Slot->Image          ? 1
                                                : 0;
    bool HeapEntry = Binding.HeapEntry;
    UINT Namespace = Binding.Namespace;
    // Acceleration structures bind as one 8-byte element holding the GPU
    // address the shader's ray queries resolve (kind 3 requirements).
    auto BindAccelerationStructure = [&](UINT64 Address) {
      UINT BufferIndex = Prepared.Dispatch.BufferCount++;
      auto &Span = Prepared.BufferAccess[BufferIndex];
      auto &Buffer = Prepared.Buffers[BufferIndex];
      Span = {};
      Span.InlineConstants = true;
      Span.AccelerationStructure = Address;
      Buffer = {};
      Buffer.Namespace = 1;
      Buffer.Space = Binding.Space;
      Buffer.Register = Register;
      Buffer.DescriptorHeapEntry = HeapEntry;
      Buffer.Kind = 1;
      Buffer.Stride = sizeof(UINT64);
      Buffer.Data = &Span.AccelerationStructure;
      Buffer.SizeInBytes = sizeof(UINT64);
    };
    if (Class == 0 && Slot && Slot->AccelerationStructure &&
        (HeapEntry || Binding.Kind == 3)) {
      BindAccelerationStructure(Slot->Address);
      continue;
    }
    if (Class == 0 && !Slot && !Binding.TableDescriptor &&
        !Binding.ConstantCount && Binding.Kind == 3) {
      UINT64 Address = Binding.Address;
      if (Binding.IndirectAddress) {
        if (!Arguments)
          return E_INVALIDARG;
        std::memcpy(&Address, Arguments + Binding.IndirectOffset,
                    sizeof(Address));
      }
      BindAccelerationStructure(Address);
      continue;
    }
    if (HeapEntry) {
      // Heap slots holding no view, or another class's view, read as null.
      bool Present = Slot && Slot->Namespace >= 1 && Slot->Namespace <= 4 &&
                     !Slot->Feedback && !Slot->AccelerationStructure &&
                     Class == (Slot->Namespace == 4 ? 2u
                               : Slot->Image        ? 1u
                                                    : 0u);
      if (!Present) {
        if (Class == 2) {
          auto &Sampler = Prepared.Samplers[Prepared.Dispatch.SamplerCount++];
          Sampler = {};
          Sampler.Space = Binding.Space;
          Sampler.Register = Register;
          Sampler.DescriptorHeapEntry = true;
        } else if (Class == 1) {
          auto &Image = Prepared.Images[Prepared.Dispatch.ImageCount++];
          Image = {};
          Image.Space = Binding.Space;
          Image.Register = Register;
          Image.DescriptorHeapEntry = true;
        } else {
          UINT BufferIndex = Prepared.Dispatch.BufferCount++;
          Prepared.BufferAccess[BufferIndex] = {};
          auto &Buffer = Prepared.Buffers[BufferIndex];
          Buffer = {};
          Buffer.Namespace = 1;
          Buffer.Space = Binding.Space;
          Buffer.Register = Register;
          Buffer.DescriptorHeapEntry = true;
        }
        continue;
      }
      Namespace = Slot->Namespace;
    }
    bool Valid = !Binding.TableDescriptor || HeapEntry ||
                 (Slot && Slot->Namespace == Binding.Namespace &&
                  !Slot->AccelerationStructure &&
                  Class == (Slot->Namespace == 4 ? 2u
                            : Slot->Image        ? 1u
                                                 : 0u));
    if (Valid && Binding.TableDescriptor && !HeapEntry && Class == 0) {
      UINT Kind = Slot->Format != DXGI_FORMAT_UNKNOWN ? 2
                  : Slot->Stride                      ? 1
                                                      : 0;
      // Like stock WARP, raw and structured loads use the declaration's
      // stride over the view's bytes, so either non-typed view kind serves
      // either non-typed declaration (structured ones need whole elements).
      bool Untyped = Kind != 2 && Binding.Kind != 2;
      // Stock WARP's typed UAV accesses (atomics included) index the bound
      // view in 4-byte elements whatever its kind, so a typed UAV
      // declaration over a raw or structured view reads it as 32-bit
      // elements of the declared component type.
      bool TypedOverUntyped =
          Binding.Namespace == 2 && Kind != 2 && Binding.Kind == 2;
      Valid = (TypedOverUntyped
                   ? Binding.ComponentType >= 1 && Binding.ComponentType <= 3
               : Untyped ? Binding.Kind == 0 ||
                               (Binding.StructuredStride &&
                                Slot->ByteSize % Binding.StructuredStride == 0)
                         : Kind == Binding.Kind) &&
              (Kind != 2 || Binding.Namespace == 2 ||
               viewComponentTypeMatches(Binding.ComponentType, Slot->Format));
    }
    // Stock WARP's typed UAV loads and stores pass raw 32-bit values through
    // the view format, ignoring the declared return type.
    if (Valid && Binding.TableDescriptor && !HeapEntry && Class == 1)
      Valid = imageKindMatches(Binding.ImageKind, *Slot) &&
              (Slot->Feedback ? Binding.ComponentType == 0
               : Slot->Namespace == 2
                   ? Binding.ComponentType != 0
                   : viewComponentTypeMatches(Binding.ComponentType,
                                              Slot->Namespace == 2
                                                  ? Slot->UAVImageView.Format
                                                  : Slot->ImageView.Format));
    if (Valid && Binding.TableDescriptor && !HeapEntry && Class == 2)
      Valid = Binding.SamplerMode <= 1 &&
              Binding.SamplerMode ==
                  ((Slot->Sampler.Filter & 0x180) == 0x80 ? 1u : 0u);
    if (Class == 2) {
      UINT Index = Prepared.Dispatch.SamplerCount++;
      auto &Sampler = Prepared.Samplers[Index];
      if (Valid)
        Sampler = Slot->Sampler;
      else
        Prepared.DescriptorErrors[2][Index] = E_INVALIDARG;
      Sampler.Space = Binding.Space;
      Sampler.Register = Register;
      Sampler.DescriptorHeapEntry = HeapEntry;
      continue;
    }
    if (Class == 1) {
      UINT Index = Prepared.Dispatch.ImageCount++;
      auto &Image = Prepared.Images[Index];
      Image.Namespace = Namespace;
      Image.Space = Binding.Space;
      Image.Register = Register;
      Image.DescriptorHeapEntry = HeapEntry;
      if (!Valid) {
        Prepared.DescriptorErrors[1][Index] = E_INVALIDARG;
        continue;
      }
      Prepared.ImageResources[Index] = Slot->Namespace == 2
                                           ? Slot->UAVImageView.hDrvResource
                                           : Slot->ImageView.hDrvResource;
      HRESULT Result = Slot->Namespace == 2
                           ? Buffers.imageView(Slot->UAVImageView, Image,
                                               Prepared.ImageLayouts[Index])
                           : Buffers.imageView(Slot->ImageView, Image,
                                               Prepared.ImageLayouts[Index]);
      // Like a released CBV below, a view whose resource has since been
      // destroyed (or is being torn down) only matters if the shader
      // accesses it.
      if (FAILED(Result) && Result != E_INVALIDARG)
        return Result;
      if (FAILED(Result)) {
        Image = {};
        Prepared.ImageResources[Index] = {};
        Prepared.DescriptorErrors[1][Index] = E_INVALIDARG;
      }
      Image.Namespace = Namespace;
      Image.Space = Binding.Space;
      Image.Register = Register;
      Image.DescriptorHeapEntry = HeapEntry;
      continue;
    }
    UINT BufferIndex = Prepared.Dispatch.BufferCount++;
    auto &Buffer = Prepared.Buffers[BufferIndex];
    auto &Span = Prepared.BufferAccess[BufferIndex];
    Span = {};
    Span.UnorderedAccess = Namespace == 2;
    Buffer = {};
    Buffer.Namespace = Namespace;
    Buffer.Space = Binding.Space;
    Buffer.Register = Register;
    Buffer.DescriptorHeapEntry = HeapEntry;
    if (!Valid) {
      Prepared.DescriptorErrors[0][BufferIndex] = E_INVALIDARG;
      continue;
    }
    if (Binding.ConstantCount) {
      Span.InlineConstants = true;
      Buffer.Data =
          Binding.ConstantData
              ? const_cast<UINT *>(Binding.ConstantData)
              : Prepared.RootConstants.data() + Binding.ConstantOffset;
      Buffer.SizeInBytes = UINT64(Binding.ConstantCount) * sizeof(UINT);
      continue;
    }
    if (Slot) {
      Buffer.Kind = Slot->Format != DXGI_FORMAT_UNKNOWN ? 2
                    : Slot->Stride                      ? 1
                                                        : 0;
      Buffer.Stride = Slot->Stride;
      if (Binding.TableDescriptor && !HeapEntry && Buffer.Kind != 2) {
        Buffer.Kind = Binding.Kind;
        Buffer.Stride = Binding.Kind == 1 ? Binding.StructuredStride : 0;
      }
      Buffer.Format = Slot->Format;
      if (Binding.TableDescriptor && !HeapEntry && Buffer.Kind == 2 &&
          Buffer.Format == DXGI_FORMAT_UNKNOWN)
        Buffer.Format = Binding.ComponentType == 2   ? DXGI_FORMAT_R32_UINT
                        : Binding.ComponentType == 3 ? DXGI_FORMAT_R32_SINT
                                                     : DXGI_FORMAT_R32_FLOAT;
      Buffer.Shader4ComponentMapping = Slot->Shader4ComponentMapping;
      if (Slot->Namespace == 3) {
        if (!Slot->Address)
          continue;
        UINT64 Extent = 0;
        HRESULT Result = Buffers.address(Slot->Address, Buffer.Data, Extent);
        // Like stock WARP, a CBV whose buffer has since been released only
        // matters if the shader reads it, so defer the failure to access.
        if (FAILED(Result) || Slot->ByteSize > Extent) {
          Buffer.Data = nullptr;
          Prepared.DescriptorErrors[0][BufferIndex] = E_INVALIDARG;
          continue;
        }
        Span.Address = Slot->Address;
      } else {
        if (!Slot->Resource.pDrvPrivate)
          continue;
        HRESULT Result =
            Buffers.range(Slot->Resource, Slot->ByteOffset, Slot->ByteSize,
                          Buffer.Data, Slot->Namespace == 2);
        if (Result == E_INVALIDARG) {
          Buffer.Data = nullptr;
          Prepared.DescriptorErrors[0][BufferIndex] = E_INVALIDARG;
          continue;
        }
        if (FAILED(Result))
          return Result;
        Span.Resource = Slot->Resource;
        Span.Offset = Slot->ByteOffset;
        Buffers.bufferResidency(Slot->Resource, Slot->ByteOffset,
                                Buffer.Residency);
      }
      Buffer.SizeInBytes = Slot->ByteSize;
      if (Slot->CounterResource.pDrvPrivate && Buffer.Kind != 2) {
        HRESULT Result =
            Buffers.range(Slot->CounterResource, Slot->CounterOffset,
                          sizeof(UINT), Buffer.CounterData, true);
        if (FAILED(Result))
          return Result;
        Buffer.CounterSizeInBytes = sizeof(UINT);
        Span.CounterResource = Slot->CounterResource;
        Span.CounterOffset = Slot->CounterOffset;
      }
      continue;
    }
    UINT64 Address = Binding.Address;
    if (Binding.IndirectAddress) {
      if (!Arguments)
        return E_INVALIDARG;
      std::memcpy(&Address, Arguments + Binding.IndirectOffset,
                  sizeof(Address));
    }
    HRESULT Result = validateRootAddress(
        *Command, Buffer.Namespace, Buffer.Space, Buffer.Register, Address);
    if (SUCCEEDED(Result))
      Result = Buffers.address(Address, Buffer.Data, Buffer.SizeInBytes,
                               Buffer.Namespace == 2);
    // Like an invalid descriptor, an invalid root address only matters if
    // the shader accesses it.
    if (Result == E_INVALIDARG) {
      Buffer.Data = nullptr;
      Buffer.SizeInBytes = 0;
      Prepared.DescriptorErrors[0][BufferIndex] = E_INVALIDARG;
      RootAddressErrors = true;
      continue;
    }
    if (FAILED(Result))
      return Result;
    Span.Address = Address;
  }
  if (RootAddressErrors) {
    Prepared.Dispatch.ValidateDescriptorBinding =
        DispatchBindings::validateDescriptorBinding;
    Prepared.Dispatch.DescriptorBindingContext = &Prepared;
  }
  for (UINT I = 0; I < Command->StaticSamplerCount; ++I)
    Prepared.Samplers[Prepared.Dispatch.SamplerCount++] =
        Command->StaticSamplers[I];
  return S_OK;
}

// Stock's sampler feedback transcode tasks over one subresource. Accesses
// outside the storage that remains past each subresource are skipped.
HRESULT executeFeedbackTranscode(feme::probe::WarpBufferAccess &Access,
                                 const RecordedCommand &Command) {
  void *Destination = nullptr, *Source = nullptr;
  HRESULT Result = Access.resourceRange(
      Command.Destination.BaseAddress.UMD.hResource,
      Command.Destination.BaseAddress.UMD.Offset, Command.Bytes, Destination,
      true, D3D12DDI_RESOURCE_STATE_RESOLVE_DEST);
  if (SUCCEEDED(Result))
    Result = Access.resourceRange(Command.Source.BaseAddress.UMD.hResource,
                                  Command.Source.BaseAddress.UMD.Offset,
                                  Command.SourceBytes, Source, true,
                                  D3D12DDI_RESOURCE_STATE_RESOLVE_SOURCE);
  if (FAILED(Result))
    return Result;
  const auto &F = Command.Feedback;
  auto *MapBase = static_cast<unsigned char *>(F.Encode ? Destination : Source);
  auto *DecodedBase =
      static_cast<unsigned char *>(F.Encode ? Source : Destination);
  UINT64 MapBytes = F.Encode ? Command.Bytes : Command.SourceBytes;
  UINT64 DecodedBytes = F.Encode ? Command.SourceBytes : Command.Bytes;
  auto MapAt = [&](UINT64 X, UINT64 Y) -> std::uint32_t * {
    UINT64 Offset = Y * F.MapPitch + X * 4;
    return Offset + 4 <= MapBytes
               ? reinterpret_cast<std::uint32_t *>(MapBase + Offset)
               : nullptr;
  };
  auto DecodedAt = [&](UINT64 X, UINT64 Y) -> unsigned char * {
    UINT64 Offset =
        F.DecodedBuffer ? Y * F.MapWidth + X : Y * F.DecodedPitch + X;
    return Offset < DecodedBytes ? DecodedBase + Offset : nullptr;
  };
  const UINT Left = UINT(F.Rect.left), Top = UINT(F.Rect.top);
  const UINT Right = UINT(F.Rect.right), Bottom = UINT(F.Rect.bottom);
  if (F.MinMip) {
    for (UINT64 Y = Top, DY = F.DstY; Y < Bottom; ++Y, ++DY)
      for (UINT64 X = Left, DX = F.DstX; X < Right; ++X, ++DX) {
        if (F.Encode) {
          auto *To = MapAt(DX, DY);
          auto *From = DecodedAt(X, Y);
          if (To)
            *To = !From || *From == 0xff ? 0 : 1u << (*From & 31);
        } else {
          auto *To = DecodedAt(DX, DY);
          auto *From = MapAt(X, Y);
          std::uint32_t Mask = From ? *From : 0;
          unsigned long Bit = 0;
          if (To)
            *To = Mask && _BitScanForward(&Bit, Mask)
                      ? static_cast<unsigned char>(Bit)
                      : 0xff;
        }
      }
    return S_OK;
  }
  const std::uint32_t Bit = 1u << (F.Mip & 31);
  if (!F.Encode) {
    float ScaleX = float(F.MapWidth) / float(F.DecodedWidth);
    float ScaleY = float(F.MapHeight) / float(F.DecodedHeight);
    UINT64 DstBottom = UINT64(Bottom - Top) + F.DstY;
    UINT64 DstRight = UINT64(Right - Left) + F.DstX;
    for (UINT64 DY = F.DstY; DY < DstBottom; ++DY) {
      UINT64 SrcTop = Top + UINT64(float(DY) * ScaleY);
      UINT64 SrcBottom = Top + UINT64(std::ceil(float(DY + 1) * ScaleY));
      for (UINT64 DX = F.DstX; DX < DstRight; ++DX) {
        UINT64 SrcLeft = Left + UINT64(float(DX) * ScaleX);
        UINT64 SrcRight = Left + UINT64(std::ceil(float(DX + 1) * ScaleX));
        bool Used = false;
        for (UINT64 Y = SrcTop; Y < SrcBottom && !Used; ++Y)
          for (UINT64 X = SrcLeft; X < SrcRight && !Used; ++X) {
            auto *From = MapAt(X, Y);
            Used = From && (*From & Bit);
          }
        if (auto *To = DecodedAt(DX, DY))
          *To = Used ? 0xff : 0;
      }
    }
    return S_OK;
  }
  float ScaleX = float(F.MapWidth) / float(F.DecodedWidth);
  float ScaleY = float(F.MapHeight) / float(F.DecodedHeight);
  for (UINT64 Y = Top; Y < Bottom; ++Y) {
    UINT64 DstTop = F.DstY + UINT64(float(Y) * ScaleY);
    UINT64 DstBottom = F.DstY + UINT64(std::ceil(float(Y + 1) * ScaleY));
    for (UINT64 X = Left; X < Right; ++X) {
      auto *From = DecodedAt(X, Y);
      bool Used = From && *From;
      UINT64 DstLeft = F.DstX + UINT64(float(X) * ScaleX);
      UINT64 DstRight = F.DstX + UINT64(std::ceil(float(X + 1) * ScaleX));
      for (UINT64 DY = DstTop; DY < DstBottom; ++DY)
        for (UINT64 DX = DstLeft; DX < DstRight; ++DX)
          if (auto *To = MapAt(DX, DY))
            *To = (*To & ~Bit) | (Used ? Bit : 0);
    }
  }
  return S_OK;
}

HRESULT executeUAVClear(feme::probe::WarpBufferAccess &Access,
                        const UAVClear &Clear) {
  if (Clear.BufferSize) {
    void *Data = nullptr;
    HRESULT Result = Access.range(Clear.View.hDrvResource, Clear.BufferOffset,
                                  Clear.BufferSize, Data, true, true,
                                  D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS);
    if (FAILED(Result))
      return Result;
    UINT64 Width = Clear.BufferSize / Clear.ElementSize;
    auto Fill = [&](UINT64 Left, UINT64 Right) {
      for (UINT64 I = Left; I < Right; ++I)
        std::memcpy(static_cast<unsigned char *>(Data) + I * Clear.ElementSize,
                    Clear.Value.data(), Clear.ElementSize);
    };
    if (!Clear.Rects.size()) {
      Fill(0, Width);
    } else {
      for (size_t I = 0; I < Clear.Rects.size(); ++I) {
        const auto &Rect = Clear.Rects[I];
        if (Rect.top <= 0 && Rect.bottom > 0 && Rect.right > 0)
          Fill(std::max(0L, Rect.left), std::min<UINT64>(Width, Rect.right));
      }
    }
    return S_OK;
  }
  FeMeWarpImageBinding Image;
  std::array<FeMeWarpImageMipLayout, FeMeWarpMaxImageMipLevels> Layouts{};
  HRESULT Result = Access.imageView(Clear.View, Image, Layouts);
  if (FAILED(Result))
    return Result;
  const auto &Layout = Layouts[0];
  const bool Volume = Clear.View.ResourceDimension == D3D12DDI_RD_TEXTURE3D;
  UINT FirstSlice = Volume ? Image.FirstDepthSlice : 0;
  UINT Slices =
      Volume ? (Clear.View.Tex3D.WSize == UINT_MAX ? Image.Depth - FirstSlice
                                                   : Clear.View.Tex3D.WSize)
             : Image.ArrayLayers;
  UINT64 Offset = Layout.Offset + FirstSlice * Layout.SlicePitch;
  UINT64 Size = (Slices - 1) * Layout.SlicePitch +
                (Image.Height - 1) * Layout.RowPitch +
                UINT64(Image.Width) * Clear.ElementSize;
  void *Data = nullptr;
  Result = Access.resourceRange(Clear.View.hDrvResource, Offset, Size, Data,
                                true, D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS);
  if (FAILED(Result))
    return Result;
  auto ClearRect = [&](const D3D12DDI_RECT &Rect) {
    LONG Left = std::max(0L, Rect.left), Top = std::max(0L, Rect.top);
    LONG Right = std::min<LONG>(Image.Width, Rect.right);
    LONG Bottom = std::min<LONG>(Image.Height, Rect.bottom);
    if (Left >= Right || Top >= Bottom)
      return;
    for (UINT Layer = 0; Layer < Slices; ++Layer)
      for (LONG Y = Top; Y < Bottom; ++Y) {
        auto *Row = static_cast<unsigned char *>(Data) +
                    Layer * Layout.SlicePitch + Y * Layout.RowPitch;
        for (LONG X = Left; X < Right; ++X)
          std::memcpy(Row + X * Clear.ElementSize, Clear.Value.data(),
                      Clear.ElementSize);
      }
  };
  if (Clear.Rects.size())
    for (size_t I = 0; I < Clear.Rects.size(); ++I)
      ClearRect(Clear.Rects[I]);
  else
    ClearRect({0, 0, static_cast<LONG>(Image.Width),
               static_cast<LONG>(Image.Height)});
  return S_OK;
}

// Resolve the bound render-target subresource for a data access.
HRESULT targetStorage(feme::probe::WarpBufferAccess &Access,
                      const RenderTargetBinding &Target, void *&Data) {
  return Access.resourceRange(Target.Resource, Target.Offset,
                              UINT64(Target.RowPitch) * Target.Height, Data,
                              true, D3D12DDI_RESOURCE_STATE_RENDER_TARGET);
}

HRESULT clearTargetSlice(feme::probe::WarpBufferAccess &Access,
                         const GraphicsCommand &Clear,
                         const RenderTargetBinding &Target) {
  void *Data = nullptr;
  HRESULT Result = targetStorage(Access, Target, Data);
  if (FAILED(Result))
    return Result;
  auto ClearRect = [&](const D3D12DDI_RECT &Rect) {
    LONG Left = std::max(0L, Rect.left), Top = std::max(0L, Rect.top);
    LONG Right = std::min<LONG>(Target.Width, Rect.right);
    LONG Bottom = std::min<LONG>(Target.Height, Rect.bottom);
    for (LONG Y = Top; Y < Bottom; ++Y) {
      auto *Row = static_cast<unsigned char *>(Data) + Y * Target.RowPitch;
      // Samples interleave within each texel.
      for (LONG X = Left * Target.Samples; X < Right * LONG(Target.Samples);
           ++X)
        std::memcpy(Row + X * Clear.ElementSize, Clear.Value.data(),
                    Clear.ElementSize);
    }
  };
  if (Clear.Rects.size())
    for (size_t I = 0; I < Clear.Rects.size(); ++I)
      ClearRect(Clear.Rects[I]);
  else
    ClearRect({0, 0, static_cast<LONG>(Target.Width),
               static_cast<LONG>(Target.Height)});
  return S_OK;
}

// Clear every slice a render-target view names.
HRESULT executeTargetClear(feme::probe::WarpBufferAccess &Access,
                           const GraphicsCommand &Clear) {
  const auto &View = Clear.Bindings.Targets[0];
  D3D12DDIARG_CREATERESOURCE_0003 Resource{};
  if (View.Slices > 1 && !View.SlicePitch)
    if (HRESULT Result = Access.description(View.Resource, Resource);
        FAILED(Result))
      return Result;
  for (UINT Slice = 0; Slice != View.Slices; ++Slice) {
    RenderTargetBinding Target = View;
    if (Slice && View.SlicePitch) {
      Target.Offset += UINT64(Slice) * View.SlicePitch;
    } else if (Slice) {
      D3D12DDI_SUBRESOURCE_INFO Info{};
      HRESULT Result = Access.subresource(
          Target.Resource,
          Target.Mip + (Target.FirstSlice + Slice) * Resource.MipLevels +
              Target.Plane * Resource.MipLevels * Resource.DepthOrArraySize,
          Info);
      if (FAILED(Result))
        return Result;
      Target.Offset = Info.Offset;
    }
    if (HRESULT Result = clearTargetSlice(Access, Clear, Target);
        FAILED(Result))
      return Result;
  }
  return S_OK;
}

// Resolve the bound depth-stencil subresource for a data access. Draws through
// a view that is read-only for every plane it holds only read it.
HRESULT depthStorage(feme::probe::WarpBufferAccess &Access,
                     const RenderTargetBinding &Target, bool Write,
                     void *&Data) {
  UINT Planes = Target.Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                        Target.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT
                    ? 3
                    : 1;
  bool ReadOnly = !Write && (Target.ReadOnly & Planes) == Planes;
  return Access.resourceRange(Target.Resource, Target.Offset,
                              UINT64(Target.RowPitch) * Target.Height, Data,
                              true,
                              ReadOnly ? D3D12DDI_RESOURCE_STATE_DEPTH_READ
                                       : D3D12DDI_RESOURCE_STATE_DEPTH_WRITE);
}

// Depth-stencil clears quantize like rasterized depth and keep the other
// plane of interleaved formats.
HRESULT clearDepthSlice(feme::probe::WarpBufferAccess &Access,
                        const GraphicsCommand &Clear,
                        const RenderTargetBinding &Target) {
  void *Data = nullptr;
  HRESULT Result = depthStorage(Access, Target, true, Data);
  if (FAILED(Result))
    return Result;
  float Depth = 0;
  std::memcpy(&Depth, Clear.Value.data(), sizeof(Depth));
  Depth = std::clamp(Depth, 0.0f, 1.0f);
  std::uint8_t Stencil = Clear.Value[sizeof(Depth)];
  bool ClearDepth = Clear.ClearFlags & 1, ClearStencil = Clear.ClearFlags & 2;
  UINT Texel = depthStencilTexelSize(Target.Format);
  auto ClearTexel = [&](unsigned char *Out) {
    switch (Target.Format) {
    case DXGI_FORMAT_D16_UNORM: {
      auto Value = static_cast<std::uint16_t>(std::nearbyint(Depth * 65535.0f));
      std::memcpy(Out, &Value, sizeof(Value));
      break;
    }
    case DXGI_FORMAT_D24_UNORM_S8_UINT: {
      std::uint32_t Word = 0;
      std::memcpy(&Word, Out, sizeof(Word));
      if (ClearDepth)
        Word = (Word & 0xff000000u) |
               static_cast<std::uint32_t>(std::nearbyint(Depth * 16777215.0f));
      if (ClearStencil)
        Word = (Word & 0x00ffffffu) | (std::uint32_t(Stencil) << 24);
      std::memcpy(Out, &Word, sizeof(Word));
      break;
    }
    default:
      if (ClearDepth)
        std::memcpy(Out, &Depth, sizeof(Depth));
      if (ClearStencil)
        Out[4] = Stencil;
      break;
    }
  };
  auto ClearRect = [&](const D3D12DDI_RECT &Rect) {
    LONG Left = std::max(0L, Rect.left), Top = std::max(0L, Rect.top);
    LONG Right = std::min<LONG>(Target.Width, Rect.right);
    LONG Bottom = std::min<LONG>(Target.Height, Rect.bottom);
    for (LONG Y = Top; Y < Bottom; ++Y) {
      auto *Row = static_cast<unsigned char *>(Data) + Y * Target.RowPitch;
      for (LONG X = Left * Target.Samples; X < Right * LONG(Target.Samples);
           ++X)
        ClearTexel(Row + X * Texel);
    }
  };
  if (Clear.Rects.size())
    for (size_t I = 0; I < Clear.Rects.size(); ++I)
      ClearRect(Clear.Rects[I]);
  else
    ClearRect({0, 0, static_cast<LONG>(Target.Width),
               static_cast<LONG>(Target.Height)});
  return S_OK;
}

// Clear every array slice a depth-stencil view names.
HRESULT executeDepthClear(feme::probe::WarpBufferAccess &Access,
                          const GraphicsCommand &Clear) {
  D3D12DDIARG_CREATERESOURCE_0003 Resource{};
  if (Clear.Bindings.Depth.Slices > 1)
    if (HRESULT Result =
            Access.description(Clear.Bindings.Depth.Resource, Resource);
        FAILED(Result))
      return Result;
  for (UINT Slice = 0; Slice != Clear.Bindings.Depth.Slices; ++Slice) {
    RenderTargetBinding Target = Clear.Bindings.Depth;
    if (Slice) {
      D3D12DDI_SUBRESOURCE_INFO Info{};
      HRESULT Result = Access.subresource(
          Target.Resource,
          Target.Mip + (Target.FirstSlice + Slice) * Resource.MipLevels, Info);
      if (FAILED(Result))
        return Result;
      Target.Offset = Info.Offset;
    }
    if (HRESULT Result = clearDepthSlice(Access, Clear, Target); FAILED(Result))
      return Result;
  }
  return S_OK;
}

// Borrow a GPU-VA range clipped to its live buffer, as fetched by the input
// assembler. Out-of-range fetches read zero in the executor.
HRESULT vertexInputRange(feme::probe::WarpBufferAccess &Access, UINT64 Address,
                         UINT64 ViewSize, D3D12DDI_RESOURCE_STATES Usage,
                         const void *&Data, UINT64 &Size) {
  Data = nullptr;
  Size = 0;
  if (!Address || !ViewSize)
    return S_OK;
  void *Mapped = nullptr;
  UINT64 Extent = 0;
  HRESULT Result = Access.address(Address, Mapped, Extent);
  if (FAILED(Result))
    return Result;
  Size = std::min(Extent, ViewSize);
  Result = Access.address(Address, Mapped, Extent, false, Size, Usage);
  Data = Mapped;
  return Result;
}

// Apply an indirect command's root constants; incrementing constants take
// the command's index within its ExecuteIndirect call.
void applyIndirectConstants(std::uint32_t *RootConstants,
                            const IndirectDispatchLayout &Layout,
                            const char *Argument, UINT CommandIndex) {
  for (UINT J = 0; J < Layout.ConstantArgumentCount; ++J) {
    const auto &Constant = Layout.Constants[J];
    if (Constant.Incrementing)
      RootConstants[Constant.ConstantOffset] = CommandIndex;
    else
      std::memcpy(RootConstants + Constant.ConstantOffset,
                  Argument + Constant.SourceOffset,
                  UINT64(Constant.ConstantCount) * sizeof(UINT));
  }
}

// The executor writes tightly pitched, consecutive slices; rows padded to
// the 4-byte texture alignment and array slices in separate subresources
// draw through a tight copy that writeBack returns to them.
struct StagedTargets {
  struct Target {
    std::vector<unsigned char *> Slices;
    std::vector<unsigned char> Tight;
    UINT RowPitch = 0, RowBytes = 0, Height = 0;
  };
  std::array<Target, FeMeWarpMaxRenderTargets> Targets;

  void writeBack() const {
    for (const auto &Stage : Targets) {
      size_t SliceBytes = size_t(Stage.RowBytes) * Stage.Height;
      for (size_t Slice = 0; Slice < Stage.Slices.size(); ++Slice)
        for (UINT Y = 0; Y < Stage.Height; ++Y)
          std::memcpy(Stage.Slices[Slice] + size_t(Y) * Stage.RowPitch,
                      Stage.Tight.data() + Slice * SliceBytes +
                          size_t(Y) * Stage.RowBytes,
                      Stage.RowBytes);
    }
  }
};

// The render state of a draw or of a work graph's mesh node launches:
// viewports, scissors, render and depth-stencil targets, the output-merger
// and rasterizer values the list sets, and the pipeline statistics.
HRESULT drawTargets(CommandQueue *Queue, feme::probe::WarpBufferAccess &Access,
                    const GraphicsBindings &Bindings, FeMeWarpDrawDesc &Desc,
                    StagedTargets &Staged) {
  // Drawing with no viewport rasterizes nothing. Without render targets or
  // a depth-stencil target, the runtime still runs a target-less pipeline's
  // pixel shader for its UAV writes.
  bool HasDepth =
      Bindings.HasDepth && Bindings.Depth.Resource.pDrvPrivate != nullptr;
  Desc.ViewportCount = Bindings.ViewportCount;
  for (UINT I = 0; I < Bindings.ViewportCount; ++I) {
    const auto &Viewport = Bindings.Viewports[I];
    Desc.Viewports[I][0] = Viewport.TopLeftX;
    Desc.Viewports[I][1] = Viewport.TopLeftY;
    Desc.Viewports[I][2] = Viewport.Width;
    Desc.Viewports[I][3] = Viewport.Height;
    Desc.Viewports[I][4] = Viewport.MinDepth;
    Desc.Viewports[I][5] = Viewport.MaxDepth;
  }
  // The scissor test is always enabled in D3D12; an unset scissor is empty.
  Desc.ScissorCount = Bindings.ScissorCount;
  for (UINT I = 0; I < Bindings.ScissorCount; ++I) {
    const auto &Scissor = Bindings.Scissors[I];
    Desc.Scissors[I][0] = Scissor.left;
    Desc.Scissors[I][1] = Scissor.top;
    Desc.Scissors[I][2] = Scissor.right;
    Desc.Scissors[I][3] = Scissor.bottom;
  }
  HRESULT Result = S_OK;
  for (UINT I = 0; I < Bindings.TargetCount; ++I) {
    const auto &Target = Bindings.Targets[I];
    if (!Target.Resource.pDrvPrivate)
      continue;
    void *Data = nullptr;
    Result = targetStorage(Access, Target, Data);
    if (FAILED(Result))
      return Result;
    UINT RowBytes =
        Target.Width * warpTextureElementSize(Target.Format) * Target.Samples;
    UINT SliceCount = std::max(Target.Slices, 1u);
    if (Target.RowPitch != RowBytes || SliceCount > 1) {
      auto &Stage = Staged.Targets[I];
      Stage.RowPitch = Target.RowPitch;
      Stage.RowBytes = RowBytes;
      Stage.Height = Target.Height;
      Stage.Slices.push_back(static_cast<unsigned char *>(Data));
      D3D12DDIARG_CREATERESOURCE_0003 Resource{};
      if (SliceCount > 1 && !Target.SlicePitch) {
        Result = Access.description(Target.Resource, Resource);
        if (FAILED(Result))
          return Result;
      }
      for (UINT Slice = 1; Slice < SliceCount; ++Slice) {
        RenderTargetBinding Layer = Target;
        if (Target.SlicePitch) {
          Layer.Offset += UINT64(Slice) * Target.SlicePitch;
        } else {
          D3D12DDI_SUBRESOURCE_INFO Info{};
          Result = Access.subresource(
              Target.Resource,
              Target.Mip + (Target.FirstSlice + Slice) * Resource.MipLevels +
                  Target.Plane * Resource.MipLevels * Resource.DepthOrArraySize,
              Info);
          if (FAILED(Result))
            return Result;
          Layer.Offset = Info.Offset;
        }
        void *SliceData = nullptr;
        Result = targetStorage(Access, Layer, SliceData);
        if (FAILED(Result))
          return Result;
        Stage.Slices.push_back(static_cast<unsigned char *>(SliceData));
      }
      size_t SliceBytes = size_t(RowBytes) * Target.Height;
      Stage.Tight.resize(SliceBytes * SliceCount);
      for (UINT Slice = 0; Slice < SliceCount; ++Slice)
        for (UINT Y = 0; Y < Target.Height; ++Y)
          std::memcpy(
              Stage.Tight.data() + Slice * SliceBytes + size_t(Y) * RowBytes,
              Stage.Slices[Slice] + size_t(Y) * Target.RowPitch, RowBytes);
      Data = Stage.Tight.data();
    }
    auto &View = Desc.RenderTargets[I];
    View.Data = Data;
    View.SizeInBytes = UINT64(RowBytes) * Target.Height * SliceCount;
    View.Format = Target.Format;
    View.Width = Target.Width;
    View.Height = Target.Height;
    View.RowPitch = RowBytes;
    View.ArraySize = SliceCount;
    View.SampleCount = Target.Samples;
  }
  std::copy(Bindings.BlendFactor.begin(), Bindings.BlendFactor.end(),
            Desc.BlendFactor);
  if (HasDepth) {
    const auto &Depth = Bindings.Depth;
    void *Data = nullptr;
    Result = depthStorage(Access, Depth, false, Data);
    if (FAILED(Result))
      return Result;
    Desc.DepthStencil = Data;
    Desc.DepthStencilSizeInBytes = UINT64(Depth.RowPitch) * Depth.Height;
    Desc.DepthStencilFormat = Depth.Format;
    Desc.DepthStencilWidth = Depth.Width;
    Desc.DepthStencilHeight = Depth.Height;
    Desc.DepthStencilRowPitch = Depth.RowPitch;
    Desc.DepthStencilReadOnly = Depth.ReadOnly;
    Desc.StencilRef = Bindings.StencilRef;
    Desc.BackStencilRef = Bindings.BackStencilRef;
    Desc.DepthStencilSampleCount = Depth.Samples;
    Desc.DepthBounds[0] = Bindings.DepthBounds[0];
    Desc.DepthBounds[1] = Bindings.DepthBounds[1];
  }
  Desc.ViewInstanceMask = Queue->ViewInstanceMask;
  Desc.ShadingRate = Bindings.ShadingRate;
  Desc.SamplePositionCount = Bindings.SamplePositionCount;
  Desc.SamplePositionPixels = Bindings.SamplePositionPixels;
  std::memcpy(Desc.SamplePositions, Bindings.SamplePositions,
              sizeof(Desc.SamplePositions));
  if (Queue->ActiveGraphicsQueries)
    Desc.Statistics = &Queue->GraphicsStatistics;
  return S_OK;
}

HRESULT executeDraw(CommandQueue *Queue, feme::probe::WarpBufferAccess &Access,
                    const RecordedCommand &Command,
                    const char *Argument = nullptr, UINT CommandIndex = 0) {
  const auto &Draw = *Command.Graphics;
  const auto &Layout = Command.IndirectLayout;
  UINT MeshGroups[3] = {Draw.MeshGroups[0], Draw.MeshGroups[1],
                        Draw.MeshGroups[2]};
  // Indirect commands patch the recorded views and draw parameters.
  std::optional<GraphicsBindings> Patched;
  UINT DrawArguments[5] = {Draw.CountPerInstance, Draw.InstanceCount,
                           Draw.StartVertexOrIndex, UINT(Draw.BaseVertex),
                           Draw.StartInstance};
  if (Argument) {
    Patched.emplace(Draw.Bindings);
    for (UINT I = 0; I < Layout.VertexBufferArgumentCount; ++I)
      std::memcpy(&Patched->VertexBuffers[Layout.VertexBuffers[I].Slot],
                  Argument + Layout.VertexBuffers[I].SourceOffset,
                  sizeof(D3D12DDI_VERTEX_BUFFER_VIEW));
    if (Layout.HasIndexBuffer)
      std::memcpy(&Patched->IndexBuffer, Argument + Layout.IndexBufferOffset,
                  sizeof(D3D12DDI_INDEX_BUFFER_VIEW));
    if (Draw.Mesh) {
      // Stock skips a mesh command with any empty dimension.
      std::memcpy(MeshGroups, Argument + Layout.DispatchOffset,
                  sizeof(MeshGroups));
      if (!MeshGroups[0] || !MeshGroups[1] || !MeshGroups[2])
        return S_OK;
    } else if (Draw.Indexed) {
      std::memcpy(DrawArguments, Argument + Layout.DispatchOffset,
                  5 * sizeof(UINT));
    } else {
      std::memcpy(DrawArguments, Argument + Layout.DispatchOffset,
                  2 * sizeof(UINT));
      std::memcpy(DrawArguments + 2, Argument + Layout.DispatchOffset + 8,
                  sizeof(UINT));
      DrawArguments[3] = 0;
      std::memcpy(DrawArguments + 4, Argument + Layout.DispatchOffset + 12,
                  sizeof(UINT));
    }
    // Empty commands are skipped, as are index views without an index
    // format, which no direct draw can bind.
    if (!Draw.Mesh && (!DrawArguments[0] || !DrawArguments[1]))
      return S_OK;
    if (Draw.Indexed && Patched->IndexBuffer.BufferLocation &&
        Patched->IndexBuffer.Format != DXGI_FORMAT_R16_UINT &&
        Patched->IndexBuffer.Format != DXGI_FORMAT_R32_UINT)
      return S_OK;
  }
  const auto &Bindings = Patched ? *Patched : Draw.Bindings;
  // Drawing with no viewport rasterizes nothing, but stock still assembles,
  // shades and clips the primitives and streams them out.
  FeMeWarpDrawDesc Desc;
  std::array<FeMeWarpVertexBufferView, FeMeWarpMaxVertexBuffers> Views{};
  // A mesh draw reads no vertex buffers.
  for (UINT I = 0; I < (Draw.Mesh ? 0u : FeMeWarpMaxVertexBuffers); ++I) {
    const auto &View = Bindings.VertexBuffers[I];
    UINT64 Size = 0;
    HRESULT Result =
        vertexInputRange(Access, View.BufferLocation, View.SizeInBytes,
                         D3D12DDI_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                         Views[I].Data, Size);
    if (FAILED(Result))
      return Result;
    Views[I].SizeInBytes = Size;
    Views[I].Stride = View.StrideInBytes;
  }
  Desc.Topology = Bindings.Topology;
  Desc.VertexBufferCount = FeMeWarpMaxVertexBuffers;
  Desc.VertexBuffers = Views.data();
  if (Draw.Indexed) {
    HRESULT Result = vertexInputRange(
        Access, Bindings.IndexBuffer.BufferLocation,
        Bindings.IndexBuffer.SizeInBytes, D3D12DDI_RESOURCE_STATE_INDEX_BUFFER,
        Desc.IndexData, Desc.IndexSizeInBytes);
    if (FAILED(Result))
      return Result;
    Desc.IndexFormat = Bindings.IndexBuffer.Format;
  }
  StagedTargets Staged;
  HRESULT Result = drawTargets(Queue, Access, Bindings, Desc, Staged);
  if (FAILED(Result))
    return Result;
  Desc.OverrideDepthBias = 1;
  std::copy(std::begin(Bindings.DepthBias), std::end(Bindings.DepthBias),
            Desc.DepthBias);
  Desc.StripCut = Bindings.StripCut;
  Desc.Indexed = Draw.Indexed;
  Desc.CountPerInstance = DrawArguments[0];
  Desc.InstanceCount = DrawArguments[1];
  Desc.StartVertexOrIndex = DrawArguments[2];
  Desc.BaseVertex = INT(DrawArguments[3]);
  Desc.StartInstance = DrawArguments[4];
  if (Draw.StreamOutput) {
    // Stream output writes from the current BufferFilledSize offset, which
    // the runtime reads and updates through the counter address.
    for (UINT I = 0; I < 4; ++I) {
      const auto &View = Bindings.StreamOutput[I];
      if (!View.BufferLocation)
        continue;
      auto &Target = Desc.StreamOutputTargets[I];
      void *Data = nullptr;
      UINT64 Extent = 0;
      if (View.SizeInBytes) {
        Result = Access.address(View.BufferLocation, Data, Extent, false,
                                View.SizeInBytes,
                                D3D12DDI_RESOURCE_STATE_STREAM_OUT);
        if (FAILED(Result))
          return Result;
      }
      // Stock dereferences a null filled-size location; FeMe appends from
      // offset 0 and reports no filled size instead.
      void *Filled = nullptr;
      if (View.BufferFilledSizeLocation & 3)
        return E_INVALIDARG;
      if (View.BufferFilledSizeLocation) {
        Result =
            Access.address(View.BufferFilledSizeLocation, Filled, Extent, false,
                           sizeof(UINT32), D3D12DDI_RESOURCE_STATE_STREAM_OUT);
        if (FAILED(Result))
          return Result;
      }
      Target.Data = Data;
      Target.SizeInBytes = Data ? View.SizeInBytes : 0;
      Target.FilledSize = static_cast<std::uint32_t *>(Filled);
    }
    Desc.StreamOutputStatistics = Queue->StreamOutputStatistics.data();
  }
  const auto *Vertex = Command.StageBindings[0].get();
  const auto *Pixel = Command.StageBindings[1].get();
  const auto *Geometry = Command.StageBindings[2].get();
  const auto *Amplification = Command.StageBindings[6].get();
  const auto *Mesh = Command.StageBindings[7].get();
  if (Draw.Mesh ? !Pixel || !Mesh || !Amplification
                : !Vertex || !Pixel || !Geometry)
    return E_INVALIDARG;
  const auto *Hull = Command.StageBindings[3].get();
  const auto *PatchConstant = Command.StageBindings[4].get();
  const auto *Domain = Command.StageBindings[5].get();
  if (Hull && (!PatchConstant || !Domain))
    return E_INVALIDARG;
  DispatchWorkspaceAccess VertexAccess(Vertex ? Vertex->Workspace : nullptr),
      PixelAccess(Pixel->Workspace),
      GeometryAccess(Geometry ? Geometry->Workspace : nullptr),
      HullAccess(Hull ? Hull->Workspace : nullptr),
      PatchConstantAccess(PatchConstant ? PatchConstant->Workspace : nullptr),
      DomainAccess(Domain ? Domain->Workspace : nullptr),
      AmplificationAccess(Amplification ? Amplification->Workspace : nullptr),
      MeshAccess(Mesh ? Mesh->Workspace : nullptr);
  std::array<DispatchBindings, 8> Local;
  std::array<const FeMeWarpDispatchDesc *, 8> Stages{};
  for (UINT Stage = 0; Stage != 8; ++Stage) {
    const auto *Stored = Command.StageBindings[Stage].get();
    if (!Stored)
      continue;
    auto &Prepared =
        Stored->Workspace ? Stored->Workspace->Prepared : Local[Stage];
    Result = resolveDispatchBindings(Queue, Stored, Access, Prepared, Argument);
    if (FAILED(Result))
      return Result;
    if (Argument)
      applyIndirectConstants(Prepared.RootConstants.data(), Layout, Argument,
                             CommandIndex);
    // Draw stages aren't cooperative, and a mismatched table descriptor
    // binds no data instead of faulting the access.
    Prepared.Dispatch.ExecutionFlags =
        FeMeWarpDispatchBindingScopedBufferValidation;
    Prepared.Dispatch.ValidateDescriptorBinding = nullptr;
    Prepared.Dispatch.DescriptorBindingContext = nullptr;
    Stages[Stage] = &Prepared.Dispatch;
  }
  Desc.VertexBindings = Stages[0];
  Desc.PixelBindings = Stages[1];
  Desc.GeometryBindings = Stages[2];
  Desc.HullBindings = Stages[3];
  Desc.HullPatchConstantBindings = Stages[4];
  Desc.DomainBindings = Stages[5];
  if (Draw.Mesh) {
    std::copy(std::begin(MeshGroups), std::end(MeshGroups),
              Desc.MeshGroupCount);
    Desc.AmplificationBindings = Stages[6];
    Desc.MeshBindings = Stages[7];
  }
  Result = FeMeWarpDrawGraphics(Draw.Pipeline, &Desc);
  Staged.writeBack();
  return Result;
}

// Read an indirect command's effective count, clamped by its count buffer,
// and the argument records it executes.
HRESULT indirectArguments(feme::probe::WarpBufferAccess &Access,
                          const RecordedCommand &Command, UINT &Count,
                          void *&Arguments) {
  Count = Command.MaxCommandCount;
  Arguments = nullptr;
  HRESULT Result =
      Access.range(Command.ArgumentBuffer.BaseAddress.UMD.hResource,
                   Command.ArgumentBuffer.BaseAddress.UMD.Offset,
                   UINT64(Count) * Command.ByteStride, Arguments);
  if (SUCCEEDED(Result) &&
      Command.CountBuffer.BaseAddress.UMD.hResource.pDrvPrivate) {
    void *Data = nullptr;
    Result = Access.range(Command.CountBuffer.BaseAddress.UMD.hResource,
                          Command.CountBuffer.BaseAddress.UMD.Offset,
                          sizeof(UINT), Data, false, true,
                          D3D12DDI_RESOURCE_STATE_INDIRECT_ARGUMENT);
    if (SUCCEEDED(Result)) {
      UINT Requested = 0;
      std::memcpy(&Requested, Data, sizeof(Requested));
      if (Requested < Count)
        Count = Requested;
    }
  }
  if (SUCCEEDED(Result) && Count)
    Result = Access.range(Command.ArgumentBuffer.BaseAddress.UMD.hResource,
                          Command.ArgumentBuffer.BaseAddress.UMD.Offset,
                          UINT64(Count) * Command.ByteStride, Arguments, false,
                          true, D3D12DDI_RESOURCE_STATE_INDIRECT_ARGUMENT);
  if (FAILED(Result))
    Count = 0;
  return Result;
}

// Acceleration structures (W5). A D3D acceleration structure is a canonical
// FeMeRayTracing blob written at its GPU address, which is its host address.
// Device DDIs size and identify blobs; list DDIs record their arguments with
// borrowed CPU arrays copied, and the queue runs them in submission order
// like copies, resolving every GPU address through the live buffer registry.
// Serialized structures use the 0110 header, whose count and postamble
// words overlay the 0054 header's 64-bit pointer count: a BLAS with OMMs is
// followed by one OPACITY_MICROMAPS block of its OMM array addresses.
constexpr UINT64 SerializedASHeaderSize =
    sizeof(D3D12DDI_SERIALIZED_RAYTRACING_ACCELERATION_STRUCTURE_HEADER_0110);
static_assert(
    SerializedASHeaderSize == 56 &&
    sizeof(D3D12DDI_SERIALIZED_RAYTRACING_ACCELERATION_STRUCTURE_HEADER_0054) ==
        SerializedASHeaderSize);
constexpr UINT64 SerializedASBlockSize =
    sizeof(D3D12DDI_RAYTRACING_SERIALIZED_BLOCK_0110);
static_assert(SerializedASBlockSize == 16);
// The D3D layouts FeMeWarpRTVisualize writes and FeMeWarpRTOmmHistogramEntry
// mirrors.
static_assert(
    sizeof(D3D12DDI_RAYTRACING_GEOMETRY_TRIANGLES_DESC_0054) == 48 &&
    sizeof(D3D12DDI_RAYTRACING_GEOMETRY_OMM_LINKAGE_DESC_0110) == 32 &&
    sizeof(D3D12DDI_RAYTRACING_OPACITY_MICROMAP_ARRAY_DESC_0110) == 40 &&
    sizeof(D3D12DDI_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY_0110) ==
        sizeof(FeMeWarpRTOmmHistogramEntry) &&
    sizeof(D3D12DDI_RAYTRACING_OPACITY_MICROMAP_DESC_0110) == 8);
constexpr UINT ASBuildFlagMask =
    D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
    D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
    D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE |
    D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD |
    D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_MINIMIZE_MEMORY |
    D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE |
    D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_OMM_UPDATE_0110 |
    D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_DISABLE_OMMS_0110 |
    D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_DATA_ACCESS_0110;
// The engine's BuildAllowDataAccess; its AllowOmmLinkageUpdate and
// AllowDisableOmms share the D3D bits.
constexpr UINT EngineAllowDataAccess = 0x20;
constexpr UINT EngineOmmFlags =
    D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_OMM_UPDATE_0110 |
    D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_DISABLE_OMMS_0110;
static_assert(EngineOmmFlags == 0xC0);

// The engine VertexFormat enumerator and the vertex bytes read of a tier 1.1
// format. Like stock, the fourth component of byte-aligned four-component
// formats is never read, so tightly packed XYZ buffers are accepted.
bool asVertexFormat(DXGI_FORMAT Format, UINT &Engine, UINT &Bytes) {
  static constexpr std::pair<DXGI_FORMAT, UINT> Formats[] = {
      {DXGI_FORMAT_R32G32_FLOAT, 8},       {DXGI_FORMAT_R32G32B32_FLOAT, 12},
      {DXGI_FORMAT_R16G16_FLOAT, 4},       {DXGI_FORMAT_R16G16B16A16_FLOAT, 6},
      {DXGI_FORMAT_R16G16_SNORM, 4},       {DXGI_FORMAT_R16G16B16A16_SNORM, 6},
      {DXGI_FORMAT_R16G16B16A16_UNORM, 6}, {DXGI_FORMAT_R16G16_UNORM, 4},
      {DXGI_FORMAT_R10G10B10A2_UNORM, 4},  {DXGI_FORMAT_R8G8B8A8_UNORM, 3},
      {DXGI_FORMAT_R8G8_UNORM, 2},         {DXGI_FORMAT_R8G8B8A8_SNORM, 3},
      {DXGI_FORMAT_R8G8_SNORM, 2}};
  for (UINT I = 0; I < std::size(Formats); ++I)
    if (Formats[I].first == Format) {
      Engine = I;
      Bytes = Formats[I].second;
      return true;
    }
  return false;
}

// Bytes of Count elements of ElementSize at Stride, saturated.
UINT64 stridedExtent(UINT64 Count, UINT64 Stride, UINT64 ElementSize) {
  if (!Count)
    return 0;
  if (Stride && Count - 1 > (UINT64_MAX - ElementSize) / Stride)
    return UINT64_MAX;
  return (Count - 1) * Stride + ElementSize;
}

// Borrow a build input read by the builder: the bytes from Address to the
// end of its buffer, in NON_PIXEL_SHADER_RESOURCE for the Needed bytes the
// inputs name. A null address is an empty input.
HRESULT asInput(feme::probe::WarpBufferAccess &Access, UINT64 Address,
                UINT64 Needed, const std::uint8_t *&Data, UINT64 &Size) {
  Data = nullptr;
  Size = 0;
  if (!Address || !Needed)
    return S_OK;
  void *Mapped = nullptr;
  UINT64 Extent = 0;
  HRESULT Result = Access.address(Address, Mapped, Extent);
  if (SUCCEEDED(Result))
    Result =
        Access.address(Address, Mapped, Extent, false, std::min(Extent, Needed),
                       D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  if (FAILED(Result))
    return Result;
  // Like stock, which reads build inputs through the GPUVA mapping, inputs
  // the application sized short may read on into the buffer's heap.
  UINT64 HeapBytes = 0;
  if (Extent < Needed && SUCCEEDED(Access.heapExtent(Address, HeapBytes)))
    Extent = std::max(Extent, std::min(HeapBytes, Needed));
  Data = static_cast<const std::uint8_t *>(Mapped);
  Size = Extent;
  return S_OK;
}

// Borrow an acceleration-structure-side range: the bytes from Address to the
// end of its buffer, which must allow unordered access and be in Usage.
HRESULT asRange(feme::probe::WarpBufferAccess &Access, UINT64 Address,
                D3D12DDI_RESOURCE_STATES Usage, std::uint8_t *&Data,
                UINT64 &Size, bool UnorderedAccess = true) {
  Data = nullptr;
  Size = 0;
  if (!Address ||
      Address % D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT)
    return E_INVALIDARG;
  void *Mapped = nullptr;
  UINT64 Extent = 0;
  HRESULT Result = Access.address(Address, Mapped, Extent, UnorderedAccess);
  if (SUCCEEDED(Result))
    Result =
        Access.address(Address, Mapped, Extent, UnorderedAccess, Extent, Usage);
  if (FAILED(Result))
    return Result;
  Data = static_cast<std::uint8_t *>(Mapped);
  Size = Extent;
  return S_OK;
}

std::int32_t resolveASAddress(void *Context, std::uint64_t Address,
                              const std::uint8_t **Data, std::uint64_t *Size) {
  auto &Access = *static_cast<feme::probe::WarpBufferAccess *>(Context);
  void *Mapped = nullptr;
  UINT64 Extent = 0;
  if (FAILED(Access.address(Address, Mapped, Extent)))
    return 0;
  *Data = static_cast<const std::uint8_t *>(Mapped);
  *Size = Extent;
  return 1;
}

std::int32_t readASMemory(void *Context, std::uint64_t Address, void *Out,
                          std::uint64_t Size) {
  auto &Access = *static_cast<feme::probe::WarpBufferAccess *>(Context);
  void *Mapped = nullptr;
  UINT64 Extent = 0;
  if (FAILED(Access.address(Address, Mapped, Extent)) || Extent < Size)
    return 0;
  std::memcpy(Out, Mapped, Size);
  return 1;
}

// Host views of DispatchRays' shader tables. A table runs to the end of its
// resource at most; records past it, like records past SizeInBytes, are
// skipped.
HRESULT rayTables(feme::probe::WarpBufferAccess &Access,
                  const D3D12DDIARG_DISPATCH_RAYS_0054 &Args,
                  FeMeWarpDispatchRaysDesc &Out) {
  Out = {};
  auto Table = [&](UINT64 Address, UINT64 Size, UINT64 Stride,
                   FeMeWarpRayTable &Table) {
    Table = {};
    if (!Address || !Size)
      return S_OK;
    void *Mapped = nullptr;
    UINT64 Extent = 0;
    HRESULT Result = Access.address(Address, Mapped, Extent);
    // Like stock, a table the dispatch never resolves (e.g. an unset
    // callable table) is not an error; it binds no records.
    if (Result == E_INVALIDARG)
      return S_OK;
    if (FAILED(Result))
      return Result;
    Table.Base = static_cast<const std::uint8_t *>(Mapped);
    Table.Size = std::min(Size, Extent);
    Table.Stride = Stride;
    return S_OK;
  };
  const auto &RayGen = Args.RayGenerationShaderRecord;
  HRESULT Result = Table(RayGen.StartAddress, RayGen.SizeInBytes,
                         RayGen.SizeInBytes, Out.RayGeneration);
  for (auto [Range, Region] :
       {std::pair{&Args.MissShaderTable, &Out.Miss},
        std::pair{&Args.HitGroupTable, &Out.HitGroup},
        std::pair{&Args.CallableShaderTable, &Out.Callable}})
    if (SUCCEEDED(Result))
      Result = Table(Range->StartAddress, Range->SizeInBytes,
                     Range->StrideInBytes, *Region);
  Out.Width = Args.Width;
  Out.Height = Args.Height;
  Out.Depth = Args.Depth;
  return Result;
}

// Bindings for the records of a DispatchRays whose shaders take local root
// arguments, read from the live shader tables: each record binds the
// dispatch's global bindings plus its own arguments, interpreted through the
// local root signature of the shaders it names.
struct RayRecordBindings {
  std::vector<std::unique_ptr<RecordedCommand>> Commands;
  std::vector<FeMeWarpRayRecordBindings> Records;
};

HRESULT prepareRayRecord(CommandQueue *State, const RecordedCommand &Command,
                         feme::probe::WarpBufferAccess &Access,
                         const DispatchBindings &Global,
                         const RayLocalRoot &Local, const std::uint8_t *Record,
                         RayRecordBindings &Out,
                         UINT ArgumentOffset = FeMeWarpRayIdentifierSize) {
  std::unique_ptr<RecordedCommand> Bound;
  HRESULT Result = allocateRecordedCommand(Bound);
  if (SUCCEEDED(Result))
    Result = FeMeWarpRetainComputePipeline(Command.Pipeline, &Bound->Pipeline);
  if (FAILED(Result))
    return Result;
  Bound->DescriptorHeap = Command.DescriptorHeap;
  Bound->SamplerHeap = Command.SamplerHeap;
  auto Root = std::make_unique<RootBindingState>();
  Root->RootCount = Local.Count;
  Root->RootParameters = Local.Parameters;
  Root->StaticSamplerCount = static_cast<UINT>(Local.StaticSamplers.size());
  Result = allocateBindingStorage(Root->RootRanges, Root->RangesCharge,
                                  Local.Ranges.size());
  if (SUCCEEDED(Result))
    Result = allocateBindingStorage(Root->StaticSamplers, Root->SamplersCharge,
                                    Local.StaticSamplers.size());
  if (FAILED(Result))
    return Result;
  std::copy(Local.Ranges.begin(), Local.Ranges.end(), Root->RootRanges.data());
  std::copy(Local.StaticSamplers.begin(), Local.StaticSamplers.end(),
            Root->StaticSamplers.data());
  const std::uint8_t *Arguments = Record + ArgumentOffset;
  for (UINT I = 0; I < Local.Count; ++I) {
    auto &Parameter = Root->RootParameters[I];
    const std::uint8_t *Argument = Arguments + Local.RecordOffsets[I];
    // Constants are read in place: their offset becomes the record dword.
    if (Parameter.ConstantCount)
      Parameter.ConstantOffset = Local.RecordOffsets[I] / sizeof(UINT);
    else if (Parameter.RangeCount)
      std::memcpy(&Root->RootTables[I], Argument, sizeof(UINT64));
    else
      std::memcpy(&Root->RootAddresses[I], Argument, sizeof(UINT64));
  }
  Result = prepareBindings(State->Owner, Command.DescriptorHeap,
                           Command.SamplerHeap, *Root, Bound.get(), nullptr,
                           /*HeapEntries=*/false);
  if (FAILED(Result))
    return Result;
  for (UINT I = 0; I < Bound->BindingCount; ++I)
    if (Bound->Bindings[I].ConstantCount)
      Bound->Bindings[I].ConstantData =
          reinterpret_cast<const UINT *>(Arguments) +
          Bound->Bindings[I].ConstantOffset;
  // Then the global bindings, constants as resolved for this dispatch.
  for (UINT I = 0; I < Command.BindingCount; ++I) {
    if (Bound->BindingCount == Bound->Bindings.size()) {
      Result = growBindingStorage(Bound->Bindings, Bound->BindingsCharge,
                                  Bound->BindingCount);
      if (FAILED(Result))
        return Result;
    }
    auto &Binding = Bound->Bindings[Bound->BindingCount++];
    Binding = Command.Bindings[I];
    if (Binding.ConstantCount && !Binding.ConstantData)
      Binding.ConstantData =
          Global.RootConstants.data() + Binding.ConstantOffset;
  }
  for (UINT I = 0; I < Command.RuntimeExtentCount; ++I) {
    if (Bound->RuntimeExtentCount == Bound->RuntimeExtents.size()) {
      Result = growBindingStorage(Bound->RuntimeExtents, Bound->ExtentsCharge,
                                  Bound->RuntimeExtentCount);
      if (FAILED(Result))
        return Result;
    }
    Bound->RuntimeExtents[Bound->RuntimeExtentCount++] =
        Command.RuntimeExtents[I];
  }
  if (Command.StaticSamplerCount) {
    feme::probe::WarpMemoryReservation Charge;
    FeMeWarpBindingStorage<FeMeWarpSamplerBinding> Samplers;
    Result = allocateBindingStorage(Samplers, Charge,
                                    std::size_t{Bound->StaticSamplerCount} +
                                        Command.StaticSamplerCount);
    if (FAILED(Result))
      return Result;
    std::copy_n(Bound->StaticSamplers.data(), Bound->StaticSamplerCount,
                Samplers.data());
    std::copy_n(Command.StaticSamplers.data(), Command.StaticSamplerCount,
                Samplers.data() + Bound->StaticSamplerCount);
    Bound->StaticSamplerCount += Command.StaticSamplerCount;
    Bound->StaticSamplers = std::move(Samplers);
    Bound->SamplersCharge.swap(Charge);
  }
  Result = allocateDispatchWorkspace(Bound.get());
  if (FAILED(Result))
    return Result;
  if (!Bound->Workspace)
    return E_INVALIDARG;
  Result = resolveDispatchBindings(State, Bound.get(), Access,
                                   Bound->Workspace->Prepared, nullptr);
  if (FAILED(Result))
    return Result;
  Out.Records.push_back({Record, &Bound->Workspace->Prepared.Dispatch});
  Out.Commands.push_back(std::move(Bound));
  return S_OK;
}

HRESULT prepareRayRecords(CommandQueue *State, const RecordedCommand &Command,
                          feme::probe::WarpBufferAccess &Access,
                          const DispatchBindings &Global,
                          FeMeWarpDispatchRaysDesc &Rays,
                          RayRecordBindings &Out) {
  if (!Command.LocalRoots)
    return S_OK;
  std::unordered_set<const std::uint8_t *> Seen;
  for (const auto *Table :
       {&Rays.RayGeneration, &Rays.Miss, &Rays.HitGroup, &Rays.Callable}) {
    UINT64 Count = Table == &Rays.RayGeneration || !Table->Stride
                       ? 1
                       : (Table->Size + Table->Stride - 1) / Table->Stride;
    for (UINT64 Index = 0; Index < Count; ++Index) {
      UINT64 Offset = Table == &Rays.RayGeneration ? 0 : Index * Table->Stride;
      if (!Table->Base || Table->Size < FeMeWarpRayIdentifierSize ||
          Offset > Table->Size - FeMeWarpRayIdentifierSize)
        break;
      const std::uint8_t *Record = Table->Base + Offset;
      UINT64 Key;
      std::memcpy(&Key, Record, sizeof(Key));
      const RayLocalRoot *Local = nullptr;
      for (const auto &[Identifier, Root] : *Command.LocalRoots)
        if (Identifier == Key)
          Local = Root.get();
      if (!Local || !Seen.insert(Record).second)
        continue;
      // The arguments must lie within the table.
      if (Local->RecordSize > Table->Size - Offset - FeMeWarpRayIdentifierSize)
        return E_INVALIDARG;
      HRESULT Result =
          prepareRayRecord(State, Command, Access, Global, *Local, Record, Out);
      if (FAILED(Result))
        return Result;
    }
  }
  Rays.RecordBindingCount = static_cast<std::uint32_t>(Out.Records.size());
  Rays.RecordBindings = Out.Records.data();
  return S_OK;
}

// GPU graph inputs past this many are ignored (WG-D3).
constexpr UINT MaxGraphGPUInputs = 1u << 20;

// Resolve a GPU node input: records past their resource are clamped off and
// an entrypoint past the program's is dropped, like CPU inputs.
HRESULT graphGPUInput(feme::probe::WarpBufferAccess &Access,
                      const WorkGraphProgram &Program,
                      const D3D12DDI_NODE_GPU_INPUT_0108 &Input,
                      std::vector<FeMeWarpGraphInput> &Out) {
  if (Input.EntrypointIndex >= Program.Entrypoints.size() || !Input.NumRecords)
    return S_OK;
  auto [Node, Size] = Program.Entrypoints[Input.EntrypointIndex];
  UINT64 Count = Input.NumRecords;
  const void *Records = nullptr;
  if (Size) {
    void *Mapped = nullptr;
    UINT64 Extent = 0;
    HRESULT Result = Access.address(Input.Records.StartAddress, Mapped, Extent);
    if (FAILED(Result))
      return Result;
    if (Extent < Size)
      return E_INVALIDARG;
    UINT64 Stride = Input.Records.StrideInBytes;
    if (Stride)
      Count = std::min(Count, (Extent - Size) / Stride + 1);
    Records = Mapped;
  }
  Out.push_back({Node, static_cast<std::uint32_t>(Count),
                 Input.Records.StrideInBytes, Records});
  return S_OK;
}

template <typename T>
HRESULT readGraphMemory(feme::probe::WarpBufferAccess &Access,
                        D3D12DDI_GPU_VIRTUAL_ADDRESS Address, T &Out) {
  void *Mapped = nullptr;
  UINT64 Extent = 0;
  HRESULT Result = Access.address(Address, Mapped, Extent);
  if (FAILED(Result))
    return Result;
  if (Extent < sizeof(T))
    return E_INVALIDARG;
  std::memcpy(&Out, Mapped, sizeof(T));
  return S_OK;
}

HRESULT executeDispatchGraph(CommandQueue *State,
                             feme::probe::WarpBufferAccess &Access,
                             const RecordedCommand *Command) {
  const auto &Graph = *Command->Graph;
  const auto &Program = *Graph.Program;
  std::vector<FeMeWarpGraphInput> Inputs;
  HRESULT Result = S_OK;
  switch (Graph.Mode) {
  case D3D12DDI_DISPATCH_MODE_NODE_CPU_INPUT_0108:
  case D3D12DDI_DISPATCH_MODE_MULTI_NODE_CPU_INPUT_0108:
    for (const auto &Input : Graph.Inputs) {
      auto [Node, Size] = Program.Entrypoints[Input.Entrypoint];
      Inputs.push_back(
          {Node, Input.Count, Size, Graph.Records.data() + Input.Offset});
    }
    break;
  case D3D12DDI_DISPATCH_MODE_NODE_GPU_INPUT_0108: {
    D3D12DDI_NODE_GPU_INPUT_0108 Input;
    Result = readGraphMemory(Access, Graph.GPUInput, Input);
    if (SUCCEEDED(Result))
      Result = graphGPUInput(Access, Program, Input, Inputs);
    break;
  }
  case D3D12DDI_DISPATCH_MODE_MULTI_NODE_GPU_INPUT_0108: {
    D3D12DDI_MULTI_NODE_GPU_INPUT_0108 Multi;
    Result = readGraphMemory(Access, Graph.GPUInput, Multi);
    UINT Count = std::min(Multi.NumNodeInputs, MaxGraphGPUInputs);
    for (UINT I = 0; SUCCEEDED(Result) && I < Count; ++I) {
      D3D12DDI_NODE_GPU_INPUT_0108 Input;
      UINT64 Offset = 0;
      if (Multi.NodeInputs.StrideInBytes >
              std::numeric_limits<UINT64>::max() / Count ||
          (Offset = I * Multi.NodeInputs.StrideInBytes) >
              std::numeric_limits<UINT64>::max() -
                  Multi.NodeInputs.StartAddress)
        Result = E_INVALIDARG;
      if (SUCCEEDED(Result))
        Result = readGraphMemory(Access, Multi.NodeInputs.StartAddress + Offset,
                                 Input);
      if (SUCCEEDED(Result))
        Result = graphGPUInput(Access, Program, Input, Inputs);
    }
    break;
  }
  default:
    Result = E_INVALIDARG;
  }
  if (FAILED(Result))
    return Result;

  FeMeWarpDispatchGraphDesc Desc;
  if (Graph.Backing.StartAddress && Graph.Backing.SizeInBytes) {
    void *Mapped = nullptr;
    UINT64 Extent = 0;
    Result = Access.address(Graph.Backing.StartAddress, Mapped, Extent, true);
    if (FAILED(Result))
      return Result;
    Desc.Backing = Mapped;
    Desc.BackingSize = std::min(Graph.Backing.SizeInBytes, Extent);
  }
  Desc.InputCount = static_cast<std::uint32_t>(Inputs.size());
  Desc.Inputs = Inputs.data();
  Desc.Invocations = &State->ComputeInvocations;

  DispatchWorkspaceAccess WorkspaceAccess(Command->Workspace);
  DispatchBindings Local;
  auto &Prepared = Command->Workspace ? Command->Workspace->Prepared : Local;
  Result = resolveDispatchBindings(State, Command, Access, Prepared, nullptr);
  if (FAILED(Result))
    return Result;

  // Nodes with local root arguments bind their record of the table.
  RayRecordBindings Records;
  std::vector<const FeMeWarpDispatchDesc *> NodeBindings;
  if (!Program.LocalNodes.empty()) {
    NodeBindings.assign(Program.NodeCount, nullptr);
    const auto &Table = Graph.LocalTable;
    for (const auto &Node : Program.LocalNodes) {
      if (!Node.Root->Count)
        continue;
      UINT64 Offset = UINT64{Node.TableIndex} * Table.StrideInBytes;
      if (!Table.StartAddress ||
          (Table.StrideInBytes &&
           Offset / Table.StrideInBytes != Node.TableIndex) ||
          Offset > Table.SizeInBytes ||
          Node.Root->RecordSize > Table.SizeInBytes - Offset ||
          Offset > std::numeric_limits<UINT64>::max() - Table.StartAddress)
        return E_INVALIDARG;
      void *Mapped = nullptr;
      UINT64 Extent = 0;
      Result = Access.address(Table.StartAddress + Offset, Mapped, Extent);
      if (FAILED(Result))
        return Result;
      if (Extent < Node.Root->RecordSize)
        return E_INVALIDARG;
      Result = prepareRayRecord(State, *Command, Access, Prepared, *Node.Root,
                                static_cast<const std::uint8_t *>(Mapped),
                                Records, 0);
      if (FAILED(Result))
        return Result;
      if (Node.Node < NodeBindings.size())
        NodeBindings[Node.Node] = Records.Records.back().Dispatch;
    }
    Desc.NodeBindingCount = static_cast<std::uint32_t>(NodeBindings.size());
    Desc.NodeBindings = NodeBindings.data();
  }

  // Mesh nodes draw to the targets bound when the graph was dispatched.
  FeMeWarpDrawDesc Draw;
  StagedTargets Staged;
  if (Graph.Graphics) {
    Result = drawTargets(State, Access, *Graph.Graphics, Draw, Staged);
    if (FAILED(Result))
      return Result;
    Desc.Draw = &Draw;
  }

  Prepared.Dispatch.Graph = &Desc;
  Result = dispatchRecordedCompute(*Command, Prepared.Dispatch);
  Prepared.Dispatch.Graph = nullptr;
  if (Graph.Graphics)
    Staged.writeBack();
  return Result;
}

FeMeWarpRTResolver asResolver(feme::probe::WarpBufferAccess &Access) {
  FeMeWarpRTResolver Resolver;
  Resolver.Context = &Access;
  Resolver.ResolveAccelerationStructure = resolveASAddress;
  Resolver.ReadMemory = readASMemory;
  return Resolver;
}

const D3D12DDI_RAYTRACING_GEOMETRY_DESC_0054 *asGeometry(
    const D3D12DDI_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS_0054 &Inputs,
    UINT Index) {
  return Inputs.DescsLayout == D3D12DDI_ELEMENTS_LAYOUT_ARRAY
             ? Inputs.pGeometryDescs + Index
             : Inputs.ppGeometryDescs[Index];
}

// Translate D3D build inputs for the engine. Without Access only the shape
// is translated (prebuild); with it every input is resolved. Geometries
// holds Inputs.NumDescs entries for a bottom-level build. Primitives
// receives the input primitive or instance count.
HRESULT translateASInputs(
    const D3D12DDI_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS_0054 &Inputs,
    const D3D12DDI_RAYTRACING_GEOMETRY_DESC_0054 *Descs,
    feme::probe::WarpBufferAccess *Access, FeMeWarpRTGeometry *Geometries,
    FeMeWarpRTBuildInputs &Out, UINT64 &Primitives) {
  Out = {};
  Primitives = 0;
  UINT Flags = static_cast<UINT>(Inputs.Flags);
  if ((Flags & ~ASBuildFlagMask) ||
      Inputs.DescsLayout > D3D12DDI_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS)
    return E_INVALIDARG;
  Out.Flags =
      (Flags & (0x1F | EngineOmmFlags)) |
      (Flags & D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_DATA_ACCESS_0110
           ? EngineAllowDataAccess
           : 0);
  if (Inputs.Type ==
      D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_OPACITY_MICROMAP_ARRAY_0110) {
    const auto *Desc = Inputs.pOpacityMicromapArrayDesc;
    // OMM arrays are never updated.
    if (Inputs.NumDescs != 1 || !Desc ||
        (Desc->NumOmmHistogramEntries && !Desc->pOmmHistogram) ||
        (Flags &
         D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE))
      return E_INVALIDARG;
    Out.Kind = 3;
    Out.Flags = 0;
    Out.OmmHistogram = reinterpret_cast<const FeMeWarpRTOmmHistogramEntry *>(
        Desc->pOmmHistogram);
    Out.OmmHistogramCount = Desc->NumOmmHistogramEntries;
    Out.OmmDescStride = Desc->PerOmmDescs.StrideInBytes;
    if (!Access)
      return S_OK;
    // The descriptors and bits the histogram names, saturated; the builder
    // checks every descriptor against the bytes resolved.
    UINT64 Count = 0, Bits = 0;
    for (UINT I = 0; I < Desc->NumOmmHistogramEntries; ++I) {
      const auto &Entry = Desc->pOmmHistogram[I];
      Count = std::min<UINT64>(Count + Entry.Count, UINT64_MAX / 2);
      UINT Format = static_cast<UINT>(Entry.Format);
      if (Format < 1 || Format > 2 || Entry.SubdivisionLevel > 12)
        continue;
      UINT64 Bytes =
          ((UINT64(1) << (2 * Entry.SubdivisionLevel)) * Format + 7) / 8;
      Bits = Entry.Count > (UINT64_MAX / 2 - Bits) / Bytes
                 ? UINT64_MAX / 2
                 : Bits + Entry.Count * Bytes;
    }
    HRESULT Result = asInput(
        *Access, Desc->PerOmmDescs.StartAddress,
        stridedExtent(Count, Out.OmmDescStride,
                      sizeof(D3D12DDI_RAYTRACING_OPACITY_MICROMAP_DESC_0110)),
        Out.OmmDescs, Out.OmmDescsSize);
    if (SUCCEEDED(Result))
      Result = asInput(*Access, Desc->InputBuffer, Bits, Out.OmmInputData,
                       Out.OmmInputDataSize);
    return Result;
  }
  if (Inputs.Type ==
      D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) {
    Out.Kind = 2;
    Out.InstanceLayout = Inputs.DescsLayout;
    Out.InstanceCount = Inputs.NumDescs;
    Primitives = Inputs.NumDescs;
    if (Access) {
      UINT64 Element = Inputs.DescsLayout == D3D12DDI_ELEMENTS_LAYOUT_ARRAY
                           ? sizeof(D3D12DDI_RAYTRACING_INSTANCE_DESC_0054)
                           : sizeof(D3D12DDI_GPU_VIRTUAL_ADDRESS);
      HRESULT Result = asInput(*Access, Inputs.InstanceDescs,
                               UINT64(Inputs.NumDescs) * Element,
                               Out.InstanceData, Out.InstanceDataSize);
      if (FAILED(Result))
        return Result;
    }
    return S_OK;
  }
  if (Inputs.Type !=
          D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL ||
      (Inputs.NumDescs && !Descs))
    return E_INVALIDARG;
  Out.Kind = 1;
  Out.GeometryCount = Inputs.NumDescs;
  Out.Geometries = Geometries;
  for (UINT I = 0; I < Inputs.NumDescs; ++I) {
    const auto &In = Descs[I];
    auto &G = Geometries[I];
    G = {};
    G.Type = static_cast<std::uint32_t>(In.Type);
    G.Flags = static_cast<std::uint32_t>(In.Flags);
    const D3D12DDI_RAYTRACING_GEOMETRY_TRIANGLES_DESC_0054 *Triangles = nullptr;
    const D3D12DDI_RAYTRACING_GEOMETRY_OMM_LINKAGE_DESC_0110 *Linkage = nullptr;
    if (In.Type == D3D12DDI_RAYTRACING_GEOMETRY_TYPE_TRIANGLES)
      Triangles = &In.Triangles;
    else if (In.Type == D3D12DDI_RAYTRACING_GEOMETRY_TYPE_OMM_TRIANGLES_0110) {
      Triangles = In.OMMTriangles.pTriangles;
      Linkage = In.OMMTriangles.pOmmLinkage;
      if (!Triangles || !Linkage)
        return E_INVALIDARG;
      G.Type = 0;
      G.HasOmm = 1;
      G.OmmArrayAddress = Linkage->OpacityMicromapArray;
      G.OmmIndexStride = Linkage->OpacityMicromapIndexBuffer.StrideInBytes;
      G.OmmBaseLocation = Linkage->OpacityMicromapBaseLocation;
      switch (Linkage->OpacityMicromapIndexFormat) {
      case DXGI_FORMAT_UNKNOWN:
        G.OmmIndexFormat = 0;
        break;
      case DXGI_FORMAT_R8_UINT:
        G.OmmIndexFormat = 1;
        break;
      case DXGI_FORMAT_R16_UINT:
        G.OmmIndexFormat = 2;
        break;
      case DXGI_FORMAT_R32_UINT:
        G.OmmIndexFormat = 3;
        break;
      default:
        return E_INVALIDARG;
      }
    }
    if (Triangles) {
      const auto &T = *Triangles;
      UINT VertexBytes = 0;
      if (!asVertexFormat(T.VertexFormat, G.VertexFormat, VertexBytes))
        return E_INVALIDARG;
      UINT IndexBytes = 0;
      if (T.IndexFormat == DXGI_FORMAT_R16_UINT) {
        G.IndexFormat = 1;
        IndexBytes = 2;
      } else if (T.IndexFormat == DXGI_FORMAT_R32_UINT) {
        G.IndexFormat = 2;
        IndexBytes = 4;
      } else if (T.IndexFormat != DXGI_FORMAT_UNKNOWN)
        return E_INVALIDARG;
      G.Count = T.VertexCount;
      G.Stride = T.VertexBuffer.StrideInBytes;
      G.TriangleCount = (IndexBytes ? T.IndexCount : T.VertexCount) / 3;
      G.HasTransform = T.ColumnMajorTransform3x4 != 0;
      Primitives += G.TriangleCount;
      if (!Access)
        continue;
      HRESULT Result =
          asInput(*Access, T.VertexBuffer.StartAddress,
                  stridedExtent(T.VertexCount, G.Stride, VertexBytes), G.Data,
                  G.DataSize);
      if (SUCCEEDED(Result) && IndexBytes)
        Result =
            asInput(*Access, T.IndexBuffer, UINT64(T.IndexCount) * IndexBytes,
                    G.IndexData, G.IndexDataSize);
      if (SUCCEEDED(Result) && G.HasTransform) {
        const std::uint8_t *Transform = nullptr;
        UINT64 Size = 0;
        Result = asInput(*Access, T.ColumnMajorTransform3x4,
                         sizeof(G.Transform), Transform, Size);
        if (SUCCEEDED(Result) && Size < sizeof(G.Transform))
          Result = E_INVALIDARG;
        if (SUCCEEDED(Result))
          std::memcpy(G.Transform, Transform, sizeof(G.Transform));
      }
      if (SUCCEEDED(Result) && G.OmmIndexFormat) {
        UINT64 Bytes = UINT64(1) << (G.OmmIndexFormat - 1);
        Result = asInput(
            *Access, Linkage->OpacityMicromapIndexBuffer.StartAddress,
            stridedExtent(G.TriangleCount,
                          G.OmmIndexStride ? G.OmmIndexStride : Bytes, Bytes),
            G.OmmIndexData, G.OmmIndexDataSize);
      }
      if (FAILED(Result))
        return Result;
    } else if (In.Type ==
               D3D12DDI_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS) {
      if (In.AABBs.AABBCount > std::numeric_limits<std::uint32_t>::max())
        return E_INVALIDARG;
      G.Count = static_cast<std::uint32_t>(In.AABBs.AABBCount);
      G.Stride = In.AABBs.AABBs.StrideInBytes;
      Primitives += G.Count;
      if (!Access)
        continue;
      HRESULT Result = asInput(
          *Access, In.AABBs.AABBs.StartAddress,
          stridedExtent(G.Count, G.Stride, sizeof(D3D12DDI_RAYTRACING_AABB)),
          G.Data, G.DataSize);
      if (FAILED(Result))
        return Result;
    } else
      return E_INVALIDARG;
  }
  return S_OK;
}

UINT64 alignAS(UINT64 Size) {
  constexpr UINT64 Alignment =
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;
  return Size > UINT64_MAX - (Alignment - 1)
             ? 0
             : (Size + Alignment - 1) / Alignment * Alignment;
}

void APIENTRY asPrebuildInfo(
    D3D12DDI_HDEVICE Device,
    const D3D12DDI_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS_0054 *Inputs,
    D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO_0054 *Info) {
  if (!Info)
    return;
  *Info = {};
  if (!Inputs) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  // The runtime passes CPU geometry descs; only their shape is read here.
  feme::probe::WarpMemoryReservation Charge;
  FeMeWarpBindingStorage<D3D12DDI_RAYTRACING_GEOMETRY_DESC_0054> Descs;
  FeMeWarpBindingStorage<FeMeWarpRTGeometry> Geometries;
  bool Bottom = Inputs->Type ==
                D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
  UINT Count = Bottom ? Inputs->NumDescs : 0;
  HRESULT Result = S_OK;
  if (Count && !Inputs->pGeometryDescs)
    Result = E_INVALIDARG;
  if (SUCCEEDED(Result) && Count &&
      UINT64(Count) * (sizeof(D3D12DDI_RAYTRACING_GEOMETRY_DESC_0054) +
                       sizeof(FeMeWarpRTGeometry)) >
          std::numeric_limits<SIZE_T>::max())
    Result = E_OUTOFMEMORY;
  if (SUCCEEDED(Result) && Count)
    Result = Charge.reserve(SIZE_T(Count) *
                            (sizeof(D3D12DDI_RAYTRACING_GEOMETRY_DESC_0054) +
                             sizeof(FeMeWarpRTGeometry)));
  if (SUCCEEDED(Result) &&
      (!Descs.allocate(Count) || !Geometries.allocate(Count)))
    Result = E_OUTOFMEMORY;
  for (UINT I = 0; I < Count && SUCCEEDED(Result); ++I) {
    const auto *Desc = asGeometry(*Inputs, I);
    if (!Desc)
      Result = E_INVALIDARG;
    else
      Descs[I] = *Desc;
  }
  FeMeWarpRTBuildInputs Translated;
  UINT64 Primitives = 0;
  if (SUCCEEDED(Result))
    Result = translateASInputs(*Inputs, Descs.data(), nullptr,
                               Geometries.data(), Translated, Primitives);
  std::uint64_t Sizes[3] = {};
  if (SUCCEEDED(Result))
    Result = FeMeWarpRTGetPrebuildInfo(&Translated, Sizes);
  if (FAILED(Result)) {
    // Zero sizes tell the application the inputs cannot be built.
    std::fprintf(stderr,
                 "FeMe WARP acceleration structure prebuild failed "
                 "(0x%08lx)\n",
                 static_cast<unsigned long>(Result));
    if (Result == E_OUTOFMEMORY)
      reportError(Device, Result);
    return;
  }
  Info->ResultDataMaxSizeInBytes = alignAS(Sizes[0]);
  Info->ScratchDataSizeInBytes = alignAS(Sizes[1]);
  Info->UpdateScratchDataSizeInBytes = alignAS(Sizes[2]);
}

D3D12DDI_DRIVER_MATCHING_IDENTIFIER_STATUS APIENTRY
asCheckDriverMatchingIdentifier(
    D3D12DDI_HDEVICE, D3D12DDI_SERIALIZED_DATA_TYPE Type,
    const D3D12DDI_SERIALIZED_DATA_DRIVER_MATCHING_IDENTIFIER_0054
        *Identifier) {
  if (Type != D3D12DDI_SERIALIZED_DATA_RAYTRACING_ACCELERATION_STRUCTURE ||
      !Identifier)
    return D3D12DDI_DRIVER_MATCHING_IDENTIFIER_UNSUPPORTED_TYPE;
  if (std::memcmp(&Identifier->DriverOpaqueGUID, FeMeWarpRTDriverMatchingGUID,
                  sizeof(FeMeWarpRTDriverMatchingGUID)))
    return D3D12DDI_DRIVER_MATCHING_IDENTIFIER_UNRECOGNIZED;
  if (!FeMeWarpRTIsCompatibleVersion(Identifier->DriverOpaqueVersioningData))
    return D3D12DDI_DRIVER_MATCHING_IDENTIFIER_INCOMPATIBLE_VERSION;
  return D3D12DDI_DRIVER_MATCHING_IDENTIFIER_COMPATIBLE_WITH_DEVICE;
}

HRESULT validatePostbuildDesc(
    const D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC_0054
        &Desc) {
  return !Desc.DestBuffer || Desc.DestBuffer % 8 ||
                 Desc.InfoType >
                     D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE
             ? E_INVALIDARG
             : S_OK;
}

HRESULT allocateASCommand(CommandList *State,
                          std::unique_ptr<RecordedCommand> &Command,
                          RecordedCommand::Kind Type, UINT64 Geometries,
                          UINT64 Postbuild, UINT64 Sources,
                          UINT64 OmmTriangles = 0, UINT64 Histogram = 0) {
  UINT64 Extra = sizeof(AccelerationStructureCommand);
  auto Add = [&](UINT64 Count, UINT64 Size) {
    if (Count > (UINT64_MAX - Extra) / Size)
      return false;
    Extra += Count * Size;
    return true;
  };
  if (!Add(Geometries, sizeof(D3D12DDI_RAYTRACING_GEOMETRY_DESC_0054)) ||
      !Add(
          Postbuild,
          sizeof(
              D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC_0054)) ||
      !Add(Sources, sizeof(D3D12DDI_GPU_VIRTUAL_ADDRESS)) ||
      !Add(OmmTriangles, sizeof(OmmTrianglesInput)) ||
      !Add(Histogram,
           sizeof(D3D12DDI_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY_0110)))
    return E_OUTOFMEMORY;
  HRESULT Result = allocateRecordedCommand(Command, Extra);
  if (FAILED(Result))
    return Result;
  Command->Type = Type;
  Command->RayTracing.reset(new (std::nothrow) AccelerationStructureCommand);
  auto *Payload = Command->RayTracing.get();
  if (!Payload ||
      !Payload->Geometries.allocate(static_cast<SIZE_T>(Geometries)) ||
      !Payload->Postbuild.allocate(static_cast<SIZE_T>(Postbuild)) ||
      !Payload->Sources.allocate(static_cast<SIZE_T>(Sources)) ||
      !Payload->OmmTriangles.allocate(static_cast<SIZE_T>(OmmTriangles)) ||
      !Payload->Histogram.allocate(static_cast<SIZE_T>(Histogram)))
    return E_OUTOFMEMORY;
  (void)State;
  return S_OK;
}

void APIENTRY
asBuild(D3D12DDI_HCOMMANDLIST List,
        const D3D12DDIARG_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_0054 *Args) {
  auto *State = recordingList(List);
  if (!State)
    return;
  constexpr UINT64 Alignment =
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;
  bool Bottom =
      Args && Args->Inputs.Type ==
                  D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
  bool OmmArray =
      Args &&
      Args->Inputs.Type ==
          D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_OPACITY_MICROMAP_ARRAY_0110;
  bool Update =
      Args &&
      (Args->Inputs.Flags &
       D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE);
  HRESULT Result =
      !Args || !Args->DestAccelerationStructureData ||
              Args->DestAccelerationStructureData % Alignment ||
              (Update && Args->SourceAccelerationStructureData % Alignment) ||
              (Args->NumPostbuildInfoDescs && !Args->pPostbuildInfoDescs) ||
              (Bottom && Args->Inputs.NumDescs &&
               !Args->Inputs.pGeometryDescs) ||
              (OmmArray &&
               (!Args->Inputs.pOpacityMicromapArrayDesc ||
                (Args->Inputs.pOpacityMicromapArrayDesc
                     ->NumOmmHistogramEntries &&
                 !Args->Inputs.pOpacityMicromapArrayDesc->pOmmHistogram)))
          ? E_INVALIDARG
          : S_OK;
  for (UINT I = 0; SUCCEEDED(Result) && I < Args->NumPostbuildInfoDescs; ++I)
    Result = validatePostbuildDesc(Args->pPostbuildInfoDescs[I]);
  if (SUCCEEDED(Result)) {
    void *Data = nullptr;
    UINT64 Size = 0;
    Result = feme::probe::getWarpBufferAddress(
        State->Owner, Args->DestAccelerationStructureData, Data, Size, true);
  }
  if (FAILED(Result)) {
    reportObjectError(List, Result);
    return;
  }
  UINT Geometries = Bottom ? Args->Inputs.NumDescs : 0;
  UINT OmmTriangles = 0;
  for (UINT I = 0; I < Geometries; ++I) {
    const auto *Desc = asGeometry(Args->Inputs, I);
    if (!Desc) {
      reportObjectError(List, E_INVALIDARG);
      return;
    }
    OmmTriangles +=
        Desc->Type == D3D12DDI_RAYTRACING_GEOMETRY_TYPE_OMM_TRIANGLES_0110;
  }
  UINT Histogram =
      OmmArray ? Args->Inputs.pOpacityMicromapArrayDesc->NumOmmHistogramEntries
               : 0;
  std::unique_ptr<RecordedCommand> Command;
  Result = allocateASCommand(
      State, Command, RecordedCommand::Kind::AccelerationStructureBuild,
      Geometries, Args->NumPostbuildInfoDescs, 0, OmmTriangles, Histogram);
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  auto &Payload = *Command->RayTracing;
  Payload.Build = *Args;
  for (UINT I = 0, Omm = 0; I < Geometries; ++I) {
    const auto *Desc = asGeometry(Args->Inputs, I);
    auto &Copy = Payload.Geometries[I];
    Copy = *Desc;
    if (Desc->Type != D3D12DDI_RAYTRACING_GEOMETRY_TYPE_OMM_TRIANGLES_0110)
      continue;
    if (!Desc->OMMTriangles.pTriangles || !Desc->OMMTriangles.pOmmLinkage) {
      reportObjectError(List, E_INVALIDARG);
      return;
    }
    auto &Owned = Payload.OmmTriangles[Omm++];
    Owned.Triangles = *Desc->OMMTriangles.pTriangles;
    Owned.Linkage = *Desc->OMMTriangles.pOmmLinkage;
    Copy.OMMTriangles.pTriangles = &Owned.Triangles;
    Copy.OMMTriangles.pOmmLinkage = &Owned.Linkage;
  }
  if (OmmArray) {
    Payload.OmmArray = *Args->Inputs.pOpacityMicromapArrayDesc;
    std::copy_n(Payload.OmmArray.pOmmHistogram, Histogram,
                Payload.Histogram.data());
    Payload.OmmArray.pOmmHistogram = Payload.Histogram.data();
    Payload.Build.Inputs.pOpacityMicromapArrayDesc = &Payload.OmmArray;
  }
  for (UINT I = 0; I < Args->NumPostbuildInfoDescs; ++I)
    Payload.Postbuild[I] = Args->pPostbuildInfoDescs[I];
  // The copies replace the caller's CPU arrays.
  if (Bottom) {
    Payload.Build.Inputs.DescsLayout = D3D12DDI_ELEMENTS_LAYOUT_ARRAY;
    Payload.Build.Inputs.pGeometryDescs = Payload.Geometries.data();
  }
  Payload.Build.pPostbuildInfoDescs = Payload.Postbuild.data();
  State->append(Command.release());
}

void APIENTRY asEmitPostbuildInfo(
    D3D12DDI_HCOMMANDLIST List,
    const D3D12DDIARG_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_0054
        *Args) {
  auto *State = recordingList(List);
  if (!State)
    return;
  HRESULT Result = !Args || !Args->NumSourceAccelerationStructures ||
                           !Args->pSourceAccelerationStructureData
                       ? E_INVALIDARG
                       : validatePostbuildDesc(Args->Desc);
  for (UINT I = 0;
       SUCCEEDED(Result) && I < Args->NumSourceAccelerationStructures; ++I)
    if (Args->pSourceAccelerationStructureData[I] %
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT)
      Result = E_INVALIDARG;
  if (FAILED(Result)) {
    reportObjectError(List, Result);
    return;
  }
  std::unique_ptr<RecordedCommand> Command;
  Result = allocateASCommand(
      State, Command, RecordedCommand::Kind::AccelerationStructurePostbuild, 0,
      1, Args->NumSourceAccelerationStructures);
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  auto &Payload = *Command->RayTracing;
  Payload.Postbuild[0] = Args->Desc;
  std::memcpy(Payload.Sources.data(), Args->pSourceAccelerationStructureData,
              sizeof(D3D12DDI_GPU_VIRTUAL_ADDRESS) *
                  Args->NumSourceAccelerationStructures);
  State->append(Command.release());
}

void APIENTRY
asCopy(D3D12DDI_HCOMMANDLIST List,
       const D3D12DDIARG_COPY_RAYTRACING_ACCELERATION_STRUCTURE_0054 *Args) {
  auto *State = recordingList(List);
  if (!State)
    return;
  constexpr UINT64 Alignment =
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;
  HRESULT Result =
      !Args || !Args->DestAccelerationStructureData ||
              !Args->SourceAccelerationStructureData ||
              Args->DestAccelerationStructureData % Alignment ||
              Args->SourceAccelerationStructureData % Alignment ||
              Args->Mode >
                  D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_DESERIALIZE
          ? E_INVALIDARG
          : S_OK;
  if (FAILED(Result)) {
    reportObjectError(List, Result);
    return;
  }
  std::unique_ptr<RecordedCommand> Command;
  Result = allocateASCommand(State, Command,
                             RecordedCommand::Kind::AccelerationStructureCopy,
                             0, 0, 0);
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  Command->RayTracing->Copy = *Args;
  State->append(Command.release());
}

bool rangesOverlap(UINT64 A, UINT64 ASize, UINT64 B, UINT64 BSize) {
  return A < B + BSize && B < A + ASize;
}

// The serialized size of a described blob: the header, an OMM block header
// for a BLAS with OMMs, its pointers and the engine payload.
UINT64 serializedASSize(const FeMeWarpRTBlobInfo &Info) {
  return SerializedASHeaderSize +
         (Info.PointerKind == 2 ? SerializedASBlockSize : 0) +
         Info.PointerCount * sizeof(D3D12DDI_GPU_VIRTUAL_ADDRESS) +
         Info.PayloadSize;
}

// Write one postbuild record for a validated blob at Desc.DestBuffer, entry
// Index of an emit array.
HRESULT writeASPostbuild(
    feme::probe::WarpBufferAccess &Access,
    const D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC_0054
        &Desc,
    UINT Index, const FeMeWarpRTBlobInfo &Info) {
  UINT64 Values[2] = {Info.UsedSize, 0};
  UINT64 Bytes = sizeof(UINT64);
  switch (Desc.InfoType) {
  case D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE:
  case D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE:
    // Compaction cannot shrink a FeMe blob further than its used size.
    break;
  case D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_TOOLS_VISUALIZATION:
    Values[0] = Info.VisualizationSize;
    break;
  case D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION:
    Values[0] = serializedASSize(Info);
    // Like stock WARP, a BLAS with OMMs reports its block count here.
    Values[1] = Info.PointerKind == 2 ? 1 : Info.PointerCount;
    Bytes = 2 * sizeof(UINT64);
    break;
  default:
    return E_INVALIDARG;
  }
  if (Index > (UINT64_MAX - Desc.DestBuffer) / Bytes)
    return E_INVALIDARG;
  UINT64 Address = Desc.DestBuffer + Index * Bytes;
  void *Data = nullptr;
  UINT64 Size = 0;
  HRESULT Result = Access.address(Address, Data, Size, true, Bytes,
                                  D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS);
  if (FAILED(Result))
    return Result;
  std::memcpy(Data, Values, Bytes);
  return S_OK;
}

// Describe the validated blob at Address in the AS state.
HRESULT describeAS(feme::probe::WarpBufferAccess &Access, UINT64 Address,
                   std::uint8_t *&Data, UINT64 &Size,
                   FeMeWarpRTBlobInfo &Info) {
  HRESULT Result = asRange(
      Access, Address,
      D3D12DDI_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, Data, Size);
  if (SUCCEEDED(Result))
    Result = FeMeWarpRTGetBlobInfo(Data, Size, &Info);
  return Result;
}

HRESULT executeASBuild(feme::probe::WarpBufferAccess &Access,
                       const AccelerationStructureCommand &Command) {
  const auto &Args = Command.Build;
  FeMeWarpBindingStorage<FeMeWarpRTGeometry> Geometries;
  feme::probe::WarpMemoryReservation Charge;
  bool Bottom = Args.Inputs.Type ==
                D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
  UINT Count = Bottom ? Args.Inputs.NumDescs : 0;
  HRESULT Result =
      Count ? Charge.reserve(SIZE_T(Count) * sizeof(FeMeWarpRTGeometry)) : S_OK;
  if (SUCCEEDED(Result) && !Geometries.allocate(Count))
    Result = E_OUTOFMEMORY;
  FeMeWarpRTBuildInputs Inputs;
  UINT64 Primitives = 0;
  if (SUCCEEDED(Result))
    Result = translateASInputs(Args.Inputs, Command.Geometries.data(), &Access,
                               Geometries.data(), Inputs, Primitives);
  // Admit the builder's transient working set: per-primitive bounds,
  // centroids, references and nodes.
  constexpr UINT64 BuilderBytesPerPrimitive = 320;
  feme::probe::WarpMemoryReservation Working;
  if (SUCCEEDED(Result))
    Result = Primitives > (std::numeric_limits<SIZE_T>::max() - 4096) /
                              BuilderBytesPerPrimitive
                 ? E_OUTOFMEMORY
                 : Working.reserve(static_cast<SIZE_T>(
                       4096 + Primitives * BuilderBytesPerPrimitive));
  std::uint8_t *Dest = nullptr;
  UINT64 DestSize = 0;
  if (SUCCEEDED(Result))
    Result = asRange(Access, Args.DestAccelerationStructureData,
                     D3D12DDI_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                     Dest, DestSize);
  const std::uint8_t *Source = nullptr;
  UINT64 SourceSize = 0;
  if (SUCCEEDED(Result) &&
      (Args.Inputs.Flags &
       D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE)) {
    UINT64 SourceAddress = Args.SourceAccelerationStructureData
                               ? Args.SourceAccelerationStructureData
                               : Args.DestAccelerationStructureData;
    std::uint8_t *Mapped = nullptr;
    FeMeWarpRTBlobInfo Info;
    Result = describeAS(Access, SourceAddress, Mapped, SourceSize, Info);
    // An update writes the source's used size; distinct ranges may not
    // overlap.
    if (SUCCEEDED(Result) &&
        SourceAddress != Args.DestAccelerationStructureData &&
        rangesOverlap(SourceAddress, Info.UsedSize,
                      Args.DestAccelerationStructureData, Info.UsedSize))
      Result = E_INVALIDARG;
    Source = Mapped;
  }
  auto Resolver = asResolver(Access);
  std::uint64_t Used = 0;
  if (SUCCEEDED(Result))
    Result = FeMeWarpRTBuild(&Inputs, Source, SourceSize, Dest, DestSize,
                             &Resolver, &Used);
  if (FAILED(Result) || !Args.NumPostbuildInfoDescs)
    return Result;
  // Inline postbuild info observes the completed build.
  std::atomic_thread_fence(std::memory_order_seq_cst);
  FeMeWarpRTBlobInfo Info;
  Result = FeMeWarpRTGetBlobInfo(Dest, DestSize, &Info);
  for (UINT I = 0; I < Args.NumPostbuildInfoDescs && SUCCEEDED(Result); ++I)
    Result = writeASPostbuild(Access, Command.Postbuild[I], 0, Info);
  return Result;
}

HRESULT executeASPostbuild(feme::probe::WarpBufferAccess &Access,
                           const AccelerationStructureCommand &Command) {
  HRESULT Result = S_OK;
  for (UINT I = 0; I < Command.Sources.size() && SUCCEEDED(Result); ++I) {
    std::uint8_t *Data = nullptr;
    UINT64 Size = 0;
    FeMeWarpRTBlobInfo Info;
    Result = describeAS(Access, Command.Sources[I], Data, Size, Info);
    if (SUCCEEDED(Result))
      Result = writeASPostbuild(Access, Command.Postbuild[0], I, Info);
  }
  return Result;
}

HRESULT executeASCopy(feme::probe::WarpBufferAccess &Access,
                      const AccelerationStructureCommand &Command) {
  const auto &Args = Command.Copy;
  UINT64 SourceAddress = Args.SourceAccelerationStructureData;
  UINT64 DestAddress = Args.DestAccelerationStructureData;
  std::uint8_t *Source = nullptr, *Dest = nullptr;
  UINT64 SourceSize = 0, DestSize = 0;
  if (Args.Mode ==
      D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_DESERIALIZE) {
    // The serialized form: the D3D header with FeMe's identifier, the BLAS
    // address list or an OPACITY_MICROMAPS block, and the engine payload.
    HRESULT Result = asRange(Access, SourceAddress,
                             D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                             Source, SourceSize, false);
    if (FAILED(Result))
      return Result;
    D3D12DDI_SERIALIZED_RAYTRACING_ACCELERATION_STRUCTURE_HEADER_0110 Header;
    if (SourceSize < sizeof(Header))
      return E_INVALIDARG;
    std::memcpy(&Header, Source, sizeof(Header));
    if (std::memcmp(&Header.DriverMatchingIdentifier.DriverOpaqueGUID,
                    FeMeWarpRTDriverMatchingGUID,
                    sizeof(FeMeWarpRTDriverMatchingGUID)) ||
        !FeMeWarpRTIsCompatibleVersion(
            Header.DriverMatchingIdentifier.DriverOpaqueVersioningData) ||
        Header.SerializedSizeInBytesIncludingHeader > SourceSize ||
        Header.SerializedSizeInBytesIncludingHeader < sizeof(Header))
      return E_INVALIDARG;
    UINT64 Total = Header.SerializedSizeInBytesIncludingHeader;
    UINT64 Count = 0, PointerOffset = sizeof(Header),
           PayloadOffset = sizeof(Header);
    if (Header.HeaderPostambleType ==
        D3D12DDI_SERIALIZED_RAYTRACING_ACCELERATION_STRUCTURE_HEADER_POSTAMBLE_TYPE_BLOCKS) {
      // FeMe writes at most one block, of OMM array addresses.
      for (UINT B = 0; B < Header.NumBlocks; ++B) {
        D3D12DDI_RAYTRACING_SERIALIZED_BLOCK_0110 Block;
        if (Total - PayloadOffset < sizeof(Block))
          return E_INVALIDARG;
        std::memcpy(&Block, Source + PayloadOffset, sizeof(Block));
        PayloadOffset += sizeof(Block);
        if (Block.Type !=
                D3D12DDI_RAYTRACING_SERIALIZED_BLOCK_TYPE_OPACITY_MICROMAPS ||
            Count ||
            Block.NumBlockPointersAfterHeader >
                (Total - PayloadOffset) / sizeof(UINT64))
          return E_INVALIDARG;
        Count = Block.NumBlockPointersAfterHeader;
        PointerOffset = PayloadOffset;
        PayloadOffset += Count * sizeof(UINT64);
      }
    } else if (
        Header.HeaderPostambleType ==
        D3D12DDI_SERIALIZED_RAYTRACING_ACCELERATION_STRUCTURE_HEADER_POSTAMBLE_TYPE_BOTTOM_LEVEL_POINTERS) {
      Count = Header.NumBottomLevelAccelerationStructurePointersAfterHeader;
      if (Count > (Total - PayloadOffset) / sizeof(UINT64))
        return E_INVALIDARG;
      PayloadOffset += Count * sizeof(UINT64);
    } else
      return E_INVALIDARG;
    UINT64 PayloadSize =
        Header.SerializedSizeInBytesIncludingHeader - PayloadOffset;
    Result = asRange(Access, DestAddress,
                     D3D12DDI_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                     Dest, DestSize);
    if (SUCCEEDED(Result) &&
        rangesOverlap(SourceAddress,
                      Header.SerializedSizeInBytesIncludingHeader, DestAddress,
                      Header.DeserializedSizeInBytes))
      Result = E_INVALIDARG;
    if (FAILED(Result))
      return Result;
    // The pointer list may be unaligned relative to nothing: the source is
    // 256-byte aligned and the header is 56 bytes.
    FeMeWarpBindingStorage<UINT64> Pointers;
    feme::probe::WarpMemoryReservation Charge;
    Result = Count > std::numeric_limits<SIZE_T>::max() / sizeof(UINT64)
                 ? E_OUTOFMEMORY
             : Count
                 ? Charge.reserve(static_cast<SIZE_T>(Count) * sizeof(UINT64))
                 : S_OK;
    if (SUCCEEDED(Result) && !Pointers.allocate(static_cast<SIZE_T>(Count)))
      Result = E_OUTOFMEMORY;
    if (FAILED(Result))
      return Result;
    if (Count)
      std::memcpy(Pointers.data(), Source + PointerOffset,
                  static_cast<SIZE_T>(Count) * sizeof(UINT64));
    std::uint64_t Written = 0;
    return FeMeWarpRTDeserialize(Source + PayloadOffset, PayloadSize,
                                 Pointers.data(), Count, Dest, DestSize,
                                 &Written);
  }
  FeMeWarpRTBlobInfo Info;
  HRESULT Result = describeAS(Access, SourceAddress, Source, SourceSize, Info);
  if (FAILED(Result))
    return Result;
  bool ToStructure =
      Args.Mode == D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE ||
      Args.Mode == D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT;
  Result = asRange(
      Access, DestAddress,
      ToStructure ? D3D12DDI_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE
                  : D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS,
      Dest, DestSize);
  if (FAILED(Result))
    return Result;
  UINT64 Serialized = serializedASSize(Info);
  UINT64 Written =
      ToStructure ? Info.UsedSize
      : Args.Mode ==
              D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_SERIALIZE
          ? Serialized
          : Info.VisualizationSize;
  if (rangesOverlap(SourceAddress, Info.UsedSize, DestAddress, Written))
    return E_INVALIDARG;
  std::uint64_t Copied = 0;
  switch (Args.Mode) {
  case D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE:
  case D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT:
    return FeMeWarpRTCopy(
        Source, SourceSize, Dest, DestSize,
        Args.Mode ==
            D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT,
        &Copied);
  case D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_SERIALIZE: {
    if (DestSize < Serialized)
      return E_INVALIDARG;
    D3D12DDI_SERIALIZED_RAYTRACING_ACCELERATION_STRUCTURE_HEADER_0110 Header{};
    std::memcpy(&Header.DriverMatchingIdentifier.DriverOpaqueGUID,
                FeMeWarpRTDriverMatchingGUID,
                sizeof(FeMeWarpRTDriverMatchingGUID));
    std::memcpy(Header.DriverMatchingIdentifier.DriverOpaqueVersioningData,
                FeMeWarpRTDriverMatchingVersion,
                sizeof(FeMeWarpRTDriverMatchingVersion));
    Header.SerializedSizeInBytesIncludingHeader = Serialized;
    Header.DeserializedSizeInBytes = Info.DeserializedSize;
    UINT64 PointerOffset = sizeof(Header);
    if (Info.PointerKind == 2) {
      Header.NumBlocks = 1;
      Header.HeaderPostambleType =
          D3D12DDI_SERIALIZED_RAYTRACING_ACCELERATION_STRUCTURE_HEADER_POSTAMBLE_TYPE_BLOCKS;
      D3D12DDI_RAYTRACING_SERIALIZED_BLOCK_0110 Block{};
      Block.Type = D3D12DDI_RAYTRACING_SERIALIZED_BLOCK_TYPE_OPACITY_MICROMAPS;
      Block.NumBlockPointersAfterHeader = Info.PointerCount;
      std::memcpy(Dest + PointerOffset, &Block, sizeof(Block));
      PointerOffset += sizeof(Block);
    } else {
      Header.NumBottomLevelAccelerationStructurePointersAfterHeader =
          static_cast<UINT>(Info.PointerCount);
      Header.HeaderPostambleType =
          D3D12DDI_SERIALIZED_RAYTRACING_ACCELERATION_STRUCTURE_HEADER_POSTAMBLE_TYPE_BOTTOM_LEVEL_POINTERS;
    }
    Result = FeMeWarpRTSerialize(
        Source, SourceSize,
        reinterpret_cast<std::uint64_t *>(Dest + PointerOffset),
        Info.PointerCount,
        Dest + PointerOffset + Info.PointerCount * sizeof(UINT64),
        Info.PayloadSize);
    if (SUCCEEDED(Result))
      std::memcpy(Dest, &Header, sizeof(Header));
    return Result;
  }
  case D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_VISUALIZATION_DECODE_FOR_TOOLS:
    return FeMeWarpRTVisualize(Source, SourceSize, DestAddress, Dest, DestSize);
  default:
    return E_INVALIDARG;
  }
}

HRESULT executeAccelerationStructure(feme::probe::WarpBufferAccess &Access,
                                     const RecordedCommand &Command) {
  const auto &Payload = *Command.RayTracing;
  HRESULT Result =
      Command.Type == RecordedCommand::Kind::AccelerationStructureBuild
          ? executeASBuild(Access, Payload)
      : Command.Type == RecordedCommand::Kind::AccelerationStructurePostbuild
          ? executeASPostbuild(Access, Payload)
          : executeASCopy(Access, Payload);
  if (FAILED(Result))
    std::fprintf(stderr,
                 "FeMe WARP acceleration structure command failed (0x%08lx)\n",
                 static_cast<unsigned long>(Result));
  // Later commands observe the written structure or records.
  std::atomic_thread_fence(std::memory_order_seq_cst);
  return Result;
}

HRESULT executeRecording(CommandQueue *State,
                         const ImmutableRecording *Recording,
                         feme::probe::WarpExecutionBatch &Batch) {
  if (FAILED(Batch.status()))
    return Batch.status();
  HRESULT Result = S_OK;
  bool Predicated = false;
  // Only commands write shadows or tile memory, so a barrier with no command
  // since the previous synchronization has nothing to make visible.
  bool TiledPending = true;
  // The runtime fences an AtomicCopyBuffer's dependent resources with ranged
  // barriers just before the copy. Stock reads them in place, so CPU writes
  // made before the atomic read must be visible; reload them after it too.
  std::vector<D3D12DDI_HRESOURCE> AtomicDependents;
  for (const auto *Command = Recording->Commands.First;
       Command && SUCCEEDED(Result); Command = Command->Next) {
    Result = State->Owner->QueueRemovalResult.load();
    if (FAILED(Result))
      break;
    if (Command->Type != RecordedCommand::Kind::Barrier)
      TiledPending = true;
    if (Command->Type != RecordedCommand::Kind::Barrier &&
        Command->Type != RecordedCommand::Kind::AtomicCopy)
      AtomicDependents.clear();
    // Mapping updates take the pageable lock before any resource access.
    if (Command->Type == RecordedCommand::Kind::TileMapping) {
      Result = feme::probe::applyWarpTileMapping(State->Owner, Batch,
                                                 *Command->Mapping);
      continue;
    }
    feme::probe::WarpBufferAccess Access(State->Owner, &Batch);
    if (Command->Type == RecordedCommand::Kind::ViewInstanceMask) {
      State->ViewInstanceMask = Command->ImmediateValue;
      continue;
    }
    if (Command->Type == RecordedCommand::Kind::Predication) {
      Predicated = false;
      if (Command->Predicate.Resource.pDrvPrivate) {
        void *Data = nullptr;
        Result =
            Access.range(Command->Predicate.Resource, Command->Predicate.Offset,
                         sizeof(UINT64), Data, false, true,
                         D3D12DDI_RESOURCE_STATE_INDIRECT_ARGUMENT);
        if (FAILED(Result))
          continue;
        UINT64 Value = 0;
        std::memcpy(&Value, Data, sizeof(Value));
        Predicated =
            Command->Predicate.Operation == D3D12DDI_PREDICATION_OP_EQUAL_ZERO
                ? Value == 0
                : Value != 0;
      }
      continue;
    }
    // Query commands, like barriers, are not affected by predication.
    if (Command->Type == RecordedCommand::Kind::Timestamp ||
        Command->Type == RecordedCommand::Kind::BeginQuery ||
        Command->Type == RecordedCommand::Kind::EndQuery ||
        Command->Type == RecordedCommand::Kind::ResolveQueries) {
      auto *Data = Command->Queries;
      void *Destination = nullptr;
      LARGE_INTEGER Counter{};
      if (Command->Type == RecordedCommand::Kind::Timestamp) {
        if (!QueryPerformanceCounter(&Counter))
          Result = lastWindowsError();
      } else if (Command->Type == RecordedCommand::Kind::ResolveQueries)
        Result = Access.range(Command->Destination.BaseAddress.UMD.hResource,
                              Command->Destination.BaseAddress.UMD.Offset,
                              UINT64(Command->QueryCount) * Data->resultSize(),
                              Destination, false, true,
                              D3D12DDI_RESOURCE_STATE_COPY_DEST);
      if (FAILED(Result))
        continue;
      const auto &Graphics = State->GraphicsStatistics;
      UINT64 IntervalValue = Data->Occlusion ? Graphics.PassedSamples : 0;
      D3D12DDI_QUERY_DATA_PIPELINE_STATISTICS1 PipelineValue{};
      if (Data->Statistics)
        PipelineValue = {Graphics.IAVertices,       Graphics.IAPrimitives,
                         Graphics.VSInvocations,    Graphics.GSInvocations,
                         Graphics.GSPrimitives,     Graphics.CInvocations,
                         Graphics.CPrimitives,      Graphics.PSInvocations,
                         Graphics.HSInvocations,    Graphics.DSInvocations,
                         State->ComputeInvocations, Graphics.ASInvocations,
                         Graphics.MSInvocations,    Graphics.MSPrimitives};
      UINT64 StorageValue = 0;
      if (Data->StreamOutput &&
          (Command->Type == RecordedCommand::Kind::BeginQuery ||
           Command->Type == RecordedCommand::Kind::EndQuery)) {
        const auto &Counters = State->StreamOutputStatistics
                                   [Command->QueryType -
                                    D3D12DDI_QUERY_TYPE_SO_STATISTICS_STREAM0];
        IntervalValue = Counters.PrimitivesWritten;
        StorageValue = Counters.PrimitivesStorageNeeded;
      }
      AcquireSRWLockExclusive(&Data->Lock);
      if (Command->Type == RecordedCommand::Kind::BeginQuery) {
        auto &Slot = Data->Slots[Command->FirstQuery];
        if (Slot.Active)
          Result = E_INVALIDARG;
        else {
          Slot = {IntervalValue, false, true, Command->QueryType, StorageValue};
          if (Data->Statistics)
            Data->Pipeline[Command->FirstQuery] = PipelineValue;
          if (Data->Statistics || Data->Occlusion)
            ++State->ActiveGraphicsQueries;
        }
      } else if (Command->Type == RecordedCommand::Kind::EndQuery) {
        auto &Slot = Data->Slots[Command->FirstQuery];
        if (!Slot.Active || Slot.Type != Command->QueryType)
          Result = E_INVALIDARG;
        else {
          UINT64 Value = IntervalValue - Slot.Value;
          if (Command->QueryType == D3D12DDI_QUERY_TYPE_BINARY_OCCLUSION)
            Value = Value != 0;
          if (Data->Statistics) {
            auto &Begin = Data->Pipeline[Command->FirstQuery];
            Begin = {PipelineValue.IAVertices - Begin.IAVertices,
                     PipelineValue.IAPrimitives - Begin.IAPrimitives,
                     PipelineValue.VSInvocations - Begin.VSInvocations,
                     PipelineValue.GSInvocations - Begin.GSInvocations,
                     PipelineValue.GSPrimitives - Begin.GSPrimitives,
                     PipelineValue.CInvocations - Begin.CInvocations,
                     PipelineValue.CPrimitives - Begin.CPrimitives,
                     PipelineValue.PSInvocations - Begin.PSInvocations,
                     PipelineValue.HSInvocations - Begin.HSInvocations,
                     PipelineValue.DSInvocations - Begin.DSInvocations,
                     PipelineValue.CSInvocations - Begin.CSInvocations,
                     PipelineValue.ASInvocations - Begin.ASInvocations,
                     PipelineValue.MSInvocations - Begin.MSInvocations,
                     PipelineValue.MSPrimitives - Begin.MSPrimitives};
          }
          Slot = {Value, true, false, Command->QueryType,
                  StorageValue - Slot.Storage};
          if (Data->Statistics || Data->Occlusion)
            --State->ActiveGraphicsQueries;
        }
      } else if (Command->Type == RecordedCommand::Kind::Timestamp)
        Data->Slots[Command->FirstQuery] = {
            static_cast<UINT64>(Counter.QuadPart), true};
      else {
        for (UINT I = 0; I < Command->QueryCount; ++I)
          if (!Data->Slots[Command->FirstQuery + I].Initialized ||
              Data->Slots[Command->FirstQuery + I].Type != Command->QueryType) {
            Result = E_INVALIDARG;
            break;
          }
        if (SUCCEEDED(Result))
          for (UINT I = 0; I < Command->QueryCount; ++I) {
            auto *Target = static_cast<char *>(Destination) +
                           UINT64(I) * Data->resultSize();
            if (Data->Statistics) {
              std::memcpy(Target, &Data->Pipeline[Command->FirstQuery + I],
                          Data->resultSize());
            } else if (Data->StreamOutput) {
              D3D12DDI_QUERY_DATA_SO_STATISTICS Statistics{};
              Statistics.NumPrimitivesWritten =
                  Data->Slots[Command->FirstQuery + I].Value;
              Statistics.PrimitivesStorageNeeded =
                  Data->Slots[Command->FirstQuery + I].Storage;
              std::memcpy(Target, &Statistics, sizeof(Statistics));
            } else
              std::memcpy(Target, &Data->Slots[Command->FirstQuery + I].Value,
                          sizeof(UINT64));
          }
      }
      ReleaseSRWLockExclusive(&Data->Lock);
      continue;
    }
    if (Command->Type == RecordedCommand::Kind::Barrier) {
      // CPU resource layouts do not change. A full fence for either split
      // transition half conservatively orders the serial executor.
      void *Data = nullptr;
      if (Command->EnhancedBarrier) {
        D3D12DDI_HRESOURCE Resource{};
        Result = enhancedBarrier(Access, Command->Enhanced, Resource);
      } else if (Command->BarrierResource.pDrvPrivate)
        Result = Access.resourceRange(Command->BarrierResource, 0, 0, Data);
      if (SUCCEEDED(Result) && !Command->EnhancedBarrier &&
          Command->Barrier.Type == D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION)
        Result = Access.executeTransition(Command->Barrier.Transition,
                                          Command->Barrier.Flags);
      if (SUCCEEDED(Result) && Command->BarrierResource.pDrvPrivate &&
          !Command->EnhancedBarrier &&
          Command->Barrier.Type == D3D12DDI_RESOURCE_BARRIER_TYPE_0022_RANGED)
        Result = Access.validateBarrierRange(
            Command->BarrierResource, Command->Barrier.Ranged.Subresource,
            Command->Barrier.Ranged.Range);
      if (SUCCEEDED(Result)) {
        // Aliased tiles become visible through other resources here.
        if (TiledPending) {
          Access.synchronizeTiled();
          TiledPending = false;
        }
        // Ranged barriers acquire the CPU's writes to mapped tiles, such as
        // AtomicCopyBuffer dependent resources.
        bool Ranged =
            Command->EnhancedBarrier
                ? Command->Enhanced.Type == D3D12DDI_BARRIER_TYPE_RANGED
                : Command->Barrier.Type ==
                      D3D12DDI_RESOURCE_BARRIER_TYPE_0022_RANGED;
        if (Ranged) {
          D3D12DDI_HRESOURCE Dependent =
              Command->EnhancedBarrier
                  ? Command->Enhanced.RangedBarrier.hResource
                  : Command->BarrierResource;
          Access.acquireTiled(Dependent);
          if (Dependent.pDrvPrivate)
            AtomicDependents.push_back(Dependent);
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
      }
      continue;
    }
    // Like stock, predication does not apply to acceleration-structure work.
    if (Command->Type == RecordedCommand::Kind::AccelerationStructureBuild ||
        Command->Type ==
            RecordedCommand::Kind::AccelerationStructurePostbuild ||
        Command->Type == RecordedCommand::Kind::AccelerationStructureCopy) {
      Result = executeAccelerationStructure(Access, *Command);
      continue;
    }
    if (Predicated)
      continue;
    if (Command->Type == RecordedCommand::Kind::CopyTiles) {
      Result = Access.copyTiles(
          Command->TiledResource, Command->TileStart, Command->TileSize,
          Command->Destination.BaseAddress.UMD.hResource,
          Command->Destination.BaseAddress.UMD.Offset, Command->TileFlags);
      continue;
    }
    if (Command->Type == RecordedCommand::Kind::FeedbackTranscode) {
      Result = executeFeedbackTranscode(Access, *Command);
      continue;
    }
    if (Command->Type == RecordedCommand::Kind::UAVClear) {
      Result = executeUAVClear(Access, *Command->Clear);
      continue;
    }
    if (Command->Type == RecordedCommand::Kind::TargetClear) {
      Result = executeTargetClear(Access, *Command->Graphics);
      continue;
    }
    if (Command->Type == RecordedCommand::Kind::DepthClear) {
      Result = executeDepthClear(Access, *Command->Graphics);
      continue;
    }
    if (Command->Type == RecordedCommand::Kind::Draw) {
      Result = executeDraw(State, Access, *Command);
      continue;
    }
    if (Command->Type == RecordedCommand::Kind::IndirectDraw) {
      UINT Count = 0;
      void *Arguments = nullptr;
      Result = indirectArguments(Access, *Command, Count, Arguments);
      for (UINT I = 0; I < Count && SUCCEEDED(Result); ++I)
        Result = executeDraw(State, Access, *Command,
                             static_cast<const char *>(Arguments) +
                                 UINT64(I) * Command->ByteStride,
                             I);
      continue;
    }
    if (Command->Type == RecordedCommand::Kind::ImmediateWrite) {
      void *Data = nullptr;
      UINT64 Size = 0;
      Result =
          Access.address(Command->ImmediateAddress, Data, Size, false,
                         sizeof(UINT32), D3D12DDI_RESOURCE_STATE_COPY_DEST);
      if (SUCCEEDED(Result) && Size < sizeof(UINT32))
        Result = E_INVALIDARG;
      if (SUCCEEDED(Result)) {
        // Serial execution provides legal stronger ordering for both markers.
        if (Command->ImmediateMode !=
            D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_DEFAULT)
          std::atomic_thread_fence(std::memory_order_seq_cst);
        std::memcpy(Data, &Command->ImmediateValue, sizeof(UINT32));
        if (Command->ImmediateMode !=
            D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_DEFAULT)
          std::atomic_thread_fence(std::memory_order_seq_cst);
      }
      continue;
    }
#ifdef FEME_WARP_DDI_0122
    if (Command->Type == RecordedCommand::Kind::ConvertLinearAlgebraMatrix) {
      Result = linalg::executeConversion(Access, Command->LinearAlgebra);
      continue;
    }
#endif
    if (Command->Type == RecordedCommand::Kind::DispatchGraph) {
      Result = executeDispatchGraph(State, Access, Command);
      if (SUCCEEDED(Result))
        ++DispatchesExecuted;
      continue;
    }
    const bool Rays =
        Command->Type == RecordedCommand::Kind::DispatchRays ||
        Command->Type == RecordedCommand::Kind::IndirectDispatchRays;
    if (Command->Type == RecordedCommand::Kind::Dispatch ||
        Command->Type == RecordedCommand::Kind::IndirectDispatch || Rays) {
      DispatchWorkspaceAccess WorkspaceAccess(Command->Workspace);
      DispatchBindings Local;
      auto &Prepared =
          Command->Workspace ? Command->Workspace->Prepared : Local;
      std::memcpy(Prepared.Dispatch.GroupCount, Command->Dispatch.GroupCount,
                  sizeof(Prepared.Dispatch.GroupCount));
      UINT Count = 1;
      void *Arguments = nullptr;
      if (SUCCEEDED(Result) &&
          (Command->Type == RecordedCommand::Kind::IndirectDispatch ||
           Command->Type == RecordedCommand::Kind::IndirectDispatchRays))
        Result = indirectArguments(Access, *Command, Count, Arguments);
      for (UINT I = 0; I < Count && SUCCEEDED(Result); ++I) {
        const char *Argument = Arguments
                                   ? static_cast<const char *>(Arguments) +
                                         UINT64(I) * Command->ByteStride
                                   : nullptr;
        Result =
            resolveDispatchBindings(State, Command, Access, Prepared, Argument);
        if (FAILED(Result))
          break;
        auto RaysArgs = Command->Rays;
        if (Arguments && Rays) {
          applyIndirectConstants(Prepared.RootConstants.data(),
                                 Command->IndirectLayout, Argument, I);
          std::memcpy(&RaysArgs,
                      Argument + Command->IndirectLayout.DispatchOffset,
                      sizeof(RaysArgs));
        } else if (Arguments) {
          applyIndirectConstants(Prepared.RootConstants.data(),
                                 Command->IndirectLayout, Argument, I);
          std::memcpy(Prepared.Dispatch.GroupCount,
                      Argument + Command->IndirectLayout.DispatchOffset,
                      sizeof(Prepared.Dispatch.GroupCount));
          if (!dispatchInRange(Prepared.Dispatch.GroupCount[0],
                               Prepared.Dispatch.GroupCount[1],
                               Prepared.Dispatch.GroupCount[2]))
            Result = E_INVALIDARG;
        }
        FeMeWarpDispatchRaysDesc RayDesc;
        RayRecordBindings Records;
        Prepared.Dispatch.Rays = nullptr;
        if (SUCCEEDED(Result) && Rays) {
          Result = rayTables(Access, RaysArgs, RayDesc);
          if (SUCCEEDED(Result))
            Result = prepareRayRecords(State, *Command, Access, Prepared,
                                       RayDesc, Records);
          Prepared.Dispatch.Rays = &RayDesc;
        }
        if (SUCCEEDED(Result))
          Result = dispatchRecordedCompute(*Command, Prepared.Dispatch);
        Prepared.Dispatch.Rays = nullptr;
        if (SUCCEEDED(Result) && Rays) {
          ++DispatchesExecuted;
        } else if (SUCCEEDED(Result)) {
          UINT64 Invocations = Command->ThreadsPerGroup;
          for (UINT Dimension : Prepared.Dispatch.GroupCount)
            Invocations *= Dimension;
          State->ComputeInvocations += Invocations;
          ++DispatchesExecuted;
        }
      }
      continue;
    }
    void *Destination = nullptr, *Source = nullptr;
    const bool Resolve = Command->Type == RecordedCommand::Kind::Resolve;
    const bool ResolveStates = Resolve || Command->ResolveStates;
    Result = Access.resourceRange(
        Command->Destination.BaseAddress.UMD.hResource,
        Command->Destination.BaseAddress.UMD.Offset,
        UINT64(Command->CopySlices - 1) * Command->DestinationSlicePitch +
            UINT64(Command->CopyRows - 1) * Command->DestinationRowPitch +
            Command->Bytes,
        Destination, true,
        ResolveStates ? D3D12DDI_RESOURCE_STATE_RESOLVE_DEST
                      : D3D12DDI_RESOURCE_STATE_COPY_DEST);
    if (SUCCEEDED(Result))
      Result = Access.resourceRange(
          Command->Source.BaseAddress.UMD.hResource,
          Command->Source.BaseAddress.UMD.Offset,
          UINT64(Command->CopySlices - 1) * Command->SourceSlicePitch +
              UINT64(Command->CopyRows - 1) * Command->SourceRowPitch +
              (Command->SourceBytes ? Command->SourceBytes : Command->Bytes),
          Source, true,
          ResolveStates ? D3D12DDI_RESOURCE_STATE_RESOLVE_SOURCE
                        : D3D12DDI_RESOURCE_STATE_COPY_SOURCE);
    if (SUCCEEDED(Result) && Resolve) {
      FeMeWarpResolveDesc Desc;
      Desc.Format = Command->ResolveFormat;
      Desc.Mode = Command->ResolveMode;
      Desc.SampleCount = Command->ResolveSamples;
      Desc.Width = Command->ResolveWidth;
      Desc.Height = Command->CopyRows;
      Desc.SourceRowPitch = Command->SourceRowPitch;
      Desc.DestinationRowPitch = Command->DestinationRowPitch;
      Desc.Source = static_cast<const std::uint8_t *>(Source);
      Desc.Destination = static_cast<std::uint8_t *>(Destination);
      Result = FeMeWarpResolveTexels(&Desc);
      if (SUCCEEDED(Result))
        ++CopiesExecuted;
      continue;
    }
    if (SUCCEEDED(Result)) {
      if (Command->Type == RecordedCommand::Kind::AtomicCopy) {
        if (reinterpret_cast<UINT_PTR>(Source) % Command->Bytes ||
            reinterpret_cast<UINT_PTR>(Destination) % Command->Bytes) {
          Result = E_INVALIDARG;
          continue;
        }
        // Publish the primary element atomically after preceding payload
        // commands and their unpredicated ranged cache fences.
        if (Command->Bytes == sizeof(UINT32))
          InterlockedExchange(static_cast<volatile LONG *>(Destination),
                              InterlockedCompareExchange(
                                  static_cast<volatile LONG *>(Source), 0, 0));
        else
          InterlockedExchange64(
              static_cast<volatile LONG64 *>(Destination),
              InterlockedCompareExchange64(
                  static_cast<volatile LONG64 *>(Source), 0, 0));
        for (D3D12DDI_HRESOURCE Dependent : AtomicDependents)
          Access.acquireTiled(Dependent);
        AtomicDependents.clear();
        ++CopiesExecuted;
        continue;
      }
      for (UINT Slice = 0; Slice < Command->CopySlices; ++Slice)
        for (UINT Row = 0; Row < Command->CopyRows; ++Row) {
          auto *DstRow = static_cast<unsigned char *>(Destination) +
                         UINT64(Slice) * Command->DestinationSlicePitch +
                         UINT64(Row) * Command->DestinationRowPitch;
          const auto *SrcRow = static_cast<const unsigned char *>(Source) +
                               UINT64(Slice) * Command->SourceSlicePitch +
                               UINT64(Row) * Command->SourceRowPitch;
          if (!Command->Texels) {
            std::memmove(DstRow, SrcRow, static_cast<SIZE_T>(Command->Bytes));
            continue;
          }
          for (UINT Texel = 0; Texel < Command->Texels; ++Texel) {
            auto *To = DstRow + UINT64(Texel) * Command->DestinationTexelStride;
            std::memmove(To,
                         SrcRow + UINT64(Texel) * Command->SourceTexelStride,
                         Command->TexelBytes);
            std::memset(To + Command->TexelBytes, 0, Command->TexelZeroBytes);
          }
        }
      ++CopiesExecuted;
    }
  }
  return Result;
}

void failQueue(CommandQueue *State, HRESULT Result) {
  HRESULT Wake = feme::probe::retainWarpQueueFailure(State->Owner, Result);
  if (FAILED(Wake))
    reportError({State->Owner}, Wake);
  HRESULT Expected = S_OK;
  if (State->Failure.compare_exchange_strong(Expected, Result)) {
    std::fprintf(stderr, "FeMe queue execution failed: 0x%08lx\n",
                 static_cast<unsigned long>(Result));
    reportError({State->Owner}, State->Owner->QueueRemovalResult.load());
  }
}

UINT64 cancelQueueWork(CommandQueue *State) {
  CommandObjectAccess Access;
  AcquireSRWLockExclusive(&State->Lock);
  cancelQueueRecordings(State);
  State->Completed = State->Submitted;
  UINT64 Value = State->Completed;
  ReleaseSRWLockExclusive(&State->Lock);
  return Value;
}

HRESULT signalQueueDone(CommandQueue *State, UINT64 Value) {
  std::atomic_thread_fence(std::memory_order_seq_cst);
  D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU Signal{};
  Signal.ObjectCount = 1;
  Signal.ObjectHandleArray = &State->DoneFence;
  Signal.FenceValueArray = &Value;
  return checkedCallbackResult(
      State->Owner,
      State->Owner->KTCallbacks->pfnSignalSynchronizationObjectFromCpuCb(
          State->Owner->RTDevice, &Signal));
}

DWORD WINAPI runQueue(void *Argument) {
  auto *State = static_cast<CommandQueue *>(Argument);
  std::optional<feme::probe::WarpExecutionBatch> Batch;
  for (;;) {
    AcquireSRWLockExclusive(&State->Lock);
    while (State->Completed == State->Submitted && !State->Stopping) {
      if (!SleepConditionVariableSRW(&State->WorkAvailable, &State->Lock,
                                     INFINITE, 0)) {
        HRESULT Result = lastWindowsError();
        State->Stopping = true;
        ReleaseSRWLockExclusive(&State->Lock);
        failQueue(State, Result);
        cancelQueueWork(State);
        return 0;
      }
    }
    if (State->Completed == State->Submitted) {
      ReleaseSRWLockExclusive(&State->Lock);
      return 0;
    }
    UINT64 Previous = State->Completed;
    UINT64 Target = Previous + 1;
    ReleaseSRWLockExclusive(&State->Lock);

    auto *Owner = State->Owner;
    HRESULT Result = Owner->QueueRemovalResult.load();
    if (SUCCEEDED(Result))
      Result = State->Failure.load();
    if (SUCCEEDED(Result)) {
      D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU Wait{};
      Wait.ObjectCount = 1;
      Wait.ObjectHandleArray = &State->ReadyFence;
      Wait.FenceValueArray = &Target;
      Wait.hAsyncEvent = State->ReadyEvent;
      Result = checkedCallbackResult(
          Owner, Owner->KTCallbacks->pfnWaitForSynchronizationObjectFromCpuCb(
                     Owner->RTDevice, &Wait));
    }
    if (SUCCEEDED(Result)) {
      HANDLE Events[] = {State->RemovalEvent, State->ReadyEvent};
      DWORD Wait = WaitForMultipleObjects(2, Events, FALSE, INFINITE);
      if (Wait == WAIT_OBJECT_0)
        Result = Owner->QueueRemovalResult.load();
      else if (Wait != WAIT_OBJECT_0 + 1)
        Result = Wait == WAIT_FAILED ? lastWindowsError() : E_UNEXPECTED;
    }
    UINT64 Ready = 0;
    SubmissionCell *Cell = nullptr;
    bool EndsBatch = false;
    if (SUCCEEDED(Result)) {
      Ready = *State->ReadyValue;
      if (Ready <= Previous || Ready == std::numeric_limits<UINT64>::max())
        Result = DXGI_ERROR_DEVICE_REMOVED;
      else {
        // Each positive delta names a cell and the Execute batch boundary.
        UINT64 Encoded = Ready - Previous - 1;
        EndsBatch = Encoded & 1;
        CommandObjectAccess Access;
        AcquireSRWLockExclusive(&State->Lock);
        Cell = State->Cells;
        while (Cell && Cell->Identity != Encoded / 2)
          Cell = Cell->QueueNext;
        if (!Cell || !Cell->Pending || Ready > State->Submitted)
          Result = DXGI_ERROR_DEVICE_REMOVED;
        ReleaseSRWLockExclusive(&State->Lock);
      }
    }
    if (SUCCEEDED(Result)) {
      if (!Batch)
        Batch.emplace(Owner, State->Flags == D3D12DDI_COMMAND_QUEUE_FLAG_COPY);
      Result = executeRecording(State, Cell->Recording, *Batch);
    }
    if (EndsBatch || FAILED(Result))
      Batch.reset();
    if (FAILED(Result)) {
      failQueue(State, Result);
      Ready = cancelQueueWork(State);
    } else {
      CommandObjectAccess Access;
      AcquireSRWLockExclusive(&State->Lock);
      State->Completed = Ready;
      if (!--Cell->Pending)
        releaseRecording(Cell->Recording);
      ReleaseSRWLockExclusive(&State->Lock);
    }
    HRESULT Signaled = signalQueueDone(State, Ready);
    if (FAILED(Signaled)) {
      failQueue(State, Signaled);
      Batch.reset();
      UINT64 Last = cancelQueueWork(State);
      if (Last != Ready) {
        HRESULT Cleanup = signalQueueDone(State, Last);
        if (FAILED(Cleanup))
          failQueue(State, Cleanup);
      }
      return 0;
    }
    if (FAILED(Result))
      return 0;
  }
}

void APIENTRY executeLists(D3D12DDI_HCOMMANDQUEUE Queue, UINT Count,
                           const D3D12DDI_HCOMMANDLIST *Lists) {
  // The runtime keeps the queue alive across the submission callback.
  auto *State = lookupCommandQueue(Queue);
  if (!State || (Count && !Lists)) {
    reportError({State ? State->Owner : nullptr}, E_INVALIDARG);
    return;
  }
  if (!Count)
    return;
  HRESULT Result = S_OK;
  {
    CommandObjectAccess Access;
    AcquireSRWLockExclusive(&State->Lock);
    UINT64 Final = State->Submitted;
    for (UINT I = 0; I < Count; ++I) {
      auto *List = *findCommandList(Lists[I]);
      if (!List || List->Owner != State->Owner || List->Open ||
          FAILED(List->RecordingError) ||
          List->Type != D3D12DDI_COMMAND_LIST_TYPE_DIRECT ||
          List->Flags != State->Flags || !List->Epoch || !List->Epoch->Alive ||
          List->Generation != List->Epoch->Generation || !List->Closed) {
        Result = E_INVALIDARG;
        break;
      }
      auto *Cell = findSubmissionCell(State, List->Closed);
      if (!Cell) {
        Result = E_UNEXPECTED;
        break;
      }
      UINT64 Delta = Cell->Identity * 2 + (I == Count - 1) + 1;
      if (Delta >= std::numeric_limits<UINT64>::max() - Final ||
          (!Cell->Pending &&
           List->Closed->References == std::numeric_limits<UINT64>::max())) {
        Result = E_UNEXPECTED;
        break;
      }
      Final += Delta;
    }
    if (FAILED(Result)) {
      ReleaseSRWLockExclusive(&State->Lock);
      Access.unlock();
      reportError({State->Owner}, Result);
      return;
    }
    Result = State->Owner->QueueRemovalResult.load();
    if (SUCCEEDED(Result))
      Result = State->Failure.load();
    if (SUCCEEDED(Result) && State->Stopping)
      Result = E_UNEXPECTED;
    auto *Owner = State->Owner;
    for (UINT I = 0; I < Count && SUCCEEDED(Result); ++I) {
      auto *Recording =
          static_cast<CommandList *>(Lists[I].pDrvPrivate)->Closed;
      auto *Cell = findSubmissionCell(State, Recording);
      if (!Cell->Pending++)
        ++Recording->References;
      State->Submitted += Cell->Identity * 2 + (I == Count - 1) + 1;
      UINT64 Value = State->Submitted;
      // Done keeps each next Ready identity stable until CPU completion.
      D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU Signal{};
      Signal.hContext = State->Context;
      Signal.ObjectCount = 1;
      Signal.ObjectHandleArray = &State->ReadyFence;
      Signal.MonitoredFenceValueArray = &Value;
      Result = checkedCallbackResult(
          Owner, Owner->KTCallbacks->pfnSignalSynchronizationObjectFromGpuCb(
                     Owner->RTDevice, &Signal));
      if (SUCCEEDED(Result)) {
        D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU Wait{};
        Wait.hContext = State->Context;
        Wait.ObjectCount = 1;
        Wait.ObjectHandleArray = &State->DoneFence;
        Wait.MonitoredFenceValueArray = &Value;
        Result = checkedCallbackResult(
            Owner, Owner->KTCallbacks->pfnWaitForSynchronizationObjectFromGpuCb(
                       Owner->RTDevice, &Wait));
      }
    }
    WakeConditionVariable(&State->WorkAvailable);
    ReleaseSRWLockExclusive(&State->Lock);
  }
  if (FAILED(Result))
    failQueue(State, Result);
}

// Queue one admitted tile-mapping operation as its own execution batch, in
// submission order with the queue's lists. Admission or validation failures
// use the device error channel, like stock, and leave the queue usable.
void submitTileMapping(CommandQueue *State,
                       std::unique_ptr<feme::probe::WarpTileMappingOp> Op) {
  std::unique_ptr<RecordedCommand> Command;
  HRESULT Result = allocateRecordedCommand(Command);
  feme::probe::WarpMemoryReservation Charge;
  if (SUCCEEDED(Result))
    Result = Charge.reserve(sizeof(ImmutableRecording));
  ImmutableRecording *Recording = nullptr;
  if (SUCCEEDED(Result)) {
    Recording = new (std::nothrow) ImmutableRecording;
    if (!Recording)
      Result = E_OUTOFMEMORY;
  }
  if (FAILED(Result)) {
    reportError({State->Owner}, Result);
    return;
  }
  Recording->Charge.swap(Charge);
  Command->Type = RecordedCommand::Kind::TileMapping;
  Command->Mapping = std::move(Op);
  Recording->Commands.First = Recording->Commands.Last = Command.release();
  {
    CommandObjectAccess Access;
    AcquireSRWLockExclusive(&State->Lock);
    Result = createSubmissionCell(State, Recording);
    if (FAILED(Result)) {
      ReleaseSRWLockExclusive(&State->Lock);
      releaseRecording(Recording);
      Access.unlock();
      reportError({State->Owner}, Result);
      return;
    }
    auto *Cell = findSubmissionCell(State, Recording);
    if (Cell->Identity * 2 + 2 >=
        std::numeric_limits<UINT64>::max() - State->Submitted)
      Result = E_UNEXPECTED;
    if (SUCCEEDED(Result))
      Result = State->Owner->QueueRemovalResult.load();
    if (SUCCEEDED(Result))
      Result = State->Failure.load();
    if (SUCCEEDED(Result) && State->Stopping)
      Result = E_UNEXPECTED;
    if (FAILED(Result)) {
      ReleaseSRWLockExclusive(&State->Lock);
      releaseRecording(Recording);
      Access.unlock();
      reportError({State->Owner}, Result);
      return;
    }
    auto *Owner = State->Owner;
    Cell->Pending = 1;
    ++Recording->References;
    State->Submitted += Cell->Identity * 2 + 2;
    UINT64 Value = State->Submitted;
    D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU Signal{};
    Signal.hContext = State->Context;
    Signal.ObjectCount = 1;
    Signal.ObjectHandleArray = &State->ReadyFence;
    Signal.MonitoredFenceValueArray = &Value;
    Result = checkedCallbackResult(
        Owner, Owner->KTCallbacks->pfnSignalSynchronizationObjectFromGpuCb(
                   Owner->RTDevice, &Signal));
    if (SUCCEEDED(Result)) {
      D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU Wait{};
      Wait.hContext = State->Context;
      Wait.ObjectCount = 1;
      Wait.ObjectHandleArray = &State->DoneFence;
      Wait.MonitoredFenceValueArray = &Value;
      Result = checkedCallbackResult(
          Owner, Owner->KTCallbacks->pfnWaitForSynchronizationObjectFromGpuCb(
                     Owner->RTDevice, &Wait));
    }
    WakeConditionVariable(&State->WorkAvailable);
    ReleaseSRWLockExclusive(&State->Lock);
    releaseRecording(Recording);
  }
  if (FAILED(Result))
    failQueue(State, Result);
}

// The runtime presents a swap-chain buffer through the queue's kernel
// context. Every single-sample 2D texture is one linear KM allocation that the
// kernel presents in place, so like stock WARP on its software GPU a present
// adds no list work: the context's GPU wait for the queue worker, queued by
// each execution, orders the kernel present after the work executed before
// it. D3D12 sends only Blt presents. Redirected (DWM) presents into a
// destination need the KMD's present handshake, which FeMe does not implement.
void APIENTRY presentList(D3D12DDI_HCOMMANDLIST List,
                          D3D12DDI_HCOMMANDQUEUE Queue,
                          const D3D12DDIARG_PRESENT_0001 *Args,
                          D3D12DDI_PRESENT_0051 *Out,
                          D3D12DDI_PRESENT_CONTEXTS_0051 *Contexts,
                          D3D12DDI_PRESENT_HWQUEUES_0051 *Queues) {
  if (Out)
    *Out = {};
  auto *State = lookupCommandList(List);
  auto *Target = lookupCommandQueue(Queue);
  if (!State) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  HRESULT Result = E_INVALIDARG;
  if (Contexts) {
    *Contexts = {};
    if (Target)
      Contexts->hContext = Target->Context;
  }
  if (Queues)
    *Queues = {};
  if (Target && Target->Owner == State->Owner && Out && Args && Contexts &&
      (Args->phSurfacesToPresent || !Args->SurfacesToPresent)) {
    if (Args->hDstResource.pDrvPrivate)
      Result = E_NOTIMPL;
    else if (Args->Flags.Blt && !Args->Flags.Flip)
      Result = S_OK;
    for (UINT I = 0; I < Args->SurfacesToPresent && SUCCEEDED(Result); ++I)
      Result = feme::probe::getWarpPresentAllocation(
          State->Owner, Args->phSurfacesToPresent[I].hSurface,
          Args->phSurfacesToPresent[I].SubResourceIndex,
          Out->BroadcastSrcAllocation[0]);
  }
  if (Out)
    Out->BackBufferMultiplicity = 1;
  if (FAILED(Result))
    reportRecordingError(State, Result);
}

UINT APIENTRY presentDataSize(D3D12DDI_HDEVICE,
                              const D3D12DDIARG_PRESENT_0001 *) {
  return 0;
}

// A present blit into a resource. FeMe records the unscaled, unrotated case
// as a texture copy between copy-compatible formats; resolves, format
// conversion, stretching and rotation are refused through the list error.
void APIENTRY bltList(D3D12DDI_HCOMMANDLIST List, const D3D12DDIARG_BLT *Args) {
  auto *State = recordingList(List);
  if (!State)
    return;
  HRESULT Result = E_INVALIDARG;
  RecordedCommand *Copy = nullptr;
  if (Args && Args->DstLeft <= Args->DstRight &&
      Args->DstTop <= Args->DstBottom && Args->SrcLeft <= Args->SrcRight &&
      Args->SrcTop <= Args->SrcBottom && Args->SrcRight <= LONG_MAX &&
      Args->SrcBottom <= LONG_MAX) {
    UINT Width = Args->SrcRight - Args->SrcLeft;
    UINT Height = Args->SrcBottom - Args->SrcTop;
    if (Args->Flags.Resolve ||
        (Args->Rotate != DXGI_DDI_MODE_ROTATION_UNSPECIFIED &&
         Args->Rotate != DXGI_DDI_MODE_ROTATION_IDENTITY) ||
        Width != Args->DstRight - Args->DstLeft ||
        Height != Args->DstBottom - Args->DstTop)
      Result = E_NOTIMPL;
    else if (!Width || !Height)
      Result = S_OK;
    else {
      D3D12DDIARG_BUFFER_PLACEMENT Dst{}, Src{};
      Dst.BaseAddress.UMD = {Args->hDstResource, Args->DstSubresource};
      Src.BaseAddress.UMD = {Args->hSrcResource, Args->SrcSubresource};
      const D3D12DDIARG_PLACED_RESOURCE Layout{D3D12DDI_RL_SELECT_SUBRESOURCE,
                                               nullptr};
      const D3D12DDI_BOX Box{LONG(Args->SrcLeft),  LONG(Args->SrcTop),    0,
                             LONG(Args->SrcRight), LONG(Args->SrcBottom), 1};
      feme::probe::WarpBufferAccess Access(State->Owner);
      Result = prepareTextureCopy(Access, Dst, Layout, Args->DstLeft,
                                  Args->DstTop, 0, Src, Layout, &Box, Copy);
    }
  }
  if (FAILED(Result)) {
    if (Copy) {
      RecordedCommand *Last = Copy;
      clearCommands(Copy, Last);
    }
    reportRecordingError(State, Result);
  } else if (Copy)
    State->append(Copy);
}

void APIENTRY updateTileMappings(
    D3D12DDI_HCOMMANDQUEUE Queue, D3D12DDI_HRESOURCE Resource, UINT RegionCount,
    const D3D12DDI_TILED_RESOURCE_COORDINATE *Coordinates,
    const D3D12DDI_TILE_REGION_SIZE *Sizes, D3D12DDI_HHEAP Heap,
    UINT RangeCount, const D3D12DDI_TILE_RANGE_FLAGS *RangeFlags,
    const UINT *HeapOffsets, const UINT *RangeCounts,
    D3D12DDI_TILE_MAPPING_FLAGS) {
  auto *State = lookupCommandQueue(Queue);
  if (!State) {
    reportError({nullptr}, E_INVALIDARG);
    return;
  }
  std::unique_ptr<feme::probe::WarpTileMappingOp> Op;
  HRESULT Result = feme::probe::createWarpTileMappingUpdate(
      State->Owner, Resource, RegionCount, Coordinates, Sizes, Heap, RangeCount,
      RangeFlags, HeapOffsets, RangeCounts, Op);
  if (FAILED(Result)) {
    reportError({State->Owner}, Result);
    return;
  }
  if (Op)
    submitTileMapping(State, std::move(Op));
}

void APIENTRY copyTileMappings(
    D3D12DDI_HCOMMANDQUEUE Queue, D3D12DDI_HRESOURCE Destination,
    const D3D12DDI_TILED_RESOURCE_COORDINATE *DestinationStart,
    D3D12DDI_HRESOURCE Source,
    const D3D12DDI_TILED_RESOURCE_COORDINATE *SourceStart,
    const D3D12DDI_TILE_REGION_SIZE *Size, D3D12DDI_TILE_MAPPING_FLAGS) {
  auto *State = lookupCommandQueue(Queue);
  if (!State) {
    reportError({nullptr}, E_INVALIDARG);
    return;
  }
  std::unique_ptr<feme::probe::WarpTileMappingOp> Op;
  HRESULT Result = DestinationStart && SourceStart && Size
                       ? feme::probe::createWarpTileMappingCopy(
                             State->Owner, Destination, *DestinationStart,
                             Source, *SourceStart, *Size, Op)
                       : E_INVALIDARG;
  if (FAILED(Result)) {
    reportError({State->Owner}, Result);
    return;
  }
  if (Op)
    submitTileMapping(State, std::move(Op));
}

struct BundleWriter {
  std::uint64_t *Words = nullptr;
  std::size_t Offset = 0;

  template <typename T> void value(const T &Value) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (Words)
      std::memcpy(Words + Offset, &Value, sizeof(T));
    Offset += (sizeof(T) + 7) / 8;
  }

  template <typename T> void array(const T *Data, std::size_t Count) {
    value<bool>(Data != nullptr);
    if (!Data)
      return;
    if (Words && Count)
      std::memcpy(Words + Offset, Data, Count * sizeof(T));
    Offset += (Count * sizeof(T) + 7) / 8;
  }
};

// Append one admitted bundle op whose payload Encode writes.
template <typename Encoder>
void logBundleOp(D3D12DDI_HCOMMANDLIST List, BundleReplay Replay,
                 Encoder &&Encode) {
  auto *State = recordingList(List);
  if (!State)
    return;
  BundleWriter Size;
  Encode(Size);
  HRESULT Result = S_OK;
  if (!State->Bundle) {
    feme::probe::WarpMemoryReservation Charge;
    Result = Charge.reserve(sizeof(BundleRecording));
    if (SUCCEEDED(Result)) {
      State->Bundle = new (std::nothrow) BundleRecording;
      if (State->Bundle)
        State->Bundle->Charge.swap(Charge);
      else
        Result = E_OUTOFMEMORY;
    }
  }
  auto *Bundle = State->Bundle;
  while (SUCCEEDED(Result) && Bundle->Ops.size() <= Bundle->OpCount)
    Result =
        growBindingStorage(Bundle->Ops, Bundle->OpsCharge, Bundle->OpCount);
  while (SUCCEEDED(Result) &&
         Bundle->Words.size() - Bundle->WordCount < Size.Offset)
    Result = growBindingStorage(Bundle->Words, Bundle->WordsCharge,
                                Bundle->WordCount);
  if (FAILED(Result)) {
    std::fprintf(stderr, "FeMe WARP bundle recording admission failed\n");
    reportRecordingError(State, E_OUTOFMEMORY);
    return;
  }
  BundleWriter Writer{Bundle->Words.data() + Bundle->WordCount};
  Encode(Writer);
  Bundle->Ops[Bundle->OpCount++] = {Replay, Bundle->WordCount};
  Bundle->WordCount += Size.Offset;
}

/// Bundle DDIs whose arguments are all values log them and replay the
/// direct-list DDI.
template <auto Fn> struct BundleLogged;

template <typename... Args, void(APIENTRY *Fn)(D3D12DDI_HCOMMANDLIST, Args...)>
struct BundleLogged<Fn> {
  static void replay(D3D12DDI_HCOMMANDLIST List, BundleReader &Reader) {
    std::tuple<Args...> Values{Reader.value<Args>()...};
    std::apply([&](auto... Value) { Fn(List, Value...); }, Values);
  }

  static void APIENTRY call(D3D12DDI_HCOMMANDLIST List, Args... Values) {
    logBundleOp(List, replay,
                [&](BundleWriter &Writer) { (Writer.value(Values), ...); });
  }
};

// Bundles log the dispatch by value and replay it into the calling list.
void APIENTRY bundleDispatchRays(D3D12DDI_HCOMMANDLIST List,
                                 const D3D12DDIARG_DISPATCH_RAYS_0054 *Args) {
  if (!Args) {
    if (auto *State = recordingList(List))
      reportRecordingError(State, E_INVALIDARG);
    return;
  }
  logBundleOp(
      List,
      [](D3D12DDI_HCOMMANDLIST Target, BundleReader &Reader) {
        auto Value = Reader.value<D3D12DDIARG_DISPATCH_RAYS_0054>();
        dispatchRays(Target, &Value);
      },
      [&](BundleWriter &Writer) { Writer.value(*Args); });
}

// Bundles log SetProgram by value and also note a work graph on the bundle,
// so that its dispatches copy their CPU records at the entry record sizes.
void APIENTRY bundleSetProgram(D3D12DDI_HCOMMANDLIST List,
                               const D3D12DDI_SET_PROGRAM_DESC_0108 *Desc) {
  if (!Desc || (Desc->Type != D3D12DDI_PROGRAM_TYPE_WORK_GRAPH_0108 &&
                Desc->Type != D3D12DDI_PROGRAM_TYPE_GENERIC_PIPELINE_0108)) {
    setProgram(List, Desc);
    return;
  }
  if (auto *State = recordingList(List)) {
    CommandObjectAccess Access;
    if (Desc->Type == D3D12DDI_PROGRAM_TYPE_WORK_GRAPH_0108)
      State->Program = findGraphProgram(State->Owner, Desc->WorkGraph);
    else
      State->Program.reset();
  }
  logBundleOp(
      List,
      [](D3D12DDI_HCOMMANDLIST Target, BundleReader &Reader) {
        auto Value = Reader.value<D3D12DDI_SET_PROGRAM_DESC_0108>();
        setProgram(Target, &Value);
      },
      [&](BundleWriter &Writer) { Writer.value(*Desc); });
}

// Bundles copy a graph dispatch's CPU records when recorded, as direct lists
// do, and replay them into the calling list as a multi-node CPU input.
void APIENTRY bundleDispatchGraph(
    D3D12DDI_HCOMMANDLIST List, const D3D12DDI_DISPATCH_GRAPH_DESC_0108 *Desc) {
  auto *State = recordingList(List);
  if (!State)
    return;
  GraphCommand Graph;
  Graph.Program = State->Program;
  HRESULT Result = Desc && Graph.Program ? S_OK : E_INVALIDARG;
  std::vector<D3D12DDI_NODE_CPU_INPUT_0108> Inputs;
  if (SUCCEEDED(Result))
    Result = recordGraphInputs(*Desc, Graph);
  // Inputs hold offsets into the logged records.
  for (const auto &Input : Graph.Inputs)
    Inputs.push_back(
        {Input.Entrypoint, Input.Count,
         reinterpret_cast<const void *>(std::uintptr_t(Input.Offset)),
         Graph.Program->Entrypoints[Input.Entrypoint].second});
  if (FAILED(Result)) {
    reportRecordingError(State, Result);
    return;
  }
  logBundleOp(
      List,
      [](D3D12DDI_HCOMMANDLIST Target, BundleReader &Reader) {
        auto Value = Reader.value<D3D12DDI_DISPATCH_GRAPH_DESC_0108>();
        auto Count = Reader.value<UINT>();
        auto Bytes = Reader.value<UINT64>();
        const auto *Inputs = Reader.array<D3D12DDI_NODE_CPU_INPUT_0108>(Count);
        const auto *Records = Reader.array<std::uint8_t>(size_t(Bytes));
        if (Value.Mode != D3D12DDI_DISPATCH_MODE_NODE_CPU_INPUT_0108 &&
            Value.Mode != D3D12DDI_DISPATCH_MODE_MULTI_NODE_CPU_INPUT_0108) {
          dispatchGraph(Target, &Value);
          return;
        }
        std::vector<D3D12DDI_NODE_CPU_INPUT_0108> Resolved;
        if (Count)
          Resolved.assign(Inputs, Inputs + Count);
        for (auto &Input : Resolved)
          Input.pRecords =
              Records + reinterpret_cast<std::uintptr_t>(Input.pRecords);
        Value.Mode = D3D12DDI_DISPATCH_MODE_MULTI_NODE_CPU_INPUT_0108;
        Value.MultiNodeCPUInput = {Count, Resolved.data(),
                                   sizeof(D3D12DDI_NODE_CPU_INPUT_0108)};
        dispatchGraph(Target, &Value);
      },
      [&](BundleWriter &Writer) {
        Writer.value(*Desc);
        Writer.value(UINT(Inputs.size()));
        Writer.value(UINT64(Graph.Records.size()));
        Writer.array(Inputs.data(), Inputs.size());
        Writer.array(Graph.Records.data(), Graph.Records.size());
      });
}
// The runtime initializes each bundle with a zero depth bias and no strip
// cut; that initialization is not replayed into the calling list.
void APIENTRY bundleSetDepthBias(D3D12DDI_HCOMMANDLIST List, FLOAT Bias,
                                 FLOAT Clamp, FLOAT Slope) {
  if (Bias == 0.0f && Clamp == 0.0f && Slope == 0.0f) {
    recordingList(List);
    return;
  }
  BundleLogged<setDepthBias>::call(List, Bias, Clamp, Slope);
}

void APIENTRY bundleSetStripCut(D3D12DDI_HCOMMANDLIST List,
                                D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE Value) {
  if (Value == D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED) {
    recordingList(List);
    return;
  }
  BundleLogged<setStripCut>::call(List, Value);
}

void APIENTRY bundleSetDescriptorHeaps(D3D12DDI_HCOMMANDLIST List, UINT Count,
                                       D3D12DDI_HDESCRIPTORHEAP *Heaps) {
  // The runtime initializes each bundle with no heaps; bundles inherit the
  // caller's heaps and tables, so that initialization is not replayed.
  if (!Count) {
    recordingList(List);
    return;
  }
  logBundleOp(
      List,
      [](D3D12DDI_HCOMMANDLIST Target, BundleReader &Reader) {
        UINT Count = Reader.value<UINT>();
        setDescriptorHeaps(Target, Count,
                           const_cast<D3D12DDI_HDESCRIPTORHEAP *>(
                               Reader.array<D3D12DDI_HDESCRIPTORHEAP>(Count)));
      },
      [&](BundleWriter &Writer) {
        Writer.value(Count);
        Writer.array(Heaps, Count);
      });
}

template <bool Graphics>
void APIENTRY bundleSetRootConstants(D3D12DDI_HCOMMANDLIST List, UINT Index,
                                     UINT Count, const void *Data,
                                     UINT Offset) {
  logBundleOp(
      List,
      [](D3D12DDI_HCOMMANDLIST Target, BundleReader &Reader) {
        UINT Index = Reader.value<UINT>(), Count = Reader.value<UINT>(),
             Offset = Reader.value<UINT>();
        setRootConstantsFor<Graphics>(Target, Index, Count,
                                      Reader.array<UINT>(Count), Offset);
      },
      [&](BundleWriter &Writer) {
        Writer.value(Index);
        Writer.value(Count);
        Writer.value(Offset);
        Writer.array(static_cast<const UINT *>(Data), Count);
      });
}

void APIENTRY bundleSetBlend(D3D12DDI_HCOMMANDLIST List,
                             const FLOAT Factor[4]) {
  logBundleOp(
      List,
      [](D3D12DDI_HCOMMANDLIST Target, BundleReader &Reader) {
        setBlend(Target, Reader.array<FLOAT>(4));
      },
      [&](BundleWriter &Writer) { Writer.array(Factor, 4); });
}

void APIENTRY bundleSetIndexBuffer(D3D12DDI_HCOMMANDLIST List,
                                   const D3D12DDI_INDEX_BUFFER_VIEW *View) {
  logBundleOp(
      List,
      [](D3D12DDI_HCOMMANDLIST Target, BundleReader &Reader) {
        setIndexBuffer(Target, Reader.array<D3D12DDI_INDEX_BUFFER_VIEW>(1));
      },
      [&](BundleWriter &Writer) { Writer.array(View, 1); });
}

void APIENTRY bundleSetVertexBuffers(D3D12DDI_HCOMMANDLIST List, UINT Start,
                                     UINT Count,
                                     const D3D12DDI_VERTEX_BUFFER_VIEW *Views) {
  logBundleOp(
      List,
      [](D3D12DDI_HCOMMANDLIST Target, BundleReader &Reader) {
        UINT Start = Reader.value<UINT>(), Count = Reader.value<UINT>();
        setVertexBuffers(Target, Start, Count,
                         Reader.array<D3D12DDI_VERTEX_BUFFER_VIEW>(Count));
      },
      [&](BundleWriter &Writer) {
        Writer.value(Start);
        Writer.value(Count);
        Writer.array(Views, Count);
      });
}

// Immediate writes keep their record-time validation in the bundle.
void APIENTRY bundleWriteBufferImmediate(
    D3D12DDI_HCOMMANDLIST List, UINT Count,
    const D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 *Parameters,
    const D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032 *Modes) {
  auto *State = recordingList(List);
  if (!State)
    return;
  HRESULT Result = validateImmediateWrites(State, Count, Parameters, Modes);
  if (FAILED(Result)) {
    reportObjectError(List, Result);
    return;
  }
  logBundleOp(
      List,
      [](D3D12DDI_HCOMMANDLIST Target, BundleReader &Reader) {
        UINT Count = Reader.value<UINT>();
        const auto *Parameters =
            Reader.array<D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032>(Count);
        writeBufferImmediate(
            Target, Count, Parameters,
            Reader.array<D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032>(Count));
      },
      [&](BundleWriter &Writer) {
        Writer.value(Count);
        Writer.array(Parameters, Count);
        Writer.array(Modes, Count);
      });
}
#endif

#ifdef FEME_WARP_DDI_0122
std::atomic<UINT32> LinearAlgebraVersion{0};

void APIENTRY linearAlgebraDestinationInfo(
    D3D12DDI_HDEVICE,
    D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_DEST_INFO_0115 *Info) {
  if (Info)
    linalg::destinationInfo(*Info);
}

// Like stock, each conversion is recorded as given and executes in list
// order. Unlike stock, record time rejects data types and layouts the
// conversion cannot size; extents are checked when it executes.
void APIENTRY convertLinearAlgebraMatrix(
    D3D12DDI_HCOMMANDLIST List,
    const D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115 *Descs,
    UINT Count) {
  auto *State = recordingList(List);
  if (!State)
    return;
  bool Valid = Descs || !Count;
  for (UINT I = 0; Valid && I < Count; ++I)
    Valid = linalg::validConversion(Descs[I]);
  if (!Valid) {
    reportObjectError(List, E_INVALIDARG);
    return;
  }
  if (State->Type == D3D12DDI_COMMAND_LIST_TYPE_BUNDLE) {
    logBundleOp(
        List,
        [](D3D12DDI_HCOMMANDLIST Target, BundleReader &Reader) {
          UINT Count = Reader.value<UINT>();
          convertLinearAlgebraMatrix(
              Target,
              Reader.array<D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115>(
                  Count),
              Count);
        },
        [&](BundleWriter &Writer) {
          Writer.value(Count);
          Writer.array(Descs, Count);
        });
    return;
  }
  CommandChain Prepared;
  for (UINT I = 0; I < Count; ++I) {
    std::unique_ptr<RecordedCommand> Command;
    HRESULT Result = allocateRecordedCommand(Command);
    if (FAILED(Result)) {
      reportRecordingError(State, Result);
      return;
    }
    Command->Type = RecordedCommand::Kind::ConvertLinearAlgebraMatrix;
    Command->LinearAlgebra = Descs[I];
    appendCommand(Prepared.First, Prepared.Last, Command.release());
  }
  if (Prepared.First) {
    State->append(Prepared.First);
    State->Last = Prepared.Last;
    Prepared.First = Prepared.Last = nullptr;
  }
}

// The extended features this driver reports with the preview DDI headers:
// the state objects experiment, which enables nothing, from DDI 0110, then
// linear algebra from DDI 0115, in stock's order
// (ExtendedFeaturesTables.cpp). Stock keeps the enabled versions per adapter;
// FeMe keeps one per process.
constexpr UINT32 LinearAlgebraVersions[] = {
    D3D12DDI_FEATURE_VERSION_LINEAR_ALGEBRA_0115_1,
    D3D12DDI_FEATURE_VERSION_LINEAR_ALGEBRA_0115_2};
constexpr UINT32 StateObjectsExperimentVersions[] = {
    feme::probe::WarpStateObjectsExperimentVersion};
constexpr auto StateObjectsExperiment = static_cast<D3D12DDI_FEATURE_0020>(
    feme::probe::WarpFeatureStateObjectsExperiment);
constexpr D3D12DDI_FEATURE_0020 PreviewFeatures[] = {
    StateObjectsExperiment, D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA};

// LinearAlgebra selects the DDI 0115 list; without it only the experiment is
// known.
template <bool LinearAlgebra>
HRESULT APIENTRY previewFeatures(D3D12DDI_HDEVICE,
                                 D3D12DDI_FEATURE_0020 Highest, UINT32 *Count,
                                 D3D12DDI_FEATURE_0020 *Features) {
  if (!Count)
    return E_INVALIDARG;
  constexpr size_t Known = LinearAlgebra ? std::size(PreviewFeatures) : 1;
  UINT32 Total = 0;
  for (size_t I = 0; I < Known; ++I)
    Total += PreviewFeatures[I] <= Highest;
  if (!Features) {
    *Count = Total;
    return S_OK;
  }
  if (Total > *Count)
    return E_INVALIDARG;
  for (size_t I = 0; I < Known; ++I)
    if (PreviewFeatures[I] <= Highest)
      *Features++ = PreviewFeatures[I];
  return S_OK;
}

template <bool LinearAlgebra>
HRESULT APIENTRY previewFeatureVersions(D3D12DDI_HDEVICE,
                                        D3D12DDI_FEATURE_0020 Feature,
                                        UINT32 *Count, UINT32 *Versions) {
  const UINT32 *Known =
      LinearAlgebra && Feature == D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA
          ? LinearAlgebraVersions
      : Feature == StateObjectsExperiment ? StateObjectsExperimentVersions
                                          : nullptr;
  if (!Count || !Known)
    return E_INVALIDARG;
  UINT32 Total = Known == LinearAlgebraVersions
                     ? UINT32(std::size(LinearAlgebraVersions))
                     : UINT32(std::size(StateObjectsExperimentVersions));
  if (!Versions)
    *Count = Total;
  for (UINT32 I = 0; Versions && I < Total && I < *Count; ++I)
    Versions[I] = Known[I];
  return *Count == Total ? S_OK : E_INVALIDARG;
}

template <bool LinearAlgebra>
HRESULT APIENTRY enablePreviewFeature(D3D12DDI_HDEVICE,
                                      D3D12DDI_FEATURE_0020 Feature,
                                      UINT32 Version) {
  if (Feature == StateObjectsExperiment)
    return Version == feme::probe::WarpStateObjectsExperimentVersion
               ? S_OK
               : E_INVALIDARG;
  if constexpr (LinearAlgebra) {
    for (UINT32 Known : LinearAlgebraVersions) {
      if (Feature == D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA && Known == Version) {
        LinearAlgebraVersion.store(Version);
        return S_OK;
      }
    }
  }
  return E_INVALIDARG;
}

void APIENTRY stateObjectsExperimentObject(D3D12DDI_HSTATEOBJECT_0054, LPCWSTR,
                                           UINT, UINT) {}
void APIENTRY stateObjectsExperimentList(D3D12DDI_HCOMMANDLIST, UINT, UINT) {}
#else
HRESULT APIENTRY extendedFeatures(D3D12DDI_HDEVICE, D3D12DDI_FEATURE_0020,
                                  UINT32 *Count, D3D12DDI_FEATURE_0020 *) {
  if (!Count)
    return E_INVALIDARG;
  *Count = 0;
  return S_OK;
}

HRESULT APIENTRY extendedVersions(D3D12DDI_HDEVICE, D3D12DDI_FEATURE_0020,
                                  UINT32 *Count, UINT32 *) {
  if (!Count)
    return E_INVALIDARG;
  *Count = 0;
  return E_NOTIMPL;
}

HRESULT APIENTRY enableExtendedFeature(D3D12DDI_HDEVICE, D3D12DDI_FEATURE_0020,
                                       UINT32) {
  return E_NOTIMPL;
}
#endif

HRESULT APIENTRY extendedCallbacks(D3D12DDI_HDEVICE, D3D12DDI_TABLE_TYPE,
                                   const void *, SIZE_T) {
  return E_NOTIMPL;
}

template <typename Table>
HRESULT publish(void *Destination, SIZE_T Size, const Table &Source,
                UINT AuditIndex) {
  if (!Destination || Size != sizeof(Table))
    return E_INVALIDARG;
  std::memcpy(Destination, &Source, sizeof(Source));
  ++PublishedTables[AuditIndex];
  return S_OK;
}
} // namespace

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
const FeMeWarpMemoryCallbacks &feme::probe::getWarpCompilerMemoryCallbacks() {
  return getWarpMemoryCallbacks();
}
#endif

namespace {
using namespace feme::probe;

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
decltype(D3D12DDI_DEVICE_FUNCS_CORE_0109::pfnGetDebugAllocationInfo)
    HeapDebugAllocationInfo = nullptr;

// Command pools report their command buffers; the heap DDIs answer the rest.
void APIENTRY debugAllocationInfo(
    D3D12DDI_HDEVICE Device, D3D12DDI_HANDLE_AND_TYPE Object, UINT *NumVAInfos,
    D3D12DDI_DEBUG_VIRTUAL_ADDRESS_ALLOCATION_INFO_0012 *VAInfos,
    UINT *NumKMTInfos, D3D12DDI_DEBUG_KMT_ALLOCATION_INFO_0014 *KMTInfos) {
  if (Object.Type != D3D12DDI_HT_0040_COMMAND_POOL || !NumVAInfos ||
      !NumKMTInfos) {
    HeapDebugAllocationInfo(Device, Object, NumVAInfos, VAInfos, NumKMTInfos,
                            KMTInfos);
    return;
  }
  UINT Capacity = KMTInfos ? *NumKMTInfos : 0;
  *NumVAInfos = 0;
  *NumKMTInfos = 0;
  CommandObjectAccess Access;
  auto *Pool = *findCommandObject(CommandPools, Object.Handle);
  if (!Pool || Pool->Owner != Device.pDrvPrivate)
    return;
  UINT Count = static_cast<UINT>(Pool->Buffers.size());
  if (KMTInfos && Capacity) {
    Count = std::min(Count, Capacity);
    for (UINT I = 0; I < Count; ++I)
      KMTInfos[I] = {0, Pool->Buffers[I].Storage.Allocation, 0,
                     Pool->Buffers[I].Storage.AllocationSize};
  }
  *NumKMTInfos = Count;
}
#endif

void buildCoreTable(D3D12DDI_DEVICE_FUNCS_CORE_0109 &Table) {
#define WARP_CORE_DDI(Name)                                                    \
  Table.Name = UnsupportedDDI<decltype(Table.Name), Name##Entry>::call;
#define WARP_LIST_DDI(Name)
#include "WarpTableEntries.def"
#undef WARP_CORE_DDI
#undef WARP_LIST_DDI
  populateWarpHeapDDIs(Table);
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  HeapDebugAllocationInfo = Table.pfnGetDebugAllocationInfo;
  Table.pfnGetDebugAllocationInfo = debugAllocationInfo;
#endif
  Table.pfnQueryNodeMap = queryNodeMap;
  Table.pfnGetImplicitPhysicalAdapterMask = implicitAdapterMask;
  Table.pfnRetrieveShaderComment = retrieveShaderComment;
  Table.pfnCheckFormatSupport = checkFormat;
  Table.pfnCheckMultisampleQualityLevels = checkMultisample;
  Table.pfnCalcPrivateBlendStateSize = BlendState::size;
  Table.pfnCreateBlendState = BlendState::create;
  Table.pfnDestroyBlendState = BlendState::destroy;
  Table.pfnCalcPrivateDepthStencilStateSize = DepthState::size;
  Table.pfnCreateDepthStencilState = DepthState::create;
  Table.pfnDestroyDepthStencilState = DepthState::destroy;
  Table.pfnCalcPrivateRasterizerStateSize = RasterState::size;
  Table.pfnCreateRasterizerState = RasterState::create;
  Table.pfnDestroyRasterizerState = RasterState::destroy;
  Table.pfnCalcPrivateRootSignatureSize = rootSize;
  Table.pfnCreateRootSignature = createRoot;
  Table.pfnDestroyRootSignature = destroyRoot;
  Table.pfnCalcPrivateShaderSize = shaderSize;
  Table.pfnCalcPrivateTessellationShaderSize = shaderSize;
  Table.pfnCreateVertexShader = createShader<1>;
  Table.pfnCreatePixelShader = createShader<0>;
  Table.pfnCreateGeometryShader = createShader<2>;
  Table.pfnCalcPrivateGeometryShaderWithStreamOutput = streamOutputShaderSize;
  Table.pfnCreateGeometryShaderWithStreamOutput = createStreamOutputShader;
  Table.pfnCreateComputeShader = createShader<5>;
  Table.pfnCreateHullShader = createShader<3>;
  Table.pfnCreateDomainShader = createShader<4>;
  Table.pfnDestroyShader = destroyShader;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  Table.pfnCalcPrivateMeshShaderSize = shaderSize;
  Table.pfnCreateMeshShader = createShader<13>;
  Table.pfnCreateAmplificationShader = createShader<14>;
#endif
  // Like stock, no implicit shader cache: the runtime skips a null entry.
  Table.pfnImplicitShaderCacheControl = nullptr;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  Table.pfnCalcPrivateCommandPoolSize = commandPoolSize;
  Table.pfnCreateCommandPool = createCommandPool;
  Table.pfnDestroyCommandPool = destroyCommandPool;
  Table.pfnResetCommandPool = resetCommandPool;
  Table.pfnGetDescriptorSizeInBytes = descriptorSize;
  Table.pfnCalcPrivateDescriptorHeapSize = descriptorHeapSize;
  Table.pfnCreateDescriptorHeap = createDescriptorHeap;
  Table.pfnDestroyDescriptorHeap = destroyDescriptorHeap;
  Table.pfnGetCPUDescriptorHandleForHeapStart = descriptorCPUStart;
  Table.pfnGetGPUDescriptorHandleForHeapStart = descriptorGPUStart;
  Table.pfnCreateConstantBufferView = createCBV;
  Table.pfnCreateShaderResourceView = createSRV;
  Table.pfnCreateUnorderedAccessView = createUAV;
  Table.pfnCreateSamplerFeedbackUnorderedAccessView = createFeedbackUAV;
  Table.pfnCreateSampler = createSampler;
  Table.pfnCreateRenderTargetView = createRTV;
  Table.pfnCreateDepthStencilView = createDSV;
  Table.pfnCalcPrivateElementLayoutSize = ElementLayoutState::size;
  Table.pfnCreateElementLayout = ElementLayoutState::create;
  Table.pfnDestroyElementLayout = ElementLayoutState::destroy;
  Table.pfnCopyDescriptors = copyDescriptors;
  Table.pfnCopyDescriptorsSimple = copyDescriptorsSimple;
  Table.pfnCalcPrivatePipelineStateSize = pipelineSize;
  Table.pfnCreatePipelineState = createPipeline;
  Table.pfnDestroyPipelineState = destroyPipeline;
  Table.pfnCalcPrivatePipelineLibrarySize = pipelineLibrarySize;
  Table.pfnCreatePipelineLibrary = createPipelineLibrary;
  Table.pfnDestroyPipelineLibrary = destroyPipelineLibrary;
  Table.pfnAddPipelineStateToLibrary = addPipelineToLibrary;
  Table.pfnCalcSerializedLibrarySize = serializedLibrarySize;
  Table.pfnSerializeLibrary = serializeLibrary;
  Table.pfnCalcPrivateCommandQueueSize = queueSize;
  Table.pfnCreateCommandQueue = createQueue;
  Table.pfnDestroyCommandQueue = destroyQueue;
  Table.pfnCalcPrivateCommandRecorderSize = recorderSize;
  Table.pfnCreateCommandRecorder = createRecorder;
  Table.pfnDestroyCommandRecorder = destroyRecorder;
  Table.pfnCommandRecorderSetCommandPoolAsTarget = recorderTarget;
  Table.pfnCalcPrivateCommandListSize = listSize;
  Table.pfnCreateCommandList = createList;
  Table.pfnDestroyCommandList = destroyList;
  Table.pfnCalcPrivateFenceSize = fenceSize;
  Table.pfnCreateFence = createFence;
  Table.pfnDestroyFence = destroyFence;
  Table.pfnCalcPrivateCommandSignatureSize = commandSignatureSize;
  Table.pfnCreateCommandSignature = createCommandSignature;
  Table.pfnDestroyCommandSignature = destroyCommandSignature;
  Table.pfnCalcPrivateQueryHeapSize = queryHeapSize;
  Table.pfnCreateQueryHeap = createQueryHeap;
  Table.pfnDestroyQueryHeap = destroyQueryHeap;
  Table.pfnGetPresentPrivateDriverDataSize = presentDataSize;
  // Ray tracing tier 1.1, as stock reports.
  Table.pfnGetRaytracingAccelerationStructurePrebuildInfo = asPrebuildInfo;
  Table.pfnCheckDriverMatchingIdentifier = asCheckDriverMatchingIdentifier;
  Table.pfnCalcPrivateStateObjectSize = stateObjectSize;
  Table.pfnCreateStateObject = createStateObject;
  Table.pfnDestroyStateObject = destroyStateObject;
  Table.pfnGetShaderIdentifier = getShaderIdentifier;
  Table.pfnGetShaderStackSize = getShaderStackSize;
  Table.pfnGetPipelineStackSize = getPipelineStackSize;
  Table.pfnSetPipelineStackSize = setPipelineStackSize;
  Table.pfnCalcPrivateAddToStateObjectSize = addToStateObjectSize;
  Table.pfnAddToStateObject = addToStateObject;
  Table.pfnGetProgramIdentifier = getProgramIdentifier;
  Table.pfnGetWorkGraphMemoryRequirements = getWorkGraphMemoryRequirements;
#endif
}

void buildListTable(D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 &Table,
                    [[maybe_unused]] UINT TableIndex) {
#define WARP_CORE_DDI(Name)
#define WARP_LIST_DDI(Name)                                                    \
  Table.Name = UnsupportedDDI<decltype(Table.Name), Name##ListEntry>::call;
#include "WarpTableEntries.def"
#undef WARP_CORE_DDI
#undef WARP_LIST_DDI
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  Table.pfnCloseCommandList = closeList;
  Table.pfnResetCommandList = resetList;
  Table.pfnSetPipelineState = setPipeline;
  Table.pfnSetComputeRootSignature = setComputeRoot;
  Table.pfnSetComputeRootUnorderedAccessView = setRootView<false, 2>;
  Table.pfnSetComputeRootShaderResourceView = setRootView<false, 1>;
  Table.pfnSetComputeRootConstantBufferView = setRootView<false, 3>;
  Table.pfnSetComputeRoot32BitConstant = setRootConstant<false>;
  Table.pfnSetComputeRoot32BitConstants = setRootConstantsFor<false>;
  Table.pfnSetComputeRootDescriptorTable = setRootTable<false>;
  Table.pfnSetGraphicsRootUnorderedAccessView = setRootView<true, 2>;
  Table.pfnSetGraphicsRootShaderResourceView = setRootView<true, 1>;
  Table.pfnSetGraphicsRootConstantBufferView = setRootView<true, 3>;
  Table.pfnSetGraphicsRoot32BitConstant = setRootConstant<true>;
  Table.pfnSetGraphicsRoot32BitConstants = setRootConstantsFor<true>;
  Table.pfnSetGraphicsRootDescriptorTable = setRootTable<true>;
  Table.pfnDispatch = dispatch;
  Table.pfnSetGraphicsRootSignature = setGraphicsRoot;
  Table.pfnDrawInstanced = drawInstanced;
  Table.pfnDrawIndexedInstanced = drawIndexedInstanced;
  Table.pfnDispatchMesh = dispatchMesh;
  Table.pfnClearRenderTargetView = clearRTV;
  Table.pfnClearDepthStencilView = clearDSV;
  Table.pfnClearUnorderedAccessViewFloat = clearUAVFloat;
  Table.pfnClearUnorderedAccessViewUint = clearUAVUint;
  Table.pfnExecuteIndirect = executeIndirect;
  Table.pfnCopyBufferRegion = copyBuffer;
  Table.pfnResourceCopy = copyResource;
  Table.pfnAtomicCopyBufferRegion = atomicCopyBuffer;
  Table.pfnCopyTiles = copyTiles;
  Table.pfnCopyTextureRegion = copyTextureRegion;
  Table.pfnResourceResolveSubresource = resolveSubresource;
  Table.pfnResourceResolveSubresourceRegion = resolveSubresourceRegion;
  Table.pfnResourceBarrier = resourceBarrier;
  Table.pfnSetMarker = setMarker;
  Table.pfnDiscardResource = discardResource;
  Table.pfnClearRootArguments = clearRootArguments;
  Table.pfnIaSetTopology = setTopology;
  Table.pfnSetDescriptorHeaps = setDescriptorHeaps;
  Table.pfnRsSetViewports = setViewports;
  Table.pfnRsSetScissorRects = setScissors;
  Table.pfnOmSetBlendFactor = setBlend;
  Table.pfnOmSetStencilRef = setStencil;
  Table.pfnOmSetFrontAndBackStencilRef = setFrontAndBackStencil;
  Table.pfnOMSetDepthBounds = setDepthBounds;
  Table.pfnSetViewInstanceMask = setViewInstanceMask;
  Table.pfnRSSetShadingRate = setShadingRate;
  Table.pfnRSSetDepthBias = setDepthBias;
  Table.pfnIASetIndexBufferStripCutValue = setStripCut;
  Table.pfnSetSamplePositions = setSamplePositions;
  Table.pfnIASetIndexBuffer = setIndexBuffer;
  Table.pfnIASetVertexBuffers = setVertexBuffers;
  Table.pfnSOSetTargets = setStreamOutput;
  Table.pfnOMSetRenderTargets = setRenderTargets;
  Table.pfnSetPredication = setPredication;
  Table.pfnBeginQuery = beginQuery;
  Table.pfnEndQuery = endQuery;
  Table.pfnResolveQueryData = resolveQueries;
  Table.pfnWriteBufferImmediate = writeBufferImmediate;
  Table.pfnExecuteBundle = executeBundle;
  Table.pfnPresent = presentList;
  Table.pfnBlt = bltList;
#define WARP_REFUSED_LIST_WORK(Name)                                           \
  Table.Name = RefusedListWork<decltype(Table.Name), Name##ListEntry>::call;
#define WARP_REFUSED_LIST_WORK_ENTRIES                                         \
  WARP_REFUSED_LIST_WORK(pfnSetProgram)                                        \
  WARP_REFUSED_LIST_WORK(pfnDispatchGraph)
  WARP_REFUSED_LIST_WORK_ENTRIES
  Table.pfnBarrier = barrier;
  if (TableIndex != D3D12DDI_COMMAND_LIST_TYPE_BUNDLE) {
    Table.pfnBuildRaytracingAccelerationStructure = asBuild;
    Table.pfnEmitRaytracingAccelerationStructurePostbuildInfo =
        asEmitPostbuildInfo;
    Table.pfnCopyRaytracingAccelerationStructure = asCopy;
    Table.pfnSetPipelineState1 = setPipelineState1;
    Table.pfnDispatchRays = dispatchRays;
    Table.pfnSetProgram = setProgram;
    Table.pfnDispatchGraph = dispatchGraph;
  }
  if (TableIndex == D3D12DDI_COMMAND_LIST_TYPE_BUNDLE) {
    // Bundles log their state and work for replay into the calling list;
    // other DDIs remain explicitly unsupported.
#define WARP_CORE_DDI(Name)
#define WARP_LIST_DDI(Name)                                                    \
  Table.Name = UnsupportedDDI<decltype(Table.Name), Name##ListEntry>::call;
#include "WarpTableEntries.def"
#undef WARP_CORE_DDI
#undef WARP_LIST_DDI
    Table.pfnCloseCommandList = closeList;
    Table.pfnResetCommandList = resetList;
    WARP_REFUSED_LIST_WORK_ENTRIES
    // Bundles may not record barriers.
    WARP_REFUSED_LIST_WORK(pfnBarrier)
    Table.pfnSetPipelineState = BundleLogged<setPipeline>::call;
    Table.pfnSetComputeRootSignature = BundleLogged<setComputeRoot>::call;
    Table.pfnSetComputeRootUnorderedAccessView =
        BundleLogged<setRootView<false, 2>>::call;
    Table.pfnSetComputeRootShaderResourceView =
        BundleLogged<setRootView<false, 1>>::call;
    Table.pfnSetComputeRootConstantBufferView =
        BundleLogged<setRootView<false, 3>>::call;
    Table.pfnSetComputeRoot32BitConstant =
        BundleLogged<setRootConstant<false>>::call;
    Table.pfnSetComputeRoot32BitConstants = bundleSetRootConstants<false>;
    Table.pfnSetComputeRootDescriptorTable =
        BundleLogged<setRootTable<false>>::call;
    Table.pfnSetGraphicsRootSignature = BundleLogged<setGraphicsRoot>::call;
    Table.pfnSetGraphicsRootUnorderedAccessView =
        BundleLogged<setRootView<true, 2>>::call;
    Table.pfnSetGraphicsRootShaderResourceView =
        BundleLogged<setRootView<true, 1>>::call;
    Table.pfnSetGraphicsRootConstantBufferView =
        BundleLogged<setRootView<true, 3>>::call;
    Table.pfnSetGraphicsRoot32BitConstant =
        BundleLogged<setRootConstant<true>>::call;
    Table.pfnSetGraphicsRoot32BitConstants = bundleSetRootConstants<true>;
    Table.pfnSetGraphicsRootDescriptorTable =
        BundleLogged<setRootTable<true>>::call;
    Table.pfnDispatch = BundleLogged<dispatch>::call;
    Table.pfnDrawInstanced = BundleLogged<drawInstanced>::call;
    Table.pfnDrawIndexedInstanced = BundleLogged<drawIndexedInstanced>::call;
    Table.pfnDispatchMesh = BundleLogged<dispatchMesh>::call;
    Table.pfnExecuteIndirect = BundleLogged<executeIndirect>::call;
    Table.pfnSetPipelineState1 = BundleLogged<setPipelineState1>::call;
    Table.pfnDispatchRays = bundleDispatchRays;
    Table.pfnSetProgram = bundleSetProgram;
    Table.pfnDispatchGraph = bundleDispatchGraph;
    Table.pfnSetDescriptorHeaps = bundleSetDescriptorHeaps;
    Table.pfnSetMarker = BundleLogged<setMarker>::call;
    Table.pfnClearRootArguments = BundleLogged<clearRootArguments>::call;
    Table.pfnIaSetTopology = BundleLogged<setTopology>::call;
    Table.pfnOmSetBlendFactor = bundleSetBlend;
    Table.pfnOmSetStencilRef = BundleLogged<setStencil>::call;
    Table.pfnOmSetFrontAndBackStencilRef =
        BundleLogged<setFrontAndBackStencil>::call;
    Table.pfnOMSetDepthBounds = BundleLogged<setDepthBounds>::call;
    Table.pfnSetViewInstanceMask = BundleLogged<setViewInstanceMask>::call;
    Table.pfnRSSetShadingRate = BundleLogged<setShadingRate>::call;
    Table.pfnRSSetDepthBias = bundleSetDepthBias;
    Table.pfnIASetIndexBufferStripCutValue = bundleSetStripCut;
    Table.pfnIASetIndexBuffer = bundleSetIndexBuffer;
    Table.pfnIASetVertexBuffers = bundleSetVertexBuffers;
    Table.pfnWriteBufferImmediate = bundleWriteBufferImmediate;
    // Bundles inherit the caller's rasterizer and output state; only the
    // runtime's neutral initialization reaches these DDIs.
    Table.pfnRsSetViewports = setViewports;
    Table.pfnRsSetScissorRects = setScissors;
    Table.pfnSetSamplePositions = setSamplePositions;
    Table.pfnSOSetTargets = setStreamOutput;
    Table.pfnOMSetRenderTargets = setRenderTargets;
  }
#undef WARP_REFUSED_LIST_WORK_ENTRIES
#undef WARP_REFUSED_LIST_WORK
#endif
}

#ifdef FEME_WARP_DDI_0122
// Later DDI revisions keep the 0110 entries and change a few argument
// layouts. Each revised entry adapts its arguments to the 0110 entry.
const D3D12DDI_DEVICE_FUNCS_CORE_0109 &legacyCore() {
  static const D3D12DDI_DEVICE_FUNCS_CORE_0109 Table = [] {
    D3D12DDI_DEVICE_FUNCS_CORE_0109 Value{};
    buildCoreTable(Value);
    return Value;
  }();
  return Table;
}

const D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 &legacyList(UINT TableIndex) {
  static const std::array<D3D12DDI_COMMAND_LIST_FUNCS_3D_0108, 2> Tables = [] {
    std::array<D3D12DDI_COMMAND_LIST_FUNCS_3D_0108, 2> Value{};
    buildListTable(Value[0], 0);
    buildListTable(Value[1], 1);
    return Value;
  }();
  return Tables[TableIndex];
}

// Resources: 0111 appends LayoutGuid. FeMe reports no GUID layouts.
static_assert(offsetof(D3D12DDIARG_CREATERESOURCE_0111,
                       CreateAtVirtualAddress) ==
              offsetof(D3D12DDIARG_CREATERESOURCE_0109,
                       CreateAtVirtualAddress));

const D3D12DDIARG_CREATERESOURCE_0109 *
legacyResource(const D3D12DDIARG_CREATERESOURCE_0111 *Resource) {
  return reinterpret_cast<const D3D12DDIARG_CREATERESOURCE_0109 *>(Resource);
}

D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY revisedHeapAndResourceSizes(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATEHEAP_0001 *Heap,
    const D3D12DDIARG_CREATERESOURCE_0111 *Resource,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 Session) {
  if (Resource && Resource->Layout == D3D12DDI_TL_GUID) {
    reportError(Device, E_INVALIDARG);
    return {};
  }
  return legacyCore().pfnCalcPrivateHeapAndResourceSizes(
      Device, Heap, legacyResource(Resource), Session);
}

HRESULT APIENTRY revisedHeapAndResource(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATEHEAP_0001 *HeapArgs,
    D3D12DDI_HHEAP Heap, D3D12DDI_HRTRESOURCE RTResource,
    const D3D12DDIARG_CREATERESOURCE_0111 *Resource,
    const D3D12DDI_CLEAR_VALUES *Clear,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 Session,
    D3D12DDI_HRESOURCE Handle) {
  if (Resource && Resource->Layout == D3D12DDI_TL_GUID)
    return E_INVALIDARG;
  return legacyCore().pfnCreateHeapAndResource(
      Device, HeapArgs, Heap, RTResource, legacyResource(Resource), Clear,
      Session, Handle);
}

void APIENTRY revisedAllocationInfo(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATERESOURCE_0111 *Resource,
    D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS Flags, UINT32 AlignmentRestriction,
    UINT VisibleNodeMask, D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *Info) {
  if (Resource && Resource->Layout == D3D12DDI_TL_GUID) {
    reportError(Device, E_INVALIDARG);
    return;
  }
  legacyCore().pfnCheckResourceAllocationInfo(Device, legacyResource(Resource),
                                              Flags, AlignmentRestriction,
                                              VisibleNodeMask, Info);
}

// Like stock, no device-specific layouts are offered.
void APIENTRY textureLayouts(D3D12DDI_HDEVICE,
                             const D3D12DDIARG_CREATERESOURCE_0111 *,
                             D3D12DDI_BARRIER_ACCESS, D3D12DDI_BARRIER_ACCESS,
                             UINT *NumGuids, GUID *) {
  if (NumGuids)
    *NumGuids = 0;
}

// Application-specific driver state is unsupported, with stock's answers.
HRESULT APIENTRY applicationState(D3D12DDI_HDEVICE, void *, UINT) {
  return S_OK;
}

D3D12DDI_APPLICATION_SPECIFIC_DRIVER_BLOB_STATUS APIENTRY
applicationBlobStatus(D3D12DDI_HDEVICE) {
  return D3D12DDI_APPLICATION_SPECIFIC_DRIVER_BLOB_UNKNOWN;
}

UINT APIENTRY applicationStateSize(D3D12DDI_HDEVICE) { return 0; }

// Fences: 0112 and 0116 select a fence type. FeMe reports no native fences,
// so only monitored fences reach the 0110 path.
template <typename Args>
HRESULT legacyFence(const Args *Fence, D3D12DDIARG_CREATE_FENCE &Legacy) {
  if (!Fence)
    return E_INVALIDARG;
  if (Fence->FenceType != D3D12DDI_FENCE_TYPE_MONITORED)
    return E_NOTIMPL;
  Legacy.FenceCount = 1;
  Legacy.Fences = const_cast<D3D12DDI_FENCE *>(&Fence->MonitoredFenceArgs);
  return S_OK;
}

template <typename Args>
SIZE_T revisedFenceSize(D3D12DDI_HDEVICE Device, const Args *Fence) {
  D3D12DDIARG_CREATE_FENCE Legacy{};
  HRESULT Result = legacyFence(Fence, Legacy);
  if (FAILED(Result)) {
    reportError(Device, Result);
    return 0;
  }
  return fenceSize(Device, &Legacy);
}

template <typename Args>
HRESULT revisedCreateFence(D3D12DDI_HDEVICE Device, D3D12DDI_HFENCE Handle,
                           const Args *Fence) {
  D3D12DDIARG_CREATE_FENCE Legacy{};
  HRESULT Result = legacyFence(Fence, Legacy);
  return FAILED(Result) ? Result : createFence(Device, Handle, &Legacy);
}

SIZE_T APIENTRY fenceSize(D3D12DDI_HDEVICE Device,
                          const D3D12DDIARG_CREATE_FENCE_0112 *Fence) {
  return revisedFenceSize(Device, Fence);
}

SIZE_T APIENTRY fenceSize(D3D12DDI_HDEVICE Device,
                          const D3D12DDIARG_CREATE_FENCE_0116 *Fence) {
  return revisedFenceSize(Device, Fence);
}

HRESULT APIENTRY createFence(D3D12DDI_HDEVICE Device, D3D12DDI_HFENCE Handle,
                             D3D12DDI_HRTFENCE,
                             const D3D12DDIARG_CREATE_FENCE_0112 *Fence) {
  return revisedCreateFence(Device, Handle, Fence);
}

HRESULT APIENTRY createFence(D3D12DDI_HDEVICE Device, D3D12DDI_HFENCE Handle,
                             D3D12DDI_HRTFENCE,
                             const D3D12DDIARG_CREATE_FENCE_0116 *Fence) {
  return revisedCreateFence(Device, Handle, Fence);
}

// Pipelines: 0119 appends shader code pointers after the 0099 fields.
static_assert(offsetof(D3D12DDIARG_CREATE_PIPELINE_STATE_0119, Flags) ==
              offsetof(D3D12DDIARG_CREATE_PIPELINE_STATE_0099, Flags));

SIZE_T APIENTRY
pipelineSize(D3D12DDI_HDEVICE Device,
             const D3D12DDIARG_CREATE_PIPELINE_STATE_0119 *Args) {
  return pipelineSize(
      Device,
      reinterpret_cast<const D3D12DDIARG_CREATE_PIPELINE_STATE_0099 *>(Args));
}

HRESULT APIENTRY createPipeline(
    D3D12DDI_HDEVICE Device, const D3D12DDIARG_CREATE_PIPELINE_STATE_0119 *Args,
    D3D12DDI_HPIPELINESTATE Pipeline, D3D12DDI_HRTPIPELINESTATE RTPipeline) {
  return createPipeline(
      Device,
      reinterpret_cast<const D3D12DDIARG_CREATE_PIPELINE_STATE_0099 *>(Args),
      Pipeline, RTPipeline);
}

// UAVs: 0121 adds byte-offset buffer views, which FeMe reports unsupported.
static_assert(sizeof(D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0121) ==
              sizeof(D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002));
static_assert(offsetof(D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0121, Buffer) ==
              offsetof(D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002, Buffer));

void APIENTRY
createUAV(D3D12DDI_HDEVICE Device,
          const D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0121 *Desc,
          D3D12DDI_CPU_DESCRIPTOR_HANDLE Destination) {
  if (Desc && Desc->ResourceDimension == D3D12DDI_RD_BUFFER_BYTE_OFFSET_0121) {
    auto *Owner =
        static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
    if (!Owner) {
      reportError(Device, E_INVALIDARG);
      return;
    }
    const auto &View = Desc->BufferByteOffset;
    DescriptorSlot Value;
    HRESULT Result = makeBufferView(Owner, Desc->hDrvResource, Desc->Format,
                                    View.Offset, 0, View.StructureByteStride,
                                    View.Flags, 2, Value, &View.Size);
    storeUAV(Device, Owner, Value, Result, Desc->hDrvResource,
             View.hDrvCounterResource, View.CounterOffsetInBytes, Destination);
    return;
  }
  createUAV(
      Device,
      reinterpret_cast<const D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 *>(
          Desc),
      Destination);
}

template <typename T, typename = void>
struct HasApplicationState : std::false_type {};
template <typename T>
struct HasApplicationState<
    T, std::void_t<decltype(&T::pfnGetApplicationSpecificDriverState)>>
    : std::true_type {};

// Every revised core table starts with the 0109 entries.
template <typename Table> HRESULT publishCore(void *Destination, SIZE_T Size) {
  static_assert(offsetof(Table, pfnGetTextureLayouts) ==
                sizeof(D3D12DDI_DEVICE_FUNCS_CORE_0109));
  Table Revised{};
  std::memcpy(&Revised, &legacyCore(), sizeof(D3D12DDI_DEVICE_FUNCS_CORE_0109));
  Revised.pfnCalcPrivateHeapAndResourceSizes = revisedHeapAndResourceSizes;
  Revised.pfnCreateHeapAndResource = revisedHeapAndResource;
  Revised.pfnCheckResourceAllocationInfo = revisedAllocationInfo;
  Revised.pfnGetTextureLayouts = textureLayouts;
  // Each revision's entry types select the matching overload.
  Revised.pfnCalcPrivateFenceSize = fenceSize;
  Revised.pfnCreateFence = createFence;
  Revised.pfnCalcPrivatePipelineStateSize = pipelineSize;
  Revised.pfnCreatePipelineState = createPipeline;
  Revised.pfnCreateUnorderedAccessView = createUAV;
  if constexpr (HasApplicationState<Table>::value) {
    Revised.pfnGetApplicationSpecificDriverState = applicationState;
    Revised.pfnGetApplicationSpecificDriverBlobStatus = applicationBlobStatus;
    Revised.pfnGetApplicationSpecificDriverStateBlobSize = applicationStateSize;
  }
  return publish(Destination, Size, Revised, 0);
}

// Command lists: 0114 passes application objects to the entries the runtime
// lets applications call directly. Their bypass headers name the driver
// objects.
void *bypassedObject(void *Application) {
  auto *Header = static_cast<D3D12DDI_RUNTIME_BYPASS_HEADER *>(Application);
  return Header ? Header->pDriverObject : nullptr;
}

D3D12DDI_HCOMMANDLIST toDriver(D3D12DDI_API_HCOMMANDLIST Handle) {
  return {bypassedObject(Handle.pDrvPrivate)};
}
D3D12DDI_HPIPELINESTATE toDriver(D3D12DDI_API_HPIPELINESTATE Handle) {
  return {bypassedObject(Handle.pDrvPrivate)};
}
D3D12DDI_HROOTSIGNATURE toDriver(D3D12DDI_API_HROOTSIGNATURE Handle) {
  return {bypassedObject(Handle.pDrvPrivate)};
}
D3D12DDI_HSTATEOBJECT_0054 toDriver(D3D12DDI_API_HSTATEOBJECT Handle) {
  return {bypassedObject(Handle.pDrvPrivate)};
}
template <typename T> T toDriver(T Value) { return Value; }

template <typename Function, UINT TableIndex, auto Entry> struct BypassedList;
template <UINT TableIndex, auto Entry, typename... Args>
struct BypassedList<void(APIENTRY *)(D3D12DDI_API_HCOMMANDLIST, Args...),
                    TableIndex, Entry> {
  static void APIENTRY call(D3D12DDI_API_HCOMMANDLIST List, Args... Values) {
    (legacyList(TableIndex).*Entry)(toDriver(List), toDriver(Values)...);
  }
};

HRESULT publishList(void *Destination, SIZE_T Size, UINT TableIndex) {
  using Legacy = D3D12DDI_COMMAND_LIST_FUNCS_3D_0108;
  using Revised = D3D12DDI_COMMAND_LIST_FUNCS_3D_0114;
  static_assert(sizeof(Revised) == sizeof(Legacy));
  Revised Table{};
  std::memcpy(&Table, &legacyList(TableIndex), sizeof(Table));
#define WARP_BYPASSED_LIST_DDI(Name)                                           \
  static_assert(offsetof(Revised, Name) == offsetof(Legacy, Name));            \
  Table.Name =                                                                 \
      TableIndex ? BypassedList<decltype(Table.Name), 1, &Legacy::Name>::call  \
                 : BypassedList<decltype(Table.Name), 0, &Legacy::Name>::call;
  WARP_BYPASSED_LIST_DDI(pfnDrawInstanced)
  WARP_BYPASSED_LIST_DDI(pfnDrawIndexedInstanced)
  WARP_BYPASSED_LIST_DDI(pfnDispatch)
  WARP_BYPASSED_LIST_DDI(pfnIaSetTopology)
  WARP_BYPASSED_LIST_DDI(pfnRsSetViewports)
  WARP_BYPASSED_LIST_DDI(pfnRsSetScissorRects)
  WARP_BYPASSED_LIST_DDI(pfnOmSetBlendFactor)
  WARP_BYPASSED_LIST_DDI(pfnOmSetStencilRef)
  WARP_BYPASSED_LIST_DDI(pfnSetPipelineState)
  WARP_BYPASSED_LIST_DDI(pfnSetComputeRootSignature)
  WARP_BYPASSED_LIST_DDI(pfnSetGraphicsRootSignature)
  WARP_BYPASSED_LIST_DDI(pfnSetComputeRootDescriptorTable)
  WARP_BYPASSED_LIST_DDI(pfnSetGraphicsRootDescriptorTable)
  WARP_BYPASSED_LIST_DDI(pfnSetComputeRoot32BitConstant)
  WARP_BYPASSED_LIST_DDI(pfnSetGraphicsRoot32BitConstant)
  WARP_BYPASSED_LIST_DDI(pfnSetComputeRoot32BitConstants)
  WARP_BYPASSED_LIST_DDI(pfnSetGraphicsRoot32BitConstants)
  WARP_BYPASSED_LIST_DDI(pfnSetComputeRootConstantBufferView)
  WARP_BYPASSED_LIST_DDI(pfnSetGraphicsRootConstantBufferView)
  WARP_BYPASSED_LIST_DDI(pfnSetComputeRootShaderResourceView)
  WARP_BYPASSED_LIST_DDI(pfnSetGraphicsRootShaderResourceView)
  WARP_BYPASSED_LIST_DDI(pfnSetComputeRootUnorderedAccessView)
  WARP_BYPASSED_LIST_DDI(pfnSetGraphicsRootUnorderedAccessView)
  WARP_BYPASSED_LIST_DDI(pfnIASetIndexBuffer)
  WARP_BYPASSED_LIST_DDI(pfnIASetVertexBuffers)
  WARP_BYPASSED_LIST_DDI(pfnSOSetTargets)
  WARP_BYPASSED_LIST_DDI(pfnOMSetRenderTargets)
  WARP_BYPASSED_LIST_DDI(pfnOMSetDepthBounds)
  WARP_BYPASSED_LIST_DDI(pfnSetSamplePositions)
  WARP_BYPASSED_LIST_DDI(pfnSetViewInstanceMask)
  WARP_BYPASSED_LIST_DDI(pfnSetPipelineState1)
  WARP_BYPASSED_LIST_DDI(pfnDispatchRays)
  WARP_BYPASSED_LIST_DDI(pfnRSSetShadingRate)
  WARP_BYPASSED_LIST_DDI(pfnDispatchMesh)
  WARP_BYPASSED_LIST_DDI(pfnOmSetFrontAndBackStencilRef)
  WARP_BYPASSED_LIST_DDI(pfnRSSetDepthBias)
  WARP_BYPASSED_LIST_DDI(pfnIASetIndexBufferStripCutValue)
  WARP_BYPASSED_LIST_DDI(pfnSetProgram)
  WARP_BYPASSED_LIST_DDI(pfnDispatchGraph)
#undef WARP_BYPASSED_LIST_DDI
  return publish(Destination, Size, Table, 2);
}

HRESULT fillRevisedTable(D3D12DDI_TABLE_TYPE Type, void *Destination,
                         SIZE_T Size, UINT TableIndex, UINT64 Version) {
  if (Type == D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D) {
    if (TableIndex >= 2)
      return E_INVALIDARG;
    if (Version < D3D12DDI_SUPPORTED_0114) {
      D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 Table = legacyList(TableIndex);
      return publish(Destination, Size, Table, 2);
    }
    return publishList(Destination, Size, TableIndex);
  }
  if (Version >= D3D12DDI_SUPPORTED_0121)
    return publishCore<D3D12DDI_DEVICE_FUNCS_CORE_0121>(Destination, Size);
  if (Version >= D3D12DDI_SUPPORTED_0119)
    return publishCore<D3D12DDI_DEVICE_FUNCS_CORE_0119>(Destination, Size);
  if (Version >= D3D12DDI_SUPPORTED_0116)
    return publishCore<D3D12DDI_DEVICE_FUNCS_CORE_0116>(Destination, Size);
  if (Version >= D3D12DDI_SUPPORTED_0113)
    return publishCore<D3D12DDI_DEVICE_FUNCS_CORE_0113>(Destination, Size);
  if (Version >= D3D12DDI_SUPPORTED_0112)
    return publishCore<D3D12DDI_DEVICE_FUNCS_CORE_0112>(Destination, Size);
  return publishCore<D3D12DDI_DEVICE_FUNCS_CORE_0111>(Destination, Size);
}
#endif
} // namespace

HRESULT feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE Type,
                                            void *Destination, SIZE_T Size,
                                            UINT TableIndex, UINT64 Version) {
  if (Type != D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D && TableIndex)
    return E_INVALIDARG;
#ifdef FEME_WARP_DDI_0122
  if (Version > D3D12DDI_SUPPORTED_0110 &&
      (Type == D3D12DDI_TABLE_TYPE_DEVICE_CORE ||
       Type == D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D))
    return fillRevisedTable(Type, Destination, Size, TableIndex, Version);
#else
  (void)Version;
#endif
  switch (Type) {
  case D3D12DDI_TABLE_TYPE_DEVICE_CORE: {
    D3D12DDI_DEVICE_FUNCS_CORE_0109 Table{};
    buildCoreTable(Table);
    return publish(Destination, Size, Table, 0);
  }
  case D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D: {
    D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 Table{};
    Table.pfnExecuteCommandLists =
        UnsupportedDDI<decltype(Table.pfnExecuteCommandLists),
                       pfnExecuteCommandListsQueueEntry>::call;
    Table.pfnUpdateTileMappings =
        UnsupportedDDI<decltype(Table.pfnUpdateTileMappings),
                       pfnUpdateTileMappingsQueueEntry>::call;
    Table.pfnCopyTileMappings =
        UnsupportedDDI<decltype(Table.pfnCopyTileMappings),
                       pfnCopyTileMappingsQueueEntry>::call;
    Table.pfnSignalFence = UnsupportedDDI<decltype(Table.pfnSignalFence),
                                          pfnSignalFenceQueueEntry>::call;
    Table.pfnWaitForFence = UnsupportedDDI<decltype(Table.pfnWaitForFence),
                                           pfnWaitForFenceQueueEntry>::call;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    Table.pfnExecuteCommandLists = executeLists;
    Table.pfnUpdateTileMappings = updateTileMappings;
    Table.pfnCopyTileMappings = copyTileMappings;
#endif
    return publish(Destination, Size, Table, 1);
  }
  case D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D: {
    if (TableIndex >= 2)
      return E_INVALIDARG;
    D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 Table{};
    buildListTable(Table, TableIndex);
    return publish(Destination, Size, Table, 2);
  }
  case D3D12DDI_TABLE_TYPE_DXGI: {
    // Stock publishes the DXGI 1.4 base table; its present, multiplane
    // overlay and present-duration entries stay null. The inbox D3D12 runtime
    // presents through the command list and does not query this table.
    if (!Destination || Size < sizeof(DXGI1_4_DDI_BASE_FUNCTIONS))
      return E_INVALIDARG;
    DXGI1_4_DDI_BASE_FUNCTIONS Table{};
    Table.pfnGetGammaCaps = dxgiGammaCaps;
    Table.pfnSetResourcePriority = dxgiResourcePriority;
    Table.pfnQueryResourceResidency = dxgiResourceResidency;
    Table.pfnTrimResidencySet = dxgiTrimResidencySet;
#define DXGI_UNSUPPORTED(Slot)                                                 \
  Table.Slot = UnsupportedDDI<decltype(Table.Slot), Slot##DxgiEntry>::call;
    DXGI_UNSUPPORTED(pfnSetDisplayMode)
    DXGI_UNSUPPORTED(pfnRotateResourceIdentities)
    DXGI_UNSUPPORTED(pfnBlt)
    DXGI_UNSUPPORTED(pfnResolveSharedResource)
    DXGI_UNSUPPORTED(pfnBlt1)
    DXGI_UNSUPPORTED(pfnOfferResources)
    DXGI_UNSUPPORTED(pfnReclaimResources)
    DXGI_UNSUPPORTED(pfnPresent1)
#undef DXGI_UNSUPPORTED
    std::memset(Destination, 0, Size);
    std::memcpy(Destination, &Table, sizeof(Table));
    return S_OK;
  }
  case D3D12DDI_TABLE_TYPE_0096_EXTENDED_FEATURES: {
#ifdef FEME_WARP_DDI_0122
    if (Version >= D3D12DDI_SUPPORTED_0115) {
      D3D12DDI_EXTENDED_FEATURES_FUNCS_0096 Table{
          previewFeatures<true>, previewFeatureVersions<true>,
          enablePreviewFeature<true>, extendedCallbacks};
      return publish(Destination, Size, Table, 3);
    }
    D3D12DDI_EXTENDED_FEATURES_FUNCS_0096 Table{
        previewFeatures<false>, previewFeatureVersions<false>,
        enablePreviewFeature<false>, extendedCallbacks};
#else
    D3D12DDI_EXTENDED_FEATURES_FUNCS_0096 Table{
        extendedFeatures, extendedVersions, enableExtendedFeature,
        extendedCallbacks};
#endif
    return publish(Destination, Size, Table, 3);
  }
#ifdef FEME_WARP_DDI_0122
  case D3D12DDI_TABLE_TYPE_0115_LINEAR_ALGEBRA: {
    if (Version < D3D12DDI_SUPPORTED_0115)
      return E_NOTIMPL;
    // Like stock, a larger table is accepted and only its prefix written.
    if (!Destination || Size < sizeof(D3D12DDI_LINEAR_ALGEBRA_FUNCS_0115))
      return E_INVALIDARG;
    D3D12DDI_LINEAR_ALGEBRA_FUNCS_0115 Table{linearAlgebraDestinationInfo,
                                             convertLinearAlgebraMatrix};
    std::memcpy(Destination, &Table, sizeof(Table));
    return S_OK;
  }
  case D3D12DDI_TABLE_TYPE_0110_STATE_OBJECTS_EXPERIMENT: {
    // Like stock, a larger table is accepted and only its prefix written.
    if (!Destination ||
        Size < sizeof(feme::probe::WarpStateObjectsExperimentFuncs))
      return E_INVALIDARG;
    feme::probe::WarpStateObjectsExperimentFuncs Table{
        stateObjectsExperimentObject, stateObjectsExperimentList};
    std::memcpy(Destination, &Table, sizeof(Table));
    return S_OK;
  }
#endif
  default:
    return E_NOTIMPL;
  }
}

#ifdef FEME_WARP_DDI_0122
UINT feme::probe::warpWorkGraphsTier() { return WarpWorkGraphsTier1_1; }

UINT32 feme::probe::warpSupportedDDIVersions(UINT64 *Versions,
                                             UINT32 Capacity) {
  // Stock negotiates 0110 to 0120 and then 0122; FeMe stops at 0122, the
  // last revision whose tables it adapts.
  static constexpr UINT64 Supported[] = {
      D3D12DDI_SUPPORTED_0110, D3D12DDI_SUPPORTED_0111,
      D3D12DDI_SUPPORTED_0112, D3D12DDI_SUPPORTED_0113,
      D3D12DDI_SUPPORTED_0114, D3D12DDI_SUPPORTED_0115,
      D3D12DDI_SUPPORTED_0116, D3D12DDI_SUPPORTED_0117,
      D3D12DDI_SUPPORTED_0118, D3D12DDI_SUPPORTED_0119,
      D3D12DDI_SUPPORTED_0120, D3D12DDI_SUPPORTED_0122};
  UINT32 Count = UINT32(std::size(Supported));
  for (UINT32 Index = 0; Versions && Index < Count && Index < Capacity; ++Index)
    Versions[Index] = Supported[Index];
  return Count;
}

namespace {
// The linear algebra matrix operations this driver reports, with stock's
// rules. FeMe runs waves of 4 lanes (stock's minimum), so every native shape
// is 4 x 4 x 4. Matrices of FP8 are emulated, and so are not native; vector
// multiplies accept FP8 inputs.
namespace linalgcaps {
using DataType = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_0115;
using Flags = D3D12DDI_LINEAR_ALGEBRA_MULTIPLICATION_SUPPORT_FLAGS_0115;
constexpr UINT WaveSize = 4;
constexpr UINT MaxThreadGroupSize = 1024;
constexpr DataType NativeTypes[] = {D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT16,
                                    D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT16,
                                    D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT32,
                                    D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT32,
                                    D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT16,
                                    D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT32,
                                    D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT8,
                                    D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT8};
constexpr DataType AllTypes[] = {D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT16,
                                 D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT16,
                                 D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT32,
                                 D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT32,
                                 D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT16,
                                 D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT32,
                                 D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT8,
                                 D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT8,
                                 D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E4M3FN,
                                 D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E5M2};
constexpr DataType VectorResultTypes[] = {
    D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT16,
    D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT16,
    D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT32,
    D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT32,
    D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT16,
    D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT32};
// Every outer-product result type must also accumulate-store, and only the
// float types do.
constexpr DataType FloatTypes[] = {D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT16,
                                   D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT32};

bool native(DataType Type) {
  for (DataType Known : NativeTypes)
    if (Known == Type)
      return true;
  return false;
}

bool floatType(DataType Type) {
  return Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT16 ||
         Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT32;
}

bool f8(DataType Type) {
  return Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E4M3FN ||
         Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E5M2;
}

bool sub32(DataType Type) {
  return f8(Type) || Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT16 ||
         Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT16 ||
         Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT16 ||
         Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT8 ||
         Type == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT8;
}

// A wave size of 0 means any, and is answered for the minimum.
bool waveInRange(UINT Size) { return Size == 0 || Size == WaveSize; }

bool shapeSupported(const D3D12DDI_LINEAR_ALGEBRA_MATRIX_SHAPE_0115_2 &Shape) {
  return Shape.M % WaveSize == 0 && Shape.K % 4 == 0 && Shape.N % WaveSize == 0;
}

Flags multiplyFlags(DataType Accumulator) {
  return sub32(Accumulator)
             ? D3D12DDI_LINEAR_ALGEBRA_MULTIPLICATION_SUPPORT_FLAG_SUPPORTED |
                   D3D12DDI_LINEAR_ALGEBRA_MULTIPLICATION_SUPPORT_FLAG_EMULATED_OUTPUTS
             : D3D12DDI_LINEAR_ALGEBRA_MULTIPLICATION_SUPPORT_FLAG_SUPPORTED;
}

bool multiplySupported(
    const D3D12DDI_LINEAR_ALGEBRA_WAVE_MATRIX_MULTIPLY_INPUTS_0115 &Inputs) {
  return native(Inputs.MatrixAComponentType) &&
         native(Inputs.MatrixBComponentType) &&
         native(Inputs.AccumulatorComponentType) &&
         waveInRange(Inputs.WaveSize);
}

Flags vectorFlags(DataType Vector, DataType Matrix, DataType Bias,
                  DataType Result) {
  bool BiasAccepted =
      Bias == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_NONE || Bias == Result;
  // No 8-bit results, and native() already excludes FP8 results.
  if (!BiasAccepted || !native(Result) ||
      Result == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT8 ||
      Result == D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT8 ||
      (!native(Vector) && !f8(Vector)) || (!native(Matrix) && !f8(Matrix)))
    return D3D12DDI_LINEAR_ALGEBRA_MULTIPLICATION_SUPPORT_FLAG_NONE;
  Flags Value = multiplyFlags(Result);
  if (f8(Matrix))
    Value |=
        D3D12DDI_LINEAR_ALGEBRA_MULTIPLICATION_SUPPORT_FLAG_EMULATED_INPUTS;
  return Value;
}

template <typename Operation> HRESULT commonGranular(Operation &Data) {
  switch (Data.OperationType) {
  case D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_THREAD_VECTOR_MATRIX_MULTIPLY: {
    auto &Query = Data.ThreadVectorMatrixMultiply;
    Query.SupportFlags =
        vectorFlags(Query.VectorInputType, Query.MatrixInputType,
                    Query.BiasInputType, Query.VectorResultType);
    return S_OK;
  }
  case D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_THREAD_OUTER_PRODUCT: {
    auto &Query = Data.ThreadOuterProductSupport;
    Query.Supported = floatType(Query.InputComponentType) &&
                      floatType(Query.ResultComponentType);
    return S_OK;
  }
  case D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_ATOMIC_ACCUMULATE_STORE: {
    auto &Query = Data.AccumulateStore;
    BOOL Supported = floatType(Query.ComponentType);
    Query.RWByteAddressBufferSupported = Supported;
    Query.GroupSharedSupported = Supported;
    return S_OK;
  }
  default:
    return E_INVALIDARG;
  }
}

// Feature version 0115_1: shape lists and minimum sizes.
HRESULT granular(D3D12DDI_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT_0115 &Data) {
  switch (Data.OperationType) {
  case D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_MATRIX_CONSTRUCTION: {
    auto &Query = Data.MatrixConstruction;
    UINT Minimum = native(Query.ComponentType) ? 4 : 0;
    Query.MinM = Query.MinK = Query.MinN = Minimum;
    return S_OK;
  }
  case D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_WAVE_MATRIX_MULTIPLY: {
    auto &Query = Data.WaveMatrixMultiply;
    if (!multiplySupported(Query.Inputs)) {
      Query.SupportFlags =
          D3D12DDI_LINEAR_ALGEBRA_MULTIPLICATION_SUPPORT_FLAG_NONE;
      Query.NumShapes = 0;
      return S_OK;
    }
    Query.SupportFlags = multiplyFlags(Query.Inputs.AccumulatorComponentType);
    if (Query.Shapes && Query.NumShapes >= 1)
      Query.Shapes[0] = {WaveSize, 4, WaveSize};
    Query.NumShapes = 1;
    return S_OK;
  }
  case D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_THREADGROUP_MATRIX_MULTIPLY: {
    auto &Query = Data.ThreadGroupMatrixMultiply;
    bool Supported = multiplySupported(Query.WaveInputs);
    Query.SupportFlags =
        Supported ? multiplyFlags(Query.WaveInputs.AccumulatorComponentType)
                  : D3D12DDI_LINEAR_ALGEBRA_MULTIPLICATION_SUPPORT_FLAG_NONE;
    Query.MinThreadGroupSize = Supported ? WaveSize : 0;
    Query.MaxThreadGroupSize = Supported ? MaxThreadGroupSize : 0;
    Query.PreferredThreadGroupSize = Supported ? WaveSize : 0;
    return S_OK;
  }
  default:
    return commonGranular(Data);
  }
}

// Feature version 0115_2: one shape in, a yes or no out.
HRESULT
granular(D3D12DDI_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT_0115_2 &Data) {
  switch (Data.OperationType) {
  case D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_MATRIX_CONSTRUCTION: {
    auto &Query = Data.MatrixConstruction;
    Query.Supported = native(Query.ComponentType) &&
                      waveInRange(Query.WaveSize) &&
                      shapeSupported(Query.Shape);
    return S_OK;
  }
  case D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_WAVE_MATRIX_MULTIPLY: {
    auto &Query = Data.WaveMatrixMultiply;
    Query.SupportFlags =
        multiplySupported(Query.Inputs) && shapeSupported(Query.Shape)
            ? multiplyFlags(Query.Inputs.AccumulatorComponentType)
            : D3D12DDI_LINEAR_ALGEBRA_MULTIPLICATION_SUPPORT_FLAG_NONE;
    return S_OK;
  }
  case D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_THREADGROUP_MATRIX_MULTIPLY: {
    auto &Query = Data.ThreadGroupMatrixMultiply;
    bool Supported =
        multiplySupported(Query.WaveInputs) && shapeSupported(Query.Shape);
    Query.SupportFlags =
        Supported ? multiplyFlags(Query.WaveInputs.AccumulatorComponentType)
                  : D3D12DDI_LINEAR_ALGEBRA_MULTIPLICATION_SUPPORT_FLAG_NONE;
    Query.MinThreadGroupSize = Supported ? WaveSize : 0;
    Query.MaxThreadGroupSize = Supported ? MaxThreadGroupSize : 0;
    Query.PreferredThreadGroupSize = Supported ? WaveSize : 0;
    return S_OK;
  }
  default:
    return commonGranular(Data);
  }
}

// Every native configuration of one operation, in stock's order. NumEntries
// is the capacity in and the total out; entries past the capacity are
// counted but not written.
HRESULT enumerate(D3D12DDI_LINEAR_ALGEBRA_OPERATION_ENUMERATION_0115_2 &Data) {
  UINT Capacity = Data.NumEntries, Written = 0;
  auto Put = [&](auto *Entries, const auto &Entry) {
    if (Entries && Written < Capacity)
      Entries[Written] = Entry;
    ++Written;
  };
  switch (Data.OperationType) {
  case D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_MATRIX_CONSTRUCTION:
    for (DataType Type : NativeTypes)
      Put(Data.MatrixConstruction,
          D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONSTRUCTION_ENUMERATION_ENTRY_0115_2{
              Type, WaveSize, WaveSize, {WaveSize, 4, WaveSize}});
    break;
  case D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_WAVE_MATRIX_MULTIPLY:
  case D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_THREADGROUP_MATRIX_MULTIPLY:
    for (DataType A : NativeTypes)
      for (DataType B : NativeTypes)
        for (DataType Accumulator : NativeTypes) {
          if (Data.OperationType ==
              D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_WAVE_MATRIX_MULTIPLY)
            Put(Data.WaveMatrixMultiply,
                D3D12DDI_LINEAR_ALGEBRA_WAVE_MATRIX_MULTIPLY_ENUMERATION_ENTRY_0115_2{
                    WaveSize,
                    WaveSize,
                    A,
                    B,
                    Accumulator,
                    multiplyFlags(Accumulator),
                    {WaveSize, 4, WaveSize}});
          else
            Put(Data.ThreadGroupMatrixMultiply,
                D3D12DDI_LINEAR_ALGEBRA_THREADGROUP_MATRIX_MULTIPLY_ENUMERATION_ENTRY_0115_2{
                    WaveSize,
                    WaveSize,
                    A,
                    B,
                    Accumulator,
                    multiplyFlags(Accumulator),
                    {WaveSize, 4, WaveSize},
                    WaveSize,
                    MaxThreadGroupSize,
                    WaveSize});
        }
    break;
  case D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_THREAD_VECTOR_MATRIX_MULTIPLY:
    for (DataType Vector : AllTypes)
      for (DataType Matrix : AllTypes)
        for (DataType Result : VectorResultTypes)
          for (DataType Bias : {D3D12DDI_LINEAR_ALGEBRA_DATATYPE_NONE, Result})
            Put(Data.ThreadVectorMatrixMultiply,
                D3D12DDI_LINEAR_ALGEBRA_THREAD_VECTOR_MATRIX_MULTIPLY_ENUMERATION_ENTRY_0115_2{
                    Vector, Matrix, Bias, Result,
                    vectorFlags(Vector, Matrix, Bias, Result)});
    break;
  case D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_THREAD_OUTER_PRODUCT:
    for (DataType Input : FloatTypes)
      for (DataType Result : FloatTypes)
        Put(Data.ThreadOuterProduct,
            D3D12DDI_LINEAR_ALGEBRA_THREAD_OUTER_PRODUCT_ENUMERATION_ENTRY_0115_2{
                Input, Result});
    break;
  case D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_ATOMIC_ACCUMULATE_STORE:
    for (DataType Type : FloatTypes)
      Put(Data.AccumulateStore,
          D3D12DDI_LINEAR_ALGEBRA_ATOMIC_ACCUMULATE_STORE_ENUMERATION_ENTRY_0115_2{
              Type, TRUE, TRUE});
    break;
  default:
    return E_INVALIDARG;
  }
  Data.NumEntries = Written;
  return S_OK;
}
} // namespace linalgcaps
} // namespace

bool feme::probe::warpPreviewCaps(const D3D12DDIARG_GETCAPS &Args,
                                  HRESULT &Result) {
  // Like stock, every answer requires the exact data size.
  auto Answer = [&](auto Value) {
    if (!Args.pData || Args.DataSize != sizeof(Value)) {
      Result = E_UNEXPECTED;
      return true;
    }
    std::memcpy(Args.pData, &Value, sizeof(Value));
    Result = S_OK;
    return true;
  };
  switch (Args.Type) {
  case D3D12DDICAPS_TYPE_0011_SHADER_MODELS: {
    if (!Args.pData ||
        Args.DataSize != sizeof(D3D12DDI_D3D12_SHADER_MODELS_DATA_0011)) {
      Result = E_INVALIDARG;
      return true;
    }
    static constexpr D3D12DDI_SHADER_MODEL Models[] = {
        D3D12DDI_SHADER_MODEL_5_1_RELEASE_0011,
        D3D12DDI_SHADER_MODEL_6_0_RELEASE_0011,
        D3D12DDI_SHADER_MODEL_6_1_RELEASE_0033,
        D3D12DDI_SHADER_MODEL_6_2_RELEASE_0042,
        D3D12DDI_SHADER_MODEL_6_3_RELEASE_0054,
        D3D12DDI_SHADER_MODEL_6_4_RELEASE_0062,
        D3D12DDI_SHADER_MODEL_6_5_RELEASE_0071,
        D3D12DDI_SHADER_MODEL_6_6_RELEASE_0082,
        D3D12DDI_SHADER_MODEL_6_7_RELEASE_0093,
        D3D12DDI_SHADER_MODEL_6_8_RELEASE_0108,
        D3D12DDI_SHADER_MODEL_6_9_RELEASE_0120,
        D3D12DDI_SHADER_MODEL_6_10_RELEASE_0120};
    auto *Data =
        static_cast<D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 *>(Args.pData);
    if (!Data->pNumShaderModelsSupported) {
      Result = E_INVALIDARG;
      return true;
    }
    UINT Capacity =
        Data->pShaderModelsSupported ? *Data->pNumShaderModelsSupported : 0;
    *Data->pNumShaderModelsSupported = UINT(std::size(Models));
    Result = S_OK;
    if (Data->pShaderModelsSupported) {
      if (Capacity < std::size(Models))
        Result = HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
      else
        std::memcpy(Data->pShaderModelsSupported, Models, sizeof(Models));
    }
    return true;
  }
  case D3D12DDICAPS_TYPE_TIGHT_ALIGNMENT_TIER_0111:
    return Answer(D3D12DDI_TIGHT_ALIGNMENT_TIER_DATA_0111{
        D3D12DDI_TIGHT_ALIGNMENT_TIER_NOT_SUPPORTED});
  case D3D12DDICAPS_TYPE_GUID_TEXTURE_LAYOUT_TIER_0111:
    return Answer(D3D12DDI_GUID_TEXTURE_LAYOUT_TIER_DATA_0111{
        D3D12DDI_GUID_TEXTURE_LAYOUT_TIER_NOT_SUPPORTED});
  case D3D12DDICAPS_TYPE_GUID_TEXTURE_LAYOUT_GUID_SUPPORT_0111:
    if (!Args.pData ||
        Args.DataSize !=
            sizeof(D3D12DDI_GUID_TEXTURE_LAYOUT_GUID_SUPPORT_DATA_0111))
      Result = E_UNEXPECTED;
    else {
      static_cast<D3D12DDI_GUID_TEXTURE_LAYOUT_GUID_SUPPORT_DATA_0111 *>(
          Args.pData)
          ->GuidSupported = FALSE;
      Result = S_OK;
    }
    return true;
  case D3D12DDICAPS_TYPE_GUID_TEXTURE_LAYOUT_GUID_SUPPORT_0118:
    if (!Args.pData ||
        Args.DataSize !=
            sizeof(D3D12DDI_GUID_TEXTURE_LAYOUT_GUID_SUPPORT_DATA_0118))
      Result = E_UNEXPECTED;
    else {
      auto *Data =
          static_cast<D3D12DDI_GUID_TEXTURE_LAYOUT_GUID_SUPPORT_DATA_0118 *>(
              Args.pData);
      Data->Support1 = D3D12DDI_LAYOUT_SUPPORT1_NONE;
      Data->Support2 = D3D12DDI_LAYOUT_SUPPORT2_NONE;
      Data->GuidSupported = FALSE;
      Result = S_OK;
    }
    return true;
  case D3D12DDICAPS_TYPE_0112_NATIVE_FENCE_SUPPORT:
    return Answer(D3D12DDICAPS_NATIVE_FENCE_SUPPORT_DATA_0112{FALSE});
  case D3D12DDI_APPLICATION_SPECIFIC_DRIVER_STATE_113:
    return Answer(
        D3D12DDI_FEATURE_DATA_APPLICATION_SPECIFIC_DRIVER_STATE_113{FALSE});
  case D3D12DDI_CAPS_TYPE_DUMP_FILE:
    return Answer(D3D12DDI_FEATURE_DATA_DUMP_FILE_0121{
        D3D12DDI_DUMP_FILE_TIER_NOT_SUPPORTED, 0});
  case D3D12DDICAPS_TYPE_VARIABLE_GROUPSHARED_LIMITS:
    // As stock reports. Groupshared memory is sized per shader from its
    // declared use, so nothing caps it below this.
    return Answer(
        D3D12DDI_VARIABLE_GROUPSHARED_LIMITS_DATA{65536, 65536, 65536});
  case D3D12DDICAPS_TYPE_OPTIONS_0122:
    // One-dimensional dispatches reach UINT32_MAX groups (dispatchInRange)
    // and buffer views take byte offsets (makeBufferView), as stock reports.
    return Answer(D3D12DDI_OPTIONS_DATA_0122{UINT32_MAX, UINT32_MAX, TRUE});
  case D3D12DDICAPS_TYPE_DEBUG_BREAK:
    // Stock reports CPU breakpoints. FeMe lowers DebugBreak to a no-op, so
    // no break mode is supported.
    return Answer(D3D12DDI_FEATURE_DATA_DEBUG_BREAK_0122{FALSE, FALSE, FALSE});
  case D3D12DDICAPS_TYPE_0123_USERMODE_SUBMISSION_SUPPORT:
    if (!Args.pData ||
        Args.DataSize !=
            sizeof(D3D12DDICAPS_USERMODE_SUBMISSION_SUPPORT_DATA_0123))
      Result = E_UNEXPECTED;
    else {
      static_cast<D3D12DDICAPS_USERMODE_SUBMISSION_SUPPORT_DATA_0123 *>(
          Args.pData)
          ->UserModeSubmissionSupportFlags =
          D3D12DDICAPS_USERMODE_SUBMISSION_SUPPORT_FLAG_0123_NONE;
      Result = S_OK;
    }
    return true;
  // MaybeReorderThread does not reorder, which the specification allows, so
  // FeMe reports FALSE where stock reports TRUE (W8 D2, accepted deviation).
  case D3D12DDICAPS_TYPE_OPTIONS_0118:
    return Answer(D3D12DDI_OPTIONS_DATA_0118{FALSE});
  case D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_TIER:
    return Answer(D3D12DDI_LINEAR_ALGEBRA_TIER_1_0);
  case D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT: {
    // The layout follows the feature version the runtime enabled.
    Result = E_UNEXPECTED;
    if (LinearAlgebraVersion.load() <
        D3D12DDI_FEATURE_VERSION_LINEAR_ALGEBRA_0115_2) {
      if (Args.pData &&
          Args.DataSize ==
              sizeof(D3D12DDI_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT_0115))
        Result = linalgcaps::granular(
            *static_cast<D3D12DDI_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT_0115
                             *>(Args.pData));
    } else if (
        Args.pData &&
        Args.DataSize ==
            sizeof(D3D12DDI_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT_0115_2)) {
      Result = linalgcaps::granular(
          *static_cast<D3D12DDI_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT_0115_2
                           *>(Args.pData));
    }
    return true;
  }
  // Query forms and enumeration are 0115_2 additions.
  case D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_QUERY_FORMS: {
    if (LinearAlgebraVersion.load() <
        D3D12DDI_FEATURE_VERSION_LINEAR_ALGEBRA_0115_2) {
      Result = E_INVALIDARG;
      return true;
    }
    const auto Both = D3D12DDI_LINEAR_ALGEBRA_QUERY_FORM_FLAG_GRANULAR |
                      D3D12DDI_LINEAR_ALGEBRA_QUERY_FORM_FLAG_ENUMERATION;
    return Answer(D3D12DDI_LINEAR_ALGEBRA_QUERY_FORMS_0115_2{Both, Both, Both,
                                                             Both, Both, Both});
  }
  case D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_OPERATION_ENUMERATION:
    if (LinearAlgebraVersion.load() <
        D3D12DDI_FEATURE_VERSION_LINEAR_ALGEBRA_0115_2)
      Result = E_INVALIDARG;
    else if (!Args.pData ||
             Args.DataSize !=
                 sizeof(D3D12DDI_LINEAR_ALGEBRA_OPERATION_ENUMERATION_0115_2))
      Result = E_UNEXPECTED;
    else
      Result = linalgcaps::enumerate(
          *static_cast<D3D12DDI_LINEAR_ALGEBRA_OPERATION_ENUMERATION_0115_2 *>(
              Args.pData));
    return true;
  default:
    return false;
  }
}

UINT32 feme::probe::warpLinearAlgebraVersion() {
  return LinearAlgebraVersion.load();
}

void feme::probe::setWarpLinearAlgebraVersion(UINT32 Version) {
  LinearAlgebraVersion.store(Version);
}

HRESULT feme::probe::convertWarpLinearAlgebraMatrix(
    const D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115 &Info,
    const void *Source, UINT64 SourceBytes, void *Destination,
    UINT64 DestinationBytes) {
  linalg::Plan P;
  HRESULT Result = linalg::planConversion(Info, P);
  if (FAILED(Result))
    return Result;
  return linalg::convert(Info, P, Source, SourceBytes, Destination,
                         DestinationBytes);
}
#endif

extern "C" __declspec(dllexport) const char *APIENTRY
FeMeWarpGetLastUnsupportedDDI() {
  return LastUnsupported.load();
}

extern "C" __declspec(dllexport) void APIENTRY
FeMeWarpGetTableAudit(feme::probe::WarpPrototypeTableAudit *Audit) {
  if (!Audit) {
    OutputDebugStringA("FeMe WARP table audit requires an output pointer.\n");
    return;
  }
  *Audit = {PublishedTables[0].load(),      PublishedTables[1].load(),
            PublishedTables[2].load(),      PublishedTables[3].load(),
            ExecutableShaderQueries.load(), UnsupportedCalls.load(),
            CompiledShadersCreated.load(),  CompiledShadersDestroyed.load(),
            PipelinesCreated.load(),        PipelinesDestroyed.load()};
}

extern "C" __declspec(dllexport) void APIENTRY
FeMeWarpGetCommandAudit(UINT *Dispatches, UINT *Copies) {
  if (!Dispatches || !Copies) {
    OutputDebugStringA("FeMe WARP command audit requires output pointers.\n");
    return;
  }
  *Dispatches = DispatchesExecuted.load();
  *Copies = CopiesExecuted.load();
}

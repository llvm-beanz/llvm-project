//===- BootstrapStub.cpp - Direct D3D12 UMD DDI table responder ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This minimal OpenAdapter12 fills a public D3D12DDI_ADAPTERFUNCS table.
// DirectHarness.cpp invokes it by hand, independently of Windows routing.
// windows-warp-interposition also builds it as a local d3d10warp.dll and
// measures stock D3D12's adapter negotiation through Microsoft's WARP identity.
// The default/bootstrap variants deliberately return E_NOTIMPL; the W0(g)
// audit variant additionally initializes WARP KMD objects but still does not
// implement a real device, resource, or command contract. By default no
// supported DDI versions are advertised. W0(g)'s audit variant defines
// FEME_BOOTSTRAP_PINNED_VERSION (one public D3D12DDI_SUPPORTED_00NN value) to
// observe what the stock runtime asks for once negotiation can succeed. The
// pre-device GetCaps queries observed by W0(g) receive minimal responses:
// D3D12_OPTIONS reports only baseline tiers, optional shader caps are clear,
// and the pipeline query is capped at feature level 11_0. These negotiation
// responses are only probes; the shim implements no graphics/resource work.
//
// The W0(g) callback-table audit checks individual function pointers without
// invoking them. The separate WARP-device-context variant does invoke the
// core-layer allocation callback for its private DMA buffer and matching
// teardown; it still does not create application resources.
// FEME_BOOTSTRAP_WARP_PROTOTYPE additionally publishes fail-closed diagnostic
// tables. It reports no texture formats and rejects executable shader creation;
// the runtime's shader initialization still prevents an application device.
// FEME_BOOTSTRAP_PROBE_CALLBACK additionally invokes exactly one pure
// user-mode, non-allocation callback (pfnSetErrorCb, the documented
// mechanism for a driver to report a device error to the runtime) with a
// truthful E_NOTIMPL, wrapped in SEH (__try/__except) so an unexpected fault
// is observed rather than silently tearing down the whole process.
//
// FEME_BOOTSTRAP_PROBE_PAGING_QUEUE is a separate opt-in experiment using
// the public KT create/destroy paging-queue callbacks and hRTDevice handle.
// It supplies no private driver data and submits no memory or GPU work.
// A successful round trip still ends in E_NOTIMPL, not a working device;
// callback failures and exceptions are preserved in the probe telemetry.
//
// FEME_BOOTSTRAP_PROBE_GPU_VA separately reserves/frees 64 KiB of unmapped
// GPU address space through the public KT callbacks. This is not allocation
// or CPU memory. A rejected reservation is reported without attempting free.
//
//===----------------------------------------------------------------------===//

#include "BootstrapAudit.h"
#include "WarpAllocationInfo.h"
#include "WarpDeviceState.h"
#ifdef FEME_BOOTSTRAP_PROBE_WARP_DEVICE_CONTEXT
#include "WarpHeap.h"
#endif
#ifdef FEME_BOOTSTRAP_WARP_PROTOTYPE
#include "WarpTables.h"
#endif

#include <windows.h>
#include <winternl.h>

#include <d3d10umddi.h>
#include <d3d12umddi.h>
#include <dxgi.h>

#include <cstddef>
#include <cstring>
#include <limits>
#include <new>

#if defined(FEME_BOOTSTRAP_PROBE_CALLBACK) &&                                  \
    defined(FEME_BOOTSTRAP_PROBE_PAGING_QUEUE)
#error "Run diagnostic-error and paging-queue probes separately."
#endif

#if defined(FEME_BOOTSTRAP_PROBE_GPU_VA) &&                                    \
    (defined(FEME_BOOTSTRAP_PROBE_CALLBACK) ||                                 \
     defined(FEME_BOOTSTRAP_PROBE_PAGING_QUEUE))
#error "Run GPU VA reservation separately from the other callback probes."
#endif

#if defined(FEME_BOOTSTRAP_PROBE_MONITORED_FENCE) &&                           \
    (defined(FEME_BOOTSTRAP_PROBE_CALLBACK) ||                                 \
     defined(FEME_BOOTSTRAP_PROBE_PAGING_QUEUE) ||                             \
     defined(FEME_BOOTSTRAP_PROBE_GPU_VA))
#error "Run monitored-fence probing separately from the other callback probes."
#endif

namespace {
struct Counters {
  LONG OpenAdapter12 = 0;
  LONG CalcPrivateDeviceSize = 0;
  LONG GetSupportedVersions = 0;
  LONG GetCaps = 0;
  LONG GetOptionalDDITables = 0;
  LONG FillDDITable = 0;
  LONG CreateDevice = 0;
  LONG CloseAdapter = 0;
  LONG DestroyDevice = 0;
};
Counters GCalls;
HANDLE GWarpRuntimeAdapter = nullptr;
D3D12DDI_HRTTABLE GCommandListTables[2] = {};
#ifdef FEME_WARP_DDI_0122
// Like stock, CreateDevice records the negotiated version for FillDDITable.
UINT64 GNegotiatedVersion = D3D12DDI_SUPPORTED_0110;
#endif

// W0(g)'s audit evidence: which public D3D12DDICAPS_TYPE values GetCaps is
// queried with, and whether CreateDevice's publicly documented thunk-service
// pointers (pKTCallbacks/p12UMCallbacks) are populated. Logging this does not
// implement any capability or device contract.
constexpr UINT32 MaxCapsTypeLog = 32;
LONG GCapsTypeLog[MaxCapsTypeLog] = {};
UINT32 GCapsDataSizeLog[MaxCapsTypeLog] = {};
LONG GCapsResultLog[MaxCapsTypeLog] = {};
LONG GCapsTypeLogCount = 0; // Total GetCaps calls observed, unclamped.

struct CreateDeviceAudit {
  LONG Captured = 0;
  UINT Interface = 0;
  UINT Version = 0;
  LONG HasKTCallbacks = 0;
  LONG HasUMCallbacks = 0;
  // W0(g) follow-up: individual pointer null-checks, read-only, one level
  // deeper than the outer table pointers above.
  LONG HasKTAllocateCb = 0;
  LONG HasKTDeallocateCb = 0;
  LONG HasUMSetErrorCb = 0;
};
CreateDeviceAudit GCreateDeviceAudit;
feme::probe::BootstrapContractAudit GContractAudit;
feme::probe::PagingQueueProbe GPagingQueueProbe;
feme::probe::GpuVirtualAddressProbe GGpuVirtualAddressProbe;
feme::probe::MonitoredFenceProbe GMonitoredFenceProbe;
feme::probe::WarpPrivateAdapterInfoProbe GWarpPrivateAdapterInfoProbe;
feme::probe::WarpContextProbe GWarpContextProbe;
feme::probe::WarpDeviceContextProbe GWarpDeviceContextProbe;

#ifdef FEME_BOOTSTRAP_PROBE_WARP_PRIVATE_INFO
struct WarpPrivateAdapterInfo {
  UINT32 Version;
  UINT32 WddmVersion;
  UINT32 DriverCaps;
};
static_assert(sizeof(WarpPrivateAdapterInfo) == 3 * sizeof(UINT32));
#endif

#if defined(FEME_BOOTSTRAP_PROBE_WARP_CONTEXT) ||                              \
    defined(FEME_BOOTSTRAP_PROBE_WARP_DEVICE_CONTEXT)
using feme::probe::WarpPrivateContextBuffer;
#endif

#ifdef FEME_BOOTSTRAP_PROBE_WARP_DEVICE_CONTEXT
struct WarpQueryVersionNumber {
  UINT32 EscapeId;
  UINT32 Version;
};

static_assert(sizeof(WarpQueryVersionNumber) == 2 * sizeof(UINT32));
constexpr UINT32 WarpEscapeQueryVersionNumber = 3;
constexpr UINT32 WarpBasicRenderVersion = 2;
constexpr UINT32 WarpDriverCapsFullWddmDevice = 1u << 3;
constexpr UINT32 WarpDriverCapsSupportsVirtualGpu = 1u << 4;

struct WarpPreferredGpuNode {
  UINT32 NodeType;
  UINT32 NodeOrdinal;
  UINT32 EngineAffinity;
};

struct WarpQueryPreferredGpuNode {
  UINT32 EscapeId;
  WarpPreferredGpuNode PreferredNode;
};

static_assert(sizeof(WarpQueryPreferredGpuNode) == 4 * sizeof(UINT32));
constexpr UINT32 WarpEscapeQueryPreferredGpuNode = 1;

struct WarpInitContextVirtual2 {
  UINT32 EscapeId;
  union {
    void *UMContext;
    UINT64 KernelContextHandle;
  };
  void *CommandBuffer;
  UINT32 CommandBufferSize;
  UINT64 DmaBufferAddress;
  UINT32 DmaBufferSize;
};

static_assert(offsetof(WarpInitContextVirtual2, UMContext) == 8);
static_assert(offsetof(WarpInitContextVirtual2, CommandBuffer) == 16);
static_assert(offsetof(WarpInitContextVirtual2, DmaBufferAddress) == 32);
static_assert(offsetof(WarpInitContextVirtual2, DmaBufferSize) == 40);
static_assert(sizeof(WarpInitContextVirtual2) == 48);
constexpr UINT32 WarpEscapeInitContextVirtual2 = 7;

using feme::probe::WarpAllocationFlagInAperture;
using feme::probe::WarpKmdAllocationInfo;

struct WarpInitDeviceEscape {
  UINT32 EscapeId;
  union {
    void *UMDevice;
    UINT64 UMDeviceAlignment;
  };
  union {
    void *CommandBuffer;
    UINT64 CommandBufferAlignment;
  };
  UINT32 CommandBufferSize;
  INT32 WddmV2Device;
  INT32 FullWddmDevice;
  union {
    void *DisplaySet;
    UINT64 DisplaySetAlignment;
  };
  UINT32 Flags;
};

static_assert(offsetof(WarpInitDeviceEscape, UMDevice) == 8);
static_assert(offsetof(WarpInitDeviceEscape, CommandBuffer) == 16);
static_assert(offsetof(WarpInitDeviceEscape, DisplaySet) == 40);
static_assert(offsetof(WarpInitDeviceEscape, Flags) == 48);
static_assert(sizeof(WarpInitDeviceEscape) == 56);
constexpr UINT32 WarpEscapeInitDevice = 0;
#endif

#ifdef FEME_BOOTSTRAP_PROBE_WARP_CONTEXT
HRESULT probeWarpContext(const D3D12DDIARG_CREATEDEVICE_0003 *Args) {
  auto &Probe = GWarpContextProbe;
  Probe.CreateAttempted = true;
  if (!Args || !Args->hRTDevice.handle)
    return E_INVALIDARG;
  if (!Args->pKTCallbacks || !Args->pKTCallbacks->pfnCreateContextVirtualCb ||
      !Args->pKTCallbacks->pfnDestroyContextCb)
    return E_NOINTERFACE;

  Probe.CommandBufferSize = sizeof(Probe.CommandBufferAddress);
  WarpPrivateContextBuffer PrivateData{};
  PrivateData.Buffer = &Probe.CommandBufferAddress;
  PrivateData.BufferSize = &Probe.CommandBufferSize;

  D3DDDICB_CREATECONTEXTVIRTUAL CreateContext{};
  CreateContext.pPrivateDriverData = &PrivateData;
  CreateContext.PrivateDriverDataSize = sizeof(PrivateData);
  DWORD ExceptionCode = 0;
  __try {
    Probe.CreateResult = Args->pKTCallbacks->pfnCreateContextVirtualCb(
        Args->hRTDevice.handle, &CreateContext);
    Probe.CreateReturned = true;
  } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    Probe.ExceptionCode = ExceptionCode;
    return E_FAIL;
  }
  if (Probe.CreateResult != S_OK)
    return FAILED(Probe.CreateResult) ? Probe.CreateResult : E_FAIL;

  Probe.HasContext = CreateContext.hContext != nullptr;
  Probe.PrivateDataPointersIntact =
      PrivateData.Buffer == &Probe.CommandBufferAddress &&
      PrivateData.BufferSize == &Probe.CommandBufferSize &&
      CreateContext.pPrivateDriverData == &PrivateData;
  if (!Probe.HasContext)
    return E_UNEXPECTED;

  HRESULT Result =
      Probe.PrivateDataPointersIntact && Probe.CommandBufferSize != 0
          ? S_OK
          : E_UNEXPECTED;
  D3DDDICB_DESTROYCONTEXT DestroyContext{};
  DestroyContext.hContext = CreateContext.hContext;
  Probe.DestroyAttempted = true;
  __try {
    Probe.DestroyResult = Args->pKTCallbacks->pfnDestroyContextCb(
        Args->hRTDevice.handle, &DestroyContext);
    Probe.DestroyReturned = true;
  } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    Probe.ExceptionCode = ExceptionCode;
    return E_FAIL;
  }
  if (Probe.DestroyResult != S_OK)
    return FAILED(Probe.DestroyResult) ? Probe.DestroyResult : E_FAIL;
  return Result;
}
#endif

#ifdef FEME_BOOTSTRAP_PROBE_WARP_DEVICE_CONTEXT
using feme::probe::WarpDeviceState;

void destroyWarpDeviceContext(D3D12DDI_HDEVICE Device);

HRESULT allocateWarpDmaBuffer(WarpDeviceState *State) {
  auto &Probe = GWarpDeviceContextProbe;
  if (!State->UMCallbacks || !State->UMCallbacks->pfnAllocateCb ||
      !State->KTCallbacks->pfnLockCb)
    return E_NOINTERFACE;
  if (!Probe.DmaBufferSize)
    return E_INVALIDARG;

  WarpKmdAllocationInfo PrivateInfo{};
  PrivateInfo.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
  PrivateInfo.Width = Probe.DmaBufferSize;
  PrivateInfo.Height = 1;
  PrivateInfo.Depth = 1;
  PrivateInfo.Format = DXGI_FORMAT_UNKNOWN;
  PrivateInfo.Pitch = Probe.DmaBufferSize;
  PrivateInfo.TotalSize = Probe.DmaBufferSize;
  PrivateInfo.ArraySize = 1;
  PrivateInfo.MipLevels = 1;
  PrivateInfo.Flags = WarpAllocationFlagInAperture;

  D3D12DDI_ALLOCATION_INFO_0022 AllocationInfo{};
  AllocationInfo.pPrivateDriverData = &PrivateInfo;
  AllocationInfo.PrivateDriverDataSize = sizeof(PrivateInfo);
  D3D12DDICB_ALLOCATE_0022 Allocate{};
  Allocate.NumAllocations = 1;
  Allocate.pAllocationInfo = &AllocationInfo;

  D3D12DDI_HRTDEVICE RTDevice{};
  RTDevice.handle = State->RTDevice;
  Probe.DmaAllocationAttempted = true;
  bool CallbackReturned = false;
  DWORD ExceptionCode = 0;
  __try {
    Probe.DmaAllocationResult =
        State->UMCallbacks->pfnAllocateCb(RTDevice, &Allocate);
    CallbackReturned = true;
  } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    Probe.ExceptionCode = ExceptionCode;
  }
  Probe.DmaAllocationReturned = CallbackReturned;
  State->DmaAllocation = AllocationInfo.hAllocation;
  Probe.DmaAllocationHandle = State->DmaAllocation;
  Probe.DmaAllocationCreated = State->DmaAllocation != 0;
  if (!CallbackReturned)
    return E_FAIL;
  if (FAILED(Probe.DmaAllocationResult))
    return Probe.DmaAllocationResult;
  if (!State->DmaAllocation)
    return E_UNEXPECTED;

  D3DDDICB_LOCK Lock{};
  Lock.hAllocation = State->DmaAllocation;
  Lock.Flags.IgnoreSync = 1;
  Lock.Flags.DonotWait = 1;
  Probe.DmaLockAttempted = true;
  CallbackReturned = false;
  __try {
    Probe.DmaLockResult = State->KTCallbacks->pfnLockCb(State->RTDevice, &Lock);
    CallbackReturned = true;
  } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    Probe.ExceptionCode = ExceptionCode;
  }
  Probe.DmaLockReturned = CallbackReturned;
  State->DmaCpuAddress = Lock.pData;
  State->DmaLocked = CallbackReturned && SUCCEEDED(Probe.DmaLockResult);
  Probe.DmaCpuAddress = reinterpret_cast<ULONG_PTR>(State->DmaCpuAddress);
  if (!CallbackReturned)
    return E_FAIL;
  if (FAILED(Probe.DmaLockResult))
    return Probe.DmaLockResult;
  return State->DmaCpuAddress ? S_OK : E_UNEXPECTED;
}

HRESULT createWarpDmaFence(WarpDeviceState *State) {
  auto &Probe = GWarpDeviceContextProbe;
  if (!State->KTCallbacks->pfnCreateSynchronizationObject2Cb ||
      !State->KTCallbacks->pfnDestroySynchronizationObjectCb)
    return E_NOINTERFACE;

  D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 Create{};
  Create.Info.Type = D3DDDI_MONITORED_FENCE;
  Create.Info.MonitoredFence.InitialFenceValue = 0;
  Probe.DmaFenceCreateAttempted = true;
  bool CallbackReturned = false;
  DWORD ExceptionCode = 0;
  __try {
    Probe.DmaFenceCreateResult =
        State->KTCallbacks->pfnCreateSynchronizationObject2Cb(State->RTDevice,
                                                              &Create);
    CallbackReturned = true;
  } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    Probe.ExceptionCode = ExceptionCode;
  }
  Probe.DmaFenceCreateReturned = CallbackReturned;
  State->DmaFence = Create.hSyncObject;
  State->DmaFenceValue = static_cast<volatile UINT64 *>(
      Create.Info.MonitoredFence.FenceValueCPUVirtualAddress);
  Probe.DmaFenceHandle = State->DmaFence;
  Probe.DmaFenceCreated =
      State->DmaFence != 0 && State->DmaFenceValue != nullptr;
  if (!CallbackReturned)
    return E_FAIL;
  if (FAILED(Probe.DmaFenceCreateResult))
    return Probe.DmaFenceCreateResult;
  return Probe.DmaFenceCreated ? S_OK : E_UNEXPECTED;
}

HRESULT initializeWarpKmdDevice(WarpDeviceState *State, HANDLE RTAdapter) {
  auto &Probe = GWarpDeviceContextProbe;
  WarpInitDeviceEscape InitDevice{};
  InitDevice.EscapeId = WarpEscapeInitDevice;
  InitDevice.UMDevice = State;
  InitDevice.CommandBuffer = State->UserModeContext.CommandBuffer;
  InitDevice.CommandBufferSize = State->UserModeContext.CommandBufferSize;
  InitDevice.Flags = 1u | (IsDebuggerPresent() ? 2u : 0u);

  D3DDDICB_ESCAPE Escape{};
  Escape.hDevice = State->RTDevice;
  Escape.pPrivateDriverData = &InitDevice;
  Escape.PrivateDriverDataSize = sizeof(InitDevice);
  Probe.InitDeviceEscapeAttempted = true;
  bool CallbackReturned = false;
  DWORD ExceptionCode = 0;
  __try {
    Probe.InitDeviceEscapeResult =
        State->KTCallbacks->pfnEscapeCb(RTAdapter, &Escape);
    CallbackReturned = true;
  } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    Probe.ExceptionCode = ExceptionCode;
  }
  Probe.InitDeviceEscapeReturned = CallbackReturned;
  if (!CallbackReturned)
    return E_FAIL;
  return FAILED(Probe.InitDeviceEscapeResult) ? Probe.InitDeviceEscapeResult
                                              : S_OK;
}

HRESULT probeWarpBufferHeap(D3D12DDI_HDEVICE Device) {
  auto &Probe = GWarpDeviceContextProbe;
  Probe.HeapAttempted = true;
  Probe.HeapCreateResult = E_OUTOFMEMORY;
  Probe.HeapMapResult = E_NOTIMPL;
  D3D12DDI_DEVICE_FUNCS_CORE_0109 Table{};
  feme::probe::populateWarpHeapDDIs(Table);
  D3D12DDIARG_CREATEHEAP_0001 HeapArgs{};
  HeapArgs.ByteSize = 65536;
  HeapArgs.Alignment = 65536;
  HeapArgs.MemoryPool = D3D12DDI_MEMORY_POOL_L0;
  HeapArgs.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK;
  HeapArgs.Flags = D3D12DDI_HEAP_FLAG_BUFFERS;
  HeapArgs.CreationNodeMask = 1;
  HeapArgs.VisibleNodeMask = 1;
  D3D12DDIARG_CREATERESOURCE_0109 ResourceArgs{};
  ResourceArgs.ResourceType = D3D12DDI_RT_BUFFER;
  ResourceArgs.Width = 4097;
  ResourceArgs.Height = 1;
  ResourceArgs.DepthOrArraySize = 1;
  ResourceArgs.MipLevels = 1;
  ResourceArgs.Layout = D3D12DDI_TL_ROW_MAJOR;
  ResourceArgs.SampleDesc.Count = 1;
  auto Sizes = Table.pfnCalcPrivateHeapAndResourceSizes(Device, &HeapArgs,
                                                        &ResourceArgs, {});
  D3D12DDI_HHEAP Heap{};
  Heap.pDrvPrivate = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, Sizes.Heap);
  D3D12DDI_HRESOURCE Resource{};
  Resource.pDrvPrivate =
      HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, Sizes.Resource);
  HRESULT Result = E_OUTOFMEMORY;
  if (Heap.pDrvPrivate && Resource.pDrvPrivate) {
    Probe.HeapCreateResult = Table.pfnCreateHeapAndResource(
        Device, &HeapArgs, Heap, {}, &ResourceArgs, nullptr, {}, Resource);
    Result = Probe.HeapCreateResult;
    if (Result == S_OK) {
      Probe.HeapAllocationHandle =
          Table.pfnCheckResourceAllocationHandle(Device, Resource);
      void *Data = nullptr;
      Probe.HeapMapResult = Table.pfnMapHeap(Device, Heap, &Data);
      Result = Probe.HeapMapResult;
      if (Result == S_OK && Data) {
        Probe.HeapCpuAddress = reinterpret_cast<ULONG_PTR>(Data);
        auto *Bytes = static_cast<unsigned char *>(Data);
        Bytes[0] = 0x42;
        Bytes[4096] = 0x93;
        Table.pfnUnmapHeap(Device, Heap);
        Data = nullptr;
        Result = Table.pfnMapHeap(Device, Heap, &Data);
        if (Result == S_OK && Data) {
          Bytes = static_cast<unsigned char *>(Data);
          Probe.HeapDataRoundTrip =
              Bytes[0] == 0x42 && Bytes[4096] == 0x93 &&
              reinterpret_cast<ULONG_PTR>(Data) == Probe.HeapCpuAddress &&
              Table.pfnCheckResourceVirtualAddress(Device, Resource) ==
                  Probe.HeapCpuAddress;
          Table.pfnUnmapHeap(Device, Heap);
        }
      }
      Table.pfnDestroyHeapAndResource(Device, Heap, Resource);
      auto *State = static_cast<WarpDeviceState *>(Device.pDrvPrivate);
      Probe.HeapDestroyResult = State->HeapCleanupResult;
      Probe.HeapDestroyed = State->LiveHeaps == 0 && State->LiveResources == 0;
      if (Result == S_OK && FAILED(Probe.HeapDestroyResult))
        Result = Probe.HeapDestroyResult;
      if (Result == S_OK && (!Probe.HeapAllocationHandle ||
                             !Probe.HeapDataRoundTrip || !Probe.HeapDestroyed))
        Result = E_UNEXPECTED;
    }
  }
  if (Resource.pDrvPrivate &&
      !HeapFree(GetProcessHeap(), 0, Resource.pDrvPrivate) && Result == S_OK)
    Result = HRESULT_FROM_WIN32(GetLastError());
  if (Heap.pDrvPrivate && !HeapFree(GetProcessHeap(), 0, Heap.pDrvPrivate) &&
      Result == S_OK)
    Result = HRESULT_FROM_WIN32(GetLastError());
  return Result;
}

HRESULT createWarpDeviceContext(const D3D12DDIARG_CREATEDEVICE_0003 *Args,
                                HANDLE RTAdapter) {
  auto &Probe = GWarpDeviceContextProbe;
  Probe.CreateAttempted = true;
  if (!Args || !Args->hRTDevice.handle || !Args->hDrvDevice.pDrvPrivate)
    return E_INVALIDARG;
  if (!RTAdapter || !Args->pKTCallbacks || !Args->pKTCallbacks->pfnEscapeCb ||
      !Args->pKTCallbacks->pfnCreatePagingQueueCb ||
      !Args->pKTCallbacks->pfnDestroyPagingQueueCb ||
      !Args->pKTCallbacks->pfnCreateContextVirtualCb ||
      !Args->pKTCallbacks->pfnDestroyContextCb)
    return E_NOINTERFACE;

  auto *State = ::new (Args->hDrvDevice.pDrvPrivate) WarpDeviceState{};
  State->KTCallbacks = Args->pKTCallbacks;
  State->RTDevice = Args->hRTDevice.handle;
  State->CommandListTables = GCommandListTables;
  UINT64 DdiVersion =
      (static_cast<UINT64>(Args->Interface) << 32) | Args->Version;
  if (DdiVersion >= D3D12DDI_SUPPORTED_0022 && Args->p12UMCallbacks) {
    State->UMCallbacks =
        reinterpret_cast<const D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 *>(
            Args->p12UMCallbacks);
  }
  if (!State->UMCallbacks || !State->UMCallbacks->pfnAllocateCb ||
      !State->UMCallbacks->pfnDeallocateCb)
    return E_NOINTERFACE;
  HRESULT MemoryResult = feme::probe::initializeWarpMemoryBudget();
  if (FAILED(MemoryResult))
    return MemoryResult;
  DWORD ExceptionCode = 0;
  UINT32 DriverCaps = GWarpPrivateAdapterInfoProbe.DriverCaps;
  if (!(DriverCaps & WarpDriverCapsFullWddmDevice)) {
    WarpQueryVersionNumber VersionQuery{WarpEscapeQueryVersionNumber,
                                        WarpBasicRenderVersion};
    D3DDDICB_ESCAPE VersionEscape{};
    VersionEscape.hDevice = State->RTDevice;
    VersionEscape.pPrivateDriverData = &VersionQuery;
    VersionEscape.PrivateDriverDataSize = sizeof(VersionQuery);
    Probe.VersionNumberEscapeAttempted = true;
    __try {
      Probe.VersionNumberEscapeResult =
          State->KTCallbacks->pfnEscapeCb(RTAdapter, &VersionEscape);
      Probe.VersionNumberEscapeReturned = true;
    } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
      Probe.ExceptionCode = ExceptionCode;
      return E_FAIL;
    }
    Probe.BasicRenderVersion = VersionQuery.Version;
    if (Probe.VersionNumberEscapeResult != S_OK)
      return FAILED(Probe.VersionNumberEscapeResult)
                 ? Probe.VersionNumberEscapeResult
                 : E_FAIL;
    if (Probe.BasicRenderVersion != WarpBasicRenderVersion)
      return E_OUTOFMEMORY;
  }

  State->VirtualGpu = (DriverCaps & WarpDriverCapsSupportsVirtualGpu) != 0;
  if (!State->VirtualGpu) {
    WarpQueryPreferredGpuNode PreferredNode{};
    PreferredNode.EscapeId = WarpEscapeQueryPreferredGpuNode;
    D3DDDICB_ESCAPE Escape{};
    Escape.hDevice = State->RTDevice;
    Escape.pPrivateDriverData = &PreferredNode;
    Escape.PrivateDriverDataSize = sizeof(PreferredNode);
    Probe.PreferredNodeEscapeAttempted = true;
    __try {
      Probe.PreferredNodeEscapeResult =
          State->KTCallbacks->pfnEscapeCb(RTAdapter, &Escape);
      Probe.PreferredNodeEscapeReturned = true;
    } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
      Probe.ExceptionCode = ExceptionCode;
      return E_FAIL;
    }
    if (Probe.PreferredNodeEscapeResult != S_OK)
      return FAILED(Probe.PreferredNodeEscapeResult)
                 ? Probe.PreferredNodeEscapeResult
                 : E_FAIL;
    Probe.PreferredNodeOrdinal = PreferredNode.PreferredNode.NodeOrdinal;
    Probe.PreferredEngineAffinity = PreferredNode.PreferredNode.EngineAffinity;
    State->NodeOrdinal = Probe.PreferredNodeOrdinal;
    State->EngineAffinity = Probe.PreferredEngineAffinity;
    if (State->EngineAffinity != 1)
      State->EngineAffinity = 1;
  }

  D3DDDICB_CREATEPAGINGQUEUE PagingQueue{};
  Probe.PagingQueueCreateAttempted = true;
  bool PagingQueueCallbackReturned = false;
  __try {
    Probe.PagingQueueCreateResult = State->KTCallbacks->pfnCreatePagingQueueCb(
        State->RTDevice, &PagingQueue);
    PagingQueueCallbackReturned = true;
  } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    Probe.ExceptionCode = ExceptionCode;
  }
  State->PagingQueue = PagingQueue.hPagingQueue;
  State->PagingSyncObject = PagingQueue.hSyncObject;
  State->PagingFenceValue =
      static_cast<volatile UINT64 *>(PagingQueue.FenceValueCPUVirtualAddress);
  Probe.PagingQueueCreated = State->PagingQueue != 0;
  Probe.PagingQueueHasSyncObject = State->PagingSyncObject != 0;
  Probe.PagingQueueHasFenceMapping = State->PagingFenceValue != nullptr;
  if (!PagingQueueCallbackReturned || Probe.PagingQueueCreateResult != S_OK ||
      !Probe.PagingQueueCreated || !Probe.PagingQueueHasSyncObject ||
      !Probe.PagingQueueHasFenceMapping) {
    if (State->PagingQueue) {
      D3D12DDI_HDEVICE Device{};
      Device.pDrvPrivate = State;
      destroyWarpDeviceContext(Device);
    }
    if (!PagingQueueCallbackReturned)
      return E_FAIL;
    return FAILED(Probe.PagingQueueCreateResult) ? Probe.PagingQueueCreateResult
                                                 : E_UNEXPECTED;
  }

  State->CommandBufferSize = sizeof(State->CommandBufferAddress);

  WarpPrivateContextBuffer PrivateData{};
  PrivateData.Buffer = &State->CommandBufferAddress;
  PrivateData.BufferSize = &State->CommandBufferSize;
  D3DDDICB_CREATECONTEXTVIRTUAL CreateContext{};
  CreateContext.NodeOrdinal = State->NodeOrdinal;
  CreateContext.EngineAffinity = State->EngineAffinity;
  CreateContext.pPrivateDriverData = &PrivateData;
  CreateContext.PrivateDriverDataSize = sizeof(PrivateData);

  bool ContextCallbackReturned = false;
  __try {
    Probe.CreateContextResult = State->KTCallbacks->pfnCreateContextVirtualCb(
        State->RTDevice, &CreateContext);
    ContextCallbackReturned = true;
  } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    Probe.ExceptionCode = ExceptionCode;
  }
  State->Context = CreateContext.hContext;
  Probe.ContextCreated = State->Context != nullptr;
  if (!ContextCallbackReturned || Probe.CreateContextResult != S_OK) {
    D3D12DDI_HDEVICE Device{};
    Device.pDrvPrivate = State;
    destroyWarpDeviceContext(Device);
    if (!ContextCallbackReturned)
      return E_FAIL;
    return FAILED(Probe.CreateContextResult) ? Probe.CreateContextResult
                                             : E_FAIL;
  }

  Probe.PrivateDataPointersIntact =
      PrivateData.Buffer == &State->CommandBufferAddress &&
      PrivateData.BufferSize == &State->CommandBufferSize &&
      CreateContext.pPrivateDriverData == &PrivateData;
  if (!Probe.ContextCreated || !Probe.PrivateDataPointersIntact ||
      !State->CommandBufferSize) {
    D3D12DDI_HDEVICE Device{};
    Device.pDrvPrivate = State;
    destroyWarpDeviceContext(Device);
    return E_UNEXPECTED;
  }

  Probe.CommandBufferAddress = State->CommandBufferAddress;
  Probe.CommandBufferSize = State->CommandBufferSize;
  if (!State->CommandBufferAddress) {
    D3D12DDI_HDEVICE Device{};
    Device.pDrvPrivate = State;
    destroyWarpDeviceContext(Device);
    return E_UNEXPECTED;
  }
  State->UserModeContext.CommandBuffer = reinterpret_cast<void *>(
      static_cast<ULONG_PTR>(State->CommandBufferAddress));
  State->UserModeContext.CommandBufferSize =
      static_cast<UINT32>(State->CommandBufferSize);
  WarpInitContextVirtual2 InitContext{};
  InitContext.EscapeId = WarpEscapeInitContextVirtual2;
  InitContext.UMContext = &State->UserModeContext;
  InitContext.CommandBuffer = State->UserModeContext.CommandBuffer;
  InitContext.CommandBufferSize = State->UserModeContext.CommandBufferSize;
  D3DDDICB_ESCAPE InitContextEscape{};
  InitContextEscape.hDevice = State->RTDevice;
  InitContextEscape.hContext = State->Context;
  InitContextEscape.pPrivateDriverData = &InitContext;
  InitContextEscape.PrivateDriverDataSize = sizeof(InitContext);
  Probe.InitContextEscapeAttempted = true;
  bool InitContextEscapeReturned = false;
  __try {
    Probe.InitContextEscapeResult =
        State->KTCallbacks->pfnEscapeCb(RTAdapter, &InitContextEscape);
    InitContextEscapeReturned = true;
  } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    Probe.ExceptionCode = ExceptionCode;
  }
  Probe.InitContextEscapeReturned = InitContextEscapeReturned;
  Probe.KernelContextHandle = InitContext.KernelContextHandle;
  Probe.DmaBufferAddress = InitContext.DmaBufferAddress;
  Probe.DmaBufferSize = InitContext.DmaBufferSize;
  State->UserModeContext.KernelContextHandle = InitContext.KernelContextHandle;
  if (!InitContextEscapeReturned) {
    D3D12DDI_HDEVICE Device{};
    Device.pDrvPrivate = State;
    destroyWarpDeviceContext(Device);
    return E_FAIL;
  }
  if (FAILED(Probe.InitContextEscapeResult) || !Probe.DmaBufferSize) {
    D3D12DDI_HDEVICE Device{};
    Device.pDrvPrivate = State;
    destroyWarpDeviceContext(Device);
    return FAILED(Probe.InitContextEscapeResult) ? Probe.InitContextEscapeResult
                                                 : E_UNEXPECTED;
  }
  HRESULT Result = allocateWarpDmaBuffer(State);
  if (FAILED(Result)) {
    D3D12DDI_HDEVICE Device{};
    Device.pDrvPrivate = State;
    destroyWarpDeviceContext(Device);
    return Result;
  }
  Result = createWarpDmaFence(State);
  if (FAILED(Result)) {
    D3D12DDI_HDEVICE Device{};
    Device.pDrvPrivate = State;
    destroyWarpDeviceContext(Device);
    return Result;
  }
  Result = initializeWarpKmdDevice(State, RTAdapter);
  if (FAILED(Result)) {
    D3D12DDI_HDEVICE Device{};
    Device.pDrvPrivate = State;
    destroyWarpDeviceContext(Device);
    return Result;
  }
  Result = probeWarpBufferHeap(Args->hDrvDevice);
  if (FAILED(Result)) {
    destroyWarpDeviceContext(Args->hDrvDevice);
    return Result;
  }
  return S_OK;
}

SIZE_T warpDevicePrivateSize() {
  constexpr SIZE_T Alignment = MEMORY_ALLOCATION_ALIGNMENT;
  return (sizeof(WarpDeviceState) + Alignment - 1) & ~(Alignment - 1);
}

void destroyWarpDeviceContext(D3D12DDI_HDEVICE Device) {
  auto &Probe = GWarpDeviceContextProbe;
  auto *State = static_cast<WarpDeviceState *>(Device.pDrvPrivate);
  if (!State || !State->KTCallbacks)
    return;

  DWORD ExceptionCode = 0;
  if (State->DmaFence &&
      State->KTCallbacks->pfnDestroySynchronizationObjectCb) {
    D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT DestroyFence{};
    DestroyFence.hSyncObject = State->DmaFence;
    Probe.DmaFenceDestroyAttempted = true;
    __try {
      Probe.DmaFenceDestroyResult =
          State->KTCallbacks->pfnDestroySynchronizationObjectCb(State->RTDevice,
                                                                &DestroyFence);
      Probe.DmaFenceDestroyReturned = true;
    } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
      Probe.ExceptionCode = ExceptionCode;
    }
    State->DmaFence = 0;
    State->DmaFenceValue = nullptr;
  }
  if (State->DmaLocked && State->KTCallbacks->pfnUnlockCb) {
    D3DDDICB_UNLOCK Unlock{};
    Unlock.NumAllocations = 1;
    Unlock.phAllocations = &State->DmaAllocation;
    Probe.DmaUnlockAttempted = true;
    __try {
      Probe.DmaUnlockResult =
          State->KTCallbacks->pfnUnlockCb(State->RTDevice, &Unlock);
      Probe.DmaUnlockReturned = true;
    } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
      Probe.ExceptionCode = ExceptionCode;
    }
    State->DmaLocked = false;
  }
  if (State->DmaAllocation && State->UMCallbacks &&
      State->UMCallbacks->pfnDeallocateCb) {
    D3D12DDICB_DEALLOCATE_0022 Deallocate{};
    Deallocate.NumAllocations = 1;
    Deallocate.HandleList = &State->DmaAllocation;
    Deallocate.Flags = D3D12DDI_DEALLOCATE_FLAGS_0022_ASSUME_NOT_IN_USE |
                       D3D12DDI_DEALLOCATE_FLAGS_0022_SYNCHRONOUS_DESTROY;
    D3D12DDI_HRTDEVICE RTDevice{};
    RTDevice.handle = State->RTDevice;
    Probe.DmaDeallocateAttempted = true;
    __try {
      Probe.DmaDeallocateResult =
          State->UMCallbacks->pfnDeallocateCb(RTDevice, &Deallocate);
      Probe.DmaDeallocateReturned = true;
    } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
      Probe.ExceptionCode = ExceptionCode;
    }
    State->DmaAllocation = 0;
    State->DmaCpuAddress = nullptr;
  }
  if (State->Context && State->KTCallbacks->pfnDestroyContextCb) {
    D3DDDICB_DESTROYCONTEXT DestroyContext{};
    DestroyContext.hContext = State->Context;
    Probe.DestroyAttempted = true;
    __try {
      Probe.DestroyResult = State->KTCallbacks->pfnDestroyContextCb(
          State->RTDevice, &DestroyContext);
      Probe.DestroyReturned = true;
    } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
      Probe.ExceptionCode = ExceptionCode;
    }
    State->Context = nullptr;
  }
  if (State->PagingQueue && State->KTCallbacks->pfnDestroyPagingQueueCb) {
    D3DDDI_DESTROYPAGINGQUEUE DestroyQueue{};
    DestroyQueue.hPagingQueue = State->PagingQueue;
    Probe.PagingQueueDestroyAttempted = true;
    __try {
      Probe.PagingQueueDestroyResult =
          State->KTCallbacks->pfnDestroyPagingQueueCb(State->RTDevice,
                                                      &DestroyQueue);
      Probe.PagingQueueDestroyReturned = true;
    } __except (ExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
      Probe.ExceptionCode = ExceptionCode;
    }
    State->PagingQueue = 0;
  }
  Probe.LiveRootSignaturesAtDestroy = State->LiveRootSignatures.load();
  Probe.LiveNullShadersAtDestroy = State->LiveNullShaders.load();
  Probe.LiveCompiledShadersAtDestroy = State->LiveCompiledShaders.load();
  Probe.LiveImmutableStatesAtDestroy = State->LiveImmutableStates.load();
  Probe.LivePipelinesAtDestroy = State->LivePipelines.load();
  Probe.LiveCommandPoolsAtDestroy = State->LiveCommandPools.load();
  Probe.LiveCommandQueuesAtDestroy = State->LiveCommandQueues.load();
  Probe.LiveCommandRecordersAtDestroy = State->LiveCommandRecorders.load();
  Probe.LiveCommandListsAtDestroy = State->LiveCommandLists.load();
  Probe.LiveHeapsAtDestroy = State->LiveHeaps.load();
  Probe.LiveResourcesAtDestroy = State->LiveResources.load();
  Probe.LiveFencesAtDestroy = State->LiveFences.load();
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  feme::probe::destroyWarpStaticSamplerBudget(State->StaticSamplerBudget);
  State->StaticSamplerBudget = nullptr;
  feme::probe::destroyWarpShaderCache(State->ShaderCache);
  State->ShaderCache = nullptr;
#endif
}
#endif

#ifdef FEME_BOOTSTRAP_PROBE_MONITORED_FENCE
HRESULT exerciseMonitoredFence(const D3D12DDIARG_CREATEDEVICE_0003 *Args,
                               D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 &Create,
                               HANDLE Event) {
  auto &Probe = GMonitoredFenceProbe;
  const auto *Fence = static_cast<volatile const UINT64 *>(
      Create.Info.MonitoredFence.FenceValueCPUVirtualAddress);
  Probe.InitialValue = *Fence;
  if (Probe.InitialValue != 0)
    return E_FAIL;

  UINT64 Target = feme::probe::MonitoredFenceTarget;
  D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU Wait{};
  Wait.ObjectCount = 1;
  Wait.ObjectHandleArray = &Create.hSyncObject;
  Wait.FenceValueArray = &Target;
  Wait.hAsyncEvent = Event;
  Probe.WaitAttempted = true;
  Probe.WaitResult =
      Args->pKTCallbacks->pfnWaitForSynchronizationObjectFromCpuCb(
          Args->hRTDevice.handle, &Wait);
  Probe.WaitReturned = true;
  if (Probe.WaitResult != S_OK)
    return FAILED(Probe.WaitResult) ? Probe.WaitResult : E_FAIL;
  DWORD Before = WaitForSingleObject(Event, 0);
  Probe.EventCompleted = Before == WAIT_OBJECT_0;
  Probe.WaitWasPending = Before == WAIT_TIMEOUT;
  if (!Probe.WaitWasPending) {
    if (Before == WAIT_FAILED)
      Probe.Win32Error = GetLastError();
    return E_FAIL;
  }

  D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU Signal{};
  Signal.ObjectCount = 1;
  Signal.ObjectHandleArray = &Create.hSyncObject;
  Signal.FenceValueArray = &Target;
  Probe.SignalAttempted = true;
  Probe.SignalResult =
      Args->pKTCallbacks->pfnSignalSynchronizationObjectFromCpuCb(
          Args->hRTDevice.handle, &Signal);
  Probe.SignalReturned = true;
  if (Probe.SignalResult != S_OK)
    return FAILED(Probe.SignalResult) ? Probe.SignalResult : E_FAIL;
  DWORD After = WaitForSingleObject(Event, 10000);
  Probe.EventCompleted = After == WAIT_OBJECT_0;
  if (!Probe.EventCompleted) {
    Probe.Win32Error = After == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT;
    return HRESULT_FROM_WIN32(Probe.Win32Error);
  }
  Probe.CompletedValue = *Fence;
  return Probe.CompletedValue == Target ? S_OK : E_FAIL;
}

HRESULT probeMonitoredFence(const D3D12DDIARG_CREATEDEVICE_0003 *Args) {
  auto &Probe = GMonitoredFenceProbe;
  Probe.Enabled = true;
  if (!Args || !Args->hRTDevice.handle)
    return E_INVALIDARG;
  if (!Args->pKTCallbacks ||
      !Args->pKTCallbacks->pfnCreateSynchronizationObject2Cb ||
      !Args->pKTCallbacks->pfnDestroySynchronizationObjectCb ||
      !Args->pKTCallbacks->pfnWaitForSynchronizationObjectFromCpuCb ||
      !Args->pKTCallbacks->pfnSignalSynchronizationObjectFromCpuCb)
    return E_NOINTERFACE;

  D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 Create{};
  Create.Info.Type = D3DDDI_MONITORED_FENCE;
  Create.Info.MonitoredFence.EngineAffinity = 1;
  Probe.CreateAttempted = true;
  DWORD Code = 0;
  __try {
    Probe.CreateResult = Args->pKTCallbacks->pfnCreateSynchronizationObject2Cb(
        Args->hRTDevice.handle, &Create);
    Probe.CreateReturned = true;
  } __except (Code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    Probe.ExceptionCode = Code;
    return E_FAIL;
  }
  if (Probe.CreateResult != S_OK)
    return FAILED(Probe.CreateResult) ? Probe.CreateResult : E_FAIL;

  Probe.HasSyncObject = Create.hSyncObject != 0;
  auto Address = reinterpret_cast<std::uintptr_t>(
      Create.Info.MonitoredFence.FenceValueCPUVirtualAddress);
  Probe.HasFenceMapping = Address && Address % alignof(UINT64) == 0;
  if (!Probe.HasSyncObject)
    return E_FAIL;
  HRESULT Result = E_FAIL;
  if (Probe.HasFenceMapping) {
    HANDLE Event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!Event) {
      Probe.Win32Error = GetLastError();
      Result = HRESULT_FROM_WIN32(Probe.Win32Error);
    } else {
      __try {
        Result = exerciseMonitoredFence(Args, Create, Event);
      } __except (Code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
        Probe.ExceptionCode = Code;
        Result = E_FAIL;
      }
      if (Probe.WaitAttempted && !Probe.EventCompleted) {
        // Keep a potentially registered async event alive until process exit.
        Probe.EventRetained = true;
      } else if (!CloseHandle(Event)) {
        Probe.Win32Error = GetLastError();
        Result = HRESULT_FROM_WIN32(Probe.Win32Error);
      }
    }
  }

  D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT Destroy{};
  Destroy.hSyncObject = Create.hSyncObject;
  Probe.DestroyAttempted = true;
  __try {
    Probe.DestroyResult = Args->pKTCallbacks->pfnDestroySynchronizationObjectCb(
        Args->hRTDevice.handle, &Destroy);
    Probe.DestroyReturned = true;
  } __except (Code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    Probe.ExceptionCode = Code;
    return E_FAIL;
  }
  if (Probe.DestroyResult != S_OK)
    return FAILED(Probe.DestroyResult) ? Probe.DestroyResult : E_FAIL;
  return Result;
}
#endif

#ifdef FEME_BOOTSTRAP_PROBE_GPU_VA
HRESULT probeGpuVirtualAddress(const D3D12DDIARG_CREATEDEVICE_0003 *Args) {
  using namespace feme::probe;
  auto &Probe = GGpuVirtualAddressProbe;
  Probe.Enabled = true;
  if (!Args || !Args->hRTDevice.handle)
    return E_INVALIDARG;
  if (!Args->pKTCallbacks ||
      !Args->pKTCallbacks->pfnReserveGpuVirtualAddressCb ||
      !Args->pKTCallbacks->pfnFreeGpuVirtualAddressCb)
    return E_NOINTERFACE;

  // A zero hAdapter lets the runtime supply its own kernel adapter handle.
  // This reserves address space only: no allocation, mapping or CPU access.
  D3DDDI_RESERVEGPUVIRTUALADDRESS Reserve{};
  Reserve.Size = GpuVaReservationBytes;
  Probe.ReserveAttempted = true;
  DWORD Code = 0;
  __try {
    Probe.ReserveResult = Args->pKTCallbacks->pfnReserveGpuVirtualAddressCb(
        Args->hRTDevice.handle, &Reserve);
    Probe.ReserveReturned = true;
  } __except (Code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    Probe.ExceptionCode = Code;
    return E_FAIL;
  }
  Probe.Address = Reserve.VirtualAddress;
  if (Probe.ReserveResult != S_OK)
    return FAILED(Probe.ReserveResult) ? Probe.ReserveResult : E_FAIL;

  Probe.HasValidRange =
      Probe.Address && Probe.Address % GpuVaReservationBytes == 0 &&
      Probe.Address <=
          std::numeric_limits<std::uint64_t>::max() - GpuVaReservationBytes;
  if (!Probe.Address)
    return E_FAIL;

  // Release every nonzero successful reservation, even a malformed output.
  D3DDDICB_FREEGPUVIRTUALADDRESS Free{};
  Free.BaseAddress = Probe.Address;
  Free.Size = GpuVaReservationBytes;
  Probe.FreeAttempted = true;
  __try {
    Probe.FreeResult = Args->pKTCallbacks->pfnFreeGpuVirtualAddressCb(
        Args->hRTDevice.handle, &Free);
    Probe.FreeReturned = true;
  } __except (Code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    Probe.ExceptionCode = Code;
    return E_FAIL;
  }
  if (Probe.FreeResult != S_OK)
    return FAILED(Probe.FreeResult) ? Probe.FreeResult : E_FAIL;
  return Probe.HasValidRange ? S_OK : E_FAIL;
}
#endif

#ifdef FEME_BOOTSTRAP_PROBE_PAGING_QUEUE
HRESULT probePagingQueue(const D3D12DDIARG_CREATEDEVICE_0003 *Args) {
  GPagingQueueProbe.Enabled = true;
  if (!Args || !Args->hRTDevice.handle)
    return E_INVALIDARG;
  if (!Args->pKTCallbacks || !Args->pKTCallbacks->pfnCreatePagingQueueCb ||
      !Args->pKTCallbacks->pfnDestroyPagingQueueCb)
    return E_NOINTERFACE;

  D3DDDICB_CREATEPAGINGQUEUE Queue{};
  Queue.Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
  Queue.PhysicalAdapterIndex = 0;
  GPagingQueueProbe.CreateAttempted = true;
  DWORD Code = 0;
  __try {
    GPagingQueueProbe.CreateResult = Args->pKTCallbacks->pfnCreatePagingQueueCb(
        Args->hRTDevice.handle, &Queue);
    GPagingQueueProbe.CreateReturned = true;
  } __except (Code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    GPagingQueueProbe.ExceptionCode = Code;
    return E_FAIL;
  }
  if (GPagingQueueProbe.CreateResult != S_OK)
    return FAILED(GPagingQueueProbe.CreateResult)
               ? GPagingQueueProbe.CreateResult
               : E_FAIL;

  GPagingQueueProbe.HasPagingQueue = Queue.hPagingQueue != 0;
  GPagingQueueProbe.HasSyncObject = Queue.hSyncObject != 0;
  GPagingQueueProbe.HasFenceMapping =
      Queue.FenceValueCPUVirtualAddress != nullptr;
  if (!Queue.hPagingQueue)
    return E_FAIL;

  // Destroy every successfully created queue, even if its other outputs were
  // incomplete. Destruction also releases its sync object and fence mapping.
  D3DDDI_DESTROYPAGINGQUEUE DestroyArgs{};
  DestroyArgs.hPagingQueue = Queue.hPagingQueue;
  GPagingQueueProbe.DestroyAttempted = true;
  __try {
    GPagingQueueProbe.DestroyResult =
        Args->pKTCallbacks->pfnDestroyPagingQueueCb(Args->hRTDevice.handle,
                                                    &DestroyArgs);
    GPagingQueueProbe.DestroyReturned = true;
  } __except (Code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    GPagingQueueProbe.ExceptionCode = Code;
    return E_FAIL;
  }
  if (GPagingQueueProbe.DestroyResult != S_OK)
    return FAILED(GPagingQueueProbe.DestroyResult)
               ? GPagingQueueProbe.DestroyResult
               : E_FAIL;
  return GPagingQueueProbe.HasSyncObject && GPagingQueueProbe.HasFenceMapping
             ? S_OK
             : E_FAIL;
}
#endif

#ifdef FEME_BOOTSTRAP_PROBE_CALLBACK
// W0(g) follow-up: evidence from actually invoking pfnSetErrorCb once. This
// struct has no non-POD members so the function that uses it below can mix
// SEH with no object-unwinding conflict.
struct CallbackProbe {
  LONG Attempted = 0;
  LONG Completed = 0;
  LONG ExceptionCaught = 0;
  DWORD ExceptionCode = 0;
};
CallbackProbe GCallbackProbe;

// No local C++ objects requiring unwinding live in this function, so
// __try/__except (SEH) can wrap the call and observe -- not merely assume --
// whether invoking a real user-mode-only thunk callback the stock runtime
// supplied is safe, rather than letting an unexpected fault silently tear
// down the whole harness process.
void probeSetErrorCb(D3D12DDI_HRTDEVICE RTDevice,
                     PFND3D12DDI_SETERROR_CB Callback) {
  InterlockedExchange(&GCallbackProbe.Attempted, 1);
  DWORD Code = 0;
  __try {
    // A truthful diagnostic report, not a fabricated success: this
    // experiment genuinely has not implemented a device. No allocation or
    // resource callback is attempted.
    Callback(RTDevice, E_NOTIMPL);
    InterlockedExchange(&GCallbackProbe.Completed, 1);
  } __except (Code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    InterlockedExchange(&GCallbackProbe.ExceptionCaught, 1);
    GCallbackProbe.ExceptionCode = Code;
  }
}
#endif

SIZE_T
APIENTRY calcPrivateDeviceSize(D3D12DDI_HADAPTER,
                               CONST D3D12DDIARG_CALCPRIVATEDEVICESIZE *) {
  InterlockedIncrement(&GCalls.CalcPrivateDeviceSize);
#ifdef FEME_BOOTSTRAP_PROBE_WARP_DEVICE_CONTEXT
  return warpDevicePrivateSize();
#else
  // A nonzero, deliberately recognizable size; nothing allocates against it.
  return 64;
#endif
}

HRESULT APIENTRY createDevice(D3D12DDI_HADAPTER,
                              CONST D3D12DDIARG_CREATEDEVICE_0003 *Args) {
  InterlockedIncrement(&GCalls.CreateDevice);
#ifdef FEME_WARP_DDI_0122
  if (Args)
    GNegotiatedVersion =
        (static_cast<UINT64>(Args->Interface) << 32) | Args->Version;
#endif
  if (Args && !InterlockedCompareExchange(&GCreateDeviceAudit.Captured, 1, 0)) {
    GCreateDeviceAudit.Interface = Args->Interface;
    GCreateDeviceAudit.Version = Args->Version;
    GCreateDeviceAudit.HasKTCallbacks = Args->pKTCallbacks != nullptr;
    GCreateDeviceAudit.HasUMCallbacks = Args->p12UMCallbacks != nullptr;
    // Pointer observations are separate from the opt-in invocation probes.
    if (Args->pKTCallbacks) {
      GCreateDeviceAudit.HasKTAllocateCb =
          Args->pKTCallbacks->pfnAllocateCb != nullptr;
      GCreateDeviceAudit.HasKTDeallocateCb =
          Args->pKTCallbacks->pfnDeallocateCb != nullptr;
      GContractAudit.HasKTMakeResidentCb =
          Args->pKTCallbacks->pfnMakeResidentCb != nullptr;
      GContractAudit.HasKTEvictCb = Args->pKTCallbacks->pfnEvictCb != nullptr;
      GContractAudit.HasKTCreatePagingQueueCb =
          Args->pKTCallbacks->pfnCreatePagingQueueCb != nullptr;
      GContractAudit.HasKTDestroyPagingQueueCb =
          Args->pKTCallbacks->pfnDestroyPagingQueueCb != nullptr;
      GContractAudit.HasKTMapGpuVirtualAddressCb =
          Args->pKTCallbacks->pfnMapGpuVirtualAddressCb != nullptr;
      GContractAudit.HasKTDeallocate2Cb =
          Args->pKTCallbacks->pfnDeallocate2Cb != nullptr;
    }
    if (Args->p12UMCallbacks) {
      GCreateDeviceAudit.HasUMSetErrorCb =
          Args->p12UMCallbacks->pfnSetErrorCb != nullptr;
      GContractAudit.HasUMCreatePagingQueueCb =
          Args->p12UMCallbacks->pfnCreatePagingQueueCb != nullptr;
      GContractAudit.HasUMDestroyPagingQueueCb =
          Args->p12UMCallbacks->pfnDestroyPagingQueueCb != nullptr;
      GContractAudit.HasUMMakeResidentCb =
          Args->p12UMCallbacks->pfnMakeResidentCb != nullptr;
      GContractAudit.HasUMEvictCb = Args->p12UMCallbacks->pfnEvictCb != nullptr;
      // The public 0022 contract extends the 0003 callback prefix with
      // allocation wrappers; older negotiated versions cannot expose them.
      UINT64 Version =
          (static_cast<UINT64>(Args->Interface) << 32) | Args->Version;
      if (Version >= D3D12DDI_SUPPORTED_0022) {
        const auto *Callbacks =
            reinterpret_cast<const D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 *>(
                Args->p12UMCallbacks);
        GContractAudit.HasUMAllocateCb = Callbacks->pfnAllocateCb != nullptr;
        GContractAudit.HasUMDeallocateCb =
            Callbacks->pfnDeallocateCb != nullptr;
      }
    }
  }
#ifdef FEME_BOOTSTRAP_PROBE_CALLBACK
  if (Args && Args->p12UMCallbacks && Args->p12UMCallbacks->pfnSetErrorCb)
    probeSetErrorCb(Args->hRTDevice, Args->p12UMCallbacks->pfnSetErrorCb);
#endif
#ifdef FEME_BOOTSTRAP_PROBE_PAGING_QUEUE
  HRESULT PagingResult = probePagingQueue(Args);
  if (FAILED(PagingResult))
    return PagingResult;
#endif
#ifdef FEME_BOOTSTRAP_PROBE_GPU_VA
  HRESULT GpuVaResult = probeGpuVirtualAddress(Args);
  if (FAILED(GpuVaResult))
    return GpuVaResult;
#endif
#ifdef FEME_BOOTSTRAP_PROBE_MONITORED_FENCE
  HRESULT FenceResult = probeMonitoredFence(Args);
  if (FAILED(FenceResult))
    return FenceResult;
#endif
#ifdef FEME_BOOTSTRAP_PROBE_WARP_CONTEXT
  HRESULT WarpContextResult = probeWarpContext(Args);
  if (FAILED(WarpContextResult))
    return WarpContextResult;
#endif
#ifdef FEME_BOOTSTRAP_PROBE_WARP_DEVICE_CONTEXT
  HRESULT DeviceContextResult =
      createWarpDeviceContext(Args, GWarpRuntimeAdapter);
  if (FAILED(DeviceContextResult))
    return DeviceContextResult;
  return S_OK;
#else
  // A real device table is out of scope for this experiment; fail loudly and
  // distinctly so a caller cannot mistake this for the generic rejection
  // windows-adapter-probe's RejectionStub already measures.
  return E_NOTIMPL;
#endif
}

HRESULT APIENTRY closeAdapter(D3D12DDI_HADAPTER) {
  InterlockedIncrement(&GCalls.CloseAdapter);
#ifdef FEME_BOOTSTRAP_PROBE_WARP_DEVICE_CONTEXT
  GWarpRuntimeAdapter = nullptr;
#endif
  return S_OK;
}

HRESULT APIENTRY getSupportedVersions(D3D12DDI_HADAPTER, UINT32 *EntryCount,
                                      UINT64 *Versions) {
  InterlockedIncrement(&GCalls.GetSupportedVersions);
#if !defined(FEME_BOOTSTRAP_PINNED_VERSION) && !defined(FEME_WARP_DDI_0122)
  (void)Versions;
#endif
#ifdef FEME_WARP_DDI_0122
  // The preview DDI headers add the revisions up to 0122; otherwise only the
  // pinned 0110 below is offered.
  UINT32 Capacity = Versions ? *EntryCount : 0;
  *EntryCount = feme::probe::warpSupportedDDIVersions(Versions, Capacity);
#elif defined(FEME_BOOTSTRAP_PINNED_VERSION)
  // W0(g)'s audit pins exactly one publicly documented interface version so
  // the stock runtime can proceed past negotiation; this still implements no
  // real capability or device contract, and no private version is guessed.
  if (Versions && *EntryCount >= 1)
    Versions[0] = FEME_BOOTSTRAP_PINNED_VERSION;
  *EntryCount = 1;
#else
  // No interface version is actually supported by this experiment.
  *EntryCount = 0;
#endif
  return S_OK;
}

HRESULT APIENTRY getCaps(D3D12DDI_HADAPTER, CONST D3D12DDIARG_GETCAPS *Args) {
  InterlockedIncrement(&GCalls.GetCaps);
  LONG Index = InterlockedIncrement(&GCapsTypeLogCount) - 1;
  if (Args && Index >= 0 && static_cast<UINT32>(Index) < MaxCapsTypeLog)
    GCapsTypeLog[Index] = static_cast<LONG>(Args->Type);
  auto RecordResult = [Index, Args](HRESULT Result) {
    if (Index >= 0 && static_cast<UINT32>(Index) < MaxCapsTypeLog) {
      GCapsDataSizeLog[Index] = Args ? Args->DataSize : 0;
      GCapsResultLog[Index] = Result;
    }
    return Result;
  };

  if (!Args)
    return RecordResult(E_NOTIMPL);
#ifdef FEME_WARP_DDI_0122
  HRESULT PreviewResult = S_OK;
  if (feme::probe::warpPreviewCaps(*Args, PreviewResult))
    return RecordResult(PreviewResult);
#endif

  if (Args->Type == D3D12DDICAPS_TYPE_GPUVA_CAPS) {
    if (!Args->pData || Args->DataSize != sizeof(D3D12DDI_GPUVA_CAPS_0004))
      return RecordResult(E_INVALIDARG);
    // The current WARP allocation metadata bounds each buffer extent to UINT32.
    D3D12DDI_GPUVA_CAPS_0004 Caps{};
    Caps.MaxGPUVirtualAddressBitsPerResource = 32;
    std::memcpy(Args->pData, &Caps, sizeof(Caps));
    return RecordResult(S_OK);
  }
  if (Args->Type == D3D12DDICAPS_TYPE_0073_SUPPORT_BATCHED_MARKERS) {
    if (!Args->pData || Args->DataSize != sizeof(BOOL))
      return RecordResult(E_INVALIDARG);
    *static_cast<BOOL *>(Args->pData) = FALSE;
    return RecordResult(S_OK);
  }

  if (Args->Type == D3D12DDICAPS_TYPE_MEMORY_ARCHITECTURE) {
    if (!Args->pInfo || *static_cast<const UINT *>(Args->pInfo) != 0 ||
        !Args->pData ||
        (Args->DataSize != sizeof(D3D12DDI_MEMORY_ARCHITECTURE_CAPS) &&
         Args->DataSize != sizeof(D3D12DDI_MEMORY_ARCHITECTURE_CAPS_0041)))
      return RecordResult(E_INVALIDARG);
    D3D12DDI_MEMORY_ARCHITECTURE_CAPS_0041 Caps{};
    // The CPU executor and KMD-backed buffers use coherent system memory.
    Caps.UMA = TRUE;
    Caps.IOCoherent = TRUE;
    Caps.CacheCoherent = TRUE;
    Caps.HeapSerializationTier = D3D12DDI_HEAP_SERIALIZATION_TIER_0041_0;
    Caps.ResourceSerializationTier =
        D3D12DDI_RESOURCE_SERIALIZATION_TIER_0041_0;
    std::memcpy(Args->pData, &Caps, Args->DataSize);
    return RecordResult(S_OK);
  }
  if (Args->Type == D3D12DDICAPS_TYPE_0023_UMD_BASED_COMMAND_QUEUE_PRIORITY) {
    if (!Args->pData ||
        Args->DataSize !=
            sizeof(D3D12DDICAPS_UMD_BASED_COMMAND_QUEUE_PRIORITY_DATA_0023))
      return RecordResult(E_INVALIDARG);
    *static_cast<D3D12DDICAPS_UMD_BASED_COMMAND_QUEUE_PRIORITY_DATA_0023 *>(
        Args->pData) = {};
    return RecordResult(S_OK);
  }
  if (Args->Type == D3D12DDICAPS_TYPE_0050_HARDWARE_SCHEDULING_CAPS) {
    if (!Args->pData ||
        Args->DataSize != sizeof(D3D12DDICAPS_HARDWARE_SCHEDULING_CAPS_0050))
      return RecordResult(E_INVALIDARG);
    *static_cast<D3D12DDICAPS_HARDWARE_SCHEDULING_CAPS_0050 *>(
        Args->pData) = {};
    return RecordResult(S_OK);
  }
  if (Args->Type == D3D12DDICAPS_TYPE_ARCHITECTURE_INFO) {
    if (!Args->pData ||
        Args->DataSize != sizeof(D3D12DDI_ARCHITECTURE_INFO_DATA))
      return RecordResult(E_INVALIDARG);
    *static_cast<D3D12DDI_ARCHITECTURE_INFO_DATA *>(Args->pData) = {};
    return RecordResult(S_OK);
  }
  if (Args->Type == D3D12DDICAPS_TYPE_0022_TEXTURE_LAYOUT) {
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    // Like stock: five device-dependent 64KB layouts (one per element size,
    // DEVICE_DEPENDENT_SWIZZLE_0 + log2 bytes) that use three row-major
    // swizzle patterns, plus the standard swizzle.
    if (!Args->pInfo) {
      if (!Args->pData ||
          Args->DataSize != sizeof(D3D12DDI_TEXTURE_LAYOUT_CAPS_0026))
        return RecordResult(E_UNEXPECTED);
      auto *Caps =
          static_cast<D3D12DDI_TEXTURE_LAYOUT_CAPS_0026 *>(Args->pData);
      *Caps = {};
      Caps->DeviceDependentLayoutCount = 5;
      Caps->DeviceDependentSwizzleCount = 3;
      Caps->Supports64KStandardSwizzle = TRUE;
      Caps->SupportsRowMajorTexture = TRUE;
      return RecordResult(S_OK);
    }
    constexpr UINT LayoutPatterns[] = {0, 1, 1, 2, 2};
    UINT Layout = *static_cast<const UINT *>(Args->pInfo);
    if (!Args->pData || Layout >= std::size(LayoutPatterns) ||
        Args->DataSize != 18 * sizeof(UINT))
      return RecordResult(E_UNEXPECTED);
    auto *Patterns = static_cast<UINT *>(Args->pData);
    for (UINT I = 0; I < 18; ++I)
      Patterns[I] =
          D3D12DDI_TL_DEVICE_DEPENDENT_SWIZZLE_0 + LayoutPatterns[Layout];
    return RecordResult(S_OK);
#else
    if (!Args->pData ||
        Args->DataSize != sizeof(D3D12DDI_TEXTURE_LAYOUT_CAPS_0026))
      return RecordResult(E_INVALIDARG);
    *static_cast<D3D12DDI_TEXTURE_LAYOUT_CAPS_0026 *>(Args->pData) = {};
    return RecordResult(S_OK);
#endif
  }
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  if (Args->Type == D3D12DDICAPS_TYPE_0022_SWIZZLE_PATTERN ||
      Args->Type == D3D12DDICAPS_TYPE_SWIZZLE_PATTERN) {
    // Each pattern is a row-major 64KB tile: 16 - Y byte-address bits of X
    // then Y bits of Y, with no XOR terms.
    constexpr UINT YBits[] = {8, 7, 6};
    UINT Pattern = Args->pInfo ? *static_cast<const UINT *>(Args->pInfo) : ~0u;
    bool Current = Args->Type == D3D12DDICAPS_TYPE_0022_SWIZZLE_PATTERN;
    if (!Args->pData || Pattern >= std::size(YBits) ||
        (Current &&
         Args->DataSize != sizeof(D3D12DDI_SWIZZLE_PATTERN_DESC_0022)) ||
        (!Current &&
         Args->DataSize != sizeof(D3D12DDI_SWIZZLE_PATTERN_DESC_0003) &&
         Args->DataSize != sizeof(D3D12DDI_SWIZZLE_PATTERN_DESC_0004)))
      return RecordResult(E_UNEXPECTED);
    std::memset(Args->pData, 0, Args->DataSize);
    // Every version begins with InterleavePatternSourceBits.
    auto *Bits = static_cast<D3D12DDI_SWIZZLE_BIT_ENTRY *>(Args->pData);
    UINT XBits = 16 - YBits[Pattern];
    for (UINT I = 0; I < 16; ++I) {
      bool Y = I >= XBits;
      Bits[I].Valid = 1;
      Bits[I].ChannelIndex = Y ? 1 : 0;
      Bits[I].SourceBitIndex = Y ? I - XBits : I;
    }
    return RecordResult(S_OK);
  }
#endif
  if (Args->Type == D3D12DDICAPS_TYPE_TEXTURE_LAYOUT_SETS) {
    if (!Args->pInfo || !Args->pData ||
        Args->DataSize != sizeof(D3D12DDI_ROW_MAJOR_LAYOUT_CAPS))
      return RecordResult(E_INVALIDARG);
    const auto *Info = static_cast<const UINT *>(Args->pInfo);
    if (Info[0] != D3D12DDI_TL_ROW_MAJOR ||
        Info[1] < D3D12DDI_FUNCUNIT_COMBINED ||
        Info[1] > D3D12DDI_FUNCUNIT_COPY_DST)
      return RecordResult(E_INVALIDARG);
    D3D12DDI_ROW_MAJOR_LAYOUT_CAPS Caps{};
    Caps.SubCaps[0] = {16, 512, 256, 256};
    *static_cast<D3D12DDI_ROW_MAJOR_LAYOUT_CAPS *>(Args->pData) = Caps;
    return RecordResult(S_OK);
  }
  if (Args->Type == D3D12DDICAPS_TYPE_0022_CPU_PAGE_TABLE_FALSE_POSITIVES) {
    if (!Args->pInfo || *static_cast<const UINT *>(Args->pInfo) != 0 ||
        !Args->pData || Args->DataSize != sizeof(D3D12DDI_COMMAND_QUEUE_FLAGS))
      return RecordResult(E_INVALIDARG);
    // Like stock: every queue executes on the CPU, so its writes reach the
    // CPU page tables (write watch); the runtime reports IsolatedMMU = FALSE.
    *static_cast<D3D12DDI_COMMAND_QUEUE_FLAGS *>(Args->pData) =
        D3D12DDI_COMMAND_QUEUE_FLAG_3D | D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE |
        D3D12DDI_COMMAND_QUEUE_FLAG_COPY |
        D3D12DDI_COMMAND_QUEUE_FLAG_0020_VIDEO_LEGACY;
    return RecordResult(S_OK);
  }

  // The observer keeps baseline values; compiler-backed overrides describe
  // the versioned executable profile rather than a complete product level.
  if (Args->Type == D3D12DDICAPS_TYPE_D3D12_OPTIONS && Args->pData &&
      Args->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0003)) {
    std::memset(Args->pData, 0, Args->DataSize);
    auto *Options =
        static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0003 *>(Args->pData);
    Options->ResourceBindingTier = D3D12DDI_RESOURCE_BINDING_TIER_1;
    Options->ConservativeRasterizationTier =
        D3D12DDI_CONSERVATIVE_RASTERIZATION_TIER_3;
    Options->TiledResourcesTier = D3D12DDI_TILED_RESOURCES_TIER_NOT_SUPPORTED;
    Options->CrossNodeSharingTier =
        D3D12DDI_CROSS_NODE_SHARING_TIER_NOT_SUPPORTED;
    Options->ResourceHeapTier = D3D12DDI_RESOURCE_HEAP_TIER_1;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    // Match stock WARP: placement does not depend on heap attribution.
    Options->ResourceHeapTier = D3D12DDI_RESOURCE_HEAP_TIER_2;
    Options->TiledResourcesTier = D3D12DDI_TILED_RESOURCES_TIER_3;
#ifdef FEME_WARP_DDI_0122
    // As stock: tier 4 (reserved arrays with mips smaller than a tile) once
    // the runtime negotiates DDI 0117.
    if (GNegotiatedVersion >= D3D12DDI_SUPPORTED_0117)
      Options->TiledResourcesTier = D3D12DDI_TILED_RESOURCES_TIER(4);
#endif
    Options->ResourceBindingTier = D3D12DDI_RESOURCE_BINDING_TIER_3;
    Options->OutputMergerLogicOp = TRUE;
    // The vertex shader writes SV_ViewportArrayIndex and
    // SV_RenderTargetArrayIndex directly.
    Options
        ->VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation =
        TRUE;
    if (Args->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0025))
      static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0025 *>(Args->pData)
          ->DepthBoundsTestSupported = TRUE;
    if (Args->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0027))
      static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0027 *>(Args->pData)
          ->ProgrammableSamplePositionsTier =
          D3D12DDI_PROGRAMMABLE_SAMPLE_POSITIONS_TIER_2;
    if (Args->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0031))
      static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0031 *>(Args->pData)
          ->CopyQueueTimestampQueriesSupported = TRUE;
    if (Args->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0032))
      static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0032 *>(Args->pData)
          ->WriteBufferImmediateQueueFlags =
          D3D12DDI_COMMAND_QUEUE_FLAG_3D | D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE |
          D3D12DDI_COMMAND_QUEUE_FLAG_COPY;
    // SV_Barycentrics and GetAttributeAtVertex (SM 6.1), and view
    // instancing by replaying each draw per view, as stock WARP does.
    if (Args->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0033)) {
      auto *Options33 =
          static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0033 *>(Args->pData);
      Options33->BarycentricsSupported = TRUE;
      Options33->ViewInstancingTier = D3D12DDI_VIEW_INSTANCING_TIER_1;
    }
    // 64KB-aligned multisample textures, the deterministic 64KB undefined
    // swizzle and tier 3 tiled SRVs, as stock WARP reports.
    if (Args->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0052)) {
      auto *Options52 =
          static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0052 *>(Args->pData);
      Options52->ReservedBufferPlacementSupported = TRUE;
      Options52->Deterministic64KBUndefinedSwizzle = TRUE;
      Options52->SRVOnlyTiledResourceTier3 = TRUE;
    }
    // DXR tier 1.1; with the preview DDI headers, tier 1.2 (opacity
    // micromaps and shader execution reordering), as the preview stock
    // reports.
    static_assert(offsetof(D3D12DDI_D3D12_OPTIONS_DATA_0054, RaytracingTier) ==
                  offsetof(D3D12DDI_D3D12_OPTIONS_DATA_0089, RaytracingTier));
    if (Args->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0054)) {
      D3D12DDI_RAYTRACING_TIER Tier = D3D12DDI_RAYTRACING_TIER_1_1;
#ifdef FEME_WARP_DDI_0122
      Tier = D3D12DDI_RAYTRACING_TIER_1_2;
#endif
      static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0054 *>(Args->pData)
          ->RaytracingTier = Tier;
    }
    // Per-draw coarse shading at every rate, as stock WARP does.
    if (Args->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0062)) {
      auto *Options62 =
          static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0062 *>(Args->pData);
      Options62->VariableShadingRateTier =
          D3D12DDI_VARIABLE_SHADING_RATE_TIER_1;
      Options62->AdditionalShadingRatesSupported = TRUE;
    }
    // Mesh and amplification shaders. Like stock WARP, MSPrimitives counts
    // only the primitives that survive SV_CullPrimitive, and mesh shaders do
    // not write a per-primitive shading rate. Sampler feedback tier 1.0, as
    // stock WARP reports.
    if (Args->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0073)) {
      auto *Options73 =
          static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0073 *>(Args->pData);
      Options73->MeshShaderTier = D3D12DDI_MESH_SHADER_TIER_1;
      Options73->SamplerFeedbackTier = D3D12DDI_SAMPLER_FEEDBACK_TIER_1_0;
    }
    if (Args->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0081))
      static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0081 *>(Args->pData)
          ->MeshShaderSupportsFullRangeRenderTargetArrayIndex = TRUE;
    if (Args->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0086))
      static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0086 *>(Args->pData)
          ->MSPrimitivesPipelineStatisticIncludesCulledPrimitives = FALSE;
    // Enhanced barriers (DDI 0094 pfnBarrier) serialize the CPU executor,
    // as stock reports.
    if (Args->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_0089))
      static_cast<D3D12DDI_D3D12_OPTIONS_DATA_0089 *>(Args->pData)
          ->EnhancedBarriersSupported = TRUE;
#endif
    return RecordResult(S_OK);
  }
  if (Args->Type == D3D12DDICAPS_TYPE_SHADER) {
    if (!Args->pData)
      return RecordResult(E_INVALIDARG);
    switch (Args->DataSize) {
    case sizeof(D3D12DDI_SHADER_CAPS_0003):
    case sizeof(D3D12DDI_SHADER_CAPS_0012):
    case sizeof(D3D12DDI_SHADER_CAPS_0015):
    case sizeof(D3D12DDI_SHADER_CAPS_0042):
    case sizeof(D3D12DDI_SHADER_CAPS_0082):
    case sizeof(D3D12DDI_SHADER_CAPS_0084):
      break;
    default:
      return RecordResult(E_INVALIDARG);
    }
    std::memset(Args->pData, 0, Args->DataSize);
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    auto *Caps = static_cast<D3D12DDI_SHADER_CAPS_0003 *>(Args->pData);
    Caps->TypedUAVLoadAdditionalFormats = TRUE;
    // The executor applies the pixel shader's SV_StencilRef output. The
    // runtime reports it only at feature level 11_1 and above.
    Caps->ShaderSpecifiedStencilRef = TRUE;
    // Like stock, minimum-precision types are computed at 32 bits, which
    // the 10- and 16-bit minimums permit.
    Caps->MinPrecision = D3D12DDI_SHADER_MIN_PRECISION_10_BIT |
                         D3D12DDI_SHADER_MIN_PRECISION_16_BIT;
    Caps->Doubles = TRUE;
    // A tile shades its binned primitives in submission order, so every
    // pixel's rasterizer ordered accesses are already primitive ordered.
    Caps->ROVs = TRUE;
    if (Args->DataSize >= sizeof(D3D12DDI_SHADER_CAPS_0015))
      static_cast<D3D12DDI_SHADER_CAPS_0015 *>(Args->pData)->Int64Ops = TRUE;
    if (Args->DataSize >= sizeof(D3D12DDI_SHADER_CAPS_0042))
      static_cast<D3D12DDI_SHADER_CAPS_0042 *>(Args->pData)->Native16BitOps =
          TRUE;
    // Shader model 6.6: 64-bit atomics on typed, group-shared and heap-
    // indexed resources, and derivatives in compute, mesh and amplification
    // shaders.
    if (Args->DataSize >= sizeof(D3D12DDI_SHADER_CAPS_0082)) {
      auto *Caps82 = static_cast<D3D12DDI_SHADER_CAPS_0082 *>(Args->pData);
      Caps82->AtomicInt64OnTypedResource = TRUE;
      Caps82->AtomicInt64OnGroupShared = TRUE;
      Caps82->DerivativesInMeshAndAmplificationShaders = TRUE;
    }
    if (Args->DataSize >= sizeof(D3D12DDI_SHADER_CAPS_0084))
      static_cast<D3D12DDI_SHADER_CAPS_0084 *>(Args->pData)
          ->AtomicInt64OnDescriptorHeapResource = TRUE;
#endif
    if (Args->DataSize >= sizeof(D3D12DDI_SHADER_CAPS_0012)) {
      // The runtime validates lane limits even with WaveOps disabled.
      auto *Shader = static_cast<D3D12DDI_SHADER_CAPS_0012 *>(Args->pData);
      Shader->WaveLaneCountMin = 4;
      Shader->WaveLaneCountMax = 4;
      Shader->TotalLaneCount = 4;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
      // Waves are always four lanes wide. Like the installed stock binary,
      // the total is four lanes per logical processor.
      Shader->WaveOps = TRUE;
      Shader->TotalLaneCount =
          4 * std::max<DWORD>(1, GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
#endif
    }
    return RecordResult(S_OK);
  }
  if (Args->Type == D3D12DDICAPS_TYPE_0011_SHADER_MODELS) {
    if (!Args->pData ||
        Args->DataSize != sizeof(D3D12DDI_D3D12_SHADER_MODELS_DATA_0011))
      return RecordResult(E_INVALIDARG);
    auto *Models =
        static_cast<D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 *>(Args->pData);
    if (!Models->pNumShaderModelsSupported)
      return RecordResult(E_INVALIDARG);
    UINT Capacity =
        Models->pShaderModelsSupported ? *Models->pNumShaderModelsSupported : 0;
    constexpr UINT ModelCount =
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
        10;
#else
        1;
#endif
    *Models->pNumShaderModelsSupported = ModelCount;
    if (Models->pShaderModelsSupported) {
      if (Capacity < ModelCount)
        return RecordResult(HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
      Models->pShaderModelsSupported[0] =
          D3D12DDI_SHADER_MODEL_5_1_RELEASE_0011;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
      // Shader models 6.1 to 6.8 without the DXR library targets (W5) or
      // work graphs (W6-D2).
      Models->pShaderModelsSupported[1] =
          D3D12DDI_SHADER_MODEL_6_0_RELEASE_0011;
      Models->pShaderModelsSupported[2] =
          D3D12DDI_SHADER_MODEL_6_1_RELEASE_0033;
      Models->pShaderModelsSupported[3] =
          D3D12DDI_SHADER_MODEL_6_2_RELEASE_0042;
      Models->pShaderModelsSupported[4] =
          D3D12DDI_SHADER_MODEL_6_3_RELEASE_0054;
      Models->pShaderModelsSupported[5] =
          D3D12DDI_SHADER_MODEL_6_4_RELEASE_0062;
      Models->pShaderModelsSupported[6] =
          D3D12DDI_SHADER_MODEL_6_5_RELEASE_0071;
      Models->pShaderModelsSupported[7] =
          D3D12DDI_SHADER_MODEL_6_6_RELEASE_0082;
      Models->pShaderModelsSupported[8] =
          D3D12DDI_SHADER_MODEL_6_7_RELEASE_0093;
      Models->pShaderModelsSupported[9] =
          D3D12DDI_SHADER_MODEL_6_8_RELEASE_0108;
#endif
    }
    return RecordResult(S_OK);
  }
  // The per-revision options the runtime queries at DDI 0110. Like stock, a
  // size mismatch is E_UNEXPECTED; fields FeMe does not implement are zero.
  auto Options = [&](auto Value) {
    if (!Args->pData || Args->DataSize != sizeof(Value))
      return RecordResult(E_UNEXPECTED);
    std::memcpy(Args->pData, &Value, sizeof(Value));
    return RecordResult(S_OK);
  };
  switch (Args->Type) {
  case D3D12DDICAPS_TYPE_OPTIONS_0090: {
    // Relaxed casting: resources keep the castable formats they were
    // created with and views may take any of them, as stock does. The
    // runtime reports it only alongside enhanced barriers.
    D3D12DDI_OPTIONS_DATA_0090 Value{};
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    Value.RelaxedFormatCastingSupported = TRUE;
#endif
    return Options(Value);
  }
  case D3D12DDICAPS_TYPE_OPTIONS_0091: {
    // Copies take any buffer footprint pitch and offset, input layouts any
    // element offset, and a negative viewport height flips Y, as stock
    // reports. Without these the runtime enforces the legacy alignments.
    D3D12DDI_OPTIONS_DATA_0091 Value{};
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    Value.UnrestrictedBufferTextureCopyPitchSupported = TRUE;
    Value.UnrestrictedVertexElementAlignmentSupported = TRUE;
    Value.InvertedViewportHeightFlipsYSupported = TRUE;
#endif
    return Options(Value);
  }
  case D3D12DDICAPS_TYPE_OPTIONS_0093: {
    // Shader Model 6.7's advanced texture operations and writeable
    // multisampled UAVs, as stock reports.
    D3D12DDI_OPTIONS_DATA_0093 Value{};
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    Value.AdvancedTextureOpsSupported = TRUE;
    Value.WriteableMSAATexturesSupported = TRUE;
#endif
    return Options(Value);
  }
  case D3D12DDICAPS_TYPE_OPTIONS_0102: {
    // Rendering without outputs at every sample count, as stock does, and
    // the heap sizes descriptor-heap creation enforces. Static samplers are
    // baked into root signatures and use no sampler-heap space.
    D3D12DDI_OPTIONS_DATA_0102 Value{};
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    Value.SupportedSampleCountsWithNoOutputs = 0b11111;
#else
    Value.SupportedSampleCountsWithNoOutputs = 1;
#endif
    Value.MaxSamplerDescriptorHeapSize = 4000;
    Value.MaxSamplerDescriptorHeapSizeWithStaticSamplers = 4000;
    Value.MaxViewDescriptorHeapSize = 1000000;
    return Options(Value);
  }
  case D3D12DDICAPS_TYPE_OPTIONS_0109:
    // Creation at a chosen virtual address is refused.
    return Options(D3D12DDI_OPTIONS_DATA_0109{});
  case D3D12DDICAPS_TYPE_OPTIONS_0110: {
    D3D12DDI_OPTIONS_DATA_0110 Value{};
    // Like stock: DISPATCH_MESH and INCREMENTING_CONSTANT arguments.
    Value.ExecuteIndirectTier = D3D12DDI_EXECUTE_INDIRECT_TIER_1_1;
    return Options(Value);
  }
  case D3D12DDICAPS_TYPE_OPTIONS1_0103: {
    // Work graphs tier 1.0, as stock reports (W6 E6). With the preview DDI
    // headers, tier 1.1's mesh nodes, as stock's preview build reports.
    D3D12DDI_OPTIONS1_DATA_0103 Value{};
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    Value.WorkGraphsTier = D3D12DDI_WORK_GRAPHS_TIER_1_0;
#endif
#ifdef FEME_WARP_DDI_0122
    Value.WorkGraphsTier = static_cast<D3D12DDI_WORK_GRAPHS_TIER>(
        feme::probe::warpWorkGraphsTier());
#endif
    return Options(Value);
  }
  case D3D12DDICAPS_TYPE_SHADER_MODEL_6_8_OPTIONS_0110: {
    // Shader Model 6.8's SampleCmpBias/SampleCmpGrad and
    // SV_StartVertexLocation/SV_StartInstanceLocation, as stock reports.
    D3D12DDI_SHADER_MODEL_6_8_OPTIONS_0110 Value{};
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
    Value.SampleCmpGradientAndBiasSupported = TRUE;
    Value.ExtendedCommandInfoSupported = TRUE;
#endif
    return Options(Value);
  }
  // Stock answers neither; its fallback is E_UNEXPECTED.
  case D3D12DDICAPS_TYPE_OPTIONS_0098:
  case D3D12DDICAPS_TYPE_OPTIONS_0101:
    return RecordResult(E_UNEXPECTED);
  default:
    break;
  }
  // The compiler-backed driver reports feature level 11_1, the lowest that
  // exposes rasterizer ordered views and shader stencil references. The
  // runtime then requires UAV-only rendering at 1, 4, 8 and 16 samples.
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  constexpr D3D12DDI_3DPIPELINELEVEL MaxLevel = D3D12DDI_3DPIPELINELEVEL_11_1;
#else
  constexpr D3D12DDI_3DPIPELINELEVEL MaxLevel = D3D12DDI_3DPIPELINELEVEL_11_0;
#endif
  if (Args->Type == D3D12DDICAPS_TYPE_0081_3DPIPELINESUPPORT1) {
    if (!Args->pData ||
        Args->DataSize != sizeof(D3D12DDI_3DPIPELINESUPPORT1_DATA_0081))
      return RecordResult(E_UNEXPECTED);
    auto *Data =
        static_cast<D3D12DDI_3DPIPELINESUPPORT1_DATA_0081 *>(Args->pData);
    Data->MaximumDriverSupportedFeatureLevel =
        Data->HighestRuntimeSupportedFeatureLevel < MaxLevel
            ? Data->HighestRuntimeSupportedFeatureLevel
            : MaxLevel;
    return RecordResult(S_OK);
  }
  if (Args->Type == D3D12DDICAPS_TYPE_3DPIPELINESUPPORT && Args->pData &&
      Args->DataSize >= sizeof(D3D12DDI_3DPIPELINELEVEL)) {
    *static_cast<D3D12DDI_3DPIPELINELEVEL *>(Args->pData) = MaxLevel;
    return RecordResult(S_OK);
  }

  // No capability data is fabricated for any other cap; this remains an
  // audit, not a device.
  return RecordResult(E_NOTIMPL);
}

HRESULT APIENTRY getOptionalDDITables(D3D12DDI_HADAPTER, UINT32 *EntryCount,
                                      D3D12DDI_TABLE_REQUEST *) {
  InterlockedIncrement(&GCalls.GetOptionalDDITables);
  *EntryCount = 0;
  return S_OK;
}

HRESULT APIENTRY fillDDITable(D3D12DDI_HADAPTER, D3D12DDI_TABLE_TYPE TableType,
                              VOID *Table, SIZE_T TableSize, UINT TableIndex,
                              D3D12DDI_HRTTABLE RTTable) {
  (void)RTTable;
  InterlockedIncrement(&GCalls.FillDDITable);
#ifdef FEME_BOOTSTRAP_PROBE_WARP_DEVICE_CONTEXT
  GWarpDeviceContextProbe.FillTableAttempted = true;
  GWarpDeviceContextProbe.FillTableType = TableType;
  GWarpDeviceContextProbe.FillTableSize = TableSize;
#ifdef FEME_BOOTSTRAP_WARP_PROTOTYPE
#ifdef FEME_WARP_DDI_0122
  HRESULT Result = feme::probe::fillWarpPrototypeTable(
      TableType, Table, TableSize, TableIndex, GNegotiatedVersion);
#else
  HRESULT Result = feme::probe::fillWarpPrototypeTable(TableType, Table,
                                                       TableSize, TableIndex);
#endif
  if (SUCCEEDED(Result) && TableType == D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D &&
      TableIndex < 2)
    GCommandListTables[TableIndex] = RTTable;
  GWarpDeviceContextProbe.FillTableResult = Result;
  return Result;
#else
  (void)Table;
  (void)TableIndex;
  GWarpDeviceContextProbe.FillTableResult = E_NOTIMPL;
#endif
#else
  (void)TableType;
  (void)Table;
  (void)TableSize;
  (void)TableIndex;
#endif
#ifndef FEME_BOOTSTRAP_WARP_PROTOTYPE
  return E_NOTIMPL;
#endif
}

VOID APIENTRY destroyDevice(D3D12DDI_HDEVICE Device) {
  InterlockedIncrement(&GCalls.DestroyDevice);
#ifdef FEME_BOOTSTRAP_PROBE_WARP_DEVICE_CONTEXT
  destroyWarpDeviceContext(Device);
#else
  (void)Device;
#endif
}
} // namespace

extern "C" __declspec(dllexport) HRESULT APIENTRY
OpenAdapter10(D3D10DDIARG_OPENADAPTER *) {
  return DXGI_ERROR_UNSUPPORTED;
}

extern "C" __declspec(dllexport) HRESULT APIENTRY
OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *) {
  return DXGI_ERROR_UNSUPPORTED;
}

extern "C" __declspec(dllexport) HRESULT APIENTRY
OpenAdapter12(D3D12DDIARG_OPENADAPTER *Args) {
  if (!Args || !Args->pAdapterCallbacks || !Args->pAdapterFuncs)
    return E_INVALIDARG;
  InterlockedIncrement(&GCalls.OpenAdapter12);
#ifdef FEME_BOOTSTRAP_PROBE_WARP_DEVICE_CONTEXT
  if (!Args->hRTAdapter.handle)
    return E_INVALIDARG;
  GWarpRuntimeAdapter = Args->hRTAdapter.handle;
#endif
#ifdef FEME_BOOTSTRAP_PROBE_WARP_PRIVATE_INFO
  if (!Args->hRTAdapter.handle ||
      !Args->pAdapterCallbacks->pfnQueryAdapterInfoCb)
    return E_NOINTERFACE;
  WarpPrivateAdapterInfo PrivateInfo{};
  D3DDDICB_QUERYADAPTERINFO QueryInfo{};
  QueryInfo.pPrivateDriverData = &PrivateInfo;
  QueryInfo.PrivateDriverDataSize = sizeof(PrivateInfo);
  GWarpPrivateAdapterInfoProbe.Attempted = true;
  GWarpPrivateAdapterInfoProbe.Result =
      Args->pAdapterCallbacks->pfnQueryAdapterInfoCb(Args->hRTAdapter.handle,
                                                     &QueryInfo);
  if (SUCCEEDED(GWarpPrivateAdapterInfoProbe.Result)) {
    GWarpPrivateAdapterInfoProbe.Version = PrivateInfo.Version;
    GWarpPrivateAdapterInfoProbe.WddmVersion = PrivateInfo.WddmVersion;
    GWarpPrivateAdapterInfoProbe.DriverCaps = PrivateInfo.DriverCaps;
  } else {
    return GWarpPrivateAdapterInfoProbe.Result;
  }
#endif
  Args->pAdapterFuncs->pfnCalcPrivateDeviceSize = calcPrivateDeviceSize;
  Args->pAdapterFuncs->pfnCreateDevice = createDevice;
  Args->pAdapterFuncs->pfnCloseAdapter = closeAdapter;
  Args->pAdapterFuncs->pfnGetSupportedVersions = getSupportedVersions;
  Args->pAdapterFuncs->pfnGetCaps = getCaps;
  Args->pAdapterFuncs->pfnGetOptionalDDITables = getOptionalDDITables;
  Args->pAdapterFuncs->pfnFillDDITable = fillDDITable;
  Args->pAdapterFuncs->pfnDestroyDevice = destroyDevice;
  Args->hAdapter.pDrvPrivate = &GCalls;
  return S_OK;
}

extern "C" __declspec(dllexport) void APIENTRY FeMeBootstrapGetCalls(
    LONG *OpenAdapter12Count, LONG *CalcPrivateDeviceSizeCount,
    LONG *GetSupportedVersionsCount, LONG *GetCapsCount,
    LONG *GetOptionalDDITablesCount, LONG *FillDDITableCount,
    LONG *CreateDeviceCount, LONG *CloseAdapterCount,
    LONG *DestroyDeviceCount) {
  *OpenAdapter12Count = InterlockedCompareExchange(&GCalls.OpenAdapter12, 0, 0);
  *CalcPrivateDeviceSizeCount =
      InterlockedCompareExchange(&GCalls.CalcPrivateDeviceSize, 0, 0);
  *GetSupportedVersionsCount =
      InterlockedCompareExchange(&GCalls.GetSupportedVersions, 0, 0);
  *GetCapsCount = InterlockedCompareExchange(&GCalls.GetCaps, 0, 0);
  *GetOptionalDDITablesCount =
      InterlockedCompareExchange(&GCalls.GetOptionalDDITables, 0, 0);
  *FillDDITableCount = InterlockedCompareExchange(&GCalls.FillDDITable, 0, 0);
  *CreateDeviceCount = InterlockedCompareExchange(&GCalls.CreateDevice, 0, 0);
  *CloseAdapterCount = InterlockedCompareExchange(&GCalls.CloseAdapter, 0, 0);
  *DestroyDeviceCount = InterlockedCompareExchange(&GCalls.DestroyDevice, 0, 0);
}

// The fixed capacity backing FeMeBootstrapGetAudit's CapsTypes buffer; callers
// should size their buffer to this value rather than hardcoding MaxCapsTypeLog.
extern "C" __declspec(dllexport) UINT32 APIENTRY
FeMeBootstrapGetAuditCapacity() {
  return MaxCapsTypeLog;
}

extern "C" __declspec(dllexport) void APIENTRY
FeMeBootstrapGetContractAudit(feme::probe::BootstrapContractAudit *Audit) {
  *Audit = GContractAudit;
#ifdef FEME_BOOTSTRAP_PINNED_VERSION
  Audit->PinnedVersion = FEME_BOOTSTRAP_PINNED_VERSION;
#endif
}

extern "C" __declspec(dllexport) void APIENTRY
FeMeBootstrapGetPagingQueueProbe(feme::probe::PagingQueueProbe *Probe) {
  *Probe = GPagingQueueProbe;
}

extern "C" __declspec(dllexport) void APIENTRY
FeMeBootstrapGetGpuVirtualAddressProbe(
    feme::probe::GpuVirtualAddressProbe *Probe) {
  *Probe = GGpuVirtualAddressProbe;
}

extern "C" __declspec(dllexport) void APIENTRY
FeMeBootstrapGetMonitoredFenceProbe(feme::probe::MonitoredFenceProbe *Probe) {
  *Probe = GMonitoredFenceProbe;
}

extern "C" __declspec(dllexport) void APIENTRY
FeMeBootstrapGetWarpPrivateAdapterInfoProbe(
    feme::probe::WarpPrivateAdapterInfoProbe *Probe) {
  *Probe = GWarpPrivateAdapterInfoProbe;
}

extern "C" __declspec(dllexport) void APIENTRY
FeMeBootstrapGetWarpContextProbe(feme::probe::WarpContextProbe *Probe) {
  *Probe = GWarpContextProbe;
}

extern "C" __declspec(dllexport) void APIENTRY
FeMeBootstrapGetWarpDeviceContextProbe(
    feme::probe::WarpDeviceContextProbe *Probe) {
  *Probe = GWarpDeviceContextProbe;
}

extern "C" __declspec(dllexport) void APIENTRY FeMeBootstrapGetAudit(
    LONG *CapsTypeCount, LONG CapsTypes[/* FeMeBootstrapGetAuditCapacity() */],
    UINT32 CapsDataSizes[/* FeMeBootstrapGetAuditCapacity() */],
    LONG CapsResults[/* FeMeBootstrapGetAuditCapacity() */],
    UINT *CreateDeviceInterface, UINT *CreateDeviceVersion,
    LONG *CreateDeviceHasKTCallbacks, LONG *CreateDeviceHasUMCallbacks,
    LONG *CreateDeviceHasKTAllocateCb, LONG *CreateDeviceHasKTDeallocateCb,
    LONG *CreateDeviceHasUMSetErrorCb) {
  LONG Count = InterlockedCompareExchange(&GCapsTypeLogCount, 0, 0);
  *CapsTypeCount = Count;
  UINT32 Fill = Count <= 0 ? 0
                : static_cast<UINT32>(Count) < MaxCapsTypeLog
                    ? static_cast<UINT32>(Count)
                    : MaxCapsTypeLog;
  for (UINT32 I = 0; I < Fill; ++I)
    CapsTypes[I] = GCapsTypeLog[I];
  for (UINT32 I = 0; I < Fill; ++I) {
    CapsDataSizes[I] = GCapsDataSizeLog[I];
    CapsResults[I] = GCapsResultLog[I];
  }
  *CreateDeviceInterface = GCreateDeviceAudit.Interface;
  *CreateDeviceVersion = GCreateDeviceAudit.Version;
  *CreateDeviceHasKTCallbacks =
      InterlockedCompareExchange(&GCreateDeviceAudit.HasKTCallbacks, 0, 0);
  *CreateDeviceHasUMCallbacks =
      InterlockedCompareExchange(&GCreateDeviceAudit.HasUMCallbacks, 0, 0);
  *CreateDeviceHasKTAllocateCb =
      InterlockedCompareExchange(&GCreateDeviceAudit.HasKTAllocateCb, 0, 0);
  *CreateDeviceHasKTDeallocateCb =
      InterlockedCompareExchange(&GCreateDeviceAudit.HasKTDeallocateCb, 0, 0);
  *CreateDeviceHasUMSetErrorCb =
      InterlockedCompareExchange(&GCreateDeviceAudit.HasUMSetErrorCb, 0, 0);
}

// W0(g) follow-up: evidence from actually invoking pfnSetErrorCb once (only
// populated when built with FEME_BOOTSTRAP_PROBE_CALLBACK; otherwise this
// truthfully reports that no invocation was attempted).
extern "C" __declspec(dllexport) void APIENTRY
FeMeBootstrapGetCallbackProbe(LONG *Attempted, LONG *Completed,
                              LONG *ExceptionCaught, DWORD *ExceptionCode) {
#ifdef FEME_BOOTSTRAP_PROBE_CALLBACK
  *Attempted = InterlockedCompareExchange(&GCallbackProbe.Attempted, 0, 0);
  *Completed = InterlockedCompareExchange(&GCallbackProbe.Completed, 0, 0);
  *ExceptionCaught =
      InterlockedCompareExchange(&GCallbackProbe.ExceptionCaught, 0, 0);
  *ExceptionCode = GCallbackProbe.ExceptionCode;
#else
  *Attempted = 0;
  *Completed = 0;
  *ExceptionCaught = 0;
  *ExceptionCode = 0;
#endif
}

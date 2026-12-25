//===- WarpCompilerDDITests.cpp - Native shader DDI ownership tests
//---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "..\..\utils\windows-adapter-bootstrap\WarpBindingStorage.h"
#include "..\..\utils\windows-adapter-bootstrap\WarpHeap.h"
#include "..\..\utils\windows-adapter-bootstrap\WarpShaderCompilerABI.h"
#include "..\..\utils\windows-adapter-bootstrap\WarpTables.h"
#include "WarpTestImports.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

bool testWarpHeapRangeBounds();
bool testWarpHeapRuntimeBindingOutput(const std::vector<std::uint32_t> &Tokens,
                                      UINT BufferKind, bool Comparison,
                                      bool RuntimeExtents);
extern "C" void FeMeWarpGetCommandAudit(UINT *Dispatches, UINT *Copies);

namespace {
std::atomic<HRESULT> LastError{S_OK};
void *(__cdecl *OriginalMalloc)(size_t);
thread_local UINT DescriptorCopyAllocations = 0;

void *__cdecl countDescriptorCopyMalloc(size_t Bytes) {
  ++DescriptorCopyAllocations;
  return OriginalMalloc(Bytes);
}
std::atomic<HRESULT> LastRecordingError{S_OK};
std::atomic<UINT> RecordingErrorCalls{0};
std::atomic<UINT64> FenceValues[4]{};
alignas(8) UINT64 MappedFenceValues[4]{};
UINT NextFence = 0;
UINT LiveFences = 0;
UINT LiveContexts = 0;
HRESULT FenceCreationResult = S_OK;
HRESULT ContextCreationResult = S_OK;
std::atomic<HRESULT> CPUWaitResult{S_OK};
std::atomic<HRESULT> CPUSignalResult{S_OK};
bool CancelCPUWait = false;
std::atomic<UINT> HeldReadyFence{0};
std::atomic<HANDLE> HeldReadyEvent{nullptr};
HANDLE ReadyWaitRegistered = nullptr;

struct KernelCommand {
  bool Wait = false;
  UINT Fence = 0;
  UINT64 Value = 0;
};

struct KernelQueue {
  static constexpr UINT MaxCommands = 256;
  std::array<KernelCommand, MaxCommands> Commands{};
  UINT First = 0;
  UINT Count = 0;
  HANDLE CPUEvent = nullptr;
  UINT64 CPUTarget = 0;
};

SRWLOCK KernelLock = SRWLOCK_INIT;
// Each test queue owns consecutive Ready/Done fence handles.
std::array<KernelQueue, 2> KernelQueues{};

struct KernelAccess {
  KernelAccess() { AcquireSRWLockExclusive(&KernelLock); }
  ~KernelAccess() { ReleaseSRWLockExclusive(&KernelLock); }
};

HRESULT notifyCPU(UINT Index) {
  auto &Queue = KernelQueues[Index / 2];
  if (!Queue.CPUEvent || FenceValues[Index] < Queue.CPUTarget)
    return S_OK;
  HANDLE Event = Queue.CPUEvent;
  Queue.CPUEvent = nullptr;
  if (Index + 1 == HeldReadyFence.load()) {
    HeldReadyEvent = Event;
    return SetEvent(ReadyWaitRegistered) ? S_OK
                                         : HRESULT_FROM_WIN32(GetLastError());
  }
  if (CancelCPUWait)
    InterlockedExchange64(
        reinterpret_cast<volatile LONG64 *>(&MappedFenceValues[Index]), 0);
  return SetEvent(Event) ? S_OK : HRESULT_FROM_WIN32(GetLastError());
}

HRESULT advanceKernelQueue(UINT Index) {
  auto &Queue = KernelQueues[Index];
  while (Queue.Count) {
    const auto &Command = Queue.Commands[Queue.First];
    if (Command.Wait) {
      if (FenceValues[Command.Fence] < Command.Value)
        break;
    } else {
      FenceValues[Command.Fence] = Command.Value;
      InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(
                                &MappedFenceValues[Command.Fence]),
                            static_cast<LONG64>(Command.Value));
      HRESULT Result = notifyCPU(Command.Fence);
      if (FAILED(Result))
        return Result;
    }
    Queue.First = (Queue.First + 1) % KernelQueue::MaxCommands;
    --Queue.Count;
  }
  return S_OK;
}

HRESULT enqueueKernelCommand(UINT Index, KernelCommand Command) {
  auto &Queue = KernelQueues[Index];
  if (Queue.Count == Queue.Commands.size()) {
    std::fprintf(stderr, "test kernel command FIFO exhausted\n");
    return E_UNEXPECTED;
  }
  Queue.Commands[(Queue.First + Queue.Count) % Queue.Commands.size()] = Command;
  ++Queue.Count;
  return advanceKernelQueue(Index);
}

void APIENTRY setError(D3D12DDI_HRTDEVICE, HRESULT Result) {
  LastError = Result;
}

HRESULT APIENTRY createQueueContext(D3D12DDI_HRTCOMMANDQUEUE Queue,
                                    D3DDDICB_CREATECONTEXTVIRTUAL *Args) {
  auto *Private = static_cast<feme::probe::WarpPrivateContextBuffer *>(
      Args->pPrivateDriverData);
  if (!Queue.handle || Args->PrivateDriverDataSize != sizeof(*Private))
    return E_INVALIDARG;
  if (FAILED(ContextCreationResult))
    return ContextCreationResult;
  *Private->Buffer = 0x10000;
  *Private->BufferSize = 4096;
  Args->hContext = Queue.handle;
  ++LiveContexts;
  return S_OK;
}

HRESULT APIENTRY destroyQueueContext(D3D12DDI_HRTCOMMANDQUEUE Queue,
                                     const D3DDDICB_DESTROYCONTEXT *Args) {
  if (Args->hContext != Queue.handle || !LiveContexts)
    return E_INVALIDARG;
  --LiveContexts;
  return S_OK;
}

HRESULT APIENTRY createSync(HANDLE Device,
                            D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 *Args) {
  if (!Device || Args->Info.Type != D3DDDI_MONITORED_FENCE || NextFence == 4)
    return E_INVALIDARG;
  if (NextFence == 1 && FAILED(FenceCreationResult))
    return FenceCreationResult;
  KernelAccess Access;
  if (!(NextFence % 2))
    KernelQueues[NextFence / 2] = {};
  Args->Info.MonitoredFence.FenceValueCPUVirtualAddress =
      &MappedFenceValues[NextFence];
  FenceValues[NextFence] = 0;
  MappedFenceValues[NextFence] = 0;
  Args->hSyncObject = ++NextFence;
  ++LiveFences;
  return NextFence == 2 ? FenceCreationResult : S_OK;
}

HRESULT APIENTRY
destroySync(HANDLE Device, const D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT *Args) {
  if (!Device || !Args->hSyncObject || Args->hSyncObject > 4 || !LiveFences)
    return E_INVALIDARG;
  KernelAccess Access;
  if (Args->hSyncObject % 2)
    KernelQueues[(Args->hSyncObject - 1) / 2] = {};
  --LiveFences;
  return S_OK;
}

HRESULT APIENTRY signalGPU(
    HANDLE Device, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *Args) {
  if (Args->hContext != Device || Args->ObjectCount != 1 ||
      (Args->ObjectHandleArray[0] != 1 && Args->ObjectHandleArray[0] != 3))
    return E_INVALIDARG;
  UINT Index = Args->ObjectHandleArray[0] - 1;
  KernelAccess Access;
  return enqueueKernelCommand(
      Index / 2, {false, Index, Args->MonitoredFenceValueArray[0]});
}

HRESULT APIENTRY waitGPU(
    HANDLE Device, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *Args) {
  if (Args->hContext != Device || Args->ObjectCount != 1 ||
      (Args->ObjectHandleArray[0] != 2 && Args->ObjectHandleArray[0] != 4))
    return E_INVALIDARG;
  UINT Index = Args->ObjectHandleArray[0] - 1;
  KernelAccess Access;
  return enqueueKernelCommand(Index / 2,
                              {true, Index, Args->MonitoredFenceValueArray[0]});
}

HRESULT APIENTRY signalCPU(
    HANDLE Device, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU *Args) {
  if (!Device || Args->ObjectCount != 1 ||
      (Args->ObjectHandleArray[0] != 2 && Args->ObjectHandleArray[0] != 4))
    return E_INVALIDARG;
  UINT Index = Args->ObjectHandleArray[0] - 1;
  KernelAccess Access;
  FenceValues[Index] = Args->FenceValueArray[0];
  InterlockedExchange64(
      reinterpret_cast<volatile LONG64 *>(&MappedFenceValues[Index]),
      static_cast<LONG64>(Args->FenceValueArray[0]));
  HRESULT Result = Index == 1 ? CPUSignalResult.load() : S_OK;
  return FAILED(Result) ? Result : advanceKernelQueue(Index / 2);
}

HRESULT APIENTRY waitCPU(
    HANDLE Device, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *Args) {
  if (!Device || Args->ObjectCount != 1 ||
      (Args->ObjectHandleArray[0] != 1 && Args->ObjectHandleArray[0] != 3) ||
      !Args->hAsyncEvent)
    return E_INVALIDARG;
  UINT Index = Args->ObjectHandleArray[0] - 1;
  if (FAILED(CPUWaitResult.load()))
    return CPUWaitResult.load();
  KernelAccess Access;
  auto &Queue = KernelQueues[Index / 2];
  if (Queue.CPUEvent)
    return E_INVALIDARG;
  Queue.CPUEvent = Args->hAsyncEvent;
  Queue.CPUTarget = Args->FenceValueArray[0];
  return notifyCPU(Index);
}

bool testKernelQueueOrdering() {
  if (LiveFences || LiveContexts)
    return false;
  NextFence = 0;
  UINT DeviceStorage = 0;
  HANDLE Device = &DeviceStorage;
  HANDLE Event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!Event)
    return false;
  std::array<D3DKMT_HANDLE, 2> Fences{};
  bool Good = true;
  for (auto &Fence : Fences) {
    D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 Create{};
    Create.Info.Type = D3DDDI_MONITORED_FENCE;
    Good &= createSync(Device, &Create) == S_OK;
    Fence = Create.hSyncObject;
  }
  auto WaitCPU = [&](UINT64 Value) {
    D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU Wait{};
    Wait.ObjectCount = 1;
    Wait.ObjectHandleArray = &Fences[0];
    Wait.FenceValueArray = &Value;
    Wait.hAsyncEvent = Event;
    return waitCPU(Device, &Wait);
  };
  auto Submit = [&](UINT64 Value) {
    D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU Signal{};
    Signal.hContext = Device;
    Signal.ObjectCount = 1;
    Signal.ObjectHandleArray = &Fences[0];
    Signal.MonitoredFenceValueArray = &Value;
    D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU Wait{};
    Wait.hContext = Device;
    Wait.ObjectCount = 1;
    Wait.ObjectHandleArray = &Fences[1];
    Wait.MonitoredFenceValueArray = &Value;
    return signalGPU(Device, &Signal) == S_OK && waitGPU(Device, &Wait) == S_OK;
  };
  auto Complete = [&](UINT64 Value) {
    D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU Signal{};
    Signal.ObjectCount = 1;
    Signal.ObjectHandleArray = &Fences[1];
    Signal.FenceValueArray = &Value;
    return signalCPU(Device, &Signal) == S_OK;
  };
  Good &= WaitCPU(1) == S_OK && WaitForSingleObject(Event, 0) == WAIT_TIMEOUT;
  Good &= Submit(1) && Submit(5) && Submit(6) && FenceValues[0] == 1 &&
          MappedFenceValues[0] == 1 &&
          WaitForSingleObject(Event, 0) == WAIT_OBJECT_0;
  Good &= WaitCPU(2) == S_OK && WaitForSingleObject(Event, 0) == WAIT_TIMEOUT &&
          Complete(1) && FenceValues[0] == 5 && MappedFenceValues[0] == 5 &&
          WaitForSingleObject(Event, 0) == WAIT_OBJECT_0;
  Good &= WaitCPU(6) == S_OK && WaitForSingleObject(Event, 0) == WAIT_TIMEOUT &&
          Complete(5) && FenceValues[0] == 6 && MappedFenceValues[0] == 6 &&
          WaitForSingleObject(Event, 0) == WAIT_OBJECT_0 && Complete(6) &&
          !KernelQueues[0].Count;
  for (auto Fence : Fences) {
    D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT Destroy{Fence};
    Good &= destroySync(Device, &Destroy) == S_OK;
  }
  Good &= CloseHandle(Event) != FALSE;
  NextFence = 0;
  for (auto &Value : FenceValues)
    Value = 0;
  if (!Good)
    std::fprintf(stderr, "test kernel signal/wait ordering failed\n");
  return Good;
}

struct Storage {
  std::vector<std::max_align_t> Words;
  explicit Storage(SIZE_T Size)
      : Words((Size + sizeof(std::max_align_t) - 1) /
              sizeof(std::max_align_t)) {}
  void *data() { return Words.data(); }
};

struct QueueTeardown {
  D3D12DDI_HDEVICE Device;
  D3D12DDI_HCOMMANDQUEUE Queue;
  const D3D12DDI_DEVICE_FUNCS_CORE_0109 *Core;
};

DWORD WINAPI measureThreadStack(void *Argument) {
  ULONG_PTR Low = 0, High = 0;
  GetCurrentThreadStackLimits(&Low, &High);
  MEMORY_BASIC_INFORMATION Memory{};
  if (VirtualQuery(&Low, &Memory, sizeof(Memory)) != sizeof(Memory) ||
      High <= reinterpret_cast<ULONG_PTR>(Memory.AllocationBase))
    return 1;
  *static_cast<SIZE_T *>(Argument) =
      High - reinterpret_cast<ULONG_PTR>(Memory.AllocationBase);
  return 0;
}

DWORD WINAPI destroyTestQueue(void *Argument) {
  auto &Teardown = *static_cast<QueueTeardown *>(Argument);
  Teardown.Core->pfnDestroyCommandQueue(Teardown.Device, Teardown.Queue);
  return 0;
}

void APIENTRY setListTable(D3D12DDI_HRTCOMMANDLIST List,
                           D3D12DDI_HRTTABLE Table) {
  if (List.handle != Table.handle)
    LastError = E_INVALIDARG;
  else
    LastError = S_OK;
}

void APIENTRY setListError(D3D12DDI_HRTCOMMANDLIST List, HRESULT Result) {
  if (!List.handle)
    LastError = E_INVALIDARG;
  LastRecordingError = Result;
  ++RecordingErrorCalls;
}

bool testTextureAllocationInfo(D3D12DDI_HDEVICE Device,
                               const D3D12DDI_DEVICE_FUNCS_CORE_0109 &Core) {
  bool Good = true;
  D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 Info{};
  D3D12DDIARG_CREATERESOURCE_0109 Desc{};
  Desc.Width = 131;
  Desc.Height = 7;
  Desc.DepthOrArraySize = 3;
  Desc.MipLevels = 3;
  auto BCDesc = Desc;
  BCDesc.Width = BCDesc.Height = 1024;
  BCDesc.DepthOrArraySize = 2;
  BCDesc.MipLevels = 3;
  BCDesc.ResourceType = D3D12DDI_RT_TEXTURE2D;
  BCDesc.SampleDesc.Count = 1;
  BCDesc.Layout = D3D12DDI_TL_UNDEFINED;
  for (auto Format : {DXGI_FORMAT_BC1_TYPELESS,   DXGI_FORMAT_BC1_UNORM,
                      DXGI_FORMAT_BC1_UNORM_SRGB, DXGI_FORMAT_BC2_TYPELESS,
                      DXGI_FORMAT_BC2_UNORM,      DXGI_FORMAT_BC2_UNORM_SRGB,
                      DXGI_FORMAT_BC3_TYPELESS,   DXGI_FORMAT_BC3_UNORM,
                      DXGI_FORMAT_BC3_UNORM_SRGB, DXGI_FORMAT_BC4_TYPELESS,
                      DXGI_FORMAT_BC4_UNORM,      DXGI_FORMAT_BC4_SNORM,
                      DXGI_FORMAT_BC5_TYPELESS,   DXGI_FORMAT_BC5_UNORM,
                      DXGI_FORMAT_BC5_SNORM,      DXGI_FORMAT_BC6H_TYPELESS,
                      DXGI_FORMAT_BC6H_UF16,      DXGI_FORMAT_BC6H_SF16,
                      DXGI_FORMAT_BC7_TYPELESS,   DXGI_FORMAT_BC7_UNORM,
                      DXGI_FORMAT_BC7_UNORM_SRGB}) {
    BCDesc.Format = Format;
    bool EightBytes =
        Format == DXGI_FORMAT_BC1_TYPELESS || Format == DXGI_FORMAT_BC1_UNORM ||
        Format == DXGI_FORMAT_BC1_UNORM_SRGB ||
        Format == DXGI_FORMAT_BC4_TYPELESS || Format == DXGI_FORMAT_BC4_UNORM ||
        Format == DXGI_FORMAT_BC4_SNORM;
    LastError = S_OK;
    Core.pfnCheckResourceAllocationInfo(
        Device, &BCDesc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
    Good &= LastError == S_OK &&
            Info.ResourceDataSize == (EightBytes ? 1376256u : 2752512u);
  }
  BCDesc.Format = DXGI_FORMAT_BC1_UNORM;
  BCDesc.Width = 7;
  LastError = S_OK;
  Core.pfnCheckResourceAllocationInfo(
      Device, &BCDesc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
  Good &= LastError == E_INVALIDARG;
  BCDesc.Width = 1024;
  BCDesc.Flags = D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS;
  LastError = S_OK;
  Core.pfnCheckResourceAllocationInfo(
      Device, &BCDesc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
  Good &= LastError == E_INVALIDARG;
  BCDesc.Flags = {};
  // Like stock, block-compressed and 4:2:2 textures may be 3D but not 1D.
  BCDesc.ResourceType = D3D12DDI_RT_TEXTURE3D;
  BCDesc.Width = BCDesc.Height = 64;
  BCDesc.DepthOrArraySize = 4;
  BCDesc.MipLevels = 1;
  for (auto Format : {DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_YUY2}) {
    BCDesc.Format = Format;
    LastError = S_OK;
    Core.pfnCheckResourceAllocationInfo(
        Device, &BCDesc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
    Good &= LastError == S_OK && Info.ResourceDataSize;
  }
  BCDesc.ResourceType = D3D12DDI_RT_TEXTURE1D;
  BCDesc.Height = BCDesc.DepthOrArraySize = 1;
  for (auto Format : {DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_YUY2}) {
    BCDesc.Format = Format;
    LastError = S_OK;
    Core.pfnCheckResourceAllocationInfo(
        Device, &BCDesc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
    Good &= LastError == E_INVALIDARG;
  }
  // Placed standard-swizzle 4:2:2 textures need no TILED format bit.
  BCDesc.ResourceType = D3D12DDI_RT_TEXTURE2D;
  BCDesc.Format = DXGI_FORMAT_YUY2;
  BCDesc.Height = 64;
  BCDesc.Layout = D3D12DDI_TL_64KB_TILE_STANDARD_SWIZZLE;
  LastError = S_OK;
  Core.pfnCheckResourceAllocationInfo(
      Device, &BCDesc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
  Good &= LastError == S_OK && Info.ResourceDataSize;
  Good &=
      feme::probe::warpTextureCopyFormatsCompatible(
          DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM_SRGB) &&
      !feme::probe::warpTextureCopyFormatsCompatible(DXGI_FORMAT_BC1_UNORM,
                                                     DXGI_FORMAT_BC4_UNORM) &&
      feme::probe::warpTextureViewFormatCompatible(DXGI_FORMAT_BC1_TYPELESS,
                                                   DXGI_FORMAT_BC1_UNORM) &&
      feme::probe::warpTextureViewFormatCompatible(
          DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM_SRGB) &&
      // Relaxed format casting views a typed resource in its family.
      feme::probe::warpTextureViewFormatCompatible(
          DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM_SRGB) &&
      !feme::probe::warpTextureViewFormatCompatible(DXGI_FORMAT_BC1_TYPELESS,
                                                    DXGI_FORMAT_BC4_UNORM) &&
      !feme::probe::warpTextureViewFormatCompatible(DXGI_FORMAT_BC1_TYPELESS,
                                                    DXGI_FORMAT_BC1_TYPELESS);
  Desc.Format = DXGI_FORMAT_R8G8B8A8_UINT;
  Desc.SampleDesc.Count = 1;
  Desc.Layout = D3D12DDI_TL_UNDEFINED;
  for (auto Type :
       {D3D12DDI_RT_TEXTURE1D, D3D12DDI_RT_TEXTURE2D, D3D12DDI_RT_TEXTURE3D}) {
    Desc.ResourceType = Type;
    Desc.Height = Type == D3D12DDI_RT_TEXTURE1D ? 1 : 7;
    D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 Info{};
    LastError = S_OK;
    Core.pfnCheckResourceAllocationInfo(
        Device, &Desc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
    Good &= LastError == S_OK && Info.ResourceDataSize == 65536 &&
            Info.ResourceDataAlignment == 65536 &&
            Info.Layout == D3D12DDI_TL_ROW_MAJOR;
  }
  Desc.ResourceType = D3D12DDI_RT_TEXTURE2D;
  auto Narrow = Desc;
  Narrow.Width = 64;
  Narrow.Height = 512;
  Narrow.MipLevels = Narrow.DepthOrArraySize = 1;
  Narrow.Format = DXGI_FORMAT_R8G8_UINT;
  LastError = S_OK;
  Core.pfnCheckResourceAllocationInfo(
      Device, &Narrow, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
  Good &= LastError == S_OK && Info.ResourceDataSize == 65536;
  auto Small = Narrow;
  Small.Width = Small.Height = 32;
  Small.DepthOrArraySize = 3;
  Core.pfnCheckResourceAllocationInfo(
      Device, &Small, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 4096, 1, &Info);
  Good &= LastError == S_OK && Info.ResourceDataAlignment == 4096 &&
          Info.ResourceDataSize == 8192;
  Narrow.Layout = D3D12DDI_TL_ROW_MAJOR;
  D3D12DDIARG_ROW_MAJOR_RESOURCE_LAYOUT NarrowPitch{256, 131072};
  Narrow.pRowMajorLayout = &NarrowPitch;
  Core.pfnCheckResourceAllocationInfo(
      Device, &Narrow, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
  Good &= LastError == S_OK && Info.ResourceDataSize == 131072;
  // Opening a stock cross-adapter export describes 128-byte aligned rows.
  auto CrossAdapter = Narrow;
  CrossAdapter.Width = 7;
  CrossAdapter.Height = 5;
  CrossAdapter.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  CrossAdapter.Flags = static_cast<D3D12DDI_RESOURCE_FLAGS_0003>(
      D3D12DDI_RESOURCE_FLAG_0003_CROSS_ADAPTER |
      D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE);
  D3D12DDIARG_ROW_MAJOR_RESOURCE_LAYOUT CrossAdapterPitch{128, 1024};
  CrossAdapter.pRowMajorLayout = &CrossAdapterPitch;
  Core.pfnCheckResourceAllocationInfo(Device, &CrossAdapter,
                                      D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE,
                                      0, 1, &Info);
  Good &= LastError == S_OK && Info.ResourceDataSize == 65536;
  CrossAdapterPitch.RowPitch = 64;
  Core.pfnCheckResourceAllocationInfo(Device, &CrossAdapter,
                                      D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE,
                                      0, 1, &Info);
  Good &= LastError == E_INVALIDARG;
  Desc.MipLevels = 9;
  LastError = S_OK;
  Core.pfnCheckResourceAllocationInfo(
      Device, &Desc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
  Good &= LastError == E_INVALIDARG;
  Desc.MipLevels = 1;
  Desc.DepthOrArraySize = 1;
  Desc.Layout = D3D12DDI_TL_ROW_MAJOR;
  D3D12DDIARG_ROW_MAJOR_RESOURCE_LAYOUT Required{768, 5632};
  Desc.pRowMajorLayout = &Required;
  LastError = S_OK;
  Core.pfnCheckResourceAllocationInfo(
      Device, &Desc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
  Good &= LastError == S_OK && Info.ResourceDataSize == 65536;
  Desc.pRowMajorLayout = nullptr;
  Desc.Layout = D3D12DDI_TL_UNDEFINED;
  for (auto Format :
       {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8G8_TYPELESS,
        DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R8G8B8A8_TYPELESS,
        DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R32_TYPELESS,
        DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R32G32_TYPELESS,
        DXGI_FORMAT_R32G32B32A32_TYPELESS}) {
    Desc.Format = Format;
    LastError = S_OK;
    Core.pfnCheckResourceAllocationInfo(
        Device, &Desc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
    Good &= LastError == S_OK && Info.ResourceDataSize == 65536;
  }
  Good &=
      feme::probe::warpTextureViewFormatCompatible(DXGI_FORMAT_R32_TYPELESS,
                                                   DXGI_FORMAT_R32_UINT) &&
      !feme::probe::warpTextureViewFormatCompatible(DXGI_FORMAT_R32_TYPELESS,
                                                    DXGI_FORMAT_R32_TYPELESS) &&
      feme::probe::warpTextureViewFormatCompatible(DXGI_FORMAT_R32_FLOAT,
                                                   DXGI_FORMAT_R32_UINT) &&
      !feme::probe::warpTextureViewFormatCompatible(DXGI_FORMAT_R16_TYPELESS,
                                                    DXGI_FORMAT_R8G8_UINT) &&
      feme::probe::warpTextureViewFormatCompatible(DXGI_FORMAT_R16G16_TYPELESS,
                                                   DXGI_FORMAT_R16G16_FLOAT) &&
      !feme::probe::warpTextureViewFormatCompatible(DXGI_FORMAT_R32_TYPELESS,
                                                    DXGI_FORMAT_R16G16_FLOAT) &&
      feme::probe::warpTextureViewFormatCompatible(DXGI_FORMAT_R16G16_UINT,
                                                   DXGI_FORMAT_R16G16_FLOAT) &&
      feme::probe::warpTextureCopyFormatsCompatible(DXGI_FORMAT_R16G16_UINT,
                                                    DXGI_FORMAT_R16G16_FLOAT) &&
      feme::probe::warpTextureCopyFormatsCompatible(DXGI_FORMAT_R32_UINT,
                                                    DXGI_FORMAT_R32_FLOAT) &&
      !feme::probe::warpTextureCopyFormatsCompatible(DXGI_FORMAT_R16_FLOAT,
                                                     DXGI_FORMAT_R8G8_UINT) &&
      feme::probe::warpTextureViewFormatCompatible(
          DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UINT) &&
      feme::probe::warpTextureViewFormatCompatible(
          DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) &&
      feme::probe::warpTextureViewFormatCompatible(
          DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT) &&
      !feme::probe::warpTextureCopyFormatsCompatible(
          DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R32_FLOAT) &&
      feme::probe::warpTextureViewFormatCompatible(
          DXGI_FORMAT_R32G32B32_TYPELESS, DXGI_FORMAT_R32G32B32_FLOAT) &&
      feme::probe::warpTextureElementSize(DXGI_FORMAT_R32G32B32_UINT) == 12 &&
      !feme::probe::warpTextureViewFormatCompatible(
          DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32_FLOAT) &&
      feme::probe::warpTextureViewFormatCompatible(
          DXGI_FORMAT_B8G8R8X8_TYPELESS, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) &&
      !feme::probe::warpTextureViewFormatCompatible(
          DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8X8_UNORM);
  Desc.Format = DXGI_FORMAT_R8G8B8A8_UINT;
  Desc.pRowMajorLayout = &Required;
  Desc.Layout = D3D12DDI_TL_ROW_MAJOR;
  Required.RowPitch = 512;
  LastError = S_OK;
  Core.pfnCheckResourceAllocationInfo(
      Device, &Desc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
  Good &= LastError == E_INVALIDARG;
  Required.RowPitch = 768;
  Required.SlicePitch = 5120;
  LastError = S_OK;
  Core.pfnCheckResourceAllocationInfo(
      Device, &Desc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
  Good &= LastError == E_INVALIDARG;
  Required.SlicePitch = 5632;
  Desc.Flags = D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS;
  LastError = S_OK;
  Core.pfnCheckResourceAllocationInfo(
      Device, &Desc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
  Good &= LastError == S_OK && Info.ResourceDataSize == 65536;
  // Like stock, sRGB RGBA8/BGRA8 resources may carry UAV permission through
  // their typeless family; other sampled-only formats may not.
  for (auto Format :
       {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB}) {
    Desc.Format = Format;
    LastError = S_OK;
    Core.pfnCheckResourceAllocationInfo(
        Device, &Desc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
    Good &= LastError == S_OK && Info.ResourceDataSize == 65536;
  }
  Good &= feme::probe::warpTextureCopyFormatsCompatible(
              DXGI_FORMAT_R10G10B10A2_UNORM,
              DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM) &&
          feme::probe::warpTextureElementSize(
              DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM) == 4;
  Desc.Format = DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
  LastError = S_OK;
  Core.pfnCheckResourceAllocationInfo(
      Device, &Desc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
  Good &= LastError == E_INVALIDARG;
  Desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
  Desc.Flags = D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE;
  LastError = S_OK;
  Core.pfnCheckResourceAllocationInfo(
      Device, &Desc, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Info);
  Good &= LastError == S_OK && Info.ResourceDataSize == 65536;
  LastError = S_OK;
  return Good;
}

bool testQueueWorkerFailure(D3D12DDI_HDEVICE SourceDevice,
                            const D3D12DDI_DEVICE_FUNCS_CORE_0109 &Core,
                            bool Canceled = false,
                            bool CompletionRemoved = false,
                            bool CallbackRemoved = false) {
  auto &Source =
      *static_cast<feme::probe::WarpDeviceState *>(SourceDevice.pDrvPrivate);
  feme::probe::WarpDeviceState Owner;
  Owner.UMCallbacks = Source.UMCallbacks;
  Owner.KTCallbacks = Source.KTCallbacks;
  Owner.RTDevice = &Owner;
  D3D12DDI_HRTTABLE RuntimeTables[2] = {{&Owner}, {&Owner}};
  Owner.CommandListTables = RuntimeTables;
  D3D12DDI_HDEVICE Device{&Owner};
  NextFence = 0;
  FenceValues[0] = FenceValues[1] = 0;
  D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 Lists{};
  D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 Queues{};
  if (feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D,
                                          &Lists, sizeof(Lists), 0) != S_OK ||
      feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D,
                                          &Queues, sizeof(Queues), 0) != S_OK)
    return false;
  D3D12DDIARG_CREATECOMMANDQUEUE_0050 QueueArgs{};
  QueueArgs.NodeMask = 1;
  QueueArgs.QueueFlags =
      D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE | D3D12DDI_COMMAND_QUEUE_FLAG_COPY;
  Storage QueueStorage(Core.pfnCalcPrivateCommandQueueSize(Device, &QueueArgs));
  D3D12DDI_HCOMMANDQUEUE Queue{QueueStorage.data()};
  if (Core.pfnCreateCommandQueue(Device, &QueueArgs, Queue,
                                 {Device.pDrvPrivate}) != S_OK)
    return false;
  Storage HeldQueueStorage(
      Core.pfnCalcPrivateCommandQueueSize(Device, &QueueArgs));
  D3D12DDI_HCOMMANDQUEUE HeldQueue{HeldQueueStorage.data()};
  if (Canceled) {
    ReadyWaitRegistered = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ReadyWaitRegistered ||
        Core.pfnCreateCommandQueue(Device, &QueueArgs, HeldQueue,
                                   {Device.pDrvPrivate}) != S_OK) {
      if (ReadyWaitRegistered)
        CloseHandle(ReadyWaitRegistered);
      ReadyWaitRegistered = nullptr;
      Core.pfnDestroyCommandQueue(Device, Queue);
      return false;
    }
  }
  D3D12DDIARG_CREATE_COMMAND_POOL_0040 PoolArgs{};
  Storage PoolStorage(Core.pfnCalcPrivateCommandPoolSize(Device, &PoolArgs));
  D3D12DDI_HCOMMANDPOOL_0040 Pool{PoolStorage.data()};
  if (Core.pfnCreateCommandPool(Device, &PoolArgs, Pool) != S_OK)
    return false;
  D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 RecorderArgs{};
  RecorderArgs.QueueFlags = QueueArgs.QueueFlags;
  Storage RecorderStorage(
      Core.pfnCalcPrivateCommandRecorderSize(Device, &RecorderArgs));
  D3D12DDI_HCOMMANDRECORDER_0040 Recorder{RecorderStorage.data()};
  if (Core.pfnCreateCommandRecorder(Device, &RecorderArgs, Recorder) != S_OK)
    return false;
  Core.pfnCommandRecorderSetCommandPoolAsTarget(Device, Recorder, Pool);
  D3D12DDIARG_CREATE_COMMAND_LIST_0040 ListArgs{};
  ListArgs.NodeMask = 1;
  ListArgs.QueueFlags = QueueArgs.QueueFlags;
  Storage ListStorage(Core.pfnCalcPrivateCommandListSize(Device, &ListArgs));
  D3D12DDI_HCOMMANDLIST List{ListStorage.data()};
  if (Core.pfnCreateCommandList(Device, &ListArgs, List,
                                {Device.pDrvPrivate}) != S_OK)
    return false;
  D3D12DDIARG_RESETCOMMANDLIST_0040 Reset{};
  Reset.hDrvCommandRecorder = Recorder;
  Lists.pfnResetCommandList(List, &Reset);
  Lists.pfnCloseCommandList(List);
  bool Good = true;
  if (Canceled) {
    HeldReadyFence = 3;
    Queues.pfnExecuteCommandLists(HeldQueue, 1, &List);
    Good &= WaitForSingleObject(ReadyWaitRegistered, 10000) == WAIT_OBJECT_0;
  }
  CPUWaitResult =
      CallbackRemoved || (Canceled && !CompletionRemoved) ? S_OK : E_FAIL;
  CancelCPUWait = Canceled && !CompletionRemoved && !CallbackRemoved;
  CPUSignalResult = CompletionRemoved ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
  // A completion callback cannot replace an earlier fatal readiness failure.
  const HRESULT ExpectedRemoval = FAILED(CPUWaitResult.load())
                                      ? DXGI_ERROR_DRIVER_INTERNAL_ERROR
                                      : DXGI_ERROR_DEVICE_REMOVED;
  Queues.pfnExecuteCommandLists(Queue, 1, &List);
  Core.pfnDestroyCommandQueue(Device, Queue);
  if (CallbackRemoved) {
    ContextCreationResult = DXGI_ERROR_DEVICE_REMOVED;
    Good &= Core.pfnCreateCommandQueue(Device, &QueueArgs, Queue,
                                       {Device.pDrvPrivate}) ==
            DXGI_ERROR_DEVICE_REMOVED;
    ContextCreationResult = S_OK;
  }
  if (Canceled) {
    Queues.pfnExecuteCommandLists(HeldQueue, 1, &List);
    // A worker can claim its first failure before reporting it. Check the
    // retained cause now and its asynchronous notification after join.
    Good &= Owner.QueueRemovalResult == ExpectedRemoval;
    QueueTeardown Teardown{Device, HeldQueue, &Core};
    HANDLE Thread =
        CreateThread(nullptr, 0, destroyTestQueue, &Teardown, 0, nullptr);
    if (Thread) {
      DWORD Wait = WaitForSingleObject(Thread, 10000);
      Good &= Wait == WAIT_OBJECT_0;
      if (Wait != WAIT_OBJECT_0) {
        HeldReadyFence = 0;
        if (HANDLE Event = HeldReadyEvent.load())
          SetEvent(Event);
        Good &= WaitForSingleObject(Thread, INFINITE) == WAIT_OBJECT_0;
      }
      Good &= CloseHandle(Thread) != FALSE;
    } else {
      Good = false;
      HeldReadyFence = 0;
      if (HANDLE Event = HeldReadyEvent.load())
        SetEvent(Event);
      Core.pfnDestroyCommandQueue(Device, HeldQueue);
    }
    HeldReadyFence = 0;
    HeldReadyEvent = nullptr;
    Good &= CloseHandle(ReadyWaitRegistered) != FALSE;
    ReadyWaitRegistered = nullptr;
    Good &= FenceValues[3] == 2 && !Owner.LiveCommandQueues &&
            !Owner.QueueRemovalEvent &&
            Owner.QueueRemovalResult == ExpectedRemoval &&
            Core.pfnCreateCommandQueue(Device, &QueueArgs, Queue,
                                       {Device.pDrvPrivate}) == ExpectedRemoval;
  }
  CPUWaitResult = S_OK;
  CPUSignalResult = S_OK;
  CancelCPUWait = false;
  Good &= LastError == ExpectedRemoval &&
          Owner.QueueRemovalResult == ExpectedRemoval && FenceValues[1] == 2 &&
          !LiveFences && !LiveContexts;
  if (!Good)
    std::fprintf(stderr,
                 "queue failure fixture: canceled=%u completion=%u callback=%u "
                 "error=0x%08lx removal=0x%08lx done=%llu/%llu live=%u/%u\n",
                 Canceled, CompletionRemoved, CallbackRemoved,
                 static_cast<unsigned long>(LastError.load()),
                 static_cast<unsigned long>(Owner.QueueRemovalResult.load()),
                 static_cast<unsigned long long>(FenceValues[1].load()),
                 static_cast<unsigned long long>(FenceValues[3].load()),
                 LiveFences, LiveContexts);
  Core.pfnDestroyCommandList(Device, List);
  Core.pfnDestroyCommandRecorder(Device, Recorder);
  Core.pfnDestroyCommandPool(Device, Pool);
  return Good;
}
// DDI 0108 list work: work-graph programs and enhanced barriers validate
// their arguments, and generic programs are refused.
bool testRefusedListWork(D3D12DDI_HDEVICE Device,
                         const D3D12DDI_DEVICE_FUNCS_CORE_0109 &Core) {
  auto &Owner =
      *static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  D3D12DDI_HRTTABLE RuntimeTables[2] = {{&Owner}, {&Owner}};
  auto *SavedTables = Owner.CommandListTables;
  Owner.CommandListTables = RuntimeTables;
  D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 Lists{};
  D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 Queues{};
  if (feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D,
                                          &Lists, sizeof(Lists), 0) != S_OK ||
      feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D,
                                          &Queues, sizeof(Queues), 0) != S_OK)
    return false;
  D3D12DDIARG_CREATECOMMANDQUEUE_0050 QueueArgs{};
  QueueArgs.NodeMask = 1;
  QueueArgs.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_3D |
                         D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE |
                         D3D12DDI_COMMAND_QUEUE_FLAG_COPY;
  NextFence = 0;
  Storage QueueStorage(Core.pfnCalcPrivateCommandQueueSize(Device, &QueueArgs));
  D3D12DDI_HCOMMANDQUEUE Queue{QueueStorage.data()};
  if (Core.pfnCreateCommandQueue(Device, &QueueArgs, Queue,
                                 {Device.pDrvPrivate}) != S_OK)
    return false;
  D3D12DDIARG_CREATE_COMMAND_POOL_0040 PoolArgs{};
  Storage PoolStorage(Core.pfnCalcPrivateCommandPoolSize(Device, &PoolArgs));
  D3D12DDI_HCOMMANDPOOL_0040 Pool{PoolStorage.data()};
  D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 RecorderArgs{};
  RecorderArgs.QueueFlags = QueueArgs.QueueFlags;
  Storage RecorderStorage(
      Core.pfnCalcPrivateCommandRecorderSize(Device, &RecorderArgs));
  D3D12DDI_HCOMMANDRECORDER_0040 Recorder{RecorderStorage.data()};
  D3D12DDIARG_CREATE_COMMAND_LIST_0040 ListArgs{};
  ListArgs.NodeMask = 1;
  ListArgs.QueueFlags = QueueArgs.QueueFlags;
  Storage ListStorage(Core.pfnCalcPrivateCommandListSize(Device, &ListArgs));
  D3D12DDI_HCOMMANDLIST List{ListStorage.data()};
  bool Good =
      Core.pfnCreateCommandPool(Device, &PoolArgs, Pool) == S_OK &&
      Core.pfnCreateCommandRecorder(Device, &RecorderArgs, Recorder) == S_OK;
  if (Good) {
    Core.pfnCommandRecorderSetCommandPoolAsTarget(Device, Recorder, Pool);
    Good = Core.pfnCreateCommandList(Device, &ListArgs, List,
                                     {Device.pDrvPrivate}) == S_OK;
  }
  D3D12DDIARG_RESETCOMMANDLIST_0040 Reset{};
  Reset.hDrvCommandRecorder = Recorder;
  if (Good) {
    // Work graphs and generic programs record (W6 E6); missing descriptors
    // and unknown program identifiers report errors.
    Lists.pfnResetCommandList(List, &Reset);
    LastError = S_OK;
    Lists.pfnSetProgram(List, nullptr);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    D3D12DDI_SET_PROGRAM_DESC_0108 Generic{};
    Generic.Type = D3D12DDI_PROGRAM_TYPE_GENERIC_PIPELINE_0108;
    Lists.pfnSetProgram(List, &Generic);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Lists.pfnDispatchGraph(List, nullptr);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Lists.pfnCloseCommandList(List);
#ifdef FEME_WARP_DDI_0122
    // From 0114 the runtime passes its own list object; the bypass header
    // names the driver list.
    D3D12DDI_COMMAND_LIST_FUNCS_3D_0114 Bypassed{};
    D3D12DDI_RUNTIME_BYPASS_HEADER Header{nullptr, List.pDrvPrivate};
    Good &= feme::probe::fillWarpPrototypeTable(
                D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D, &Bypassed,
                sizeof(Bypassed), 0, D3D12DDI_SUPPORTED_0114) == S_OK &&
            Bypassed.pfnCloseCommandList == Lists.pfnCloseCommandList;
    Lists.pfnResetCommandList(List, &Reset);
    LastError = S_OK;
    Bypassed.pfnSetProgram({&Header}, &Generic);
    Good &= LastError == E_INVALIDARG;
    // A null object has no header to read, and no list to report to.
    LastError = S_OK;
    Bypassed.pfnSetProgram({nullptr}, &Generic);
    Good &= LastError == S_OK;
    LastError = S_OK;
    Lists.pfnCloseCommandList(List);
#endif
    // Enhanced barriers record; a missing barrier array is invalid.
    Lists.pfnResetCommandList(List, &Reset);
    LastError = S_OK;
    D3D12DDIARG_BARRIER_0094 Global{};
    Global.Type = D3D12DDI_BARRIER_TYPE_GLOBAL;
    Lists.pfnBarrier(List, 0, nullptr);
    Lists.pfnBarrier(List, 1, &Global);
    Good &= LastError == S_OK;
    Lists.pfnBarrier(List, 1, nullptr);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    auto Invalid = Global;
    Invalid.Type = static_cast<D3D12DDI_BARRIER_TYPE>(4);
    Lists.pfnBarrier(List, 1, &Invalid);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Invalid.Type = D3D12DDI_BARRIER_TYPE_RANGED;
    Invalid.RangedBarrier.Range = {4, 4};
    Lists.pfnBarrier(List, 1, &Invalid);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Invalid.RangedBarrier.Range = {0, 4};
    Invalid.RangedBarrier.Flags =
        static_cast<D3D12DDI_RANGED_BARRIER_FLAGS_0094>(8);
    Lists.pfnBarrier(List, 1, &Invalid);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Invalid.Type = D3D12DDI_BARRIER_TYPE_BUFFER;
    Invalid.BufferBarrier.hResource.pDrvPrivate = &Owner;
    Lists.pfnBarrier(List, 1, &Invalid);
    Good &= LastError == E_INVALIDARG;
    Lists.pfnCloseCommandList(List);
    // Bundles may not record barriers.
    D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 Bundles{};
    Good &= feme::probe::fillWarpPrototypeTable(
                D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D, &Bundles, sizeof(Bundles),
                D3D12DDI_COMMAND_LIST_TYPE_BUNDLE) == S_OK &&
            Bundles.pfnBarrier != Lists.pfnBarrier;
    // Reset clears the refusal.
    Lists.pfnResetCommandList(List, &Reset);
    LastError = S_OK;
    Lists.pfnCloseCommandList(List);
    Good &= LastError == S_OK;
  }
  Core.pfnDestroyCommandList(Device, List);
  Core.pfnDestroyCommandRecorder(Device, Recorder);
  Core.pfnDestroyCommandPool(Device, Pool);
  Core.pfnDestroyCommandQueue(Device, Queue);
  Owner.CommandListTables = SavedTables;
  if (!Good)
    std::fprintf(stderr, "refused DDI 0108 list work was not rejected\n");
  return Good;
}

bool testSamplerDescriptors(D3D12DDI_HDEVICE Device,
                            D3D12DDI_HDEVICE OtherDevice,
                            const D3D12DDI_DEVICE_FUNCS_CORE_0109 &Core) {
  D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 HeapArgs{};
  HeapArgs.Type = D3D12DDI_DESCRIPTOR_HEAP_TYPE_SAMPLER;
  HeapArgs.NumDescriptors = 2;
  HeapArgs.NodeMask = 1;
  HeapArgs.Flags = D3D12DDI_DESCRIPTOR_HEAP_FLAG_CPU_VISIBLE;
  Storage CPUStorage(Core.pfnCalcPrivateDescriptorHeapSize(Device, &HeapArgs));
  D3D12DDI_HDESCRIPTORHEAP CPUHeap{CPUStorage.data()};
  if (Core.pfnCreateDescriptorHeap(Device, &HeapArgs, CPUHeap) != S_OK)
    return false;
  HeapArgs.Flags |= D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  Storage GPUStorage(Core.pfnCalcPrivateDescriptorHeapSize(Device, &HeapArgs));
  D3D12DDI_HDESCRIPTORHEAP GPUHeap{GPUStorage.data()};
  if (Core.pfnCreateDescriptorHeap(Device, &HeapArgs, GPUHeap) != S_OK) {
    Core.pfnDestroyDescriptorHeap(Device, CPUHeap);
    return false;
  }
  auto CPU = Core.pfnGetCPUDescriptorHandleForHeapStart(Device, CPUHeap);
  auto GPU = Core.pfnGetCPUDescriptorHandleForHeapStart(Device, GPUHeap);
  UINT Stride = Core.pfnGetDescriptorSizeInBytes(Device, HeapArgs.Type);
  D3D12DDI_SAMPLER_DESC_0096 Desc{};
  Desc.AddressU = Desc.AddressV = Desc.AddressW =
      D3D12DDI_TEXTURE_ADDRESS_MODE_CLAMP;
  Desc.ComparisonFunc = static_cast<D3D12DDI_COMPARISON_FUNC>(0);
  Desc.MaxLOD = std::numeric_limits<float>::max();
  D3D12DDIARG_CREATE_SAMPLER_0096 Args{&Desc};
  LastError = S_OK;
  Core.pfnCreateSampler(Device, &Args, CPU);
  bool Good = LastError == S_OK;
  std::vector<unsigned char> Before(Stride);
  std::memcpy(Before.data(), reinterpret_cast<void *>(CPU.ptr), Stride);
  for (UINT Case = 0; Case < 6; ++Case) {
    auto Invalid = Desc;
    switch (Case) {
    case 0:
      Invalid.Filter = static_cast<D3D12DDI_FILTER>(2);
      break;
    case 1:
      Invalid.AddressU = static_cast<D3D12DDI_TEXTURE_ADDRESS_MODE>(0);
      break;
    case 2:
      Invalid.Filter = D3D12DDI_FILTER_ANISOTROPIC;
      Invalid.MaxAnisotropy = 17;
      break;
    case 3:
      Invalid.MinLOD = 1;
      Invalid.MaxLOD = 0;
      break;
    case 4:
      Invalid.AddressU = D3D12DDI_TEXTURE_ADDRESS_MODE_BORDER;
      Invalid.FloatBorderColor[0] = std::numeric_limits<float>::quiet_NaN();
      break;
    case 5:
      Invalid.Filter = D3D12DDI_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
      Invalid.ComparisonFunc = static_cast<D3D12DDI_COMPARISON_FUNC>(0);
      break;
    }
    Args.pSamplerDesc = &Invalid;
    LastError = S_OK;
    Core.pfnCreateSampler(Device, &Args, CPU);
    Good &= LastError == E_INVALIDARG &&
            std::memcmp(Before.data(), reinterpret_cast<void *>(CPU.ptr),
                        Stride) == 0;
  }
  // Like stock, an anisotropic filter with no anisotropy takes one sample.
  auto NoAnisotropy = Desc;
  NoAnisotropy.Filter = D3D12DDI_FILTER_ANISOTROPIC;
  Args.pSamplerDesc = &NoAnisotropy;
  LastError = S_OK;
  Core.pfnCreateSampler(Device, &Args, CPU);
  Good &= LastError == S_OK;
  Args.pSamplerDesc = &Desc;
  Core.pfnCreateSampler(Device, &Args, CPU);
  LastError = S_OK;
  auto Flagged = Desc;
  Flagged.Flags = static_cast<D3D12DDI_SAMPLER_FLAGS_0096>(4);
  Args.pSamplerDesc = &Flagged;
  LastError = S_OK;
  Core.pfnCreateSampler(Device, &Args, CPU);
  Good &= LastError == E_NOTIMPL;
  Flagged.Flags = D3D12DDI_SAMPLER_FLAG_UINT_BORDER_COLOR |
                  D3D12DDI_SAMPLER_FLAG_NON_NORMALIZED_COORDINATES;
  Flagged.UintBorderColor[0] = 0xffffffffu;
  LastError = S_OK;
  Core.pfnCreateSampler(Device, &Args, CPU);
  Good &= LastError == S_OK &&
          std::memcmp(Before.data(), reinterpret_cast<void *>(CPU.ptr),
                      Stride) != 0;
  Args.pSamplerDesc = &Desc;
  Core.pfnCreateSampler(Device, &Args, CPU);
  Good &= LastError == S_OK &&
          std::memcmp(Before.data(), reinterpret_cast<void *>(CPU.ptr),
                      Stride) == 0;
  Args.pSamplerDesc = &Desc;
  LastError = S_OK;
  Core.pfnCreateSampler(OtherDevice, &Args, CPU);
  Good &= LastError == E_INVALIDARG &&
          std::memcmp(Before.data(), reinterpret_cast<void *>(CPU.ptr),
                      Stride) == 0;
  LastError = S_OK;
  Core.pfnCopyDescriptorsSimple(Device, 1, GPU, CPU, HeapArgs.Type);
  Good &= LastError == S_OK &&
          std::memcmp(Before.data(), reinterpret_cast<void *>(GPU.ptr),
                      Stride) == 0;
  Core.pfnCopyDescriptorsSimple(Device, 1, GPU, CPU,
                                D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  Good &= LastError == E_INVALIDARG &&
          std::memcmp(Before.data(), reinterpret_cast<void *>(GPU.ptr),
                      Stride) == 0;
  HeapArgs.NumDescriptors = 4000;
  LastError = S_OK;
  Good &= Core.pfnCalcPrivateDescriptorHeapSize(Device, &HeapArgs) &&
          LastError == S_OK;
  HeapArgs.NumDescriptors = 4001;
  Good &= !Core.pfnCalcPrivateDescriptorHeapSize(Device, &HeapArgs) &&
          LastError == E_INVALIDARG;
  Core.pfnDestroyDescriptorHeap(Device, GPUHeap);
  Core.pfnDestroyDescriptorHeap(Device, CPUHeap);
  return Good;
}

bool testNormalizedRootLayouts(D3D12DDI_HDEVICE Device,
                               const D3D12DDI_DEVICE_FUNCS_CORE_0109 &Core) {
  D3D12DDI_ROOT_SIGNATURE_0100 Desc{};
  D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 Args{};
  Args.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_2;
  Args.pRootSignature_1_2 = &Desc;
  Args.NodeMask = 1;
  SIZE_T Size = Core.pfnCalcPrivateRootSignatureSize(Device, &Args);
  if (!Size)
    return false;
  Storage Data(Size);
  std::vector<unsigned char> Guard(Size, 0x5a);
  D3D12DDI_HROOTSIGNATURE Root{Data.data()};
  auto Check = [&](HRESULT Expected) {
    std::memcpy(Data.data(), Guard.data(), Size);
    LastError = S_OK;
    SIZE_T ActualSize = Core.pfnCalcPrivateRootSignatureSize(Device, &Args);
    bool Good =
        ActualSize == (Expected == S_OK ? Size : 0) && LastError == Expected;
    HRESULT Created = Core.pfnCreateRootSignature(Device, &Args, Root);
    Good &= Created == Expected;
    if (Created == S_OK)
      Core.pfnDestroyRootSignature(Device, Root);
    else
      Good &= std::memcmp(Data.data(), Guard.data(), Size) == 0;
    return Good;
  };
  Desc.Flags = static_cast<D3D12DDI_ROOT_SIGNATURE_FLAGS>(0x80000000u);
  bool Good = Check(E_INVALIDARG);
  Desc.Flags = static_cast<D3D12DDI_ROOT_SIGNATURE_FLAGS>(0x80);
  Good &= Check(S_OK);
  Desc.Flags = static_cast<D3D12DDI_ROOT_SIGNATURE_FLAGS>(0x81);
  Good &= Check(E_INVALIDARG);
  Desc.Flags = static_cast<D3D12DDI_ROOT_SIGNATURE_FLAGS>(0);
  std::array<D3D12DDI_DESCRIPTOR_RANGE_0013, 2> Ranges{};
  Ranges[0].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV;
  Ranges[0].NumDescriptors = 2;
  Ranges[1].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_UAV;
  Ranges[1].NumDescriptors = 1;
  Ranges[1].OffsetInDescriptorsFromTableStart = 1;
  D3D12DDI_ROOT_PARAMETER_0013 Parameter{};
  Parameter.ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameter.DescriptorTable = {2, Ranges.data()};
  Desc.NumParameters = 1;
  Desc.pRootParameters = &Parameter;
  // Like stock, ranges of different types may alias table offsets.
  Good &= Check(S_OK);
  Ranges[1].OffsetInDescriptorsFromTableStart = 2;
  Good &= Check(S_OK);
  Ranges[1].OffsetInDescriptorsFromTableStart = UINT_MAX;
  Good &= Check(S_OK);
  Ranges[1].OffsetInDescriptorsFromTableStart = 0;
  Ranges[1].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV;
  Ranges[1].BaseShaderRegister = 4;
  Good &= Check(S_OK);
  Ranges[0].NumDescriptors = UINT_MAX;
  Ranges[1].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_UAV;
  Good &= Check(S_OK);
  Ranges[0].NumDescriptors = 2;
  Ranges[1].OffsetInDescriptorsFromTableStart = UINT_MAX;
  Good &= Check(S_OK);
  return Good;
}

bool testStaticSamplers(D3D12DDI_HDEVICE Device,
                        const D3D12DDI_DEVICE_FUNCS_CORE_0109 &Core) {
  std::array<D3D12DDI_STATIC_SAMPLER_0100, 2> Samplers{};
  for (UINT I = 0; I < Samplers.size(); ++I) {
    auto &Sampler = Samplers[I];
    Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
        D3D12DDI_TEXTURE_ADDRESS_MODE_CLAMP;
    Sampler.ComparisonFunc = D3D12DDI_COMPARISON_FUNC_NEVER;
    Sampler.MaxLOD = std::numeric_limits<float>::max();
    Sampler.ShaderRegister = 3 + I;
    Sampler.RegisterSpace = 7;
  }
  D3D12DDI_ROOT_SIGNATURE_0100 Desc{};
  Desc.NumStaticSamplers = 2;
  Desc.pStaticSamplers = Samplers.data();
  D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 Args{};
  Args.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_2;
  Args.pRootSignature_1_2 = &Desc;
  Args.NodeMask = 1;
  SIZE_T Size = Core.pfnCalcPrivateRootSignatureSize(Device, &Args);
  if (!Size)
    return false;
  Storage Data(Size);
  D3D12DDI_HROOTSIGNATURE Root{Data.data()};
  if (Core.pfnCreateRootSignature(Device, &Args, Root) != S_OK)
    return false;
  Core.pfnDestroyRootSignature(Device, Root);
  Desc.pStaticSamplers = nullptr;
  LastError = S_OK;
  bool Good = !Core.pfnCalcPrivateRootSignatureSize(Device, &Args) &&
              LastError == E_INVALIDARG;
  Desc.pStaticSamplers = Samplers.data();
  Samplers[1].ShaderRegister = Samplers[0].ShaderRegister;
  LastError = S_OK;
  Good &= !Core.pfnCalcPrivateRootSignatureSize(Device, &Args) &&
          LastError == E_INVALIDARG;
  Samplers[0].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_VERTEX;
  Samplers[1].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_PIXEL;
  LastError = S_OK;
  Good &=
      Core.pfnCalcPrivateRootSignatureSize(Device, &Args) && LastError == S_OK;
  Desc.NumStaticSamplers = 1;
  Samplers[0].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_ALL;
  D3D12DDI_DESCRIPTOR_RANGE_0013 Range{};
  Range.RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SAMPLER;
  Range.NumDescriptors = 1;
  Range.BaseShaderRegister = 3;
  Range.RegisterSpace = 7;
  D3D12DDI_ROOT_PARAMETER_0013 Parameter{};
  Parameter.ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameter.DescriptorTable = {1, &Range};
  Desc.NumParameters = 1;
  Desc.pRootParameters = &Parameter;
  LastError = S_OK;
  Good &= !Core.pfnCalcPrivateRootSignatureSize(Device, &Args) &&
          LastError == E_INVALIDARG;
  Desc.NumStaticSamplers = 0;
  Range.Flags = D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DATA_VOLATILE;
  LastError = S_OK;
  Good &= !Core.pfnCalcPrivateRootSignatureSize(Device, &Args) &&
          LastError == E_INVALIDARG;
  Desc.NumParameters = 0;
  Desc.NumStaticSamplers = 1;
  Samplers[0].BorderColor = static_cast<D3D12DDI_STATIC_BORDER_COLOR>(
      D3D12DDI_STATIC_BORDER_COLOR_OPAQUE_WHITE_UINT + 1);
  LastError = S_OK;
  Good &= !Core.pfnCalcPrivateRootSignatureSize(Device, &Args) &&
          LastError == E_NOTIMPL;
  Desc.NumStaticSamplers = 0;
  Desc.NumParameters = 1;
  Range.Flags = D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_NONE;
  std::array<D3D12DDI_DESCRIPTOR_RANGE_0013, 2> Mixed{Range, Range};
  Mixed[1].RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV;
  Parameter.DescriptorTable = {2, Mixed.data()};
  LastError = S_OK;
  Good &= !Core.pfnCalcPrivateRootSignatureSize(Device, &Args) &&
          LastError == E_INVALIDARG;
  std::vector<D3D12DDI_STATIC_SAMPLER_0100> Full(2033);
  for (UINT I = 0; I < Full.size(); ++I) {
    Full[I] = Samplers[1];
    Full[I].ShaderRegister = I;
    Full[I].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_ALL;
  }
  Desc.NumParameters = 0;
  Desc.NumStaticSamplers = 2032;
  Desc.pStaticSamplers = Full.data();
  LastError = S_OK;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &Args) == Size &&
          LastError == S_OK;
  HRESULT Created = Core.pfnCreateRootSignature(Device, &Args, Root);
  Good &= Created == S_OK;
  if (Created == S_OK)
    Core.pfnDestroyRootSignature(Device, Root);
  std::vector<unsigned char> Guard(Size, 0x5a);
  std::memcpy(Data.data(), Guard.data(), Size);
  ++Desc.NumStaticSamplers;
  LastError = S_OK;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &Args) == Size &&
          LastError == S_OK;
  Created = Core.pfnCreateRootSignature(Device, &Args, Root);
  Good &= Created == S_OK;
  if (Created == S_OK)
    Core.pfnDestroyRootSignature(Device, Root);
  std::memcpy(Data.data(), Guard.data(), Size);
  Full.back().ShaderRegister = Full[0].ShaderRegister;
  LastError = S_OK;
  Good &= !Core.pfnCalcPrivateRootSignatureSize(Device, &Args) &&
          LastError == E_INVALIDARG &&
          Core.pfnCreateRootSignature(Device, &Args, Root) == E_INVALIDARG &&
          std::memcmp(Data.data(), Guard.data(), Size) == 0;
  Full.back().ShaderRegister = static_cast<UINT>(Full.size() - 1);
  for (UINT I = 0; I < Full.size(); ++I)
    Full[I].MipLODBias = static_cast<float>(I) / 128.0f;
  LastError = S_OK;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &Args) == Size &&
          LastError == S_OK &&
          Core.pfnCreateRootSignature(Device, &Args, Root) == E_OUTOFMEMORY &&
          std::memcmp(Data.data(), Guard.data(), Size) == 0;
  Full.back().MipLODBias = Full.front().MipLODBias;
  Created = Core.pfnCreateRootSignature(Device, &Args, Root);
  Good &= Created == S_OK;
  if (Created == S_OK)
    Core.pfnDestroyRootSignature(Device, Root);
  return Good;
}

template <typename Create, typename Destroy>
bool testObjectMemoryAdmission(SIZE_T Size, UINT64 MinimumCharge,
                               Create CreateObject, Destroy DestroyObject) {
  UINT64 Limit = 0, Before = 0, Charged = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  if (!Size)
    return false;
  Storage Data(Size), Other(Size);
  if (CreateObject(Data.data()) != S_OK)
    return false;
  bool Good = feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
              Charged >= Before + MinimumCharge;
  UINT64 Required = Charged - Before;
  DestroyObject(Data.data());
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == Before;
  if (!Good || Required > Limit - Before)
    return false;
  for (UINT64 Available :
       {UINT64(Size - 1), UINT64(Size), Required - 1, Required}) {
    feme::probe::WarpMemoryReservation Pending;
    if (Limit - Before > Available &&
        Pending.reserve(Limit - Before - Available) != S_OK)
      return false;
    std::memset(Data.data(), 0x5a, Size);
    LastError = S_OK;
    HRESULT Created = CreateObject(Data.data());
    if (Available == Required) {
      Good &= Created == S_OK &&
              feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
              Charged == Limit;
      std::memset(Other.data(), 0x5a, Size);
      HRESULT SecondCreated = CreateObject(Other.data());
      Good &= SecondCreated == E_OUTOFMEMORY;
      for (SIZE_T I = 0; I < Size; ++I)
        Good &= static_cast<unsigned char *>(Other.data())[I] == 0x5a;
      if (SecondCreated == S_OK)
        DestroyObject(Other.data());
    } else {
      Good &= Created == E_OUTOFMEMORY;
      for (SIZE_T I = 0; I < Size; ++I)
        Good &= static_cast<unsigned char *>(Data.data())[I] == 0x5a;
    }
    if (Created == S_OK)
      DestroyObject(Data.data());
    Good &= LastError == S_OK &&
            feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Limit - Available;
  }
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == Before;
  return Good;
}

bool testCompilerMemoryAdmission(const std::vector<std::uint32_t> &Tokens) {
  bool Compute = (Tokens[0] >> 16) == 5;
  UINT64 Limit = 0, Before = 0, WithShader = 0, WithOne = 0, WithTwo = 0,
         WithoutShader = 0, Charged = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  struct MemoryTrace {
    FeMeWarpMemoryCallbacks Base =
        feme::probe::getWarpCompilerMemoryCallbacks();
    std::vector<UINT64> Starts;
    bool Good = true;
  } Trace;
  FeMeWarpMemoryCallbacks Memory;
  Memory.Context = &Trace;
  Memory.Reserve = [](void *Context, std::uint64_t Bytes, void **Token) {
    auto &Trace = *static_cast<MemoryTrace *>(Context);
    UINT64 Limit = 0, Charged = 0;
    Trace.Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK;
    Trace.Starts.push_back(Charged);
    return Trace.Base.Reserve(Trace.Base.Context, Bytes, Token);
  };
  Memory.Release = [](void *Context, void *Token) {
    auto &Trace = *static_cast<MemoryTrace *>(Context);
    Trace.Base.Release(Trace.Base.Context, Token);
  };
  FeMeWarpCompiledShaderInfo Info;
  Info.Memory = &Memory;
  void *Raw = nullptr;
  auto Compile = ((Tokens[0] >> 4) & 0xf) == 6 ? FeMeWarpCompileDXILProgram
                                               : FeMeWarpCompileRawDXBC;
  HRESULT Result = Compile(
      Tokens.data(), static_cast<std::uint32_t>(Tokens.size()), &Raw, &Info);
  std::unique_ptr<void, decltype(&FeMeWarpDestroyCompiledShader)> Shader(
      Raw, FeMeWarpDestroyCompiledShader);
  if (Result != S_OK || !Shader)
    return false;
  bool Good = !Info.Memory && Trace.Good && Trace.Starts.size() >= 7 &&
              feme::probe::getWarpMemoryBudget(Limit, WithShader) == S_OK &&
              WithShader > Trace.Starts.back() &&
              std::is_sorted(Trace.Starts.begin(), Trace.Starts.end()) &&
              Trace.Starts.front() == Before;
  if (!Good)
    return false;
  UINT64 Required = WithShader - Before;
  auto Starts = Trace.Starts;
  UINT64 ShaderWrapperCharge = Starts[2] - Starts[1];
  for (std::size_t Index = 3; Index <= Starts.size(); ++Index) {
    bool Success = Index == Starts.size();
    UINT64 Available =
        Success
            ? Required
            : (Index + 1 == Starts.size() ? WithShader : Starts[Index + 1]) -
                  Before - 1;
    if (Available >= Limit - WithShader)
      return false;
    feme::probe::WarpMemoryReservation Pending;
    if (Pending.reserve(Limit - WithShader - Available) != S_OK)
      return false;
    Trace.Starts.clear();
    FeMeWarpCompiledShaderInfo CandidateInfo;
    CandidateInfo.Memory = &Memory;
    void *CandidateRaw = nullptr;
    Result = Compile(Tokens.data(), static_cast<std::uint32_t>(Tokens.size()),
                     &CandidateRaw, &CandidateInfo);
    std::unique_ptr<void, decltype(&FeMeWarpDestroyCompiledShader)> Candidate(
        CandidateRaw, FeMeWarpDestroyCompiledShader);
    Good &= Result == (Success ? S_OK : E_OUTOFMEMORY) &&
            static_cast<bool>(Candidate) == Success && Trace.Good &&
            Trace.Starts.size() == (Success ? Starts.size() : Index + 1) &&
            feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == (Success ? Limit : Limit - Available);
    Candidate.reset();
    Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Limit - Available;
  }
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == WithShader;
  auto DestroyPipeline =
      Compute ? FeMeWarpDestroyComputePipeline : FeMeWarpDestroyVertexPipeline;
  using PipelineHandle = std::unique_ptr<void, decltype(DestroyPipeline)>;
  PipelineHandle First(nullptr, DestroyPipeline),
      Second(nullptr, DestroyPipeline), Retained(nullptr, DestroyPipeline);
  auto CreatePipeline = [&](void *Input, PipelineHandle &Output) {
    void *Object = nullptr;
    FeMeWarpVertexPipelineDesc Desc;
    HRESULT Created = Compute
                          ? FeMeWarpCreateComputePipeline(Input, &Object)
                          : FeMeWarpCreateVertexPipeline(Input, &Desc, &Object);
    Output.reset(Object);
    return Created;
  };
  if (CreatePipeline(Shader.get(), First) != S_OK || !First)
    return false;
  Good &= feme::probe::getWarpMemoryBudget(Limit, WithOne) == S_OK;
  if (CreatePipeline(Shader.get(), Second) != S_OK || !Second)
    return false;
  Good &= feme::probe::getWarpMemoryBudget(Limit, WithTwo) == S_OK &&
          WithOne > WithShader && WithTwo - WithOne == WithOne - WithShader;
  UINT64 PipelineCharge = WithTwo - WithOne;
  for (UINT64 Available : {PipelineCharge - 1, PipelineCharge}) {
    feme::probe::WarpMemoryReservation Pending;
    if (Limit - WithTwo < Available ||
        (Limit - WithTwo > Available &&
         Pending.reserve(Limit - WithTwo - Available) != S_OK))
      return false;
    PipelineHandle Candidate(nullptr, DestroyPipeline);
    HRESULT Created = CreatePipeline(Shader.get(), Candidate);
    bool Success = Available == PipelineCharge;
    Good &= Created == (Success ? S_OK : E_OUTOFMEMORY) &&
            static_cast<bool>(Candidate) == Success &&
            feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == (Success ? Limit : Limit - Available);
    Candidate.reset();
    Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Limit - Available;
  }
  Shader.reset();
  Good &= feme::probe::getWarpMemoryBudget(Limit, WithoutShader) == S_OK &&
          WithoutShader == WithTwo - ShaderWrapperCharge &&
          WithoutShader > Before + 2 * PipelineCharge;
  First.reset();
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == WithoutShader - PipelineCharge;
  if (!Good)
    return false;
  if (Compute) {
    feme::probe::WarpMemoryReservation Pending;
    if (Limit > Charged && Pending.reserve(Limit - Charged) != S_OK)
      return false;
    Raw = nullptr;
    Result = FeMeWarpRetainComputePipeline(Second.get(), &Raw);
    Retained.reset(Raw);
    Good &= Result == S_OK && Retained &&
            feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Limit;
    PipelineHandle Denied(nullptr, DestroyPipeline);
    Good &= CreatePipeline(Retained.get(), Denied) == E_OUTOFMEMORY && !Denied;
    Second.reset();
    Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Limit;
  }
  Second.reset();
  Retained.reset();
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == Before;
  std::puts(Good ? "compiler shared storage admission PASS"
                 : "compiler shared storage admission FAIL");
  return Good;
}

bool testRootMemoryAdmission(D3D12DDI_HDEVICE Device,
                             const D3D12DDI_DEVICE_FUNCS_CORE_0109 &Core) {
  D3D12DDI_ROOT_SIGNATURE_0100 Desc{};
  D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 Args{};
  Args.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_2;
  Args.pRootSignature_1_2 = &Desc;
  Args.NodeMask = 1;
  SIZE_T Size = Core.pfnCalcPrivateRootSignatureSize(Device, &Args);
  bool Good = testObjectMemoryAdmission(
      Size, Size,
      [&](void *Data) {
        return Core.pfnCreateRootSignature(Device, &Args, {Data});
      },
      [&](void *Data) { Core.pfnDestroyRootSignature(Device, {Data}); });
  std::puts(Good ? "root signature memory admission PASS"
                 : "root signature memory admission FAIL");
  return Good;
}

bool testCommandMemoryAdmission(D3D12DDI_HDEVICE Device,
                                const D3D12DDI_DEVICE_FUNCS_CORE_0109 &Core) {
  FeMeWarpBindingStorage<UINT> Rows;
  if (!Rows.allocate(3))
    return false;
  for (UINT I = 0; I < 3; ++I)
    Rows[I] = I + 7;
  auto *OriginalRows = Rows.data();
  UINT AdmissionCalls = 0;
  bool BeforeAllocation = true;
  auto AdmitRows = [&](std::size_t Bytes, bool Accept) {
    ++AdmissionCalls;
    BeforeAllocation &= Rows.data() == OriginalRows && Rows.size() == 3 &&
                        Bytes == 6 * sizeof(UINT);
    return Accept;
  };
  bool Good =
      !Rows.grow(3, [&](std::size_t Bytes) { return AdmitRows(Bytes, false); });
  Good &= Rows.data() == OriginalRows && Rows.size() == 3 && Rows[2] == 9;
  Good &=
      Rows.grow(3, [&](std::size_t Bytes) { return AdmitRows(Bytes, true); });
  Good &= BeforeAllocation && AdmissionCalls == 2 && Rows.size() == 6 &&
          Rows[0] == 7 && Rows[1] == 8 && Rows[2] == 9;
  D3D12DDIARG_CREATE_COMMAND_POOL_0040 PoolArgs{};
  SIZE_T PoolSize = Core.pfnCalcPrivateCommandPoolSize(Device, &PoolArgs);
  auto CreatePool = [&](void *Data) {
    return Core.pfnCreateCommandPool(Device, &PoolArgs, {Data});
  };
  auto DestroyPool = [&](void *Data) {
    Core.pfnDestroyCommandPool(Device, {Data});
  };
  Good &= testObjectMemoryAdmission(PoolSize, PoolSize + 1, CreatePool,
                                    DestroyPool);
  D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 RecorderArgs{};
  RecorderArgs.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_3D |
                            D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE |
                            D3D12DDI_COMMAND_QUEUE_FLAG_COPY;
  SIZE_T RecorderSize =
      Core.pfnCalcPrivateCommandRecorderSize(Device, &RecorderArgs);
  auto CreateRecorder = [&](void *Data) {
    return Core.pfnCreateCommandRecorder(Device, &RecorderArgs, {Data});
  };
  auto DestroyRecorder = [&](void *Data) {
    Core.pfnDestroyCommandRecorder(Device, {Data});
  };
  Good &= testObjectMemoryAdmission(RecorderSize, RecorderSize, CreateRecorder,
                                    DestroyRecorder);
  D3D12DDIARG_CREATE_COMMAND_LIST_0040 ListArgs{};
  ListArgs.NodeMask = 1;
  ListArgs.QueueFlags = RecorderArgs.QueueFlags;
  SIZE_T ListSize = Core.pfnCalcPrivateCommandListSize(Device, &ListArgs);
  auto CreateList = [&](void *Data) {
    return Core.pfnCreateCommandList(Device, &ListArgs, {Data},
                                     {Device.pDrvPrivate});
  };
  auto DestroyList = [&](void *Data) {
    Core.pfnDestroyCommandList(Device, {Data});
  };
  Good &=
      testObjectMemoryAdmission(ListSize, ListSize, CreateList, DestroyList);
  if (!Good)
    return false;

  UINT64 Limit = 0, Before = 0, Charged = 0, WithPool = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  Storage PoolData(PoolSize), RecorderData(RecorderSize), ListData(ListSize);
  if (CreatePool(PoolData.data()) != S_OK)
    return false;
  if (CreateRecorder(RecorderData.data()) != S_OK) {
    DestroyPool(PoolData.data());
    return false;
  }
  if (CreateList(ListData.data()) != S_OK) {
    DestroyRecorder(RecorderData.data());
    DestroyPool(PoolData.data());
    return false;
  }
  Core.pfnCommandRecorderSetCommandPoolAsTarget(Device, {RecorderData.data()},
                                                {PoolData.data()});
  D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 Lists{};
  if (feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D,
                                          &Lists, sizeof(Lists), 0) != S_OK) {
    DestroyList(ListData.data());
    DestroyRecorder(RecorderData.data());
    DestroyPool(PoolData.data());
    return false;
  }
  D3D12DDIARG_RESETCOMMANDLIST_0040 Reset{};
  Reset.hDrvCommandRecorder = {RecorderData.data()};
  Lists.pfnResetCommandList({ListData.data()}, &Reset);
  UINT64 OpenBytes = 0, QueueBytes = 0;
  Good &= feme::probe::getWarpMemoryBudget(Limit, OpenBytes) == S_OK;
  {
    feme::probe::WarpMemoryReservation Pending;
    Good &= Pending.reserve(Limit - OpenBytes) == S_OK;
    LastRecordingError = S_OK;
    RecordingErrorCalls = 0;
    Lists.pfnCloseCommandList({ListData.data()});
    Good &= LastRecordingError == E_OUTOFMEMORY && RecordingErrorCalls == 1 &&
            LastError == S_OK &&
            feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Limit;
  }
  DestroyList(ListData.data());
  Core.pfnResetCommandPool(Device, {PoolData.data()});
  Core.pfnCommandRecorderSetCommandPoolAsTarget(Device, {RecorderData.data()},
                                                {PoolData.data()});
  if (CreateList(ListData.data()) != S_OK)
    return false;
  LastRecordingError = S_OK;
  RecordingErrorCalls = 0;
  Lists.pfnResetCommandList({ListData.data()}, &Reset);
  D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 Queues{};
  if (feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D,
                                          &Queues, sizeof(Queues), 0) != S_OK)
    return false;
  D3D12DDIARG_CREATECOMMANDQUEUE_0050 QueueArgs{};
  QueueArgs.NodeMask = 1;
  QueueArgs.QueueFlags = ListArgs.QueueFlags;
  Storage QueueData(Core.pfnCalcPrivateCommandQueueSize(Device, &QueueArgs));
  auto CreateQueue = [&] {
    NextFence = 0;
    return Core.pfnCreateCommandQueue(Device, &QueueArgs, {QueueData.data()},
                                      {Device.pDrvPrivate});
  };
  Good &= feme::probe::getWarpMemoryBudget(Limit, OpenBytes) == S_OK;
  if (CreateQueue() != S_OK)
    return false;
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged > OpenBytes;
  QueueBytes = Charged - OpenBytes;
  Core.pfnDestroyCommandQueue(Device, {QueueData.data()});
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == OpenBytes;
  Lists.pfnCloseCommandList({ListData.data()});
  Good &= feme::probe::getWarpMemoryBudget(Limit, WithPool) == S_OK &&
          WithPool > Before + PoolSize + RecorderSize + ListSize &&
          LastRecordingError == S_OK && !RecordingErrorCalls;
  {
    feme::probe::WarpMemoryReservation Pending;
    Good &= Pending.reserve(Limit - WithPool - QueueBytes) == S_OK;
    HRESULT Created = CreateQueue();
    Good &= Created == E_OUTOFMEMORY;
    if (SUCCEEDED(Created))
      Core.pfnDestroyCommandQueue(Device, {QueueData.data()});
    Good &= !LiveContexts && !LiveFences && LastError == S_OK &&
            feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Limit - QueueBytes;
  }
  if (CreateQueue() != S_OK)
    return false;
  ReadyWaitRegistered = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!ReadyWaitRegistered) {
    Core.pfnDestroyCommandQueue(Device, {QueueData.data()});
    return false;
  }
  HeldReadyFence = 1;
  UINT64 BeforeExecute = 0, Retained = 0;
  Good &= feme::probe::getWarpMemoryBudget(Limit, BeforeExecute) == S_OK;
  // Defensive DDI coverage; public replay waits for previous completion.
  D3D12DDI_HCOMMANDLIST Repeated[] = {
      {ListData.data()}, {ListData.data()}, {ListData.data()}};
  Queues.pfnExecuteCommandLists({QueueData.data()}, 3, Repeated);
  Queues.pfnExecuteCommandLists({QueueData.data()}, 1, Repeated);
  Good &= WaitForSingleObject(ReadyWaitRegistered, 10000) == WAIT_OBJECT_0 &&
          feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == BeforeExecute;
  Lists.pfnResetCommandList({ListData.data()}, &Reset);
  Lists.pfnCloseCommandList({ListData.data()});
  Good &= feme::probe::getWarpMemoryBudget(Limit, Retained) == S_OK &&
          Retained > BeforeExecute;
  Queues.pfnExecuteCommandLists({QueueData.data()}, 1, Repeated);
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == Retained;
  Lists.pfnResetCommandList({ListData.data()}, &Reset);
  Lists.pfnCloseCommandList({ListData.data()});
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged > Retained;
  HeldReadyFence = 0;
  if (HANDLE Event = HeldReadyEvent.load())
    Good &= SetEvent(Event) != FALSE;
  Core.pfnDestroyCommandQueue(Device, {QueueData.data()});
  HeldReadyEvent = nullptr;
  Good &= CloseHandle(ReadyWaitRegistered) != FALSE;
  ReadyWaitRegistered = nullptr;
  Good &= FenceValues[0] == 10 && FenceValues[1] == 10 && !LiveContexts &&
          !LiveFences && LastError == S_OK && LastRecordingError == S_OK &&
          !RecordingErrorCalls &&
          feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == WithPool;
  std::puts(
      Good ? "immutable recording ownership and submission admission PASS"
           : "immutable recording ownership and submission admission FAIL");
  DestroyPool(PoolData.data());
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == WithPool - PoolSize;
  DestroyRecorder(RecorderData.data());
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == WithPool - PoolSize - RecorderSize;
  DestroyList(ListData.data());
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == Before && LastError == S_OK;
  std::puts(Good ? "command metadata and retained epoch admission PASS"
                 : "command metadata and retained epoch admission FAIL");
  if (!Good)
    return false;

  if (CreatePool(PoolData.data()) != S_OK)
    return false;
  if (CreateRecorder(RecorderData.data()) != S_OK) {
    DestroyPool(PoolData.data());
    return false;
  }
  if (CreateList(ListData.data()) != S_OK) {
    DestroyRecorder(RecorderData.data());
    DestroyPool(PoolData.data());
    return false;
  }
  Core.pfnCommandRecorderSetCommandPoolAsTarget(Device, {RecorderData.data()},
                                                {PoolData.data()});
  Lists.pfnResetCommandList({ListData.data()}, &Reset);
  D3D12DDIARG_CREATE_QUERY_HEAP_0001 QueryArgs{};
  QueryArgs.Type = D3D12DDI_QUERY_HEAP_TYPE_TIMESTAMP;
  QueryArgs.Count = 1;
  QueryArgs.NodeMask = 1;
  Storage QueryStorage(Core.pfnCalcPrivateQueryHeapSize(Device, &QueryArgs));
  D3D12DDI_HQUERYHEAP Query{QueryStorage.data()};
  bool QueryLive = Core.pfnCreateQueryHeap(Device, &QueryArgs, Query) == S_OK;
  QueryArgs.Type = D3D12DDI_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
  Storage IntervalStorage(Core.pfnCalcPrivateQueryHeapSize(Device, &QueryArgs));
  D3D12DDI_HQUERYHEAP Interval{IntervalStorage.data()};
  bool IntervalLive =
      Core.pfnCreateQueryHeap(Device, &QueryArgs, Interval) == S_OK;
  if (QueryLive && IntervalLive) {
    UINT64 WithMetadata = 0, WithCommand = 0;
    Good &= feme::probe::getWarpMemoryBudget(Limit, WithMetadata) == S_OK;
    Lists.pfnEndQuery({ListData.data()}, Query, D3D12DDI_QUERY_TYPE_TIMESTAMP,
                      0);
    Good &= feme::probe::getWarpMemoryBudget(Limit, WithCommand) == S_OK &&
            WithCommand > WithMetadata && LastError == S_OK;
    Lists.pfnCloseCommandList({ListData.data()});
    Lists.pfnResetCommandList({ListData.data()}, &Reset);
    Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == WithMetadata;
    if (Good) {
      UINT64 Required = WithCommand - WithMetadata;
      for (UINT Mode : {0u, 1u, 2u, 3u, 4u}) {
        bool Exact = Mode != 0 && Mode != 4, IsInterval = Mode == 2;
        bool IsBarrier = Mode >= 3;
        auto Selected = IsInterval ? Interval : Query;
        auto Type = IsInterval ? D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS
                               : D3D12DDI_QUERY_TYPE_TIMESTAMP;
        D3D12DDIARG_RESOURCE_BARRIER_0022 Barrier{};
        Barrier.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_UAV;
        auto RecordOne = [&] {
          if (IsBarrier)
            Lists.pfnResourceBarrier({ListData.data()}, 1, &Barrier);
          else
            Lists.pfnEndQuery({ListData.data()}, Selected, Type, 0);
        };
        UINT64 Available = Required - (Exact ? 0 : 1);
        {
          feme::probe::WarpMemoryReservation Pending;
          Good &= Pending.reserve(Limit - WithMetadata - Available) == S_OK;
          LastError = LastRecordingError = S_OK;
          RecordingErrorCalls = 0;
          if (IsInterval)
            Lists.pfnBeginQuery({ListData.data()}, Selected, Type, 0);
          else
            RecordOne();
          Good &= LastError == S_OK &&
                  LastRecordingError == (Exact ? S_OK : E_OUTOFMEMORY) &&
                  RecordingErrorCalls == (Exact ? 0u : 1u) &&
                  feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
                  Charged == (Exact ? Limit : Limit - Available);
          if (Exact)
            RecordOne();
          RecordOne();
          Good &= LastError == S_OK && LastRecordingError == E_OUTOFMEMORY &&
                  RecordingErrorCalls == 1 &&
                  feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
                  Charged == (Exact ? Limit : Limit - Available);
          Lists.pfnCloseCommandList({ListData.data()});
        }
        Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
                Charged == (Exact ? WithCommand : WithMetadata);
        Lists.pfnResetCommandList({ListData.data()}, &Reset);
        Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
                Charged == WithMetadata;
      }
    }
    if (Good) {
      D3D12DDI_DESCRIPTOR_RANGE_0013 Range{};
      Range.NumDescriptors = 1;
      D3D12DDI_ROOT_PARAMETER_0013 Parameter{};
      Parameter.ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      Parameter.DescriptorTable = {1, &Range};
      D3D12DDI_STATIC_SAMPLER_0100 Sampler{};
      Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
          D3D12DDI_TEXTURE_ADDRESS_MODE_CLAMP;
      Sampler.ComparisonFunc = D3D12DDI_COMPARISON_FUNC_NEVER;
      Sampler.MaxLOD = std::numeric_limits<float>::max();
      D3D12DDI_ROOT_SIGNATURE_0100 Desc{};
      Desc.NumParameters = Desc.NumStaticSamplers = 1;
      Desc.pRootParameters = &Parameter;
      Desc.pStaticSamplers = &Sampler;
      D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 Args{};
      Args.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_2;
      Args.pRootSignature_1_2 = &Desc;
      Args.NodeMask = 1;
      SIZE_T Size = Core.pfnCalcPrivateRootSignatureSize(Device, &Args);
      Storage FirstData(Size), SecondData(Size);
      D3D12DDI_HROOTSIGNATURE First{FirstData.data()},
          Second{SecondData.data()};
      bool FirstLive =
          Core.pfnCreateRootSignature(Device, &Args, First) == S_OK;
      bool SecondLive =
          Core.pfnCreateRootSignature(Device, &Args, Second) == S_OK;
      Good &= FirstLive && SecondLive;
      if (Good) {
        UINT64 WithRoots = 0, WithSnapshot = 0;
        Good &= feme::probe::getWarpMemoryBudget(Limit, WithRoots) == S_OK;
        Lists.pfnSetComputeRootSignature({ListData.data()}, First);
        Good &= feme::probe::getWarpMemoryBudget(Limit, WithSnapshot) == S_OK &&
                WithSnapshot > WithRoots;
        Lists.pfnSetComputeRootSignature({ListData.data()}, {});
        Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
                Charged == WithRoots;
        if (Good) {
          UINT64 Required = WithSnapshot - WithRoots;
          for (bool Exact : {false, true}) {
            UINT64 Available = Required - (Exact ? 0 : 1);
            {
              feme::probe::WarpMemoryReservation Pending;
              Good &= Pending.reserve(Limit - WithRoots - Available) == S_OK;
              LastError = LastRecordingError = S_OK;
              RecordingErrorCalls = 0;
              Lists.pfnSetComputeRootSignature({ListData.data()}, First);
              Good &=
                  LastError == S_OK &&
                  LastRecordingError == (Exact ? S_OK : E_OUTOFMEMORY) &&
                  feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
                  Charged == (Exact ? Limit : Limit - Available);
              Lists.pfnSetComputeRootSignature({ListData.data()}, Second);
              Good &=
                  LastError == S_OK && LastRecordingError == E_OUTOFMEMORY &&
                  RecordingErrorCalls == 1 &&
                  feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
                  Charged == (Exact ? Limit : Limit - Available);
              Lists.pfnCloseCommandList({ListData.data()});
            }
            Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
                    Charged == (Exact ? WithSnapshot : WithRoots);
            Lists.pfnResetCommandList({ListData.data()}, &Reset);
            Lists.pfnSetComputeRootSignature({ListData.data()}, First);
            Lists.pfnSetComputeRootSignature({ListData.data()}, {});
            Good &= LastError == S_OK &&
                    feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
                    Charged == WithRoots;
          }
        }
      }
      if (SecondLive)
        Core.pfnDestroyRootSignature(Device, Second);
      if (FirstLive)
        Core.pfnDestroyRootSignature(Device, First);
    }
  } else
    Good = false;
  if (IntervalLive)
    Core.pfnDestroyQueryHeap(Device, Interval);
  if (QueryLive)
    Core.pfnDestroyQueryHeap(Device, Query);
  DestroyList(ListData.data());
  DestroyRecorder(RecorderData.data());
  DestroyPool(PoolData.data());
  LastRecordingError = S_OK;
  RecordingErrorCalls = 0;
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == Before && LastError == S_OK;
  std::puts(Good ? "command node admission and local recording error PASS"
                 : "command node admission and local recording error FAIL");
  return Good;
}

bool testQueueSignatureMemoryAdmission(
    D3D12DDI_HDEVICE Device, const D3D12DDI_DEVICE_FUNCS_CORE_0109 &Core) {
  D3D12DDI_INDIRECT_ARGUMENT_DESC Argument{};
  Argument.Type = D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH;
  D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 SignatureArgs{};
  SignatureArgs.NodeMask = 1;
  SignatureArgs.ByteStride = 3 * sizeof(UINT);
  SignatureArgs.NumArgumentDescs = 1;
  SignatureArgs.pArgumentDescs = &Argument;
  SIZE_T SignatureSize =
      Core.pfnCalcPrivateCommandSignatureSize(Device, &SignatureArgs);
  bool Good = testObjectMemoryAdmission(
      SignatureSize, SignatureSize,
      [&](void *Data) {
        return Core.pfnCreateCommandSignature(Device, &SignatureArgs, {Data});
      },
      [&](void *Data) { Core.pfnDestroyCommandSignature(Device, {Data}); });
  if (LiveContexts || LiveFences || FenceCreationResult != S_OK ||
      ContextCreationResult != S_OK)
    return false;
  D3D12DDIARG_CREATECOMMANDQUEUE_0050 QueueArgs{};
  QueueArgs.NodeMask = 1;
  QueueArgs.QueueFlags =
      D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE | D3D12DDI_COMMAND_QUEUE_FLAG_COPY;
  SIZE_T QueueSize = Core.pfnCalcPrivateCommandQueueSize(Device, &QueueArgs);
  auto CreateQueue = [&](void *Data) {
    if (!LiveContexts)
      NextFence = 0;
    return Core.pfnCreateCommandQueue(Device, &QueueArgs, {Data},
                                      {Device.pDrvPrivate});
  };
  auto DestroyQueue = [&](void *Data) {
    Core.pfnDestroyCommandQueue(Device, {Data});
  };
  UINT64 Limit = 0, Before = 0, Charged = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  Storage QueueData(QueueSize);
  FenceCreationResult = E_OUTOFMEMORY;
  LastError = S_OK;
  HRESULT Created = CreateQueue(QueueData.data());
  FenceCreationResult = S_OK;
  Good &= Created == E_OUTOFMEMORY && LastError == S_OK;
  if (Created == S_OK)
    DestroyQueue(QueueData.data());
  Good &= !LiveContexts && !LiveFences &&
          feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == Before;
  SIZE_T StackSize = 0;
  HANDLE Probe =
      CreateThread(nullptr, 0, measureThreadStack, &StackSize, 0, nullptr);
  if (!Probe)
    return false;
  DWORD ProbeResult = 1;
  Good &= WaitForSingleObject(Probe, INFINITE) == WAIT_OBJECT_0 &&
          GetExitCodeThread(Probe, &ProbeResult) && ProbeResult == 0;
  Good &= CloseHandle(Probe) && StackSize;
  if (!Good)
    return false;
  Good &= testObjectMemoryAdmission(QueueSize, QueueSize + StackSize,
                                    CreateQueue, DestroyQueue);
  Good &= !LiveContexts && !LiveFences;
  std::puts(Good ? "queue signature memory admission PASS"
                 : "queue signature memory admission FAIL");
  return Good;
}

bool testRootVolatility(D3D12DDI_HDEVICE Device,
                        const D3D12DDI_DEVICE_FUNCS_CORE_0109 &Core) {
  D3D12DDI_DESCRIPTOR_RANGE_0013 Range{};
  Range.NumDescriptors = 2;
  D3D12DDI_ROOT_PARAMETER_0013 Parameter{};
  Parameter.ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameter.DescriptorTable = {1, &Range};
  D3D12DDI_ROOT_SIGNATURE_0100 Desc{};
  Desc.NumParameters = 1;
  Desc.pRootParameters = &Parameter;
  D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 Args{};
  Args.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_2;
  Args.pRootSignature_1_2 = &Desc;
  Args.NodeMask = 1;
  SIZE_T Size = Core.pfnCalcPrivateRootSignatureSize(Device, &Args);
  if (!Size)
    return false;
  Storage Data(Size);
  D3D12DDI_HROOTSIGNATURE Root{Data.data()};
  auto Check = [&](bool Accept) {
    std::memset(Data.data(), 0x5a, Size);
    LastError = S_OK;
    SIZE_T Required = Core.pfnCalcPrivateRootSignatureSize(Device, &Args);
    bool Good = Accept ? Required == Size && LastError == S_OK
                       : !Required && LastError == E_INVALIDARG;
    HRESULT Result = Core.pfnCreateRootSignature(Device, &Args, Root);
    if (Accept) {
      Good &= Result == S_OK;
      if (Result == S_OK)
        Core.pfnDestroyRootSignature(Device, Root);
    } else {
      Good &= Result == E_INVALIDARG;
      for (SIZE_T I = 0; I < Size; ++I)
        Good &= static_cast<const unsigned char *>(Data.data())[I] == 0x5a;
    }
    return Good;
  };
  constexpr UINT DataFlags[] = {
      0, D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DATA_VOLATILE,
      D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DATA_STATIC_WHILE_SET_AT_EXECUTE,
      D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DATA_STATIC};
  constexpr UINT DescriptorFlags[] = {
      0, D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DESCRIPTORS_VOLATILE,
      D3D12DDI_DESCRIPTOR_RANGE_FLAG_0052_DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS};
  bool Good = true;
  for (auto Class :
       {D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV, D3D12DDI_DESCRIPTOR_RANGE_TYPE_UAV,
        D3D12DDI_DESCRIPTOR_RANGE_TYPE_CBV,
        D3D12DDI_DESCRIPTOR_RANGE_TYPE_SAMPLER}) {
    Range.RangeType = Class;
    for (UINT Data : DataFlags)
      for (UINT Descriptors : DescriptorFlags) {
        Range.Flags =
            static_cast<D3D12DDI_DESCRIPTOR_RANGE_FLAGS>(Data | Descriptors);
        bool Accept =
            Class == D3D12DDI_DESCRIPTOR_RANGE_TYPE_SAMPLER
                ? !Data &&
                      Descriptors !=
                          D3D12DDI_DESCRIPTOR_RANGE_FLAG_0052_DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS
                : !(Data == D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DATA_STATIC &&
                    Descriptors ==
                        D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DESCRIPTORS_VOLATILE);
        Good &= Check(Accept);
      }
    for (
        UINT Invalid :
        {UINT(D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DATA_VOLATILE |
              D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DATA_STATIC),
         UINT(
             D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DESCRIPTORS_VOLATILE |
             D3D12DDI_DESCRIPTOR_RANGE_FLAG_0052_DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS),
         UINT(0x80000000)}) {
      Range.Flags = static_cast<D3D12DDI_DESCRIPTOR_RANGE_FLAGS>(Invalid);
      Good &= Check(false);
    }
  }
  return Good;
}
} // namespace

bool testWarpCompilerGroupSharedMemory(
    const std::vector<std::uint32_t> &Tokens) {
  if (!testCompilerMemoryAdmission(Tokens))
    return false;
  UINT64 Limit = 0, Before = 0, WithShader = 0, Active = 0, Charged = 0;
  if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
    return false;
  struct MemoryTrace {
    FeMeWarpMemoryCallbacks Base =
        feme::probe::getWarpCompilerMemoryCallbacks();
    std::array<UINT64, 3> Requests{}, Starts{};
    UINT Calls = 0;
    bool Record = false, Good = true;
  } Trace;
  FeMeWarpMemoryCallbacks Memory;
  Memory.Context = &Trace;
  Memory.Reserve = [](void *Context, std::uint64_t Bytes, void **Token) {
    auto &Trace = *static_cast<MemoryTrace *>(Context);
    if (Trace.Record) {
      if (Trace.Calls < Trace.Requests.size()) {
        Trace.Requests[Trace.Calls] = Bytes;
        UINT64 Limit = 0;
        Trace.Good &= feme::probe::getWarpMemoryBudget(
                          Limit, Trace.Starts[Trace.Calls]) == S_OK;
      }
      ++Trace.Calls;
    }
    return Trace.Base.Reserve(Trace.Base.Context, Bytes, Token);
  };
  Memory.Release = [](void *Context, void *Token) {
    auto &Trace = *static_cast<MemoryTrace *>(Context);
    Trace.Base.Release(Trace.Base.Context, Token);
  };
  FeMeWarpCompiledShaderInfo Info;
  Info.Memory = &Memory;
  void *Raw = nullptr;
  HRESULT Result = FeMeWarpCompileDXILProgram(
      Tokens.data(), static_cast<std::uint32_t>(Tokens.size()), &Raw, &Info);
  std::unique_ptr<void, decltype(&FeMeWarpDestroyCompiledShader)> Shader(
      Raw, FeMeWarpDestroyCompiledShader);
  if (Result != S_OK || !Shader || Info.GroupSize[0] != 5 ||
      Info.GroupSize[1] != 3 || Info.GroupSize[2] != 2 ||
      feme::probe::getWarpMemoryBudget(Limit, WithShader) != S_OK)
    return false;
  using PipelineHandle =
      std::unique_ptr<void, decltype(&FeMeWarpDestroyComputePipeline)>;
  PipelineHandle First(nullptr, FeMeWarpDestroyComputePipeline),
      Second(nullptr, FeMeWarpDestroyComputePipeline),
      Retained(nullptr, FeMeWarpDestroyComputePipeline);
  Raw = nullptr;
  Result = FeMeWarpCreateComputePipeline(Shader.get(), &Raw);
  First.reset(Raw);
  if (Result != S_OK || !First ||
      feme::probe::getWarpMemoryBudget(Limit, Charged) != S_OK ||
      Charged <= WithShader + 30 * sizeof(UINT))
    return false;
  Raw = nullptr;
  Result = FeMeWarpCreateComputePipeline(Shader.get(), &Raw);
  Second.reset(Raw);
  if (Result != S_OK || !Second)
    return false;
  Shader.reset();
  if (feme::probe::getWarpMemoryBudget(Limit, Active) != S_OK)
    return false;
  bool Good = true;
  using WorkspaceHandle =
      std::unique_ptr<void, decltype(&FeMeWarpDestroyComputeDispatchWorkspace)>;
  WorkspaceHandle FirstWorkspace(nullptr,
                                 FeMeWarpDestroyComputeDispatchWorkspace),
      SecondWorkspace(nullptr, FeMeWarpDestroyComputeDispatchWorkspace);
  FeMeWarpDispatchWorkspaceDesc WorkspaceDesc;
  WorkspaceDesc.BufferCount = 1;
  auto CreateWorkspace = [&](void *Pipeline, WorkspaceHandle &Output) {
    void *Object = nullptr;
    HRESULT Created = FeMeWarpCreateComputeDispatchWorkspace(
        Pipeline, &WorkspaceDesc, &Object);
    Output.reset(Object);
    return Created;
  };
  Trace.Record = true;
  if (CreateWorkspace(First.get(), FirstWorkspace) != S_OK ||
      Trace.Calls != Trace.Requests.size() ||
      feme::probe::getWarpMemoryBudget(Limit, Charged) != S_OK)
    return false;
  UINT64 Required = Charged - Active;
  UINT64 OwnerCharge = Trace.Starts[1] - Active;
  UINT64 ArraysEnd = Trace.Starts[2] - Active;
  Good &= Trace.Good && Trace.Starts[0] == Active &&
          OwnerCharge >= Trace.Requests[0] &&
          ArraysEnd - OwnerCharge >= Trace.Requests[1] &&
          Required - ArraysEnd >= Trace.Requests[2] && Trace.Requests[0] &&
          Trace.Requests[1] && Trace.Requests[2];
  Trace.Record = false;
  FirstWorkspace.reset();
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == Active;
  for (UINT64 Available :
       {OwnerCharge - 1, ArraysEnd - 1, Required - 1, Required}) {
    feme::probe::WarpMemoryReservation Pending;
    if (!Good || Available > Limit - Active ||
        (Available < Limit - Active &&
         Pending.reserve(Limit - Active - Available) != S_OK))
      return false;
    WorkspaceHandle Candidate(nullptr, FeMeWarpDestroyComputeDispatchWorkspace);
    bool Success = Available == Required;
    HRESULT Created = CreateWorkspace(First.get(), Candidate);
    Good &= Created == (Success ? S_OK : E_OUTOFMEMORY) &&
            static_cast<bool>(Candidate) == Success &&
            feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == (Success ? Limit : Limit - Available);
    Candidate.reset();
    Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Limit - Available;
  }
  WorkspaceDesc.BufferCount = 0;
  Good &= CreateWorkspace(First.get(), FirstWorkspace) == E_INVALIDARG &&
          !FirstWorkspace &&
          feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == Active;
  WorkspaceDesc.BufferCount = 1;
  if (!Good || CreateWorkspace(First.get(), FirstWorkspace) != S_OK ||
      CreateWorkspace(Second.get(), SecondWorkspace) != S_OK ||
      feme::probe::getWarpMemoryBudget(Limit, Active) != S_OK)
    return false;
  FeMeWarpBufferBinding NullBinding;
  FeMeWarpDispatchDesc WrongPipeline;
  WrongPipeline.BufferCount = 1;
  WrongPipeline.Buffers = &NullBinding;
  Good &=
      FeMeWarpDispatchComputeWithWorkspace(Second.get(), FirstWorkspace.get(),
                                           &WrongPipeline) == E_INVALIDARG;
  {
    feme::probe::WarpMemoryReservation Pending;
    if (Active >= Limit || Pending.reserve(Limit - Active) != S_OK)
      return false;
    Raw = nullptr;
    Result = FeMeWarpRetainComputePipeline(First.get(), &Raw);
    Retained.reset(Raw);
    if (Result != S_OK || !Retained)
      return false;
    First.reset();
    Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Limit;
    auto Run = [](void *Pipeline, void *Workspace, UINT Bias) {
      std::array<UINT, 196> Words;
      Words.fill(0x5a5a5a5a);
      for (UINT I = 0; I < 180; ++I)
        Words[I] = I + Bias;
      FeMeWarpBufferBinding Buffer;
      Buffer.Data = Words.data();
      Buffer.SizeInBytes = 180 * sizeof(UINT);
      FeMeWarpDispatchDesc Desc;
      Desc.GroupCount[0] = 3;
      Desc.GroupCount[1] = 2;
      Desc.BufferCount = 1;
      Desc.Buffers = &Buffer;
      if (Workspace) {
        auto Bad = Desc;
        Bad.BufferCount = 0;
        Bad.Buffers = nullptr;
        if (FeMeWarpDispatchComputeWithWorkspace(Pipeline, Workspace, &Bad) !=
            E_INVALIDARG)
          return false;
        Bad = Desc;
        Bad.GroupCount[0] = 65536;
        if (FeMeWarpDispatchComputeWithWorkspace(Pipeline, Workspace, &Bad) !=
            E_INVALIDARG)
          return false;
      }
      for (UINT Repeat = 1; Repeat <= 8; ++Repeat) {
        auto Result = Workspace ? FeMeWarpDispatchComputeWithWorkspace(
                                      Pipeline, Workspace, &Desc)
                                : FeMeWarpDispatchCompute(Pipeline, &Desc);
        if (Result != S_OK)
          return false;
        for (UINT I = 0; I < 180; ++I) {
          UINT X = I % 15, Y = I / 15 % 6, Z = I / 90;
          UINT Peer = (X % 5 + 5 * (Y % 3 + 3 * Z) + 1) % 30;
          UINT PeerIndex = X / 5 * 5 + Peer % 5 +
                           15 * (Y / 3 * 3 + Peer / 5 % 3 + 6 * (Peer / 15));
          if (Words[I] != I + Bias + Repeat * (PeerIndex + 23))
            return false;
        }
        for (UINT I = 180; I < Words.size(); ++I)
          if (Words[I] != 0x5a5a5a5a)
            return false;
      }
      return true;
    };
    bool Results[4]{};
    std::thread A(
        [&] { Results[0] = Run(Retained.get(), FirstWorkspace.get(), 0); });
    std::thread B(
        [&] { Results[1] = Run(Retained.get(), FirstWorkspace.get(), 1000); });
    std::thread C(
        [&] { Results[2] = Run(Second.get(), SecondWorkspace.get(), 2000); });
    std::thread D([&] { Results[3] = Run(Second.get(), nullptr, 3000); });
    A.join();
    B.join();
    C.join();
    D.join();
    Good &= Results[0] && Results[1] && Results[2] && Results[3] &&
            feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Limit;
    void *Pinned = Retained.get();
    Retained.reset();
    Second.reset();
    Good &= Run(Pinned, FirstWorkspace.get(), 4000) &&
            feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
            Charged == Limit;
  }
  FirstWorkspace.reset();
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged > Before;
  SecondWorkspace.reset();
  Good &= feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
          Charged == Before;
  std::puts(
      Good
          ? "pipeline groupshared admission, replay and concurrent reuse PASS"
          : "pipeline groupshared admission, replay and concurrent reuse FAIL");
  std::puts(
      Good ? "compiler dispatch workspace admission and retained replay PASS"
           : "compiler dispatch workspace admission and retained replay FAIL");
  return Good;
}

static bool testWideBindingCommands(
    D3D12DDI_HDEVICE Device, D3D12DDI_DEVICE_FUNCS_CORE_0109 &Core,
    D3D12DDI_HROOTSIGNATURE Root, D3D12DDI_HPIPELINESTATE Pipeline,
    bool RuntimeExtents, bool DestroyRoot, UINT InvalidClass,
    D3D12DDI_HRESOURCE OutputResource, D3D12DDI_HRESOURCE BufferInput,
    D3D12DDI_HRESOURCE ImageInput, UINT BufferKind, bool Comparison) {
  bool Structured = BufferKind == 1;
  auto &Owner =
      *static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 Lists{};
  D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 Queues{};
  if (feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D,
                                          &Lists, sizeof(Lists), 0) != S_OK ||
      feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D,
                                          &Queues, sizeof(Queues), 0) != S_OK)
    return false;
  D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 HeapArgs{};
  HeapArgs.Type = D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  HeapArgs.NodeMask = 1;
  HeapArgs.NumDescriptors = RuntimeExtents ? 603 : 601;
  HeapArgs.Flags = D3D12DDI_DESCRIPTOR_HEAP_FLAG_CPU_VISIBLE |
                   D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  Storage HeapStorage(Core.pfnCalcPrivateDescriptorHeapSize(Device, &HeapArgs));
  D3D12DDI_HDESCRIPTORHEAP Heap{HeapStorage.data()};
  if (Core.pfnCreateDescriptorHeap(Device, &HeapArgs, Heap) != S_OK)
    return false;
  auto CPU = Core.pfnGetCPUDescriptorHandleForHeapStart(Device, Heap);
  auto GPU = Core.pfnGetGPUDescriptorHandleForHeapStart(Device, Heap);
  UINT Stride = Core.pfnGetDescriptorSizeInBytes(Device, HeapArgs.Type);
  D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 Buffer{};
  Buffer.hDrvResource = BufferInput;
  Buffer.ResourceDimension = D3D12DDI_RD_BUFFER;
  Buffer.Format = Structured        ? DXGI_FORMAT_UNKNOWN
                  : BufferKind == 2 ? DXGI_FORMAT_R32_UINT
                                    : DXGI_FORMAT_R32_TYPELESS;
  Buffer.Shader4ComponentMapping = D3D12DDI_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  Buffer.Buffer.NumElements = Structured ? 2 : 1;
  Buffer.Buffer.StructureByteStride = Structured ? 12 : 0;
  if (BufferKind == 0)
    Buffer.Buffer.Flags = D3D12DDI_BUFFER_SRV_FLAG_RAW;
  D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 Image{};
  Image.hDrvResource = ImageInput;
  Image.ResourceDimension = D3D12DDI_RD_TEXTURE2D;
  Image.Format = DXGI_FORMAT_R32_FLOAT;
  Image.Shader4ComponentMapping = D3D12DDI_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  Image.Tex2D.MipLevels = Image.Tex2D.ArraySize = 1;
  LastError = S_OK;
  for (UINT I = 0; I < 300; ++I) {
    Buffer.Buffer.FirstElement = BufferInput.pDrvPrivate ? 4 + I : 0;
    Image.Tex2D.MostDetailedMip =
        ImageInput.pDrvPrivate && I != 299 ? (I / 86) & 1 : 0;
    if (I != 18)
      Core.pfnCreateShaderResourceView(Device, &Buffer, {CPU.ptr + I * Stride});
    Core.pfnCreateShaderResourceView(Device, &Image,
                                     {CPU.ptr + (300 + I) * Stride});
  }
  D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 WrongImage{};
  WrongImage.ResourceDimension = D3D12DDI_RD_TEXTURE1D;
  WrongImage.Format = DXGI_FORMAT_R32_FLOAT;
  WrongImage.Shader4ComponentMapping =
      D3D12DDI_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  WrongImage.Tex1D.MipLevels = WrongImage.Tex1D.ArraySize = 1;
  Core.pfnCreateShaderResourceView(Device, &WrongImage,
                                   {CPU.ptr + (300 + 17) * Stride});
  Core.pfnCreateShaderResourceView(Device, &Image, {CPU.ptr + 17 * Stride});
  Core.pfnCreateShaderResourceView(Device, &Buffer,
                                   {CPU.ptr + (300 + 19) * Stride});
  auto WrongComponentImage = Image;
  WrongComponentImage.hDrvResource = {};
  WrongComponentImage.Format = DXGI_FORMAT_R32_UINT;
  WrongComponentImage.Tex2D.MostDetailedMip = 0;
  Core.pfnCreateShaderResourceView(Device, &WrongComponentImage,
                                   {CPU.ptr + (300 + 20) * Stride});
  auto WrongArrayImage = Image;
  WrongArrayImage.hDrvResource = {};
  WrongArrayImage.Tex2D.MostDetailedMip = 0;
  WrongArrayImage.Tex2D.ArraySize = 2;
  Core.pfnCreateShaderResourceView(Device, &WrongArrayImage,
                                   {CPU.ptr + (300 + 21) * Stride});
  auto WrongComponentBuffer = Buffer;
  // Like stock WARP, SINT views serve uint declarations; a float view does not.
  WrongComponentBuffer.Format = DXGI_FORMAT_R32_FLOAT;
  WrongComponentBuffer.Buffer.Flags = {};
  WrongComponentBuffer.Buffer.StructureByteStride = 0;
  if (BufferKind == 2)
    Core.pfnCreateShaderResourceView(Device, &WrongComponentBuffer,
                                     {CPU.ptr + 20 * Stride});
  D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 Output{};
  Output.ResourceDimension = D3D12DDI_RD_BUFFER;
  Output.hDrvResource = OutputResource;
  Output.Format = DXGI_FORMAT_R32_TYPELESS;
  Output.Buffer.NumElements = 20;
  Output.Buffer.FirstElement = OutputResource.pDrvPrivate ? 2 : 0;
  Output.Buffer.Flags = D3D12DDI_BUFFER_UAV_FLAG_RAW;
  Core.pfnCreateUnorderedAccessView(Device, &Output, {CPU.ptr + 600 * Stride});
  if (RuntimeExtents) {
    auto Sentinel = Buffer;
    Sentinel.Format = DXGI_FORMAT_R32_TYPELESS;
    Sentinel.Buffer.Flags = D3D12DDI_BUFFER_SRV_FLAG_RAW;
    Sentinel.Buffer.StructureByteStride = 0;
    Sentinel.Buffer.NumElements = 1;
    Sentinel.Buffer.FirstElement =
        BufferInput.pDrvPrivate ? 304 * (Structured ? 3 : 1) : 0;
    Core.pfnCreateShaderResourceView(Device, &Sentinel,
                                     {CPU.ptr + 602 * Stride});
  }
  bool Good = LastError == S_OK;
  if (!Good)
    std::fprintf(stderr, "Wide buffer/image descriptors failed: 0x%08lx\n",
                 LastError.load());
  HeapArgs.Type = D3D12DDI_DESCRIPTOR_HEAP_TYPE_SAMPLER;
  HeapArgs.NumDescriptors = RuntimeExtents ? 301 : 300;
  Storage SamplerStorage(
      Core.pfnCalcPrivateDescriptorHeapSize(Device, &HeapArgs));
  D3D12DDI_HDESCRIPTORHEAP Samplers{SamplerStorage.data()};
  if (Core.pfnCreateDescriptorHeap(Device, &HeapArgs, Samplers) != S_OK) {
    Core.pfnDestroyDescriptorHeap(Device, Heap);
    return false;
  }
  auto SamplerCPU =
      Core.pfnGetCPUDescriptorHandleForHeapStart(Device, Samplers);
  auto SamplerGPU =
      Core.pfnGetGPUDescriptorHandleForHeapStart(Device, Samplers);
  UINT SamplerStride = Core.pfnGetDescriptorSizeInBytes(Device, HeapArgs.Type);
  D3D12DDI_SAMPLER_DESC_0096 Sampler{};
  Sampler.AddressU = Sampler.AddressV = Sampler.AddressW =
      D3D12DDI_TEXTURE_ADDRESS_MODE_WRAP;
  Sampler.MaxAnisotropy = 1;
  Sampler.ComparisonFunc = D3D12DDI_COMPARISON_FUNC_ALWAYS;
  Sampler.MaxLOD = std::numeric_limits<float>::max();
  D3D12DDIARG_CREATE_SAMPLER_0096 SamplerArgs{&Sampler};
  for (UINT I = 0; I < 300; ++I) {
    UINT Filter = ImageInput.pDrvPrivate && I == 299 ? 0x15 : 0;
    if (!Comparison && I == 0)
      Filter |= 0x100;
    if (!Comparison && I == 86)
      Filter |= 0x180;
    Sampler.Filter =
        static_cast<D3D12DDI_FILTER>(Filter | (Comparison ? 0x80 : 0));
    Core.pfnCreateSampler(Device, &SamplerArgs,
                          {SamplerCPU.ptr + I * SamplerStride});
  }
  auto WrongSampler = Sampler;
  WrongSampler.Filter =
      static_cast<D3D12DDI_FILTER>(UINT(Sampler.Filter) ^ 0x80);
  D3D12DDIARG_CREATE_SAMPLER_0096 WrongSamplerArgs{&WrongSampler};
  Core.pfnCreateSampler(Device, &WrongSamplerArgs,
                        {SamplerCPU.ptr + 17 * SamplerStride});
  if (LastError != S_OK)
    std::fprintf(stderr, "Wide sampler descriptors failed: 0x%08lx\n",
                 LastError.load());
  Good &= LastError == S_OK;

  D3D12DDIARG_CREATE_COMMAND_POOL_0040 PoolArgs{};
  Storage PoolStorage(Core.pfnCalcPrivateCommandPoolSize(Device, &PoolArgs));
  D3D12DDI_HCOMMANDPOOL_0040 Pool{PoolStorage.data()};
  Good &= Core.pfnCreateCommandPool(Device, &PoolArgs, Pool) == S_OK;
  D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 RecorderArgs{};
  RecorderArgs.QueueFlags =
      D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE | D3D12DDI_COMMAND_QUEUE_FLAG_COPY;
  Storage RecorderStorage(
      Core.pfnCalcPrivateCommandRecorderSize(Device, &RecorderArgs));
  D3D12DDI_HCOMMANDRECORDER_0040 Recorder{RecorderStorage.data()};
  Good &=
      Core.pfnCreateCommandRecorder(Device, &RecorderArgs, Recorder) == S_OK;
  Core.pfnCommandRecorderSetCommandPoolAsTarget(Device, Recorder, Pool);
  D3D12DDIARG_CREATE_COMMAND_LIST_0040 ListArgs{};
  ListArgs.NodeMask = 1;
  ListArgs.QueueFlags = RecorderArgs.QueueFlags;
  Storage ListStorage(Core.pfnCalcPrivateCommandListSize(Device, &ListArgs));
  D3D12DDI_HCOMMANDLIST List{ListStorage.data()};
  Good &= Core.pfnCreateCommandList(Device, &ListArgs, List,
                                    {Device.pDrvPrivate}) == S_OK;
  D3D12DDIARG_RESETCOMMANDLIST_0040 Reset{};
  Reset.hDrvCommandRecorder = Recorder;
  auto CheckError = [&](const char *Operation) {
    if (LastError != S_OK) {
      std::fprintf(stderr, "Wide bindings %s failed: 0x%08lx\n", Operation,
                   LastError.load());
      Good = false;
      LastError = S_OK;
    }
  };
  Lists.pfnResetCommandList(List, &Reset);
  CheckError("reset");
  Lists.pfnSetPipelineState(List, Pipeline);
  CheckError("pipeline");
  Lists.pfnSetComputeRootSignature(List, Root);
  CheckError("root");
  if (DestroyRoot)
    Core.pfnDestroyRootSignature(Device, Root);
  D3D12DDI_HDESCRIPTORHEAP Heaps[]{Heap, Samplers};
  Lists.pfnSetDescriptorHeaps(List, 2, Heaps);
  CheckError("heaps");
  Lists.pfnSetComputeRootDescriptorTable(List, 0, GPU);
  CheckError("buffer table");
  Lists.pfnSetComputeRootDescriptorTable(List, 1, {GPU.ptr + 300 * Stride});
  CheckError("image table");
  Lists.pfnSetComputeRootDescriptorTable(
      List, 2, {SamplerGPU.ptr + (InvalidClass == 2 ? SamplerStride : 0)});
  CheckError("sampler table");
  Lists.pfnSetComputeRootDescriptorTable(List, 3, {GPU.ptr + 600 * Stride});
  CheckError("output table");
  if (RuntimeExtents) {
    Lists.pfnSetComputeRootDescriptorTable(List, 4, {GPU.ptr + 602 * Stride});
    CheckError("sentinel table");
  }
  // Like stock WARP, rebinding heaps keeps the tables, even ones in a heap
  // the call leaves unbound (here the sampler table).
  if (InvalidClass == UINT_MAX) {
    Lists.pfnSetDescriptorHeaps(List, 1, &Heap);
    CheckError("resource heap rebind");
  }
  Lists.pfnDispatch(List, 1, 1, 1);
  CheckError("dispatch");
  if (BufferInput.pDrvPrivate && InvalidClass == UINT_MAX) {
    auto Rebound = Buffer;
    Rebound.Buffer.FirstElement = 21;
    Core.pfnCreateShaderResourceView(Device, &Rebound,
                                     {CPU.ptr + 258 * Stride});
    auto ReboundImage = Image;
    ReboundImage.Tex2D.MostDetailedMip = 0;
    Core.pfnCreateShaderResourceView(Device, &ReboundImage,
                                     {CPU.ptr + (300 + 86) * Stride});
    if (Comparison)
      Sampler.ComparisonFunc = D3D12DDI_COMPARISON_FUNC_NEVER;
    Core.pfnCreateSampler(Device, &SamplerArgs,
                          {SamplerCPU.ptr + 172 * SamplerStride});
  }
  if (InvalidClass == 0)
    Core.pfnCreateShaderResourceView(Device, &Image, {CPU.ptr + 258 * Stride});
  if (InvalidClass == 1)
    Core.pfnCreateShaderResourceView(Device, &Buffer,
                                     {CPU.ptr + (300 + 258) * Stride});
  if (InvalidClass == 3) {
    auto Typed = Buffer;
    Typed.Format =
        BufferKind == 2 ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R32_UINT;
    Typed.Buffer.Flags = {};
    if (BufferKind == 2)
      Typed.Buffer.Flags = D3D12DDI_BUFFER_SRV_FLAG_RAW;
    Typed.Buffer.StructureByteStride = 0;
    Core.pfnCreateShaderResourceView(Device, &Typed, {CPU.ptr + 258 * Stride});
  }
  CheckError("live descriptor update");
  if (InvalidClass == 4) {
    auto WrongStride = Buffer;
    WrongStride.Buffer.FirstElement = 0;
    WrongStride.Buffer.StructureByteStride = 16;
    Core.pfnCreateShaderResourceView(Device, &WrongStride,
                                     {CPU.ptr + 258 * Stride});
    CheckError("live structured stride update");
  }
  if (InvalidClass == 5) {
    Core.pfnCreateShaderResourceView(Device, &WrongImage,
                                     {CPU.ptr + (300 + 258) * Stride});
    CheckError("live image dimension update");
  }
  if (InvalidClass == 6) {
    Core.pfnCreateSampler(Device, &WrongSamplerArgs,
                          {SamplerCPU.ptr + 258 * SamplerStride});
    CheckError("live sampler comparison mode update");
  }
  if (InvalidClass == 7) {
    Core.pfnCreateShaderResourceView(Device, &WrongComponentImage,
                                     {CPU.ptr + (300 + 258) * Stride});
    CheckError("live image component update");
  }
  if (InvalidClass == 8) {
    Core.pfnCreateShaderResourceView(Device, &WrongComponentBuffer,
                                     {CPU.ptr + 258 * Stride});
    CheckError("live buffer component update");
  }
  if (InvalidClass == 9) {
    Core.pfnCreateShaderResourceView(Device, &WrongArrayImage,
                                     {CPU.ptr + (300 + 258) * Stride});
    CheckError("live nonarray image shape update");
  }
  Lists.pfnCloseCommandList(List);
  CheckError("close");
  Good &= LastError == S_OK;
  D3D12DDIARG_CREATECOMMANDQUEUE_0050 QueueArgs{};
  QueueArgs.NodeMask = 1;
  QueueArgs.QueueFlags = RecorderArgs.QueueFlags;
  Storage QueueStorage(Core.pfnCalcPrivateCommandQueueSize(Device, &QueueArgs));
  D3D12DDI_HCOMMANDQUEUE Queue{QueueStorage.data()};
  D3D12DDI_HRTCOMMANDQUEUE RTQueue{};
  RTQueue.handle = Owner.RTDevice;
  if (Core.pfnCreateCommandQueue(Device, &QueueArgs, Queue, RTQueue) == S_OK) {
    UINT Before = 0, After = 0, Copies = 0;
    FeMeWarpGetCommandAudit(&Before, &Copies);
    Queues.pfnExecuteCommandLists(Queue, 1, &List);
    Core.pfnResetCommandPool(Device, Pool);
    Core.pfnDestroyCommandQueue(Device, Queue);
    FeMeWarpGetCommandAudit(&After, &Copies);
    HRESULT Expected =
        InvalidClass == UINT_MAX ? S_OK : DXGI_ERROR_DRIVER_INTERNAL_ERROR;
    UINT Executed = InvalidClass == UINT_MAX ? 1 : 0;
    if (LastError != Expected || Owner.QueueRemovalResult != Expected ||
        After != Before + Executed)
      std::fprintf(stderr,
                   "Wide bindings queue: class=%u error=0x%08lx "
                   "removal=0x%08lx dispatches=%u->%u\n",
                   InvalidClass, LastError.load(),
                   Owner.QueueRemovalResult.load(), Before, After);
    Good &= LastError == Expected && Owner.QueueRemovalResult == Expected &&
            After == Before + Executed;
    LastError = S_OK;
  } else {
    Good = false;
  }
  Core.pfnDestroyCommandList(Device, List);
  Core.pfnDestroyCommandRecorder(Device, Recorder);
  Core.pfnDestroyCommandPool(Device, Pool);
  Core.pfnDestroyDescriptorHeap(Device, Samplers);
  Core.pfnDestroyDescriptorHeap(Device, Heap);
  if (!Good)
    std::fprintf(stderr, "Wide bindings setup/recording failed: 0x%08lx\n",
                 LastError.load());
  return Good && !Owner.LiveCommandQueues && !Owner.LiveCommandPools &&
         !Owner.LiveCommandRecorders && !Owner.LiveCommandLists &&
         !LiveContexts && !LiveFences;
}

static bool testWarpCompilerRootDDIs(
    const std::vector<std::uint32_t> &Tokens, UINT RangeCount,
    bool Wide = false, bool ManyRanges = false, UINT InvalidClass = UINT_MAX,
    feme::probe::WarpDeviceState *ExternalOwner = nullptr,
    D3D12DDI_HRESOURCE OutputResource = {}, bool EmptySentinel = false,
    D3D12DDI_HRESOURCE BufferInput = {}, D3D12DDI_HRESOURCE ImageInput = {},
    UINT BufferKind = 0, bool Comparison = false) {
  feme::probe::WarpDeviceState LocalOwner;
  auto &Owner = ExternalOwner ? *ExternalOwner : LocalOwner;
  struct RestoreCallbacks {
    feme::probe::WarpDeviceState &Owner;
    const D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 *UM;
    const D3DDDI_DEVICECALLBACKS *KT;
    HANDLE RT;
    const D3D12DDI_HRTTABLE *Tables;
    ~RestoreCallbacks() {
      Owner.UMCallbacks = UM;
      Owner.KTCallbacks = KT;
      Owner.RTDevice = RT;
      Owner.CommandListTables = Tables;
    }
  } Restore{Owner, Owner.UMCallbacks, Owner.KTCallbacks, Owner.RTDevice,
            Owner.CommandListTables};
  D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 Callbacks{};
  if (ExternalOwner)
    Callbacks = *Owner.UMCallbacks;
  Callbacks.pfnSetErrorCb = setError;
  Callbacks.pfnSetCommandListDDITableCb = setListTable;
  Callbacks.pfnSetCommandListErrorCb = setListError;
  Callbacks.pfnCreateContextVirtualCb = createQueueContext;
  Callbacks.pfnDestroyContextCb = destroyQueueContext;
  Owner.UMCallbacks = &Callbacks;
  if (!ExternalOwner)
    Owner.RTDevice = &Owner;
  D3D12DDI_HRTTABLE RuntimeTables[] = {{&Owner}};
  Owner.CommandListTables = RuntimeTables;
  D3DDDI_DEVICECALLBACKS KTCallbacks{};
  if (ExternalOwner)
    KTCallbacks = *Owner.KTCallbacks;
  KTCallbacks.pfnCreateSynchronizationObject2Cb = createSync;
  KTCallbacks.pfnDestroySynchronizationObjectCb = destroySync;
  KTCallbacks.pfnSignalSynchronizationObjectFromGpuCb = signalGPU;
  KTCallbacks.pfnWaitForSynchronizationObjectFromGpuCb = waitGPU;
  KTCallbacks.pfnSignalSynchronizationObjectFromCpuCb = signalCPU;
  KTCallbacks.pfnWaitForSynchronizationObjectFromCpuCb = waitCPU;
  Owner.KTCallbacks = &KTCallbacks;
  D3D12DDI_HDEVICE Device{&Owner};
  D3D12DDI_DEVICE_FUNCS_CORE_0109 Core{};
  if (feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_DEVICE_CORE,
                                          &Core, sizeof(Core), 0) != S_OK)
    return false;
  std::array<D3D12DDI_DESCRIPTOR_RANGE_0013, 5> Ranges{{
      {D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV, RangeCount, 3, 7,
       D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DESCRIPTORS_VOLATILE, 0},
      {D3D12DDI_DESCRIPTOR_RANGE_TYPE_UAV, 1, 2, 9,
       D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DATA_VOLATILE, 0},
      {D3D12DDI_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 5, 8,
       D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DESCRIPTORS_VOLATILE, 0},
  }};
  if (Wide) {
    Ranges[0] = {D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV,
                 RangeCount,
                 0,
                 8,
                 D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DESCRIPTORS_VOLATILE,
                 0};
    Ranges[1] = {D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV,
                 RangeCount,
                 3,
                 7,
                 D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DESCRIPTORS_VOLATILE,
                 0};
    Ranges[2] = {D3D12DDI_DESCRIPTOR_RANGE_TYPE_SAMPLER,
                 RangeCount,
                 3,
                 7,
                 D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DESCRIPTORS_VOLATILE,
                 0};
    Ranges[3] = {D3D12DDI_DESCRIPTOR_RANGE_TYPE_UAV,
                 1,
                 0,
                 0,
                 D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DESCRIPTORS_VOLATILE,
                 0};
    if (RangeCount == UINT_MAX)
      Ranges[4] = {D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV,
                   UINT_MAX,
                   2,
                   9,
                   D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DESCRIPTORS_VOLATILE,
                   EmptySentinel ? 1u : 0u};
  }
  std::array<D3D12DDI_ROOT_PARAMETER_0013, 5> Parameters{};
  for (UINT I = 0; I < 3; ++I) {
    Parameters[I].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Parameters[I].DescriptorTable = {1, &Ranges[I]};
  }
  Parameters[3].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_UAV;
  Parameters[3].Descriptor = {0, 0,
                              D3D12DDI_ROOT_DESCRIPTOR_FLAG_0013_DATA_VOLATILE};
  Parameters[4].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_CBV;
  Parameters[4].Descriptor = {4, 6,
                              D3D12DDI_ROOT_DESCRIPTOR_FLAG_0013_DATA_STATIC};
  if (Wide) {
    Parameters[3].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Parameters[3].DescriptorTable = {1, &Ranges[3]};
    if (RangeCount == UINT_MAX) {
      Parameters[4].ParameterType =
          D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      Parameters[4].DescriptorTable = {1, &Ranges[4]};
    }
  }
  D3D12DDI_ROOT_SIGNATURE_0100 Desc{};
  Desc.NumParameters = Wide && RangeCount != UINT_MAX ? 4 : Parameters.size();
  Desc.pRootParameters = Parameters.data();
  std::array<D3D12DDI_DESCRIPTOR_RANGE_0013, 81> TableRanges{};
  if (ManyRanges) {
    TableRanges[0] = Ranges[0];
    for (UINT I = 1; I < TableRanges.size(); ++I)
      TableRanges[I] = {
          D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV,
          1,
          I,
          10,
          D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DESCRIPTORS_VOLATILE,
          UINT_MAX};
    Parameters[0].DescriptorTable = {TableRanges.size(), TableRanges.data()};
  }
  D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 RootArgs{};
  RootArgs.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_2;
  RootArgs.pRootSignature_1_2 = &Desc;
  RootArgs.NodeMask = 1;
  SIZE_T RootBytes = Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs);
  Storage RootStorage(RootBytes);
  D3D12DDI_HROOTSIGNATURE Root{RootStorage.data()};
  if (Core.pfnCreateRootSignature(Device, &RootArgs, Root) != S_OK)
    return false;
  D3D12DDIARG_CREATE_SHADER_0026 ShaderArgs{};
  ShaderArgs.hRootSignature = Root;
  ShaderArgs.pShaderCode = Tokens.data();
  Storage ShaderStorage(Core.pfnCalcPrivateShaderSize(Device, &ShaderArgs));
  D3D12DDI_HSHADER Shader{ShaderStorage.data()};
  LastError = S_OK;
  Core.pfnCreateComputeShader(Device, &ShaderArgs, Shader);
  if (LastError != S_OK || Owner.LiveCompiledShaders != 1) {
    Core.pfnDestroyRootSignature(Device, Root);
    return false;
  }
  D3D12DDIARG_CREATE_PIPELINE_STATE_0099 PipelineArgs{};
  PipelineArgs.NodeMask = 1;
  PipelineArgs.SampleDesc.Count = 1;
  PipelineArgs.hRootSignature = Root;
  PipelineArgs.hComputeShader = Shader;
  Ranges[0].NumDescriptors = 1;
  if (ManyRanges)
    TableRanges[0].NumDescriptors = 1;
  SIZE_T Size = Core.pfnCalcPrivatePipelineStateSize(Device, &PipelineArgs);
  bool Good = Size && LastError == S_OK;
  Storage PipelineStorage(Size);
  D3D12DDI_HPIPELINESTATE Pipeline{PipelineStorage.data()};
  if (Good)
    Good = Core.pfnCreatePipelineState(Device, &PipelineArgs, Pipeline, {}) ==
           S_OK;
  if (Good && Wide)
    Good = testWideBindingCommands(
        Device, Core, Root, Pipeline, RangeCount == UINT_MAX,
        ManyRanges || ExternalOwner, InvalidClass, OutputResource, BufferInput,
        ImageInput, BufferKind, Comparison);
  if (Owner.LivePipelines)
    Core.pfnDestroyPipelineState(Device, Pipeline);
  if (Owner.LiveRootSignatures)
    Core.pfnDestroyRootSignature(Device, Root);
  if (HRESULT Removal = Owner.QueueRemovalResult.load(); FAILED(Removal)) {
    // A deliberate execution fault removed the device, so later creation must
    // report the retained removal instead of validating new objects.
    std::memset(RootStorage.data(), 0x5a, RootBytes);
    const auto *RootBegin =
        static_cast<const unsigned char *>(RootStorage.data());
    Good &= InvalidClass != UINT_MAX &&
            Core.pfnCreateRootSignature(Device, &RootArgs, Root) == Removal &&
            !Owner.LiveRootSignatures &&
            std::all_of(RootBegin, RootBegin + RootBytes,
                        [](auto Byte) { return Byte == 0x5a; });
    Core.pfnDestroyShader(Device, Shader);
    return Good && !Owner.LivePipelines && !Owner.LiveCompiledShaders;
  }
  if (RangeCount == UINT_MAX) {
    // A one-element table still covers the base of an unbounded declaration.
    auto &MissingRange = ManyRanges ? TableRanges[0] : Ranges[0];
    ++MissingRange.BaseShaderRegister;
  }
  Good &= Core.pfnCreateRootSignature(Device, &RootArgs, Root) == S_OK;
  LastError = S_OK;
  Good &= !Core.pfnCalcPrivatePipelineStateSize(Device, &PipelineArgs) &&
          LastError == E_INVALIDARG && Owner.LivePipelines == 0;
  std::memset(PipelineStorage.data(), 0x5a, Size);
  HRESULT Rejected =
      Core.pfnCreatePipelineState(Device, &PipelineArgs, Pipeline, {});
  Good &= Rejected == E_INVALIDARG;
  for (SIZE_T I = 0; I < Size; ++I)
    Good &=
        static_cast<const unsigned char *>(PipelineStorage.data())[I] == 0x5a;
  if (SUCCEEDED(Rejected))
    Core.pfnDestroyPipelineState(Device, Pipeline);
  Core.pfnDestroyRootSignature(Device, Root);
  PipelineArgs.hRootSignature = {reinterpret_cast<void *>(1)};
  LastError = S_OK;
  Good &= !Core.pfnCalcPrivatePipelineStateSize(Device, &PipelineArgs) &&
          LastError == E_INVALIDARG &&
          Core.pfnCreatePipelineState(Device, &PipelineArgs, Pipeline, {}) ==
              E_INVALIDARG;
  if (ManyRanges) {
    auto RejectRoot = [&] {
      LastError = S_OK;
      std::memset(RootStorage.data(), 0x5a, RootBytes);
      bool Rejected =
          !Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) &&
          LastError == E_INVALIDARG &&
          Core.pfnCreateRootSignature(Device, &RootArgs, Root) == E_INVALIDARG;
      for (SIZE_T I = 0; I < RootBytes; ++I)
        Rejected &=
            static_cast<const unsigned char *>(RootStorage.data())[I] == 0x5a;
      return Rejected && !Owner.LiveRootSignatures;
    };
    TableRanges.back().BaseShaderRegister = TableRanges[1].BaseShaderRegister;
    Good &= RejectRoot();
    Parameters[0].DescriptorTable.NumDescriptorRanges = UINT_MAX;
    Good &= RejectRoot();
  }
  Core.pfnDestroyShader(Device, Shader);
  return Good && !Owner.LivePipelines && !Owner.LiveRootSignatures &&
         !Owner.LiveCompiledShaders;
}

bool testWarpCompilerRootDDIs(const std::vector<std::uint32_t> &Tokens) {
  return testWarpCompilerRootDDIs(Tokens, 2) &&
         testWarpCompilerRootDDIs(Tokens, 4096) &&
         testWarpCompilerRootDDIs(Tokens, UINT_MAX);
}

bool testWarpCompilerWideBindingDDIs(const std::vector<std::uint32_t> &Tokens,
                                     bool RuntimeExtents, UINT BufferKind,
                                     bool Comparison) {
  NextFence = LiveFences = LiveContexts = 0;
  FenceValues[0] = FenceValues[1] = 0;
  LastError = S_OK;
  bool Good = testWarpCompilerRootDDIs(Tokens, RuntimeExtents ? UINT_MAX : 300,
                                       true, false, UINT_MAX, nullptr, {},
                                       false, {}, {}, BufferKind, Comparison);
  if (RuntimeExtents)
    for (UINT Class = 0; Class != 10; ++Class) {
      // Class 2's shifted sampler table reaches a never-written slot, which
      // reads as a null descriptor.
      if (Class == 2 || (Class == 4 && BufferKind != 1) ||
          (Class == 8 && BufferKind != 2))
        continue;
      if (LiveFences || LiveContexts)
        return false;
      NextFence = 0;
      for (auto &Value : FenceValues)
        Value = 0;
      Good &= testWarpCompilerRootDDIs(Tokens, UINT_MAX, true, false, Class,
                                       nullptr, {}, false, {}, {}, BufferKind,
                                       Comparison);
    }
  else
    Good &= testWarpCompilerRootDDIs(Tokens, 300, true, true);
  return Good && testWarpHeapRuntimeBindingOutput(Tokens, BufferKind,
                                                  Comparison, RuntimeExtents);
}

bool testWarpCompilerRuntimeOutputDDIs(const std::vector<std::uint32_t> &Tokens,
                                       feme::probe::WarpDeviceState &Owner,
                                       D3D12DDI_HRESOURCE Output,
                                       UINT InvalidClass, bool EmptySentinel,
                                       D3D12DDI_HRESOURCE BufferInput,
                                       D3D12DDI_HRESOURCE ImageInput,
                                       UINT BufferKind, bool Comparison,
                                       bool RuntimeExtents) {
  if (LiveFences || LiveContexts)
    return false;
  NextFence = 0;
  for (auto &Value : FenceValues)
    Value = 0;
  LastError = S_OK;
  return testWarpCompilerRootDDIs(Tokens, RuntimeExtents ? UINT_MAX : 300, true,
                                  false, InvalidClass, &Owner, Output,
                                  EmptySentinel, BufferInput, ImageInput,
                                  BufferKind, Comparison);
}

#ifdef FEME_WARP_DDI_0122
// Runs warp-compiler-mesh-node-graph.hlsl's tier 1.1 work graph through the
// DDIs. The executable state object holds the
// library, generic programs QuadsProgram {Quads, PS} and TilesProgram
// {Tiles, PS} with the R32_UINT target format, and a graph whose mesh nodes
// are PROGRAM nodes naming them. A direct list binds Palette (t0), Log (u0)
// and Target, sets the program with Backing and dispatches Entry's record
// and Tiles' two records; the caller checks the pixels. Creation is refused
// for a node naming no program, a compute export beside the mesh export of
// a generic program, nine render targets, a generic program in a
// collection and a grid field past the record; dispatching the graph on a
// list without the 3D flag is refused.
bool testWarpCompilerMeshNodeGraphDDIs(
    const std::vector<std::uint32_t> &Library,
    feme::probe::WarpDeviceState &Owner, D3D12DDI_HRESOURCE Target,
    D3D12DDI_HRESOURCE Palette, D3D12DDI_HRESOURCE Log,
    D3D12DDI_GPU_VIRTUAL_ADDRESS Backing, UINT64 BackingSize) {
  if (LiveFences || LiveContexts)
    return false;
  NextFence = 0;
  for (auto &Value : FenceValues)
    Value = 0;
  LastError = S_OK;
  LastRecordingError = S_OK;
  struct Restore {
    feme::probe::WarpDeviceState &Owner;
    const D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 *UM;
    const D3DDDI_DEVICECALLBACKS *KT;
    const D3D12DDI_HRTTABLE *Tables;
    ~Restore() {
      Owner.UMCallbacks = UM;
      Owner.KTCallbacks = KT;
      Owner.CommandListTables = Tables;
    }
  } Restore{Owner, Owner.UMCallbacks, Owner.KTCallbacks,
            Owner.CommandListTables};
  D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 Callbacks = *Owner.UMCallbacks;
  Callbacks.pfnSetErrorCb = setError;
  Callbacks.pfnSetCommandListDDITableCb = setListTable;
  Callbacks.pfnSetCommandListErrorCb = setListError;
  Callbacks.pfnCreateContextVirtualCb = createQueueContext;
  Callbacks.pfnDestroyContextCb = destroyQueueContext;
  Owner.UMCallbacks = &Callbacks;
  D3D12DDI_HRTTABLE RuntimeTables[] = {{&Owner}};
  Owner.CommandListTables = RuntimeTables;
  D3DDDI_DEVICECALLBACKS KTCallbacks = *Owner.KTCallbacks;
  KTCallbacks.pfnCreateSynchronizationObject2Cb = createSync;
  KTCallbacks.pfnDestroySynchronizationObjectCb = destroySync;
  KTCallbacks.pfnSignalSynchronizationObjectFromGpuCb = signalGPU;
  KTCallbacks.pfnWaitForSynchronizationObjectFromGpuCb = waitGPU;
  KTCallbacks.pfnSignalSynchronizationObjectFromCpuCb = signalCPU;
  KTCallbacks.pfnWaitForSynchronizationObjectFromCpuCb = waitCPU;
  Owner.KTCallbacks = &KTCallbacks;
  D3D12DDI_HDEVICE Device{&Owner};
  D3D12DDI_DEVICE_FUNCS_CORE_0109 Core{};
  D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 Lists{};
  D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 Queues{};
  if (feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_DEVICE_CORE,
                                          &Core, sizeof(Core), 0) != S_OK ||
      feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D,
                                          &Lists, sizeof(Lists), 0) != S_OK ||
      feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D,
                                          &Queues, sizeof(Queues), 0) != S_OK)
    return false;
  std::vector<std::unique_ptr<Storage>> Keep;
  auto Allocate = [&](SIZE_T Size) {
    Keep.push_back(std::make_unique<Storage>(Size));
    return Keep.back()->data();
  };
  bool Good = true;
  auto Expect = [&](bool Condition, const char *What) {
    if (!Condition) {
      std::fprintf(stderr,
                   "mesh node DDIs: %s (error 0x%08lx, recording 0x%08lx)\n",
                   What, LastError.load(), LastRecordingError.load());
      Good = false;
    }
    return Condition;
  };

  // One table: the palette (t0) then the log (u0).
  const D3D12DDI_DESCRIPTOR_RANGE_0013 Ranges[] = {
      {D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0,
       D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DESCRIPTORS_VOLATILE, 0},
      {D3D12DDI_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0,
       D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DESCRIPTORS_VOLATILE, 1}};
  D3D12DDI_ROOT_PARAMETER_0013 Parameter{};
  Parameter.ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameter.DescriptorTable = {2, Ranges};
  Parameter.ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_ALL;
  D3D12DDI_ROOT_SIGNATURE_0100 RootDesc{};
  RootDesc.NumParameters = 1;
  RootDesc.pRootParameters = &Parameter;
  D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 RootArgs{};
  RootArgs.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_2;
  RootArgs.pRootSignature_1_2 = &RootDesc;
  RootArgs.NodeMask = 1;
  D3D12DDI_HROOTSIGNATURE Root{
      Allocate(Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs))};
  if (!Expect(Core.pfnCreateRootSignature(Device, &RootArgs, Root) == S_OK,
              "root signature"))
    return false;

  D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 HeapArgs{};
  HeapArgs.Type = D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  HeapArgs.NodeMask = 1;
  HeapArgs.NumDescriptors = 2;
  HeapArgs.Flags = D3D12DDI_DESCRIPTOR_HEAP_FLAG_CPU_VISIBLE |
                   D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  D3D12DDI_HDESCRIPTORHEAP Heap{
      Allocate(Core.pfnCalcPrivateDescriptorHeapSize(Device, &HeapArgs))};
  Expect(Core.pfnCreateDescriptorHeap(Device, &HeapArgs, Heap) == S_OK,
         "view heap");
  HeapArgs.Type = D3D12DDI_DESCRIPTOR_HEAP_TYPE_RTV;
  HeapArgs.NumDescriptors = 1;
  HeapArgs.Flags = D3D12DDI_DESCRIPTOR_HEAP_FLAG_CPU_VISIBLE;
  D3D12DDI_HDESCRIPTORHEAP TargetHeap{
      Allocate(Core.pfnCalcPrivateDescriptorHeapSize(Device, &HeapArgs))};
  Expect(Core.pfnCreateDescriptorHeap(Device, &HeapArgs, TargetHeap) == S_OK,
         "target heap");
  auto CPU = Core.pfnGetCPUDescriptorHandleForHeapStart(Device, Heap);
  auto GPU = Core.pfnGetGPUDescriptorHandleForHeapStart(Device, Heap);
  UINT Stride = Core.pfnGetDescriptorSizeInBytes(
      Device, D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  // The palette and log are byte-offset views (DDI 0121) past four leading
  // words their buffers carry, so the pixels and log prove the offsets.
  D3D12DDI_DEVICE_FUNCS_CORE_0121 Core0121{};
  if (!Expect(feme::probe::fillWarpPrototypeTable(
                  D3D12DDI_TABLE_TYPE_DEVICE_CORE, &Core0121, sizeof(Core0121),
                  0, D3D12DDI_SUPPORTED_0122) == S_OK,
              "0121 device table"))
    return false;
  D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 PaletteView{};
  PaletteView.hDrvResource = Palette;
  PaletteView.ResourceDimension = D3D12DDI_RD_BUFFER_BYTE_OFFSET_0121;
  PaletteView.Format = DXGI_FORMAT_UNKNOWN;
  PaletteView.Shader4ComponentMapping =
      D3D12DDI_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  PaletteView.BufferByteOffset.Offset = 16;
  PaletteView.BufferByteOffset.Size = 64;
  PaletteView.BufferByteOffset.StructureByteStride = 4;
  Core0121.pfnCreateShaderResourceView(Device, &PaletteView, CPU);
  D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0121 LogView{};
  LogView.hDrvResource = Log;
  LogView.ResourceDimension = D3D12DDI_RD_BUFFER_BYTE_OFFSET_0121;
  LogView.Format = DXGI_FORMAT_UNKNOWN;
  LogView.BufferByteOffset.Offset = 16;
  LogView.BufferByteOffset.Size = 32;
  LogView.BufferByteOffset.StructureByteStride = 4;
  Core0121.pfnCreateUnorderedAccessView(Device, &LogView, {CPU.ptr + Stride});
  D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 TargetView{};
  TargetView.hDrvResource = Target;
  TargetView.Format = DXGI_FORMAT_R32_UINT;
  TargetView.ResourceDimension = D3D12DDI_RD_TEXTURE2D;
  TargetView.Tex2D.ArraySize = 1;
  auto RTV = Core.pfnGetCPUDescriptorHandleForHeapStart(Device, TargetHeap);
  Core.pfnCreateRenderTargetView(Device, &TargetView, RTV);
  Expect(LastError == S_OK, "views");

  // The state object.
  D3D12DDI_DXIL_LIBRARY_DESC_0054 LibraryDesc{Library.data(), 0, nullptr};
  D3D12DDI_RT_FORMAT_ARRAY Formats{};
  Formats.RTFormats[0] = DXGI_FORMAT_R32_UINT;
  Formats.NumRenderTargets = 1;
  const D3D12DDI_STATE_SUBOBJECT_0054 FormatsSubobject{
      D3D12DDI_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, &Formats};
  const D3D12DDI_STATE_SUBOBJECT_0054 *ProgramState[] = {&FormatsSubobject};
  LPCWSTR QuadsExports[] = {L"Quads", L"PS"};
  LPCWSTR TilesExports[] = {L"Tiles", L"PS"};
  LPCWSTR ComputeExports[] = {L"Quads", L"Entry"};
  D3D12DDI_GENERIC_PROGRAM_DESC_0108 QuadsProgram{
      L"QuadsProgram", 2, QuadsExports, 1, ProgramState};
  D3D12DDI_GENERIC_PROGRAM_DESC_0108 TilesProgram{
      L"TilesProgram", 2, TilesExports, 1, ProgramState};
  const UINT EntryGrid[3] = {1, 1, 1}, TilesGrid[3] = {2, 1, 1},
             QuadsMaxGrid[3] = {4, 1, 1}, QuadsMaxRecords = 4;
  D3D12DDI_RECORD_DISPATCH_GRID_0108 QuadsRecordGrid{0, 1, FALSE};
  std::array<D3D12DDI_NODE_0108, 3> Nodes{};
  enum : UINT { Entry, Quads, Tiles };
  feme::probe::WarpMeshLaunchNodeProperties QuadsProperties{},
      TilesProperties{};
  QuadsProperties.FinalName = {L"Quads", 0};
  QuadsProperties.InputNodeIOKind =
      D3D12DDI_NODE_IO_KIND_DISPATCH_NODE_INPUT_RECORD_0108;
  QuadsProperties.InputRecordSizeInBytes = 16;
  QuadsProperties.MaxDispatchGrid = QuadsMaxGrid;
  QuadsProperties.RecordDispatchGrid = &QuadsRecordGrid;
  TilesProperties.FinalName = {L"Tiles", 0};
  TilesProperties.ProgramEntry = TRUE;
  TilesProperties.InputNodeIOKind =
      D3D12DDI_NODE_IO_KIND_DISPATCH_NODE_INPUT_RECORD_0108;
  TilesProperties.InputRecordSizeInBytes = 16;
  TilesProperties.DispatchGrid = TilesGrid;
  auto MeshNode = [](D3D12DDI_NODE_0108 &Node, LPCWSTR Program,
                     const feme::probe::WarpMeshLaunchNodeProperties &Mesh) {
    Node.NodeType =
        static_cast<D3D12DDI_NODE_TYPE_0108>(feme::probe::WarpNodeTypeProgram);
    Node.Shader.Shader = Program;
    Node.Shader.PropertiesType =
        static_cast<D3D12DDI_NODE_PROPERTIES_TYPE_0108>(
            feme::probe::WarpProgramNodeMeshLaunch);
    Node.Shader.pBroadcastingLaunchNodeProperties = reinterpret_cast<
        const D3D12DDI_BROADCASTING_LAUNCH_NODE_PROPERTIES_0108 *>(&Mesh);
  };
  MeshNode(Nodes[Quads], L"QuadsProgram", QuadsProperties);
  MeshNode(Nodes[Tiles], L"TilesProgram", TilesProperties);
  D3D12DDI_NODE_LIST_ENTRY_0108 QuadsTarget{&Nodes[Quads], nullptr};
  D3D12DDI_NODE_OUTPUT_0108 EntryOutput{};
  EntryOutput.FinalName = {L"Quads", 0};
  EntryOutput.NodeIOKind = D3D12DDI_NODE_IO_KIND_NODE_OUTPUT_0108;
  EntryOutput.RecordSizeInBytes = 16;
  EntryOutput.pMaxRecords = &QuadsMaxRecords;
  EntryOutput.ArraySize = 1;
  EntryOutput.pOutputs = &QuadsTarget;
  D3D12DDI_BROADCASTING_LAUNCH_NODE_PROPERTIES_0108 EntryProperties{};
  EntryProperties.FinalName = {L"Entry", 0};
  EntryProperties.bProgramEntry = TRUE;
  EntryProperties.InputNodeIOKind =
      D3D12DDI_NODE_IO_KIND_DISPATCH_NODE_INPUT_RECORD_0108;
  EntryProperties.InputRecordSizeInBytes = 16;
  EntryProperties.pDispatchGrid = EntryGrid;
  EntryProperties.NumOutputs = 1;
  EntryProperties.pOutputs = &EntryOutput;
  Nodes[Entry].NodeType = D3D12DDI_NODE_TYPE_SHADER_0108;
  Nodes[Entry].Shader.Shader = L"Entry";
  Nodes[Entry].Shader.PropertiesType =
      D3D12DDI_NODE_PROPERTIES_TYPE_BROADCASTING_LAUNCH_0108;
  Nodes[Entry].Shader.pBroadcastingLaunchNodeProperties = &EntryProperties;
  D3D12DDI_NODE_LIST_ENTRY_0108 NodeList[3], Entrypoints[2];
  for (UINT I = 0; I < 3; ++I)
    NodeList[I] = {&Nodes[I], I < 2 ? &NodeList[I + 1] : nullptr};
  Entrypoints[0] = {&Nodes[Entry], &Entrypoints[1]};
  Entrypoints[1] = {&Nodes[Tiles], nullptr};
  D3D12DDI_WORK_GRAPH_DESC_0108 Graph{};
  Graph.ProgramName = L"MeshGraph";
  Graph.NumNodes = 3;
  Graph.pNodes = NodeList;
  Graph.NumEntrypoints = 2;
  Graph.pEntrypoints = Entrypoints;
  const D3D12DDI_STATE_SUBOBJECT_0054 Subobjects[] = {
      {D3D12DDI_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &LibraryDesc},
      {D3D12DDI_STATE_SUBOBJECT_TYPE_GENERIC_PROGRAM, &QuadsProgram},
      {D3D12DDI_STATE_SUBOBJECT_TYPE_GENERIC_PROGRAM, &TilesProgram},
      {D3D12DDI_STATE_SUBOBJECT_TYPE_WORK_GRAPH, &Graph}};
  auto Create = [&](D3D12DDI_STATE_OBJECT_TYPE Type, UINT Count,
                    D3D12DDI_HSTATEOBJECT_0054 &Object) {
    D3D12DDIARG_CREATE_STATE_OBJECT_0054 Args{Type, Count, Subobjects};
    Object = {Allocate(Core.pfnCalcPrivateStateObjectSize(Device, &Args))};
    return Core.pfnCreateStateObject(Device, &Args, Object, {});
  };
  UINT Refused = 0;
  auto Refuse = [&](const char *What, HRESULT Expected, auto Break) {
    auto Saved = std::make_tuple(QuadsProgram, Formats, Nodes, QuadsRecordGrid);
    D3D12DDI_STATE_OBJECT_TYPE Type = D3D12DDI_STATE_OBJECT_TYPE_EXECUTABLE;
    UINT Count = 4;
    Break(Type, Count);
    D3D12DDI_HSTATEOBJECT_0054 Object;
    HRESULT Result = Create(Type, Count, Object);
    std::tie(QuadsProgram, Formats, Nodes, QuadsRecordGrid) = Saved;
    if (SUCCEEDED(Result))
      Core.pfnDestroyStateObject(Device, Object);
    if (Expect(Result == Expected, What))
      ++Refused;
    else
      std::fprintf(stderr, "  result 0x%08lx\n", Result);
  };
  UINT Pipelines = Owner.LivePipelines;
  Refuse("refused a missing program", E_INVALIDARG,
         [&](auto &, auto &) { Nodes[Quads].Shader.Shader = L"Missing"; });
  Refuse("refused a compute export", E_INVALIDARG,
         [&](auto &, auto &) { QuadsProgram.pExports = ComputeExports; });
  Refuse("refused nine targets", E_INVALIDARG,
         [&](auto &, auto &) { Formats.NumRenderTargets = 9; });
  Refuse("refused a collection", E_INVALIDARG, [&](auto &Type, auto &Count) {
    Type = D3D12DDI_STATE_OBJECT_TYPE_COLLECTION;
    Count = 3;
  });
  Refuse("refused a grid past the record", E_INVALIDARG,
         [&](auto &, auto &) { QuadsRecordGrid.ByteOffset = 16; });
  Expect(Owner.LivePipelines == Pipelines, "refusals leave no objects");
  std::printf("ddi refused %u\n", Refused);

  D3D12DDI_HSTATEOBJECT_0054 Object;
  if (!Expect(Create(D3D12DDI_STATE_OBJECT_TYPE_EXECUTABLE, 4, Object) == S_OK,
              "state object")) {
    Core.pfnDestroyDescriptorHeap(Device, TargetHeap);
    Core.pfnDestroyDescriptorHeap(Device, Heap);
    Core.pfnDestroyRootSignature(Device, Root);
    return false;
  }
  auto Identifier = Core.pfnGetProgramIdentifier(Object, L"MeshGraph");
  D3D12DDI_WORK_GRAPH_MEMORY_REQUIREMENTS_0108 Memory{};
  Core.pfnGetWorkGraphMemoryRequirements(Object, L"MeshGraph", &Memory);
  std::printf("ddi memory min=%llu granularity=%u\n",
              static_cast<unsigned long long>(Memory.MinSizeInBytes),
              Memory.SizeGranularityInBytes);
  Expect((Identifier.OpaqueData[0] || Identifier.OpaqueData[1] ||
          Identifier.OpaqueData[2] || Identifier.OpaqueData[3]) &&
             Memory.MinSizeInBytes && Memory.MinSizeInBytes <= BackingSize,
         "program identifier and memory");

  D3D12DDIARG_CREATE_COMMAND_POOL_0040 PoolArgs{};
  D3D12DDI_HCOMMANDPOOL_0040 Pool{
      Allocate(Core.pfnCalcPrivateCommandPoolSize(Device, &PoolArgs))};
  Expect(Core.pfnCreateCommandPool(Device, &PoolArgs, Pool) == S_OK, "pool");
  struct RecordedList {
    D3D12DDI_HCOMMANDRECORDER_0040 Recorder;
    D3D12DDI_HCOMMANDLIST List;
  };
  auto MakeList = [&](UINT Flags) {
    D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 RecorderArgs{};
    RecorderArgs.QueueFlags = static_cast<D3D12DDI_COMMAND_QUEUE_FLAGS>(Flags);
    RecordedList Out{{Allocate(Core.pfnCalcPrivateCommandRecorderSize(
                         Device, &RecorderArgs))},
                     {}};
    Expect(Core.pfnCreateCommandRecorder(Device, &RecorderArgs, Out.Recorder) ==
               S_OK,
           "recorder");
    Core.pfnCommandRecorderSetCommandPoolAsTarget(Device, Out.Recorder, Pool);
    D3D12DDIARG_CREATE_COMMAND_LIST_0040 ListArgs{};
    ListArgs.NodeMask = 1;
    ListArgs.QueueFlags = RecorderArgs.QueueFlags;
    Out.List = {
        Allocate(Core.pfnCalcPrivateCommandListSize(Device, &ListArgs))};
    Expect(Core.pfnCreateCommandList(Device, &ListArgs, Out.List,
                                     {Device.pDrvPrivate}) == S_OK,
           "list");
    D3D12DDIARG_RESETCOMMANDLIST_0040 Reset{};
    Reset.hDrvCommandRecorder = Out.Recorder;
    Lists.pfnResetCommandList(Out.List, &Reset);
    return Out;
  };
  D3D12DDI_SET_PROGRAM_DESC_0108 Program{};
  Program.Type = D3D12DDI_PROGRAM_TYPE_WORK_GRAPH_0108;
  Program.WorkGraph.ProgramIdentifier = Identifier;
  Program.WorkGraph.Flags = D3D12DDI_SET_WORK_GRAPH_FLAG_INITIALIZE_0108;
  Program.WorkGraph.BackingMemory = {Backing, BackingSize};
  struct Record {
    UINT X, Y, Size, Color;
  };
  const Record EntryRecord{0, 0, 0, 0};
  const Record TileRecords[2] = {{0, 10, 2, 5}, {8, 12, 3, 6}};
  const D3D12DDI_NODE_CPU_INPUT_0108 Inputs[] = {
      {0, 1, &EntryRecord, sizeof(Record)},
      {1, 2, TileRecords, sizeof(Record)}};
  D3D12DDI_DISPATCH_GRAPH_DESC_0108 Dispatch{};
  Dispatch.Mode = D3D12DDI_DISPATCH_MODE_MULTI_NODE_CPU_INPUT_0108;
  Dispatch.MultiNodeCPUInput = {2, Inputs, sizeof(Inputs[0])};

  // Mesh nodes rasterize, so a list without the 3D flag refuses the graph.
  auto Compute = MakeList(D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE |
                          D3D12DDI_COMMAND_QUEUE_FLAG_COPY);
  Lists.pfnSetComputeRootSignature(Compute.List, Root);
  Lists.pfnSetProgram(Compute.List, &Program);
  Expect(LastError == S_OK, "compute list program");
  UINT RecordingErrors = RecordingErrorCalls;
  Lists.pfnDispatchGraph(Compute.List, &Dispatch);
  if (Expect(RecordingErrorCalls == RecordingErrors &&
                 LastError == E_INVALIDARG,
             "refused a list without the 3D flag"))
    ++Refused;
  Lists.pfnCloseCommandList(Compute.List);
  LastRecordingError = S_OK;
  LastError = S_OK;

  auto Direct = MakeList(D3D12DDI_COMMAND_QUEUE_FLAG_3D |
                         D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE |
                         D3D12DDI_COMMAND_QUEUE_FLAG_COPY);
  auto List = Direct.List;
  D3D12DDIARG_RESOURCE_BARRIER_0022 ToTarget{};
  ToTarget.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION;
  ToTarget.Transition.hResource = Target;
  ToTarget.Transition.Subresource = std::numeric_limits<UINT>::max();
  ToTarget.Transition.StateBefore = D3D12DDI_RESOURCE_STATE_COMMON;
  ToTarget.Transition.StateAfter = D3D12DDI_RESOURCE_STATE_RENDER_TARGET;
  Lists.pfnResourceBarrier(List, 1, &ToTarget);
  Lists.pfnSetDescriptorHeaps(List, 1, &Heap);
  Lists.pfnSetComputeRootSignature(List, Root);
  Lists.pfnSetComputeRootDescriptorTable(List, 0, GPU);
  Lists.pfnOMSetRenderTargets(List, 1, &RTV, FALSE, nullptr);
  const D3D12DDI_VIEWPORT Viewport{0, 0, 16, 16, 0, 1};
  Lists.pfnRsSetViewports(List, 1, &Viewport);
  const D3D12DDI_RECT Scissor{0, 0, 16, 16};
  Lists.pfnRsSetScissorRects(List, 1, &Scissor);
  // A generic program binds its pipeline like SetPipelineState; the work
  // graph's SetProgram then replaces it.
  D3D12DDI_SET_PROGRAM_DESC_0108 Generic{};
  Generic.Type = D3D12DDI_PROGRAM_TYPE_GENERIC_PIPELINE_0108;
  Generic.GenericPipeline.ProgramIdentifier =
      Core.pfnGetProgramIdentifier(Object, L"QuadsProgram");
  Expect(std::memcmp(&Generic.GenericPipeline.ProgramIdentifier, &Identifier,
                     sizeof(Identifier)) &&
             (Generic.GenericPipeline.ProgramIdentifier.OpaqueData[0] ||
              Generic.GenericPipeline.ProgramIdentifier.OpaqueData[1]),
         "generic program identifier");
  Lists.pfnSetProgram(List, &Generic);
  Expect(LastError == S_OK && LastRecordingError == S_OK, "generic program");
  Lists.pfnSetProgram(List, &Program);
  Lists.pfnDispatchGraph(List, &Dispatch);
  Lists.pfnCloseCommandList(List);
  Expect(LastError == S_OK && LastRecordingError == S_OK, "recording");
  std::printf("ddi refused total %u\n", Refused);

  D3D12DDIARG_CREATECOMMANDQUEUE_0050 QueueArgs{};
  QueueArgs.NodeMask = 1;
  QueueArgs.QueueFlags = static_cast<D3D12DDI_COMMAND_QUEUE_FLAGS>(
      D3D12DDI_COMMAND_QUEUE_FLAG_3D | D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE |
      D3D12DDI_COMMAND_QUEUE_FLAG_COPY);
  D3D12DDI_HCOMMANDQUEUE Queue{
      Allocate(Core.pfnCalcPrivateCommandQueueSize(Device, &QueueArgs))};
  D3D12DDI_HRTCOMMANDQUEUE RTQueue{};
  RTQueue.handle = Owner.RTDevice;
  if (Expect(Core.pfnCreateCommandQueue(Device, &QueueArgs, Queue, RTQueue) ==
                 S_OK,
             "queue")) {
    Queues.pfnExecuteCommandLists(Queue, 1, &List);
    Core.pfnResetCommandPool(Device, Pool);
    Core.pfnDestroyCommandQueue(Device, Queue);
    Expect(LastError == S_OK && Owner.QueueRemovalResult == S_OK, "execution");
  }
  for (const auto &Recorded : {Compute, Direct}) {
    Core.pfnDestroyCommandList(Device, Recorded.List);
    Core.pfnDestroyCommandRecorder(Device, Recorded.Recorder);
  }
  Core.pfnDestroyCommandPool(Device, Pool);
  Core.pfnDestroyStateObject(Device, Object);
  Core.pfnDestroyDescriptorHeap(Device, TargetHeap);
  Core.pfnDestroyDescriptorHeap(Device, Heap);
  Core.pfnDestroyRootSignature(Device, Root);
  return Expect(Owner.LivePipelines == Pipelines && !Owner.LiveCommandQueues &&
                    !Owner.LiveCommandPools && !Owner.LiveCommandRecorders &&
                    !Owner.LiveCommandLists && !Owner.LiveRootSignatures &&
                    !LiveContexts && !LiveFences,
                "objects released") &&
         Good;
}
#else
bool testWarpCompilerMeshNodeGraphDDIs(const std::vector<std::uint32_t> &,
                                       feme::probe::WarpDeviceState &,
                                       D3D12DDI_HRESOURCE, D3D12DDI_HRESOURCE,
                                       D3D12DDI_HRESOURCE,
                                       D3D12DDI_GPU_VIRTUAL_ADDRESS, UINT64) {
  std::fprintf(stderr, "mesh node DDIs need the preview DDI headers\n");
  return false;
}
#endif

#ifdef FEME_WARP_DDI_0122
// Records \p Count ConvertLinearAlgebraMatrix descriptions on a compute list,
// split across two calls, and executes it on a compute queue. The caller
// owns the buffers the descriptions address and checks their bytes.
bool testWarpCompilerLinearAlgebraConversionDDIs(
    feme::probe::WarpDeviceState &Owner,
    const D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115 *Descs,
    UINT Count) {
  if (LiveFences || LiveContexts || Count < 2)
    return false;
  NextFence = 0;
  for (auto &Value : FenceValues)
    Value = 0;
  LastError = S_OK;
  LastRecordingError = S_OK;
  struct Restore {
    feme::probe::WarpDeviceState &Owner;
    const D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 *UM;
    const D3DDDI_DEVICECALLBACKS *KT;
    const D3D12DDI_HRTTABLE *Tables;
    ~Restore() {
      Owner.UMCallbacks = UM;
      Owner.KTCallbacks = KT;
      Owner.CommandListTables = Tables;
    }
  } Restore{Owner, Owner.UMCallbacks, Owner.KTCallbacks,
            Owner.CommandListTables};
  D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 Callbacks = *Owner.UMCallbacks;
  Callbacks.pfnSetErrorCb = setError;
  Callbacks.pfnSetCommandListDDITableCb = setListTable;
  Callbacks.pfnSetCommandListErrorCb = setListError;
  Callbacks.pfnCreateContextVirtualCb = createQueueContext;
  Callbacks.pfnDestroyContextCb = destroyQueueContext;
  Owner.UMCallbacks = &Callbacks;
  D3D12DDI_HRTTABLE RuntimeTables[] = {{&Owner}};
  Owner.CommandListTables = RuntimeTables;
  D3DDDI_DEVICECALLBACKS KTCallbacks = *Owner.KTCallbacks;
  KTCallbacks.pfnCreateSynchronizationObject2Cb = createSync;
  KTCallbacks.pfnDestroySynchronizationObjectCb = destroySync;
  KTCallbacks.pfnSignalSynchronizationObjectFromGpuCb = signalGPU;
  KTCallbacks.pfnWaitForSynchronizationObjectFromGpuCb = waitGPU;
  KTCallbacks.pfnSignalSynchronizationObjectFromCpuCb = signalCPU;
  KTCallbacks.pfnWaitForSynchronizationObjectFromCpuCb = waitCPU;
  Owner.KTCallbacks = &KTCallbacks;
  D3D12DDI_HDEVICE Device{&Owner};
  D3D12DDI_DEVICE_FUNCS_CORE_0109 Core{};
  D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 Lists{};
  D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 Queues{};
  D3D12DDI_LINEAR_ALGEBRA_FUNCS_0115 LinAlg{};
  if (feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_DEVICE_CORE,
                                          &Core, sizeof(Core), 0) != S_OK ||
      feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D,
                                          &Lists, sizeof(Lists), 0) != S_OK ||
      feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D,
                                          &Queues, sizeof(Queues), 0) != S_OK ||
      feme::probe::fillWarpPrototypeTable(
          D3D12DDI_TABLE_TYPE_0115_LINEAR_ALGEBRA, &LinAlg, sizeof(LinAlg), 0,
          D3D12DDI_SUPPORTED_0122) != S_OK)
    return false;
  std::vector<std::unique_ptr<Storage>> Keep;
  auto Allocate = [&](SIZE_T Size) {
    Keep.push_back(std::make_unique<Storage>(Size));
    return Keep.back()->data();
  };
  bool Good = true;
  auto Expect = [&](bool Condition, const char *What) {
    if (!Condition) {
      std::fprintf(
          stderr,
          "linear algebra conversion DDIs: %s (error 0x%08lx, recording "
          "0x%08lx)\n",
          What, LastError.load(), LastRecordingError.load());
      Good = false;
    }
    return Condition;
  };
  const auto Flags = static_cast<D3D12DDI_COMMAND_QUEUE_FLAGS>(
      D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE | D3D12DDI_COMMAND_QUEUE_FLAG_COPY);
  D3D12DDIARG_CREATE_COMMAND_POOL_0040 PoolArgs{};
  D3D12DDI_HCOMMANDPOOL_0040 Pool{
      Allocate(Core.pfnCalcPrivateCommandPoolSize(Device, &PoolArgs))};
  Expect(Core.pfnCreateCommandPool(Device, &PoolArgs, Pool) == S_OK, "pool");
  D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 RecorderArgs{};
  RecorderArgs.QueueFlags = Flags;
  D3D12DDI_HCOMMANDRECORDER_0040 Recorder{
      Allocate(Core.pfnCalcPrivateCommandRecorderSize(Device, &RecorderArgs))};
  Expect(Core.pfnCreateCommandRecorder(Device, &RecorderArgs, Recorder) == S_OK,
         "recorder");
  Core.pfnCommandRecorderSetCommandPoolAsTarget(Device, Recorder, Pool);
  D3D12DDIARG_CREATE_COMMAND_LIST_0040 ListArgs{};
  ListArgs.NodeMask = 1;
  ListArgs.QueueFlags = Flags;
  D3D12DDI_HCOMMANDLIST List{
      Allocate(Core.pfnCalcPrivateCommandListSize(Device, &ListArgs))};
  Expect(Core.pfnCreateCommandList(Device, &ListArgs, List,
                                   {Device.pDrvPrivate}) == S_OK,
         "list");
  D3D12DDIARG_RESETCOMMANDLIST_0040 Reset{};
  Reset.hDrvCommandRecorder = Recorder;
  Lists.pfnResetCommandList(List, &Reset);
  // Like stock, conversions need no particular resource states, so the
  // buffers stay in COMMON. The split proves recording order across calls.
  LinAlg.pfnConvertLinearAlgebraMatrix(List, Descs, 1);
  LinAlg.pfnConvertLinearAlgebraMatrix(List, Descs + 1, Count - 1);
  Lists.pfnCloseCommandList(List);
  Expect(LastError == S_OK && LastRecordingError == S_OK, "recording");

  D3D12DDIARG_CREATECOMMANDQUEUE_0050 QueueArgs{};
  QueueArgs.NodeMask = 1;
  QueueArgs.QueueFlags = Flags;
  D3D12DDI_HCOMMANDQUEUE Queue{
      Allocate(Core.pfnCalcPrivateCommandQueueSize(Device, &QueueArgs))};
  D3D12DDI_HRTCOMMANDQUEUE RTQueue{};
  RTQueue.handle = Owner.RTDevice;
  if (Expect(Core.pfnCreateCommandQueue(Device, &QueueArgs, Queue, RTQueue) ==
                 S_OK,
             "queue")) {
    Queues.pfnExecuteCommandLists(Queue, 1, &List);
    Core.pfnResetCommandPool(Device, Pool);
    Core.pfnDestroyCommandQueue(Device, Queue);
    Expect(LastError == S_OK && Owner.QueueRemovalResult == S_OK, "execution");
  }
  Core.pfnDestroyCommandList(Device, List);
  Core.pfnDestroyCommandRecorder(Device, Recorder);
  Core.pfnDestroyCommandPool(Device, Pool);
  return Expect(!Owner.LiveCommandQueues && !Owner.LiveCommandPools &&
                    !Owner.LiveCommandRecorders && !Owner.LiveCommandLists &&
                    !LiveContexts && !LiveFences,
                "objects released") &&
         Good;
}
#endif

#ifdef FEME_WARP_DDI_0122
// The linear algebra DDIs: the feature
// version, capability answers, the function table and the matrix
// conversion.
bool testLinearAlgebraDDIs(D3D12DDI_HDEVICE Device) {
  bool Good = true;
  auto Check = [&](bool Passed, int Line) {
    if (!Passed)
      std::fprintf(stderr, "Linear algebra check at line %d failed\n", Line);
    Good &= Passed;
  };
  auto Query = [&](D3D12DDICAPS_TYPE Type, auto &Data, SIZE_T Delta = 0) {
    D3D12DDIARG_GETCAPS Args{};
    Args.Type = Type;
    Args.pData = &Data;
    Args.DataSize = UINT(sizeof(Data) - Delta);
    HRESULT Answer = E_FAIL;
    return feme::probe::warpPreviewCaps(Args, Answer) ? Answer : E_FAIL;
  };
  using DataType = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_0115;
  constexpr DataType S8 = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT8,
                     U8 = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT8,
                     S16 = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT16,
                     U16 = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT16,
                     S32 = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT32,
                     U32 = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_UINT32,
                     F16 = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT16,
                     F32 = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT32,
                     E4M3 = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E4M3FN,
                     E5M2 = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E5M2,
                     None = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_NONE;
  constexpr auto Supported =
      D3D12DDI_LINEAR_ALGEBRA_MULTIPLICATION_SUPPORT_FLAG_SUPPORTED;
  const auto EmulatedOut =
      Supported |
      D3D12DDI_LINEAR_ALGEBRA_MULTIPLICATION_SUPPORT_FLAG_EMULATED_OUTPUTS;
  const auto EmulatedIn =
      Supported |
      D3D12DDI_LINEAR_ALGEBRA_MULTIPLICATION_SUPPORT_FLAG_EMULATED_INPUTS;
  UINT32 SavedVersion = feme::probe::warpLinearAlgebraVersion();
  feme::probe::setWarpLinearAlgebraVersion(0);

  // The extended feature table reports linear algebra at DDI 0115 and later,
  // and enabling a version selects the capability layout.
  D3D12DDI_EXTENDED_FEATURES_FUNCS_0096 Features{};
  Check(feme::probe::fillWarpPrototypeTable(
            D3D12DDI_TABLE_TYPE_0096_EXTENDED_FEATURES, &Features,
            sizeof(Features), 0, D3D12DDI_SUPPORTED_0122) == S_OK,
        __LINE__);
  // Like stock's preview build, the state objects experiment (13) comes
  // first; it has one version, enabling it does nothing and its table holds
  // two functions that do nothing.
  const auto StateObjects = static_cast<D3D12DDI_FEATURE_0020>(
      feme::probe::WarpFeatureStateObjectsExperiment);
  UINT32 Count = 7;
  D3D12DDI_FEATURE_0020 Reported[2]{};
  Check(Features.pfnGetSupportedExtendedFeatures(
            Device, D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA, &Count, nullptr) ==
                S_OK &&
            Count == 2,
        __LINE__);
  Check(Features.pfnGetSupportedExtendedFeatures(
            Device, D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA, &Count, Reported) ==
                S_OK &&
            Reported[0] == StateObjects &&
            Reported[1] == D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA,
        __LINE__);
  Count = 1;
  Check(Features.pfnGetSupportedExtendedFeatures(
            Device, D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA, &Count, Reported) ==
            E_INVALIDARG,
        __LINE__);
  Reported[0] = Reported[1] = {};
  Check(Features.pfnGetSupportedExtendedFeatures(Device, StateObjects, &Count,
                                                 Reported) == S_OK &&
            Reported[0] == StateObjects && !Reported[1],
        __LINE__);
  Check(Features.pfnGetSupportedExtendedFeatures(
            Device, D3D12DDI_FEATURE_0076_PIN_RESOURCES, &Count, nullptr) ==
                S_OK &&
            Count == 0,
        __LINE__);
  UINT32 ObjectVersion = 0;
  Count = 1;
  Check(Features.pfnGetSupportedExtendedFeatureVersions(
            Device, StateObjects, &Count, &ObjectVersion) == S_OK &&
            ObjectVersion == feme::probe::WarpStateObjectsExperimentVersion &&
            Features.pfnEnableExtendedFeature(Device, StateObjects, 2) ==
                E_INVALIDARG &&
            Features.pfnEnableExtendedFeature(Device, StateObjects,
                                              ObjectVersion) == S_OK &&
            feme::probe::warpLinearAlgebraVersion() == 0,
        __LINE__);
  feme::probe::WarpStateObjectsExperimentFuncs ObjectFuncs[2]{};
  Check(feme::probe::fillWarpPrototypeTable(
            D3D12DDI_TABLE_TYPE_0110_STATE_OBJECTS_EXPERIMENT, ObjectFuncs,
            sizeof(ObjectFuncs[0]) - 1, 0,
            D3D12DDI_SUPPORTED_0122) == E_INVALIDARG &&
            !ObjectFuncs[0].pfnStateObjectFunction &&
            feme::probe::fillWarpPrototypeTable(
                D3D12DDI_TABLE_TYPE_0110_STATE_OBJECTS_EXPERIMENT, ObjectFuncs,
                sizeof(ObjectFuncs), 0, D3D12DDI_SUPPORTED_0122) == S_OK &&
            ObjectFuncs[0].pfnStateObjectFunction &&
            ObjectFuncs[0].pfnCommandListFunction &&
            !ObjectFuncs[1].pfnStateObjectFunction,
        __LINE__);
  ObjectFuncs[0].pfnStateObjectFunction({}, L"Graph", 1, 2);
  ObjectFuncs[0].pfnCommandListFunction({}, 1, 2);
  UINT32 Versions[3]{};
  Check(Features.pfnGetSupportedExtendedFeatureVersions(
            Device, D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA, &Count, nullptr) ==
                S_OK &&
            Count == 2,
        __LINE__);
  Check(Features.pfnGetSupportedExtendedFeatureVersions(
            Device, D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA, &Count, Versions) ==
                S_OK &&
            Versions[0] == D3D12DDI_FEATURE_VERSION_LINEAR_ALGEBRA_0115_1 &&
            Versions[1] == D3D12DDI_FEATURE_VERSION_LINEAR_ALGEBRA_0115_2,
        __LINE__);
  Count = 1;
  Check(Features.pfnGetSupportedExtendedFeatureVersions(
            Device, D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA, &Count, Versions) ==
            E_INVALIDARG,
        __LINE__);
  Check(Features.pfnEnableExtendedFeature(
            Device, D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA, 9) == E_INVALIDARG &&
            feme::probe::warpLinearAlgebraVersion() == 0,
        __LINE__);

  // Version 0115_1: the 0115 layout, with shape lists and minimum sizes;
  // query forms and enumeration do not exist yet.
  D3D12DDI_LINEAR_ALGEBRA_QUERY_FORMS_0115_2 Forms{};
  D3D12DDI_LINEAR_ALGEBRA_OPERATION_ENUMERATION_0115_2 Enumeration{};
  Check(Features.pfnEnableExtendedFeature(
            Device, D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA,
            D3D12DDI_FEATURE_VERSION_LINEAR_ALGEBRA_0115_1) == S_OK &&
            Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_QUERY_FORMS, Forms) ==
                E_INVALIDARG &&
            Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_OPERATION_ENUMERATION,
                  Enumeration) == E_INVALIDARG,
        __LINE__);
  D3D12DDI_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT_0115 Old{};
  Old.OperationType =
      D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_MATRIX_CONSTRUCTION;
  Old.MatrixConstruction.ComponentType = F16;
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, Old) ==
                S_OK &&
            Old.MatrixConstruction.MinM == 4 &&
            Old.MatrixConstruction.MinK == 4 &&
            Old.MatrixConstruction.MinN == 4,
        __LINE__);
  Old.MatrixConstruction.ComponentType = E4M3;
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, Old) ==
                S_OK &&
            !Old.MatrixConstruction.MinM,
        __LINE__);
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, Old,
              1) == E_UNEXPECTED,
        __LINE__);
  D3D12DDI_LINEAR_ALGEBRA_MATRIX_MULTIPLY_SHAPE_0115 Shapes[2]{};
  Old = {};
  Old.OperationType =
      D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_WAVE_MATRIX_MULTIPLY;
  Old.WaveMatrixMultiply.Inputs = {0, S8, U8, F16};
  Old.WaveMatrixMultiply.NumShapes = 2;
  Old.WaveMatrixMultiply.Shapes = Shapes;
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, Old) ==
                S_OK &&
            Old.WaveMatrixMultiply.SupportFlags == EmulatedOut &&
            Old.WaveMatrixMultiply.NumShapes == 1 && Shapes[0].M == 4 &&
            Shapes[0].K == 4 && Shapes[0].N == 4,
        __LINE__);
  Old.WaveMatrixMultiply.Inputs = {8, S8, U8, F32};
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, Old) ==
                S_OK &&
            !Old.WaveMatrixMultiply.SupportFlags &&
            !Old.WaveMatrixMultiply.NumShapes,
        __LINE__);
  Old = {};
  Old.OperationType =
      D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_THREADGROUP_MATRIX_MULTIPLY;
  Old.ThreadGroupMatrixMultiply.WaveInputs = {4, F16, F16, F32};
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, Old) ==
                S_OK &&
            Old.ThreadGroupMatrixMultiply.SupportFlags == Supported &&
            Old.ThreadGroupMatrixMultiply.MinThreadGroupSize == 4 &&
            Old.ThreadGroupMatrixMultiply.MaxThreadGroupSize == 1024 &&
            Old.ThreadGroupMatrixMultiply.PreferredThreadGroupSize == 4,
        __LINE__);
  Old.OperationType = D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115(77);
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, Old) ==
            E_INVALIDARG,
        __LINE__);

  // Version 0115_2: one shape in, a yes or no out, and every form.
  D3D12DDI_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT_0115_2 New{};
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, New) ==
            E_UNEXPECTED,
        __LINE__);
  Check(Features.pfnEnableExtendedFeature(
            Device, D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA,
            D3D12DDI_FEATURE_VERSION_LINEAR_ALGEBRA_0115_2) == S_OK &&
            Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT,
                  Old) == E_UNEXPECTED,
        __LINE__);
  const auto Both = D3D12DDI_LINEAR_ALGEBRA_QUERY_FORM_FLAG_GRANULAR |
                    D3D12DDI_LINEAR_ALGEBRA_QUERY_FORM_FLAG_ENUMERATION;
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_QUERY_FORMS, Forms) == S_OK &&
            Forms.MatrixConstruction == Both &&
            Forms.WaveMatrixMultiply == Both &&
            Forms.ThreadGroupMatrixMultiply == Both &&
            Forms.ThreadVectorMatrixMultiply == Both &&
            Forms.ThreadOuterProduct == Both &&
            Forms.AtomicAccumulateStore == Both,
        __LINE__);
  New.OperationType =
      D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_MATRIX_CONSTRUCTION;
  New.MatrixConstruction = {U16, 4, {8, 12, 16}, FALSE};
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, New) ==
                S_OK &&
            New.MatrixConstruction.Supported,
        __LINE__);
  New.MatrixConstruction = {U16, 4, {6, 4, 4}, TRUE};
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, New) ==
                S_OK &&
            !New.MatrixConstruction.Supported,
        __LINE__);
  New.MatrixConstruction = {E5M2, 4, {4, 4, 4}, TRUE};
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, New) ==
                S_OK &&
            !New.MatrixConstruction.Supported,
        __LINE__);
  New = {};
  New.OperationType =
      D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_WAVE_MATRIX_MULTIPLY;
  New.WaveMatrixMultiply.Inputs = {4, S32, U32, S32};
  New.WaveMatrixMultiply.Shape = {16, 16, 16};
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, New) ==
                S_OK &&
            New.WaveMatrixMultiply.SupportFlags == Supported,
        __LINE__);
  New.WaveMatrixMultiply.Shape = {16, 2, 16};
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, New) ==
                S_OK &&
            !New.WaveMatrixMultiply.SupportFlags,
        __LINE__);
  New = {};
  New.OperationType =
      D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_THREAD_VECTOR_MATRIX_MULTIPLY;
  New.ThreadVectorMatrixMultiply = {F16, E4M3, None, F16, {}};
  Check(
      Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, New) ==
              S_OK &&
          New.ThreadVectorMatrixMultiply.SupportFlags ==
              (EmulatedIn |
               D3D12DDI_LINEAR_ALGEBRA_MULTIPLICATION_SUPPORT_FLAG_EMULATED_OUTPUTS),
      __LINE__);
  New.ThreadVectorMatrixMultiply = {F32, F32, F32, F32, {}};
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, New) ==
                S_OK &&
            New.ThreadVectorMatrixMultiply.SupportFlags == Supported,
        __LINE__);
  for (auto Rejected :
       {D3D12DDI_LINEAR_ALGEBRA_THREAD_VECTOR_MATRIX_MULTIPLY_SUPPORT_0115{
            F32, F32, F16, F32, {}},
        D3D12DDI_LINEAR_ALGEBRA_THREAD_VECTOR_MATRIX_MULTIPLY_SUPPORT_0115{
            S8, S8, None, S8, {}},
        D3D12DDI_LINEAR_ALGEBRA_THREAD_VECTOR_MATRIX_MULTIPLY_SUPPORT_0115{
            F16, F16, None, E4M3, {}}}) {
    New.ThreadVectorMatrixMultiply = Rejected;
    New.ThreadVectorMatrixMultiply.SupportFlags = Supported;
    Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT,
                New) == S_OK &&
              !New.ThreadVectorMatrixMultiply.SupportFlags,
          __LINE__);
  }
  New = {};
  New.OperationType =
      D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_THREAD_OUTER_PRODUCT;
  New.ThreadOuterProductSupport = {F16, F32, FALSE};
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, New) ==
                S_OK &&
            New.ThreadOuterProductSupport.Supported,
        __LINE__);
  New.ThreadOuterProductSupport = {S32, F32, TRUE};
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, New) ==
                S_OK &&
            !New.ThreadOuterProductSupport.Supported,
        __LINE__);
  New = {};
  New.OperationType =
      D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_ATOMIC_ACCUMULATE_STORE;
  New.AccumulateStore = {F32, FALSE, FALSE};
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, New) ==
                S_OK &&
            New.AccumulateStore.RWByteAddressBufferSupported &&
            New.AccumulateStore.GroupSharedSupported,
        __LINE__);
  New.AccumulateStore = {U32, TRUE, TRUE};
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_MATRIX_OPERATION_SUPPORT, New) ==
                S_OK &&
            !New.AccumulateStore.RWByteAddressBufferSupported &&
            !New.AccumulateStore.GroupSharedSupported,
        __LINE__);

  // Enumeration counts every configuration and writes what fits.
  auto Enumerate = [&](D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115 Type,
                       UINT Capacity, void *Entries) {
    Enumeration = {};
    Enumeration.OperationType = Type;
    Enumeration.NumEntries = Capacity;
    Enumeration.MatrixConstruction = static_cast<
        D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONSTRUCTION_ENUMERATION_ENTRY_0115_2 *>(
        Entries);
    HRESULT Result = Query(
        D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_OPERATION_ENUMERATION, Enumeration);
    return SUCCEEDED(Result) ? Enumeration.NumEntries : ~0u;
  };
  Check(
      Enumerate(D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_MATRIX_CONSTRUCTION,
                0, nullptr) == 8 &&
          Enumerate(
              D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_WAVE_MATRIX_MULTIPLY,
              0, nullptr) == 512 &&
          Enumerate(
              D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_THREADGROUP_MATRIX_MULTIPLY,
              0, nullptr) == 512 &&
          Enumerate(
              D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_THREAD_VECTOR_MATRIX_MULTIPLY,
              0, nullptr) == 1200 &&
          Enumerate(
              D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_THREAD_OUTER_PRODUCT,
              0, nullptr) == 4 &&
          Enumerate(
              D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_ATOMIC_ACCUMULATE_STORE,
              0, nullptr) == 2,
      __LINE__);
  Check(Enumerate(D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115(77), 0,
                  nullptr) == ~0u,
        __LINE__);
  D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONSTRUCTION_ENUMERATION_ENTRY_0115_2
  Constructions[3]{};
  Constructions[2].MinWaveSize = 99;
  Check(
      Enumerate(D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_MATRIX_CONSTRUCTION,
                2, Constructions) == 8 &&
          Constructions[0].ComponentType == S16 &&
          Constructions[0].MinWaveSize == 4 &&
          Constructions[0].MaxWaveSize == 4 && Constructions[0].Shape.K == 4 &&
          Constructions[1].ComponentType == U16 &&
          Constructions[2].MinWaveSize == 99,
      __LINE__);
  std::vector<
      D3D12DDI_LINEAR_ALGEBRA_THREAD_VECTOR_MATRIX_MULTIPLY_ENUMERATION_ENTRY_0115_2>
      Vectors(1200);
  Check(
      Enumerate(
          D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_THREAD_VECTOR_MATRIX_MULTIPLY,
          1200, Vectors.data()) == 1200,
      __LINE__);
  UINT SupportedVectors = 0;
  for (const auto &Entry : Vectors)
    SupportedVectors += Entry.SupportFlags != 0;
  // Ten vector types times ten matrix types times six results, each with no
  // bias and a matching one.
  Check(SupportedVectors == 1200 && Vectors[0].VectorInputType == S16 &&
            Vectors[0].MatrixInputType == S16 &&
            Vectors[0].BiasInputType == None &&
            Vectors[0].VectorResultType == S16 &&
            Vectors[1].BiasInputType == S16 &&
            Vectors[1199].VectorInputType == E5M2 &&
            Vectors[1199].MatrixInputType == E5M2 &&
            Vectors[1199].VectorResultType == F32 &&
            Vectors[1199].SupportFlags == EmulatedIn,
        __LINE__);
  std::vector<
      D3D12DDI_LINEAR_ALGEBRA_WAVE_MATRIX_MULTIPLY_ENUMERATION_ENTRY_0115_2>
      Waves(512);
  Check(Enumerate(
            D3D12DDI_LINEAR_ALGEBRA_OPERATION_TYPE_0115_WAVE_MATRIX_MULTIPLY,
            512, Waves.data()) == 512 &&
            Waves[0].SupportFlags == EmulatedOut &&
            Waves[5].AccumulatorComponentType == F32 &&
            Waves[5].SupportFlags == Supported && Waves[511].Shape.N == 4,
        __LINE__);
  Enumeration.NumEntries = 0;
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_OPERATION_ENUMERATION,
              Enumeration, 1) == E_UNEXPECTED,
        __LINE__);

  // The function table exists only at DDI 0115 or later.
  D3D12DDI_LINEAR_ALGEBRA_FUNCS_0115 Funcs{};
  Check(feme::probe::fillWarpPrototypeTable(
            D3D12DDI_TABLE_TYPE_0115_LINEAR_ALGEBRA, &Funcs, sizeof(Funcs), 0,
            D3D12DDI_SUPPORTED_0114) == E_NOTIMPL &&
            feme::probe::fillWarpPrototypeTable(
                D3D12DDI_TABLE_TYPE_0115_LINEAR_ALGEBRA, &Funcs,
                sizeof(Funcs) - 1, 0,
                D3D12DDI_SUPPORTED_0122) == E_INVALIDARG &&
            feme::probe::fillWarpPrototypeTable(
                D3D12DDI_TABLE_TYPE_0115_LINEAR_ALGEBRA, &Funcs, sizeof(Funcs),
                0, D3D12DDI_SUPPORTED_0122) == S_OK &&
            Funcs.pfnGetLinearAlgebraMatrixConversionDestinationInfo &&
            Funcs.pfnConvertLinearAlgebraMatrix,
        __LINE__);
  // Like stock, DDI 0110 to 0114 list only the state objects experiment,
  // and publish its table, but know nothing of linear algebra.
  D3D12DDI_EXTENDED_FEATURES_FUNCS_0096 Features0110{};
  feme::probe::WarpStateObjectsExperimentFuncs Objects0110{};
  D3D12DDI_FEATURE_0020 Listed0110[2]{};
  UINT32 Count0110 = 2;
  Check(feme::probe::fillWarpPrototypeTable(
            D3D12DDI_TABLE_TYPE_0096_EXTENDED_FEATURES, &Features0110,
            sizeof(Features0110), 0, D3D12DDI_SUPPORTED_0110) == S_OK &&
            Features0110.pfnGetSupportedExtendedFeatures(
                Device, D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA, &Count0110,
                Listed0110) == S_OK &&
            Listed0110[0] == StateObjects && !Listed0110[1],
        __LINE__);
  Count0110 = 1;
  Check(
      Features0110.pfnGetSupportedExtendedFeatures(
          Device, D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA, &Count0110, nullptr) ==
              S_OK &&
          Count0110 == 1 &&
          Features0110.pfnGetSupportedExtendedFeatureVersions(
              Device, D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA, &Count0110,
              nullptr) == E_INVALIDARG &&
          Features0110.pfnEnableExtendedFeature(
              Device, D3D12DDI_FEATURE_0115_LINEAR_ALGEBRA,
              D3D12DDI_FEATURE_VERSION_LINEAR_ALGEBRA_0115_1) == E_INVALIDARG &&
          Features0110.pfnEnableExtendedFeature(
              Device, StateObjects,
              feme::probe::WarpStateObjectsExperimentVersion) == S_OK &&
          feme::probe::fillWarpPrototypeTable(
              D3D12DDI_TABLE_TYPE_0110_STATE_OBJECTS_EXPERIMENT, &Objects0110,
              sizeof(Objects0110), 0, D3D12DDI_SUPPORTED_0110) == S_OK &&
          Objects0110.pfnStateObjectFunction,
      __LINE__);

  // Destination sizes: strided layouts use the stride, optimal ones pack
  // rows to 4 bytes and store FP8 as FP16.
  auto Size = [&](D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_0115 Layout,
                  UINT Stride, UINT Rows, UINT Columns, DataType Type) {
    D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_DEST_INFO_0115 Info{
        7, Layout, Stride, Rows, Columns, Type};
    Funcs.pfnGetLinearAlgebraMatrixConversionDestinationInfo(Device, &Info);
    return Info.DestSize;
  };
  constexpr auto
      Row = D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_ROW_MAJOR,
      Column = D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_COLUMN_MAJOR,
      Mul = D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_MUL_OPTIMAL,
      Outer = D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_OUTER_PRODUCT_OPTIMAL;
  Check(Size(Row, 64, 3, 5, F32) == 192 && Size(Column, 32, 3, 5, F32) == 160 &&
            Size(Mul, 0, 3, 5, S8) == 24 && Size(Outer, 0, 3, 5, E4M3) == 36 &&
            Size(Mul, 0, 2, 3, F32) == 24 &&
            Size(D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_0115(9), 4, 4, 4, F32) ==
                0 &&
            Size(Mul, 0, 0x10000, 0x10000, F32) == UINT_MAX &&
            Size(Row, 0x80000, 0x10000, 1, F32) == UINT_MAX,
        __LINE__);
  Funcs.pfnGetLinearAlgebraMatrixConversionDestinationInfo(Device, nullptr);

  // Conversions between host buffers.
  auto Bits = [](float Value) {
    UINT32 Result;
    std::memcpy(&Result, &Value, sizeof(Result));
    return Result;
  };
  auto Info = [](DataType From,
                 D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_0115 FromLayout,
                 UINT FromStride, DataType To,
                 D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_0115 ToLayout,
                 UINT ToStride, UINT Rows, UINT Columns) {
    D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115 Result{};
    Result.DestInfo = {0, ToLayout, ToStride, Rows, Columns, To};
    Result.SrcInfo = {0, From, FromLayout, FromStride};
    return Result;
  };
  auto Convert =
      [&](const D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115 &Desc,
          const auto &Source, auto &Destination) {
        return feme::probe::convertWarpLinearAlgebraMatrix(
            Desc, Source, sizeof(Source), Destination, sizeof(Destination));
      };
  // FP32 to the narrow floats, one row each: E4M3 saturates past 448 and
  // has one NaN, E5M2 and FP16 round to infinity from the tie up.
  const UINT32 Wide[] = {Bits(448.0f),      Bits(464.0f), Bits(-1e9f),
                         0x7FC00000u,       Bits(0.25f),  Bits(1.0f / 512),
                         Bits(1.0f / 2048), Bits(-0.0f)};
  UINT8 Narrow[8]{};
  Check(Convert(Info(F32, Row, 32, E4M3, Row, 8, 1, 8), Wide, Narrow) == S_OK &&
            Narrow[0] == 0x7E && Narrow[1] == 0x7E && Narrow[2] == 0xFE &&
            Narrow[3] == 0x7F && Narrow[4] == 0x28 && Narrow[5] == 0x01 &&
            Narrow[6] == 0x00 && Narrow[7] == 0x80,
        __LINE__);
  const UINT32 Wide5[] = {Bits(57344.0f), Bits(61439.0f), Bits(61440.0f),
                          0xFF800000u,    Bits(1.5f),     Bits(1.0f / 65536),
                          Bits(1.75f),    Bits(-2.0f)};
  Check(Convert(Info(F32, Row, 32, E5M2, Row, 8, 1, 8), Wide5, Narrow) ==
                S_OK &&
            Narrow[0] == 0x7B && Narrow[1] == 0x7B && Narrow[2] == 0x7C &&
            Narrow[3] == 0xFC && Narrow[4] == 0x3E && Narrow[5] == 0x01 &&
            Narrow[6] == 0x3F && Narrow[7] == 0xC0,
        __LINE__);
  const UINT32 Wide16[] = {Bits(65504.0f), Bits(65519.0f), Bits(65520.0f),
                           Bits(1.0f / 16777216), Bits(1.0f + 1.0f / 2048)};
  UINT16 Halves[5]{};
  Check(Convert(Info(F32, Row, 20, F16, Row, 10, 1, 5), Wide16, Halves) ==
                S_OK &&
            Halves[0] == 0x7BFF && Halves[1] == 0x7BFF && Halves[2] == 0x7C00 &&
            Halves[3] == 0x0001 && Halves[4] == 0x3C00,
        __LINE__);
  // The narrow floats widen exactly; E4M3's 0x7F is NaN, not a number.
  const UINT8 FromE4M3[] = {0x7E, 0x7F, 0x01, 0xB8};
  UINT32 Widened[4]{};
  Check(Convert(Info(E4M3, Row, 4, F32, Row, 16, 1, 4), FromE4M3, Widened) ==
                S_OK &&
            Widened[0] == Bits(448.0f) &&
            (Widened[1] & 0x7FFFFFFF) > 0x7F800000 &&
            Widened[2] == Bits(1.0f / 512) && Widened[3] == Bits(-1.0f),
        __LINE__);
  // Integers saturate; floats round to nearest even and NaN becomes 0.
  const INT32 Ints[] = {-200, 300, 77, INT32_MIN};
  INT8 Bytes[4]{};
  Check(Convert(Info(S32, Row, 16, S8, Row, 4, 1, 4), Ints, Bytes) == S_OK &&
            Bytes[0] == -128 && Bytes[1] == 127 && Bytes[2] == 77 &&
            Bytes[3] == -128,
        __LINE__);
  const UINT32 Unsigned[] = {0xFFFFFFFFu, 5};
  INT16 Shorts[2]{};
  Check(Convert(Info(U32, Row, 8, S16, Row, 4, 1, 2), Unsigned, Shorts) ==
                S_OK &&
            Shorts[0] == INT16_MAX && Shorts[1] == 5,
        __LINE__);
  const UINT32 Reals[] = {Bits(2.5f), Bits(-3.5f), 0x7FC00000u, Bits(1e10f)};
  INT32 Rounded[4]{};
  Check(Convert(Info(F32, Row, 16, S32, Row, 16, 1, 4), Reals, Rounded) ==
                S_OK &&
            Rounded[0] == 2 && Rounded[1] == -4 && Rounded[2] == 0 &&
            Rounded[3] == INT32_MAX,
        __LINE__);
  UINT8 UBytes[4]{};
  Check(Convert(Info(F32, Row, 16, U8, Row, 4, 1, 4), Reals, UBytes) == S_OK &&
            UBytes[0] == 2 && UBytes[1] == 0 && UBytes[2] == 0 &&
            UBytes[3] == 255,
        __LINE__);
  // A row-major 2 x 3 matrix transposes into column-major storage.
  const UINT32 Matrix[] = {1, 2, 3, 4, 5, 6};
  UINT32 Transposed[6]{};
  Check(Convert(Info(U32, Row, 12, U32, Column, 8, 2, 3), Matrix, Transposed) ==
                S_OK &&
            Transposed[0] == 1 && Transposed[1] == 4 && Transposed[2] == 2 &&
            Transposed[3] == 5 && Transposed[4] == 3 && Transposed[5] == 6,
        __LINE__);
  // FP8 in an optimal layout is stored as FP16, with 4-byte rows.
  const UINT8 Eights[] = {0x38, 0xB8, 0x00, 0x40, 0x48, 0x00};
  UINT16 Optimal[4]{};
  Check(Convert(Info(E4M3, Row, 3, E4M3, Mul, 0, 2, 1), Eights, Optimal) ==
                S_OK &&
            Optimal[0] == 0x3C00 && Optimal[2] == 0x4000,
        __LINE__);
  // Matching row layouts copy the shorter stride of each row.
  const UINT8 Rows[] = {1, 2, 3, 4, 5, 6, 7, 8};
  UINT8 Copied[8]{};
  Check(Convert(Info(U8, Row, 4, U8, Row, 3, 2, 2), Rows, Copied) == S_OK &&
            Copied[0] == 1 && Copied[2] == 3 && Copied[3] == 5 &&
            Copied[5] == 7 && Copied[6] == 0,
        __LINE__);
  // An access outside either buffer fails and writes nothing.
  UINT32 Small[5]{9, 9, 9, 9, 9};
  Check(Convert(Info(U32, Row, 12, U32, Column, 8, 2, 3), Matrix, Small) ==
                E_INVALIDARG &&
            Small[0] == 9,
        __LINE__);
  Check(Convert(Info(U32, Row, 16, F32, Row, 12, 2, 3), Matrix, Transposed) ==
                E_INVALIDARG &&
            Convert(Info(U32, Row, 0xFFFFFFFF, U32, Row, 0xFFFFFFFF, 0xFFFFFFFF,
                         0xFFFFFFFF),
                    Matrix, Transposed) == E_INVALIDARG &&
            Convert(Info(DataType(99), Row, 4, U32, Row, 4, 1, 1), Matrix,
                    Transposed) == E_INVALIDARG,
        __LINE__);
  feme::probe::setWarpLinearAlgebraVersion(SavedVersion);
  return Good;
}

// DDI 0111-0122 tables adapt their revised entries to the 0110 ones, and the
// preview DDI headers report the versions and caps that reach them.
bool testDDIRevisions(D3D12DDI_HDEVICE Device,
                      const D3D12DDI_DEVICE_FUNCS_CORE_0109 &Core) {
  auto &Owner =
      *static_cast<feme::probe::WarpDeviceState *>(Device.pDrvPrivate);
  bool Good = true;
  auto Check = [&](bool Passed, int Line) {
    if (!Passed)
      std::fprintf(stderr, "DDI revision check at line %d failed\n", Line);
    Good &= Passed;
  };
  auto Fill = [](D3D12DDI_TABLE_TYPE Type, auto &Table, UINT64 Version,
                 SIZE_T Delta = 0, UINT Index = 0) {
    return feme::probe::fillWarpPrototypeTable(
        Type, &Table, sizeof(Table) - Delta, Index, Version);
  };
  // Each revision publishes exactly its own table size, and 0110 is
  // unchanged.
  D3D12DDI_DEVICE_FUNCS_CORE_0109 Legacy{};
  D3D12DDI_DEVICE_FUNCS_CORE_0111 Core0111{};
  D3D12DDI_DEVICE_FUNCS_CORE_0112 Core0112{};
  D3D12DDI_DEVICE_FUNCS_CORE_0113 Core0113{};
  D3D12DDI_DEVICE_FUNCS_CORE_0116 Core0116{};
  D3D12DDI_DEVICE_FUNCS_CORE_0119 Core0119{};
  D3D12DDI_DEVICE_FUNCS_CORE_0121 Core0121{};
  Check(Fill(D3D12DDI_TABLE_TYPE_DEVICE_CORE, Legacy,
             D3D12DDI_SUPPORTED_0110) == S_OK &&
            !std::memcmp(&Legacy, &Core, sizeof(Core)),
        __LINE__);
  Check(Fill(D3D12DDI_TABLE_TYPE_DEVICE_CORE, Core0111,
             D3D12DDI_SUPPORTED_0111) == S_OK &&
            Fill(D3D12DDI_TABLE_TYPE_DEVICE_CORE, Core0112,
                 D3D12DDI_SUPPORTED_0112) == S_OK &&
            Fill(D3D12DDI_TABLE_TYPE_DEVICE_CORE, Core0113,
                 D3D12DDI_SUPPORTED_0115) == S_OK &&
            Fill(D3D12DDI_TABLE_TYPE_DEVICE_CORE, Core0116,
                 D3D12DDI_SUPPORTED_0118) == S_OK &&
            Fill(D3D12DDI_TABLE_TYPE_DEVICE_CORE, Core0119,
                 D3D12DDI_SUPPORTED_0120) == S_OK &&
            Fill(D3D12DDI_TABLE_TYPE_DEVICE_CORE, Core0121,
                 D3D12DDI_SUPPORTED_0122) == S_OK,
        __LINE__);
  Check(Fill(D3D12DDI_TABLE_TYPE_DEVICE_CORE, Core0121, D3D12DDI_SUPPORTED_0122,
             1) == E_INVALIDARG &&
            Fill(D3D12DDI_TABLE_TYPE_DEVICE_CORE, Core0113,
                 D3D12DDI_SUPPORTED_0113, 1) == E_INVALIDARG,
        __LINE__);
  Check(Core0121.pfnDestroyFence == Core.pfnDestroyFence &&
            Core0121.pfnCreateFence != nullptr &&
            Core0121.pfnGetTextureLayouts != nullptr &&
            Core0121.pfnGetApplicationSpecificDriverStateBlobSize != nullptr,
        __LINE__);
  D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 Lists{}, Lists0113{};
  D3D12DDI_COMMAND_LIST_FUNCS_3D_0114 Lists0122{};
  Check(Fill(D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D, Lists,
             D3D12DDI_SUPPORTED_0110) == S_OK &&
            Fill(D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D, Lists0113,
                 D3D12DDI_SUPPORTED_0113) == S_OK &&
            !std::memcmp(&Lists, &Lists0113, sizeof(Lists)),
        __LINE__);
  Check(Fill(D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D, Lists0122,
             D3D12DDI_SUPPORTED_0122, 0, 1) == S_OK &&
            Fill(D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D, Lists0122,
                 D3D12DDI_SUPPORTED_0122, 0, 2) == E_INVALIDARG &&
            Fill(D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D, Lists0122,
                 D3D12DDI_SUPPORTED_0122, 1) == E_INVALIDARG,
        __LINE__);
  if (!Good)
    return false;

  // Resources: no GUID layouts, so a GUID layout is invalid and an ordinary
  // 0111 description matches its 0109 answer.
  UINT NumGuids = 5;
  Core0121.pfnGetTextureLayouts(Device, nullptr, {}, {}, &NumGuids, nullptr);
  Check(NumGuids == 0, __LINE__);
  D3D12DDIARG_CREATERESOURCE_0111 Buffer{};
  Buffer.ResourceType = D3D12DDI_RT_BUFFER;
  Buffer.Width = 4096;
  Buffer.Height = Buffer.DepthOrArraySize = Buffer.MipLevels = 1;
  Buffer.SampleDesc.Count = 1;
  Buffer.Layout = D3D12DDI_TL_ROW_MAJOR;
  D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 Revised{}, Original{};
  LastError = S_OK;
  Core0121.pfnCheckResourceAllocationInfo(
      Device, &Buffer, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1,
      &Revised);
  Core.pfnCheckResourceAllocationInfo(
      Device,
      reinterpret_cast<const D3D12DDIARG_CREATERESOURCE_0109 *>(&Buffer),
      D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1, &Original);
  Check(LastError == S_OK && Revised.ResourceDataSize >= 4096 &&
            Revised.ResourceDataSize == Original.ResourceDataSize &&
            Revised.ResourceDataAlignment == Original.ResourceDataAlignment,
        __LINE__);
  Buffer.Layout = D3D12DDI_TL_GUID;
  Core0121.pfnCheckResourceAllocationInfo(
      Device, &Buffer, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1,
      &Revised);
  Check(LastError == E_INVALIDARG, __LINE__);
  LastError = S_OK;
  Check(
      !Core0121.pfnCalcPrivateHeapAndResourceSizes(Device, nullptr, &Buffer, {})
              .Resource &&
          LastError == E_INVALIDARG,
      __LINE__);
  LastError = S_OK;
  Check(Core0121.pfnCreateHeapAndResource(Device, nullptr, {}, {}, &Buffer,
                                          nullptr, {}, {}) == E_INVALIDARG,
        __LINE__);
  Check(Core0121.pfnGetApplicationSpecificDriverBlobStatus(Device) ==
                D3D12DDI_APPLICATION_SPECIFIC_DRIVER_BLOB_UNKNOWN &&
            !Core0121.pfnGetApplicationSpecificDriverStateBlobSize(Device),
        __LINE__);

  // Fences: monitored fences reach the 0110 path; native fences are not
  // reported, so they are not implemented.
  D3D12DDIARG_CREATE_FENCE_0116 Fence{};
  Fence.FenceType = D3D12DDI_FENCE_TYPE_MONITORED;
  Fence.MonitoredFenceArgs.FenceValue.BaseAddress = 16;
  Fence.MonitoredFenceArgs.Flags = D3D12DDI_FENCE_FLAG_BOTTOM_OF_PIPE;
  D3D12DDI_HFENCE FenceHandle{};
  UINT LiveBefore = Owner.LiveFences;
  D3D12DDIARG_CREATE_FENCE Monitored{1, &Fence.MonitoredFenceArgs};
  LastError = S_OK;
  Check(Core0121.pfnCalcPrivateFenceSize(Device, &Fence) ==
                Core.pfnCalcPrivateFenceSize(Device, &Monitored) &&
            Core0121.pfnCreateFence(Device, FenceHandle, {}, &Fence) == S_OK &&
            Owner.LiveFences == LiveBefore + 1 && LastError == S_OK,
        __LINE__);
  Core0121.pfnDestroyFence(Device, FenceHandle);
  Check(Owner.LiveFences == LiveBefore && LastError == S_OK, __LINE__);
  D3D12DDIARG_CREATE_FENCE_0112 Native{};
  Native.FenceType = D3D12DDI_FENCE_TYPE_NATIVE;
  Check(Core0112.pfnCreateFence(Device, FenceHandle, {}, &Native) ==
                E_NOTIMPL &&
            Owner.LiveFences == LiveBefore,
        __LINE__);
  Check(!Core0112.pfnCalcPrivateFenceSize(Device, &Native) &&
            LastError == E_NOTIMPL,
        __LINE__);
  LastError = S_OK;

  // Views at a byte offset validate as element views do; the mesh node graph
  // test executes them.
  D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0121 UAV{};
  UAV.ResourceDimension = D3D12DDI_RD_BUFFER_BYTE_OFFSET_0121;
  UAV.Format = DXGI_FORMAT_UNKNOWN;
  UAV.BufferByteOffset.StructureByteStride = 6;
  Core0121.pfnCreateUnorderedAccessView(Device, &UAV, {});
  Check(LastError == E_INVALIDARG, __LINE__);
  LastError = S_OK;
  D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 SRV{};
  SRV.ResourceDimension = D3D12DDI_RD_BUFFER_BYTE_OFFSET_0121;
  SRV.Format = DXGI_FORMAT_R32_TYPELESS;
  SRV.BufferByteOffset.Flags = D3D12DDI_BUFFER_SRV_FLAGS(2);
  SRV.Shader4ComponentMapping = FeMeWarpDefaultComponentMapping;
  Core0121.pfnCreateShaderResourceView(Device, &SRV, {});
  Check(LastError == E_INVALIDARG, __LINE__);
  LastError = S_OK;

  UINT64 Versions[16]{};
  D3D12DDI_SHADER_MODEL Models[16]{};
  UINT NumModels = 16;
  D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 ModelData{&NumModels, Models};
  D3D12DDIARG_GETCAPS Caps{};
  Caps.Type = D3D12DDICAPS_TYPE_0011_SHADER_MODELS;
  Caps.pData = &ModelData;
  Caps.DataSize = sizeof(ModelData);
  HRESULT Result = S_OK;
  // With the preview DDI headers the versions and caps are the preview
  // stock's by default. OPTIONS1's work graphs tier: 1.1, with mesh nodes.
  Check(feme::probe::warpWorkGraphsTier() == 11 &&
            feme::probe::warpSupportedDDIVersions(nullptr, 0) == 12 &&
            feme::probe::warpSupportedDDIVersions(Versions, 16) == 12 &&
            Versions[0] == D3D12DDI_SUPPORTED_0110 &&
            Versions[10] == D3D12DDI_SUPPORTED_0120 &&
            Versions[11] == D3D12DDI_SUPPORTED_0122,
        __LINE__);
  Check(feme::probe::warpPreviewCaps(Caps, Result) && Result == S_OK &&
            NumModels == 12 &&
            Models[9] == D3D12DDI_SHADER_MODEL_6_8_RELEASE_0108 &&
            Models[10] == D3D12DDI_SHADER_MODEL_6_9_RELEASE_0120 &&
            Models[11] == D3D12DDI_SHADER_MODEL_6_10_RELEASE_0120,
        __LINE__);
  NumModels = 11;
  Check(feme::probe::warpPreviewCaps(Caps, Result) &&
            Result == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) &&
            NumModels == 12,
        __LINE__);
  auto Query = [&](D3D12DDICAPS_TYPE Type, auto &Data, SIZE_T Delta = 0) {
    D3D12DDIARG_GETCAPS Args{};
    Args.Type = Type;
    Args.pData = &Data;
    Args.DataSize = UINT(sizeof(Data) - Delta);
    HRESULT Answer = E_FAIL;
    return feme::probe::warpPreviewCaps(Args, Answer) ? Answer : E_FAIL;
  };
  D3D12DDI_OPTIONS_DATA_0122 Options{};
  D3D12DDI_FEATURE_DATA_DEBUG_BREAK_0122 Break{TRUE, TRUE, TRUE};
  D3D12DDI_OPTIONS_DATA_0118 Reorder{TRUE};
  D3D12DDI_LINEAR_ALGEBRA_TIER_0115 LinAlg = D3D12DDI_LINEAR_ALGEBRA_TIER_1_0;
  D3D12DDI_VARIABLE_GROUPSHARED_LIMITS_DATA Shared{};
  D3D12DDICAPS_NATIVE_FENCE_SUPPORT_DATA_0112 NativeFence{TRUE};
  D3D12DDI_TIGHT_ALIGNMENT_TIER_DATA_0111 Tight{};
  Check(Query(D3D12DDICAPS_TYPE_OPTIONS_0122, Options) == S_OK &&
            Options.Max1DDispatchSize == UINT32_MAX &&
            Options.Max1DDispatchMeshSize == UINT32_MAX &&
            Options.ViewCreationByteOffsetSupported,
        __LINE__);
  Check(Query(D3D12DDICAPS_TYPE_OPTIONS_0122, Options, 1) == E_UNEXPECTED,
        __LINE__);
  Check(Query(D3D12DDICAPS_TYPE_DEBUG_BREAK, Break) == S_OK &&
            !Break.HaltSupported && !Break.LiveDebuggingSupported &&
            !Break.CpuSupported,
        __LINE__);
  Check(Query(D3D12DDICAPS_TYPE_OPTIONS_0118, Reorder) == S_OK &&
            !Reorder.ShaderExecutionReorderingActuallyReorders,
        __LINE__);
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_TIER, LinAlg) == S_OK &&
            LinAlg == D3D12DDI_LINEAR_ALGEBRA_TIER_1_0,
        __LINE__);
  Check(Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_TIER, LinAlg, 1) == E_UNEXPECTED,
        __LINE__);
  Good &= testLinearAlgebraDDIs(Device);
  Check(Query(D3D12DDICAPS_TYPE_VARIABLE_GROUPSHARED_LIMITS, Shared) == S_OK &&
            Shared.MaxGroupSharedMemoryPerGroupCS == 65536 &&
            Shared.MaxGroupSharedMemoryPerGroupAS == 65536 &&
            Shared.MaxGroupSharedMemoryPerGroupMS == 65536,
        __LINE__);
  Check(Query(D3D12DDICAPS_TYPE_0112_NATIVE_FENCE_SUPPORT, NativeFence) ==
                S_OK &&
            !NativeFence.NativeGpuFenceSupported,
        __LINE__);
  Check(Query(D3D12DDICAPS_TYPE_TIGHT_ALIGNMENT_TIER_0111, Tight) == S_OK &&
            Tight.SupportTier == D3D12DDI_TIGHT_ALIGNMENT_TIER_NOT_SUPPORTED,
        __LINE__);
  Check(Query(D3D12DDICAPS_TYPE_D3D12_OPTIONS, Options) == E_FAIL, __LINE__);
  return Good;
}

namespace {
// One W8 capability: the preview stock's answer from its source, FeMe's live
// DDI answer, the acceptance-list row, and for a deviation the accepted
// reason recorded in the report's deviations.
struct W8Cap {
  const char *Name;
  std::uint64_t Stock, FeMe;
  const char *Row;
  bool Accepted;
};

struct W8Row {
  const char *Row, *Status;
};

// Every W8 acceptance-list row and its closing status. F3 is blocked on the
// preview runtime (W8-D3).
constexpr W8Row W8Rows[] = {
    {"A1", "covered"}, {"A2", "covered"},  {"A3", "covered"},
    {"A4", "covered"}, {"B1", "covered"},  {"B2", "covered"},
    {"B3", "covered"}, {"B4", "covered"},  {"B5", "covered"},
    {"B6", "covered"}, {"B7", "covered"},  {"B8", "covered"},
    {"B9", "covered"}, {"B10", "covered"}, {"C1", "covered"},
    {"C2", "covered"}, {"C3", "covered"},  {"D1", "covered"},
    {"D2", "covered"}, {"D3", "covered"},  {"E1", "covered"},
    {"F1", "covered"}, {"F2", "covered"},  {"F3", "blocked W8-D3"},
};

// Observable differences from the preview stock that the W8 rows accept.
constexpr W8Row W8AcceptedDeviations[] = {
    {"A1", "DDI 0123 to 0129 (user-mode submission, fence barriers, tile "
           "mapping execution, driver-reported messages) carry no shader "
           "model 6.9 or 6.10 feature; FeMe advertises up to 0122 and the "
           "runtime negotiates within it"},
    {"A3", "tight alignment: stock tier 1, FeMe not supported; resources "
           "keep their standard alignment"},
    {"A3", "GUID texture layouts: stock tier 1, FeMe not supported; "
           "textures keep FeMe's own layouts"},
    {"A3", "dump files: stock tier 2, FeMe not supported"},
    {"A3", "DEBUG_BREAK: stock reports CPU breaks outside its SoftGPU mode; "
           "FeMe lowers DebugBreak to a no-op (B6) and reports no mode"},
    {"A3", "native fences: stock follows the kernel driver's native fence "
           "cap; FeMe reports not supported and refuses native fences"},
    {"A3", "the 0119 MLIR compute-graph caps of stock's experiment are not "
           "answered"},
    {"C2", "conversion sizes saturate where stock wraps at 32 bits; FeMe also "
           "bounds-checks ranges and refuses invalid enums at record time"},
    {"C3", "the thread-scope 0115_3 and 0115_4 structures are missing from "
           "the preview headers and are not answered"},
    {"D2", "ShaderExecutionReorderingActuallyReorders: stock TRUE, FeMe "
           "FALSE; MaybeReorderThread does not reorder, which the "
           "specification allows, so FeMe reports it honestly"},
    {"D3", "opacity micromaps: FeMe applies the OMM state, then the "
           "force-opacity flags and opacity culls in specification order; "
           "stock tests the OMM after its opacity culls, which differs only "
           "for cull flags combined with OMMs"},
    {"D3", "the pre-6.9 ray query OMM flags: stock bakes them into each "
           "collection's shaders at compile time; FeMe applies the flags of "
           "the merged state object or pipeline at dispatch"},
    {"W8-D3", "no stock twin and no public-API 6.9/6.10 execution: the "
              "preview runtime needs Developer Mode (F3)"},
};

std::string w8Hex(std::uint64_t Value) {
  char Text[32];
  std::snprintf(Text, sizeof(Text), "\"0x%llx\"",
                static_cast<unsigned long long>(Value));
  return Text;
}
} // namespace

// Generates the W8 gap report from FeMe's live DDI answers and the preview
// stock's source answers, checks that every deviation is accepted and every
// row but F3 covered, and compares the report with the checked-in JSON at
// Path. FEME_GAP_REPORT_WRITE names a file to write the generated report to.
bool testWarpGapReportW8(const char *Path) {
  auto Query = [](D3D12DDICAPS_TYPE Type, auto &Data) {
    D3D12DDIARG_GETCAPS Args{};
    Args.Type = Type;
    Args.pData = &Data;
    Args.DataSize = UINT(sizeof(Data));
    HRESULT Answer = E_FAIL;
    return feme::probe::warpPreviewCaps(Args, Answer) && Answer == S_OK;
  };
  constexpr std::uint64_t NoAnswer = ~0ull;
  UINT64 Versions[32]{};
  UINT32 NumVersions = feme::probe::warpSupportedDDIVersions(Versions, 32);
  std::uint64_t Highest =
      NumVersions ? (Versions[NumVersions - 1] >> 16) & 0xffff : NoAnswer;
  D3D12DDI_SHADER_MODEL Models[16]{};
  UINT NumModels = 16;
  D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 ModelData{&NumModels, Models};
  bool HaveModels = Query(D3D12DDICAPS_TYPE_0011_SHADER_MODELS, ModelData);
  D3D12DDI_OPTIONS_DATA_0122 Options{};
  bool HaveOptions = Query(D3D12DDICAPS_TYPE_OPTIONS_0122, Options);
  D3D12DDI_VARIABLE_GROUPSHARED_LIMITS_DATA Shared{};
  bool HaveShared =
      Query(D3D12DDICAPS_TYPE_VARIABLE_GROUPSHARED_LIMITS, Shared);
  D3D12DDI_OPTIONS_DATA_0118 Reorder{};
  bool HaveReorder = Query(D3D12DDICAPS_TYPE_OPTIONS_0118, Reorder);
  D3D12DDI_LINEAR_ALGEBRA_TIER_0115 LinAlg{};
  bool HaveLinAlg = Query(D3D12DDICAPS_TYPE_LINEAR_ALGEBRA_TIER, LinAlg);
  D3D12DDI_TIGHT_ALIGNMENT_TIER_DATA_0111 Tight{};
  bool HaveTight = Query(D3D12DDICAPS_TYPE_TIGHT_ALIGNMENT_TIER_0111, Tight);
  D3D12DDI_GUID_TEXTURE_LAYOUT_TIER_DATA_0111 Guid{};
  bool HaveGuid = Query(D3D12DDICAPS_TYPE_GUID_TEXTURE_LAYOUT_TIER_0111, Guid);
  D3D12DDI_FEATURE_DATA_DUMP_FILE_0121 Dump{};
  bool HaveDump = Query(D3D12DDI_CAPS_TYPE_DUMP_FILE, Dump);
  D3D12DDI_FEATURE_DATA_DEBUG_BREAK_0122 Break{};
  bool HaveBreak = Query(D3D12DDICAPS_TYPE_DEBUG_BREAK, Break);
  D3D12DDI_FEATURE_DATA_APPLICATION_SPECIFIC_DRIVER_STATE_113 AppState{};
  bool HaveAppState =
      Query(D3D12DDI_APPLICATION_SPECIFIC_DRIVER_STATE_113, AppState);
  auto Live = [&](bool Have, std::uint64_t Value) {
    return Have ? Value : NoAnswer;
  };
  const W8Cap Caps[] = {
      {"DDI.HighestSupportedVersion", 129, Highest, "A1", true},
      {"SHADER_MODELS.Highest", D3D12DDI_SHADER_MODEL_6_10_RELEASE_0120,
       Live(HaveModels && NumModels, Models[NumModels ? NumModels - 1 : 0]),
       "A2", false},
      {"OPTIONS_0122.Max1DDispatchSize", UINT32_MAX,
       Live(HaveOptions, Options.Max1DDispatchSize), "A3", false},
      {"OPTIONS_0122.Max1DDispatchMeshSize", UINT32_MAX,
       Live(HaveOptions, Options.Max1DDispatchMeshSize), "A3", false},
      {"OPTIONS_0122.ViewCreationByteOffsetSupported", 1,
       Live(HaveOptions, Options.ViewCreationByteOffsetSupported), "A3", false},
      {"VARIABLE_GROUPSHARED_LIMITS.MaxGroupSharedMemoryPerGroupCS", 65536,
       Live(HaveShared, Shared.MaxGroupSharedMemoryPerGroupCS), "A3", false},
      {"VARIABLE_GROUPSHARED_LIMITS.MaxGroupSharedMemoryPerGroupAS", 65536,
       Live(HaveShared, Shared.MaxGroupSharedMemoryPerGroupAS), "A3", false},
      {"VARIABLE_GROUPSHARED_LIMITS.MaxGroupSharedMemoryPerGroupMS", 65536,
       Live(HaveShared, Shared.MaxGroupSharedMemoryPerGroupMS), "A3", false},
      {"APPLICATION_SPECIFIC_DRIVER_STATE.Supported", 0,
       Live(HaveAppState, AppState.Supported), "A3", false},
      {"TIGHT_ALIGNMENT_TIER.SupportTier", D3D12DDI_TIGHT_ALIGNMENT_TIER_1,
       Live(HaveTight, Tight.SupportTier), "A3", true},
      {"GUID_TEXTURE_LAYOUT_TIER.GuidTextureLayoutTier",
       D3D12DDI_GUID_TEXTURE_LAYOUT_TIER_1,
       Live(HaveGuid, Guid.GuidTextureLayoutTier), "A3", true},
      {"DUMP_FILE.DumpFileTier", D3D12DDI_DUMP_FILE_TIER_2,
       Live(HaveDump, Dump.DumpFileTier), "A3", true},
      {"DEBUG_BREAK.CpuSupported", 1, Live(HaveBreak, Break.CpuSupported), "A3",
       true},
      {"DEBUG_BREAK.HaltSupported", 0, Live(HaveBreak, Break.HaltSupported),
       "A3", false},
      {"DEBUG_BREAK.LiveDebuggingSupported", 0,
       Live(HaveBreak, Break.LiveDebuggingSupported), "A3", false},
      {"LINEAR_ALGEBRA_TIER", D3D12DDI_LINEAR_ALGEBRA_TIER_1_0,
       Live(HaveLinAlg, LinAlg), "C3", false},
      {"OPTIONS_0118.ShaderExecutionReorderingActuallyReorders", 1,
       Live(HaveReorder, Reorder.ShaderExecutionReorderingActuallyReorders),
       "D2", true},
      {"OPTIONS1.WorkGraphsTier", 11, feme::probe::warpWorkGraphsTier(), "E1",
       false},
  };
  bool Good = true;
  std::string Report =
      "{\n"
      "  \"schema\": \"feme-warp-w8-gap-report/1\",\n"
      "  \"generator\": \"feme-warp-compiler-test --ddi-gap-report-w8; set "
      "FEME_GAP_REPORT_WRITE to a path to regenerate\",\n"
      "  \"stock\": \"preview d3d10warp.dll 1.65535.20-preview, answers from "
      "its source (UMDriver/Adapter.cpp)\",\n"
      "  \"capabilities\": [\n";
  for (size_t I = 0; I < std::size(Caps); ++I) {
    const W8Cap &C = Caps[I];
    bool Deviates = C.FeMe != C.Stock;
    const char *Status = Deviates ? "accepted-deviation" : "matches-stock";
    if (Deviates != C.Accepted || C.FeMe == NoAnswer) {
      std::fprintf(stderr, "W8 gap report %s: FeMe 0x%llx, stock 0x%llx, %s\n",
                   C.Name, static_cast<unsigned long long>(C.FeMe),
                   static_cast<unsigned long long>(C.Stock),
                   Deviates ? "deviation not accepted"
                            : "accepted deviation now matches stock");
      Good = false;
    }
    Report += std::string("    {\"name\": \"") + C.Name +
              "\", \"feme\": " + w8Hex(C.FeMe) +
              ", \"stock\": " + w8Hex(C.Stock) + ", \"status\": \"" + Status +
              "\", \"row\": \"" + C.Row + "\"}";
    Report += I + 1 < std::size(Caps) ? ",\n" : "\n";
  }
  Report += "  ],\n  \"rows\": [\n";
  for (size_t I = 0; I < std::size(W8Rows); ++I) {
    const W8Row &R = W8Rows[I];
    bool Expected = std::strcmp(R.Row, "F3") == 0
                        ? std::strcmp(R.Status, "blocked W8-D3") == 0
                        : std::strcmp(R.Status, "covered") == 0;
    if (!Expected) {
      std::fprintf(stderr, "W8 gap report: row %s is %s\n", R.Row, R.Status);
      Good = false;
    }
    Report += std::string("    {\"row\": \"") + R.Row + "\", \"status\": \"" +
              R.Status + "\"}";
    Report += I + 1 < std::size(W8Rows) ? ",\n" : "\n";
  }
  Report += "  ],\n  \"acceptedDeviations\": [\n";
  for (size_t I = 0; I < std::size(W8AcceptedDeviations); ++I) {
    const W8Row &D = W8AcceptedDeviations[I];
    Report += std::string("    {\"row\": \"") + D.Row +
              "\", \"deviation\": \"" + D.Status + "\"}";
    Report += I + 1 < std::size(W8AcceptedDeviations) ? ",\n" : "\n";
  }
  Report += "  ]\n}\n";

  char Write[MAX_PATH];
  DWORD WriteLength =
      GetEnvironmentVariableA("FEME_GAP_REPORT_WRITE", Write, MAX_PATH);
  if (WriteLength && WriteLength < MAX_PATH) {
    std::FILE *File = nullptr;
    if (fopen_s(&File, Write, "wb") || !File) {
      std::fprintf(stderr, "Write %s failed\n", Write);
      return false;
    }
    std::fwrite(Report.data(), 1, Report.size(), File);
    std::fclose(File);
    std::printf("W8 gap report written to %s\n", Write);
  }
  std::string Checked;
  std::FILE *Input = nullptr;
  if (fopen_s(&Input, Path, "rb") || !Input) {
    std::fprintf(stderr, "Open %s failed\n", Path);
    return false;
  }
  char Chunk[4096];
  size_t Read;
  while ((Read = std::fread(Chunk, 1, sizeof(Chunk), Input)) != 0)
    Checked.append(Chunk, Read);
  std::fclose(Input);
  Checked.erase(std::remove(Checked.begin(), Checked.end(), '\r'),
                Checked.end());
  if (Checked != Report) {
    std::fprintf(stderr,
                 "W8 gap report: %s differs from the generated "
                 "report:\n%s",
                 Path, Report.c_str());
    Good = false;
  }
  if (Good)
    std::printf("W8 gap report: %zu capabilities, %zu rows, %zu accepted "
                "deviations match %s\n",
                std::size(Caps), std::size(W8Rows),
                std::size(W8AcceptedDeviations), Path);
  return Good;
}
#else
bool testWarpGapReportW8(const char *) {
  std::fprintf(stderr, "the W8 gap report needs the preview DDI headers\n");
  return false;
}
#endif

bool testWarpCompilerDDIs(const std::vector<std::uint32_t> &Tokens) {
  if (!testKernelQueueOrdering())
    return false;
  NextFence = LiveFences = 0;
  LiveContexts = 0;
  FenceValues[0] = FenceValues[1] = 0;
  feme::probe::WarpDeviceState Owner, Other;
  D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 Callbacks{};
  Callbacks.pfnSetErrorCb = setError;
  Callbacks.pfnCreateContextVirtualCb = createQueueContext;
  Callbacks.pfnDestroyContextCb = destroyQueueContext;
  Callbacks.pfnSetCommandListDDITableCb = setListTable;
  Callbacks.pfnSetCommandListErrorCb = setListError;
  Owner.UMCallbacks = Other.UMCallbacks = &Callbacks;
  Owner.RTDevice = &Owner;
  D3DDDI_DEVICECALLBACKS KTCallbacks{};
  KTCallbacks.pfnCreateSynchronizationObject2Cb = createSync;
  KTCallbacks.pfnDestroySynchronizationObjectCb = destroySync;
  KTCallbacks.pfnSignalSynchronizationObjectFromGpuCb = signalGPU;
  KTCallbacks.pfnWaitForSynchronizationObjectFromGpuCb = waitGPU;
  KTCallbacks.pfnSignalSynchronizationObjectFromCpuCb = signalCPU;
  KTCallbacks.pfnWaitForSynchronizationObjectFromCpuCb = waitCPU;
  Owner.KTCallbacks = &KTCallbacks;
  D3D12DDI_HRTTABLE RuntimeTables[2] = {{&Owner}, {&Other}};
  Owner.CommandListTables = Other.CommandListTables = RuntimeTables;
  Other.RTDevice = &Other;
  D3D12DDI_HDEVICE Device{&Owner}, OtherDevice{&Other};
  D3D12DDI_DEVICE_FUNCS_CORE_0109 Core{};
  if (feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_DEVICE_CORE,
                                          &Core, sizeof(Core), 0) != S_OK)
    return false;
  D3D12DDI_FENCE FenceDesc{};
  FenceDesc.FenceValue.BaseAddress = 16;
  FenceDesc.Flags = D3D12DDI_FENCE_FLAG_BOTTOM_OF_PIPE;
  D3D12DDIARG_CREATE_FENCE FenceArgs{1, &FenceDesc};
  D3D12DDI_HFENCE Fence{};
  UINT64 FenceLimit = 0, BeforeFences = 0, Charged = 0;
  if (feme::probe::getWarpMemoryBudget(FenceLimit, BeforeFences) != S_OK ||
      BeforeFences > FenceLimit)
    return false;
  {
    feme::probe::WarpMemoryReservation Pending;
    if (BeforeFences < FenceLimit &&
        Pending.reserve(FenceLimit - BeforeFences) != S_OK)
      return false;
    if (Core.pfnCalcPrivateFenceSize(Device, &FenceArgs) || LastError != S_OK ||
        Core.pfnCreateFence(Device, Fence, &FenceArgs) != S_OK ||
        Core.pfnCreateFence(Device, Fence, &FenceArgs) != S_OK ||
        Core.pfnCreateFence(OtherDevice, Fence, &FenceArgs) != S_OK ||
        Owner.LiveFences != 2 || Other.LiveFences != 1)
      return false;
    Core.pfnDestroyFence(OtherDevice, Fence);
    if (LastError != S_OK || Other.LiveFences || Owner.LiveFences != 2)
      return false;
    Core.pfnDestroyFence(OtherDevice, Fence);
    if (LastError != E_INVALIDARG || Owner.LiveFences != 2)
      return false;
    LastError = S_OK;
    Core.pfnDestroyFence(Device, Fence);
    if (LastError != S_OK || Owner.LiveFences != 1)
      return false;
    Core.pfnDestroyFence(Device, Fence);
    if (LastError != S_OK || Owner.LiveFences)
      return false;
    Core.pfnDestroyFence(Device, Fence);
    if (LastError != E_INVALIDARG || Owner.LiveFences ||
        Core.pfnCreateFence({}, Fence, &FenceArgs) != E_INVALIDARG ||
        feme::probe::getWarpMemoryBudget(FenceLimit, Charged) != S_OK ||
        Charged != FenceLimit)
      return false;
  }
  if (feme::probe::getWarpMemoryBudget(FenceLimit, Charged) != S_OK ||
      Charged != BeforeFences)
    return false;
  FenceDesc.FenceValue.BaseAddress = 1;
  if (Owner.LiveFences ||
      Core.pfnCreateFence(Device, Fence, &FenceArgs) != E_INVALIDARG)
    return false;
  FenceDesc.FenceValue.BaseAddress = 16;
  FenceArgs.FenceCount = 2;
  if (Core.pfnCalcPrivateFenceSize(Device, &FenceArgs) ||
      LastError != E_INVALIDARG)
    return false;
  LastError = S_OK;
  D3D12DDI_ROOT_SIGNATURE_0100 RootDesc{};
  D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 RootArgs{};
  RootArgs.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_2;
  RootArgs.pRootSignature_1_2 = &RootDesc;
  RootArgs.NodeMask = 1;
  Storage RootStorage(Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs));
  D3D12DDI_HROOTSIGNATURE Root{RootStorage.data()};
  if (Core.pfnCreateRootSignature(Device, &RootArgs, Root) != S_OK)
    return false;
  D3D12DDIARG_CREATE_SHADER_0026 ShaderArgs{};
  ShaderArgs.hRootSignature = Root;
  ShaderArgs.pShaderCode = Tokens.data();
  SIZE_T Size = Core.pfnCalcPrivateShaderSize(Device, &ShaderArgs);
  if (!Size)
    return false;
  Storage ShaderStorage(Size);
  D3D12DDI_HSHADER Shader{ShaderStorage.data()};
  bool Compute = (Tokens[0] >> 16) == 5;
  auto Create =
      Compute ? Core.pfnCreateComputeShader : Core.pfnCreateVertexShader;
  auto WrongStage =
      Compute ? Core.pfnCreateVertexShader : Core.pfnCreateComputeShader;
  std::memset(ShaderStorage.data(), 0x5a, Size);
  WrongStage(Device, &ShaderArgs, Shader);
  bool Good = LastError == E_INVALIDARG && Owner.LiveCompiledShaders == 0;
  for (SIZE_T I = 0; I < Size; ++I)
    Good &= static_cast<unsigned char *>(ShaderStorage.data())[I] == 0x5a;
  {
    UINT64 Limit = 0, Before = 0, After = 0;
    if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
      return false;
    LastError = S_OK;
    Owner.QueueRemovalResult = DXGI_ERROR_DEVICE_RESET;
    Create(Device, &ShaderArgs, Shader);
    Owner.QueueRemovalResult = S_OK;
    const auto *Begin =
        static_cast<const unsigned char *>(ShaderStorage.data());
    bool Rejected = LastError == DXGI_ERROR_DEVICE_RESET &&
                    !Owner.LiveCompiledShaders &&
                    std::all_of(Begin, Begin + Size,
                                [](auto Byte) { return Byte == 0x5a; }) &&
                    feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                    Before == After;
    if (Owner.LiveCompiledShaders)
      Core.pfnDestroyShader(Device, Shader);
    if (!Rejected) {
      std::fprintf(stderr, "Removed-device shader creation: 0x%08lx\n",
                   LastError.load());
      return false;
    }
    LastError = S_OK;
  }
  {
    // An identical shader reuses the device's cached compile, which retains
    // its storage until the cache is destroyed with the device.
    UINT64 Limit = 0, Before = 0, After = 0;
    if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
      return false;
    feme::probe::setWarpShaderCacheForTest(true);
    UINT Hits = feme::probe::getWarpShaderCacheHitsForTest();
    bool Cached = true;
    for (int I = 0; I < 2 && Cached; ++I) {
      LastError = S_OK;
      Create(Device, &ShaderArgs, Shader);
      Cached = LastError == S_OK && Owner.LiveCompiledShaders == 1;
      Core.pfnDestroyShader(Device, Shader);
      Cached &= LastError == S_OK && !Owner.LiveCompiledShaders;
    }
    Cached &= feme::probe::getWarpShaderCacheHitsForTest() > Hits;
    feme::probe::setWarpShaderCacheForTest(false);
    feme::probe::destroyWarpShaderCache(Owner.ShaderCache);
    Owner.ShaderCache = nullptr;
    Cached &= feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              Before == After;
    if (!Cached) {
      std::fprintf(stderr, "Shader cache reuse: 0x%08lx\n", LastError.load());
      return false;
    }
    LastError = S_OK;
  }
  Good &= testObjectMemoryAdmission(
      Size, Size + 1,
      [&](void *Data) {
        LastError = S_OK;
        Create(Device, &ShaderArgs, {Data});
        return LastError.exchange(S_OK);
      },
      [&](void *Data) { Core.pfnDestroyShader(Device, {Data}); });
  LastError = S_OK;
  Create(Device, &ShaderArgs, Shader);
  Good &= LastError == S_OK && Owner.LiveCompiledShaders == 1;
  if (!Good)
    return false;
  Core.pfnDestroyShader(OtherDevice, Shader);
  Good &= LastError == E_INVALIDARG && Owner.LiveCompiledShaders == 1;
  LastError = S_OK;
  D3D12DDIARG_CREATE_SHADER_0026 NullShaderArgs{};
  Create(Device, &NullShaderArgs, Shader);
  Good &= LastError == E_INVALIDARG && Owner.LiveCompiledShaders == 1 &&
          !Owner.LiveNullShaders;
  LastError = S_OK;
  Create(OtherDevice, &NullShaderArgs, Shader);
  Good &= LastError == E_INVALIDARG && Owner.LiveCompiledShaders == 1 &&
          !Other.LiveNullShaders;
  LastError = S_OK;

  D3D12DDI_BLEND_DESC_0010 Blend{};
  D3D12DDI_DEPTH_STENCIL_DESC_0095 Depth{};
  D3D12DDI_RASTERIZER_DESC_0102 Raster{};
  Raster.FillMode = D3D12DDI_FILL_MODE_SOLID;
  Raster.CullMode = D3D12DDI_CULL_MODE_NONE;
  Raster.DepthClipEnable = TRUE;
  Storage BlendStorage(Core.pfnCalcPrivateBlendStateSize(Device, &Blend));
  Storage DepthStorage(
      Core.pfnCalcPrivateDepthStencilStateSize(Device, &Depth));
  Storage RasterStorage(
      Core.pfnCalcPrivateRasterizerStateSize(Device, &Raster));
  D3D12DDI_HBLENDSTATE BlendHandle{BlendStorage.data()};
  D3D12DDI_HDEPTHSTENCILSTATE DepthHandle{DepthStorage.data()};
  D3D12DDI_HRASTERIZERSTATE RasterHandle{RasterStorage.data()};
  Core.pfnCreateBlendState(Device, &Blend, BlendHandle);
  Core.pfnCreateDepthStencilState(Device, &Depth, DepthHandle);
  Core.pfnCreateRasterizerState(Device, &Raster, RasterHandle);
  // Stack descriptors are not retained by the immutable DDI objects.
  Raster.CullMode = static_cast<D3D12DDI_CULL_MODE>(99);
  D3D12DDIARG_CREATE_PIPELINE_STATE_0099 PipelineArgs{};
  PipelineArgs.NodeMask = 1;
  PipelineArgs.SampleDesc.Count = 1;
  PipelineArgs.hRootSignature = Root;
  if (Compute)
    PipelineArgs.hComputeShader = Shader;
  else {
    PipelineArgs.hVertexShader = Shader;
    PipelineArgs.hBlendState = BlendHandle;
    PipelineArgs.hDepthStencilState = DepthHandle;
    PipelineArgs.hRasterizerState = RasterHandle;
    PipelineArgs.PrimitiveTopologyType = D3D12DDI_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  }
  SIZE_T PipelineSize =
      Core.pfnCalcPrivatePipelineStateSize(Device, &PipelineArgs);
  if (!PipelineSize)
    return false;
  Storage PipelineStorage(PipelineSize);
  D3D12DDI_HPIPELINESTATE Pipeline{PipelineStorage.data()};
  {
    UINT64 Limit = 0, Before = 0, After = 0;
    std::memset(PipelineStorage.data(), 0x5a, PipelineSize);
    if (feme::probe::getWarpMemoryBudget(Limit, Before) != S_OK)
      return false;
    Owner.QueueRemovalResult = DXGI_ERROR_DEVICE_RESET;
    HRESULT Result =
        Core.pfnCreatePipelineState(Device, &PipelineArgs, Pipeline, {});
    Owner.QueueRemovalResult = S_OK;
    const auto *Begin =
        static_cast<const unsigned char *>(PipelineStorage.data());
    bool Rejected = Result == DXGI_ERROR_DEVICE_RESET && !Owner.LivePipelines &&
                    Owner.LiveCompiledShaders == 1 &&
                    std::all_of(Begin, Begin + PipelineSize,
                                [](auto Byte) { return Byte == 0x5a; }) &&
                    feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
                    Before == After;
    if (Result == S_OK)
      Core.pfnDestroyPipelineState(Device, Pipeline);
    if (!Rejected) {
      std::fprintf(stderr, "Removed-device pipeline creation: 0x%08lx\n",
                   Result);
      return false;
    }
  }
  Good &= testObjectMemoryAdmission(
      PipelineSize, PipelineSize,
      [&](void *Data) {
        return Core.pfnCreatePipelineState(Device, &PipelineArgs, {Data}, {});
      },
      [&](void *Data) { Core.pfnDestroyPipelineState(Device, {Data}); });
  Good &= Core.pfnCreatePipelineState(Device, &PipelineArgs, Pipeline, {}) ==
              S_OK &&
          Owner.LivePipelines == 1;
  if (!Good)
    return false;
  Good &= Core.pfnCreatePipelineState(Device, &PipelineArgs, Pipeline, {}) ==
              E_INVALIDARG &&
          Owner.LivePipelines == 1;
  Core.pfnDestroyPipelineState(Device, Pipeline);
  Good &= Owner.LivePipelines == 0 &&
          Core.pfnCreatePipelineState(Device, &PipelineArgs, Pipeline, {}) ==
              S_OK &&
          Owner.LivePipelines == 1;
  Storage RejectedStorage(PipelineSize);
  D3D12DDI_HPIPELINESTATE Rejected{RejectedStorage.data()};
  auto RejectPipeline =
      [&](const D3D12DDIARG_CREATE_PIPELINE_STATE_0099 &Args) {
        LastError = S_OK;
        std::memset(RejectedStorage.data(), 0x5a, PipelineSize);
        bool Valid = !Core.pfnCalcPrivatePipelineStateSize(Device, &Args) &&
                     LastError == E_INVALIDARG;
        Valid &= Core.pfnCreatePipelineState(Device, &Args, Rejected, {}) ==
                 E_INVALIDARG;
        for (SIZE_T I = 0; I < PipelineSize; ++I)
          Valid &=
              static_cast<unsigned char *>(RejectedStorage.data())[I] == 0x5a;
        return Valid && Owner.LivePipelines == 1;
      };
  {
    // Stock WARP serializes nothing; the runtime owns the library contents and
    // recreates loaded pipelines with a library reference.
    D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 LibraryArgs{};
    SIZE_T LibrarySize =
        Core.pfnCalcPrivatePipelineLibrarySize(Device, &LibraryArgs);
    Storage LibraryStorage(LibrarySize ? LibrarySize : 1);
    Storage ForeignLibraryStorage(LibrarySize ? LibrarySize : 1);
    D3D12DDI_HPIPELINELIBRARY Library{LibraryStorage.data()};
    D3D12DDI_HPIPELINELIBRARY ForeignLibrary{ForeignLibraryStorage.data()};
    const UINT ImmutableStates = Owner.LiveImmutableStates;
    Good &=
        LibrarySize &&
        Core.pfnCreatePipelineLibrary(Device, &LibraryArgs, Library) == S_OK &&
        Owner.LiveImmutableStates == ImmutableStates + 1 &&
        Core.pfnCreatePipelineLibrary(Device, &LibraryArgs, Library) ==
            E_INVALIDARG &&
        Core.pfnCreatePipelineLibrary(OtherDevice, &LibraryArgs,
                                      ForeignLibrary) == S_OK;
    // Like stock, a driver blob FeMe never wrote is ignored.
    unsigned char Forged = 0;
    auto ForgedArgs = LibraryArgs;
    ForgedArgs.pInitialData = &Forged;
    ForgedArgs.InitialDataSize = 1;
    Storage ForgedStorage(LibrarySize ? LibrarySize : 1);
    D3D12DDI_HPIPELINELIBRARY ForgedLibrary{ForgedStorage.data()};
    Good &= Core.pfnCreatePipelineLibrary(Device, &ForgedArgs, ForgedLibrary) ==
                S_OK &&
            Owner.LiveImmutableStates == ImmutableStates + 2 &&
            Core.pfnCalcSerializedLibrarySize(Device, ForgedLibrary) == 0;
    Core.pfnDestroyPipelineLibrary(Device, ForgedLibrary);
    Good &= Owner.LiveImmutableStates == ImmutableStates + 1;
    ForgedArgs.pInitialData = nullptr;
    LastError = S_OK;
    Good &= !Core.pfnCalcPrivatePipelineLibrarySize(Device, &ForgedArgs) &&
            LastError == E_INVALIDARG;
    LastError = S_OK;
    Good &= Core.pfnAddPipelineStateToLibrary(Device, Library, Pipeline, 0) ==
                S_OK &&
            Core.pfnAddPipelineStateToLibrary(Device, ForeignLibrary, Pipeline,
                                              0) == E_INVALIDARG &&
            Core.pfnAddPipelineStateToLibrary(OtherDevice, ForeignLibrary,
                                              Pipeline, 0) == E_INVALIDARG &&
            Core.pfnAddPipelineStateToLibrary(Device, Library,
                                              {reinterpret_cast<void *>(1)},
                                              0) == E_INVALIDARG &&
            Core.pfnCalcSerializedLibrarySize(Device, Library) == 0 &&
            LastError == S_OK &&
            Core.pfnSerializeLibrary(Device, Library, &Forged) == S_OK &&
            Core.pfnSerializeLibrary(Device, ForeignLibrary, &Forged) ==
                E_INVALIDARG &&
            Core.pfnCalcSerializedLibrarySize(Device, ForeignLibrary) == 0 &&
            LastError == E_INVALIDARG;
    LastError = S_OK;
    // A load recreates the pipeline with a reference to its library.
    auto LoadedArgs = PipelineArgs;
    LoadedArgs.LibraryReference = {Library, 3};
    Storage LoadedStorage(PipelineSize);
    D3D12DDI_HPIPELINESTATE Loaded{LoadedStorage.data()};
    Good &=
        Core.pfnCalcPrivatePipelineStateSize(Device, &LoadedArgs) ==
            PipelineSize &&
        Core.pfnCreatePipelineState(Device, &LoadedArgs, Loaded, {}) == S_OK &&
        Owner.LivePipelines == 2;
    Core.pfnDestroyPipelineState(Device, Loaded);
    Good &= LastError == S_OK && Owner.LivePipelines == 1;
    LoadedArgs.LibraryReference = {ForeignLibrary, 0};
    Good &= RejectPipeline(LoadedArgs);
    LoadedArgs.LibraryReference = {{}, 1};
    Good &= RejectPipeline(LoadedArgs);
    LastError = S_OK;
    Core.pfnDestroyPipelineLibrary(OtherDevice, Library);
    Good &= LastError == E_INVALIDARG &&
            Owner.LiveImmutableStates == ImmutableStates + 1;
    LastError = S_OK;
    Core.pfnDestroyPipelineLibrary(Device, Library);
    Good &= LastError == S_OK && Owner.LiveImmutableStates == ImmutableStates;
    Core.pfnDestroyPipelineLibrary(Device, Library);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    LoadedArgs.LibraryReference = {Library, 0};
    Good &= RejectPipeline(LoadedArgs);
    LastError = S_OK;
    Core.pfnDestroyPipelineLibrary(OtherDevice, ForeignLibrary);
    Good &= LastError == S_OK;
  }
  if (!Compute) {
    auto InvalidArgs = PipelineArgs;
    InvalidArgs.hRasterizerState = {reinterpret_cast<void *>(1)};
    Good &= RejectPipeline(InvalidArgs);
    InvalidArgs = PipelineArgs;
    InvalidArgs.hDepthStencilState = {BlendHandle.pDrvPrivate};
    Good &= RejectPipeline(InvalidArgs);
    Storage ForeignStorage(Core.pfnCalcPrivateBlendStateSize(Device, &Blend));
    D3D12DDI_HBLENDSTATE ForeignBlend{ForeignStorage.data()};
    LastError = S_OK;
    Core.pfnCreateBlendState(OtherDevice, &Blend, ForeignBlend);
    Good &= LastError == S_OK && Other.LiveImmutableStates == 1;
    InvalidArgs = PipelineArgs;
    InvalidArgs.hBlendState = ForeignBlend;
    Good &= RejectPipeline(InvalidArgs);
    Core.pfnDestroyBlendState(OtherDevice, ForeignBlend);
    Good &= !Other.LiveImmutableStates && RejectPipeline(InvalidArgs);
    LastError = S_OK;
  }
  Storage ForeignShaderStorage(Size);
  D3D12DDI_HSHADER ForeignShader{ForeignShaderStorage.data()};
  Create(OtherDevice, &NullShaderArgs, ForeignShader);
  Good &= LastError == S_OK && Other.LiveNullShaders == 1;
  auto InvalidArgs = PipelineArgs;
  InvalidArgs.hPixelShader = ForeignShader;
  Good &= RejectPipeline(InvalidArgs);
  LastError = S_OK;
  Core.pfnDestroyShader(OtherDevice, ForeignShader);
  Good &= LastError == S_OK && !Other.LiveNullShaders;
  Create(Device, &NullShaderArgs, ForeignShader);
  Good &=
      LastError == S_OK && Owner.LiveNullShaders == 1 &&
      Core.pfnCalcPrivatePipelineStateSize(Device, &InvalidArgs) ==
          PipelineSize &&
      Core.pfnCreatePipelineState(Device, &InvalidArgs, Rejected, {}) == S_OK;
  Core.pfnDestroyPipelineState(Device, Rejected);
  Core.pfnDestroyShader(Device, ForeignShader);
  Good &= LastError == S_OK && !Owner.LiveNullShaders;
  {
    auto FlagArgs = PipelineArgs;
    FlagArgs.Flags = static_cast<D3D12DDI_PIPELINE_STATE_FLAGS>(0x40000000);
    Good &= RejectPipeline(FlagArgs);
    LastError = S_OK;
#ifdef FEME_WARP_DDI_0122
    // Like stock, every stage takes
    // RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS.
    FlagArgs.Flags =
        D3D12DDI_PIPELINE_STATE_FLAG_RAYQUERY_ALLOW_OPACITY_MICROMAPS_ON_PRE_SM69_SHADERS_0127;
    Good &=
        Core.pfnCreatePipelineState(Device, &FlagArgs, Rejected, {}) == S_OK &&
        Owner.LivePipelines == 2;
    Core.pfnDestroyPipelineState(Device, Rejected);
#endif
  }
  D3D12DDI_HSHADER InvalidShader{reinterpret_cast<void *>(1)};
  InvalidArgs.hPixelShader = InvalidShader;
  Good &= RejectPipeline(InvalidArgs);
  LastError = S_OK;
  Core.pfnDestroyShader(Device, InvalidShader);
  Good &= LastError == E_INVALIDARG && Owner.LiveCompiledShaders == 1;
  LastError = S_OK;
  Core.pfnDestroyShader(Device, Shader);
  Good &= LastError == S_OK && !Owner.LiveCompiledShaders &&
          RejectPipeline(PipelineArgs);
  LastError = S_OK;
  Core.pfnDestroyShader(Device, Shader);
  Good &= LastError == E_INVALIDARG && !Owner.LiveCompiledShaders;
  LastError = S_OK;
  Create(Device, &NullShaderArgs, Shader);
  Good &= LastError == S_OK && Owner.LiveNullShaders == 1;
  Core.pfnDestroyShader(Device, Shader);
  Good &= LastError == S_OK && !Owner.LiveNullShaders;
  Core.pfnDestroyPipelineState(OtherDevice, Pipeline);
  Good &= LastError == E_INVALIDARG && Owner.LivePipelines == 1;
  D3D12DDI_HPIPELINESTATE InvalidPipeline{reinterpret_cast<void *>(1)};
  LastError = S_OK;
  Core.pfnDestroyPipelineState(Device, InvalidPipeline);
  Good &= LastError == E_INVALIDARG && Owner.LivePipelines == 1;
  LastError = S_OK;
  if (Compute) {
    Good &= testTextureAllocationInfo(Device, Core);
    Good &= testWarpHeapRangeBounds();
    D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 Lists{};
    D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 Queues{};
    Good &=
        feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D,
                                            &Lists, sizeof(Lists), 0) == S_OK;
    Good &= feme::probe::fillWarpPrototypeTable(
                D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D, &Queues, sizeof(Queues),
                0) == S_OK;
    D3D12DDIARG_CREATE_COMMAND_POOL_0040 PoolArgs{};
    Storage PoolStorage(Core.pfnCalcPrivateCommandPoolSize(Device, &PoolArgs));
    D3D12DDI_HCOMMANDPOOL_0040 Pool{PoolStorage.data()};
    Good &= Core.pfnCreateCommandPool(Device, &PoolArgs, Pool) == S_OK;
    Good &= Core.pfnCreateCommandPool(Device, &PoolArgs, Pool) == E_INVALIDARG;
    D3D12DDIARG_CREATECOMMANDQUEUE_0050 QueueArgs{};
    QueueArgs.NodeMask = 1;
    QueueArgs.QueueFlags =
        D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE | D3D12DDI_COMMAND_QUEUE_FLAG_COPY;
    Storage QueueStorage(
        Core.pfnCalcPrivateCommandQueueSize(Device, &QueueArgs));
    D3D12DDI_HCOMMANDQUEUE Queue{QueueStorage.data()};
    D3D12DDI_HRTCOMMANDQUEUE RTQueue{};
    RTQueue.handle = &Owner;
    FenceCreationResult = E_OUTOFMEMORY;
    Good &= Core.pfnCreateCommandQueue(Device, &QueueArgs, Queue, RTQueue) ==
                E_OUTOFMEMORY &&
            !LiveFences && !LiveContexts && !Owner.LiveCommandQueues;
    NextFence = 0;
    FenceCreationResult = S_FALSE;
    Good &= Core.pfnCreateCommandQueue(Device, &QueueArgs, Queue, RTQueue) ==
                E_UNEXPECTED &&
            !LiveFences && !LiveContexts && !Owner.LiveCommandQueues;
    NextFence = 0;
    FenceCreationResult = S_OK;
    Good &=
        Core.pfnCreateCommandQueue(Device, &QueueArgs, Queue, RTQueue) == S_OK;
    Good &= Core.pfnCreateCommandQueue(Device, &QueueArgs, Queue, RTQueue) ==
                E_INVALIDARG &&
            Owner.LiveCommandQueues == 1;
    D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 RecorderArgs{};
    RecorderArgs.QueueFlags =
        QueueArgs.QueueFlags | D3D12DDI_COMMAND_QUEUE_FLAG_3D;
    Storage RecorderStorage(
        Core.pfnCalcPrivateCommandRecorderSize(Device, &RecorderArgs));
    D3D12DDI_HCOMMANDRECORDER_0040 Recorder{RecorderStorage.data()};
    Good &=
        Core.pfnCreateCommandRecorder(Device, &RecorderArgs, Recorder) == S_OK;
    Good &= Core.pfnCreateCommandRecorder(Device, &RecorderArgs, Recorder) ==
            E_INVALIDARG;
    Core.pfnCommandRecorderSetCommandPoolAsTarget(Device, Recorder, Pool);
    LastError = S_OK;
    Core.pfnCommandRecorderSetCommandPoolAsTarget(Device, Recorder, {&Other});
    Good &= LastError == E_INVALIDARG;
    D3D12DDIARG_CREATE_COMMAND_LIST_0040 ListArgs{};
    ListArgs.NodeMask = 1;
    ListArgs.QueueFlags = QueueArgs.QueueFlags;
    Storage ListStorage(Core.pfnCalcPrivateCommandListSize(Device, &ListArgs));
    D3D12DDI_HCOMMANDLIST List{ListStorage.data()};
    ListArgs.CommandListFlags =
        static_cast<D3D12DDI_COMMAND_LIST_FLAGS>(0x80000000);
    Good &= Core.pfnCalcPrivateCommandListSize(Device, &ListArgs) != 0;
    Good &= Core.pfnCreateCommandList(Device, &ListArgs, List, {&Owner}) ==
            E_INVALIDARG;
    ListArgs.CommandListFlags = D3D12DDI_COMMAND_LIST_FLAG_NONE;
    Good &=
        Core.pfnCreateCommandList(Device, &ListArgs, List, {}) == E_NOINTERFACE;
    LastError = E_FAIL;
    Good &=
        Core.pfnCreateCommandList(Device, &ListArgs, List, {&Owner}) == S_OK;
    Good &= LastError == S_OK;
    D3D12DDIARG_RESETCOMMANDLIST_0040 Reset{};
    Reset.hDrvCommandRecorder = {&Other};
    Lists.pfnResetCommandList(List, &Reset);
    Good &= LastError == E_INVALIDARG;
    Reset.hDrvCommandRecorder = Recorder;
    LastError = S_OK;
    Lists.pfnResetCommandList(List, &Reset);
    {
      D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 Bundles{};
      Good &= feme::probe::fillWarpPrototypeTable(
                  D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D, &Bundles,
                  sizeof(Bundles), 1) == S_OK;
      auto BundleArgs = ListArgs;
      BundleArgs.Type = D3D12DDI_COMMAND_LIST_TYPE_BUNDLE;
      Good &= !Core.pfnCalcPrivateCommandListSize(Device, &BundleArgs) &&
              LastError == E_INVALIDARG;
      BundleArgs.QueueFlags = RecorderArgs.QueueFlags;
      Storage BundleStorage(
          Core.pfnCalcPrivateCommandListSize(Device, &BundleArgs));
      D3D12DDI_HCOMMANDLIST Bundle{BundleStorage.data()};
      Good &= Core.pfnCreateCommandList(Device, &BundleArgs, Bundle,
                                        {&Other}) == S_OK;
      Good &= LastError == S_OK;
      Good &= Core.pfnCreateCommandList(Device, &BundleArgs, Bundle,
                                        {&Other}) == E_INVALIDARG;
      Storage BundlePoolStorage(
          Core.pfnCalcPrivateCommandPoolSize(Device, &PoolArgs));
      D3D12DDI_HCOMMANDPOOL_0040 BundlePool{BundlePoolStorage.data()};
      Good &= Core.pfnCreateCommandPool(Device, &PoolArgs, BundlePool) == S_OK;
      Storage BundleRecorderStorage(
          Core.pfnCalcPrivateCommandRecorderSize(Device, &RecorderArgs));
      D3D12DDI_HCOMMANDRECORDER_0040 BundleRecorder{
          BundleRecorderStorage.data()};
      Good &= Core.pfnCreateCommandRecorder(Device, &RecorderArgs,
                                            BundleRecorder) == S_OK;
      Core.pfnCommandRecorderSetCommandPoolAsTarget(Device, BundleRecorder,
                                                    BundlePool);
      auto BundleReset = Reset;
      BundleReset.hDrvCommandRecorder = BundleRecorder;
      Bundles.pfnResetCommandList(Bundle, &BundleReset);
      Good &= LastError == S_OK;
      auto DirectArgs = ListArgs;
      DirectArgs.QueueFlags = RecorderArgs.QueueFlags;
      Storage DirectStorage(
          Core.pfnCalcPrivateCommandListSize(Device, &DirectArgs));
      D3D12DDI_HCOMMANDLIST Direct{DirectStorage.data()};
      Good &= Core.pfnCreateCommandList(Device, &DirectArgs, Direct,
                                        {&Owner}) == S_OK;
      Storage DirectRecorderStorage(
          Core.pfnCalcPrivateCommandRecorderSize(Device, &RecorderArgs));
      D3D12DDI_HCOMMANDRECORDER_0040 DirectRecorder{
          DirectRecorderStorage.data()};
      Good &= Core.pfnCreateCommandRecorder(Device, &RecorderArgs,
                                            DirectRecorder) == S_OK;
      Core.pfnCommandRecorderSetCommandPoolAsTarget(Device, DirectRecorder,
                                                    Pool);
      auto DirectReset = Reset;
      DirectReset.hDrvCommandRecorder = DirectRecorder;
      Lists.pfnResetCommandList(Direct, &DirectReset);
      Lists.pfnExecuteBundle(Direct, Bundle);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Bundles.pfnWriteBufferImmediate(Bundle, 0, nullptr, nullptr);
      Good &= LastError == S_OK;
      Bundles.pfnSetDescriptorHeaps(Bundle, 0, nullptr);
      Good &= LastError == S_OK;
      // Bundles log their DDIs; ExecuteBundle replays them through the
      // calling list's validation.
      Bundles.pfnSetPipelineState(Bundle, Pipeline);
      Good &= LastError == S_OK;
      Bundles.pfnDispatch(Bundle, 1, 1, 1);
      Good &= LastError == S_OK;
      Bundles.pfnSetDescriptorHeaps(Bundle, 1, nullptr);
      Good &= LastError == S_OK;
      Bundles.pfnCloseCommandList(Bundle);
      Lists.pfnExecuteBundle(Direct, Bundle);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnExecuteBundle(List, Bundle);
      Good &= LastError == E_INVALIDARG;
      Lists.pfnExecuteBundle(Direct, Direct);
      Good &= LastError == E_INVALIDARG;
      Lists.pfnExecuteBundle(Direct, {reinterpret_cast<void *>(1)});
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Storage ForeignBundleStorage(
          Core.pfnCalcPrivateCommandListSize(OtherDevice, &BundleArgs));
      D3D12DDI_HCOMMANDLIST ForeignBundle{ForeignBundleStorage.data()};
      Good &= Core.pfnCreateCommandList(OtherDevice, &BundleArgs, ForeignBundle,
                                        {&Other}) == S_OK;
      Lists.pfnExecuteBundle(Direct, ForeignBundle);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Core.pfnDestroyCommandList(OtherDevice, ForeignBundle);
      Core.pfnResetCommandPool(Device, BundlePool);
      Lists.pfnExecuteBundle(Direct, Bundle);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Bundles.pfnResetCommandList(Bundle, &BundleReset);
      Bundles.pfnCloseCommandList(Bundle);
      Lists.pfnExecuteBundle(Direct, Bundle);
      Good &= LastError == S_OK;
      Queues.pfnExecuteCommandLists(Queue, 1, &Bundle);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Core.pfnDestroyCommandList(OtherDevice, Bundle);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Core.pfnDestroyCommandList(Device, Bundle);
      Lists.pfnExecuteBundle(Direct, Bundle);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Core.pfnDestroyCommandList(Device, Direct);
      Core.pfnDestroyCommandRecorder(Device, DirectRecorder);
      Core.pfnDestroyCommandRecorder(Device, BundleRecorder);
      Core.pfnDestroyCommandPool(Device, BundlePool);
      Good &= LastError == S_OK;
    }
    {
      auto CopyListArgs = ListArgs;
      CopyListArgs.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_COPY;
      Storage CopyListStorage(
          Core.pfnCalcPrivateCommandListSize(Device, &CopyListArgs));
      D3D12DDI_HCOMMANDLIST CopyList{CopyListStorage.data()};
      Good &= Core.pfnCreateCommandList(Device, &CopyListArgs, CopyList,
                                        {&Owner}) == S_OK;
      D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 CopyRecorderArgs{};
      CopyRecorderArgs.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_COPY;
      Storage CopyRecorderStorage(
          Core.pfnCalcPrivateCommandRecorderSize(Device, &CopyRecorderArgs));
      D3D12DDI_HCOMMANDRECORDER_0040 CopyRecorder{CopyRecorderStorage.data()};
      Good &= Core.pfnCreateCommandRecorder(Device, &CopyRecorderArgs,
                                            CopyRecorder) == S_OK;
      Core.pfnCommandRecorderSetCommandPoolAsTarget(Device, CopyRecorder, Pool);
      auto CopyReset = Reset;
      CopyReset.hDrvCommandRecorder = CopyRecorder;
      Lists.pfnResetCommandList(CopyList, &CopyReset);
      Lists.pfnSetPredication(CopyList, {}, 0,
                              D3D12DDI_PREDICATION_OP_EQUAL_ZERO);
      Good &= LastError == S_OK;
      D3D12DDIARG_CREATE_QUERY_HEAP_0001 CopyQueryArgs{};
      CopyQueryArgs.Type = D3D12DDI_QUERY_HEAP_TYPE_0032_COPY_QUEUE_TIMESTAMP;
      CopyQueryArgs.Count = 2;
      CopyQueryArgs.NodeMask = 1;
      Storage CopyQueryStorage(
          Core.pfnCalcPrivateQueryHeapSize(Device, &CopyQueryArgs));
      D3D12DDI_HQUERYHEAP CopyQuery{CopyQueryStorage.data()};
      Good &=
          Core.pfnCreateQueryHeap(Device, &CopyQueryArgs, CopyQuery) == S_OK;
      Lists.pfnEndQuery(CopyList, CopyQuery, D3D12DDI_QUERY_TYPE_TIMESTAMP, 1);
      Good &= LastError == S_OK;
      Lists.pfnEndQuery(List, CopyQuery, D3D12DDI_QUERY_TYPE_TIMESTAMP, 1);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      CopyQueryArgs.Type = D3D12DDI_QUERY_HEAP_TYPE_TIMESTAMP;
      Storage StandardQueryStorage(
          Core.pfnCalcPrivateQueryHeapSize(Device, &CopyQueryArgs));
      D3D12DDI_HQUERYHEAP StandardQuery{StandardQueryStorage.data()};
      Good &= Core.pfnCreateQueryHeap(Device, &CopyQueryArgs, StandardQuery) ==
              S_OK;
      Lists.pfnEndQuery(CopyList, StandardQuery, D3D12DDI_QUERY_TYPE_TIMESTAMP,
                        1);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Core.pfnDestroyQueryHeap(Device, StandardQuery);
      Core.pfnDestroyQueryHeap(Device, CopyQuery);
      Lists.pfnCloseCommandList(CopyList);
      Core.pfnDestroyCommandList(Device, CopyList);
      Core.pfnDestroyCommandRecorder(Device, CopyRecorder);
    }
    Lists.pfnWriteBufferImmediate(List, 0, nullptr, nullptr);
    Good &= LastError == S_OK;
    Lists.pfnWriteBufferImmediate(List, 1, nullptr, nullptr);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 Immediate{1, 7};
    Lists.pfnWriteBufferImmediate(List, 1, &Immediate, nullptr);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Immediate.Dst = 0;
    Lists.pfnWriteBufferImmediate(List, 1, &Immediate, nullptr);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    auto InvalidImmediateMode =
        static_cast<D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032>(99);
    Lists.pfnWriteBufferImmediate(List, 1, &Immediate, &InvalidImmediateMode);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
#ifdef FEME_WARP_DDI_0122
    {
      // Conversions validate what they can size when recorded; an empty one
      // records and later executes as nothing.
      D3D12DDI_LINEAR_ALGEBRA_FUNCS_0115 LinAlg{};
      Good &= feme::probe::fillWarpPrototypeTable(
                  D3D12DDI_TABLE_TYPE_0115_LINEAR_ALGEBRA, &LinAlg,
                  sizeof(LinAlg), 0, D3D12DDI_SUPPORTED_0122) == S_OK;
      D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115 Conversion{};
      Conversion.DestInfo.DestLayout =
          D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_MUL_OPTIMAL;
      Conversion.DestInfo.DestDataType =
          D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E4M3FN;
      Conversion.SrcInfo.SrcDataType = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT32;
      Conversion.SrcInfo.SrcLayout =
          D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_ROW_MAJOR;
      LinAlg.pfnConvertLinearAlgebraMatrix(List, nullptr, 0);
      Good &= LastError == S_OK;
      LinAlg.pfnConvertLinearAlgebraMatrix(List, &Conversion, 1);
      Good &= LastError == S_OK;
      LinAlg.pfnConvertLinearAlgebraMatrix(List, nullptr, 1);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Conversion.SrcInfo.SrcLayout =
          static_cast<D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_0115>(9);
      LinAlg.pfnConvertLinearAlgebraMatrix(List, &Conversion, 1);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Conversion.SrcInfo.SrcLayout =
          D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_ROW_MAJOR;
      Conversion.DestInfo.DestDataType =
          static_cast<D3D12DDI_LINEAR_ALGEBRA_DATATYPE_0115>(99);
      LinAlg.pfnConvertLinearAlgebraMatrix(List, &Conversion, 1);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
    }
#endif
    {
      D3D12DDIARG_CREATE_QUERY_HEAP_0001 QueryArgs{};
      QueryArgs.Type = D3D12DDI_QUERY_HEAP_TYPE_TIMESTAMP;
      QueryArgs.Count = 4;
      QueryArgs.NodeMask = 1;
      const auto ImmutableStates = Owner.LiveImmutableStates.load();
      Storage QueryStorage(
          Core.pfnCalcPrivateQueryHeapSize(Device, &QueryArgs));
      D3D12DDI_HQUERYHEAP Query{QueryStorage.data()};
      Good &= Core.pfnCreateQueryHeap(Device, &QueryArgs, Query) == S_OK;
      Good &= Owner.LiveImmutableStates == ImmutableStates + 1;
      Good &=
          Core.pfnCreateQueryHeap(Device, &QueryArgs, Query) == E_INVALIDARG;
      Core.pfnDestroyQueryHeap(OtherDevice, Query);
      Good &= LastError == E_INVALIDARG &&
              Owner.LiveImmutableStates == ImmutableStates + 1;
      LastError = S_OK;
      Lists.pfnBeginQuery(List, Query, D3D12DDI_QUERY_TYPE_TIMESTAMP, 1);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnEndQuery(List, Query, D3D12DDI_QUERY_TYPE_TIMESTAMP, 4);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnEndQuery(List, Query, D3D12DDI_QUERY_TYPE_OCCLUSION, 1);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnResolveQueryData(List, Query, D3D12DDI_QUERY_TYPE_TIMESTAMP, 3,
                                2, {}, 0);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnResolveQueryData(List, Query, D3D12DDI_QUERY_TYPE_TIMESTAMP, 1,
                                std::numeric_limits<UINT>::max(), {}, 0);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnResolveQueryData(List, Query, D3D12DDI_QUERY_TYPE_TIMESTAMP, 1,
                                1, {}, 1);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnEndQuery(List, {&Other}, D3D12DDI_QUERY_TYPE_TIMESTAMP, 1);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnEndQuery(List, Query, D3D12DDI_QUERY_TYPE_TIMESTAMP, 1);
      Good &= LastError == S_OK;
      Core.pfnDestroyQueryHeap(Device, Query);
      Good &= Owner.LiveImmutableStates == ImmutableStates;
      Lists.pfnEndQuery(List, Query, D3D12DDI_QUERY_TYPE_TIMESTAMP, 1);
      Good &= LastError == E_INVALIDARG;
      Core.pfnDestroyQueryHeap(Device, Query);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      QueryArgs.Count = 0;
      Good &= !Core.pfnCalcPrivateQueryHeapSize(Device, &QueryArgs) &&
              LastError == E_INVALIDARG;
      QueryArgs.Count = 4;
      QueryArgs.NodeMask = 2;
      Good &= !Core.pfnCalcPrivateQueryHeapSize(Device, &QueryArgs) &&
              LastError == E_INVALIDARG;
      QueryArgs.NodeMask = 1;
      QueryArgs.Type = D3D12DDI_QUERY_HEAP_TYPE_0020_VIDEO_DECODE_STATISTICS;
      Good &= !Core.pfnCalcPrivateQueryHeapSize(Device, &QueryArgs) &&
              LastError == E_NOTIMPL;
      LastError = S_OK;
    }
    {
      D3D12DDIARG_CREATE_QUERY_HEAP_0001 StatisticsArgs{};
      StatisticsArgs.Type = D3D12DDI_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
      StatisticsArgs.Count = 2;
      StatisticsArgs.NodeMask = 1;
      Storage StatisticsStorage(
          Core.pfnCalcPrivateQueryHeapSize(Device, &StatisticsArgs));
      D3D12DDI_HQUERYHEAP Statistics{StatisticsStorage.data()};
      Good &=
          Core.pfnCreateQueryHeap(Device, &StatisticsArgs, Statistics) == S_OK;
      auto Type = D3D12DDI_QUERY_TYPE_PIPELINE_STATISTICS;
      Lists.pfnBeginQuery(List, Statistics, Type, 0);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnEndQuery(List, Statistics, Type, 0);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      auto DirectArgs = ListArgs;
      DirectArgs.QueueFlags = RecorderArgs.QueueFlags;
      Storage DirectStorage(
          Core.pfnCalcPrivateCommandListSize(Device, &DirectArgs));
      D3D12DDI_HCOMMANDLIST Direct{DirectStorage.data()};
      Good &= Core.pfnCreateCommandList(Device, &DirectArgs, Direct,
                                        {&Owner}) == S_OK;
      Storage DirectRecorderStorage(
          Core.pfnCalcPrivateCommandRecorderSize(Device, &RecorderArgs));
      D3D12DDI_HCOMMANDRECORDER_0040 DirectRecorder{
          DirectRecorderStorage.data()};
      Good &= Core.pfnCreateCommandRecorder(Device, &RecorderArgs,
                                            DirectRecorder) == S_OK;
      Core.pfnCommandRecorderSetCommandPoolAsTarget(Device, DirectRecorder,
                                                    Pool);
      auto DirectReset = Reset;
      DirectReset.hDrvCommandRecorder = DirectRecorder;
      Lists.pfnResetCommandList(Direct, &DirectReset);
      Lists.pfnBeginQuery(Direct, Statistics, Type, 2);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnBeginQuery(Direct, Statistics, D3D12DDI_QUERY_TYPE_TIMESTAMP, 0);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnEndQuery(Direct, Statistics, D3D12DDI_QUERY_TYPE_TIMESTAMP, 0);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnResolveQueryData(Direct, Statistics, Type, 1, 2, {}, 0);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnResolveQueryData(Direct, Statistics, Type, 0, 1, {}, 1);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnEndQuery(Direct, Statistics, Type, 0);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnBeginQuery(Direct, Statistics, Type, 0);
      Good &= LastError == S_OK;
      Lists.pfnBeginQuery(Direct, Statistics, Type, 0);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnCloseCommandList(Direct);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnEndQuery(Direct, Statistics, Type, 0);
      Good &= LastError == S_OK;
      Core.pfnDestroyQueryHeap(Device, Statistics);
      Lists.pfnEndQuery(Direct, Statistics, Type, 0);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      auto OcclusionArgs = StatisticsArgs;
      OcclusionArgs.Type = D3D12DDI_QUERY_HEAP_TYPE_OCCLUSION;
      Storage OcclusionStorage(
          Core.pfnCalcPrivateQueryHeapSize(Device, &OcclusionArgs));
      D3D12DDI_HQUERYHEAP Occlusion{OcclusionStorage.data()};
      Good &=
          Core.pfnCreateQueryHeap(Device, &OcclusionArgs, Occlusion) == S_OK;
      for (auto OcclusionType : {D3D12DDI_QUERY_TYPE_OCCLUSION,
                                 D3D12DDI_QUERY_TYPE_BINARY_OCCLUSION}) {
        Lists.pfnBeginQuery(List, Occlusion, OcclusionType, 0);
        Good &= LastError == E_INVALIDARG;
        LastError = S_OK;
        Lists.pfnBeginQuery(Direct, Occlusion, OcclusionType, 2);
        Good &= LastError == E_INVALIDARG;
        LastError = S_OK;
        Lists.pfnEndQuery(Direct, Occlusion, OcclusionType, 0);
        Good &= LastError == E_INVALIDARG;
        LastError = S_OK;
        Lists.pfnBeginQuery(Direct, Occlusion, OcclusionType, 0);
        Good &= LastError == S_OK;
        Lists.pfnBeginQuery(Direct, Occlusion, OcclusionType, 0);
        Good &= LastError == E_INVALIDARG;
        LastError = S_OK;
        auto WrongType = OcclusionType == D3D12DDI_QUERY_TYPE_OCCLUSION
                             ? D3D12DDI_QUERY_TYPE_BINARY_OCCLUSION
                             : D3D12DDI_QUERY_TYPE_OCCLUSION;
        Lists.pfnEndQuery(Direct, Occlusion, WrongType, 0);
        Good &= LastError == E_INVALIDARG;
        LastError = S_OK;
        Lists.pfnCloseCommandList(Direct);
        Good &= LastError == E_INVALIDARG;
        LastError = S_OK;
        Lists.pfnEndQuery(Direct, Occlusion, OcclusionType, 0);
        Good &= LastError == S_OK;
      }
      Lists.pfnBeginQuery(Direct, Occlusion, Type, 0);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Core.pfnDestroyQueryHeap(Device, Occlusion);
      auto StreamArgs = StatisticsArgs;
      StreamArgs.Type = D3D12DDI_QUERY_HEAP_TYPE_SO_STATISTICS;
      Storage StreamStorage(
          Core.pfnCalcPrivateQueryHeapSize(Device, &StreamArgs));
      D3D12DDI_HQUERYHEAP Stream{StreamStorage.data()};
      Good &= Core.pfnCreateQueryHeap(Device, &StreamArgs, Stream) == S_OK;
      auto Stream0 = D3D12DDI_QUERY_TYPE_SO_STATISTICS_STREAM0;
      auto Stream3 = D3D12DDI_QUERY_TYPE_SO_STATISTICS_STREAM3;
      Lists.pfnBeginQuery(List, Stream, Stream0, 0);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnBeginQuery(Direct, Stream, Stream0, 0);
      Lists.pfnBeginQuery(Direct, Stream, Stream3, 1);
      Good &= LastError == S_OK;
      Lists.pfnEndQuery(Direct, Stream, Stream3, 0);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnEndQuery(Direct, Stream, Stream0, 0);
      Lists.pfnEndQuery(Direct, Stream, Stream3, 1);
      Good &= LastError == S_OK;
      Core.pfnDestroyQueryHeap(Device, Stream);
      Lists.pfnCloseCommandList(Direct);
      Core.pfnDestroyCommandList(Device, Direct);
      Core.pfnDestroyCommandRecorder(Device, DirectRecorder);
    }
    Lists.pfnIaSetTopology(List, D3D12DDI_PRIMITIVE_TOPOLOGY_UNDEFINED);
    Lists.pfnSetDescriptorHeaps(List, 0, nullptr);
    Lists.pfnRsSetViewports(List, 0, nullptr);
    Lists.pfnRsSetScissorRects(List, 0, nullptr);
    const FLOAT BlendFactor[4] = {1, 1, 1, 1};
    Lists.pfnOmSetBlendFactor(List, BlendFactor);
    Lists.pfnOmSetStencilRef(List, 0);
    Lists.pfnIASetIndexBuffer(List, nullptr);
    D3D12DDI_VERTEX_BUFFER_VIEW VertexViews[32] = {};
    Lists.pfnIASetVertexBuffers(List, 0, 32, VertexViews);
    D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW StreamViews[4] = {};
    Lists.pfnSOSetTargets(List, 0, 4, StreamViews);
    Lists.pfnOMSetRenderTargets(List, 0, nullptr, TRUE, nullptr);
    Lists.pfnSetPredication(List, {}, 0, D3D12DDI_PREDICATION_OP_EQUAL_ZERO);
    Good &= LastError == S_OK;
    Lists.pfnSetPredication(List, {}, 0,
                            static_cast<D3D12DDI_PREDICATION_OP>(2));
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    D3D12DDI_HRESOURCE UnknownPredicate{reinterpret_cast<void *>(1)};
    Lists.pfnSetPredication(List, UnknownPredicate, 1,
                            D3D12DDI_PREDICATION_OP_EQUAL_ZERO);
    Good &= LastError == E_INVALIDARG;
    Lists.pfnSetPredication(List, UnknownPredicate, 0,
                            D3D12DDI_PREDICATION_OP_NOT_EQUAL_ZERO);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Lists.pfnSetPredication(List, {}, 0,
                            D3D12DDI_PREDICATION_OP_NOT_EQUAL_ZERO);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Lists.pfnSetPredication(List, {}, sizeof(UINT64),
                            D3D12DDI_PREDICATION_OP_EQUAL_ZERO);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Lists.pfnSetPredication(List, {}, std::numeric_limits<UINT64>::max(),
                            D3D12DDI_PREDICATION_OP_EQUAL_ZERO);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Lists.pfnSetPredication(List, {}, 0, D3D12DDI_PREDICATION_OP_EQUAL_ZERO);
    Good &= LastError == S_OK;
    D3D12DDIARG_BUFFER_PLACEMENT CopyPlacement{};
    D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT CopyLayout{
        DXGI_FORMAT_R8G8B8A8_UINT, 4, 3, 2, 16, 48};
    D3D12DDIARG_PLACED_RESOURCE PlacedCopy{
        D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED, &CopyLayout};
    LastError = S_OK;
    Lists.pfnCopyTextureRegion(List, nullptr, PlacedCopy, 0, 0, 0,
                               &CopyPlacement, PlacedCopy, nullptr);
    Good &= LastError == E_INVALIDARG;
    CopyLayout.Pitch = 15;
    LastError = S_OK;
    Lists.pfnCopyTextureRegion(List, &CopyPlacement, PlacedCopy, 0, 0, 0,
                               &CopyPlacement, PlacedCopy, nullptr);
    Good &= LastError == E_INVALIDARG;
    CopyLayout.Pitch = 16;
    CopyLayout.SlicePitch = 47;
    LastError = S_OK;
    Lists.pfnCopyTextureRegion(List, &CopyPlacement, PlacedCopy, 0, 0, 0,
                               &CopyPlacement, PlacedCopy, nullptr);
    Good &= LastError == E_INVALIDARG;
    CopyLayout.SlicePitch = 48;
    CopyLayout.Format = DXGI_FORMAT_UNKNOWN;
    LastError = S_OK;
    Lists.pfnCopyTextureRegion(List, &CopyPlacement, PlacedCopy, 0, 0, 0,
                               &CopyPlacement, PlacedCopy, nullptr);
    Good &= LastError == E_NOTIMPL;
    CopyLayout = {DXGI_FORMAT_BC1_UNORM, 12, 12, 1, 24, 72};
    const struct {
      D3D12DDI_BOX Box;
      UINT X, Y;
    } UnalignedBC[] = {{{1, 0, 0, 5, 4, 1}, 0, 0}, {{0, 1, 0, 4, 5, 1}, 0, 0},
                       {{0, 0, 0, 4, 4, 1}, 2, 0}, {{0, 0, 0, 4, 4, 1}, 0, 2},
                       {{0, 0, 0, 5, 4, 1}, 0, 0}, {{0, 0, 0, 4, 5, 1}, 0, 0}};
    for (const auto &Case : UnalignedBC) {
      LastError = S_OK;
      Lists.pfnCopyTextureRegion(List, &CopyPlacement, PlacedCopy, Case.X,
                                 Case.Y, 0, &CopyPlacement, PlacedCopy,
                                 &Case.Box);
      Good &= LastError == E_INVALIDARG;
    }
    CopyLayout.Pitch = 23;
    LastError = S_OK;
    Lists.pfnCopyTextureRegion(List, &CopyPlacement, PlacedCopy, 0, 0, 0,
                               &CopyPlacement, PlacedCopy, nullptr);
    Good &= LastError == E_INVALIDARG;
    CopyLayout.Pitch = 24;
    CopyLayout.SlicePitch = 71;
    LastError = S_OK;
    Lists.pfnCopyTextureRegion(List, &CopyPlacement, PlacedCopy, 0, 0, 0,
                               &CopyPlacement, PlacedCopy, nullptr);
    Good &= LastError == E_INVALIDARG;
    CopyLayout = {DXGI_FORMAT_R8G8B8A8_UINT, 4, 3, 2, 16, 48};
    CopyLayout.Format = DXGI_FORMAT_R8G8B8A8_UINT;
    D3D12DDI_BOX CopyBox{0, 0, 0, 5, 3, 2};
    LastError = S_OK;
    Lists.pfnCopyTextureRegion(List, &CopyPlacement, PlacedCopy, 0, 0, 0,
                               &CopyPlacement, PlacedCopy, &CopyBox);
    Good &= LastError == E_INVALIDARG;
    CopyBox = {};
    LastError = S_OK;
    Lists.pfnCopyTextureRegion(List, &CopyPlacement, PlacedCopy, 0, 0, 0,
                               &CopyPlacement, PlacedCopy, &CopyBox);
    Good &= LastError == E_INVALIDARG;
    // Present blits copy unscaled, unrotated rectangles; FeMe refuses the
    // other forms, and an empty rectangle records nothing.
    const struct {
      UINT DstRight, SrcRight;
      UINT Flags;
      DXGI_DDI_MODE_ROTATION Rotate;
      HRESULT Expected;
    } BltCases[] = {
        {4, 1, 0, DXGI_DDI_MODE_ROTATION_IDENTITY, E_INVALIDARG},
        {4, 4, 1, DXGI_DDI_MODE_ROTATION_IDENTITY, E_NOTIMPL},
        {8, 4, 4, DXGI_DDI_MODE_ROTATION_IDENTITY, E_NOTIMPL},
        {4, 4, 0, DXGI_DDI_MODE_ROTATION_ROTATE90, E_NOTIMPL},
        {2, 2, 0, DXGI_DDI_MODE_ROTATION_IDENTITY, S_OK},
        {4, 4, 0, DXGI_DDI_MODE_ROTATION_UNSPECIFIED, E_INVALIDARG}};
    for (const auto &Case : BltCases) {
      D3D12DDIARG_BLT Blt{};
      Blt.DstLeft = 2;
      Blt.DstRight = Case.DstRight;
      Blt.SrcLeft = 2;
      Blt.SrcRight = Case.SrcRight;
      Blt.SrcBottom = Blt.DstBottom = 4;
      Blt.Flags.Value = Case.Flags;
      Blt.Rotate = Case.Rotate;
      LastError = S_OK;
      Lists.pfnBlt(List, &Blt);
      Good &= LastError == Case.Expected;
    }
    LastError = S_OK;
    Lists.pfnBlt(List, nullptr);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    D3D12DDIARG_PRESENT_0001 PresentArgs{};
    PresentArgs.Flags.Blt = 1;
    D3D12DDI_PRESENT_0051 PresentOut{};
    D3D12DDI_PRESENT_CONTEXTS_0051 PresentContexts{};
    Lists.pfnPresent(List, {}, &PresentArgs, &PresentOut, &PresentContexts,
                     nullptr);
    Good &= LastError == E_INVALIDARG && PresentOut.BackBufferMultiplicity == 1;
    LastError = S_OK;
    VertexViews[31].BufferLocation = 1;
    Lists.pfnIASetVertexBuffers(List, 0, 32, VertexViews);
    Good &= LastError == E_NOTIMPL;
    LastError = S_OK;
    Lists.pfnSetPipelineState(List, Pipeline);
    D3D12DDI_ROOT_PARAMETER_0013 ConstantParameter{};
    ConstantParameter.ParameterType =
        D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    ConstantParameter.ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_ALL;
    ConstantParameter.Constants.Num32BitValues = 5;
    D3D12DDI_ROOT_SIGNATURE_0100 ConstantDesc{};
    ConstantDesc.NumParameters = 1;
    ConstantDesc.pRootParameters = &ConstantParameter;
    auto ConstantArgs = RootArgs;
    ConstantArgs.pRootSignature_1_2 = &ConstantDesc;
    Storage ConstantStorage(
        Core.pfnCalcPrivateRootSignatureSize(Device, &ConstantArgs));
    D3D12DDI_HROOTSIGNATURE ConstantRoot{ConstantStorage.data()};
    Good &= Core.pfnCreateRootSignature(Device, &ConstantArgs, ConstantRoot) ==
            S_OK;
    Lists.pfnSetComputeRootSignature(List, ConstantRoot);
    Lists.pfnSetComputeRoot32BitConstant(List, 0, 23, 4);
    Good &= LastError == S_OK;
    Lists.pfnSetComputeRoot32BitConstants(List, 0, 0, nullptr, 5);
    Good &= LastError == S_OK;
    Lists.pfnSetComputeRoot32BitConstant(List, 0, 23, 5);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Lists.pfnSetComputeRoot32BitConstants(List, 0, 1, nullptr, 0);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    UINT Values[2] = {7, 13};
    Lists.pfnSetComputeRoot32BitConstants(List, 0, 2, Values, 4);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Lists.pfnSetComputeRoot32BitConstant(List, 0, 23,
                                         std::numeric_limits<UINT>::max());
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Lists.pfnSetComputeRoot32BitConstant(List, 1, 23, 0);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Lists.pfnSetComputeRootSignature(List, Root);
    D3D12DDI_INDIRECT_ARGUMENT_DESC ConstantArguments[2]{};
    ConstantArguments[0].Type = D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    ConstantArguments[0].Constant = {0, 3, 2};
    ConstantArguments[1].Type = D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 ConstantSignatureArgs{};
    ConstantSignatureArgs.NodeMask = 1;
    ConstantSignatureArgs.ByteStride = 24;
    ConstantSignatureArgs.NumArgumentDescs = 2;
    ConstantSignatureArgs.pArgumentDescs = ConstantArguments;
    ConstantSignatureArgs.hRootSignature = ConstantRoot;
    SIZE_T ConstantSignatureSize =
        Core.pfnCalcPrivateCommandSignatureSize(Device, &ConstantSignatureArgs);
    Good &= ConstantSignatureSize && LastError == S_OK;
    Storage ConstantSignatureStorage(ConstantSignatureSize);
    D3D12DDI_HCOMMANDSIGNATURE ConstantSignature{
        ConstantSignatureStorage.data()};
    Good &= Core.pfnCreateCommandSignature(Device, &ConstantSignatureArgs,
                                           ConstantSignature) == S_OK;
    Good &= !Core.pfnCalcPrivateCommandSignatureSize(OtherDevice,
                                                     &ConstantSignatureArgs) &&
            LastError == E_INVALIDARG;
    LastError = S_OK;
    Lists.pfnExecuteIndirect(List, ConstantSignature, 0, {}, {});
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Core.pfnDestroyCommandSignature(Device, ConstantSignature);
    for (auto Constant : {decltype(ConstantArguments[0].Constant){0, 0, 0},
                          {1, 0, 1},
                          {0, 4, 2},
                          {0, std::numeric_limits<UINT>::max(), 1}}) {
      ConstantArguments[0].Constant = Constant;
      Good &= !Core.pfnCalcPrivateCommandSignatureSize(
                  Device, &ConstantSignatureArgs) &&
              LastError == E_INVALIDARG;
      LastError = S_OK;
    }
    ConstantArguments[0].Constant = {0, 3, 2};
    ConstantSignatureArgs.ByteStride = 16;
    Good &= !Core.pfnCalcPrivateCommandSignatureSize(Device,
                                                     &ConstantSignatureArgs) &&
            LastError == E_INVALIDARG;
    LastError = S_OK;
    ConstantSignatureArgs.ByteStride = 24;
    D3D12DDI_INDIRECT_ARGUMENT_DESC OrderedArguments[3]{};
    OrderedArguments[0].Type = OrderedArguments[1].Type =
        D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    OrderedArguments[0].Constant = {0, 1, 1};
    OrderedArguments[1].Constant = {0, 2, 1};
    OrderedArguments[2].Type = D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    ConstantSignatureArgs.NumArgumentDescs = 3;
    ConstantSignatureArgs.pArgumentDescs = OrderedArguments;
    Good &= Core.pfnCalcPrivateCommandSignatureSize(Device,
                                                    &ConstantSignatureArgs) &&
            LastError == S_OK;
    OrderedArguments[1].Constant.DestOffsetIn32BitValues = 0;
    Good &= !Core.pfnCalcPrivateCommandSignatureSize(Device,
                                                     &ConstantSignatureArgs) &&
            LastError == E_INVALIDARG;
    LastError = S_OK;
    OrderedArguments[1].Constant.DestOffsetIn32BitValues = 1;
    Good &= !Core.pfnCalcPrivateCommandSignatureSize(Device,
                                                     &ConstantSignatureArgs) &&
            LastError == E_INVALIDARG;
    LastError = S_OK;
    ConstantSignatureArgs.hRootSignature = {};
    Good &= !Core.pfnCalcPrivateCommandSignatureSize(Device,
                                                     &ConstantSignatureArgs) &&
            LastError == E_INVALIDARG;
    LastError = S_OK;
    OrderedArguments[1].Constant.DestOffsetIn32BitValues = 2;
    Core.pfnDestroyRootSignature(Device, ConstantRoot);
    for (auto InvalidRoot :
         {ConstantRoot, D3D12DDI_HROOTSIGNATURE{reinterpret_cast<void *>(1)}}) {
      ConstantSignatureArgs.hRootSignature = InvalidRoot;
      Good &= !Core.pfnCalcPrivateCommandSignatureSize(
                  Device, &ConstantSignatureArgs) &&
              LastError == E_INVALIDARG;
      LastError = S_OK;
      Lists.pfnSetComputeRootSignature(List, InvalidRoot);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
    }
    Storage BufferRootStorage(
        Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs));
    for (auto Type : {D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW,
                      D3D12DDI_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW,
                      D3D12DDI_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW}) {
      D3D12DDI_ROOT_PARAMETER_0013 BufferParameter{};
      BufferParameter.ParameterType =
          Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW
              ? D3D12DDI_ROOT_PARAMETER_TYPE_CBV
          : Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW
              ? D3D12DDI_ROOT_PARAMETER_TYPE_SRV
              : D3D12DDI_ROOT_PARAMETER_TYPE_UAV;
      D3D12DDI_ROOT_SIGNATURE_0100 BufferDesc{};
      BufferDesc.NumParameters = 1;
      BufferDesc.pRootParameters = &BufferParameter;
      auto BufferRootArgs = RootArgs;
      BufferRootArgs.pRootSignature_1_2 = &BufferDesc;
      D3D12DDI_HROOTSIGNATURE BufferRoot{BufferRootStorage.data()};
      Good &= Core.pfnCreateRootSignature(Device, &BufferRootArgs,
                                          BufferRoot) == S_OK;
      Lists.pfnSetComputeRootSignature(List, BufferRoot);
      auto SetBuffer =
          Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW
              ? Lists.pfnSetComputeRootConstantBufferView
          : Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW
              ? Lists.pfnSetComputeRootShaderResourceView
              : Lists.pfnSetComputeRootUnorderedAccessView;
      SetBuffer(List, 0, 0);
      if (LastError != S_OK)
        std::fprintf(stderr, "Null indirect root type=%u failed: 0x%08x\n",
                     static_cast<UINT>(Type), static_cast<UINT>(LastError));
      Good &= LastError == S_OK;
      D3D12DDI_INDIRECT_ARGUMENT_DESC BufferArguments[2]{};
      BufferArguments[0].Type = Type;
      BufferArguments[1].Type = D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH;
      D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 BufferSignatureArgs{};
      BufferSignatureArgs.NodeMask = 1;
      BufferSignatureArgs.ByteStride = 24;
      BufferSignatureArgs.NumArgumentDescs = 2;
      BufferSignatureArgs.pArgumentDescs = BufferArguments;
      BufferSignatureArgs.hRootSignature = BufferRoot;
      SIZE_T BufferSignatureSize =
          Core.pfnCalcPrivateCommandSignatureSize(Device, &BufferSignatureArgs);
      Good &= BufferSignatureSize && LastError == S_OK;
      Storage BufferSignatureStorage(BufferSignatureSize);
      D3D12DDI_HCOMMANDSIGNATURE BufferSignature{BufferSignatureStorage.data()};
      std::memset(BufferSignatureStorage.data(), 0x5a, BufferSignatureSize);
      BufferSignatureArgs.ByteStride = 16;
      UINT LiveStates = Owner.LiveImmutableStates;
      Good &= Core.pfnCreateCommandSignature(Device, &BufferSignatureArgs,
                                             BufferSignature) == E_INVALIDARG &&
              Owner.LiveImmutableStates == LiveStates;
      for (SIZE_T I = 0; I < BufferSignatureSize; ++I)
        Good &= static_cast<unsigned char *>(
                    BufferSignatureStorage.data())[I] == 0x5a;
      BufferSignatureArgs.ByteStride = 24;
      Good &= Core.pfnCreateCommandSignature(Device, &BufferSignatureArgs,
                                             BufferSignature) == S_OK;
      Core.pfnDestroyCommandSignature(Device, BufferSignature);
      BufferArguments[0].Type =
          Type == D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW
              ? D3D12DDI_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW
              : D3D12DDI_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW;
      Good &= !Core.pfnCalcPrivateCommandSignatureSize(Device,
                                                       &BufferSignatureArgs) &&
              LastError == E_INVALIDARG;
      LastError = S_OK;
      BufferArguments[0].Type = Type;
      BufferSignatureArgs.hRootSignature = Root;
      Good &= !Core.pfnCalcPrivateCommandSignatureSize(Device,
                                                       &BufferSignatureArgs) &&
              LastError == E_INVALIDARG;
      LastError = S_OK;
      Core.pfnDestroyRootSignature(Device, BufferRoot);
    }
    Lists.pfnSetComputeRootSignature(List, Root);
    D3D12DDI_INDIRECT_ARGUMENT_DESC IndirectArgument{};
    IndirectArgument.Type = D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 SignatureArgs{};
    SignatureArgs.NodeMask = 1;
    SignatureArgs.ByteStride = 16;
    SignatureArgs.NumArgumentDescs = 1;
    SignatureArgs.pArgumentDescs = &IndirectArgument;
    Storage SignatureStorage(
        Core.pfnCalcPrivateCommandSignatureSize(Device, &SignatureArgs));
    D3D12DDI_HCOMMANDSIGNATURE Signature{SignatureStorage.data()};
    Good &= Core.pfnCreateCommandSignature(Device, &SignatureArgs, Signature) ==
            S_OK;
    Good &= Core.pfnCreateCommandSignature(Device, &SignatureArgs, Signature) ==
            E_INVALIDARG;
    Core.pfnDestroyCommandSignature(OtherDevice, Signature);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Lists.pfnExecuteIndirect(List, Signature, 1, {}, {});
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Core.pfnDestroyCommandSignature(Device, Signature);
    Lists.pfnExecuteIndirect(List, Signature, 1, {}, {});
    Good &= LastError == E_INVALIDARG;
    Core.pfnDestroyCommandSignature(Device, {&Other});
    Good &= LastError == E_INVALIDARG;
    SignatureArgs.ByteStride = 13;
    Good &= !Core.pfnCalcPrivateCommandSignatureSize(Device, &SignatureArgs) &&
            LastError == E_INVALIDARG;
    SignatureArgs.ByteStride = 16;
    SignatureArgs.hRootSignature = Root;
    Good &= !Core.pfnCalcPrivateCommandSignatureSize(Device, &SignatureArgs) &&
            LastError == E_INVALIDARG;
    SignatureArgs.hRootSignature = {};
    LastError = S_OK;
    IndirectArgument.Type = D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW;
    Good &= Core.pfnCalcPrivateCommandSignatureSize(Device, &SignatureArgs) &&
            LastError == S_OK;
    IndirectArgument.Type = D3D12DDI_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    Good &= !Core.pfnCalcPrivateCommandSignatureSize(Device, &SignatureArgs) &&
            LastError == E_INVALIDARG;
    LastError = S_OK;
    IndirectArgument.Type = D3D12DDI_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
    Good &= Core.pfnCalcPrivateCommandSignatureSize(Device, &SignatureArgs) &&
            LastError == S_OK;
    SignatureArgs.ByteStride = 8;
    Good &= !Core.pfnCalcPrivateCommandSignatureSize(Device, &SignatureArgs) &&
            LastError == E_INVALIDARG;
    SignatureArgs.ByteStride = 16;
    LastError = S_OK;
    D3D12DDIARG_RESOURCE_BARRIER_0022 Alias{};
    D3D12DDIARG_RESOURCE_BARRIER_0022 Transition{};
    Transition.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION;
    Transition.Transition.Subresource = std::numeric_limits<UINT>::max();
    for (auto Flags : {D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY,
                       D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY,
                       D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY |
                           D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY}) {
      Transition.Flags = Flags;
      Lists.pfnResourceBarrier(List, 1, &Transition);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
    }
    Alias.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_0022_RANGED;
    Alias.Flags = D3D12DDI_RESOURCE_BARRIER_FLAG_0022_ALIASING;
    Alias.Ranged.Subresource = std::numeric_limits<UINT>::max();
    Alias.Ranged.Range.End = std::numeric_limits<UINT64>::max();
    Lists.pfnResourceBarrier(List, 1, &Alias);
    Good &= LastError == S_OK;
    for (auto Flags : {D3D12DDI_RESOURCE_BARRIER_FLAG_NONE,
                       D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY,
                       D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY}) {
      Alias.Flags = Flags;
      Lists.pfnResourceBarrier(List, 1, &Alias);
      Good &= LastError == S_OK;
      Alias.Flags = Flags | D3D12DDI_RESOURCE_BARRIER_FLAG_0022_ATOMIC_COPY;
      Lists.pfnResourceBarrier(List, 1, &Alias);
      Good &= LastError == S_OK;
    }
    Alias.Flags = D3D12DDI_RESOURCE_BARRIER_FLAG_0022_ATOMIC_COPY |
                  D3D12DDI_RESOURCE_BARRIER_FLAG_0022_ALIASING;
    Lists.pfnResourceBarrier(List, 1, &Alias);
    Good &= LastError == S_OK;
    Alias.Flags = static_cast<D3D12DDI_RESOURCE_BARRIER_FLAGS>(16);
    Lists.pfnResourceBarrier(List, 1, &Alias);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Alias.Flags = D3D12DDI_RESOURCE_BARRIER_FLAG_0022_ALIASING;
    Alias.Ranged.Subresource = 3;
    Alias.Ranged.Range = {1, 64};
    Lists.pfnResourceBarrier(List, 1, &Alias);
    Good &= LastError == S_OK;
    for (auto Range : {D3D12DDI_RANGE{4, 4}, {4, 3}}) {
      Alias.Ranged.Range = Range;
      Lists.pfnResourceBarrier(List, 1, &Alias);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
    }
    Alias.Ranged.Range = {1, 64};
    Alias.Ranged.hResource.pDrvPrivate = &Other;
    Lists.pfnResourceBarrier(List, 1, &Alias);
    Good &= LastError == E_INVALIDARG;
    Core.pfnDestroyPipelineState(Device, Pipeline);
    Good &= Owner.LivePipelines == 0;
    for (auto Invalid : {Pipeline, InvalidPipeline}) {
      LastError = S_OK;
      Lists.pfnSetPipelineState(List, Invalid);
      Good &= LastError == E_INVALIDARG;
    }
    LastError = S_OK;
    Core.pfnDestroyPipelineState(Device, Pipeline);
    Good &= LastError == E_INVALIDARG && Owner.LivePipelines == 0;
    LastError = S_OK;
    Lists.pfnDispatch(List, 2, 1, 1);
    Good &= LastError == S_OK;
    // A one-dimensional grid may pass more than 65535 groups
    // (Max1DDispatchSize); no other grid may.
    Lists.pfnDispatch(List, 70000, 1, 1);
    Good &= LastError == S_OK;
    for (std::array<UINT, 3> Grid :
         {std::array<UINT, 3>{65536, 2, 1}, std::array<UINT, 3>{1, 65536, 1},
          std::array<UINT, 3>{65536, 1, 2}}) {
      Lists.pfnDispatch(List, Grid[0], Grid[1], Grid[2]);
      Good &= LastError == E_INVALIDARG;
      LastError = S_OK;
    }
    Core.pfnResetCommandPool(Device, Pool);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Queues.pfnExecuteCommandLists(Queue, 1, &List);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Lists.pfnCloseCommandList(List);
    Queues.pfnExecuteCommandLists(Queue, 1, &List);
    Queues.pfnExecuteCommandLists(Queue, 1, &List);
    Good &= LastError == S_OK;
    Core.pfnResetCommandPool(Device, Pool);
    Queues.pfnExecuteCommandLists(Queue, 1, &List);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Lists.pfnResetCommandList(List, &Reset);
    Lists.pfnCloseCommandList(List);
    Queues.pfnExecuteCommandLists(Queue, 1, &List);
    Good &= LastError == S_OK;
    Core.pfnDestroyCommandQueue(OtherDevice, Queue);
    Good &= LastError == E_INVALIDARG && Owner.LiveCommandQueues == 1;
    LastError = S_OK;
    Core.pfnDestroyCommandPool(Device, Pool);
    Queues.pfnExecuteCommandLists(Queue, 1, &List);
    Good &= LastError == E_INVALIDARG;
    Core.pfnDestroyCommandList(Device, List);
    LastError = E_FAIL;
    Lists.pfnDispatch(List, 1, 1, 1);
    Good &= LastError == E_FAIL;
    Core.pfnDestroyCommandRecorder(Device, Recorder);
    LastError = S_OK;
    Core.pfnDestroyCommandRecorder(Device, Recorder);
    Good &= LastError == E_INVALIDARG && Owner.LiveCommandRecorders == 0;
    LastError = S_OK;
    Core.pfnResetCommandPool(Device, Pool);
    Good &= LastError == E_INVALIDARG && Owner.LiveCommandPools == 0;
    Core.pfnDestroyCommandQueue(Device, Queue);
    LastError = E_FAIL;
    Queues.pfnExecuteCommandLists(Queue, 1, &List);
    Good &= LastError == E_FAIL;
    LastError = S_OK;
    Core.pfnDestroyCommandQueue(Device, Queue);
    Good &= LastError == E_INVALIDARG;
    Good &= LiveFences == 0 && FenceValues[1] == FenceValues[0] &&
            FenceValues[1] >= 6;
    Good &= Owner.LiveCommandQueues == 0 && Owner.LiveCommandRecorders == 0 &&
            Owner.LiveCommandLists == 0 && Owner.LiveCommandPools == 0;
  } else
    Core.pfnDestroyPipelineState(Device, Pipeline);
  Core.pfnDestroyBlendState(Device, BlendHandle);
  Core.pfnDestroyDepthStencilState(Device, DepthHandle);
  Core.pfnDestroyRasterizerState(Device, RasterHandle);
  Core.pfnDestroyRootSignature(Device, Root);
  Good &= Owner.LivePipelines == 0 && Owner.LiveCompiledShaders == 0 &&
          Owner.LiveRootSignatures == 0 && Owner.LiveImmutableStates == 0;

  D3D12DDIARG_CREATE_COMMAND_POOL_0040 PoolArgs{};
  Storage PoolStorage(Core.pfnCalcPrivateCommandPoolSize(Device, &PoolArgs));
  D3D12DDI_HCOMMANDPOOL_0040 Pool{PoolStorage.data()};
  Good &= Core.pfnCreateCommandPool(Device, &PoolArgs, Pool) == S_OK;
  Core.pfnResetCommandPool(Device, Pool);
  Core.pfnDestroyCommandPool(OtherDevice, Pool);
  Good &= LastError == E_INVALIDARG && Owner.LiveCommandPools == 1;
  Core.pfnDestroyCommandPool(Device, Pool);
  Good &= Owner.LiveCommandPools == 0;
  // The DDI admits D3D12DDI_MAX_ROOT_COST, twice the API's 64-DWORD cost.
  D3D12DDI_ROOT_PARAMETER_0013 Parameters[D3D12DDI_MAX_ROOT_COST + 1] = {};
  for (auto &Parameter : Parameters) {
    Parameter.ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_UAV;
    Parameter.ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_ALL;
    Parameter.Descriptor.ShaderRegister = 3;
  }
  RootDesc.NumParameters = D3D12DDI_MAX_ROOT_COST + 1;
  RootDesc.pRootParameters = Parameters;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) == 0;
  RootDesc.NumParameters = 2;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) == 0;
  Parameters[1].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_SRV;
  Storage BufferRootStorage(
      Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs));
  D3D12DDI_HROOTSIGNATURE BufferRoot{BufferRootStorage.data()};
  Good &= Core.pfnCreateRootSignature(Device, &RootArgs, BufferRoot) == S_OK;
  Good &= Core.pfnCreateRootSignature(Device, &RootArgs, BufferRoot) ==
              E_INVALIDARG &&
          Owner.LiveRootSignatures == 1;
  Core.pfnDestroyRootSignature(OtherDevice, BufferRoot);
  Good &= LastError == E_INVALIDARG && Owner.LiveRootSignatures == 1;
  Core.pfnDestroyRootSignature(Device, BufferRoot);
  Good &= Owner.LiveRootSignatures == 0;
  for (auto InvalidRoot :
       {BufferRoot, D3D12DDI_HROOTSIGNATURE{reinterpret_cast<void *>(1)}}) {
    LastError = S_OK;
    Core.pfnDestroyRootSignature(Device, InvalidRoot);
    Good &= LastError == E_INVALIDARG && Owner.LiveRootSignatures == 0;
  }
  Parameters[1].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_UAV;
  for (auto Visibility :
       {D3D12DDI_SHADER_VISIBILITY_VERTEX, D3D12DDI_SHADER_VISIBILITY_HULL,
        D3D12DDI_SHADER_VISIBILITY_DOMAIN, D3D12DDI_SHADER_VISIBILITY_GEOMETRY,
        D3D12DDI_SHADER_VISIBILITY_PIXEL}) {
    Parameters[0].ShaderVisibility = Visibility;
    Parameters[1].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_ALL;
    Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) == 0 &&
            LastError == E_INVALIDARG;
    Parameters[1].ShaderVisibility = Visibility;
    Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) == 0 &&
            LastError == E_INVALIDARG;
    Parameters[1].ShaderVisibility =
        Visibility == D3D12DDI_SHADER_VISIBILITY_PIXEL
            ? D3D12DDI_SHADER_VISIBILITY_VERTEX
            : D3D12DDI_SHADER_VISIBILITY_PIXEL;
    Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) != 0;
    Good &= Core.pfnCreateRootSignature(Device, &RootArgs, BufferRoot) == S_OK;
    Core.pfnDestroyRootSignature(Device, BufferRoot);
  }
  Parameters[0].ShaderVisibility = Parameters[1].ShaderVisibility =
      D3D12DDI_SHADER_VISIBILITY_ALL;
  Parameters[1].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_CBV;
  Storage CBVRootStorage(
      Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs));
  D3D12DDI_HROOTSIGNATURE CBVRoot{CBVRootStorage.data()};
  Good &= Core.pfnCreateRootSignature(Device, &RootArgs, CBVRoot) == S_OK;
  Core.pfnDestroyRootSignature(Device, CBVRoot);
  Parameters[0].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_CBV;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) == 0;
  Good &= Owner.LiveRootSignatures == 0;
  Parameters[1].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  Parameters[1].Constants.Num32BitValues = 5;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) == 0;
  RootDesc.NumParameters = D3D12DDI_MAX_ROOT_COST;
  for (UINT I = 0; I < D3D12DDI_MAX_ROOT_COST; ++I) {
    Parameters[I].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    Parameters[I].Constants.ShaderRegister = I;
    Parameters[I].Constants.Num32BitValues = 1;
  }
  Storage FullRootStorage(
      Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs));
  D3D12DDI_HROOTSIGNATURE FullRoot{FullRootStorage.data()};
  Good &= Core.pfnCreateRootSignature(Device, &RootArgs, FullRoot) == S_OK;
  Core.pfnDestroyRootSignature(Device, FullRoot);
  Parameters[0].Constants.Num32BitValues = 2;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) == 0;
  Parameters[0].Constants.Num32BitValues = 0;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) == 0;
  Good &= Owner.LiveRootSignatures == 0;
  D3D12DDI_DESCRIPTOR_RANGE_0013 TableRange{};
  TableRange.RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_CBV;
  TableRange.NumDescriptors = 1;
  TableRange.BaseShaderRegister = 3;
  TableRange.OffsetInDescriptorsFromTableStart =
      std::numeric_limits<UINT>::max();
  RootDesc.NumParameters = 1;
  Parameters[0] = {};
  Parameters[0].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  Parameters[0].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_ALL;
  Parameters[0].DescriptorTable.NumDescriptorRanges = 1;
  Parameters[0].DescriptorTable.pDescriptorRanges = &TableRange;
  Storage TableRootStorage(
      Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs));
  D3D12DDI_HROOTSIGNATURE TableRoot{TableRootStorage.data()};
  Good &= Core.pfnCreateRootSignature(Device, &RootArgs, TableRoot) == S_OK;
  Core.pfnDestroyRootSignature(Device, TableRoot);
  for (auto Type :
       {D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV, D3D12DDI_DESCRIPTOR_RANGE_TYPE_UAV,
        D3D12DDI_DESCRIPTOR_RANGE_TYPE_CBV}) {
    TableRange.RangeType = Type;
    TableRange.NumDescriptors = 2;
    Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) != 0;
    Good &= Core.pfnCreateRootSignature(Device, &RootArgs, TableRoot) == S_OK;
    Core.pfnDestroyRootSignature(Device, TableRoot);
  }
  TableRange.RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_SRV;
  RootDesc.NumParameters = 2;
  Parameters[1] = {};
  Parameters[1].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_SRV;
  Parameters[1].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_ALL;
  Parameters[1].Descriptor.ShaderRegister = 4;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) == 0 &&
          LastError == E_INVALIDARG;
  Parameters[1].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_VERTEX;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) == 0 &&
          LastError == E_INVALIDARG;
  Parameters[0].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_PIXEL;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) != 0;
  Good &= Core.pfnCreateRootSignature(Device, &RootArgs, TableRoot) == S_OK;
  Core.pfnDestroyRootSignature(Device, TableRoot);
  Parameters[1].ShaderVisibility = D3D12DDI_SHADER_VISIBILITY_PIXEL;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) == 0 &&
          LastError == E_INVALIDARG;
  Parameters[0].ShaderVisibility = Parameters[1].ShaderVisibility =
      D3D12DDI_SHADER_VISIBILITY_ALL;
  Parameters[1].ParameterType = D3D12DDI_ROOT_PARAMETER_TYPE_UAV;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) != 0;
  Good &= Core.pfnCreateRootSignature(Device, &RootArgs, TableRoot) == S_OK;
  Core.pfnDestroyRootSignature(Device, TableRoot);
  RootDesc.NumParameters = 1;
  TableRange.RangeType = D3D12DDI_DESCRIPTOR_RANGE_TYPE_CBV;
  for (UINT Count : {65u, 4096u, std::numeric_limits<UINT>::max()}) {
    TableRange.NumDescriptors = Count;
    LastError = S_OK;
    Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) != 0 &&
            LastError == S_OK;
    Good &= Core.pfnCreateRootSignature(Device, &RootArgs, TableRoot) == S_OK;
    Core.pfnDestroyRootSignature(Device, TableRoot);
  }
  std::array<D3D12DDI_DESCRIPTOR_RANGE_0013, 2> WideRanges{TableRange,
                                                           TableRange};
  WideRanges[1].NumDescriptors = 1;
  WideRanges[1].RegisterSpace += 1;
  WideRanges[1].OffsetInDescriptorsFromTableStart =
      std::numeric_limits<UINT>::max();
  Parameters[0].DescriptorTable = {2, WideRanges.data()};
  Good &= !Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) &&
          LastError == E_INVALIDARG;
  WideRanges[1].OffsetInDescriptorsFromTableStart = 1;
  LastError = S_OK;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) != 0 &&
          LastError == S_OK;
  WideRanges[1].RegisterSpace = WideRanges[0].RegisterSpace;
  WideRanges[1].BaseShaderRegister = 4098;
  Good &= !Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) &&
          LastError == E_INVALIDARG;
  WideRanges[0].NumDescriptors = 4096;
  WideRanges[1].BaseShaderRegister = WideRanges[0].BaseShaderRegister + 4096;
  LastError = S_OK;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) != 0 &&
          LastError == S_OK;
  Parameters[0].DescriptorTable = {1, &TableRange};
  TableRange.NumDescriptors = 1;
  TableRange.BaseShaderRegister = std::numeric_limits<UINT>::max();
  TableRange.NumDescriptors = 2;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) == 0 &&
          LastError == E_INVALIDARG;
  TableRange.BaseShaderRegister = 3;
  TableRange.NumDescriptors = 64;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) != 0;
  Good &= Core.pfnCreateRootSignature(Device, &RootArgs, TableRoot) == S_OK;
  Core.pfnDestroyRootSignature(Device, TableRoot);
  TableRange.NumDescriptors = 0;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) == 0 &&
          LastError == E_INVALIDARG;
  TableRange.NumDescriptors = 1;
  TableRange.Flags =
      D3D12DDI_DESCRIPTOR_RANGE_FLAG_0013_DESCRIPTORS_VOLATILE |
      D3D12DDI_DESCRIPTOR_RANGE_FLAG_0052_DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) == 0 &&
          LastError == E_INVALIDARG;
  Parameters[0].DescriptorTable.NumDescriptorRanges = 0;
  Good &= Core.pfnCalcPrivateRootSignatureSize(Device, &RootArgs) == 0 &&
          LastError == E_INVALIDARG;
  Good &= testQueueWorkerFailure(Device, Core);
  D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 HeapArgs{};
  HeapArgs.Type = D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  HeapArgs.NodeMask = 1;
  HeapArgs.NumDescriptors = 4;
  HeapArgs.Flags = D3D12DDI_DESCRIPTOR_HEAP_FLAG_CPU_VISIBLE;
  auto BadHeapArgs = HeapArgs;
  BadHeapArgs.NumDescriptors = 0;
  Good &= Core.pfnCalcPrivateDescriptorHeapSize(Device, &BadHeapArgs) == 0;
  BadHeapArgs.NumDescriptors = 1000001;
  Good &= Core.pfnCalcPrivateDescriptorHeapSize(Device, &BadHeapArgs) == 0;
  Storage CPUHeapStorage(
      Core.pfnCalcPrivateDescriptorHeapSize(Device, &HeapArgs));
  D3D12DDI_HDESCRIPTORHEAP CPUHeap{CPUHeapStorage.data()};
  Good &= Core.pfnCreateDescriptorHeap(Device, &HeapArgs, CPUHeap) == S_OK;
  Good &=
      Core.pfnCreateDescriptorHeap(Device, &HeapArgs, CPUHeap) == E_INVALIDARG;
  auto CPUBase = Core.pfnGetCPUDescriptorHandleForHeapStart(Device, CPUHeap);
  Good &= CPUBase.ptr &&
          !Core.pfnGetGPUDescriptorHandleForHeapStart(Device, CPUHeap).ptr;
  HeapArgs.Flags |= D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  Storage GPUHeapStorage(
      Core.pfnCalcPrivateDescriptorHeapSize(Device, &HeapArgs));
  D3D12DDI_HDESCRIPTORHEAP GPUHeap{GPUHeapStorage.data()};
  Good &= Core.pfnCreateDescriptorHeap(Device, &HeapArgs, GPUHeap) == S_OK;
  auto GPUCPUBase = Core.pfnGetCPUDescriptorHandleForHeapStart(Device, GPUHeap);
  Good &= GPUCPUBase.ptr &&
          Core.pfnGetGPUDescriptorHandleForHeapStart(Device, GPUHeap).ptr;
  UINT Stride = Core.pfnGetDescriptorSizeInBytes(Device, HeapArgs.Type);
  D3D12DDI_CONSTANT_BUFFER_VIEW_DESC NullView{};
  NullView.SizeInBytes = 256;
  NullView.Padding = 0xcccccccc;
  LastError = S_OK;
  Core.pfnCreateConstantBufferView(Device, &NullView, CPUBase);
  Good &= LastError == S_OK;
  NullView.SizeInBytes = 512;
  D3D12DDI_CPU_DESCRIPTOR_HANDLE Second{CPUBase.ptr + Stride};
  Core.pfnCreateConstantBufferView(Device, &NullView, Second);
  if (CPUBase.ptr && GPUCPUBase.ptr) {
    std::vector<unsigned char> Expected(2 * Stride);
    std::memcpy(Expected.data(), reinterpret_cast<void *>(CPUBase.ptr),
                Expected.size());
    Core.pfnCopyDescriptorsSimple(Device, 2, GPUCPUBase, CPUBase,
                                  HeapArgs.Type);
    Good &=
        std::memcmp(Expected.data(), reinterpret_cast<void *>(GPUCPUBase.ptr),
                    Expected.size()) == 0;
    D3D12DDI_CPU_DESCRIPTOR_HANDLE Destinations[] = {
        {GPUCPUBase.ptr + 2 * Stride}, {GPUCPUBase.ptr + 3 * Stride}};
    UINT Count = 2;
    auto **Malloc = feme::warp::test::findImportSlot("malloc");
    if (Malloc) {
      OriginalMalloc = reinterpret_cast<decltype(OriginalMalloc)>(*Malloc);
      DescriptorCopyAllocations = 0;
      bool Installed = feme::warp::test::setImportSlot(
          Malloc, reinterpret_cast<void *>(&countDescriptorCopyMalloc));
      Core.pfnCopyDescriptors(Device, 2, Destinations, nullptr, 1, &CPUBase,
                              &Count, HeapArgs.Type);
      bool Restored = feme::warp::test::setImportSlot(
          Malloc, reinterpret_cast<void *>(OriginalMalloc));
      if (DescriptorCopyAllocations)
        std::fprintf(stderr, "Descriptor copy allocated temporary storage\n");
      Good &= Installed && Restored && !DescriptorCopyAllocations;
    } else {
      Good = false;
    }
    Good &= std::memcmp(Expected.data(),
                        reinterpret_cast<void *>(Destinations[0].ptr),
                        Expected.size()) == 0;
    const D3D12DDI_CPU_DESCRIPTOR_HANDLE Sources[] = {Second, CPUBase, CPUBase};
    const UINT SourceSizes[] = {1, 0, 1};
    Core.pfnCopyDescriptors(Device, 1, &GPUCPUBase, &Count, 3, Sources,
                            SourceSizes, HeapArgs.Type);
    auto *Copied = reinterpret_cast<const unsigned char *>(GPUCPUBase.ptr);
    Good &= std::memcmp(Copied, Expected.data() + Stride, Stride) == 0 &&
            std::memcmp(Copied + Stride, Expected.data(), Stride) == 0;
    const D3D12DDI_CPU_DESCRIPTOR_HANDLE InvalidDestinations[] = {
        GPUCPUBase, {GPUCPUBase.ptr + 1}};
    LastError = S_OK;
    Core.pfnCopyDescriptors(Device, 2, InvalidDestinations, nullptr, 1,
                            &CPUBase, &Count, HeapArgs.Type);
    Good &= LastError == E_INVALIDARG &&
            std::memcmp(Copied, Expected.data() + Stride, Stride) == 0 &&
            std::memcmp(Copied + Stride, Expected.data(), Stride) == 0;
    LastError = S_OK;
    Core.pfnCopyDescriptorsSimple(Device, 1, CPUBase, GPUCPUBase,
                                  HeapArgs.Type);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Core.pfnCopyDescriptorsSimple(Device, 5, GPUCPUBase, CPUBase,
                                  HeapArgs.Type);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    D3D12DDI_CPU_DESCRIPTOR_HANDLE Misaligned{CPUBase.ptr + 1};
    Core.pfnCreateConstantBufferView(Device, &NullView, Misaligned);
    Good &= LastError == E_INVALIDARG;
    LastError = S_OK;
    Core.pfnCreateConstantBufferView(OtherDevice, &NullView, CPUBase);
    Good &= LastError == E_INVALIDARG;
    Good &= std::memcmp(Expected.data(), reinterpret_cast<void *>(CPUBase.ptr),
                        Expected.size()) == 0;
    D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 SRV{};
    SRV.ResourceDimension = D3D12DDI_RD_BUFFER;
    SRV.Shader4ComponentMapping = D3D12DDI_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    SRV.Format = DXGI_FORMAT_R32_TYPELESS;
    SRV.Buffer.NumElements = 4;
    SRV.Buffer.Flags = D3D12DDI_BUFFER_SRV_FLAG_RAW;
    D3D12DDI_CPU_DESCRIPTOR_HANDLE Third{CPUBase.ptr + 2 * Stride};
    LastError = S_OK;
    Core.pfnCreateShaderResourceView(Device, &SRV, Third);
    Good &= LastError == S_OK;
    std::vector<unsigned char> Before(Stride);
    std::memcpy(Before.data(), reinterpret_cast<void *>(Third.ptr), Stride);
    SRV.Buffer.FirstElement = std::numeric_limits<UINT64>::max();
    Core.pfnCreateShaderResourceView(Device, &SRV, Third);
    Good &= LastError == E_INVALIDARG &&
            std::memcmp(Before.data(), reinterpret_cast<void *>(Third.ptr),
                        Stride) == 0;
    SRV.Buffer.FirstElement = std::numeric_limits<UINT64>::max() / 4;
    Core.pfnCreateShaderResourceView(Device, &SRV, Third);
    Good &= LastError == E_INVALIDARG &&
            std::memcmp(Before.data(), reinterpret_cast<void *>(Third.ptr),
                        Stride) == 0;
    SRV.Buffer.FirstElement = 0;
    SRV.Buffer.StructureByteStride = 8;
    SRV.Buffer.Flags = D3D12DDI_BUFFER_SRV_FLAG_NONE;
    SRV.Format = DXGI_FORMAT_UNKNOWN;
    LastError = S_OK;
    Core.pfnCreateShaderResourceView(Device, &SRV, Third);
    Good &= LastError == S_OK;
    SRV.Buffer.StructureByteStride = 6;
    Core.pfnCreateShaderResourceView(Device, &SRV, Third);
    Good &= LastError == E_INVALIDARG;
    D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 UAV{};
    UAV.ResourceDimension = D3D12DDI_RD_BUFFER;
    UAV.Format = DXGI_FORMAT_R32_TYPELESS;
    UAV.Buffer.NumElements = 4;
    UAV.Buffer.Flags = D3D12DDI_BUFFER_UAV_FLAG_RAW;
    D3D12DDI_CPU_DESCRIPTOR_HANDLE Fourth{CPUBase.ptr + 3 * Stride};
    LastError = S_OK;
    Core.pfnCreateUnorderedAccessView(Device, &UAV, Fourth);
    Good &= LastError == S_OK;
    UAV.Buffer.hDrvCounterResource = {reinterpret_cast<void *>(1)};
    Core.pfnCreateUnorderedAccessView(Device, &UAV, Fourth);
    Good &= LastError == E_INVALIDARG;
    UAV.Buffer.hDrvCounterResource = {};
    std::memcpy(Before.data(), reinterpret_cast<void *>(Fourth.ptr), Stride);
    UAV.Buffer.CounterOffsetInBytes = 4096;
    Core.pfnCreateUnorderedAccessView(Device, &UAV, Fourth);
    Good &= LastError == E_INVALIDARG &&
            std::memcmp(Before.data(), reinterpret_cast<void *>(Fourth.ptr),
                        Stride) == 0;
    UAV.Buffer.CounterOffsetInBytes = 0;
    SRV.Buffer.StructureByteStride = 0;
    for (auto Format :
         {DXGI_FORMAT_R8_UNORM,          DXGI_FORMAT_R8_UINT,
          DXGI_FORMAT_R8_SINT,           DXGI_FORMAT_R16_FLOAT,
          DXGI_FORMAT_R16_UINT,          DXGI_FORMAT_R16_SINT,
          DXGI_FORMAT_R8G8B8A8_UNORM,    DXGI_FORMAT_R8G8B8A8_UINT,
          DXGI_FORMAT_R8G8B8A8_SINT,     DXGI_FORMAT_R16G16B16A16_FLOAT,
          DXGI_FORMAT_R16G16B16A16_UINT, DXGI_FORMAT_R16G16B16A16_SINT,
          DXGI_FORMAT_R8G8_UINT,         DXGI_FORMAT_R8G8_SINT,
          DXGI_FORMAT_R16G16_UINT,       DXGI_FORMAT_R16G16_SINT,
          DXGI_FORMAT_R16G16_FLOAT,      DXGI_FORMAT_R32_FLOAT,
          DXGI_FORMAT_R32_UINT,          DXGI_FORMAT_R32_SINT,
          DXGI_FORMAT_R32G32_FLOAT,      DXGI_FORMAT_R32G32_UINT,
          DXGI_FORMAT_R32G32_SINT,       DXGI_FORMAT_R32G32B32A32_FLOAT,
          DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_SINT,
          DXGI_FORMAT_R8G8B8A8_SNORM,    DXGI_FORMAT_R16G16B16A16_UNORM,
          DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UINT,
          DXGI_FORMAT_R11G11B10_FLOAT,   DXGI_FORMAT_R9G9B9E5_SHAREDEXP,
          DXGI_FORMAT_B8G8R8A8_UNORM,    DXGI_FORMAT_B5G6R5_UNORM,
          DXGI_FORMAT_A4B4G4R4_UNORM}) {
      UINT Support = 0;
      Core.pfnCheckFormatSupport(Device, Format, &Support);
      UINT ExpectedSupport = D3D12DDI_FORMAT_SUPPORT_BUFFER;
      ExpectedSupport |= D3D12DDI_FORMAT_SUPPORT_UAV_READS |
                         D3D12DDI_FORMAT_SUPPORT_UAV_WRITES;
      if (feme::probe::warpFormatComponentType(Format) == 1)
        ExpectedSupport |= D3D12DDI_FORMAT_SUPPORT_SHADER_SAMPLE |
                           D3D12DDI_FORMAT_SUPPORT_SHADER_GATHER;
      // Every format here renders and multisamples; float and normalized ones
      // blend and unsigned integer ones take logic ops.
      ExpectedSupport |= D3D12DDI_FORMAT_SUPPORT_RENDERTARGET |
                         D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET |
                         D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD;
      if (feme::probe::warpFormatComponentType(Format) == 1)
        ExpectedSupport |= D3D12DDI_FORMAT_SUPPORT_BLENDABLE;
      if (feme::probe::warpFormatComponentType(Format) == 2)
        ExpectedSupport |= D3D12DDI_FORMAT_SUPPORT_OUTPUT_MERGER_LOGIC_OP;
      // Stock fetches every listed format except the shared-exponent one.
      if (Format != DXGI_FORMAT_R9G9B9E5_SHAREDEXP)
        ExpectedSupport |= D3D12DDI_FORMAT_SUPPORT_VERTEX_BUFFER;
      Good &= Support == ExpectedSupport;
      SRV.Format = UAV.Format = Format;
      UAV.Buffer.Flags = D3D12DDI_BUFFER_UAV_FLAG_NONE;
      LastError = S_OK;
      Core.pfnCreateShaderResourceView(Device, &SRV, Third);
      Good &= LastError == S_OK;
      std::memcpy(Before.data(), reinterpret_cast<void *>(Fourth.ptr), Stride);
      Core.pfnCreateUnorderedAccessView(Device, &UAV, Fourth);
      Good &= LastError == S_OK;
    }
    constexpr UINT Filtered = D3D12DDI_FORMAT_SUPPORT_SHADER_SAMPLE |
                              D3D12DDI_FORMAT_SUPPORT_SHADER_GATHER;
    constexpr UINT Blended = D3D12DDI_FORMAT_SUPPORT_RENDERTARGET |
                             D3D12DDI_FORMAT_SUPPORT_BLENDABLE |
                             D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET |
                             D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD;
    constexpr UINT MSLoad = D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD;
    for (auto [Format, ExpectedSupport] :
         std::initializer_list<std::pair<DXGI_FORMAT, UINT>>{
             {DXGI_FORMAT_UNKNOWN, D3D12DDI_FORMAT_SUPPORT_BUFFER},
             {DXGI_FORMAT_A8_UNORM, Filtered | Blended |
                                        D3D12DDI_FORMAT_SUPPORT_UAV_READS |
                                        D3D12DDI_FORMAT_SUPPORT_UAV_WRITES},
             {DXGI_FORMAT_R32G32B32_FLOAT,
              Filtered | Blended | D3D12DDI_FORMAT_SUPPORT_BUFFER |
                  D3D12DDI_FORMAT_SUPPORT_VERTEX_BUFFER},
             {DXGI_FORMAT_R32G32B32_UINT,
              D3D12DDI_FORMAT_SUPPORT_BUFFER |
                  D3D12DDI_FORMAT_SUPPORT_VERTEX_BUFFER |
                  D3D12DDI_FORMAT_SUPPORT_RENDERTARGET |
                  D3D12DDI_FORMAT_SUPPORT_OUTPUT_MERGER_LOGIC_OP |
                  D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET |
                  D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD},
             {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, Filtered | Blended},
             {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, Filtered | Blended},
             {DXGI_FORMAT_BC7_UNORM, Filtered},
             {DXGI_FORMAT_R8G8B8A8_TYPELESS, 0u},
             {DXGI_FORMAT_D32_FLOAT,
              D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET},
             {DXGI_FORMAT_B8G8R8X8_UNORM,
              Filtered | Blended | D3D12DDI_FORMAT_SUPPORT_BUFFER |
                  D3D12DDI_FORMAT_SUPPORT_VERTEX_BUFFER},
             {DXGI_FORMAT_B8G8R8X8_UNORM_SRGB, Filtered | Blended},
             {DXGI_FORMAT_R8G8_B8G8_UNORM, Filtered},
             {DXGI_FORMAT_G8R8_G8B8_UNORM, Filtered},
             {DXGI_FORMAT_R24_UNORM_X8_TYPELESS, Filtered | MSLoad},
             {DXGI_FORMAT_X24_TYPELESS_G8_UINT, MSLoad},
             {DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, Filtered | MSLoad},
             {DXGI_FORMAT_X32_TYPELESS_G8X24_UINT, MSLoad},
             {DXGI_FORMAT_YUY2, 0u},
             {DXGI_FORMAT_NV11, D3D12DDI_FORMAT_SUPPORT_NOT_SUPPORTED},
             {DXGI_FORMAT_P208, D3D12DDI_FORMAT_SUPPORT_NOT_SUPPORTED},
             {DXGI_FORMAT_V208, D3D12DDI_FORMAT_SUPPORT_NOT_SUPPORTED},
             {DXGI_FORMAT_V408, D3D12DDI_FORMAT_SUPPORT_NOT_SUPPORTED}}) {
      UINT Support = ~0u;
      Core.pfnCheckFormatSupport(Device, Format, &Support);
      Good &= Support == ExpectedSupport;
    }
    for (UINT Mapping : {0x168du, 0x1684u, 0x1680u}) {
      SRV.Shader4ComponentMapping = Mapping;
      LastError = S_OK;
      Core.pfnCreateShaderResourceView(Device, &SRV, Third);
      Good &= LastError == S_OK;
    }
    std::memcpy(Before.data(), reinterpret_cast<void *>(Third.ptr), Stride);
    for (UINT Mapping : {0u, 0x1006u, 0x1007u, 0x3000u}) {
      SRV.Shader4ComponentMapping = Mapping;
      LastError = S_OK;
      Core.pfnCreateShaderResourceView(Device, &SRV, Third);
      Good &= LastError == E_INVALIDARG &&
              std::memcmp(Before.data(), reinterpret_cast<void *>(Third.ptr),
                          Stride) == 0;
    }
    SRV.Shader4ComponentMapping = 0x1684;
    SRV.Format = DXGI_FORMAT_R32_TYPELESS;
    SRV.Buffer.Flags = D3D12DDI_BUFFER_SRV_FLAG_RAW;
    LastError = S_OK;
    Core.pfnCreateShaderResourceView(Device, &SRV, Third);
    Good &= LastError == E_NOTIMPL &&
            std::memcmp(Before.data(), reinterpret_cast<void *>(Third.ptr),
                        Stride) == 0;
    SRV.Format = DXGI_FORMAT_R32G32B32A32_SINT;
    SRV.Buffer.Flags = D3D12DDI_BUFFER_SRV_FLAG_NONE;
    SRV.Shader4ComponentMapping = D3D12DDI_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    SRV.Buffer.FirstElement = std::numeric_limits<UINT64>::max() / 16;
    LastError = S_OK;
    Core.pfnCreateShaderResourceView(Device, &SRV, Third);
    Good &= LastError == E_INVALIDARG &&
            std::memcmp(Before.data(), reinterpret_cast<void *>(Third.ptr),
                        Stride) == 0;
    ++SRV.Buffer.FirstElement;
    LastError = S_OK;
    Core.pfnCreateShaderResourceView(Device, &SRV, Third);
    Good &= LastError == E_INVALIDARG &&
            std::memcmp(Before.data(), reinterpret_cast<void *>(Third.ptr),
                        Stride) == 0;
    SRV.Buffer.FirstElement = 0;
    std::memcpy(Before.data(), reinterpret_cast<void *>(Third.ptr), Stride);
    SRV.Format = DXGI_FORMAT_R8G8_B8G8_UNORM;
    Core.pfnCreateShaderResourceView(Device, &SRV, Third);
    Good &= LastError == E_NOTIMPL &&
            std::memcmp(Before.data(), reinterpret_cast<void *>(Third.ptr),
                        Stride) == 0;
    LastError = S_OK;
    UAV.Format = DXGI_FORMAT_R32_UINT;
    Core.pfnCreateUnorderedAccessView(OtherDevice, &UAV, Fourth);
    Good &= LastError == E_INVALIDARG;
    std::memcpy(Expected.data(), reinterpret_cast<void *>(Third.ptr),
                Expected.size());
    Core.pfnCopyDescriptorsSimple(Device, 2, GPUCPUBase, Third, HeapArgs.Type);
    Good &=
        std::memcmp(Expected.data(), reinterpret_cast<void *>(GPUCPUBase.ptr),
                    Expected.size()) == 0;
    D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 TextureView{};
    TextureView.ResourceDimension = D3D12DDI_RD_TEXTURE2D;
    TextureView.Format = DXGI_FORMAT_R32G32B32A32_UINT;
    TextureView.Shader4ComponentMapping =
        D3D12DDI_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    TextureView.Tex2D.MipLevels = 1;
    TextureView.Tex2D.ArraySize = 2;
    for (auto Format :
         {DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM_SRGB,
          DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM_SRGB,
          DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM_SRGB,
          DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_SNORM, DXGI_FORMAT_BC5_UNORM,
          DXGI_FORMAT_BC5_SNORM, DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC6H_SF16,
          DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM_SRGB}) {
      auto Compressed = TextureView;
      Compressed.Format = Format;
      LastError = S_OK;
      Core.pfnCreateShaderResourceView(Device, &Compressed, Third);
      Good &= LastError == S_OK;
      std::memcpy(Before.data(), reinterpret_cast<void *>(Third.ptr), Stride);
      for (auto Dimension : {D3D12DDI_RD_TEXTURE1D, D3D12DDI_RD_TEXTURE3D}) {
        auto Invalid = Compressed;
        Invalid.ResourceDimension = Dimension;
        LastError = S_OK;
        Core.pfnCreateShaderResourceView(Device, &Invalid, Third);
        Good &= LastError == E_INVALIDARG &&
                std::memcmp(Before.data(), reinterpret_cast<void *>(Third.ptr),
                            Stride) == 0;
      }
      D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 Cube{};
      Cube.ResourceDimension = D3D12DDI_RD_TEXTURECUBE;
      Cube.Format = Format;
      Cube.Shader4ComponentMapping =
          D3D12DDI_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      Cube.TexCube.MostDetailedMip = 1;
      Cube.TexCube.MipLevels = 1;
      for (UINT Cubes : {1u, 2u}) {
        Cube.TexCube.NumCubes = Cubes;
        Cube.TexCube.First2DArrayFace = Cubes == 1 ? 0 : 6;
        LastError = S_OK;
        Core.pfnCreateShaderResourceView(Device, &Cube, Third);
        Good &= LastError == S_OK;
      }
      std::memcpy(Before.data(), reinterpret_cast<void *>(Third.ptr), Stride);
      for (UINT Case = 0; Case < 8; ++Case) {
        auto Invalid = Cube;
        switch (Case) {
        case 0:
          Invalid.TexCube.NumCubes = 0;
          break;
        case 1:
          Invalid.TexCube.NumCubes = 2048 / 6 + 1;
          break;
        case 2:
          Invalid.TexCube.First2DArrayFace = 1;
          break;
        case 3:
          Invalid.TexCube.First2DArrayFace = 2046;
          break;
        case 4:
          Invalid.TexCube.MostDetailedMip = FeMeWarpMaxImageMipLevels;
          break;
        case 5:
          Invalid.TexCube.MipLevels = 0;
          break;
        case 6:
          Invalid.TexCube.MipLevels = FeMeWarpMaxImageMipLevels;
          break;
        case 7:
          Invalid.TexCube.ResourceMinLODClamp = -0.5f;
          break;
        }
        LastError = S_OK;
        Core.pfnCreateShaderResourceView(Device, &Invalid, Third);
        Good &= LastError == E_INVALIDARG &&
                std::memcmp(Before.data(), reinterpret_cast<void *>(Third.ptr),
                            Stride) == 0;
      }
    }
    LastError = S_OK;
    Core.pfnCreateShaderResourceView(Device, &TextureView, Third);
    Good &= LastError == S_OK;
    std::memcpy(Before.data(), reinterpret_cast<void *>(Third.ptr), Stride);
    for (UINT Case = 0; Case < 6; ++Case) {
      auto Invalid = TextureView;
      switch (Case) {
      case 0:
        Invalid.Tex2D.MipLevels = 0;
        break;
      case 1:
        Invalid.Tex2D.MostDetailedMip = FeMeWarpMaxImageMipLevels;
        break;
      case 2:
        Invalid.Tex2D.ArraySize = 0;
        break;
      case 3:
        Invalid.Tex2D.FirstArraySlice = 2048;
        break;
      case 4:
        Invalid.Tex2D.PlaneSlice = 1;
        break;
      case 5:
        Invalid.Tex2D.ResourceMinLODClamp =
            std::numeric_limits<float>::quiet_NaN();
        break;
      }
      LastError = S_OK;
      Core.pfnCreateShaderResourceView(Device, &Invalid, Third);
      Good &= LastError == (Case == 4 ? E_NOTIMPL : E_INVALIDARG) &&
              std::memcmp(Before.data(), reinterpret_cast<void *>(Third.ptr),
                          Stride) == 0;
    }
    // Tiled resources tier 2 admits a finite nonnegative view clamp.
    auto Clamped = TextureView;
    Clamped.Tex2D.ResourceMinLODClamp = 0.5f;
    LastError = S_OK;
    Core.pfnCreateShaderResourceView(Device, &Clamped, Third);
    Good &= LastError == S_OK;
    D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 TextureUAV{};
    TextureUAV.ResourceDimension = D3D12DDI_RD_TEXTURE2D;
    TextureUAV.Format = DXGI_FORMAT_R32G32B32A32_UINT;
    TextureUAV.Tex2D.ArraySize = 2;
    LastError = S_OK;
    Core.pfnCreateUnorderedAccessView(Device, &TextureUAV, Fourth);
    Good &= LastError == S_OK;
    std::memcpy(Before.data(), reinterpret_cast<void *>(Fourth.ptr), Stride);
    for (auto Format :
         {DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM_SRGB,
          DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM_SRGB,
          DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM_SRGB,
          DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_SNORM, DXGI_FORMAT_BC5_UNORM,
          DXGI_FORMAT_BC5_SNORM, DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC6H_SF16,
          DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM_SRGB}) {
      auto Invalid = TextureUAV;
      Invalid.Format = Format;
      LastError = S_OK;
      Core.pfnCreateUnorderedAccessView(Device, &Invalid, Fourth);
      Good &= LastError == E_INVALIDARG &&
              std::memcmp(Before.data(), reinterpret_cast<void *>(Fourth.ptr),
                          Stride) == 0;
    }
    std::memcpy(Before.data(), reinterpret_cast<void *>(Fourth.ptr), Stride);
    for (UINT Case = 0; Case < 6; ++Case) {
      auto Invalid = TextureUAV;
      switch (Case) {
      case 0:
        Invalid.Tex2D.MipSlice = FeMeWarpMaxImageMipLevels;
        break;
      case 1:
        Invalid.Tex2D.ArraySize = 0;
        break;
      case 2:
        Invalid.Tex2D.FirstArraySlice = 2048;
        break;
      case 3:
        Invalid.hDrvResource.pDrvPrivate = reinterpret_cast<void *>(1);
        break;
      case 4:
        Invalid.Tex2D.PlaneSlice = 1;
        break;
      case 5:
        Invalid.ResourceDimension = D3D12DDI_RD_TEXTURECUBE;
        break;
      }
      LastError = S_OK;
      Core.pfnCreateUnorderedAccessView(Device, &Invalid, Fourth);
      Good &= LastError == (Case >= 4 ? E_NOTIMPL : E_INVALIDARG) &&
              std::memcmp(Before.data(), reinterpret_cast<void *>(Fourth.ptr),
                          Stride) == 0;
    }
    D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 VolumeUAV{};
    VolumeUAV.ResourceDimension = D3D12DDI_RD_TEXTURE3D;
    VolumeUAV.Format = DXGI_FORMAT_R32G32B32A32_UINT;
    VolumeUAV.Tex3D.FirstW = 1;
    for (UINT Size : {2u, UINT_MAX}) {
      VolumeUAV.Tex3D.WSize = Size;
      LastError = S_OK;
      Core.pfnCreateUnorderedAccessView(Device, &VolumeUAV, Fourth);
      Good &= LastError == S_OK;
    }
    VolumeUAV.Tex3D.WSize = 2;
    std::memcpy(Before.data(), reinterpret_cast<void *>(Fourth.ptr), Stride);
    for (UINT Case = 0; Case < 6; ++Case) {
      auto Invalid = VolumeUAV;
      switch (Case) {
      case 0:
        Invalid.Tex3D.MipSlice = FeMeWarpMaxImageMipLevels;
        break;
      case 1:
        Invalid.Tex3D.WSize = 0;
        break;
      case 2:
        Invalid.Tex3D.FirstW = 2048;
        break;
      case 3:
        Invalid.Tex3D.FirstW = UINT_MAX;
        break;
      case 4:
        Invalid.Tex3D.WSize = 2048;
        break;
      case 5:
        Invalid.hDrvResource.pDrvPrivate = reinterpret_cast<void *>(1);
        break;
      }
      LastError = S_OK;
      Core.pfnCreateUnorderedAccessView(Device, &Invalid, Fourth);
      Good &= LastError == E_INVALIDARG &&
              std::memcmp(Before.data(), reinterpret_cast<void *>(Fourth.ptr),
                          Stride) == 0;
    }
  } else
    Good = false;
  Core.pfnDestroyDescriptorHeap(OtherDevice, GPUHeap);
  Good &= LastError == E_INVALIDARG;
  Core.pfnDestroyDescriptorHeap(Device, GPUHeap);
  Core.pfnDestroyDescriptorHeap(Device, CPUHeap);
  LastError = S_OK;
  Good &= !Core.pfnGetCPUDescriptorHandleForHeapStart(Device, CPUHeap).ptr &&
          LastError == E_INVALIDARG;
  Good &= Owner.LiveImmutableStates == 0;
  Good &= testSamplerDescriptors(Device, OtherDevice, Core);
  Good &= testRefusedListWork(Device, Core);
#ifdef FEME_WARP_DDI_0122
  Good &= testDDIRevisions(Device, Core);
#endif
  Good &= testNormalizedRootLayouts(Device, Core);
  Good &= testStaticSamplers(Device, Core);
  Good &= testRootMemoryAdmission(Device, Core);
  Good &= testCommandMemoryAdmission(Device, Core);
  Good &= testQueueSignatureMemoryAdmission(Device, Core);
  Good &= testCompilerMemoryAdmission(Tokens);
  Good &= testRootVolatility(Device, Core);
  Good &= Owner.LiveImmutableStates == 0 && Owner.LiveRootSignatures == 0;
  Good &= testQueueWorkerFailure(Device, Core, true);
  Good &= testQueueWorkerFailure(Device, Core, true, true);
  Good &= testQueueWorkerFailure(Device, Core, true, false, true);
  std::puts(Good ? "compiled DDI ownership PASS"
                 : "compiled DDI ownership FAIL");
  return Good;
}

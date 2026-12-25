//===- WarpHeapTests.cpp - Committed buffer DDI lifetimes
//------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "WarpAllocationInfo.h"
#include "WarpHeap.h"

#ifdef FEME_WARP_HEAP_TEST_LIBRARY
#include "WarpTables.h"
#endif

namespace feme::probe {
void setWarpResourceStateValidationForTest(bool Strict);
#ifdef FEME_WARP_HEAP_TEST_LIBRARY
void failWarpHistoryAllocationForTest(bool Fail);
#endif
} // namespace feme::probe

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <functional>
#include <limits>
#include <map>
#include <thread>
#include <vector>

namespace {
struct ErrorState {
  std::atomic<UINT> Calls{0};
  std::atomic<HRESULT> Result{S_OK};
  bool ValidCallbacks = true;
  UINT Allocations = 0;
  UINT Locks = 0;
  UINT Unlocks = 0;
  UINT Deallocations = 0;
  UINT ResidentCalls = 0;
  UINT EvictCalls = 0;
  UINT ExpectedPagingAllocations = 1;
  UINT64 ScratchBaseCharge = 0, ExpectedScratchBytes = 0;
  void *Memory = nullptr;
  HANDLE Resource = nullptr;
  D3DKMT_HANDLE AllocationHandle = 42;
  HRESULT AllocateResult = S_OK;
  HRESULT LockResult = S_OK;
  HRESULT UnlockResult = S_OK;
  HRESULT DeallocateResult = S_OK;
  HRESULT ResidentResult = S_OK;
  HRESULT EvictResult = S_OK;
  UINT32 ExpectedSize = 65536;
  D3D10DDIRESOURCE_TYPE ExpectedDimension = D3D10DDIRESOURCE_BUFFER;
  UINT ExpectedHeight = 1, ExpectedDepth = 1, ExpectedArraySize = 1,
       ExpectedMipLevels = 1;
  UINT32 ResidentFlags = 0;
  UINT32 EvictFlags = 0;
  feme::probe::WarpKmdAllocationInfo AllocatedInfo{};
  // Raw allocations (query heaps, shader-visible descriptor heaps, command
  // buffers) are tracked apart from the one heap allocation under test.
  std::map<D3DKMT_HANDLE, void *> RawMemory;
  D3DKMT_HANDLE NextRawHandle = 0x1000;
  UINT RawAllocations = 0;
};

// A raw allocation is a resource-less buffer that is not shared.
bool isRawAllocation(const D3D12DDICB_ALLOCATE_0022 *Args) {
  if (!Args || Args->hResource || Args->NumAllocations != 1 ||
      !Args->pAllocationInfo ||
      Args->pAllocationInfo->PrivateDriverDataSize !=
          sizeof(feme::probe::WarpKmdAllocationInfo))
    return false;
  auto *Info = static_cast<const feme::probe::WarpKmdAllocationInfo *>(
      Args->pAllocationInfo->pPrivateDriverData);
  return Info && Info->ResourceDimension == D3D10DDIRESOURCE_BUFFER &&
         !(Info->Flags & feme::probe::WarpAllocationFlagShared);
}

void APIENTRY setError(D3D12DDI_HRTDEVICE Device, HRESULT Result) {
  auto *State = static_cast<ErrorState *>(Device.handle);
  ++State->Calls;
  State->Result = Result;
}

HRESULT APIENTRY allocate(D3D12DDI_HRTDEVICE Device,
                          D3D12DDICB_ALLOCATE_0022 *Args) {
  auto *State = static_cast<ErrorState *>(Device.handle);
  if (isRawAllocation(Args)) {
    auto *Info = static_cast<feme::probe::WarpKmdAllocationInfo *>(
        Args->pAllocationInfo->pPrivateDriverData);
    if (Info->TotalSize % 4096 || Info->Width != Info->TotalSize) {
      State->ValidCallbacks = false;
      return E_INVALIDARG;
    }
    void *Memory = VirtualAlloc(nullptr, Info->TotalSize,
                                MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!Memory)
      return E_OUTOFMEMORY;
    ++State->RawAllocations;
    Args->pAllocationInfo->hAllocation = State->NextRawHandle++;
    State->RawMemory[Args->pAllocationInfo->hAllocation] = Memory;
    return S_OK;
  }
  ++State->Allocations;
  if (!Args || Args->NumAllocations != 1 || !Args->pAllocationInfo ||
      Args->pAllocationInfo->PrivateDriverDataSize !=
          sizeof(feme::probe::WarpKmdAllocationInfo)) {
    State->ValidCallbacks = false;
    return E_INVALIDARG;
  }
  auto *Info = static_cast<feme::probe::WarpKmdAllocationInfo *>(
      Args->pAllocationInfo->pPrivateDriverData);
  UINT32 ExpectedSize = State->ExpectedSize;
  if (State->ExpectedDimension == D3D10DDIRESOURCE_TEXTURE3D ||
      State->ExpectedArraySize > 1 || State->ExpectedMipLevels > 1 ||
      (Info &&
       (Info->Format == DXGI_FORMAT_NV12 || Info->Format == DXGI_FORMAT_P010 ||
        Info->Format == DXGI_FORMAT_P016)))
    ExpectedSize += 65536;
  if (!Info || Info->ResourceDimension != State->ExpectedDimension ||
      Info->TotalSize != ExpectedSize ||
      Info->Height != State->ExpectedHeight ||
      Info->Depth != State->ExpectedDepth ||
      Info->ArraySize != State->ExpectedArraySize ||
      Info->MipLevels != State->ExpectedMipLevels ||
      !(Info->Flags & feme::probe::WarpAllocationFlagShared) ||
      !(Info->Flags & feme::probe::WarpAllocationFlagInAperture)) {
    State->ValidCallbacks = false;
    return E_INVALIDARG;
  }
  if (State->AllocateResult != S_OK)
    return State->AllocateResult;
  State->AllocatedInfo = *Info;
  DWORD Protection = PAGE_READWRITE;
  if (Info->Flags & feme::probe::WarpAllocationFlagWriteCombine)
    Protection |= PAGE_WRITECOMBINE;
  State->Memory = VirtualAlloc(nullptr, Info->TotalSize,
                               MEM_COMMIT | MEM_RESERVE, Protection);
  if (!State->Memory)
    return HRESULT_FROM_WIN32(GetLastError());
  State->Resource = Args->hResource;
  Args->pAllocationInfo->hAllocation = State->AllocationHandle;
  return S_OK;
}

HRESULT APIENTRY lock(HANDLE Device, D3DDDICB_LOCK *Args) {
  auto *State = static_cast<ErrorState *>(Device);
  if (Args && State->RawMemory.count(Args->hAllocation)) {
    Args->pData = State->RawMemory[Args->hAllocation];
    return S_OK;
  }
  ++State->Locks;
  if (!Args || Args->hAllocation != State->AllocationHandle || !State->Memory) {
    State->ValidCallbacks = false;
    return E_INVALIDARG;
  }
  if (State->LockResult != S_OK)
    return State->LockResult;
  Args->pData = State->Memory;
  return S_OK;
}

HRESULT APIENTRY unlock(HANDLE Device, const D3DDDICB_UNLOCK *Args) {
  auto *State = static_cast<ErrorState *>(Device);
  if (Args && Args->NumAllocations == 1 && Args->phAllocations &&
      State->RawMemory.count(Args->phAllocations[0]))
    return S_OK;
  ++State->Unlocks;
  if (!Args || Args->NumAllocations != 1 || !Args->phAllocations ||
      Args->phAllocations[0] != State->AllocationHandle) {
    State->ValidCallbacks = false;
    return E_INVALIDARG;
  }
  return State->UnlockResult;
}

HRESULT APIENTRY deallocate(D3D12DDI_HRTDEVICE Device,
                            const D3D12DDICB_DEALLOCATE_0022 *Args) {
  auto *State = static_cast<ErrorState *>(Device.handle);
  if (Args && !Args->hResource && Args->NumAllocations == 1 &&
      Args->HandleList) {
    auto Raw = State->RawMemory.find(Args->HandleList[0]);
    if (Raw != State->RawMemory.end()) {
      VirtualFree(Raw->second, 0, MEM_RELEASE);
      State->RawMemory.erase(Raw);
      return S_OK;
    }
  }
  ++State->Deallocations;
  if (!Args ||
      Args->Flags != D3D12DDI_DEALLOCATE_FLAGS_0022_SYNCHRONOUS_DESTROY ||
      (State->Resource ? Args->hResource != State->Resource ||
                             Args->NumAllocations || Args->HandleList
                       : Args->hResource || Args->NumAllocations != 1 ||
                             !Args->HandleList ||
                             Args->HandleList[0] != State->AllocationHandle)) {
    State->ValidCallbacks = false;
    return E_INVALIDARG;
  }
  if (State->DeallocateResult != S_OK)
    return State->DeallocateResult;
  if (!VirtualFree(State->Memory, 0, MEM_RELEASE))
    return HRESULT_FROM_WIN32(GetLastError());
  State->Memory = nullptr;
  State->Resource = nullptr;
  return S_OK;
}

HRESULT APIENTRY makeResident(D3D12DDI_HRTDEVICE Device,
                              D3D12DDI_HRTPAGINGQUEUE Queue,
                              D3DDDI_MAKERESIDENT *Args) {
  auto *State = static_cast<ErrorState *>(Device.handle);
  ++State->ResidentCalls;
  if (!Args || Queue.handle != State || Args->hPagingQueue ||
      Args->NumAllocations != State->ExpectedPagingAllocations ||
      !Args->AllocationList) {
    State->ValidCallbacks = false;
    return E_INVALIDARG;
  }
  for (UINT I = 0; I < Args->NumAllocations; ++I)
    if (Args->AllocationList[I] != State->AllocationHandle) {
      State->ValidCallbacks = false;
      return E_INVALIDARG;
    }
  if (State->ExpectedScratchBytes) {
    UINT64 Limit = 0, Charged = 0;
    State->ValidCallbacks &=
        feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
        Charged == State->ScratchBaseCharge + State->ExpectedScratchBytes;
  }
  State->ResidentFlags = Args->Flags.Value;
  Args->PagingFenceValue = State->ResidentResult == E_PENDING ? 77 : 0;
  return State->ResidentResult;
}

HRESULT APIENTRY evict(D3D12DDI_HRTDEVICE Device, const D3DDDICB_EVICT *Args) {
  auto *State = static_cast<ErrorState *>(Device.handle);
  ++State->EvictCalls;
  if (!Args || Args->NumAllocations != State->ExpectedPagingAllocations ||
      !Args->AllocationList) {
    State->ValidCallbacks = false;
    return E_INVALIDARG;
  }
  for (UINT I = 0; I < Args->NumAllocations; ++I)
    if (Args->AllocationList[I] != State->AllocationHandle) {
      State->ValidCallbacks = false;
      return E_INVALIDARG;
    }
  if (State->ExpectedScratchBytes) {
    UINT64 Limit = 0, Charged = 0;
    State->ValidCallbacks &=
        feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
        Charged == State->ScratchBaseCharge + State->ExpectedScratchBytes;
  }
  State->EvictFlags = Args->Flags.Value;
  return State->EvictResult;
}

struct Fixture {
  ErrorState Errors;
  D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 Callbacks{};
  D3DDDI_DEVICECALLBACKS KTCallbacks{};
  feme::probe::WarpDeviceState State;
  D3D12DDI_HDEVICE Device{};
  D3D12DDI_DEVICE_FUNCS_CORE_0072 Table{};
  D3D12DDIARG_CREATEHEAP_0001 HeapArgs{};
  D3D12DDIARG_CREATERESOURCE_0003 ResourceArgs{};
  D3D12DDI_HHEAP Heap{};
  D3D12DDI_HRESOURCE Resource{};
  D3D12DDI_HRTRESOURCE RuntimeResource{};
  bool Created = false;

  struct CallbackScope {
    feme::probe::WarpDeviceState &Owner;
    const D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 *UM;
    const D3DDDI_DEVICECALLBACKS *KT;
    HANDLE RT;

    CallbackScope(Fixture &F)
        : Owner(*static_cast<feme::probe::WarpDeviceState *>(
              F.Device.pDrvPrivate)),
          UM(Owner.UMCallbacks), KT(Owner.KTCallbacks), RT(Owner.RTDevice) {
      if (&Owner != &F.State) {
        Owner.UMCallbacks = &F.Callbacks;
        Owner.KTCallbacks = &F.KTCallbacks;
        Owner.RTDevice = &F.Errors;
      }
    }

    ~CallbackScope() {
      Owner.UMCallbacks = UM;
      Owner.KTCallbacks = KT;
      Owner.RTDevice = RT;
    }
  };

  Fixture() {
    Callbacks.pfnSetErrorCb = setError;
    Callbacks.pfnAllocateCb = allocate;
    Callbacks.pfnDeallocateCb = deallocate;
    Callbacks.pfnMakeResidentCb = makeResident;
    Callbacks.pfnEvictCb = evict;
    KTCallbacks.pfnLockCb = lock;
    KTCallbacks.pfnUnlockCb = unlock;
    State.UMCallbacks = &Callbacks;
    State.KTCallbacks = &KTCallbacks;
    State.RTDevice = &Errors;
    Device.pDrvPrivate = &State;
    feme::probe::populateWarpHeapDDIs(Table);
    HeapArgs.ByteSize = 65536;
    HeapArgs.Alignment = 65536;
    HeapArgs.MemoryPool = D3D12DDI_MEMORY_POOL_L0;
    HeapArgs.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_WRITE_BACK;
    HeapArgs.Flags = D3D12DDI_HEAP_FLAG_BUFFERS;
    HeapArgs.CreationNodeMask = 1;
    HeapArgs.VisibleNodeMask = 1;
    ResourceArgs.ResourceType = D3D12DDI_RT_BUFFER;
    ResourceArgs.Width = 4097;
    ResourceArgs.Height = 1;
    ResourceArgs.DepthOrArraySize = 1;
    ResourceArgs.MipLevels = 1;
    ResourceArgs.SampleDesc.Count = 1;
    ResourceArgs.Layout = D3D12DDI_TL_ROW_MAJOR;
    D3D12DDI_HEAP_AND_RESOURCE_SIZES Sizes =
        Table.pfnCalcPrivateHeapAndResourceSizes(Device, &HeapArgs,
                                                 &ResourceArgs, {});
    Heap.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, Sizes.Heap);
    Resource.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, Sizes.Resource);
  }

  ~Fixture() {
    if (Created)
      destroy();
    if (Resource.pDrvPrivate)
      HeapFree(GetProcessHeap(), 0, Resource.pDrvPrivate);
    if (Heap.pDrvPrivate)
      HeapFree(GetProcessHeap(), 0, Heap.pDrvPrivate);
  }

  HRESULT create(feme::probe::WarpDeviceState *SharedOwner = nullptr) {
    if (SharedOwner)
      Device.pDrvPrivate = SharedOwner;
    CallbackScope Scope(*this);
    HRESULT Result =
        Table.pfnCreateHeapAndResource(Device, &HeapArgs, Heap, RuntimeResource,
                                       &ResourceArgs, nullptr, {}, Resource);
    Created = Result == S_OK;
    return Result;
  }

  void destroy() {
    CallbackScope Scope(*this);
    Table.pfnDestroyHeapAndResource(Device, Heap, Resource);
    Created = false;
  }
};

bool check(bool Condition, const char *Message) {
  if (!Condition)
    std::fprintf(stderr, "WARP heap test failed: %s\n", Message);
  return Condition;
}

bool sharedBufferImport() {
  Fixture F;
  auto &Errors = F.Errors;
  F.RuntimeResource.handle = &Errors;
  Errors.Resource = F.RuntimeResource.handle;
  feme::probe::WarpKmdAllocationInfo Info{};
  Info.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
  Info.Width = Info.Pitch = 4097;
  Info.TotalSize = Errors.ExpectedSize;
  Info.Height = Info.Depth = Info.ArraySize = Info.MipLevels = 1;
  Info.BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE;
  Info.SampleDesc.Count = 1;
  Info.Flags = feme::probe::WarpAllocationFlagInAperture |
               feme::probe::WarpAllocationFlagShared;
  D3DDDI_OPENALLOCATIONINFO Allocation{};
  Allocation.hAllocation = Errors.AllocationHandle;
  Allocation.pPrivateDriverData = &Info;
  Allocation.PrivateDriverDataSize = sizeof(Info);
  D3D12DDIARG_OPENHEAP_0003 Args{};
  Args.NumAllocations = 1;
  Args.pOpenAllocationInfo = &Allocation;
  auto Open = [&] {
    HRESULT Result = F.Table.pfnOpenHeapAndResource(
        F.Device, &Args, F.Heap, F.RuntimeResource, {}, F.Resource);
    F.Created |= Result == S_OK;
    return Result;
  };
  auto Sizes = [&] {
    return F.Table.pfnCalcPrivateOpenedHeapAndResourceSizes(F.Device, &Args,
                                                            {});
  };

  Info.Pitch = Info.TotalSize + 1;
  auto Required = Sizes();
  bool Valid =
      check(!Required.Heap && !Required.Resource && Open() == E_INVALIDARG &&
                !Errors.Locks && !Errors.Deallocations,
            "invalid imported bounds are rejected before locking");
  Info.Pitch = Info.Width;
  Args.InitialResourceState = D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS;
  Valid &= check(Open() == E_INVALIDARG && !Errors.Locks,
                 "import validates state against original bind permissions");
  Args.InitialResourceState = D3D12DDI_RESOURCE_STATE_COMMON;
  Required = Sizes();
  Valid &= check(Required.Heap && Required.Resource, "size an imported buffer");

  Errors.Memory =
      VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (!check(Errors.Memory, "provide original shared allocation"))
    return false;
  Errors.LockResult = E_ACCESSDENIED;
  Valid &= check(Open() == E_ACCESSDENIED && Errors.Locks == 1 &&
                     !Errors.Unlocks && !Errors.Deallocations &&
                     !F.State.LiveResources && !F.State.LiveHeaps,
                 "a failed open leaves allocation ownership with the runtime");
  Errors.LockResult = S_OK;
  Valid &= check(Open() == E_INVALIDARG && Errors.Locks == 2 &&
                     Errors.Unlocks == 1 && !Errors.Deallocations,
                 "an undersized mapping is unlocked but not deallocated");
  if (F.Created)
    return false;
  if (!check(VirtualFree(Errors.Memory, 0, MEM_RELEASE),
             "close undersized runtime allocation"))
    return false;
  Errors.Memory = VirtualAlloc(nullptr, Info.TotalSize,
                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (!check(Errors.Memory, "provide full shared allocation"))
    return false;
  std::memset(Errors.Memory, 0x5a, Info.TotalSize);
  if (!check(Open() == S_OK, "open existing allocation")) {
    VirtualFree(Errors.Memory, 0, MEM_RELEASE);
    return false;
  }
  Valid &= check(Open() == E_INVALIDARG && Errors.Locks == 3,
                 "duplicate import does not lock again");
  void *Data = nullptr;
  Valid &=
      check(feme::probe::getWarpBufferRange(&F.State, F.Resource, 0, Info.Width,
                                            Data, false) == S_OK &&
                Data == Errors.Memory &&
                static_cast<unsigned char *>(Data)[Info.Width - 1] == 0x5a,
            "import uses original storage without clearing it");
  Valid &= check(feme::probe::getWarpBufferRange(&F.State, F.Resource, 0, 1,
                                                 Data, true) == E_INVALIDARG &&
                     feme::probe::getWarpBufferRange(&F.State, F.Resource,
                                                     Info.Width, 1, Data,
                                                     false) == E_INVALIDARG,
                 "imported views honor bind access and logical width");
  F.destroy();
  return Valid && check(Errors.ValidCallbacks && !Errors.Allocations &&
                            Errors.Unlocks == 2 && Errors.Deallocations == 1 &&
                            !F.State.LiveResources && !F.State.LiveHeaps,
                        "successful import releases its kernel resource once");
}

bool crossAdapterHeaps() {
  // Cross-adapter heaps arrive system-wide coherent, and their backing buffer
  // keeps the application's unrounded width.
  Fixture F;
  F.HeapArgs.Flags = static_cast<D3D12DDI_HEAP_FLAGS>(
      D3D12DDI_HEAP_FLAG_BUFFERS | D3D12DDI_HEAP_FLAG_COHERENT_SYSTEMWIDE);
  F.ResourceArgs.Width = 24;
  F.ResourceArgs.Flags = D3D12DDI_RESOURCE_FLAG_0003_CROSS_ADAPTER;
  bool Valid = check(F.create() == S_OK, "create a cross-adapter heap");
  if (!F.Created)
    return false;
  auto Args = F.ResourceArgs;
  Args.Width = 65536;
  Args.ReuseBufferGPUVA.BaseAddress.UMD = {F.Resource, 0};
  auto Sizes =
      F.Table.pfnCalcPrivateHeapAndResourceSizes(F.Device, nullptr, &Args, {});
  D3D12DDI_HRESOURCE Placed{};
  Placed.pDrvPrivate =
      HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, Sizes.Resource);
  if (!Placed.pDrvPrivate)
    return false;
  Valid &= check(Sizes.Resource && F.Table.pfnCreateHeapAndResource(
                                       F.Device, nullptr, {}, {}, &Args,
                                       nullptr, {}, Placed) == S_OK,
                 "placements span the whole rounded cross-adapter heap");
  if (F.State.LiveResources == 2)
    F.Table.pfnDestroyHeapAndResource(F.Device, {}, Placed);
  HeapFree(GetProcessHeap(), 0, Placed.pDrvPrivate);
  return Valid;
}

bool existingMemoryImport() {
  // The KMD describes OpenExistingHeapFrom{Address,FileMapping} storage as a
  // write-combined cross-adapter buffer.
  Fixture F;
  auto &Errors = F.Errors;
  F.RuntimeResource.handle = &Errors;
  Errors.Resource = F.RuntimeResource.handle;
  feme::probe::WarpKmdAllocationInfo Info{};
  Info.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
  Info.Width = Info.Pitch = Info.TotalSize = Errors.ExpectedSize;
  Info.Height = Info.Depth = Info.ArraySize = Info.MipLevels = 1;
  Info.SampleDesc.Count = 1;
  Info.Flags = feme::probe::WarpAllocationFlagStandardSurface |
               feme::probe::WarpAllocationFlagCrossAdapter |
               feme::probe::WarpAllocationFlagWriteCombine;
  D3DDDI_OPENALLOCATIONINFO Allocation{};
  Allocation.hAllocation = Errors.AllocationHandle;
  Allocation.pPrivateDriverData = &Info;
  Allocation.PrivateDriverDataSize = sizeof(Info);
  D3D12DDIARG_OPENHEAP_0003 Args{};
  Args.NumAllocations = 1;
  Args.pOpenAllocationInfo = &Allocation;
  auto Sizes = [&] {
    return F.Table.pfnCalcPrivateOpenedHeapAndResourceSizes(F.Device, &Args,
                                                            {});
  };
  Info.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
  bool Valid = check(!Sizes().Resource,
                     "existing-memory allocations describe only buffers");
  Info.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
  Valid &= check(Sizes().Resource != 0, "size an existing-memory heap");
  Errors.Memory = VirtualAlloc(nullptr, Info.TotalSize,
                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (!check(Errors.Memory, "provide existing memory"))
    return false;
  HRESULT Result = F.Table.pfnOpenHeapAndResource(
      F.Device, &Args, F.Heap, F.RuntimeResource, {}, F.Resource);
  F.Created = Result == S_OK;
  Valid &= check(Result == S_OK, "open an existing-memory heap");
  if (F.Created)
    F.destroy();
  return Valid;
}

bool splitTransitions(Fixture &F, UINT Count) {
  feme::probe::WarpBufferAccess Access(&F.State);
  D3D12DDI_RESOURCE_TRANSITION_BARRIER_0003 Transition{};
  Transition.hResource = F.Resource;
  Transition.StateAfter = D3D12DDI_RESOURCE_STATE_COPY_DEST;
  auto Execute = [&](UINT Flags) {
    return Access.executeTransition(Transition, Flags);
  };
  bool Valid =
      check(Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) == E_INVALIDARG,
            "split end requires a live begin");
  Valid &= check(
      Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) == S_OK &&
          Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) == E_INVALIDARG &&
          Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_NONE) == E_INVALIDARG,
      "pending splits reject duplicate and ordinary transitions");
  void *Metadata = nullptr, *Data = nullptr;
  Valid &= check(
      Access.resourceRange(F.Resource, 0, sizeof(UINT), Metadata) == S_OK &&
          Access.resourceRange(F.Resource, 0, sizeof(UINT), Data, true) ==
              E_INVALIDARG &&
          !Data && Access.resourceRange(F.Resource, 0, 0, Data, true) == S_OK,
      "pending resources allow metadata and empty spans but reject data "
      "access");
  if (F.ResourceArgs.ResourceType == D3D12DDI_RT_BUFFER) {
    UINT64 Address = reinterpret_cast<UINT64>(Metadata), Size = 0;
    Valid &= check(
        Access.range(F.Resource, 0, sizeof(UINT), Data, false, true) ==
                E_INVALIDARG &&
            !Data &&
            Access.address(Address, Data, Size, false, sizeof(UINT)) ==
                E_INVALIDARG &&
            !Data && !Size && Access.address(Address, Data, Size) == S_OK,
        "pending buffer data and GPUVA access preserve metadata-only queries");
  }
  Transition.StateBefore = D3D12DDI_RESOURCE_STATE_COPY_SOURCE;
  Valid &=
      check(Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) == E_INVALIDARG,
            "split ends retain their matching before state");
  Transition.StateBefore = D3D12DDI_RESOURCE_STATE_COMMON;
  Transition.StateAfter = D3D12DDI_RESOURCE_STATE_COPY_SOURCE;
  Valid &=
      check(Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) == E_INVALIDARG,
            "split ends retain their matching after state");
  Transition.StateAfter = D3D12DDI_RESOURCE_STATE_COPY_DEST;
  if (Count > 1) {
    Transition.Subresource = 1;
    Valid &= check(Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_NONE) == S_OK,
                   "independent subresources may transition during a split");
    D3D12DDI_SUBRESOURCE_INFO Info{};
    Valid &= check(Access.subresource(F.Resource, 1, Info) == S_OK &&
                       Access.resourceRange(F.Resource, Info.Offset,
                                            sizeof(UINT), Data, true) == S_OK,
                   "pending mip/layer splits allow disjoint data access");
    Transition.Subresource = std::numeric_limits<UINT>::max();
    Valid &=
        check(Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) == E_INVALIDARG,
              "whole-resource split failures do not consume partial ends");
  }
  for (UINT I = 1; I < Count; ++I) {
    Transition.Subresource = I;
    Valid &= check(Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) == S_OK,
                   "begin independent mip/layer splits");
  }
  Transition.Subresource = std::numeric_limits<UINT>::max();
  Valid &= check(Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) == S_OK &&
                     Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) == S_OK,
                 "whole-resource split ends match every selected subresource");
  Transition.Subresource = 0;
  Valid &= check(Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) == S_OK,
                 "individual ends may complete whole-resource split begins");
  Valid &= check(
      Access.resourceRange(F.Resource, 0, sizeof(UINT), Data, true) == S_OK,
      "partial split ends restore their own data span despite other pending "
      "mips");
  if (Count > 1) {
    Transition.Subresource = std::numeric_limits<UINT>::max();
    Valid &=
        check(Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) == E_INVALIDARG,
              "missing whole-resource ends preserve remaining splits");
  }
  for (UINT I = 1; I < Count; ++I) {
    Transition.Subresource = I;
    Valid &= check(Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) == S_OK,
                   "failed whole-resource ends leave matching individual ends");
  }
  Transition.Subresource = std::numeric_limits<UINT>::max();
  Valid &=
      check(Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_NONE) == S_OK &&
                Execute(std::numeric_limits<UINT>::max()) == E_INVALIDARG &&
                Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) == S_OK &&
                Execute(D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) == S_OK,
            "completed splits allow fresh transitions with checked flags");
  Valid &= check(
      Access.resourceRange(F.Resource, 0, sizeof(UINT), Data, true) == S_OK,
      "matching split ends restore data access");
  return Valid;
}

bool lifecycle() {
  Fixture F;
  bool Valid = check(F.create() == S_OK, "create committed buffer");
  if (!F.Created)
    return false;
  {
    Fixture Unused;
    Fixture::CallbackScope Scope(F);
    auto Duplicate = [&](D3D12DDI_HHEAP Heap, D3D12DDI_HRESOURCE Resource) {
      return F.Table.pfnCreateHeapAndResource(
          F.Device, &F.HeapArgs, Heap, F.RuntimeResource, &F.ResourceArgs,
          nullptr, {}, Resource);
    };
    Valid &= check(
        Duplicate(Unused.Heap, F.Resource) == E_INVALIDARG &&
            Duplicate(F.Heap, Unused.Resource) == E_INVALIDARG &&
            Duplicate(Unused.Heap, {Unused.Heap.pDrvPrivate}) == E_INVALIDARG &&
            Duplicate({F.Resource.pDrvPrivate}, Unused.Resource) ==
                E_INVALIDARG &&
            Duplicate(Unused.Heap, {F.Heap.pDrvPrivate}) == E_INVALIDARG &&
            F.Errors.Allocations == 1 && F.State.LiveHeaps == 1 &&
            F.State.LiveResources == 1,
        "duplicate private storage leaves the live allocation untouched");
  }
  D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 Allocation{};
  F.Table.pfnCheckResourceAllocationInfo(
      F.Device, &F.ResourceArgs, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1,
      &Allocation);
  Valid &= check(Allocation.ResourceDataSize == 65536 &&
                     Allocation.ResourceDataAlignment == 65536 &&
                     Allocation.Layout == D3D12DDI_TL_ROW_MAJOR,
                 "buffer allocation size and alignment");
  D3D12DDI_HANDLE_AND_TYPE HeapObject{};
  HeapObject.Type = D3D12DDI_HT_HEAP;
  HeapObject.Handle = F.Heap.pDrvPrivate;
  UINT VAInfos = 0, KMTInfos = 0;
  F.Table.pfnGetDebugAllocationInfo(F.Device, HeapObject, &VAInfos, nullptr,
                                    &KMTInfos, nullptr);
  Valid &= check(!VAInfos && KMTInfos == 1, "debug allocation count");
  D3D12DDI_DEBUG_KMT_ALLOCATION_INFO_0014 KMT[2] = {{}, {1, 2, 3, 4}};
  KMTInfos = 0;
  F.Table.pfnGetDebugAllocationInfo(F.Device, HeapObject, &VAInfos, nullptr,
                                    &KMTInfos, &KMT[1]);
  Valid &= check(KMTInfos == 1 && KMT[1].Size == 4,
                 "zero-capacity debug allocation query does not write");
  KMTInfos = 2;
  F.Table.pfnGetDebugAllocationInfo(F.Device, HeapObject, &VAInfos, nullptr,
                                    &KMTInfos, KMT);
  Valid &= check(!VAInfos && KMTInfos == 1 && !KMT[0].PhysicalAdapterIndex &&
                     KMT[0].hAllocation == F.Errors.AllocationHandle &&
                     !KMT[0].Offset && KMT[0].Size == 65536 && KMT[1].Size == 4,
                 "debug allocation query reports only live KMD backing");
  const auto OriginalAllocation = Allocation;
  F.Table.pfnCheckResourceAllocationInfo(
      F.Device, &F.ResourceArgs,
      D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_SHADER_RESOURCE |
          D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_UNORDERED_ACCESS |
          D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_DETERMINISTIC,
      65536, 1, &Allocation);
  Valid &=
      check(F.Errors.Calls == 0 && std::memcmp(&OriginalAllocation, &Allocation,
                                               sizeof(Allocation)) == 0,
            "deterministic runtime buffer query preserves footprint");
  D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 Existing{};
  F.ResourceArgs.Width = 65537;
  F.Table.pfnCheckExistingResourceAllocationInfo(F.Device, F.Resource,
                                                 &Existing);
  Valid &= check(
      Existing.ResourceDataSize == Allocation.ResourceDataSize &&
          Existing.ResourceDataAlignment == Allocation.ResourceDataAlignment &&
          Existing.Layout == Allocation.Layout,
      "existing allocation query uses retained resource description");
  F.ResourceArgs.Width = 4097;
  void *Data = nullptr;
  void *Again = nullptr;
  Valid &= check(F.Table.pfnMapHeap(F.Device, F.Heap, &Data) == S_OK && Data,
                 "map committed memory");
  if (!Data)
    return false;
  auto *Bytes = static_cast<unsigned char *>(Data);
  Valid &= check(Bytes[0] == 0 && Bytes[4096] == 0, "zero initialized buffer");
  Bytes[0] = 0x42;
  Bytes[4096] = 0x93;
  Valid &= check(F.Table.pfnMapHeap(F.Device, F.Heap, &Again) == S_OK &&
                     Data == Again,
                 "nested mapping retains address");
  bool ThreadValid[2] = {true, true};
  auto MapRepeatedly = [&](UINT Index) {
    for (UINT I = 0; I < 100; ++I) {
      void *Mapped = nullptr;
      if (F.Table.pfnMapHeap(F.Device, F.Heap, &Mapped) != S_OK ||
          Mapped != Data) {
        ThreadValid[Index] = false;
        return;
      }
      static_cast<unsigned char *>(Mapped)[8 + Index] =
          static_cast<unsigned char>(Index + 1);
      F.Table.pfnUnmapHeap(F.Device, F.Heap);
    }
  };
  std::thread First(MapRepeatedly, 0);
  std::thread Second(MapRepeatedly, 1);
  First.join();
  Second.join();
  Valid &=
      check(ThreadValid[0] && ThreadValid[1] && Bytes[8] == 1 && Bytes[9] == 2,
            "parallel maps retain balanced ownership");
  UINT64 Address = F.Table.pfnCheckResourceVirtualAddress(F.Device, F.Resource);
  Valid &= check(
      Address == reinterpret_cast<UINT64>(Data) &&
          F.Table.pfnCheckResourceAllocationHandle(
              F.Device, {F.Resource.pDrvPrivate}) == F.Errors.AllocationHandle,
      "live resource queries return the mapped address and KMD allocation");
  UINT64 Extent = 0;
  void *Borrowed = nullptr;
  Valid &= check(feme::probe::getWarpBufferAddress(&F.State, Address + 4096,
                                                   Borrowed, Extent) == S_OK &&
                     Borrowed == Bytes + 4096 && Extent == 1,
                 "root buffer lookup respects the logical resource extent");
  feme::probe::WarpDeviceState Other;
  Valid &= check(feme::probe::getWarpBufferAddress(
                     &F.State, Address, Borrowed, Extent, true) == E_INVALIDARG,
                 "root UAV lookup rejects a buffer without UAV permission");
  Valid &= check(feme::probe::getWarpBufferAddress(&Other, Address, Borrowed,
                                                   Extent) == E_INVALIDARG &&
                     !Borrowed && !Extent,
                 "root buffer lookup rejects another device's VA");
  Valid &=
      check(feme::probe::getWarpBufferAddress(
                &F.State, Address + 4097, Borrowed, Extent) == E_INVALIDARG &&
                !Borrowed && !Extent,
            "root buffer lookup rejects the backing allocation padding");
  Valid &= check(Address == reinterpret_cast<ULONG_PTR>(Data),
                 "GPU VA preserves the actual KMD lock address");
  D3D12DDI_SUBRESOURCE_INFO Info{};
  F.Table.pfnCheckSubresourceInfo(F.Device, F.Resource, 0, &Info);
  Valid &= check(Info.Offset == 0 && Info.RowStride == 4097 &&
                     Info.DepthStride == 4097,
                 "logical buffer extent excludes allocation padding");
  F.Table.pfnUnmapHeap(F.Device, F.Heap);
  Valid &= check(Bytes[0] == 0x42 && Bytes[4096] == 0x93,
                 "unmap preserves data in remaining mapping");
  F.destroy();
  F.Table.pfnGetDebugAllocationInfo(F.Device, HeapObject, &VAInfos, nullptr,
                                    &KMTInfos, KMT);
  Valid &= check(!VAInfos && !KMTInfos && KMT[0].Size == 65536,
                 "destroyed heap has no debug allocation");
  Valid &= check(feme::probe::getWarpBufferAddress(&F.State, Address, Borrowed,
                                                   Extent) == E_INVALIDARG &&
                     !Borrowed && !Extent,
                 "root buffer lookup rejects destroyed resource storage");
  MEMORY_BASIC_INFORMATION Memory{};
  Valid &= check(VirtualQuery(Data, &Memory, sizeof(Memory)) &&
                     Memory.State == MEM_FREE && F.State.LiveHeaps == 0 &&
                     F.State.LiveResources == 0 && F.Errors.Calls == 0 &&
                     F.Errors.ValidCallbacks && F.Errors.Allocations == 1 &&
                     F.Errors.Locks == 1 && F.Errors.Unlocks == 1 &&
                     F.Errors.Deallocations == 1,
                 "destroy persistently mapped buffer releases memory");
  return Valid;
}

bool validation() {
  Fixture F;
  F.ResourceArgs.Width = std::numeric_limits<UINT64>::max();
  bool Valid = check(F.create() == E_INVALIDARG, "reject allocation overflow");
  F.ResourceArgs.Width = 65537;
  Valid &= check(F.create() == E_INVALIDARG, "reject undersized heap");
  F.ResourceArgs.Width = 4097;
  F.ResourceArgs.ResourceType = D3D12DDI_RT_TEXTURE2D;
  Valid &= check(F.create() == E_NOTIMPL, "reject unimplemented texture");
  F.ResourceArgs.ResourceType = D3D12DDI_RT_BUFFER;
  for (auto State :
       {D3D12DDI_RESOURCE_STATE_COPY_DEST | D3D12DDI_RESOURCE_STATE_COPY_SOURCE,
        D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS,
        static_cast<D3D12DDI_RESOURCE_STATES>(0x00008000u)}) {
    F.ResourceArgs.InitialResourceState = State;
    Valid &= check(F.create() == E_INVALIDARG,
                   "reject invalid initial resource state");
  }
  F.ResourceArgs.InitialResourceState = D3D12DDI_RESOURCE_STATE_COMMON;
  F.HeapArgs.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
  Valid &= check(F.create() == S_OK, "create nonmappable buffer");
  if (!F.Created)
    return false;
  Valid &= splitTransitions(F, 1);
  void *Data = &F;
  Valid &= check(F.Table.pfnMapHeap(F.Device, F.Heap, &Data) == E_INVALIDARG &&
                     Data == &F,
                 "failed map preserves output");
  F.Table.pfnUnmapHeap(F.Device, F.Heap);
  Valid &= check(F.Errors.Calls == 1 && F.Errors.Result == E_INVALIDARG,
                 "unbalanced unmap reports runtime error");
  feme::probe::WarpDeviceState OtherState;
  D3D12DDI_HDEVICE Other{};
  Other.pDrvPrivate = &OtherState;
  Valid &= check(F.Table.pfnMapHeap(Other, F.Heap, &Data) == E_INVALIDARG,
                 "reject cross-device heap access");
  D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 Info{};
  Info.ResourceDataSize = 123;
  F.ResourceArgs.Width = 0;
  F.Table.pfnCheckResourceAllocationInfo(
      F.Device, &F.ResourceArgs, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1,
      &Info);
  Valid &= check(F.Errors.Calls == 2 && F.Errors.Result == E_INVALIDARG &&
                     Info.ResourceDataSize == 123,
                 "void metadata failure reports error without fabricated size");
  Valid &=
      check(F.Table.pfnCheckResourceVirtualAddress(Other, F.Resource) == 0 &&
                F.Table.pfnCheckResourceAllocationHandle(
                    Other, {F.Resource.pDrvPrivate}) == 0,
            "reject cross-device resource metadata access");
  auto RejectDestroy = [&](Fixture &Target, D3D12DDI_HHEAP Heap,
                           D3D12DDI_HRESOURCE Resource) {
    UINT Before = Target.Errors.Calls;
    UINT Deallocations = Target.Errors.Deallocations;
    Target.Table.pfnDestroyHeapAndResource(Target.Device, Heap, Resource);
    return Target.Errors.Calls == Before + 1 &&
           Target.Errors.Result == E_INVALIDARG &&
           Target.Errors.Deallocations == Deallocations;
  };
  D3D12DDI_HHEAP InvalidHeap{reinterpret_cast<void *>(1)};
  D3D12DDI_HRESOURCE InvalidResource{reinterpret_cast<void *>(1)};
  Fixture Foreign;
  Valid &= check(RejectDestroy(Foreign, F.Heap, F.Resource) &&
                     RejectDestroy(Foreign, {}, F.Resource),
                 "destruction rejects foreign handles");
  Valid &= check(RejectDestroy(F, InvalidHeap, F.Resource) &&
                     RejectDestroy(F, F.Heap, InvalidResource) &&
                     RejectDestroy(F, F.Heap, {}) && F.State.LiveHeaps == 1 &&
                     F.State.LiveResources == 1,
                 "failed destruction preserves the live pair");
  F.destroy();
  Valid &= check(RejectDestroy(F, F.Heap, F.Resource) &&
                     RejectDestroy(F, {}, F.Resource),
                 "destruction rejects stale handles");
  for (auto Invalid : {D3D12DDI_HHEAP{}, F.Heap,
                       D3D12DDI_HHEAP{reinterpret_cast<void *>(1)}}) {
    Data = &F;
    Valid &=
        check(F.Table.pfnMapHeap(F.Device, Invalid, &Data) == E_INVALIDARG &&
                  Data == &F,
              "unregistered map preserves output");
    UINT Before = F.Errors.Calls;
    F.Table.pfnUnmapHeap(F.Device, Invalid);
    Valid &=
        check(F.Errors.Calls == Before + 1 && F.Errors.Result == E_INVALIDARG,
              "unregistered unmap reports a runtime error");
  }
  for (auto Invalid : {D3D12DDI_HRESOURCE{}, F.Resource,
                       D3D12DDI_HRESOURCE{reinterpret_cast<void *>(1)}}) {
    D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 Guard;
    std::memset(&Guard, 0x5a, sizeof(Guard));
    std::memcpy(&Info, &Guard, sizeof(Info));
    UINT Before = F.Errors.Calls;
    F.Table.pfnCheckExistingResourceAllocationInfo(F.Device, Invalid, &Info);
    Valid &= check(std::memcmp(&Info, &Guard, sizeof(Info)) == 0,
                   "unregistered allocation query preserves output");
    Valid &= check(
        F.Table.pfnCheckResourceVirtualAddress(F.Device, Invalid) == 0 &&
            F.Table.pfnCheckResourceAllocationHandle(
                F.Device, {Invalid.pDrvPrivate}) == 0 &&
            F.Errors.Calls == Before + 3 && F.Errors.Result == E_INVALIDARG,
        "unregistered resource queries report runtime errors");
  }
  F.ResourceArgs.Width = 4097;
  F.HeapArgs.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_WRITE_COMBINE;
  F.RuntimeResource.handle = &F;
  Valid &= check(F.create() == S_OK, "create write-combined upload heap");
  if (!F.Created)
    return false;
  Data = nullptr;
  Valid &= check(F.Table.pfnMapHeap(F.Device, F.Heap, &Data) == S_OK && Data,
                 "map upload heap");
  if (!Data)
    return false;
  MEMORY_BASIC_INFORMATION Memory{};
  Valid &= check(VirtualQuery(Data, &Memory, sizeof(Memory)) &&
                     (Memory.Protect & PAGE_WRITECOMBINE),
                 "upload allocation has requested write-combined protection");
  F.Table.pfnUnmapHeap(F.Device, F.Heap);
  F.Errors.DeallocateResult = E_FAIL;
  F.destroy();
  Data = &F;
  Valid &=
      check(F.State.LiveHeaps == 1 && F.State.CpuPageableList &&
                F.Table.pfnMapHeap(F.Device, F.Heap, &Data) == E_INVALIDARG &&
                Data == &F,
            "retained but unlocked heap cannot be mapped");
  F.Errors.DeallocateResult = S_OK;
  F.Table.pfnDestroyHeapAndResource(F.Device, F.Heap, {});
  HRESULT HeapOnly = F.Table.pfnCreateHeapAndResource(
      F.Device, &F.HeapArgs, F.Heap, {}, nullptr, nullptr, {}, {});
  Valid &= check(HeapOnly == S_OK && F.State.LiveHeaps == 1 &&
                     F.State.LiveResources == 0,
                 "heap-only allocation has no resource ownership");
  if (HeapOnly == S_OK)
    F.Table.pfnDestroyHeapAndResource(F.Device, F.Heap, {});
  Valid &= check(F.State.LiveHeaps == 0 && F.State.LiveResources == 0,
                 "heap-only destruction releases ownership");
  UINT Released = F.Errors.Deallocations;
  F.Errors.AllocateResult = E_OUTOFMEMORY;
  Valid &= check(F.create() == E_OUTOFMEMORY && !F.Errors.Memory &&
                     F.Errors.Deallocations == Released,
                 "failed allocation acquires no ownership");
  F.Errors.AllocateResult = S_OK;
  F.Errors.LockResult = E_ACCESSDENIED;
  Valid &= check(F.create() == E_ACCESSDENIED && !F.Errors.Memory &&
                     F.Errors.Deallocations == Released + 1 &&
                     F.State.LiveHeaps == 0 && F.State.LiveResources == 0 &&
                     F.Errors.ValidCallbacks,
                 "failed lock rolls back associated KMD allocation");
  F.Errors.LockResult = S_OK;
  F.Callbacks.pfnAllocateCb = nullptr;
  Valid &= check(F.create() == E_NOINTERFACE,
                 "missing allocation callback is not a successful heap");
  F.Callbacks.pfnAllocateCb = allocate;
  return Valid;
}

bool residency() {
  Fixture F;
  bool Valid = check(F.create() == S_OK, "create residency fixture");
  if (!F.Created)
    return false;
  void *Data = nullptr;
  if (!check(F.Table.pfnMapHeap(F.Device, F.Heap, &Data) == S_OK && Data,
             "map residency fixture"))
    return false;
  auto *Bytes = static_cast<unsigned char *>(Data);
  Bytes[4096] = 0xa5;
  D3D12DDI_HANDLE_AND_TYPE Object{};
  Object.Type = D3D12DDI_HT_HEAP;
  Object.Handle = F.Heap.pDrvPrivate;
  D3D12DDIARG_EVICT Evict{};
  Evict.NumObjects = 1;
  Evict.pObjects = &Object;
  Valid &= check(F.Table.pfnEvict(F.Device, &Evict) == S_OK,
                 "evict private CPU heap");
  D3D12DDI_HRTPAGINGQUEUE Queue{};
  Queue.handle = &F.Errors;
  UINT64 Fence = 99;
  D3D12DDIARG_MAKERESIDENT_0001 Resident{};
  Resident.NumAdapters = 1;
  Resident.pRTPagingQueue = &Queue;
  Resident.NumObjects = 1;
  Resident.pObjects = &Object;
  Resident.pPagingFenceValue = &Fence;
  Resident.WaitMask = 1;
  Valid &=
      check(F.Table.pfnMakeResident(F.Device, &Resident) == S_OK &&
                Resident.WaitMask == 0 && Fence == 0 && Bytes[4096] == 0xa5 &&
                F.Table.pfnCheckResourceVirtualAddress(F.Device, F.Resource) ==
                    reinterpret_cast<ULONG_PTR>(Data),
            "synchronous residency retains contents and VA");
  F.Errors.ResidentResult = E_PENDING;
  Resident.Flags.CantTrimFurther = 1;
  Valid &= check(F.Table.pfnMakeResident(F.Device, &Resident) == E_PENDING &&
                     Resident.WaitMask == 1 && Fence == 77 &&
                     F.Errors.ResidentFlags == 1,
                 "pending KMD residency preserves flags and paging fence");
  Resident.Flags.CantTrimFurther = 0;
  F.Errors.ResidentResult = E_OUTOFMEMORY;
  Fence = 99;
  Resident.WaitMask = 8;
  Valid &= check(
      F.Table.pfnMakeResident(F.Device, &Resident) == E_OUTOFMEMORY &&
          F.Errors.ResidentFlags == 0 && Fence == 99 &&
          Resident.WaitMask == 8 && F.State.QueueRemovalResult.load() == S_OK,
      "KMD budget denial publishes no fence and does not remove the device");
  F.Errors.ResidentResult = E_ACCESSDENIED;
  Fence = 99;
  Resident.WaitMask = 8;
  Valid &=
      check(F.Table.pfnMakeResident(F.Device, &Resident) == E_ACCESSDENIED &&
                Fence == 99 && Resident.WaitMask == 8,
            "failed residency does not publish a successful fence");
  Object.Type = D3D12DDI_HT_COMMAND_QUEUE;
  Valid &= check(F.Table.pfnEvict(F.Device, &Evict) == E_NOTIMPL &&
                     F.Table.pfnMakeResident(F.Device, &Resident) == E_NOTIMPL,
                 "reject nonheap residency objects");
  Valid &= check(F.Errors.ValidCallbacks && F.Errors.ResidentCalls == 4 &&
                     F.Errors.EvictCalls == 1,
                 "only validated heap handles reach KMD paging callbacks");
  Fixture Foreign;
  if (!check(Foreign.create() == S_OK, "create foreign residency heap"))
    return false;
  Object.Type = D3D12DDI_HT_HEAP;
  for (void *Handle : std::array<void *, 3>{
           nullptr, reinterpret_cast<void *>(1), Foreign.Heap.pDrvPrivate}) {
    Object.Handle = Handle;
    Valid &= check(
        F.Table.pfnMakeResident(F.Device, &Resident) == E_INVALIDARG &&
            F.Table.pfnEvict(F.Device, &Evict) == E_INVALIDARG && Fence == 99 &&
            Resident.WaitMask == 8 && F.Errors.ResidentCalls == 4 &&
            F.Errors.EvictCalls == 1 && F.Errors.ValidCallbacks,
        "unregistered and foreign heaps reject without dereference or paging");
  }
  int DescriptorHandle = 0;
  feme::probe::WarpCpuPageableRegistration Descriptor{F.State.CpuPageableList,
                                                      &DescriptorHandle};
  F.State.CpuPageableList = &Descriptor;
  D3D12DDI_HANDLE_AND_TYPE Mixed[2]{};
  Mixed[0].Handle = F.Heap.pDrvPrivate;
  Mixed[0].Type = D3D12DDI_HT_HEAP;
  Mixed[1].Handle = &DescriptorHandle;
  Mixed[1].Type = D3D12DDI_HT_DESCRIPTOR_HEAP;
  Resident.NumObjects = Evict.NumObjects = 2;
  Resident.pObjects = Evict.pObjects = Mixed;
  F.Errors.ResidentResult = S_OK;
  Valid &= check(F.Table.pfnMakeResident(F.Device, &Resident) == S_OK &&
                     F.Table.pfnEvict(F.Device, &Evict) == S_OK &&
                     F.Errors.ValidCallbacks && F.Errors.ResidentCalls == 5 &&
                     F.Errors.EvictCalls == 2 && Fence == 0 &&
                     Resident.WaitMask == 0 && Bytes[4096] == 0xa5,
                 "mixed residency retries only the real KMD allocation");
  Resident.NumObjects = Evict.NumObjects = 1;
  Resident.pObjects = Evict.pObjects = Mixed + 1;
  Fence = 99;
  Resident.WaitMask = 8;
  Valid &= check(F.Table.pfnMakeResident(F.Device, &Resident) == S_OK &&
                     F.Table.pfnEvict(F.Device, &Evict) == S_OK && Fence == 0 &&
                     Resident.WaitMask == 0 && F.Errors.ResidentCalls == 5 &&
                     F.Errors.EvictCalls == 2,
                 "live CPU descriptors need no KMD paging operation");
  Descriptor.Type = D3D12DDI_HT_QUERY_HEAP;
  Valid &= check(F.Table.pfnMakeResident(F.Device, &Resident) == E_INVALIDARG &&
                     F.Table.pfnEvict(F.Device, &Evict) == E_INVALIDARG,
                 "CPU metadata handle types must match their registration");
  Mixed[1].Type = D3D12DDI_HT_QUERY_HEAP;
  Valid &= check(F.Table.pfnMakeResident(F.Device, &Resident) == S_OK &&
                     F.Table.pfnEvict(F.Device, &Evict) == S_OK &&
                     F.Errors.ResidentCalls == 5 && F.Errors.EvictCalls == 2,
                 "live CPU query heaps need no KMD paging operation");
  F.State.CpuPageableList = Descriptor.Next;
  Valid &= check(F.Table.pfnMakeResident(F.Device, &Resident) == E_INVALIDARG &&
                     F.Table.pfnEvict(F.Device, &Evict) == E_INVALIDARG,
                 "stale descriptor residency is rejected without dereference");
  Object.Handle = F.Heap.pDrvPrivate;
  Resident.pObjects = Evict.pObjects = &Object;
  F.Table.pfnUnmapHeap(F.Device, F.Heap);
  F.destroy();
  Fence = 99;
  Resident.WaitMask = 8;
  Valid &= check(
      !F.State.CpuPageableList &&
          F.Table.pfnMakeResident(F.Device, &Resident) == E_INVALIDARG &&
          F.Table.pfnEvict(F.Device, &Evict) == E_INVALIDARG && Fence == 99 &&
          Resident.WaitMask == 8 && F.Errors.ResidentCalls == 5 &&
          F.Errors.EvictCalls == 2 && F.Errors.ValidCallbacks,
      "destroyed heaps leave no pageable registration or stale KMD operation");
  return Valid;
}

bool residencyScratch() {
  Fixture F;
  if (!check(F.create() == S_OK, "create residency scratch fixture"))
    return false;
  std::array<D3D12DDI_HANDLE_AND_TYPE, 1024> Objects{};
  for (auto &Object : Objects) {
    Object.Type = D3D12DDI_HT_HEAP;
    Object.Handle = F.Heap.pDrvPrivate;
  }
  D3D12DDI_HRTPAGINGQUEUE Queue{};
  Queue.handle = &F.Errors;
  UINT64 Fence = 99;
  D3D12DDIARG_MAKERESIDENT_0001 Resident{};
  Resident.NumAdapters = 1;
  Resident.pRTPagingQueue = &Queue;
  Resident.pObjects = Objects.data();
  Resident.pPagingFenceValue = &Fence;
  Resident.Flags.Value = 3;
  D3D12DDIARG_EVICT Evict{};
  Evict.pObjects = Objects.data();
  Evict.Flags.Value = 1;
  auto SetCount = [&](UINT Count) {
    Resident.NumObjects = Evict.NumObjects =
        F.Errors.ExpectedPagingAllocations = Count;
  };
  UINT64 Limit = 0, Before = 0, After = 0;
  if (!check(feme::probe::getWarpMemoryBudget(Limit, Before) == S_OK &&
                 Limit - Before >= Objects.size() * sizeof(D3DKMT_HANDLE),
             "read bounded residency scratch headroom"))
    return false;
  bool Valid = true;
  {
    feme::probe::WarpMemoryReservation Held;
    if (!check(Held.reserve(Limit - Before) == S_OK,
               "reserve residency scratch allowance without host pressure"))
      return false;
    F.Errors.ResidentResult = E_PENDING;
    for (UINT Count : {1u, 32u}) {
      SetCount(Count);
      Valid &= check(
          F.Table.pfnMakeResident(F.Device, &Resident) == E_PENDING &&
              Resident.WaitMask == 1 && Fence == 77 &&
              F.Errors.ResidentFlags == 3 &&
              F.Table.pfnEvict(F.Device, &Evict) == S_OK &&
              F.Errors.EvictFlags == 1,
          "inline residency preserves duplicate handles, flags and paging "
          "fences at the software limit");
    }
    UINT ResidentCalls = F.Errors.ResidentCalls;
    UINT EvictCalls = F.Errors.EvictCalls;
    for (UINT Count : {33u, 1024u}) {
      SetCount(Count);
      Fence = 99;
      Resident.WaitMask = 8;
      Valid &= check(
          F.Table.pfnMakeResident(F.Device, &Resident) == E_OUTOFMEMORY &&
              F.Table.pfnEvict(F.Device, &Evict) == E_OUTOFMEMORY &&
              F.Errors.ResidentCalls == ResidentCalls &&
              F.Errors.EvictCalls == EvictCalls && Fence == 99 &&
              Resident.WaitMask == 8 && F.State.QueueRemovalResult == S_OK &&
              feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
              After == Limit,
          "larger native residency scratch denies before callbacks or output "
          "publication and rolls back its charge");
    }
  }
  F.Errors.ResidentResult = S_OK;
  F.Errors.ScratchBaseCharge = Before;
  for (UINT Count : {33u, 1024u}) {
    SetCount(Count);
    F.Errors.ExpectedScratchBytes = UINT64(Count) * sizeof(D3DKMT_HANDLE);
    Valid &= check(
        F.Table.pfnMakeResident(F.Device, &Resident) == S_OK &&
            F.Table.pfnEvict(F.Device, &Evict) == S_OK &&
            F.Errors.ValidCallbacks && Fence == 0 && !Resident.WaitMask &&
            feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
            After == Before,
        "arbitrary-size residency lists recover with exact temporary charges "
        "retained through the single KMD callback");
    F.Errors.ResidentResult = F.Errors.EvictResult = E_OUTOFMEMORY;
    Fence = 99;
    Resident.WaitMask = 8;
    Valid &= check(
        F.Table.pfnMakeResident(F.Device, &Resident) == E_OUTOFMEMORY &&
            F.Table.pfnEvict(F.Device, &Evict) == E_OUTOFMEMORY &&
            F.Errors.ValidCallbacks && Fence == 99 && Resident.WaitMask == 8 &&
            F.State.QueueRemovalResult == S_OK &&
            feme::probe::getWarpMemoryBudget(Limit, After) == S_OK &&
            After == Before,
        "failed KMD callbacks release larger scratch charges without "
        "publishing paging outputs");
    F.Errors.ResidentResult = F.Errors.EvictResult = S_OK;
  }
  return Valid && F.Errors.ValidCallbacks;
}

bool removalCallbacks() {
  constexpr HRESULT Causes[] = {DXGI_ERROR_DEVICE_REMOVED,
                                DXGI_ERROR_DEVICE_HUNG, DXGI_ERROR_DEVICE_RESET,
                                DXGI_ERROR_DRIVER_INTERNAL_ERROR};
  bool Valid = true;
  for (HRESULT Cause : Causes)
    for (UINT Source = 0; Source < 4; ++Source) {
      Fixture F;
      HRESULT Result = S_OK;
      if (Source == 0) {
        F.Errors.AllocateResult = Cause;
        Result = F.create();
      } else if (Source == 1) {
        F.Errors.LockResult = Cause;
        Result = F.create();
      } else {
        Valid &= check(F.create() == S_OK, "create removal callback resource");
        if (!F.Created)
          return false;
        D3D12DDI_HANDLE_AND_TYPE Object{};
        Object.Type = D3D12DDI_HT_HEAP;
        Object.Handle = F.Heap.pDrvPrivate;
        if (Source == 2) {
          F.Errors.ResidentResult = Cause;
          D3D12DDI_HRTPAGINGQUEUE Queue{&F.Errors};
          UINT64 Fence = 99;
          D3D12DDIARG_MAKERESIDENT_0001 Resident{};
          Resident.NumAdapters = 1;
          Resident.pRTPagingQueue = &Queue;
          Resident.NumObjects = 1;
          Resident.pObjects = &Object;
          Resident.pPagingFenceValue = &Fence;
          Resident.WaitMask = 8;
          Result = F.Table.pfnMakeResident(F.Device, &Resident);
          Valid &= check(Fence == 99 && Resident.WaitMask == 8,
                         "removal does not publish a residency fence");
        } else {
          F.Errors.EvictResult = Cause;
          D3D12DDIARG_EVICT Evict{};
          Evict.NumObjects = 1;
          Evict.pObjects = &Object;
          Result = F.Table.pfnEvict(F.Device, &Evict);
        }
      }
      Valid &= check(Result == Cause && F.State.QueueRemovalResult == Cause &&
                         !F.Errors.Calls && F.Errors.ValidCallbacks,
                     "returned removal is retained before any queue exists");
    }

  for (HRESULT Cause : Causes) {
    Fixture Unlock;
    Valid &= check(Unlock.create() == S_OK, "create unlock removal resource");
    if (!Unlock.Created)
      return false;
    Unlock.Errors.UnlockResult = Cause;
    Unlock.destroy();
    Valid &=
        check(Unlock.State.QueueRemovalResult == Cause &&
                  Unlock.State.HeapCleanupResult == Cause &&
                  Unlock.Errors.Result == Cause && !Unlock.State.LiveHeaps &&
                  !Unlock.State.LiveResources && !Unlock.Errors.Memory &&
                  Unlock.Errors.ValidCallbacks,
              "unlock removal retains its cause while deallocation cleans");

    Fixture Deallocate;
    Valid &= check(Deallocate.create() == S_OK,
                   "create deallocation removal resource");
    if (!Deallocate.Created)
      return false;
    Deallocate.Errors.UnlockResult = E_ACCESSDENIED;
    Deallocate.Errors.DeallocateResult = Cause;
    Deallocate.destroy();
    Valid &=
        check(Deallocate.State.QueueRemovalResult == Cause &&
                  Deallocate.State.HeapCleanupResult == E_ACCESSDENIED &&
                  Deallocate.Errors.Result == E_ACCESSDENIED &&
                  Deallocate.State.LiveHeaps == 1 &&
                  !Deallocate.State.LiveResources &&
                  Deallocate.State.CpuPageableList &&
                  Deallocate.State.CpuPageableList->Handle ==
                      Deallocate.Heap.pDrvPrivate &&
                  Deallocate.State.CpuPageableList->Type == D3D12DDI_HT_HEAP,
              "later cleanup removal survives earlier ordinary failure");
    Deallocate.Errors.UnlockResult = S_OK;
    Deallocate.Errors.DeallocateResult = S_OK;
    Deallocate.Table.pfnDestroyHeapAndResource(Deallocate.Device,
                                               Deallocate.Heap, {});
    Valid &=
        check(!Deallocate.State.LiveHeaps && !Deallocate.Errors.Memory &&
                  !Deallocate.State.CpuPageableList &&
                  Deallocate.Errors.ValidCallbacks &&
                  Deallocate.State.QueueRemovalResult == Cause,
              "cleanup retry balances retained heap without losing removal");
  }

  Fixture F;
  F.State.QueueRemovalEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!check(F.State.QueueRemovalEvent != nullptr,
             "create shared removal event"))
    return false;
  F.Errors.AllocateResult = E_OUTOFMEMORY;
  Valid &= check(
      F.create() == E_OUTOFMEMORY && F.State.QueueRemovalResult == S_OK &&
          WaitForSingleObject(F.State.QueueRemovalEvent, 0) == WAIT_TIMEOUT,
      "ordinary callback failure does not remove the device");
  F.Errors.AllocateResult = DXGI_ERROR_DEVICE_REMOVED;
  DWORD Wake[2] = {WAIT_FAILED, WAIT_FAILED};
  std::thread First(
      [&] { Wake[0] = WaitForSingleObject(F.State.QueueRemovalEvent, 5000); });
  std::thread Second(
      [&] { Wake[1] = WaitForSingleObject(F.State.QueueRemovalEvent, 5000); });
  Valid &= check(F.create() == DXGI_ERROR_DEVICE_REMOVED,
                 "allocation removal propagates its original HRESULT");
  First.join();
  Second.join();
  Valid &= check(Wake[0] == WAIT_OBJECT_0 && Wake[1] == WAIT_OBJECT_0,
                 "callback removal wakes all shared-event waiters");
  F.Errors.AllocateResult = DXGI_ERROR_DEVICE_RESET;
  UINT Allocations = F.Errors.Allocations;
  Valid &= check(F.create() == DXGI_ERROR_DEVICE_REMOVED &&
                     F.State.QueueRemovalResult == DXGI_ERROR_DEVICE_REMOVED &&
                     F.Errors.Allocations == Allocations,
                 "later creation returns the first cause without allocation");
  Valid &= check(CloseHandle(F.State.QueueRemovalEvent) != FALSE,
                 "close owned removal event");
  F.State.QueueRemovalEvent = nullptr;
  Fixture FailedWake;
  FailedWake.State.QueueRemovalEvent = INVALID_HANDLE_VALUE;
  FailedWake.Errors.AllocateResult = DXGI_ERROR_DEVICE_RESET;
  Valid &= check(
      FailedWake.create() == DXGI_ERROR_DEVICE_RESET &&
          FailedWake.State.QueueRemovalResult == DXGI_ERROR_DEVICE_RESET &&
          FailedWake.Errors.Calls == 1 &&
          FailedWake.Errors.Result == HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE),
      "wake failure is reported without replacing removal");
  FailedWake.State.QueueRemovalEvent = nullptr;
  for (HRESULT Cause : {E_INVALIDARG, DXGI_ERROR_DEVICE_HUNG}) {
    Fixture Async;
    Async.State.QueueRemovalEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!check(Async.State.QueueRemovalEvent != nullptr,
               "create asynchronous queue removal event"))
      return false;
    HRESULT Expected =
        Cause == E_INVALIDARG ? DXGI_ERROR_DRIVER_INTERNAL_ERROR : Cause;
    Valid &= check(
        feme::probe::retainWarpQueueFailure(&Async.State, Cause) == S_OK &&
            WaitForSingleObject(Async.State.QueueRemovalEvent, 0) ==
                WAIT_OBJECT_0 &&
            feme::probe::retainWarpQueueFailure(
                &Async.State, DXGI_ERROR_DEVICE_RESET) == S_OK &&
            Async.State.QueueRemovalResult == Expected,
        "asynchronous failure wakes queues and retains the first fatal cause");
    Valid &= check(CloseHandle(Async.State.QueueRemovalEvent) != FALSE,
                   "close asynchronous queue removal event");
    Async.State.QueueRemovalEvent = nullptr;
  }
  return Valid && F.Errors.ValidCallbacks && FailedWake.Errors.ValidCallbacks;
}

bool removedResourceOperations() {
  bool Valid = true;
  for (HRESULT Cause :
       {DXGI_ERROR_DEVICE_REMOVED, DXGI_ERROR_DEVICE_HUNG,
        DXGI_ERROR_DEVICE_RESET, DXGI_ERROR_DRIVER_INTERNAL_ERROR}) {
    Fixture F;
    Valid &= check(F.create() == S_OK, "create post-removal resource");
    if (!F.Created)
      return false;
    Fixture Output;
    auto Sizes = F.Table.pfnCalcPrivateHeapAndResourceSizes(
        F.Device, &F.HeapArgs, &F.ResourceArgs, {});
    if (!check(Output.Heap.pDrvPrivate && Output.Resource.pDrvPrivate &&
                   Sizes.Heap && Sizes.Resource,
               "allocate removed-creation output storage"))
      return false;
    std::memset(Output.Heap.pDrvPrivate, 0xa5, Sizes.Heap);
    std::memset(Output.Resource.pDrvPrivate, 0x5a, Sizes.Resource);
    std::vector<unsigned char> HeapBefore(Sizes.Heap, 0xa5);
    std::vector<unsigned char> ResourceBefore(Sizes.Resource, 0x5a);
    std::memset(F.Errors.Memory, 0x3c, F.Errors.ExpectedSize);

    D3D12DDI_HANDLE_AND_TYPE Object{};
    Object.Handle = F.Heap.pDrvPrivate;
    Object.Type = D3D12DDI_HT_HEAP;
    D3D12DDI_HRTPAGINGQUEUE Queue{&F.Errors};
    UINT64 Fence = 99;
    D3D12DDIARG_MAKERESIDENT_0001 Resident{};
    Resident.NumAdapters = 1;
    Resident.pRTPagingQueue = &Queue;
    Resident.NumObjects = 1;
    Resident.pObjects = &Object;
    Resident.pPagingFenceValue = &Fence;
    Resident.WaitMask = 8;
    F.Errors.ResidentResult = Cause;
    Valid &= check(F.Table.pfnMakeResident(F.Device, &Resident) == Cause &&
                       F.State.QueueRemovalResult == Cause,
                   "residency callback supplies removal cause");
    F.Errors.ResidentResult = S_OK;
    Valid &= check(F.Table.pfnMakeResident(F.Device, &Resident) == Cause &&
                       Fence == 99 && Resident.WaitMask == 8 &&
                       F.Errors.ResidentCalls == 1,
                   "removed residency preserves outputs without KMD work");
    D3D12DDIARG_EVICT Evict{};
    Evict.NumObjects = 1;
    Evict.pObjects = &Object;
    Valid &= check(F.Table.pfnEvict(F.Device, &Evict) == Cause &&
                       !F.Errors.EvictCalls,
                   "removed eviction does not issue KMD work");
    F.Errors.AllocateResult = E_ACCESSDENIED;
    Valid &= check(
        F.Table.pfnCreateHeapAndResource(F.Device, &F.HeapArgs, Output.Heap, {},
                                         &F.ResourceArgs, nullptr, {},
                                         Output.Resource) == Cause &&
            F.Errors.Allocations == 1 &&
            std::memcmp(Output.Heap.pDrvPrivate, HeapBefore.data(),
                        HeapBefore.size()) == 0 &&
            std::memcmp(Output.Resource.pDrvPrivate, ResourceBefore.data(),
                        ResourceBefore.size()) == 0,
        "removed creation leaves private outputs untouched without allocation");
    auto Placed = F.ResourceArgs;
    Placed.ReuseBufferGPUVA.BaseAddress.UMD = {F.Resource, 0};
    HRESULT Created = F.Table.pfnCreateHeapAndResource(
        F.Device, nullptr, {}, {}, &Placed, nullptr, {}, Output.Resource);
    Valid &= check(Created == Cause && F.State.LiveResources == 1 &&
                       std::memcmp(Output.Resource.pDrvPrivate,
                                   ResourceBefore.data(),
                                   ResourceBefore.size()) == 0,
                   "removed placement does not publish a logical alias");
    if (Created == S_OK)
      F.Table.pfnDestroyHeapAndResource(F.Device, {}, Output.Resource);

    int Descriptor = 0;
    feme::probe::WarpCpuPageableRegistration Registration{
        F.State.CpuPageableList, &Descriptor};
    F.State.CpuPageableList = &Registration;
    Object.Handle = &Descriptor;
    Object.Type = D3D12DDI_HT_DESCRIPTOR_HEAP;
    Valid &= check(F.Table.pfnMakeResident(F.Device, &Resident) == Cause &&
                       F.Table.pfnEvict(F.Device, &Evict) == Cause &&
                       Fence == 99 && Resident.WaitMask == 8 &&
                       F.Errors.ResidentCalls == 1 && !F.Errors.EvictCalls,
                   "CPU-only residency cannot report success after removal");
    F.State.CpuPageableList = Registration.Next;
    Valid &= check(std::all_of(static_cast<unsigned char *>(F.Errors.Memory),
                               static_cast<unsigned char *>(F.Errors.Memory) +
                                   F.Errors.ExpectedSize,
                               [](unsigned char Byte) { return Byte == 0x3c; }),
                   "removed operations preserve every backing byte");
    F.destroy();
    Valid &= check(
        !F.State.LiveHeaps && !F.State.LiveResources && !F.Errors.Memory &&
            F.Errors.Unlocks == 1 && F.Errors.Deallocations == 1 &&
            F.State.QueueRemovalResult == Cause && F.Errors.ValidCallbacks,
        "removed device still releases owned resources");
  }
  return Valid;
}

bool placement() {
  Fixture F;
  F.HeapArgs.ByteSize = 3 * 65536;
  F.ResourceArgs.Width = F.HeapArgs.ByteSize;
  F.Errors.ExpectedSize = static_cast<UINT32>(F.HeapArgs.ByteSize);
  bool Valid = check(F.create() == S_OK, "create placement backing buffer");
  if (!F.Created)
    return false;
  auto Args = F.ResourceArgs;
  Args.Width = 4097;
  Args.Flags = D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS;
  Args.ReuseBufferGPUVA.BaseAddress.UMD = {F.Resource, 65536};
  auto Sizes =
      F.Table.pfnCalcPrivateHeapAndResourceSizes(F.Device, nullptr, &Args, {});
  Valid &= check(!Sizes.Heap && Sizes.Resource,
                 "placed buffer requires no new heap storage");
  D3D12DDI_HRESOURCE Placed{};
  Placed.pDrvPrivate =
      HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, Sizes.Resource);
  if (!Placed.pDrvPrivate)
    return false;
  auto Create = [&](const D3D12DDIARG_CREATERESOURCE_0003 &Desc,
                    D3D12DDI_HDEVICE Device) {
    return F.Table.pfnCreateHeapAndResource(Device, nullptr, {}, {}, &Desc,
                                            nullptr, {}, Placed);
  };
  Args.ReuseBufferGPUVA.BaseAddress.UMD.Offset = 1;
  Valid &= check(Create(Args, F.Device) == E_INVALIDARG,
                 "reject misaligned buffer placement");
  Args.ReuseBufferGPUVA.BaseAddress.UMD.Offset = 2 * 65536;
  Args.Width = 65537;
  Valid &= check(Create(Args, F.Device) == E_INVALIDARG,
                 "placement includes rounded allocation extent");
  Args.Width = 4097;
  Args.ReuseBufferGPUVA.BaseAddress.UMD.Offset = 65536;
  Fixture Other;
  Valid &= check(Create(Args, Other.Device) == E_INVALIDARG,
                 "reject a foreign placement backing handle");
  UINT64 Budget = 0, BeforePlacement = 0, AfterPlacement = 0;
  Valid &=
      check(feme::probe::getWarpMemoryBudget(Budget, BeforePlacement) == S_OK,
            "snapshot backing admission before adding an alias");
#ifdef FEME_WARP_HEAP_TEST_LIBRARY
  feme::probe::failWarpHistoryAllocationForTest(true);
  HRESULT Denied = Create(Args, F.Device);
  feme::probe::failWarpHistoryAllocationForTest(false);
  Valid &= check(
      Denied == E_OUTOFMEMORY && F.State.LiveResources == 1 &&
          feme::probe::getWarpMemoryBudget(Budget, AfterPlacement) == S_OK &&
          AfterPlacement == BeforePlacement,
      "failed placed history admission does not publish or retain quota");
#endif
  bool Created = Create(Args, F.Device) == S_OK;
  Valid &= check(Created && F.Errors.Allocations == 1 &&
                     F.State.LiveHeaps == 1 && F.State.LiveResources == 2,
                 "placement shares the existing allocation");
  Valid &=
      check(feme::probe::getWarpMemoryBudget(Budget, AfterPlacement) == S_OK &&
                AfterPlacement > BeforePlacement &&
                AfterPlacement - BeforePlacement < 65536,
            "placed aliases charge metadata but not the backing twice");
  if (Created) {
    {
      feme::probe::WarpBufferAccess Access(&F.State);
      feme::probe::WarpBufferAccess ForeignAccess(&Other.State);
      Valid &= check(
          Access.validateBarrierRange(Placed, 0, {4096, 4097}) == S_OK &&
              Access.validateBarrierRange(Placed,
                                          std::numeric_limits<UINT>::max(),
                                          {1, 4097}) == S_OK &&
              Access.validateBarrierRange(
                  Placed, 0, {0, std::numeric_limits<UINT64>::max()}) == S_OK,
          "finite and full barriers use placed logical buffer extents");
      // Like stock WARP, spans past the extent fence the whole buffer.
      for (auto Range : {D3D12DDI_RANGE{4096, 4098},
                         {4097, 4098},
                         {1, std::numeric_limits<UINT64>::max()}})
        Valid &= check(Access.validateBarrierRange(Placed, 0, Range) == S_OK,
                       "barrier ranges accept oversized spans");
      for (auto Range : {D3D12DDI_RANGE{4, 4}, {4, 3}})
        Valid &=
            check(Access.validateBarrierRange(Placed, 0, Range) == E_INVALIDARG,
                  "barrier ranges reject empty and reversed spans");
      Valid &= check(
          Access.validateBarrierRange(Placed, 1, {0, 1}) == E_INVALIDARG &&
              ForeignAccess.validateBarrierRange(Placed, 0, {0, 1}) ==
                  E_INVALIDARG &&
              Access.validateBarrierRange({}, 0, {0, 1}) == E_INVALIDARG,
          "barrier bounds reject invalid subresources and foreign handles");
    }
    Valid &= check(Create(Args, F.Device) == E_INVALIDARG &&
                       F.State.LiveResources == 2,
                   "reject creation over an existing placed resource");
    auto *Expected = static_cast<unsigned char *>(F.Errors.Memory) + 65536;
    void *Data = nullptr;
    UINT64 Bytes = 0;
    UINT64 Address = F.Table.pfnCheckResourceVirtualAddress(F.Device, Placed);
    Valid &= check(Address == reinterpret_cast<UINT64>(Expected) &&
                       feme::probe::getWarpBufferRange(&F.State, Placed, 4096,
                                                       1, Data, true) == S_OK &&
                       Data == Expected + 4096,
                   "placed ranges and GPUVA include the heap offset");
    Valid &= check(feme::probe::getWarpBufferAddress(&F.State, Address, Data,
                                                     Bytes, true) == S_OK &&
                       Data == Expected && Bytes == 4097,
                   "placed root addresses use logical buffer bounds");
    Valid &= check(feme::probe::getWarpBufferAddress(
                       &F.State, Address + 4097, Data, Bytes) == E_INVALIDARG,
                   "backing buffer does not expose placement padding");
    auto AliasArgs = Args;
    AliasArgs.Width = 1;
    AliasArgs.Flags = {};
    D3D12DDI_HRESOURCE Alias{};
    Alias.pDrvPrivate =
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, Sizes.Resource);
    if (!Alias.pDrvPrivate)
      Valid = false;
    else {
      bool AliasCreated = F.Table.pfnCreateHeapAndResource(
                              F.Device, nullptr, {}, {}, &AliasArgs, nullptr,
                              {}, Alias) == S_OK;
      Valid &=
          check(AliasCreated &&
                    feme::probe::getWarpBufferAddress(&F.State, Address, Data,
                                                      Bytes, true) == S_OK &&
                    Bytes == 4097,
                "a smaller alias does not shadow a valid root buffer extent");
      if (AliasCreated) {
        Valid &=
            check(feme::probe::getWarpBufferRange(&F.State, Alias, 0, 1,
                                                  Data) == S_OK &&
                      Data == Expected &&
                      feme::probe::getWarpBufferRange(
                          &F.State, Alias, 0, 1, Data, true) == E_INVALIDARG &&
                      !Data,
                  "UAV views retain their resource's flags despite overlapping "
                  "aliases");
        Valid &= check(feme::probe::getWarpBufferRange(&F.State, Alias, 0, 2,
                                                       Data) == E_INVALIDARG,
                       "resource-handle bounds remain alias-specific");
        {
          feme::probe::WarpBufferAccess Access(&F.State);
          Valid &=
              check(Access.validateBarrierRange(Alias, 0, {0, 1}) == S_OK &&
                        Access.validateBarrierRange(Alias, 0, {0, 2}) == S_OK,
                    "barrier ranges past the alias extent fence the alias");
        }
        F.Table.pfnDestroyHeapAndResource(F.Device, {}, Alias);
      }
      AliasArgs.Width = 8193;
      AliasArgs.Flags = Args.Flags;
      AliasCreated = F.Table.pfnCreateHeapAndResource(F.Device, nullptr, {}, {},
                                                      &AliasArgs, nullptr, {},
                                                      Alias) == S_OK;
      Valid &= check(AliasCreated &&
                         feme::probe::getWarpBufferAddress(
                             &F.State, Address, Data, Bytes, true) == S_OK &&
                         Bytes == 8193,
                     "larger live aliases extend GPUVA bounds");
      if (AliasCreated) {
        {
          feme::probe::WarpBufferAccess Access(&F.State);
          D3D12DDI_RESOURCE_TRANSITION_BARRIER_0003 Transition{};
          Transition.hResource = Alias;
          Transition.StateAfter = D3D12DDI_RESOURCE_STATE_COPY_DEST;
          Valid &=
              check(Access.executeTransition(
                        Transition,
                        D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) == S_OK &&
                        Access.address(Address, Data, Bytes, true,
                                       sizeof(UINT)) == S_OK &&
                        Bytes == 8193 &&
                        Access.address(Address + 4097, Data, Bytes, true,
                                       sizeof(UINT)) == E_INVALIDARG &&
                        !Data && !Bytes,
                    "GPUVA data uses a covering live alias, not a pending "
                    "larger alias");
          Transition.hResource = Placed;
          Valid &= check(
              Access.executeTransition(
                  Transition, D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) ==
                      S_OK &&
                  Access.address(Address, Data, Bytes, true, sizeof(UINT)) ==
                      E_INVALIDARG &&
                  !Data && !Bytes &&
                  Access.executeTransition(
                      Transition, D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) ==
                      S_OK,
              "pending logical aliases cannot borrow the implicit backing");
          Transition.hResource = Alias;
          Valid &= check(
              Access.executeTransition(
                  Transition, D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) == S_OK,
              "restore the larger alias after pending GPUVA checks");
        }
        F.Table.pfnDestroyHeapAndResource(F.Device, {}, Alias);
        Valid &= check(feme::probe::getWarpBufferAddress(
                           &F.State, Address, Data, Bytes, true) == S_OK &&
                           Bytes == 4097,
                       "alias removal restores the surviving buffer extent");
      }
      HeapFree(GetProcessHeap(), 0, Alias.pDrvPrivate);
    }
    Expected[4096] = 0x93;
    F.Table.pfnDestroyHeapAndResource(F.Device, F.Heap, F.Resource);
    Valid &= check(F.State.LiveResources == 2 && F.State.LiveHeaps == 1 &&
                       F.Errors.Deallocations == 0 &&
                       F.Errors.Result == E_INVALIDARG,
                   "reject heap destruction with a live placement");
    F.Table.pfnDestroyHeapAndResource(F.Device, {}, Placed);
    {
      feme::probe::WarpBufferAccess Access(&F.State);
      Valid &=
          check(Access.validateBarrierRange(Placed, 0, {0, 1}) == E_INVALIDARG,
                "barrier bounds reject stale resources before dereferencing");
    }
    Valid &= check(F.State.LiveResources == 1 && F.Errors.Deallocations == 0 &&
                       Expected[4096] == 0x93,
                   "placed destruction retains backing memory");
    auto Stale = Args;
    Stale.ReuseBufferGPUVA.BaseAddress.UMD.hResource = Placed;
    Valid &= check(Create(Stale, F.Device) == E_INVALIDARG,
                   "reject stale placement handles before dereferencing");
  }
  HeapFree(GetProcessHeap(), 0, Placed.pDrvPrivate);
  F.destroy();
  Valid &= check(F.Errors.ValidCallbacks && F.Errors.Unlocks == 1 &&
                     F.Errors.Deallocations == 1 && !F.State.LiveHeaps &&
                     !F.State.LiveResources,
                 "placed resources release one physical allocation");
  return Valid;
}
bool stateHistory() {
  Fixture F;
  F.ResourceArgs.Flags = D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS;
  bool Valid = true;
#ifdef FEME_WARP_HEAP_TEST_LIBRARY
  UINT64 Budget = 0, Before = 0, After = 0;
  Valid &= feme::probe::getWarpMemoryBudget(Budget, Before) == S_OK;
  feme::probe::failWarpHistoryAllocationForTest(true);
  HRESULT Denied = F.create();
  feme::probe::failWarpHistoryAllocationForTest(false);
  Valid &= check(
      Denied == E_OUTOFMEMORY && !F.Errors.Allocations && !F.State.LiveHeaps &&
          !F.State.LiveResources &&
          feme::probe::getWarpMemoryBudget(Budget, After) == S_OK &&
          Before == After,
      "failed committed history admission does not allocate or retain quota");
#endif
  if (!check(F.create() == S_OK, "create state-history buffer"))
    return false;
  void *Data = nullptr;
  constexpr auto Source = D3D12DDI_RESOURCE_STATE_COPY_SOURCE;
  constexpr auto Destination = D3D12DDI_RESOURCE_STATE_COPY_DEST;
  constexpr auto ShaderRead = D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  constexpr auto Combined =
      static_cast<D3D12DDI_RESOURCE_STATES>(Source | ShaderRead);
  D3D12DDI_RESOURCE_TRANSITION_BARRIER_0003 Transition{};
  Transition.hResource = F.Resource;
#ifdef FEME_WARP_HEAP_TEST_LIBRARY
  feme::probe::failWarpHistoryAllocationForTest(true);
#endif
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, false);
    {
      feme::probe::WarpBufferAccess Access(&F.State, &Batch);
      Valid &= check(Access.range(F.Resource, 0, sizeof(UINT), Data, false,
                                  false) == S_OK &&
                         Access.range(F.Resource, 0, 0, Data, false, true,
                                      Destination) == S_OK &&
                         Access.range(F.Resource, 0, sizeof(UINT), Data, false,
                                      true, Source) == S_OK &&
                         Access.range(F.Resource, 0, sizeof(UINT), Data, false,
                                      true, ShaderRead) == S_OK,
                     "first reads combine without allocating history");
    }
    {
      feme::probe::WarpBufferAccess Access(&F.State, &Batch);
      Valid &= check(Access.range(F.Resource, 0, sizeof(UINT), Data, false,
                                  true, Destination) == E_INVALIDARG &&
                         !Data,
                     "states do not decay between commands/lists in one batch");
      Transition.StateBefore = Source;
      Transition.StateAfter = Destination;
      Valid &= check(Access.executeTransition(Transition, 0) == E_INVALIDARG,
                     "barriers require the complete promoted read state");
      Transition.StateBefore = Combined;
      Valid &= check(Access.executeTransition(Transition, 0) == S_OK &&
                         Access.range(F.Resource, 0, sizeof(UINT), Data, false,
                                      true, Destination) == S_OK &&
                         Access.range(F.Resource, 0, sizeof(UINT), Data, false,
                                      true, Source) == E_INVALIDARG,
                     "explicit transitions preserve ordinary state history");
    }
  }
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, false);
    feme::probe::WarpBufferAccess Access(&F.State, &Batch);
    Valid &= check(Access.range(F.Resource, 0, sizeof(UINT), Data, false, true,
                                Source) == S_OK,
                   "buffers decay after the completed execution batch");
    Transition.StateBefore = Source;
    Transition.StateAfter = Destination;
    Valid &= check(Access.executeTransition(
                       Transition, D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) ==
                       S_OK,
                   "first split begins without allocating history");
  }
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, false);
    feme::probe::WarpBufferAccess Access(&F.State, &Batch);
    Valid &= check(
        Access.range(F.Resource, 0, sizeof(UINT), Data, false, true, Source) ==
                E_INVALIDARG &&
            Access.executeTransition(
                Transition, D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) == S_OK &&
            Access.range(F.Resource, 0, sizeof(UINT), Data, false, true,
                         Destination) == S_OK,
        "pending splits survive batch decay and restore end state");
  }
#ifdef FEME_WARP_HEAP_TEST_LIBRARY
  feme::probe::failWarpHistoryAllocationForTest(false);
#endif
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, false);
    feme::probe::WarpBufferAccess Access(&F.State, &Batch);
    Transition.StateBefore = Source;
    Transition.StateAfter = D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS;
    Valid &= check(
        Access.executeTransition(Transition, 0) == S_OK &&
            Access.range(F.Resource, 0, sizeof(UINT), Data, true, true,
                         D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS) == S_OK,
        "decayed common permits promotable barrier before states");
  }
  feme::probe::setWarpResourceStateValidationForTest(false);
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, false);
    feme::probe::WarpBufferAccess Access(&F.State, &Batch);
    Transition.StateBefore = Source;
    Transition.StateAfter = Destination;
    Valid &= check(
        Access.executeTransition(Transition, 0) == S_OK &&
            Access.executeTransition(Transition, 0) == S_OK &&
            Access.range(F.Resource, 0, sizeof(UINT), Data, false, true,
                         Source) == S_OK &&
            Data &&
            Access.executeTransition(
                Transition, D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) == S_OK &&
            Access.executeTransition(
                Transition, D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) ==
                S_OK &&
            Access.range(F.Resource, 0, sizeof(UINT), Data, false, true,
                         Source) == S_OK &&
            Access.executeTransition(
                Transition, D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) ==
                S_OK &&
            Access.executeTransition(Transition, 0xff) == E_INVALIDARG,
        "like stock WARP, state misuse executes without strict validation");
    Transition.StateBefore = Combined;
    Valid &=
        check(Access.executeTransition(
                  Transition, D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) == S_OK,
              "mismatched split ends complete without strict validation");
  }
  feme::probe::setWarpResourceStateValidationForTest(true);
  F.State.ResourceExecutionSerial = std::numeric_limits<UINT64>::max();
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, false);
    feme::probe::WarpBufferAccess Access(&F.State, &Batch);
    Valid &= check(Batch.status() == E_UNEXPECTED &&
                       Access.range(F.Resource, 0, sizeof(UINT), Data) ==
                           E_UNEXPECTED &&
                       !Data,
                   "execution serial exhaustion reports an explicit error");
  }
  return Valid;
}

bool memoryAdmission() {
  bool Valid = true;
  for (const wchar_t *Invalid : {L"", L"0", L"-1", L"+1", L" 65536", L"65536 ",
                                 L"64KiB", L"18446744073709551616", L"auto "}) {
    UINT64 Unchanged = 77;
    Valid &= check(feme::probe::selectWarpMemoryBudget(
                       Invalid, UINT64(1) << 35, Unchanged) == E_INVALIDARG &&
                       Unchanged == 77,
                   "invalid budget settings do not publish a fallback cap");
  }
  UINT64 Selected = 0;
  Valid &= check(
      feme::probe::selectWarpMemoryBudget(L"65537", 0, Selected) == S_OK &&
          Selected == 65537 &&
          feme::probe::selectWarpMemoryBudget(L"18446744073709551615", 0,
                                              Selected) == S_OK &&
          Selected == std::numeric_limits<UINT64>::max() &&
          feme::probe::selectWarpMemoryBudget(nullptr, UINT64(8) << 30,
                                              Selected) == S_OK &&
          Selected == (UINT64(4) << 30) &&
          feme::probe::selectWarpMemoryBudget(L"auto", UINT64(32) << 30,
                                              Selected) == S_OK &&
          Selected == (UINT64(16) << 30),
      "byte overrides and automatic physical-memory scaling");
  UINT64 Limit = 0, Initial = 0, Charged = 0;
  if (!check(feme::probe::getWarpMemoryBudget(Limit, Initial) == S_OK,
             "read the process memory policy"))
    return false;
  UINT64 AllocationCharge = 0;
  {
    Fixture Probe;
    if (!check(Probe.create() == S_OK, "measure a bounded heap charge"))
      return false;
    if (!check(feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
                   Charged > Initial + Probe.HeapArgs.ByteSize,
               "charge backing and retained resource metadata"))
      return false;
    AllocationCharge = Charged - Initial;
  }
  if (!check(Limit > Initial + AllocationCharge,
             "fixture has room for a bounded admission reservation"))
    return false;
  {
    feme::probe::WarpMemoryReservation Held;
    if (!check(Held.reserve(Limit - Initial - AllocationCharge) == S_OK,
               "reserve accounting headroom without allocating host memory"))
      return false;
    {
      Fixture First, OtherDevice;
      Valid &= check(
          First.create() == S_OK && OtherDevice.create() == E_OUTOFMEMORY &&
              !OtherDevice.Errors.Allocations && !OtherDevice.State.LiveHeaps &&
              OtherDevice.State.QueueRemovalResult == S_OK &&
              feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
              Charged == Limit,
          "distinct devices share one exact-cap admission limit");
      First.destroy();
      Valid &= check(OtherDevice.create() == S_OK,
                     "retirement restores another device's allowance");
    }
    {
      Fixture Failed, Recovery;
      Failed.Errors.AllocateResult = E_OUTOFMEMORY;
      Valid &=
          check(Failed.create() == E_OUTOFMEMORY && Recovery.create() == S_OK,
                "KMD allocation failure rolls back pending admission");
      Recovery.destroy();
      Failed.Errors.AllocateResult = S_OK;
      Failed.Errors.LockResult = E_ACCESSDENIED;
      Valid &= check(Failed.create() == E_ACCESSDENIED &&
                         Failed.Errors.Deallocations == 1 &&
                         Recovery.create() == S_OK,
                     "lock failure returns allowance after KMD cleanup");
    }
    {
      Fixture Retained, OtherDevice;
      if (!check(Retained.create() == S_OK,
                 "create a cleanup-retained allocation"))
        return false;
      Retained.Errors.DeallocateResult = E_FAIL;
      Retained.destroy();
      Valid &= check(OtherDevice.create() == E_OUTOFMEMORY &&
                         Retained.State.LiveHeaps == 1,
                     "failed deallocation does not release backing allowance");
      Retained.Errors.DeallocateResult = S_OK;
      Retained.Table.pfnDestroyHeapAndResource(Retained.Device, Retained.Heap,
                                               {});
      Valid &= check(OtherDevice.create() == S_OK,
                     "successful cleanup retry restores admission");
    }
    {
      Fixture First, Second;
      HRESULT Results[2]{E_FAIL, E_FAIL};
      std::atomic<bool> Start{false};
      auto Create = [&](UINT Index, Fixture &F) {
        while (!Start.load())
          std::this_thread::yield();
        Results[Index] = F.create();
      };
      std::thread A(Create, 0, std::ref(First));
      std::thread B(Create, 1, std::ref(Second));
      Start = true;
      A.join();
      B.join();
      Valid &=
          check(((Results[0] == S_OK && Results[1] == E_OUTOFMEMORY) ||
                 (Results[1] == S_OK && Results[0] == E_OUTOFMEMORY)) &&
                    First.Errors.Allocations + Second.Errors.Allocations == 1 &&
                    feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
                    Charged == Limit,
                "concurrent pending admissions cannot oversubscribe the cap");
    }
    {
      feme::probe::WarpMemoryReservation Overflow;
      Valid &= check(Overflow.reserve(std::numeric_limits<UINT64>::max()) ==
                         E_OUTOFMEMORY,
                     "oversized reservation cannot wrap the charged sum");
    }
  }
  Valid &= check(feme::probe::getWarpMemoryBudget(Limit, Charged) == S_OK &&
                     Charged == Initial,
                 "all admission reservations balance after retirement");
  return Valid;
}

// The DDI 0109 entries adapt the enhanced-barrier resource layout to the
// legacy state machine and refuse what that machine cannot represent.
bool layout0109() {
  Fixture F;
  D3D12DDI_DEVICE_FUNCS_CORE_0109 Table{};
  feme::probe::populateWarpHeapDDIs(Table);
  D3D12DDIARG_CREATERESOURCE_0109 Args{};
  Args.ResourceType = D3D12DDI_RT_BUFFER;
  Args.Width = 4097;
  Args.Height = 1;
  Args.DepthOrArraySize = 1;
  Args.MipLevels = 1;
  Args.SampleDesc.Count = 1;
  Args.Layout = D3D12DDI_TL_ROW_MAJOR;
  auto Create = [&] {
    Fixture::CallbackScope Scope(F);
    HRESULT Result = Table.pfnCreateHeapAndResource(
        F.Device, &F.HeapArgs, F.Heap, F.RuntimeResource, &Args, nullptr, {},
        F.Resource);
    if (Result == S_OK)
      Table.pfnDestroyHeapAndResource(F.Device, F.Heap, F.Resource);
    return Result;
  };
  bool Valid = true;
  for (auto Layout :
       {D3D12DDI_BARRIER_LAYOUT_UNDEFINED, D3D12DDI_BARRIER_LAYOUT_COMMON,
        D3D12DDI_BARRIER_LAYOUT_GENERIC_READ}) {
    Args.InitialBarrierLayout = Layout;
    Valid &= check(Create() == S_OK, "0109 buffer layout maps to a state");
  }
  DXGI_FORMAT Castable = DXGI_FORMAT_R32_FLOAT;
  Args.NumCastableFormats = 1;
  Args.pCastableFormats = &Castable;
  Valid &= check(Create() == S_OK, "0109 accepts castable formats");
  UINT Allocations = F.Errors.Allocations;
  Args.InitialBarrierLayout = D3D12DDI_BARRIER_LAYOUT_VIDEO_DECODE_READ;
  Valid &= check(Create() == E_NOTIMPL, "0109 refuses video layouts");
  Args.InitialBarrierLayout = static_cast<D3D12DDI_BARRIER_LAYOUT>(0x7fff);
  Valid &= check(Create() == E_INVALIDARG, "0109 rejects unknown layouts");
  Args.InitialBarrierLayout = D3D12DDI_BARRIER_LAYOUT_UNDEFINED;
  Castable = static_cast<DXGI_FORMAT>(256);
  Valid &= check(Create() == E_INVALIDARG, "0109 rejects unknown castables");
  Args.NumCastableFormats = 0;
  Args.CreateAtVirtualAddress = 0x10000;
  Valid &= check(Create() == E_NOTIMPL, "0109 refuses creation at an address");
  UINT Errors = F.Errors.Calls;
  D3D12DDI_HEAP_AND_RESOURCE_SIZES Sizes{1, 1};
  {
    Fixture::CallbackScope Scope(F);
    Sizes = Table.pfnCalcPrivateHeapAndResourceSizes(F.Device, &F.HeapArgs,
                                                     &Args, {});
  }
  Valid &=
      check(!Sizes.Heap && !Sizes.Resource && F.Errors.Calls == Errors + 1 &&
                F.Errors.Result == E_NOTIMPL,
            "0109 size query reports refused descriptions");
  Valid &= check(F.Errors.Allocations == Allocations,
                 "0109 refusals allocate nothing");
  return Valid;
}

bool runHeapScenario(const wchar_t *Name) {
  bool Passed = false;
  if (std::wcscmp(Name, L"lifecycle") == 0)
    Passed = lifecycle();
  else if (std::wcscmp(Name, L"validation") == 0)
    Passed = validation() && stateHistory() && layout0109();
  else if (std::wcscmp(Name, L"residency") == 0)
    Passed = residency() && removalCallbacks() && removedResourceOperations();
  else if (std::wcscmp(Name, L"placement") == 0)
    Passed = placement() && crossAdapterHeaps();
  else if (std::wcscmp(Name, L"shared-buffer-import") == 0)
    Passed = sharedBufferImport() && existingMemoryImport();
  else if (std::wcscmp(Name, L"memory-admission") == 0)
    Passed = memoryAdmission();
  else {
    std::fprintf(stderr, "Unknown WARP heap fixture scenario.\n");
    return false;
  }
  return Passed;
}

#ifdef FEME_WARP_HEAP_TEST_LIBRARY
void APIENTRY setRangeListTable(D3D12DDI_HRTCOMMANDLIST List,
                                D3D12DDI_HRTTABLE Table) {
  auto *Errors = static_cast<ErrorState *>(List.handle);
  Errors->ValidCallbacks &= Table.handle == Errors;
}

void APIENTRY setRangeListError(D3D12DDI_HRTCOMMANDLIST List, HRESULT Result) {
  auto *Errors = static_cast<ErrorState *>(List.handle);
  ++Errors->Calls;
  Errors->Result = Result;
}

#ifdef FEME_WARP_HEAP_TEST_LIBRARY
bool removedObjectCreation() {
  Fixture F;
  D3D12DDI_DEVICE_FUNCS_CORE_0109 Core{};
  if (!check(
          feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_DEVICE_CORE,
                                              &Core, sizeof(Core), 0) == S_OK,
          "load post-removal creation callbacks"))
    return false;
  auto Probe = [&](const auto &Args, auto Size, auto Create, auto Destroy,
                   auto Handle) {
    size_t Bytes = Size(F.Device, &Args);
    if (!Bytes)
      return false;
    std::vector<std::max_align_t> Storage(
        (Bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
    Handle.pDrvPrivate = Storage.data();
    std::memset(Storage.data(), 0x5a, Bytes);
    UINT64 Budget = 0, Before = 0, After = 0;
    if (feme::probe::getWarpMemoryBudget(Budget, Before) != S_OK)
      return false;
    HRESULT Result = Create(F.Device, &Args, Handle);
    const auto *Begin = reinterpret_cast<const unsigned char *>(Storage.data());
    bool Valid = Result == DXGI_ERROR_DEVICE_RESET &&
                 !F.State.RootSignatureList && !F.State.LiveImmutableStates &&
                 !F.State.CpuPageableList && !F.State.LiveCommandPools &&
                 !F.State.LiveCommandRecorders && !F.State.LiveCommandLists &&
                 std::all_of(Begin, Begin + Bytes,
                             [](auto Byte) { return Byte == 0x5a; }) &&
                 feme::probe::getWarpMemoryBudget(Budget, After) == S_OK &&
                 Before == After;
    if (Result == S_OK)
      Destroy(F.Device, Handle);
    return Valid;
  };
  F.State.QueueRemovalResult = DXGI_ERROR_DEVICE_RESET;
  D3D12DDI_ROOT_SIGNATURE_0100 RootDesc{};
  D3D12DDIARG_CREATE_ROOT_SIGNATURE_0100 Root{};
  Root.Version = D3D12DDI_ROOT_SIGNATURE_VERSION_1_2;
  Root.pRootSignature_1_2 = &RootDesc;
  Root.NodeMask = 1;
  bool Valid =
      check(Probe(Root, Core.pfnCalcPrivateRootSignatureSize,
                  Core.pfnCreateRootSignature, Core.pfnDestroyRootSignature,
                  D3D12DDI_HROOTSIGNATURE{}),
            "removed root creation preserves storage, registry and quota");
  D3D12DDIARG_CREATE_QUERY_HEAP_0001 Query{};
  Query.Type = D3D12DDI_QUERY_HEAP_TYPE_TIMESTAMP;
  Query.Count = Query.NodeMask = 1;
  Valid &= check(
      Probe(Query, Core.pfnCalcPrivateQueryHeapSize, Core.pfnCreateQueryHeap,
            Core.pfnDestroyQueryHeap, D3D12DDI_HQUERYHEAP{}),
      "removed query heap creation preserves storage, registry and quota");
  D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 Descriptor{};
  Descriptor.Type = D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  Descriptor.NumDescriptors = Descriptor.NodeMask = 1;
  Valid &= check(
      Probe(Descriptor, Core.pfnCalcPrivateDescriptorHeapSize,
            Core.pfnCreateDescriptorHeap, Core.pfnDestroyDescriptorHeap,
            D3D12DDI_HDESCRIPTORHEAP{}),
      "removed descriptor heap creation preserves storage, registry and quota");
  D3D12DDIARG_CREATE_COMMAND_POOL_0040 Pool{};
  Valid &= check(Probe(Pool, Core.pfnCalcPrivateCommandPoolSize,
                       Core.pfnCreateCommandPool, Core.pfnDestroyCommandPool,
                       D3D12DDI_HCOMMANDPOOL_0040{}),
                 "removed command pool creation preserves storage and quota");
  D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 Recorder{};
  Recorder.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_3D |
                        D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE |
                        D3D12DDI_COMMAND_QUEUE_FLAG_COPY;
  Valid &=
      check(Probe(Recorder, Core.pfnCalcPrivateCommandRecorderSize,
                  Core.pfnCreateCommandRecorder, Core.pfnDestroyCommandRecorder,
                  D3D12DDI_HCOMMANDRECORDER_0040{}),
            "removed command recorder creation preserves storage and quota");
  D3D12DDI_HRTTABLE Tables[4]{};
  Tables[D3D12DDI_COMMAND_LIST_TYPE_DIRECT].handle = &F.Errors;
  F.State.CommandListTables = Tables;
  F.Callbacks.pfnSetCommandListDDITableCb = setRangeListTable;
  F.Callbacks.pfnSetCommandListErrorCb = setRangeListError;
  D3D12DDIARG_CREATE_COMMAND_LIST_0040 List{};
  List.NodeMask = 1;
  List.QueueFlags = Recorder.QueueFlags;
  auto CreateList = [&](auto Device, const auto *Args, auto Handle) {
    return Core.pfnCreateCommandList(Device, Args, Handle, {&F.Errors});
  };
  Valid &= check(Probe(List, Core.pfnCalcPrivateCommandListSize, CreateList,
                       Core.pfnDestroyCommandList, D3D12DDI_HCOMMANDLIST{}),
                 "removed command list creation preserves storage and quota");
  return Valid;
}
#endif

template <typename Record>
bool withRecordingList(Fixture &F, Record RecordCommands) {
  D3D12DDI_DEVICE_FUNCS_CORE_0109 Core{};
  D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 Lists{};
  if (!check(
          feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_DEVICE_CORE,
                                              &Core, sizeof(Core), 0) == S_OK &&
              feme::probe::fillWarpPrototypeTable(
                  D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D, &Lists, sizeof(Lists),
                  0) == S_OK,
          "create native resource recording tables"))
    return false;
  D3D12DDI_HRTTABLE Tables[4]{};
  for (auto &Table : Tables)
    Table.handle = &F.Errors;
  F.State.CommandListTables = Tables;
  F.Callbacks.pfnSetCommandListDDITableCb = setRangeListTable;
  F.Callbacks.pfnSetCommandListErrorCb = setRangeListError;
  auto Storage = [](SIZE_T Size) {
    return std::vector<std::max_align_t>((Size + sizeof(std::max_align_t) - 1) /
                                         sizeof(std::max_align_t));
  };
  D3D12DDIARG_CREATE_COMMAND_POOL_0040 PoolArgs{};
  auto PoolStorage =
      Storage(Core.pfnCalcPrivateCommandPoolSize(F.Device, &PoolArgs));
  D3D12DDI_HCOMMANDPOOL_0040 Pool{PoolStorage.data()};
  bool PoolLive = Core.pfnCreateCommandPool(F.Device, &PoolArgs, Pool) == S_OK;
  D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 RecorderArgs{};
  RecorderArgs.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_3D |
                            D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE |
                            D3D12DDI_COMMAND_QUEUE_FLAG_COPY;
  auto RecorderStorage =
      Storage(Core.pfnCalcPrivateCommandRecorderSize(F.Device, &RecorderArgs));
  D3D12DDI_HCOMMANDRECORDER_0040 Recorder{RecorderStorage.data()};
  bool RecorderLive =
      PoolLive &&
      Core.pfnCreateCommandRecorder(F.Device, &RecorderArgs, Recorder) == S_OK;
  if (RecorderLive)
    Core.pfnCommandRecorderSetCommandPoolAsTarget(F.Device, Recorder, Pool);
  D3D12DDIARG_CREATE_COMMAND_LIST_0040 ListArgs{};
  ListArgs.NodeMask = 1;
  ListArgs.QueueFlags = RecorderArgs.QueueFlags;
  auto ListStorage =
      Storage(Core.pfnCalcPrivateCommandListSize(F.Device, &ListArgs));
  D3D12DDI_HCOMMANDLIST List{ListStorage.data()};
  bool ListLive =
      RecorderLive &&
      Core.pfnCreateCommandList(F.Device, &ListArgs, List, {&F.Errors}) == S_OK;
  bool Valid = check(PoolLive && RecorderLive && ListLive,
                     "create native resource recording objects");
  if (ListLive) {
    D3D12DDIARG_RESETCOMMANDLIST_0040 Reset{};
    Reset.hDrvCommandRecorder = Recorder;
    F.Errors.Result = S_OK;
    Lists.pfnResetCommandList(List, &Reset);
    Valid &=
        check(F.Errors.Result == S_OK, "reset native resource command list");
    if (Valid)
      Valid &= RecordCommands(Lists, List);
    Lists.pfnCloseCommandList(List);
    Core.pfnDestroyCommandList(F.Device, List);
  }
  if (RecorderLive)
    Core.pfnDestroyCommandRecorder(F.Device, Recorder);
  if (PoolLive)
    Core.pfnDestroyCommandPool(F.Device, Pool);
  F.State.CommandListTables = nullptr;
  F.Callbacks.pfnSetCommandListDDITableCb = nullptr;
  F.Callbacks.pfnSetCommandListErrorCb = nullptr;
  return Valid;
}

bool recordTextureBarrierRanges(Fixture &F, UINT Count,
                                const UINT64 (&Extents)[3]) {
  return withRecordingList(F, [&](const auto &Lists, auto List) {
    bool Valid = true;
    D3D12DDIARG_RESOURCE_BARRIER_0022 Barrier{};
    Barrier.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_0022_RANGED;
    Barrier.Flags = D3D12DDI_RESOURCE_BARRIER_FLAG_0022_ALIASING;
    Barrier.Ranged.hResource = F.Resource;
    for (UINT Index = 0; Index < Count; ++Index) {
      UINT64 Extent = Extents[Index % 3];
      Barrier.Ranged.Subresource = Index;
      Barrier.Ranged.Range = {Extent - 1, Extent};
      F.Errors.Result = S_OK;
      Lists.pfnResourceBarrier(List, 1, &Barrier);
      Valid &= check(F.Errors.Result == S_OK,
                     "record finite selected texture byte barrier");
      // Like stock WARP, ranges past the subresource extent are accepted.
      Barrier.Ranged.Range = {0, Extent + 1};
      Lists.pfnResourceBarrier(List, 1, &Barrier);
      Valid &= check(F.Errors.Result == S_OK,
                     "native texture barrier accepts a past-extent range");
    }
    Barrier = {};
    Barrier.Type = D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION;
    Barrier.Transition.hResource = F.Resource;
    Barrier.Transition.StateAfter = D3D12DDI_RESOURCE_STATE_COPY_DEST;
    for (auto Flags : {D3D12DDI_RESOURCE_BARRIER_FLAG_NONE,
                       D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY,
                       D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY}) {
      Barrier.Flags = Flags;
      F.Errors.Result = S_OK;
      Lists.pfnResourceBarrier(List, 1, &Barrier);
      Valid &= check(F.Errors.Result == S_OK,
                     "admit supported transition state masks");
    }
    Barrier.Flags = D3D12DDI_RESOURCE_BARRIER_FLAG_NONE;
    Barrier.Transition.StateBefore =
        D3D12DDI_RESOURCE_STATE_COPY_SOURCE |
        D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Barrier.Transition.StateAfter = D3D12DDI_RESOURCE_STATE_COMMON;
    F.Errors.Result = S_OK;
    Lists.pfnResourceBarrier(List, 1, &Barrier);
    Valid &= check(F.Errors.Result == S_OK,
                   "allow combined read-only transition states");
    Barrier.Transition.StateBefore = D3D12DDI_RESOURCE_STATE_COMMON;
    for (auto State : {D3D12DDI_RESOURCE_STATE_COPY_DEST |
                           D3D12DDI_RESOURCE_STATE_COPY_SOURCE,
                       D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS,
                       static_cast<D3D12DDI_RESOURCE_STATES>(0x00008000u)}) {
      Barrier.Transition.StateAfter = State;
      F.Errors.Result = S_OK;
      Lists.pfnResourceBarrier(List, 1, &Barrier);
      Valid &= check(F.Errors.Result == E_INVALIDARG,
                     "reject malformed or ineligible transition states");
      Barrier.Transition.StateBefore = State;
      Barrier.Transition.StateAfter = D3D12DDI_RESOURCE_STATE_COMMON;
      F.Errors.Result = S_OK;
      Lists.pfnResourceBarrier(List, 1, &Barrier);
      Valid &= check(F.Errors.Result == E_INVALIDARG,
                     "validate transition before states as well as after");
      Barrier.Transition.StateBefore = D3D12DDI_RESOURCE_STATE_COMMON;
    }
    Barrier.Transition.StateAfter = D3D12DDI_RESOURCE_STATE_DEPTH_WRITE;
    F.Errors.Result = S_OK;
    Lists.pfnResourceBarrier(List, 1, &Barrier);
    Valid &= check(F.Errors.Result == E_INVALIDARG,
                   "depth transition states require a depth-stencil resource");
    D3D12DDIARG_BUFFER_PLACEMENT Texture{};
    Texture.BaseAddress.UMD.hResource = F.Resource;
    F.Errors.Result = S_OK;
    Lists.pfnAtomicCopyBufferRegion(List, Texture, Texture, sizeof(UINT32));
    Valid &= check(F.Errors.Result == E_INVALIDARG,
                   "atomic primary copies require buffers, not textures");
    return Valid;
  });
}

bool atomicCopyBounds() {
  Fixture F, Foreign;
  F.ResourceArgs.Width = 64;
  if (!check(F.create() == S_OK && Foreign.create() == S_OK,
             "create atomic copy buffer bounds controls"))
    return false;
  bool Valid = withRecordingList(F, [&](const auto &Lists, auto List) {
    bool Valid = true;
    D3D12DDIARG_BUFFER_PLACEMENT Source{}, Destination{};
    Source.BaseAddress.UMD.hResource = F.Resource;
    Destination.BaseAddress.UMD.hResource = F.Resource;
    auto Expect = [&](UINT64 Bytes, HRESULT Expected, const char *Message) {
      F.Errors.Result = S_OK;
      Lists.pfnAtomicCopyBufferRegion(List, Destination, Source, Bytes);
      Valid &= check(F.Errors.Result == Expected, Message);
    };
    for (UINT64 Bytes : {UINT64{4}, UINT64{8}}) {
      Source.BaseAddress.UMD.Offset = 0;
      Destination.BaseAddress.UMD.Offset = F.ResourceArgs.Width - Bytes;
      Expect(Bytes, S_OK, "record naturally aligned last-byte atomic copy");
      ++Source.BaseAddress.UMD.Offset;
      Expect(Bytes, E_INVALIDARG, "reject unaligned atomic copy source");
      Source.BaseAddress.UMD.Offset = 0;
      ++Destination.BaseAddress.UMD.Offset;
      Expect(Bytes, E_INVALIDARG, "reject unaligned atomic copy destination");
      Destination.BaseAddress.UMD.Offset = F.ResourceArgs.Width;
      Expect(Bytes, E_INVALIDARG, "reject atomic copy into allocation padding");
    }
    Destination.BaseAddress.UMD.Offset = 16;
    for (UINT64 Bytes :
         {UINT64{0}, UINT64{1}, UINT64{16}, std::numeric_limits<UINT64>::max()})
      Expect(Bytes, E_INVALIDARG, "reject non-primary atomic copy sizes");
    Source.BaseAddress.UMD.Offset = std::numeric_limits<UINT64>::max();
    Expect(8, E_INVALIDARG, "reject overflowing atomic source offsets");
    Source.BaseAddress.UMD = {Foreign.Resource, 0};
    Expect(8, E_INVALIDARG, "reject foreign atomic source resource");
    Source.BaseAddress.UMD = {};
    Expect(8, E_INVALIDARG, "reject null atomic source resource");
    Source.BaseAddress.UMD = {F.Resource, 0};
    Destination.BaseAddress.UMD = {Foreign.Resource, 0};
    Expect(8, E_INVALIDARG, "reject foreign atomic destination resource");
    Destination.BaseAddress.UMD = {};
    Expect(8, E_INVALIDARG, "reject null atomic destination resource");
    return Valid;
  });
  F.destroy();
  Foreign.destroy();
  return Valid &&
         check(F.Errors.ValidCallbacks && Foreign.Errors.ValidCallbacks &&
                   !F.State.LiveResources && !F.State.LiveHeaps &&
                   !Foreign.State.LiveResources && !Foreign.State.LiveHeaps,
               "atomic copy bounds controls balance lifetimes");
}

bool textureBarrierRanges() {
  const struct {
    D3D12DDI_RESOURCE_TYPE Type;
    UINT Height, DepthOrLayers;
    UINT64 MipExtents[3];
  } Shapes[] = {{D3D12DDI_RT_TEXTURE1D, 1, 1, {32, 16, 16}},
                {D3D12DDI_RT_TEXTURE1D, 1, 3, {32, 16, 16}},
                {D3D12DDI_RT_TEXTURE2D, 4, 1, {128, 32, 16}},
                {D3D12DDI_RT_TEXTURE2D, 4, 3, {128, 32, 16}},
                {D3D12DDI_RT_TEXTURE3D, 4, 4, {512, 64, 8}}};
  bool Valid = true;
  for (const auto &Shape : Shapes) {
    Fixture F;
    F.HeapArgs.Flags = D3D12DDI_HEAP_FLAG_NON_RT_DS_TEXTURES;
    F.ResourceArgs.ResourceType = Shape.Type;
    F.ResourceArgs.Width = 8;
    F.ResourceArgs.Height = Shape.Height;
    F.ResourceArgs.DepthOrArraySize = Shape.DepthOrLayers;
    F.ResourceArgs.MipLevels = 3;
    F.ResourceArgs.Format = DXGI_FORMAT_R32_UINT;
    F.ResourceArgs.Layout = D3D12DDI_TL_ROW_MAJOR;
    F.Errors.ExpectedDimension = static_cast<D3D10DDIRESOURCE_TYPE>(Shape.Type);
    F.Errors.ExpectedHeight = Shape.Height;
    F.Errors.ExpectedDepth =
        Shape.Type == D3D12DDI_RT_TEXTURE3D ? Shape.DepthOrLayers : 1;
    F.Errors.ExpectedArraySize =
        Shape.Type == D3D12DDI_RT_TEXTURE3D ? 1 : Shape.DepthOrLayers;
    F.Errors.ExpectedMipLevels = 3;
    if (!check(F.create() == S_OK, "create linear mip/array/depth texture"))
      return false;
    UINT Count =
        Shape.Type == D3D12DDI_RT_TEXTURE3D ? 3 : 3 * Shape.DepthOrLayers;
    UINT64 TotalExtent = 0;
    for (UINT Index = 0; Index < Count; ++Index)
      TotalExtent += Shape.MipExtents[Index % 3];
    {
      feme::probe::WarpBufferAccess Access(&F.State);
      for (UINT Index = 0; Index < Count; ++Index) {
        UINT64 Extent = Shape.MipExtents[Index % 3];
        Valid &= check(
            Access.validateBarrierRange(F.Resource, Index, {0, Extent}) ==
                    S_OK &&
                Access.validateBarrierRange(F.Resource, Index,
                                            {Extent - 1, Extent}) == S_OK &&
                Access.validateBarrierRange(F.Resource, Index,
                                            {0, Extent + 1}) == S_OK &&
                Access.validateBarrierRange(
                    F.Resource, Index,
                    {0, std::numeric_limits<UINT64>::max()}) == S_OK,
            "texture barrier ranges retain selected mip/layer/depth extents");
      }
      for (auto Range : {D3D12DDI_RANGE{1, 1}, {2, 1}})
        Valid &= check(Access.validateBarrierRange(F.Resource, 0, Range) ==
                           E_INVALIDARG,
                       "texture barriers reject empty and reversed spans");
      Valid &= check(
          Access.validateBarrierRange(
              F.Resource, 0, {1, std::numeric_limits<UINT64>::max()}) == S_OK,
          "texture barriers accept overflowing spans like stock");
      Valid &= check(
          Access.validateBarrierRange(F.Resource, Count, {0, 1}) ==
                  E_INVALIDARG &&
              Access.validateBarrierRange(
                  F.Resource, Count, {0, std::numeric_limits<UINT64>::max()}) ==
                  E_INVALIDARG,
          "finite and full texture ranges reject invalid subresources");
      Valid &= check(Access.validateBarrierRange(
                         F.Resource, std::numeric_limits<UINT>::max(),
                         {0, TotalExtent}) == S_OK &&
                         Access.validateBarrierRange(
                             F.Resource, std::numeric_limits<UINT>::max(),
                             {0, TotalExtent + 1}) == S_OK,
                     "whole texture ranges accept spans past the extent");
      feme::probe::WarpDeviceState Foreign;
      feme::probe::WarpBufferAccess ForeignAccess(&Foreign);
      Valid &= check(ForeignAccess.validateBarrierRange(F.Resource, 0,
                                                        {0, 1}) == E_INVALIDARG,
                     "foreign owners cannot validate texture ranges");
    }
    Valid &= splitTransitions(F, Count);
    Valid &= recordTextureBarrierRanges(F, Count, Shape.MipExtents);
    F.destroy();
    {
      feme::probe::WarpBufferAccess Access(&F.State);
      Valid &= check(
          Access.validateBarrierRange(F.Resource, 0, {0, 1}) == E_INVALIDARG &&
              Access.validateBarrierRange(
                  F.Resource, 0, {0, std::numeric_limits<UINT64>::max()}) ==
                  E_INVALIDARG,
          "destroyed textures reject finite and full barrier ranges");
    }
    Valid &= check(F.Errors.ValidCallbacks && !F.State.LiveResources &&
                       !F.State.LiveHeaps && F.Errors.Deallocations == 1,
                   "texture range validation balances allocation lifetimes");
  }
  Fixture AdapterDependent;
  AdapterDependent.HeapArgs.Flags = D3D12DDI_HEAP_FLAG_NON_RT_DS_TEXTURES;
  AdapterDependent.ResourceArgs.ResourceType = D3D12DDI_RT_TEXTURE2D;
  AdapterDependent.ResourceArgs.Width = 8;
  AdapterDependent.ResourceArgs.Format = DXGI_FORMAT_R32_UINT;
  AdapterDependent.ResourceArgs.Layout = D3D12DDI_TL_UNDEFINED;
  AdapterDependent.Errors.ExpectedDimension = D3D10DDIRESOURCE_TEXTURE2D;
  if (!check(AdapterDependent.create() == S_OK,
             "create adapter-dependent texture range control"))
    return false;
  {
    feme::probe::WarpBufferAccess Access(&AdapterDependent.State);
    Valid &=
        check(Access.validateBarrierRange(AdapterDependent.Resource, 0,
                                          {0, 512}) == S_OK &&
                  Access.validateBarrierRange(
                      AdapterDependent.Resource, 0,
                      {0, std::numeric_limits<UINT64>::max()}) == S_OK,
              "adapter-dependent texture ranges fence the whole subresource");
  }
  AdapterDependent.destroy();
  Valid &= check(AdapterDependent.Errors.ValidCallbacks &&
                     !AdapterDependent.State.LiveResources &&
                     !AdapterDependent.State.LiveHeaps &&
                     AdapterDependent.Errors.Deallocations == 1,
                 "adapter-dependent texture control balances lifetimes");
  for (auto Format : {DXGI_FORMAT_NV12, DXGI_FORMAT_P010, DXGI_FORMAT_P016}) {
    Fixture F;
    F.HeapArgs.Flags = D3D12DDI_HEAP_FLAG_NON_RT_DS_TEXTURES;
    F.ResourceArgs.ResourceType = D3D12DDI_RT_TEXTURE2D;
    F.ResourceArgs.Width = 8;
    F.ResourceArgs.Height = 6;
    F.ResourceArgs.DepthOrArraySize = 2;
    F.ResourceArgs.Format = Format;
    F.ResourceArgs.Layout = D3D12DDI_TL_ROW_MAJOR;
    F.Errors.ExpectedDimension = D3D10DDIRESOURCE_TEXTURE2D;
    F.Errors.ExpectedHeight = 6;
    F.Errors.ExpectedArraySize = 2;
    if (!check(F.create() == S_OK, "create planar range fixture"))
      return false;
    {
      feme::probe::WarpBufferAccess Access(&F.State);
      // Luma and chroma share the array stride, but have 6 and 3 rows.
      const UINT64 RowBytes = Format == DXGI_FORMAT_NV12 ? 8 : 16;
      for (UINT Layer = 0; Layer < 2; ++Layer)
        for (auto [Index, End] : {std::pair{Layer, 6 * RowBytes},
                                  std::pair{Layer + 2, 3 * RowBytes}})
          Valid &=
              check(Access.validateBarrierRange(F.Resource, Index,
                                                {End - 1, End}) == S_OK &&
                        Access.validateBarrierRange(F.Resource, Index,
                                                    {End, End + 1}) == S_OK,
                    "selected planar barrier ranges fence the whole plane");
    }
    F.destroy();
    Valid &= check(F.Errors.ValidCallbacks && !F.State.LiveResources &&
                       !F.State.LiveHeaps && F.Errors.Deallocations == 1,
                   "planar range validation balances allocation lifetimes");
  }
  return Valid;
}
#endif
} // namespace

#ifdef FEME_WARP_HEAP_TEST_LIBRARY
bool testWarpTextureStateHistory() {
  Fixture F;
  F.HeapArgs.Flags = D3D12DDI_HEAP_FLAG_NON_RT_DS_TEXTURES;
  F.ResourceArgs.ResourceType = D3D12DDI_RT_TEXTURE2D;
  F.ResourceArgs.Width = F.ResourceArgs.Height = 4;
  F.ResourceArgs.DepthOrArraySize = F.ResourceArgs.MipLevels = 2;
  F.ResourceArgs.Format = DXGI_FORMAT_R32G32B32A32_UINT;
  F.ResourceArgs.Flags = D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE |
                         D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS;
  F.Errors.ExpectedDimension = D3D10DDIRESOURCE_TEXTURE2D;
  F.Errors.ExpectedHeight = 4;
  F.Errors.ExpectedArraySize = F.Errors.ExpectedMipLevels = 2;
  if (!check(F.create() == S_OK, "create texture state-history fixture"))
    return false;
  std::array<D3D12DDI_SUBRESOURCE_INFO, 4> Infos{};
  void *Data = nullptr;
  {
    feme::probe::WarpBufferAccess Access(&F.State);
    for (UINT I = 0; I < Infos.size(); ++I)
      if (Access.subresource(F.Resource, I, Infos[I]) != S_OK)
        return false;
  }
  constexpr auto Read = D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  constexpr auto Source = D3D12DDI_RESOURCE_STATE_COPY_SOURCE;
  constexpr auto Destination = D3D12DDI_RESOURCE_STATE_COPY_DEST;
  constexpr auto UAV = D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS;
  D3D12DDI_RESOURCE_TRANSITION_BARRIER_0003 Transition{};
  Transition.hResource = F.Resource;
  bool Valid = true;
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, false);
    feme::probe::WarpBufferAccess Access(&F.State, &Batch);
    Valid &= check(
        Access.resourceRange(F.Resource, Infos[0].Offset, sizeof(UINT), Data,
                             true, UAV) == E_INVALIDARG &&
            Access.resourceRange(F.Resource, Infos[0].Offset, sizeof(UINT),
                                 Data, true, Read) == S_OK &&
            Access.resourceRange(F.Resource, Infos[1].Offset, sizeof(UINT),
                                 Data, true, Read) == S_OK,
        "ordinary textures promote reads but not UAV writes");
    Valid &= check(
        Access.resourceRange(F.Resource, 0, 0, Data, true, Destination) ==
                S_OK &&
            Access.resourceRange(F.Resource, 0, Infos[3].Offset + sizeof(UINT),
                                 Data, true, Destination) == E_INVALIDARG &&
            !Data &&
            Access.resourceRange(F.Resource, Infos[3].Offset, sizeof(UINT),
                                 Data, true, Source) == S_OK,
        "whole-span access failures do not partially promote mips");
  }
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, false);
    feme::probe::WarpBufferAccess Access(&F.State, &Batch);
    Valid &=
        check(Access.resourceRange(F.Resource, Infos[0].Offset, sizeof(UINT),
                                   Data, true, Destination) == S_OK &&
                  Access.resourceRange(F.Resource, Infos[1].Offset,
                                       sizeof(UINT), Data, true, Read) == S_OK,
              "implicitly promoted texture reads decay at batch end");
    Transition.Subresource = 1;
    Transition.StateBefore = Read;
    Transition.StateAfter = Destination;
    Valid &= check(Access.executeTransition(Transition, 0) == S_OK,
                   "explicit texture transition clears implicit-read decay");
    Transition.Subresource = 3;
    Transition.StateBefore = Source;
    Transition.StateAfter = UAV;
    Valid &= check(Access.executeTransition(Transition, 0) == S_OK,
                   "common accepts promotable before state on a texture");
  }
  {
    feme::probe::WarpExecutionBatch Empty(&F.State, true);
  }
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, false);
    feme::probe::WarpBufferAccess Access(&F.State, &Batch);
    Valid &= check(
        Access.resourceRange(F.Resource, Infos[0].Offset, sizeof(UINT), Data,
                             true, Read) == E_INVALIDARG &&
            Access.resourceRange(F.Resource, Infos[1].Offset, sizeof(UINT),
                                 Data, true, Read) == E_INVALIDARG,
        "empty copy batches do not decay unrelated texture states");
    Transition.Subresource = std::numeric_limits<UINT>::max();
    Transition.StateBefore = Destination;
    Transition.StateAfter = Source;
    Valid &= check(
        Access.executeTransition(Transition, 0) == E_INVALIDARG &&
            Access.resourceRange(F.Resource, Infos[0].Offset, sizeof(UINT),
                                 Data, true, Destination) == S_OK &&
            Access.resourceRange(F.Resource, Infos[3].Offset, sizeof(UINT),
                                 Data, true, UAV) == S_OK,
        "whole-resource barrier failures preserve every mip state");
  }
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, true);
    feme::probe::WarpBufferAccess Access(&F.State, &Batch);
    Valid &=
        check(Access.resourceRange(F.Resource, Infos[0].Offset, sizeof(UINT),
                                   Data, true, Destination) == S_OK,
              "copy batch touches only its selected subresource");
  }
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, false);
    feme::probe::WarpBufferAccess Access(&F.State, &Batch);
    Valid &= check(
        Access.resourceRange(F.Resource, Infos[0].Offset, sizeof(UINT), Data,
                             true, Read) == S_OK &&
            Access.resourceRange(F.Resource, Infos[3].Offset, sizeof(UINT),
                                 Data, true, UAV) == S_OK &&
            Access.resourceRange(F.Resource, Infos[1].Offset, sizeof(UINT),
                                 Data, true, Read) == E_INVALIDARG,
        "copy decay affects only actually touched subresources");
  }
  F.destroy();
  F.ResourceArgs.Flags |= D3D12DDI_RESOURCE_FLAG_0003_SIMULTANEOUS_ACCESS;
  if (!check(F.create() == S_OK, "create simultaneous-access state fixture"))
    return false;
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, false);
    feme::probe::WarpBufferAccess Access(&F.State, &Batch);
    Valid &= check(Access.resourceRange(F.Resource, Infos[0].Offset,
                                        sizeof(UINT), Data, true, UAV) == S_OK,
                   "simultaneous-access textures promote UAV writes");
  }
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, false);
    feme::probe::WarpBufferAccess Access(&F.State, &Batch);
    Valid &= check(Access.resourceRange(F.Resource, Infos[0].Offset,
                                        sizeof(UINT), Data, true, Read) == S_OK,
                   "simultaneous-access textures decay after writes");
  }
  return Valid;
}

// Enhanced barriers map texture layouts onto the legacy state history and
// release buffer states, so lists may mix both barrier styles.
bool testWarpEnhancedBarrierHistory() {
  Fixture F;
  F.HeapArgs.Flags = D3D12DDI_HEAP_FLAG_NON_RT_DS_TEXTURES;
  F.ResourceArgs.ResourceType = D3D12DDI_RT_TEXTURE2D;
  F.ResourceArgs.Width = F.ResourceArgs.Height = 4;
  F.ResourceArgs.DepthOrArraySize = F.ResourceArgs.MipLevels = 2;
  F.ResourceArgs.Format = DXGI_FORMAT_R32G32B32A32_UINT;
  F.ResourceArgs.Flags = D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE |
                         D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS;
  F.Errors.ExpectedDimension = D3D10DDIRESOURCE_TEXTURE2D;
  F.Errors.ExpectedHeight = 4;
  F.Errors.ExpectedArraySize = F.Errors.ExpectedMipLevels = 2;
  if (!check(F.create() == S_OK, "create enhanced-barrier fixture"))
    return false;
  std::array<D3D12DDI_SUBRESOURCE_INFO, 4> Infos{};
  void *Data = nullptr;
  {
    feme::probe::WarpBufferAccess Access(&F.State);
    for (UINT I = 0; I < Infos.size(); ++I)
      if (Access.subresource(F.Resource, I, Infos[I]) != S_OK)
        return false;
  }
  constexpr auto Read = D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  constexpr auto Destination = D3D12DDI_RESOURCE_STATE_COPY_DEST;
  constexpr auto UAV = D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS;
  auto Access4 = [&](feme::probe::WarpBufferAccess &Access, UINT I,
                     D3D12DDI_RESOURCE_STATES Usage) {
    return Access.resourceRange(F.Resource, Infos[I].Offset, sizeof(UINT), Data,
                                true, Usage);
  };
  D3D12DDI_BARRIER_SUBRESOURCE_RANGE_0088 All{
      std::numeric_limits<UINT>::max(), 0, 0, 0, 0, 0};
  bool Valid = true;
  {
    feme::probe::WarpBufferAccess Access(&F.State);
    auto Bad = [&](D3D12DDI_BARRIER_SUBRESOURCE_RANGE_0088 Range,
                   D3D12DDI_BARRIER_LAYOUT After, HRESULT Expected) {
      return Access.executeEnhancedBarrier(F.Resource, &Range,
                                           D3D12DDI_BARRIER_LAYOUT_UNDEFINED,
                                           After) == Expected;
    };
    Valid &= check(
        Bad({4, 0, 0, 0, 0, 0}, D3D12DDI_BARRIER_LAYOUT_COMMON, E_INVALIDARG) &&
            Bad({1, 2, 0, 1, 0, 1}, D3D12DDI_BARRIER_LAYOUT_COMMON,
                E_INVALIDARG) &&
            Bad({0, 1, 1, 2, 0, 1}, D3D12DDI_BARRIER_LAYOUT_COMMON,
                E_INVALIDARG) &&
            Bad({0, 1, 0, 1, 1, 1}, D3D12DDI_BARRIER_LAYOUT_COMMON,
                E_INVALIDARG) &&
            Bad(All, D3D12DDI_BARRIER_LAYOUT_RENDER_TARGET, E_INVALIDARG) &&
            Bad(All, D3D12DDI_BARRIER_LAYOUT_VIDEO_DECODE_READ, E_NOTIMPL) &&
            Bad(All, static_cast<D3D12DDI_BARRIER_LAYOUT>(0x1000),
                E_INVALIDARG) &&
            Access.executeEnhancedBarrier(
                F.Resource, nullptr, D3D12DDI_BARRIER_LAYOUT_UNDEFINED,
                D3D12DDI_BARRIER_LAYOUT_UNDEFINED) == E_INVALIDARG &&
            Bad({0, 2, 0, 2, 0, 1}, D3D12DDI_BARRIER_LAYOUT_COPY_DEST, S_OK),
        "enhanced barriers validate layouts and subresource ranges");
  }
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, false);
    feme::probe::WarpBufferAccess Access(&F.State, &Batch);
    D3D12DDI_BARRIER_SUBRESOURCE_RANGE_0088 Mip1{1, 1, 1, 1, 0, 1};
    Valid &= check(
        Access.executeEnhancedBarrier(
            F.Resource, &All, D3D12DDI_BARRIER_LAYOUT_COMMON,
            D3D12DDI_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS) == S_OK &&
            Access.executeEnhancedBarrier(
                F.Resource, &Mip1, D3D12DDI_BARRIER_LAYOUT_UNORDERED_ACCESS,
                D3D12DDI_BARRIER_LAYOUT_COPY_DEST) == S_OK &&
            Access4(Access, 0, UAV) == S_OK &&
            Access4(Access, 3, UAV) == E_INVALIDARG &&
            Access4(Access, 3, Destination) == S_OK,
        "texture layouts select the legacy state of their subresources");
    D3D12DDI_BARRIER_SUBRESOURCE_RANGE_0088 Index2{2, 0, 0, 0, 0, 0};
    D3D12DDI_RESOURCE_TRANSITION_BARRIER_0003 Transition{};
    Transition.hResource = F.Resource;
    Transition.Subresource = 1;
    Transition.StateBefore = UAV;
    Transition.StateAfter = Read;
    Valid &=
        check(Access.executeEnhancedBarrier(
                  F.Resource, &Index2, D3D12DDI_BARRIER_LAYOUT_UNORDERED_ACCESS,
                  D3D12DDI_BARRIER_LAYOUT_SHADER_RESOURCE) == S_OK &&
                  Access4(Access, 2, Read) == S_OK &&
                  Access4(Access, 2, Destination) == S_OK &&
                  Access.executeTransition(Transition, 0) == S_OK &&
                  Access4(Access, 1, Read) == S_OK &&
                  Access4(Access, 1, UAV) == E_INVALIDARG,
              "read layouts accept any use and legacy barriers follow layouts");
    Valid &= check(Access.executeEnhancedBarrier(
                       F.Resource, &Mip1, D3D12DDI_BARRIER_LAYOUT_COPY_DEST,
                       D3D12DDI_BARRIER_LAYOUT_COMMON) == S_OK &&
                       Access4(Access, 3, Destination) == S_OK,
                   "common layouts accept copies");
  }
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, false);
    feme::probe::WarpBufferAccess Access(&F.State, &Batch);
    Valid &=
        check(Access4(Access, 3, D3D12DDI_RESOURCE_STATE_COPY_SOURCE) == S_OK &&
                  Access4(Access, 3, Read) == S_OK,
              "common layouts do not keep promotions across lists");
  }
  F.destroy();
  Fixture B;
  B.ResourceArgs.InitialResourceState = Destination;
  if (!check(B.create() == S_OK, "create enhanced buffer-barrier fixture"))
    return false;
  {
    feme::probe::WarpExecutionBatch Batch(&B.State, false);
    feme::probe::WarpBufferAccess Access(&B.State, &Batch);
    Valid &= check(Access.resourceRange(B.Resource, 0, sizeof(UINT), Data, true,
                                        Read) == E_INVALIDARG,
                   "legacy buffer states reject other uses");
    Access.executeGlobalBarrier();
    Valid &= check(Access.resourceRange(B.Resource, 0, sizeof(UINT), Data, true,
                                        Read) == S_OK,
                   "global barriers release buffer states");
  }
  {
    feme::probe::WarpExecutionBatch Batch(&B.State, false);
    feme::probe::WarpBufferAccess Access(&B.State, &Batch);
    D3D12DDI_RESOURCE_TRANSITION_BARRIER_0003 Transition{};
    Transition.hResource = B.Resource;
    Transition.Subresource = 0;
    Transition.StateBefore = D3D12DDI_RESOURCE_STATE_COPY_SOURCE;
    Transition.StateAfter = Destination;
    D3D12DDI_BARRIER_SUBRESOURCE_RANGE_0088 Range{};
    Valid &=
        check(Access.executeTransition(Transition, 0) == S_OK &&
                  Access.resourceRange(B.Resource, 0, sizeof(UINT), Data, true,
                                       Read) == E_INVALIDARG &&
                  Access.executeEnhancedBarrier(
                      B.Resource, &Range, D3D12DDI_BARRIER_LAYOUT_UNDEFINED,
                      D3D12DDI_BARRIER_LAYOUT_COMMON) == E_INVALIDARG &&
                  Access.executeEnhancedBarrier(
                      B.Resource, nullptr, D3D12DDI_BARRIER_LAYOUT_UNDEFINED,
                      D3D12DDI_BARRIER_LAYOUT_UNDEFINED) == S_OK &&
                  Access.resourceRange(B.Resource, 0, sizeof(UINT), Data, true,
                                       Read) == S_OK,
              "buffer barriers release the buffer's legacy state");
  }
  return Valid;
}

bool testWarpCompilerRuntimeOutputDDIs(const std::vector<std::uint32_t> &Tokens,
                                       feme::probe::WarpDeviceState &Owner,
                                       D3D12DDI_HRESOURCE Output,
                                       UINT InvalidClass, bool EmptySentinel,
                                       D3D12DDI_HRESOURCE BufferInput,
                                       D3D12DDI_HRESOURCE ImageInput,
                                       UINT BufferKind, bool Comparison,
                                       bool RuntimeExtents);

bool testWarpHeapRuntimeBindingOutput(const std::vector<std::uint32_t> &Tokens,
                                      UINT BufferKind, bool Comparison,
                                      bool RuntimeExtents) {
  bool Valid = true;
  bool Structured = BufferKind == 1;
  UINT Variants = 12;
  UINT WordStride = Structured ? 3 : 1;
  for (UINT Case = 0; Case != 2 * Variants; ++Case) {
    bool Inputs = Case >= Variants;
    UINT Variant = Case % Variants;
    if (Variant == 7 && !Structured)
      continue;
    if (Variant == 10 && BufferKind != 2)
      continue;
    // Variant 2 used to deny a shifted runtime sampler table reaching a never-
    // written slot; such slots now read as null descriptors.
    if (Variant == 2 || (!RuntimeExtents && Variant == 5))
      continue;
    UINT Class = Variant < 4     ? Variant
                 : Variant == 6  ? 5
                 : Variant == 7  ? 4
                 : Variant == 8  ? 6
                 : Variant == 9  ? 7
                 : Variant == 10 ? 8
                 : Variant == 11 ? 9
                                 : UINT_MAX;
    Fixture F;
    F.ResourceArgs.Width = 96;
    F.ResourceArgs.Flags = D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS;
    if (!check(F.create() == S_OK, "create unbounded binding output"))
      return false;
    auto *Words = static_cast<UINT *>(F.Errors.Memory);
    UINT Count = F.Errors.ExpectedSize / sizeof(UINT);
    std::fill_n(Words, Count, 0x5a5a5a5a);
    Fixture Buffer, Image;
    std::vector<unsigned char> BufferBefore, ImageBefore;
    if (Inputs) {
      Buffer.Errors.AllocationHandle = 43;
      Buffer.ResourceArgs.Width = 305 * WordStride * sizeof(UINT);
      Buffer.ResourceArgs.Flags = D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE;
      Image.Errors.AllocationHandle = 44;
      Image.HeapArgs.Flags = D3D12DDI_HEAP_FLAG_NON_RT_DS_TEXTURES;
      Image.ResourceArgs.ResourceType = D3D12DDI_RT_TEXTURE2D;
      Image.ResourceArgs.Width = Image.ResourceArgs.Height = 2;
      Image.ResourceArgs.MipLevels = 2;
      Image.ResourceArgs.Format = DXGI_FORMAT_R32_FLOAT;
      Image.ResourceArgs.Flags = D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE;
      Image.Errors.ExpectedDimension = D3D10DDIRESOURCE_TEXTURE2D;
      Image.Errors.ExpectedHeight = Image.Errors.ExpectedMipLevels = 2;
      if (!check(Buffer.create(&F.State) == S_OK &&
                     Image.create(&F.State) == S_OK,
                 "create owned runtime buffer/image inputs"))
        return false;
      std::memset(Buffer.Errors.Memory, 0x5a, Buffer.Errors.ExpectedSize);
      std::memset(Image.Errors.Memory, 0x5a, Image.Errors.ExpectedSize);
      auto *Raw = static_cast<UINT *>(Buffer.Errors.Memory);
      for (UINT I = 0; I != 301; ++I)
        Raw[(4 + I) * WordStride] = 1000 + I;
      feme::probe::WarpBufferAccess Access(&F.State);
      for (UINT Mip = 0; Mip != 2; ++Mip) {
        D3D12DDI_SUBRESOURCE_INFO Info{};
        if (!check(Access.subresource(Image.Resource, Mip, Info) == S_OK,
                   "prepare runtime image input layout"))
          return false;
        auto *Data = static_cast<unsigned char *>(Image.Errors.Memory);
        for (UINT Y = 0; Y != (Mip ? 1u : 2u); ++Y)
          for (UINT X = 0; X != (Mip ? 1u : 2u); ++X) {
            float Value = Mip ? 11.0f : 1.0f + 2.0f * (Y * 2 + X);
            std::memcpy(Data + Info.Offset + Y * Info.RowStride +
                            X * sizeof(float),
                        &Value, sizeof(Value));
          }
      }
      auto Snapshot = [](Fixture &Input) {
        auto *Data = static_cast<unsigned char *>(Input.Errors.Memory);
        return std::vector<unsigned char>(Data,
                                          Data + Input.Errors.ExpectedSize);
      };
      BufferBefore = Snapshot(Buffer);
      ImageBefore = Snapshot(Image);
    }
    Valid &= testWarpCompilerRuntimeOutputDDIs(
        Tokens, F.State, F.Resource, Class, Variant == 5,
        Inputs ? Buffer.Resource : D3D12DDI_HRESOURCE{},
        Inputs ? Image.Resource : D3D12DDI_HRESOURCE{}, BufferKind, Comparison,
        RuntimeExtents);
    UINT Completed = Class == UINT_MAX ? 5 : 0;
    for (UINT I = 0; I != Count; ++I) {
      UINT Expected = 0x5a5a5a5a;
      if (I >= 2 && I < 2 + Completed * 4) {
        UINT Lane = (I - 2) / 4;
        UINT Component = (I - 2) % 4;
        Expected = Component == 3   ? Lane
                   : Component == 2 ? Lane == 4 ? 299 : Lane * 86
                                    : 0;
        if (Inputs && Component == 0)
          Expected = 1000 + (Lane == 4 ? 299 : Lane * 86) +
                     (Structured ? 1 : 0) +
                     (!Lane && Variant != 5 && RuntimeExtents ? 1300 : 0);
        if (Inputs && Class == UINT_MAX && Component == 0 && Lane == 3)
          Expected = Structured ? 1018 : 1017;
        if (Inputs && Component == 1) {
          float Value = Lane == 4 ? 4.0f : Lane & 1 ? 11.0f : 7.0f;
          if (Class == UINT_MAX && Lane == 1)
            Value = 7.0f;
          if (Class == UINT_MAX && Lane == 2)
            Value = 4.0f;
          if (Comparison)
            Value = Class == UINT_MAX && Lane == 2 ? 0.0f : 1.0f;
          std::memcpy(&Expected, &Value, sizeof(Value));
        }
      }
      if (Words[I] != Expected) {
        std::fprintf(stderr,
                     "Runtime output case %u word %u: got 0x%08x, expected "
                     "0x%08x\n",
                     Case, I, Words[I], Expected);
        Valid = false;
        break;
      }
    }
    if (Inputs) {
      Valid &= check(std::memcmp(Buffer.Errors.Memory, BufferBefore.data(),
                                 BufferBefore.size()) == 0 &&
                         std::memcmp(Image.Errors.Memory, ImageBefore.data(),
                                     ImageBefore.size()) == 0,
                     "runtime input contents and allocation guards remain");
      Buffer.destroy();
      Image.destroy();
      for (auto *Input : {&Buffer, &Image})
        Valid &= check(
            Input->Errors.ValidCallbacks && Input->Errors.Allocations == 1 &&
                Input->Errors.Locks == 1 && Input->Errors.Unlocks == 1 &&
                Input->Errors.Deallocations == 1,
            "runtime input allocations have balanced lifetime");
    }
    F.destroy();
    Valid &= check(F.Errors.ValidCallbacks && F.Errors.Allocations == 1 &&
                       F.Errors.Locks == 1 && F.Errors.Unlocks == 1 &&
                       F.Errors.Deallocations == 1 && !F.State.LiveResources &&
                       !F.State.LiveHeaps,
                   "unbounded binding output, guards and balanced lifetime");
  }
  return Valid;
}

bool testWarpCompilerMeshNodeGraphDDIs(
    const std::vector<std::uint32_t> &Library,
    feme::probe::WarpDeviceState &Owner, D3D12DDI_HRESOURCE Target,
    D3D12DDI_HRESOURCE Palette, D3D12DDI_HRESOURCE Log,
    D3D12DDI_GPU_VIRTUAL_ADDRESS Backing, UINT64 BackingSize);

// Owns the resources of warp-compiler-mesh-node-graph.hlsl's work graph run
// through the DDIs: a 16x16 R32_UINT render target, the t0 palette, the u0
// log and the backing memory. It checks the log and every pixel against the
// rectangles the records describe, as the harness's mesh node test does.
bool testWarpHeapMeshNodeGraph(const std::vector<std::uint32_t> &Library) {
  Fixture BackingBuffer, LogBuffer, PaletteBuffer, Target;
  BackingBuffer.ResourceArgs.Width = 32768;
  BackingBuffer.ResourceArgs.Flags =
      D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS;
  if (!check(BackingBuffer.create() == S_OK, "create mesh node backing"))
    return false;
  auto &Owner = BackingBuffer.State;
  LogBuffer.Errors.AllocationHandle = 43;
  LogBuffer.ResourceArgs.Width = 48;
  LogBuffer.ResourceArgs.Flags = D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS;
  PaletteBuffer.Errors.AllocationHandle = 44;
  PaletteBuffer.ResourceArgs.Width = 80;
  PaletteBuffer.ResourceArgs.Flags =
      D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE;
  Target.Errors.AllocationHandle = 45;
  Target.HeapArgs.Flags = D3D12DDI_HEAP_FLAG_RT_DS_TEXTURES;
  Target.ResourceArgs.ResourceType = D3D12DDI_RT_TEXTURE2D;
  Target.ResourceArgs.Width = Target.ResourceArgs.Height = 16;
  Target.ResourceArgs.Format = DXGI_FORMAT_R32_UINT;
  Target.ResourceArgs.Layout = D3D12DDI_TL_UNDEFINED;
  Target.ResourceArgs.Flags = D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET;
  Target.Errors.ExpectedDimension = D3D10DDIRESOURCE_TEXTURE2D;
  Target.Errors.ExpectedHeight = 16;
  if (!check(LogBuffer.create(&Owner) == S_OK &&
                 PaletteBuffer.create(&Owner) == S_OK &&
                 Target.create(&Owner) == S_OK,
             "create mesh node log, palette and target"))
    return false;
  // The DDI test views both buffers from byte 16; the leading words are
  // sentinels the views must not reach.
  constexpr std::uint32_t Sentinel = 0x5E5E5E5Eu;
  auto *LogWords = static_cast<std::uint32_t *>(LogBuffer.Errors.Memory);
  std::fill_n(LogWords, 4, Sentinel);
  auto *Log = LogWords + 4;
  std::fill_n(Log, 8, 0);
  auto *PaletteWords =
      static_cast<std::uint32_t *>(PaletteBuffer.Errors.Memory);
  std::fill_n(PaletteWords, 4, Sentinel);
  auto *Palette = PaletteWords + 4;
  for (std::uint32_t I = 0; I < 16; ++I)
    Palette[I] = 0xC0DE0000u + I * 0x101u;
  D3D12DDI_SUBRESOURCE_INFO Info{};
  if (!check(feme::probe::WarpBufferAccess(&Owner).subresource(Target.Resource,
                                                               0, Info) == S_OK,
             "mesh node target layout"))
    return false;
  constexpr std::uint32_t Clear = 0xDEADBEEFu;
  auto Texel = [&](std::uint32_t X, std::uint32_t Y) -> std::uint32_t & {
    return reinterpret_cast<std::uint32_t *>(
        static_cast<unsigned char *>(Target.Errors.Memory) + Info.Offset +
        Y * Info.RowStride)[X];
  };
  for (std::uint32_t Y = 0; Y < 16; ++Y)
    for (std::uint32_t X = 0; X < 16; ++X)
      Texel(X, Y) = Clear;
  bool Valid = testWarpCompilerMeshNodeGraphDDIs(
      Library, Owner, Target.Resource, PaletteBuffer.Resource,
      LogBuffer.Resource,
      BackingBuffer.Table.pfnCheckResourceVirtualAddress(
          BackingBuffer.Device, BackingBuffer.Resource),
      BackingBuffer.ResourceArgs.Width);
  std::printf("ddi log %u %u %u %u %u\n", Log[0], Log[1], Log[2], Log[3],
              Log[4]);
  // Entry's records: grid 1 at (0, 0), grid 2 at (8, 0), grid 9 clamped to
  // 4 at (0, 4) and grid 0, dropped; each group draws 4x4 pixels 4 apart.
  // Tiles' records each launch two groups of their own size.
  struct Rect {
    std::uint32_t X, Y, Size, Color;
  };
  std::vector<Rect> Rects;
  const Rect Quads[] = {{0, 0, 1, 1}, {8, 0, 2, 2}, {0, 4, 4, 3}};
  const Rect Tiles[] = {{0, 10, 2, 5}, {8, 12, 3, 6}};
  for (const auto &R : Quads)
    for (std::uint32_t G = 0; G < R.Size; ++G)
      Rects.push_back({R.X + G * 4, R.Y, 4, R.Color});
  for (const auto &R : Tiles)
    for (std::uint32_t G = 0; G < 2; ++G)
      Rects.push_back({R.X + G * 4, R.Y, R.Size, R.Color});
  unsigned Covered = 0, Mismatches = 0;
  for (std::uint32_t Y = 0; Y < 16; ++Y)
    for (std::uint32_t X = 0; X < 16; ++X) {
      std::uint32_t Expected = Clear;
      for (const auto &R : Rects)
        if (X >= R.X && X < R.X + R.Size && Y >= R.Y && Y < R.Y + R.Size)
          Expected = 0xC0DE0000u + R.Color * 0x101u;
      Covered += Expected != Clear;
      if (Texel(X, Y) != Expected && Mismatches++ < 8)
        std::fprintf(stderr, "ddi pixel %u,%u = 0x%08x, expected 0x%08x\n", X,
                     Y, Texel(X, Y), Expected);
    }
  std::printf("ddi pixels %u mismatches %u\n", Covered, Mismatches);
  Valid &= !Mismatches && Log[0] == 4 && Log[1] == 0 && Log[2] == 10 &&
           Log[3] == 20 && Log[4] == 30 &&
           std::all_of(LogWords, LogWords + 4,
                       [&](std::uint32_t W) { return W == Sentinel; });
  for (auto *F : {&Target, &PaletteBuffer, &LogBuffer})
    F->destroy();
  BackingBuffer.destroy();
  for (auto *F : {&Target, &PaletteBuffer, &LogBuffer, &BackingBuffer})
    Valid &= check(F->Errors.ValidCallbacks && F->Errors.Allocations == 1 &&
                       F->Errors.Deallocations == 1,
                   "mesh node resources have balanced lifetime");
  return Valid && check(!Owner.LiveResources && !Owner.LiveHeaps,
                        "mesh node resources released");
}

#ifdef FEME_WARP_DDI_0122
bool testWarpCompilerLinearAlgebraConversionDDIs(
    feme::probe::WarpDeviceState &Owner,
    const D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115 *Descs,
    UINT Count);

// Runs five ConvertLinearAlgebraMatrix commands on a compute queue between
// two real buffers and checks every destination byte against hand-computed
// values. A 3x5 FP32 row-major source (24-byte stride) goes to FP16
// MUL_OPTIMAL, that result back to FP32 column-major (16-byte stride), the
// source to SINT8 row-major (round to nearest even, saturated), the source to
// E4M3 MUL_OPTIMAL (stored as FP16) and that to E4M3 row-major (saturated to
// 448). The second and fifth read what earlier commands wrote, so list order
// matters. Bytes no command writes keep their fill; the optimal layouts' row
// padding is not checked.
bool testWarpHeapLinearAlgebraConversion() {
  constexpr UINT Rows = 3, Columns = 5;
  Fixture Source, Destination;
  Source.ResourceArgs.Width = 256;
  Source.ResourceArgs.Flags = D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS;
  if (!check(Source.create() == S_OK, "create conversion source"))
    return false;
  auto &Owner = Source.State;
  Destination.Errors.AllocationHandle = 43;
  Destination.ResourceArgs.Width = 512;
  Destination.ResourceArgs.Flags = D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS;
  if (!check(Destination.create(&Owner) == S_OK,
             "create conversion destination"))
    return false;
  const float Values[Rows][Columns] = {
      {0.5f, -1.25f, 3.0f, 1024.0f, -300.0f},
      {2.5f, 3.5f, -2.5f, 300.0f, 0.0f},
      {127.0f, -128.0f, 448.0f, 0.125f, -0.0625f}};
  const std::uint16_t Half[Rows][Columns] = {
      {0x3800, 0xBD00, 0x4200, 0x6400, 0xDCB0},
      {0x4100, 0x4300, 0xC100, 0x5CB0, 0x0000},
      {0x57F0, 0xD800, 0x5F00, 0x3000, 0xAC00}};
  const std::int8_t Int8[Rows][Columns] = {
      {0, -1, 3, 127, -128}, {2, 4, -2, 127, 0}, {127, -128, 127, 0, 0}};
  const std::uint8_t E4M3[Rows][Columns] = {{0x30, 0xBA, 0x44, 0x7E, 0xF9},
                                            {0x42, 0x46, 0xC2, 0x79, 0x00},
                                            {0x70, 0xF0, 0x7E, 0x20, 0x98}};
  constexpr UINT SourceStride = 24, OptimalStride = 12, ColumnStride = 16,
                 Int8Stride = 8;
  constexpr UINT HalfAt = 0, FloatAt = 64, Int8At = 160, E4M3OptimalAt = 192,
                 E4M3At = 240;
  auto *In = static_cast<unsigned char *>(Source.Errors.Memory);
  auto *Out = static_cast<unsigned char *>(Destination.Errors.Memory);
  constexpr unsigned char Fill = 0xA5;
  std::memset(In, Fill, 256);
  std::memset(Out, Fill, 512);
  for (UINT R = 0; R < Rows; ++R)
    for (UINT C = 0; C < Columns; ++C)
      std::memcpy(In + R * SourceStride + C * 4, &Values[R][C], 4);

  auto Base = [](Fixture &F) {
    return F.Table.pfnCheckResourceVirtualAddress(F.Device, F.Resource);
  };
  const D3D12DDI_GPU_VIRTUAL_ADDRESS SourceVA = Base(Source),
                                     DestinationVA = Base(Destination);
  auto Conversion = [&](D3D12DDI_LINEAR_ALGEBRA_DATATYPE_0115 SourceType,
                        D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_0115 SourceLayout,
                        D3D12DDI_GPU_VIRTUAL_ADDRESS SourceAt, UINT SrcStride,
                        D3D12DDI_LINEAR_ALGEBRA_DATATYPE_0115 DestType,
                        D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_0115 DestLayout,
                        UINT DestAt, UINT DestStride) {
    D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115 Info{};
    Info.DestInfo.DestSize = 0;
    Info.DestInfo.DestLayout = DestLayout;
    Info.DestInfo.DestStride = DestStride;
    Info.DestInfo.NumRows = Rows;
    Info.DestInfo.NumColumns = Columns;
    Info.DestInfo.DestDataType = DestType;
    Info.SrcInfo.SrcSize = 0;
    Info.SrcInfo.SrcDataType = SourceType;
    Info.SrcInfo.SrcLayout = SourceLayout;
    Info.SrcInfo.SrcStride = SrcStride;
    Info.DataDesc.SrcVA = SourceAt;
    Info.DataDesc.DestVA = DestinationVA + DestAt;
    return Info;
  };
  constexpr auto F32 = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT32,
                 F16 = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT16,
                 S8 = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_SINT8,
                 F8 = D3D12DDI_LINEAR_ALGEBRA_DATATYPE_FLOAT8_E4M3FN;
  constexpr auto RowMajor = D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_ROW_MAJOR,
                 ColumnMajor =
                     D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_COLUMN_MAJOR,
                 Optimal = D3D12DDI_LINEAR_ALGEBRA_MATRIX_LAYOUT_MUL_OPTIMAL;
  const D3D12DDI_LINEAR_ALGEBRA_MATRIX_CONVERSION_INFO_0115 Descs[] = {
      Conversion(F32, RowMajor, SourceVA, SourceStride, F16, Optimal, HalfAt,
                 0),
      Conversion(F16, Optimal, DestinationVA + HalfAt, 0, F32, ColumnMajor,
                 FloatAt, ColumnStride),
      Conversion(F32, RowMajor, SourceVA, SourceStride, S8, RowMajor, Int8At,
                 Int8Stride),
      Conversion(F32, RowMajor, SourceVA, SourceStride, F8, Optimal,
                 E4M3OptimalAt, 0),
      Conversion(F8, Optimal, DestinationVA + E4M3OptimalAt, 0, F8, RowMajor,
                 E4M3At, Int8Stride)};
  bool Valid = testWarpCompilerLinearAlgebraConversionDDIs(
      Owner, Descs, UINT(std::size(Descs)));

  // The expected image: Fill except the components the commands write.
  std::vector<unsigned char> Expected(512, Fill);
  std::vector<bool> Padding(512, false);
  for (UINT At : {HalfAt, E4M3OptimalAt})
    for (UINT R = 0; R < Rows; ++R)
      for (UINT B = Columns * 2; B < OptimalStride; ++B)
        Padding[At + R * OptimalStride + B] = true;
  for (UINT R = 0; R < Rows; ++R)
    for (UINT C = 0; C < Columns; ++C) {
      std::memcpy(&Expected[HalfAt + R * OptimalStride + C * 2], &Half[R][C],
                  2);
      std::memcpy(&Expected[FloatAt + C * ColumnStride + R * 4], &Values[R][C],
                  4);
      std::memcpy(&Expected[Int8At + R * Int8Stride + C], &Int8[R][C], 1);
      // FP8 in an optimal layout is stored as FP16, without FP8 rounding.
      std::memcpy(&Expected[E4M3OptimalAt + R * OptimalStride + C * 2],
                  &Half[R][C], 2);
      Expected[E4M3At + R * Int8Stride + C] = E4M3[R][C];
    }
  unsigned Mismatches = 0, Checked = 0;
  for (UINT I = 0; I < 512; ++I) {
    if (Padding[I])
      continue;
    ++Checked;
    if (Out[I] != Expected[I] && Mismatches++ < 8)
      std::fprintf(stderr, "conversion byte %u = 0x%02x, expected 0x%02x\n", I,
                   Out[I], Expected[I]);
  }
  bool SourceKept = true;
  for (UINT R = 0; R < Rows; ++R)
    SourceKept &=
        std::memcmp(In + R * SourceStride, Values[R], 4 * Columns) == 0;
  std::printf("ddi conversion bytes %u mismatches %u source %s\n", Checked,
              Mismatches, SourceKept ? "kept" : "changed");
  Valid &= !Mismatches && SourceKept;
  Destination.destroy();
  Source.destroy();
  for (auto *F : {&Destination, &Source})
    Valid &= check(F->Errors.ValidCallbacks && F->Errors.Allocations == 1 &&
                       F->Errors.Deallocations == 1,
                   "conversion buffers have balanced lifetime");
  return Valid && check(!Owner.LiveResources && !Owner.LiveHeaps,
                        "conversion buffers released");
}
#else
bool testWarpHeapLinearAlgebraConversion() {
  std::fprintf(stderr, "linear algebra conversions need the preview DDI "
                       "headers\n");
  return false;
}
#endif

bool testWarpHeapPendingImageShaderAccess(void *Pipeline) {
  Fixture F;
  F.HeapArgs.Flags = D3D12DDI_HEAP_FLAG_NON_RT_DS_TEXTURES;
  F.ResourceArgs.ResourceType = D3D12DDI_RT_TEXTURE2D;
  F.ResourceArgs.Width = F.ResourceArgs.Height = 4;
  F.ResourceArgs.DepthOrArraySize = F.ResourceArgs.MipLevels = 2;
  F.ResourceArgs.Format = DXGI_FORMAT_R32G32B32A32_UINT;
  F.ResourceArgs.Flags = D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE;
  F.Errors.ExpectedDimension = D3D10DDIRESOURCE_TEXTURE2D;
  F.Errors.ExpectedHeight = 4;
  F.Errors.ExpectedArraySize = F.Errors.ExpectedMipLevels = 2;
  if (!check(F.create() == S_OK, "create pending shader image fixture"))
    return false;
  bool Valid = true;
  {
    feme::probe::WarpExecutionBatch Batch(&F.State, false);
    feme::probe::WarpBufferAccess Access(&F.State, &Batch);
    D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 View{};
    View.hDrvResource = F.Resource;
    View.Format = F.ResourceArgs.Format;
    View.ResourceDimension = D3D12DDI_RD_TEXTURE2D;
    View.Shader4ComponentMapping = FeMeWarpDefaultComponentMapping;
    View.Tex2D.MostDetailedMip = 1;
    View.Tex2D.MipLevels = 1;
    View.Tex2D.ArraySize = 2;
    std::array<FeMeWarpImageBinding, 2> Images{};
    std::array<FeMeWarpImageMipLayout, FeMeWarpMaxImageMipLevels> Layouts{};
    if (!check(Access.imageView(View, Images[0], Layouts) == S_OK,
               "prepare selected owned shader mip"))
      return false;
    Images[0].Space = 7;
    Images[0].Register = 3;
    Images[1] = Images[0];
    Images[1].Register = 9;
    auto *Data = static_cast<unsigned char *>(Images[0].Data);
    std::memset(Data, 0x5a, static_cast<SIZE_T>(Images[0].SizeInBytes));
    for (UINT X = 0; X < 2; ++X) {
      UINT Values[] = {100 + X, 200 + X, 300 + X, 400 + X};
      std::memcpy(Data + Layouts[0].Offset + Layouts[0].SlicePitch +
                      X * sizeof(Values),
                  Values, sizeof(Values));
    }
    std::vector<unsigned char> Before(Data, Data + Images[0].SizeInBytes);
    struct Context {
      feme::probe::WarpBufferAccess *Access;
      D3D12DDI_HRESOURCE Resource;
      std::array<std::atomic<unsigned>, 2> Calls{};
      static std::int32_t validate(void *Opaque, std::uint32_t Index,
                                   std::uint64_t Offset, std::uint64_t Size,
                                   std::uint32_t Flags) {
        auto &State = *static_cast<Context *>(Opaque);
        if (Index >= State.Calls.size() || Flags)
          return E_INVALIDARG;
        ++State.Calls[Index];
        if (Index)
          return E_ACCESSDENIED;
        void *Data = nullptr;
        return State.Access->resourceRange(
            State.Resource, Offset, Size, Data, true,
            D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      }
    } Guard{&Access, F.Resource};
    std::array<UINT, 32> Output{};
    FeMeWarpBufferBinding Buffer;
    Buffer.Data = Output.data();
    Buffer.SizeInBytes = 24 * sizeof(UINT);
    FeMeWarpDispatchDesc Dispatch;
    Dispatch.BufferCount = 1;
    Dispatch.Buffers = &Buffer;
    Dispatch.ImageCount = Images.size();
    Dispatch.Images = Images.data();
    Dispatch.ValidateImageAccess = Context::validate;
    Dispatch.ImageAccessContext = &Guard;
    auto Run = [&] {
      Output.fill(0x5a5a5a5a);
      Guard.Calls[0] = Guard.Calls[1] = 0;
      bool Good = FeMeWarpDispatchCompute(Pipeline, &Dispatch) == S_OK &&
                  Guard.Calls[0] == 2 && Guard.Calls[1] == 0;
      for (UINT I = 0; I < 20; ++I)
        Good &= Output[I] == (I < 8 ? 100 * (I % 4 + 1) + I / 4 : 0);
      Good &= Output[20] == 2 && Output[21] == 2 && Output[22] == 2 &&
              Output[23] == 1;
      for (UINT I = 24; I < Output.size(); ++I)
        Good &= Output[I] == 0x5a5a5a5a;
      return Good && std::memcmp(Data, Before.data(), Before.size()) == 0;
    };
    D3D12DDI_RESOURCE_TRANSITION_BARRIER_0003 Transition{};
    Transition.hResource = F.Resource;
    Transition.Subresource = 2;
    Transition.StateAfter = D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Valid &= check(Access.executeTransition(
                       Transition, D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) ==
                           S_OK &&
                       Run(),
                   "pending independent mip permits actual selected-mip reads");
    Transition.Subresource = 3;
    Transition.StateBefore = D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Transition.StateAfter = D3D12DDI_RESOURCE_STATE_COMMON;
    Valid &= check(
        Access.executeTransition(
            Transition, D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) == S_OK &&
            FeMeWarpDispatchCompute(Pipeline, &Dispatch) == E_INVALIDARG &&
            std::memcmp(Data, Before.data(), Before.size()) == 0,
        "pending selected shader mip rejects actual texel reads");
    auto PreviousCalls = Guard.Calls[0].load();
    Dispatch.GroupCount[0] = 0;
    Valid &= check(FeMeWarpDispatchCompute(Pipeline, &Dispatch) == S_OK &&
                       Guard.Calls[0] == PreviousCalls && Guard.Calls[1] == 0,
                   "empty dispatch and dormant metadata do not consume images");
    Dispatch.GroupCount[0] = 1;
    Valid &= check(
        Access.executeTransition(
            Transition, D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) == S_OK &&
            Run(),
        "matching image split end restores guarded reads and padding");
    Transition.Subresource = 2;
    Transition.StateBefore = D3D12DDI_RESOURCE_STATE_COMMON;
    Transition.StateAfter = D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Valid &=
        check(Access.executeTransition(
                  Transition, D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) == S_OK,
              "complete independent shader mip split");
  }
  F.destroy();
  return Valid && F.Errors.ValidCallbacks && !F.State.LiveResources &&
         !F.State.LiveHeaps;
}

bool testWarpHeapPendingShaderAccess(void *Pipeline) {
  Fixture F;
  F.ResourceArgs.Flags = D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS;
  if (!check(F.create() == S_OK, "create pending shader buffer fixture"))
    return false;
  bool Valid = true;
  {
    feme::probe::WarpBufferAccess Access(&F.State);
    void *Data = nullptr;
    if (Access.range(F.Resource, 0, F.ResourceArgs.Width, Data, true) != S_OK)
      return false;
    std::memset(Data, 0x5a, static_cast<SIZE_T>(F.ResourceArgs.Width));
    auto *Words = static_cast<UINT *>(Data);
    for (UINT I = 0; I < 180; ++I)
      Words[I] = I;
    std::vector<unsigned char> Before(static_cast<unsigned char *>(Data),
                                      static_cast<unsigned char *>(Data) +
                                          F.ResourceArgs.Width);
    struct Context {
      feme::probe::WarpBufferAccess *Access;
      D3D12DDI_HRESOURCE Resource;
      static std::int32_t validate(void *Opaque, std::uint32_t Index,
                                   std::uint64_t Offset, std::uint64_t Size,
                                   std::uint32_t Flags) {
        auto &State = *static_cast<Context *>(Opaque);
        if (Index || Flags)
          return E_INVALIDARG;
        void *Data = nullptr;
        return State.Access->range(State.Resource, Offset, Size, Data, true,
                                   true);
      }
    } Guard{&Access, F.Resource};
    FeMeWarpBufferBinding Buffer;
    Buffer.Data = Data;
    Buffer.SizeInBytes = 180 * sizeof(UINT);
    FeMeWarpDispatchDesc Dispatch;
    Dispatch.GroupCount[0] = 3;
    Dispatch.GroupCount[1] = 2;
    Dispatch.BufferCount = 1;
    Dispatch.Buffers = &Buffer;
    Dispatch.ValidateBufferAccess = Context::validate;
    Dispatch.BufferAccessContext = &Guard;
    D3D12DDI_RESOURCE_TRANSITION_BARRIER_0003 Transition{};
    Transition.hResource = F.Resource;
    Transition.StateAfter = D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS;
    Valid &= check(
        Access.executeTransition(
            Transition, D3D12DDI_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) == S_OK &&
            FeMeWarpDispatchCompute(Pipeline, &Dispatch) == E_INVALIDARG &&
            std::memcmp(Data, Before.data(), Before.size()) == 0,
        "executed pending shader buffer access fails without touching data");
    Dispatch.GroupCount[0] = 0;
    Valid &= check(FeMeWarpDispatchCompute(Pipeline, &Dispatch) == S_OK,
                   "empty dispatch does not read pending shader buffers");
    Dispatch.GroupCount[0] = 3;
    Valid &= check(Access.executeTransition(
                       Transition, D3D12DDI_RESOURCE_BARRIER_FLAG_END_ONLY) ==
                           S_OK &&
                       FeMeWarpDispatchCompute(Pipeline, &Dispatch) == S_OK,
                   "matching split end restores executed shader buffer access");
    for (UINT I = 0; I < 180; ++I) {
      UINT X = I % 15, Y = I / 15 % 6, Z = I / 90;
      UINT Peer = (X % 5 + 5 * (Y % 3 + 3 * Z) + 1) % 30;
      UINT PeerIndex = X / 5 * 5 + Peer % 5 +
                       15 * (Y / 3 * 3 + Peer / 5 % 3 + 6 * (Peer / 15));
      Valid &= check(Words[I] == I + PeerIndex + 23,
                     "restored shader buffer preserves the independent oracle");
    }
    Valid &= check(
        std::memcmp(static_cast<unsigned char *>(Data) + Buffer.SizeInBytes,
                    Before.data() + Buffer.SizeInBytes,
                    Before.size() - Buffer.SizeInBytes) == 0,
        "shader buffer guards preserve every trailing storage byte");
  }
  F.destroy();
  return Valid && F.Errors.ValidCallbacks && !F.State.LiveResources &&
         !F.State.LiveHeaps;
}

bool sharedTextureImport(D3D10DDIRESOURCE_TYPE Dimension,
                         bool Compressed = false) {
  Fixture F;
  auto &Errors = F.Errors;
  F.RuntimeResource.handle = &Errors;
  Errors.Resource = F.RuntimeResource.handle;
  feme::probe::WarpKmdAllocationInfo Info{};
  Info.ResourceDimension = Dimension;
  Info.Width = Compressed ? 8 : 7;
  Info.Height = Dimension == D3D10DDIRESOURCE_TEXTURE1D ? 1
                : Compressed                            ? 8
                                                        : 5;
  Info.Depth = Info.ArraySize = Info.MipLevels = Info.SampleDesc.Count = 1;
  Info.Format = Compressed ? DXGI_FORMAT_BC1_UNORM : DXGI_FORMAT_R32_UINT;
  Info.Pitch = Compressed ? 16 : 512;
  Info.TotalSize = Errors.ExpectedSize;
  Info.BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE;
  if (Compressed)
    Info.BindFlags |= D3D11_DDI_BIND_UNORDERED_ACCESS;
  Info.Flags = feme::probe::WarpAllocationFlagInAperture |
               feme::probe::WarpAllocationFlagShared;
  D3DDDI_OPENALLOCATIONINFO Allocation{};
  Allocation.hAllocation = Errors.AllocationHandle;
  Allocation.pPrivateDriverData = &Info;
  Allocation.PrivateDriverDataSize = sizeof(Info);
  D3D12DDIARG_OPENHEAP_0003 Args{};
  Args.NumAllocations = 1;
  Args.pOpenAllocationInfo = &Allocation;
  auto Open = [&] {
    HRESULT Result = F.Table.pfnOpenHeapAndResource(
        F.Device, &Args, F.Heap, F.RuntimeResource, {}, F.Resource);
    F.Created |= Result == S_OK;
    return Result;
  };
  bool Valid = true;
  for (UINT Pitch : {Compressed ? 7u : 27u, Compressed ? 17u : 29u,
                     std::numeric_limits<UINT>::max() - 3}) {
    Info.Pitch = Pitch;
    auto Sizes =
        F.Table.pfnCalcPrivateOpenedHeapAndResourceSizes(F.Device, &Args, {});
    Valid &= check(!Sizes.Heap && !Sizes.Resource && Open() == E_INVALIDARG &&
                       !Errors.Locks && !Errors.Deallocations,
                   "invalid imported texture pitches never acquire storage");
  }
  Info.Pitch = Compressed ? 16 : 512;
  if (Compressed) {
    Args.InitialResourceState = D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS;
    Valid &= check(Open() == E_INVALIDARG && !Errors.Locks,
                   "compressed imports cannot acquire unordered-access state");
    Args.InitialResourceState = D3D12DDI_RESOURCE_STATE_COMMON;
  }
  Errors.Memory = VirtualAlloc(nullptr, Info.TotalSize,
                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (!check(Errors.Memory, "provide original shared texture storage"))
    return false;
  std::memset(Errors.Memory, 0x5a, Info.TotalSize);
  if (!check(Open() == S_OK, "import padded single-mip texture")) {
    VirtualFree(Errors.Memory, 0, MEM_RELEASE);
    return false;
  }
  {
    feme::probe::WarpBufferAccess Access(&F.State);
    D3D12DDI_SUBRESOURCE_INFO Layout{};
    void *Data = nullptr;
    Valid &=
        check(Access.subresource(F.Resource, 0, Layout) == S_OK &&
                  !Layout.Offset && Layout.RowStride == Info.Pitch &&
                  Layout.DepthStride ==
                      UINT64(Info.Pitch) *
                          (Compressed ? Info.Height / 4 : Info.Height) &&
                  Access.resourceRange(F.Resource, 0, Layout.DepthStride,
                                       Data) == S_OK &&
                  Data == Errors.Memory &&
                  static_cast<unsigned char *>(Data)[Layout.DepthStride - 1] ==
                      0x5a &&
                  Access.resourceRange(F.Resource, Layout.DepthStride, 1,
                                       Data) == E_INVALIDARG &&
                  Access.range(F.Resource, 0, 4, Data) == E_INVALIDARG,
              "import preserves original pitch, data and texture-only bounds");
    if (Compressed) {
      D3D12DDI_RESOURCE_TRANSITION_BARRIER_0003 Transition{};
      Transition.hResource = F.Resource;
      Transition.Subresource = 0;
      Transition.StateBefore = D3D12DDI_RESOURCE_STATE_COMMON;
      Transition.StateAfter = D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS;
      Valid &= check(
          Access.validateTransition(Transition) == E_INVALIDARG,
          "compressed allocation permissions do not enable UAV transitions");
    }
  }
  F.destroy();
  return Valid &&
         check(!Errors.Allocations && Errors.Locks == 1 &&
                   Errors.Unlocks == 1 && Errors.Deallocations == 1 &&
                   Errors.ValidCallbacks && !F.State.LiveResources &&
                   !F.State.LiveHeaps,
               "shared texture import balances the original allocation");
}

enum class SharedTextureLayoutKind {
  Versioned,
  Legacy,
  LegacyPackedRows,
  Canonical
};

bool checkSharedTextureDebugSpan(Fixture &F, UINT64 AllocationSize) {
  D3D12DDI_HANDLE_AND_TYPE Object{};
  Object.Type = D3D12DDI_HT_HEAP;
  Object.Handle = F.Heap.pDrvPrivate;
  UINT VAInfos = 0, KMTInfos = 1;
  D3D12DDI_DEBUG_KMT_ALLOCATION_INFO_0014 KMT{};
  F.Table.pfnGetDebugAllocationInfo(F.Device, Object, &VAInfos, nullptr,
                                    &KMTInfos, &KMT);
  return check(!VAInfos && KMTInfos == 1 &&
                   KMT.hAllocation == F.Errors.AllocationHandle &&
                   !KMT.Offset && KMT.Size == AllocationSize,
               "shared texture debug span matches the KMD allocation");
}

bool sharedTextureLayoutImport(
    D3D10DDIRESOURCE_TYPE Dimension, DXGI_FORMAT Format = DXGI_FORMAT_R32_UINT,
    bool Array = true,
    SharedTextureLayoutKind Kind = SharedTextureLayoutKind::Versioned,
    UINT PlanarWidth = 8, UINT PlanarHeight = 6) {
  bool Planar = Format == DXGI_FORMAT_NV12 || Format == DXGI_FORMAT_P010 ||
                Format == DXGI_FORMAT_P016;
  UINT Block = feme::probe::warpTextureBlockExtent(Format);
  Fixture Producer;
  Producer.HeapArgs.CPUPageProperty = D3D12DDI_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
  Producer.HeapArgs.Flags = D3D12DDI_HEAP_FLAG_NON_RT_DS_TEXTURES;
  auto &Desc = Producer.ResourceArgs;
  Desc.ResourceType = static_cast<D3D12DDI_RESOURCE_TYPE>(Dimension);
  Desc.Width = Planar ? PlanarWidth : Block > 1 ? 12 : 7;
  Desc.Height = Dimension == D3D10DDIRESOURCE_TEXTURE1D ? 1
                : Planar                                ? PlanarHeight
                : Block > 1                             ? 8
                                                        : 5;
  Desc.DepthOrArraySize = Dimension == D3D10DDIRESOURCE_TEXTURE3D ? 4
                          : Array                                 ? 2
                                                                  : 1;
  Desc.MipLevels = Planar ? 1 : 2;
  Desc.Format = Format;
  Desc.Flags = D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE;
  Producer.Errors.ExpectedDimension = Dimension;
  Producer.Errors.ExpectedHeight = Desc.Height;
  Producer.Errors.ExpectedDepth =
      Dimension == D3D10DDIRESOURCE_TEXTURE3D ? 4 : 1;
  Producer.Errors.ExpectedArraySize =
      Dimension == D3D10DDIRESOURCE_TEXTURE3D ? 1 : Desc.DepthOrArraySize;
  Producer.Errors.ExpectedMipLevels = Desc.MipLevels;
  if (!check(Producer.create() == S_OK, "create versioned layout producer"))
    return false;
  auto Info = Producer.Errors.AllocatedInfo;
  bool Valid = checkSharedTextureDebugSpan(Producer, Info.TotalSize);
  std::vector<unsigned char> Bytes(Info.TotalSize);
  std::memset(Producer.Errors.Memory, 0x5a, Producer.Errors.ExpectedSize);
  std::memcpy(Bytes.data(), Producer.Errors.Memory, Bytes.size());
  feme::probe::WarpSharedTextureLayout Original{};
  std::memcpy(&Original, Bytes.data() + Producer.Errors.ExpectedSize,
              sizeof(Original));
  Producer.destroy();
  // Formats with no typed-UAV member in their cast family; sRGB imports keep
  // the allocation's UAV permission like stock.
  bool SampledOnly = Planar || Block > 1;
  if (SampledOnly)
    Info.BindFlags |= D3D11_DDI_BIND_UNORDERED_ACCESS;
  if (Kind == SharedTextureLayoutKind::Legacy ||
      Kind == SharedTextureLayoutKind::LegacyPackedRows) {
    UINT64 End = 0;
    for (UINT I = 0; I < Original.LayoutCount; ++I) {
      auto &Mip = Original.Mips[I];
      Mip.Offset = End;
      if (Planar)
        Mip.RowPitch = (Mip.RowPitch + 255) & ~UINT64(255);
      if (Kind == SharedTextureLayoutKind::LegacyPackedRows)
        Mip.RowPitch =
            ((std::max(UINT64(1), Desc.Width >> I) + Block - 1) / Block) *
            feme::probe::warpTextureElementSize(Format);
      Mip.SlicePitch =
          (Mip.RowPitch *
               ((std::max(1u, Desc.Height >> I) + Block - 1) / Block) +
           511) &
          ~UINT64(511);
      UINT Slices = Dimension == D3D10DDIRESOURCE_TEXTURE3D
                        ? std::max(1u, UINT(Desc.DepthOrArraySize) >> I)
                        : Desc.DepthOrArraySize;
      End += Mip.SlicePitch * Slices;
    }
    Original.DataSize = End;
    Info.Pitch = static_cast<UINT>(Original.Mips[0].RowPitch);
    std::memcpy(Bytes.data() + Producer.Errors.ExpectedSize, &Original,
                sizeof(Original));
  } else if (Kind == SharedTextureLayoutKind::Canonical) {
    Info.TotalSize -= 65536;
    if (Planar)
      Info.Height += Info.Height / 2;
    Bytes.resize(Info.TotalSize);
  }

  Fixture F;
  auto &Errors = F.Errors;
  F.RuntimeResource.handle = &Errors;
  Errors.Resource = F.RuntimeResource.handle;
  Errors.Memory = VirtualAlloc(nullptr, Info.TotalSize,
                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (!check(Errors.Memory, "provide original versioned layout storage"))
    return false;
  std::memcpy(Errors.Memory, Bytes.data(), Bytes.size());
  D3DDDI_OPENALLOCATIONINFO Allocation{};
  Allocation.hAllocation = Errors.AllocationHandle;
  Allocation.pPrivateDriverData = &Info;
  Allocation.PrivateDriverDataSize = sizeof(Info);
  D3D12DDIARG_OPENHEAP_0003 Args{};
  Args.NumAllocations = 1;
  Args.pOpenAllocationInfo = &Allocation;
  auto Open = [&] {
    HRESULT Result = F.Table.pfnOpenHeapAndResource(
        F.Device, &Args, F.Heap, F.RuntimeResource, {}, F.Resource);
    F.Created |= Result == S_OK;
    return Result;
  };
  const UINT32 ArraySize = Info.ArraySize;
  Info.ArraySize = 65537;
  Valid &= check(Open() == E_INVALIDARG && !Errors.Locks,
                 "oversized imported dimensions never narrow into range");
  Info.ArraySize = ArraySize;
  if (Kind == SharedTextureLayoutKind::Canonical) {
    const UINT32 Pitch = Info.Pitch;
    for (UINT Fault = 0; Fault < 2; ++Fault) {
      if (!Fault)
        Info.Pitch += 4;
      else
        Info.Format = Planar ? DXGI_FORMAT_BC1_UNORM : DXGI_FORMAT_NV12;
      auto Sizes =
          F.Table.pfnCalcPrivateOpenedHeapAndResourceSizes(F.Device, &Args, {});
      Valid &= check(!Sizes.Heap && !Sizes.Resource && Open() == E_INVALIDARG &&
                         !Errors.Locks,
                     "canonical imports require a verified format and pitch");
      Info.Pitch = Pitch;
      Info.Format = Format;
    }
  }
  Info.TotalSize += 65536;
  Valid &=
      check(Open() == E_INVALIDARG && Errors.Locks == Errors.Unlocks &&
                !Errors.Deallocations,
            "truncated mapped allocation is rejected before metadata reads");
  Info.TotalSize -= 65536;
  for (UINT Fault = 0;
       Fault < (Kind == SharedTextureLayoutKind::Canonical ? 0u : 13u);
       ++Fault) {
    auto Layout = Original;
    switch (Fault) {
    case 0:
      ++Layout.Magic;
      break;
    case 1:
      ++Layout.Version;
      break;
    case 2:
      --Layout.Size;
      break;
    case 3:
      --Layout.PayloadSize;
      break;
    case 4:
      Layout.DataSize = Info.TotalSize;
      break;
    case 5:
      ++Layout.Width;
      break;
    case 6:
      Layout.LayoutCount = 17;
      break;
    case 7:
      Layout.Mips[0].Offset = UINT64_MAX;
      break;
    case 8:
      Layout.Mips[1].RowPitch = UINT64_MAX;
      break;
    case 9:
      Layout.Mips[0].SlicePitch = 0;
      break;
    case 10:
      Layout.Mips[1].Offset = 0;
      break;
    case 11:
      Layout.Flags |= D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS;
      break;
    case 12:
      ++Layout.Mips[0].SampleStride;
      break;
    }
    std::memcpy(static_cast<unsigned char *>(Errors.Memory) +
                    Producer.Errors.ExpectedSize,
                &Layout, sizeof(Layout));
    Valid &=
        check(Open() == E_INVALIDARG && Errors.Locks == Errors.Unlocks &&
                  !Errors.Deallocations && !F.State.LiveResources &&
                  !F.State.LiveHeaps,
              "malformed layout releases mapping without taking ownership");
  }
  std::memcpy(Errors.Memory, Bytes.data(), Bytes.size());
  if (SampledOnly) {
    Args.InitialResourceState = D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS;
    auto Sizes =
        F.Table.pfnCalcPrivateOpenedHeapAndResourceSizes(F.Device, &Args, {});
    Valid &= check(!Sizes.Heap && !Sizes.Resource && Open() == E_INVALIDARG &&
                       Errors.Locks == Errors.Unlocks,
                   "allocation UAV permission does not admit a sampled-only "
                   "initial UAV state");
    Args.InitialResourceState = D3D12DDI_RESOURCE_STATE_COMMON;
  }
  auto Sizes =
      F.Table.pfnCalcPrivateOpenedHeapAndResourceSizes(F.Device, &Args, {});
  Valid &= check(Sizes.Heap && Sizes.Resource,
                 "valid texture geometry has nonzero private open sizes");
  UINT64 Budget = 0, Before = 0, After = 0;
  Valid &= feme::probe::getWarpMemoryBudget(Budget, Before) == S_OK;
  UINT Locks = Errors.Locks;
  feme::probe::failWarpHistoryAllocationForTest(true);
  HRESULT Denied = Open();
  feme::probe::failWarpHistoryAllocationForTest(false);
  Valid &= check(
      Denied == E_OUTOFMEMORY && Errors.Locks == Locks &&
          !Errors.Deallocations && !F.State.LiveHeaps &&
          !F.State.LiveResources &&
          feme::probe::getWarpMemoryBudget(Budget, After) == S_OK &&
          Before == After,
      "failed import history admission preserves runtime ownership and quota");
  if (!check(Open() == S_OK, "import explicit mip and layer geometry")) {
    VirtualFree(Errors.Memory, 0, MEM_RELEASE);
    return false;
  }
  Valid &= checkSharedTextureDebugSpan(F, Info.TotalSize);
  {
    feme::probe::WarpBufferAccess Access(&F.State);
    if (SampledOnly) {
      D3D12DDI_RESOURCE_TRANSITION_BARRIER_0003 Transition{};
      Transition.hResource = F.Resource;
      Transition.StateAfter = D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS;
      Valid &= check(Access.validateTransition(Transition) == E_INVALIDARG,
                     "sampled-only imports retain their UAV state restriction");
    }
    UINT Layers =
        Dimension == D3D10DDIRESOURCE_TEXTURE3D ? 1 : Desc.DepthOrArraySize;
    for (UINT Plane = 0; Plane < (Planar ? 2u : 1u); ++Plane)
      for (UINT Layer = 0; Layer < Layers; ++Layer)
        for (UINT Mip = 0; Mip < Desc.MipLevels; ++Mip) {
          D3D12DDI_SUBRESOURCE_INFO Layout{};
          const auto &Expected = Original.Mips[Plane * Desc.MipLevels + Mip];
          UINT Index = (Plane * Layers + Layer) * Desc.MipLevels + Mip;
          Valid &=
              check(Access.subresource(F.Resource, Index, Layout) == S_OK &&
                        Layout.Offset ==
                            Expected.Offset + Layer * Expected.SlicePitch &&
                        Layout.RowStride == Expected.RowPitch &&
                        Layout.DepthStride == Expected.SlicePitch,
                    "import uses explicit mip, row, plane and layer strides");
        }
    void *Data = nullptr;
    Valid &= check(
        Access.resourceRange(F.Resource, 0, Original.DataSize, Data) == S_OK &&
            Data == Errors.Memory &&
            std::memcmp(Data, Bytes.data(), Original.DataSize) == 0 &&
            Access.resourceRange(F.Resource, Original.PayloadSize, 1, Data) ==
                E_INVALIDARG,
        "import preserves payload and hides private metadata from resource "
        "access");
  }
  F.destroy();
  return Valid && Producer.Errors.ValidCallbacks && Errors.ValidCallbacks &&
         Errors.Locks == Errors.Unlocks && Errors.Deallocations == 1;
}

// Stock render-target and depth-stencil exports round each mip to even texel
// extents. Offsets, row pitches and slice pitches below are hand-derived.
bool outputSharedTextureImport(DXGI_FORMAT Format, bool Array) {
  struct MipLayout {
    UINT64 Offset, RowPitch, SlicePitch;
  };
  bool Interleaved = Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                     Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
  bool Depth = Format == DXGI_FORMAT_D16_UNORM || Interleaved;
  UINT Element = feme::probe::warpTextureElementSize(Format);
  UINT Layers = Array ? 2 : 1;
  UINT Planes = Interleaved ? 2 : 1;
  // 7x5 pads to 8x6 and mip 1 (3x2) pads to 4x2. R8 arrays round the 8-byte
  // mip 1 slice up to 16 bytes.
  MipLayout Mips[2] = {
      {0, 8u * Element, 48u * Element},
      {0, 4u * Element, Element == 1 && Array ? 16u : 8u * Element}};
  Mips[1].Offset = Mips[0].SlicePitch * Layers;
  UINT64 DataSize = Mips[1].Offset + Mips[1].SlicePitch * Layers;

  Fixture F;
  auto &Errors = F.Errors;
  F.RuntimeResource.handle = &Errors;
  Errors.Resource = F.RuntimeResource.handle;
  bool Valid = true;
  D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 Allocated{};
  auto Output = F.ResourceArgs;
  Output.ResourceType = D3D12DDI_RT_TEXTURE2D;
  Output.Width = 7;
  Output.Height = 5;
  Output.DepthOrArraySize = static_cast<UINT16>(Layers);
  Output.MipLevels = 2;
  Output.Format = Format;
  Output.Flags = Depth ? D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL
                       : D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET;
  UINT Calls = Errors.Calls;
  F.Table.pfnCheckResourceAllocationInfo(
      F.Device, &Output, D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE, 0, 1,
      &Allocated);
  Valid &= check(Errors.Calls == Calls && Allocated.ResourceDataSize,
                 "opened output resources report allocation info");
  F.ResourceArgs = Output;
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  // Conventional draws own 2D color render targets and depth-stencil targets.
  bool OwnedRefused = false;
#else
  bool OwnedRefused = true;
#endif
  if (OwnedRefused)
    Valid &= check(FAILED(F.create()) && !F.State.LiveResources,
                   "owned output resources outside W3 remain unsupported");

  feme::probe::WarpKmdAllocationInfo Info{};
  Info.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
  Info.Width = 7;
  Info.Height = 5;
  Info.Depth = Info.SampleDesc.Count = 1;
  Info.ArraySize = Layers;
  Info.MipLevels = 2;
  Info.Format = Format;
  Info.Pitch = static_cast<UINT>(Mips[0].RowPitch);
  Info.TotalSize = 65536;
  Info.BindFlags =
      D3D10_DDI_BIND_SHADER_RESOURCE | D3D11_DDI_BIND_UNORDERED_ACCESS |
      (Depth ? D3D10_DDI_BIND_DEPTH_STENCIL : D3D10_DDI_BIND_RENDER_TARGET);
  Info.Flags = feme::probe::WarpAllocationFlagInAperture |
               feme::probe::WarpAllocationFlagShared;
  Errors.Memory = VirtualAlloc(nullptr, Info.TotalSize,
                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (!check(Errors.Memory, "provide stock output texture storage"))
    return false;
  D3DDDI_OPENALLOCATIONINFO Allocation{};
  Allocation.hAllocation = Errors.AllocationHandle;
  Allocation.pPrivateDriverData = &Info;
  Allocation.PrivateDriverDataSize = sizeof(Info);
  D3D12DDIARG_OPENHEAP_0003 Args{};
  Args.NumAllocations = 1;
  Args.pOpenAllocationInfo = &Allocation;
  auto Open = [&] {
    HRESULT Result = F.Table.pfnOpenHeapAndResource(
        F.Device, &Args, F.Heap, F.RuntimeResource, {}, F.Resource);
    F.Created |= Result == S_OK;
    return Result;
  };
  Info.Pitch += 4;
  Valid &= check(Open() == E_INVALIDARG && !Errors.Locks,
                 "output imports require the padded stock pitch");
  Info.Pitch -= 4;
  if (!check(Open() == S_OK, "import stock padded output texture")) {
    VirtualFree(Errors.Memory, 0, MEM_RELEASE);
    return false;
  }
  {
    feme::probe::WarpBufferAccess Access(&F.State);
    for (UINT Plane = 0; Plane < Planes; ++Plane)
      for (UINT Layer = 0; Layer < Layers; ++Layer)
        for (UINT Mip = 0; Mip < 2; ++Mip) {
          D3D12DDI_SUBRESOURCE_INFO Layout{};
          feme::probe::WarpTexelAccess Texel{};
          const auto &Expected = Mips[Mip];
          // Interleaved depth-stencil planes share one texel: D24S8 keeps
          // stencil in byte 3 and D32S8X24 keeps it in byte 4.
          UINT Offset = Plane ? (Element == 4 ? 3u : 4u) : 0u;
          UINT Bytes = !Interleaved   ? Element
                       : Plane        ? 1u
                       : Element == 4 ? 3u
                                      : 4u;
          Valid &= check(
              Access.subresource(F.Resource, (Plane * Layers + Layer) * 2 + Mip,
                                 Layout, nullptr, &Texel) == S_OK &&
                  Layout.Offset ==
                      Expected.Offset + Layer * Expected.SlicePitch &&
                  Layout.RowStride == Expected.RowPitch &&
                  Layout.DepthStride == Expected.SlicePitch &&
                  Texel.Stride == Element && Texel.Offset == Offset &&
                  Texel.Bytes == Bytes,
              "output import uses padded mip, row, layer and texel strides");
        }
    D3D12DDI_SUBRESOURCE_INFO Layout{};
    Valid &= check(Access.subresource(F.Resource, Planes * Layers * 2,
                                      Layout) == E_INVALIDARG,
                   "output import exposes one subresource set per plane");
    void *Data = nullptr;
    Valid &=
        check(Access.resourceRange(F.Resource, 0, DataSize, Data) == S_OK &&
                  Data == Errors.Memory,
              "output import exposes the padded payload");
  }
  F.destroy();
  return Valid && Errors.ValidCallbacks && Errors.Locks == Errors.Unlocks &&
         Errors.Deallocations == 1;
}

// Stock cross-adapter row-major exports carry write-combine and CPU-visible
// allocation flags plus a 128-byte aligned pitch, but no cross-adapter bit.
bool crossAdapterSharedTextureImport() {
  Fixture F;
  auto &Errors = F.Errors;
  F.RuntimeResource.handle = &Errors;
  Errors.Resource = F.RuntimeResource.handle;
  feme::probe::WarpKmdAllocationInfo Info{};
  Info.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
  Info.Width = 7;
  Info.Height = 5;
  Info.Depth = Info.ArraySize = Info.MipLevels = Info.SampleDesc.Count = 1;
  Info.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  Info.Pitch = 128;
  Info.TotalSize = 65536;
  Info.BindFlags =
      D3D10_DDI_BIND_SHADER_RESOURCE | D3D11_DDI_BIND_UNORDERED_ACCESS;
  constexpr UINT32 Flags = feme::probe::WarpAllocationFlagInAperture |
                           feme::probe::WarpAllocationFlagShared |
                           feme::probe::WarpAllocationFlagWriteCombine |
                           feme::probe::WarpAllocationFlagCpuVisible;
  Errors.Memory = VirtualAlloc(nullptr, Info.TotalSize,
                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (!check(Errors.Memory, "provide stock cross-adapter texture storage"))
    return false;
  D3DDDI_OPENALLOCATIONINFO Allocation{};
  Allocation.hAllocation = Errors.AllocationHandle;
  Allocation.pPrivateDriverData = &Info;
  Allocation.PrivateDriverDataSize = sizeof(Info);
  D3D12DDIARG_OPENHEAP_0003 Args{};
  Args.NumAllocations = 1;
  Args.pOpenAllocationInfo = &Allocation;
  auto Open = [&] {
    HRESULT Result = F.Table.pfnOpenHeapAndResource(
        F.Device, &Args, F.Heap, F.RuntimeResource, {}, F.Resource);
    F.Created |= Result == S_OK;
    return Result;
  };
  bool Valid = true;
  Info.Flags = Flags & ~feme::probe::WarpAllocationFlagWriteCombine;
  Valid &= check(Open() == E_INVALIDARG && !Errors.Locks,
                 "CPU-visible imports require the stock cross-adapter flags");
  Info.Flags = Flags;
  Info.MipLevels = 2;
  Valid &= check(Open() == E_INVALIDARG && !Errors.Locks,
                 "cross-adapter imports have one subresource");
  Info.MipLevels = 1;
  if (!check(Open() == S_OK, "import stock cross-adapter texture")) {
    VirtualFree(Errors.Memory, 0, MEM_RELEASE);
    return false;
  }
  {
    feme::probe::WarpBufferAccess Access(&F.State);
    D3D12DDI_SUBRESOURCE_INFO Layout{};
    Valid &= check(Access.subresource(F.Resource, 0, Layout) == S_OK &&
                       Layout.Offset == 0 && Layout.RowStride == 128 &&
                       Layout.DepthStride == 640,
                   "cross-adapter import uses the allocation pitch");
  }
  F.destroy();
  return Valid && Errors.ValidCallbacks && Errors.Locks == Errors.Unlocks &&
         Errors.Deallocations == 1;
}

bool canonicalSharedTextureImports() {
  if (!crossAdapterSharedTextureImport())
    return false;
  for (auto Format :
       {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_D16_UNORM,
        DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT})
    for (bool Array : {false, true})
      if (!outputSharedTextureImport(Format, Array))
        return false;
  for (auto Format : {DXGI_FORMAT_NV12, DXGI_FORMAT_P010, DXGI_FORMAT_P016})
    for (bool Array : {false, true})
      for (auto Extent : {std::pair{8u, 6u}, std::pair{6u, 4u},
                          std::pair{10u, 8u}, std::pair{14u, 6u}})
        for (auto Kind : {SharedTextureLayoutKind::Canonical,
                          SharedTextureLayoutKind::Versioned,
                          SharedTextureLayoutKind::Legacy})
          if (!sharedTextureLayoutImport(D3D10DDIRESOURCE_TEXTURE2D, Format,
                                         Array, Kind, Extent.first,
                                         Extent.second))
            return false;
  for (auto Format : {DXGI_FORMAT_BC1_TYPELESS,
                      DXGI_FORMAT_BC1_UNORM,
                      DXGI_FORMAT_BC1_UNORM_SRGB,
                      DXGI_FORMAT_BC2_TYPELESS,
                      DXGI_FORMAT_BC2_UNORM,
                      DXGI_FORMAT_BC2_UNORM_SRGB,
                      DXGI_FORMAT_BC3_TYPELESS,
                      DXGI_FORMAT_BC3_UNORM,
                      DXGI_FORMAT_BC3_UNORM_SRGB,
                      DXGI_FORMAT_BC4_TYPELESS,
                      DXGI_FORMAT_BC4_UNORM,
                      DXGI_FORMAT_BC4_SNORM,
                      DXGI_FORMAT_BC5_TYPELESS,
                      DXGI_FORMAT_BC5_UNORM,
                      DXGI_FORMAT_BC5_SNORM,
                      DXGI_FORMAT_BC6H_TYPELESS,
                      DXGI_FORMAT_BC6H_UF16,
                      DXGI_FORMAT_BC6H_SF16,
                      DXGI_FORMAT_BC7_TYPELESS,
                      DXGI_FORMAT_BC7_UNORM,
                      DXGI_FORMAT_BC7_UNORM_SRGB,
                      DXGI_FORMAT_R8_TYPELESS,
                      DXGI_FORMAT_R8G8_TYPELESS,
                      DXGI_FORMAT_R8G8_UNORM,
                      DXGI_FORMAT_R16_TYPELESS,
                      DXGI_FORMAT_R16_UNORM,
                      DXGI_FORMAT_R16G16_TYPELESS,
                      DXGI_FORMAT_R16G16_UNORM,
                      DXGI_FORMAT_R8G8B8A8_TYPELESS,
                      DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
                      DXGI_FORMAT_R16G16B16A16_TYPELESS,
                      DXGI_FORMAT_R32G32_TYPELESS,
                      DXGI_FORMAT_R32G32B32A32_TYPELESS,
                      DXGI_FORMAT_R8_UINT,
                      DXGI_FORMAT_R8_SINT,
                      DXGI_FORMAT_R8_UNORM,
                      DXGI_FORMAT_R8G8_UINT,
                      DXGI_FORMAT_R8G8_SINT,
                      DXGI_FORMAT_R8G8B8A8_UINT,
                      DXGI_FORMAT_R8G8B8A8_SINT,
                      DXGI_FORMAT_R8G8B8A8_UNORM,
                      DXGI_FORMAT_R16_UINT,
                      DXGI_FORMAT_R16_SINT,
                      DXGI_FORMAT_R16_FLOAT,
                      DXGI_FORMAT_R16G16_UINT,
                      DXGI_FORMAT_R16G16_SINT,
                      DXGI_FORMAT_R16G16_FLOAT,
                      DXGI_FORMAT_R16G16B16A16_UINT,
                      DXGI_FORMAT_R16G16B16A16_SINT,
                      DXGI_FORMAT_R16G16B16A16_FLOAT,
                      DXGI_FORMAT_R32_TYPELESS,
                      DXGI_FORMAT_R32_FLOAT,
                      DXGI_FORMAT_R32_UINT,
                      DXGI_FORMAT_R32_SINT,
                      DXGI_FORMAT_R32G32_FLOAT,
                      DXGI_FORMAT_R32G32_UINT,
                      DXGI_FORMAT_R32G32_SINT,
                      DXGI_FORMAT_R32G32B32A32_FLOAT,
                      DXGI_FORMAT_R32G32B32A32_UINT,
                      DXGI_FORMAT_R32G32B32A32_SINT})
    for (auto Dimension :
         {D3D10DDIRESOURCE_TEXTURE1D, D3D10DDIRESOURCE_TEXTURE2D,
          D3D10DDIRESOURCE_TEXTURE3D}) {
      if (feme::probe::warpTextureBlockExtent(Format) > 1 &&
          Dimension != D3D10DDIRESOURCE_TEXTURE2D)
        continue;
      if (!sharedTextureLayoutImport(Dimension, Format, true,
                                     SharedTextureLayoutKind::Canonical) ||
          !sharedTextureLayoutImport(Dimension, Format, true,
                                     SharedTextureLayoutKind::LegacyPackedRows))
        return false;
      if (feme::probe::warpTextureBlockExtent(Format) > 1 &&
          (!sharedTextureLayoutImport(Dimension, Format, false,
                                      SharedTextureLayoutKind::Canonical) ||
           !sharedTextureLayoutImport(
               Dimension, Format, false,
               SharedTextureLayoutKind::LegacyPackedRows)))
        return false;
    }
  return true;
}

// Like stock, query heaps, shader-visible descriptor heaps and command pools
// own KMD allocations that allocation-info queries report; CPU-only descriptor
// heaps own none.
bool debugAllocationInfo() {
  Fixture F;
  D3D12DDI_DEVICE_FUNCS_CORE_0109 Core{};
  D3D12DDI_COMMAND_LIST_FUNCS_3D_0108 Lists{};
  if (!check(
          feme::probe::fillWarpPrototypeTable(D3D12DDI_TABLE_TYPE_DEVICE_CORE,
                                              &Core, sizeof(Core), 0) == S_OK &&
              feme::probe::fillWarpPrototypeTable(
                  D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D, &Lists, sizeof(Lists),
                  0) == S_OK,
          "load allocation-info tables"))
    return false;
  auto Storage = [](SIZE_T Size) {
    return std::vector<std::max_align_t>((Size + sizeof(std::max_align_t) - 1) /
                                         sizeof(std::max_align_t));
  };
  D3D12DDI_DEBUG_KMT_ALLOCATION_INFO_0014 KMT{};
  auto Report = [&](D3D12DDI_HANDLETYPE Type, void *Handle) {
    D3D12DDI_HANDLE_AND_TYPE Object{};
    Object.Type = Type;
    Object.Handle = Handle;
    UINT VAInfos = 1, KMTInfos = 1;
    KMT = {};
    Core.pfnGetDebugAllocationInfo(F.Device, Object, &VAInfos, nullptr,
                                   &KMTInfos, &KMT);
    return VAInfos ? ~0u : KMTInfos;
  };
  bool Valid = true;
  D3D12DDIARG_CREATE_DESCRIPTOR_HEAP_0001 Descriptor{};
  Descriptor.Type = D3D12DDI_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  Descriptor.NumDescriptors = 100;
  Descriptor.NodeMask = 1;
  for (bool Visible : {false, true}) {
    Descriptor.Flags = D3D12DDI_DESCRIPTOR_HEAP_FLAG_CPU_VISIBLE;
    if (Visible)
      Descriptor.Flags |= D3D12DDI_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    auto Bytes =
        Storage(Core.pfnCalcPrivateDescriptorHeapSize(F.Device, &Descriptor));
    D3D12DDI_HDESCRIPTORHEAP Heap{Bytes.data()};
    if (!check(Core.pfnCreateDescriptorHeap(F.Device, &Descriptor, Heap) ==
                   S_OK,
               "create allocation-info descriptor heap"))
      return false;
    if (Visible) {
      auto Start = Core.pfnGetCPUDescriptorHandleForHeapStart(F.Device, Heap);
      Valid &=
          check(Report(D3D12DDI_HT_DESCRIPTOR_HEAP, Heap.pDrvPrivate) == 1 &&
                    KMT.Size && KMT.Size % 4096 == 0 &&
                    reinterpret_cast<void *>(Start.ptr) ==
                        F.Errors.RawMemory[KMT.hAllocation],
                "shader-visible descriptors live in a KMD allocation");
    } else {
      Valid &= check(Report(D3D12DDI_HT_DESCRIPTOR_HEAP, Heap.pDrvPrivate) == 0,
                     "CPU descriptor heaps report no KMD allocation");
    }
    Core.pfnDestroyDescriptorHeap(F.Device, Heap);
  }

  D3D12DDIARG_CREATE_QUERY_HEAP_0001 QueryArgs{};
  QueryArgs.Type = D3D12DDI_QUERY_HEAP_TYPE_TIMESTAMP;
  QueryArgs.Count = 4;
  QueryArgs.NodeMask = 1;
  auto QueryBytes =
      Storage(Core.pfnCalcPrivateQueryHeapSize(F.Device, &QueryArgs));
  D3D12DDI_HQUERYHEAP Query{QueryBytes.data()};
  if (!check(Core.pfnCreateQueryHeap(F.Device, &QueryArgs, Query) == S_OK,
             "create allocation-info query heap"))
    return false;
  Valid &= check(Report(D3D12DDI_HT_QUERY_HEAP, Query.pDrvPrivate) == 1 &&
                     KMT.hAllocation && KMT.Size == 4096,
                 "query heaps report a page-rounded KMD allocation");

  D3D12DDI_HRTTABLE Tables[4]{};
  for (auto &Table : Tables)
    Table.handle = &F.Errors;
  F.State.CommandListTables = Tables;
  F.Callbacks.pfnSetCommandListDDITableCb = setRangeListTable;
  F.Callbacks.pfnSetCommandListErrorCb = setRangeListError;
  D3D12DDIARG_CREATE_COMMAND_POOL_0040 PoolArgs{};
  auto PoolBytes =
      Storage(Core.pfnCalcPrivateCommandPoolSize(F.Device, &PoolArgs));
  D3D12DDI_HCOMMANDPOOL_0040 Pool{PoolBytes.data()};
  D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 RecorderArgs{};
  RecorderArgs.QueueFlags = D3D12DDI_COMMAND_QUEUE_FLAG_3D |
                            D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE |
                            D3D12DDI_COMMAND_QUEUE_FLAG_COPY;
  auto RecorderBytes =
      Storage(Core.pfnCalcPrivateCommandRecorderSize(F.Device, &RecorderArgs));
  D3D12DDI_HCOMMANDRECORDER_0040 Recorder{RecorderBytes.data()};
  D3D12DDIARG_CREATE_COMMAND_LIST_0040 ListArgs{};
  ListArgs.NodeMask = 1;
  ListArgs.QueueFlags = RecorderArgs.QueueFlags;
  auto ListBytes =
      Storage(Core.pfnCalcPrivateCommandListSize(F.Device, &ListArgs));
  D3D12DDI_HCOMMANDLIST List{ListBytes.data()};
  if (!check(Core.pfnCreateCommandPool(F.Device, &PoolArgs, Pool) == S_OK &&
                 Core.pfnCreateCommandRecorder(F.Device, &RecorderArgs,
                                               Recorder) == S_OK &&
                 Core.pfnCreateCommandList(F.Device, &ListArgs, List,
                                           {&F.Errors}) == S_OK,
             "create allocation-info command objects"))
    return false;
  Core.pfnCommandRecorderSetCommandPoolAsTarget(F.Device, Recorder, Pool);
  Valid &= check(Report(D3D12DDI_HT_0040_COMMAND_POOL, Pool.pDrvPrivate) == 0,
                 "empty command pools report no command buffer");
  D3D12DDIARG_RESETCOMMANDLIST_0040 Reset{};
  Reset.hDrvCommandRecorder = Recorder;
  Lists.pfnResetCommandList(List, &Reset);
  for (UINT I = 0; I < 1024; ++I)
    Lists.pfnEndQuery(List, Query, D3D12DDI_QUERY_TYPE_TIMESTAMP, I % 4);
  Lists.pfnCloseCommandList(List);
  UINT Buffers = Report(D3D12DDI_HT_0040_COMMAND_POOL, Pool.pDrvPrivate);
  Valid &= check(F.Errors.Result == S_OK && Buffers == 1 &&
                     KMT.Size >= 1024 * sizeof(UINT32) &&
                     F.Errors.RawMemory.count(KMT.hAllocation),
                 "command pools report buffers covering recorded commands");
  Core.pfnDestroyCommandList(F.Device, List);
  Core.pfnDestroyCommandRecorder(F.Device, Recorder);
  Core.pfnDestroyCommandPool(F.Device, Pool);
  Core.pfnDestroyQueryHeap(F.Device, Query);
  F.State.CommandListTables = nullptr;
  F.Callbacks.pfnSetCommandListDDITableCb = nullptr;
  F.Callbacks.pfnSetCommandListErrorCb = nullptr;
  return Valid && check(F.Errors.ValidCallbacks && F.Errors.RawMemory.empty() &&
                            F.Errors.RawAllocations == 3,
                        "raw KMD allocations are released");
}

bool testWarpHeapRangeBounds() {
  return runHeapScenario(L"memory-admission") && residencyScratch() &&
         runHeapScenario(L"placement") &&
         runHeapScenario(L"shared-buffer-import") &&
         sharedTextureImport(D3D10DDIRESOURCE_TEXTURE1D) &&
         sharedTextureImport(D3D10DDIRESOURCE_TEXTURE2D) &&
         sharedTextureImport(D3D10DDIRESOURCE_TEXTURE2D, true) &&
         sharedTextureLayoutImport(D3D10DDIRESOURCE_TEXTURE1D) &&
         sharedTextureLayoutImport(D3D10DDIRESOURCE_TEXTURE2D) &&
         sharedTextureLayoutImport(D3D10DDIRESOURCE_TEXTURE3D) &&
         sharedTextureLayoutImport(D3D10DDIRESOURCE_TEXTURE1D,
                                   DXGI_FORMAT_R32_UINT, true,
                                   SharedTextureLayoutKind::Legacy) &&
         sharedTextureLayoutImport(D3D10DDIRESOURCE_TEXTURE2D,
                                   DXGI_FORMAT_R32_UINT, true,
                                   SharedTextureLayoutKind::Legacy) &&
         sharedTextureLayoutImport(D3D10DDIRESOURCE_TEXTURE3D,
                                   DXGI_FORMAT_R32_UINT, true,
                                   SharedTextureLayoutKind::Legacy) &&
         canonicalSharedTextureImports() &&
         sharedTextureLayoutImport(D3D10DDIRESOURCE_TEXTURE2D, DXGI_FORMAT_NV12,
                                   false) &&
         sharedTextureLayoutImport(D3D10DDIRESOURCE_TEXTURE2D,
                                   DXGI_FORMAT_NV12) &&
         sharedTextureLayoutImport(D3D10DDIRESOURCE_TEXTURE2D, DXGI_FORMAT_P010,
                                   false) &&
         sharedTextureLayoutImport(D3D10DDIRESOURCE_TEXTURE2D,
                                   DXGI_FORMAT_P010) &&
         sharedTextureLayoutImport(D3D10DDIRESOURCE_TEXTURE2D, DXGI_FORMAT_P016,
                                   false) &&
         sharedTextureLayoutImport(D3D10DDIRESOURCE_TEXTURE2D,
                                   DXGI_FORMAT_P016) &&
         textureBarrierRanges() && atomicCopyBounds() && stateHistory() &&
         testWarpTextureStateHistory() && testWarpEnhancedBarrierHistory() &&
         removalCallbacks() && removedResourceOperations() &&
         removedObjectCreation() && debugAllocationInfo();
}
#else
int wmain(int Argc, wchar_t **Argv) {
  if (Argc != 2)
    return 1;
  feme::probe::setWarpResourceStateValidationForTest(true);
  bool Passed = runHeapScenario(Argv[1]);
  return Passed ? 0 : 1;
}
#endif

//===- WarpDeviceState.h - Owned WARP device state ----------------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPDEVICESTATE_H
#define FEME_UTILS_WINDOWS_ADAPTER_BOOTSTRAP_WARPDEVICESTATE_H

#include <windows.h>
#include <winternl.h>

#include <d3d12umddi.h>

#include <atomic>

namespace feme {
namespace probe {

/// Existing WARP KMD virtual-context buffer output ABI.
struct WarpPrivateContextBuffer {
  UINT64 *Buffer;
  UINT64 *BufferSize;
};
static_assert(sizeof(WarpPrivateContextBuffer) == 2 * sizeof(UINT64 *));

struct WarpUserModeContext {
  UINT64 KernelContextHandle = 0;
  void *CommandBuffer = nullptr;
  UINT32 CommandBufferSize = 0;
};

/// Live user-mode objects admitted by the pageable-object callbacks.
struct WarpCpuPageableRegistration {
  WarpCpuPageableRegistration *Next = nullptr;
  void *Handle = nullptr;
  D3D12DDI_HANDLETYPE Type = D3D12DDI_HT_DESCRIPTOR_HEAP;
  // Like stock, query heaps and shader-visible descriptor heaps own a raw,
  // persistently locked KMD allocation, which allocation-info queries
  // report. Zero for objects without one.
  D3DKMT_HANDLE Allocation = 0;
  UINT AllocationSize = 0;
  void *Memory = nullptr;
};

#ifdef FEME_BOOTSTRAP_WARP_COMPILER
struct WarpStaticSamplerBudget;
void destroyWarpStaticSamplerBudget(WarpStaticSamplerBudget *Budget);
struct WarpShaderCache;
void destroyWarpShaderCache(WarpShaderCache *Cache);
#endif

/// Runtime-owned private device storage and its retained KMD objects.
struct WarpDeviceState {
  const D3DDDI_DEVICECALLBACKS *KTCallbacks = nullptr;
  const D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 *UMCallbacks = nullptr;
  HANDLE RTDevice = nullptr;
  const D3D12DDI_HRTTABLE *CommandListTables = nullptr;
  UINT32 NodeOrdinal = 0;
  UINT32 EngineAffinity = 0;
  bool VirtualGpu = false;
  D3DKMT_HANDLE PagingQueue = 0;
  D3DKMT_HANDLE PagingSyncObject = 0;
  volatile UINT64 *PagingFenceValue = nullptr;
  HANDLE Context = nullptr;
  UINT64 CommandBufferAddress = 0;
  UINT64 CommandBufferSize = 0;
  WarpUserModeContext UserModeContext;
  D3DKMT_HANDLE DmaAllocation = 0;
  void *DmaCpuAddress = nullptr;
  bool DmaLocked = false;
  D3DKMT_HANDLE DmaFence = 0;
  volatile UINT64 *DmaFenceValue = nullptr;
  std::atomic<SIZE_T> LiveHeaps{0};
  std::atomic<SIZE_T> LiveResources{0};
  SRWLOCK ResourceLock = SRWLOCK_INIT;
  void *ResourceList = nullptr;
  std::atomic<UINT64> ResourceExecutionSerial{0};
  SRWLOCK CpuPageableLock = SRWLOCK_INIT;
  // Lock order: CpuPageableLock, then ResourceLock, then the descriptor
  // lock. Queues resolve descriptors while holding ResourceLock, so nothing
  // may take CpuPageableLock or ResourceLock under the descriptor lock.
  WarpCpuPageableRegistration *CpuPageableList = nullptr;
  SRWLOCK RootSignatureLock = SRWLOCK_INIT;
  void *RootSignatureList = nullptr;
  std::atomic<SIZE_T> LiveRootSignatures{0};
#ifdef FEME_BOOTSTRAP_WARP_COMPILER
  SRWLOCK StaticSamplerBudgetLock = SRWLOCK_INIT;
  WarpStaticSamplerBudget *StaticSamplerBudget = nullptr;
  SRWLOCK ShaderCacheLock = SRWLOCK_INIT;
  WarpShaderCache *ShaderCache = nullptr;
  // Tiled resources execute through linear shadows. Execution batches hold
  // this lock while any exist; it precedes ResourceLock.
  SRWLOCK TiledLock = SRWLOCK_INIT;
  std::atomic<SIZE_T> LiveTiled{0};
  // Bumped by tile mapping, CopyTiles and residency changes; a tiled shadow
  // loaded at an older epoch reloads at the next synchronization.
  std::atomic<UINT64> TiledEpoch{0};
#endif
  std::atomic<SIZE_T> LiveNullShaders{0};
  std::atomic<SIZE_T> LiveCompiledShaders{0};
  std::atomic<SIZE_T> LiveImmutableStates{0};
  std::atomic<SIZE_T> LivePipelines{0};
  std::atomic<SIZE_T> LiveCommandPools{0};
  SRWLOCK CommandQueueLock = SRWLOCK_INIT;
  HANDLE QueueRemovalEvent = nullptr;
  std::atomic<HRESULT> QueueRemovalResult{S_OK};
  std::atomic<SIZE_T> LiveCommandQueues{0};
  std::atomic<SIZE_T> LiveCommandRecorders{0};
  std::atomic<SIZE_T> LiveCommandLists{0};
  std::atomic<SIZE_T> LiveFences{0};
  std::atomic<HRESULT> HeapCleanupResult{S_OK};
};

static_assert(alignof(WarpDeviceState) <= MEMORY_ALLOCATION_ALIGNMENT);

/// Retain the first device-removal cause and wake every queue sharing its
/// event. Return a wake failure separately so it cannot replace the removal
/// cause.
inline HRESULT retainWarpDeviceRemoval(WarpDeviceState *State, HRESULT Result) {
  if (!State ||
      (Result != DXGI_ERROR_DEVICE_REMOVED &&
       Result != DXGI_ERROR_DEVICE_HUNG && Result != DXGI_ERROR_DEVICE_RESET &&
       Result != DXGI_ERROR_DRIVER_INTERNAL_ERROR))
    return S_OK;
  HRESULT Expected = S_OK;
  if (!State->QueueRemovalResult.compare_exchange_strong(Expected, Result))
    return S_OK;
  AcquireSRWLockExclusive(&State->CommandQueueLock);
  HRESULT Wake = S_OK;
  if (State->QueueRemovalEvent && !SetEvent(State->QueueRemovalEvent)) {
    DWORD Error = GetLastError();
    Wake = Error ? HRESULT_FROM_WIN32(Error) : E_UNEXPECTED;
  }
  ReleaseSRWLockExclusive(&State->CommandQueueLock);
  return Wake;
}

/// An asynchronous submission cannot return an error to its caller.
/// Preserve explicit device loss codes and classify other failures as fatal.
inline HRESULT retainWarpQueueFailure(WarpDeviceState *State, HRESULT Result) {
  switch (Result) {
  case DXGI_ERROR_DEVICE_REMOVED:
  case DXGI_ERROR_DEVICE_HUNG:
  case DXGI_ERROR_DEVICE_RESET:
  case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
    break;
  default:
    Result = DXGI_ERROR_DRIVER_INTERNAL_ERROR;
    break;
  }
  return retainWarpDeviceRemoval(State, Result);
}

} // namespace probe
} // namespace feme

#endif

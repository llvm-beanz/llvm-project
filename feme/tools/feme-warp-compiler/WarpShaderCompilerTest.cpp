//===- WarpShaderCompilerTest.cpp - Compiler bridge lifecycle tests
//--------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "..\..\utils\windows-adapter-bootstrap\WarpRayTracingABI.h"
#include "..\..\utils\windows-adapter-bootstrap\WarpShaderCompilerABI.h"

#include "llvm/Object/DXContainer.h"
#include "llvm/Support/raw_ostream.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include <d3d12.h>
#include <dxgiformat.h>

bool testWarpCompilerDDIs(const std::vector<std::uint32_t> &Tokens);
bool testWarpCompilerGroupSharedMemory(
    const std::vector<std::uint32_t> &Tokens);
bool testWarpCompilerRootDDIs(const std::vector<std::uint32_t> &Tokens);
bool testWarpCompilerImages(const std::vector<std::uint32_t> &Tokens,
                            bool Sampling, bool NativeHeap);
bool testWarpCompilerSRGBImages(const std::vector<std::uint32_t> &Tokens);
bool testWarpCompilerBCImages(const std::vector<std::uint32_t> &Tokens);
bool testWarpCompilerImageAtomics(const std::vector<std::uint32_t> &Tokens,
                                  bool Signed);
bool testWarpCompilerFullImageRange(const std::vector<std::uint32_t> &Tokens);
bool testWarpCompilerWideBindings(const std::vector<std::uint32_t> &Tokens,
                                  bool RuntimeExtents);
bool testWarpCompilerMultisample(const std::vector<std::uint32_t> &Tokens);
bool testWarpCompilerWideBindingDDIs(const std::vector<std::uint32_t> &Tokens,
                                     bool RuntimeExtents,
                                     std::uint32_t BufferKind = 0,
                                     bool Comparison = false);
bool testWarpHeapPendingShaderAccess(void *Pipeline);
bool testWarpHeapPendingImageShaderAccess(void *Pipeline);
bool testWarpHeapMeshNodeGraph(const std::vector<std::uint32_t> &Library);
bool testWarpHeapLinearAlgebraConversion();
bool testWarpGapReportW8(const char *Path);
namespace feme::probe {
void setWarpResourceStateValidationForTest(bool Strict);
void setWarpShaderCacheForTest(bool Enabled);
}

struct BufferAccessPolicy {
  unsigned BlockedIndex = ~0u;
  std::array<std::atomic<unsigned>, 4> Calls{};

  static std::int32_t validate(void *Context, std::uint32_t Index,
                               std::uint64_t, std::uint64_t,
                               std::uint32_t Flags) {
    auto &Policy = *static_cast<BufferAccessPolicy *>(Context);
    if (Index >= Policy.Calls.size() || Flags)
      return E_INVALIDARG;
    ++Policy.Calls[Index];
    return Index == Policy.BlockedIndex ? E_ACCESSDENIED : S_OK;
  }
};

struct ExecutionPolicy {
  unsigned Calls = 0;
  unsigned CancelAt = 1;
  std::int32_t Result = DXGI_ERROR_DEVICE_REMOVED;

  static std::int32_t validate(void *Context) {
    auto &Policy = *static_cast<ExecutionPolicy *>(Context);
    return ++Policy.Calls >= Policy.CancelAt ? Policy.Result : S_OK;
  }
};

static bool testDispatch(const std::vector<std::uint32_t> &Tokens,
                         bool DXIL = false, bool CBV = false,
                         bool SingleCBV = false) {
  void *Shader = nullptr, *Pipeline = nullptr;
  FeMeWarpCompiledShaderInfo Info;
  auto Compile = DXIL ? FeMeWarpCompileDXILProgram : FeMeWarpCompileRawDXBC;
  for (unsigned Version = 1; Version < FeMeWarpCompilerBridgeVersion;
       ++Version) {
    auto OldInfo = Info;
    OldInfo.BridgeVersion = Version;
    if (Compile(Tokens.data(), static_cast<std::uint32_t>(Tokens.size()),
                &Shader, &OldInfo) >= 0 ||
        Shader)
      return false;
  }
  auto ShortInfo = Info;
  ShortInfo.Size = offsetof(FeMeWarpCompiledShaderInfo, GroupSize);
  if (Compile(Tokens.data(), static_cast<std::uint32_t>(Tokens.size()), &Shader,
              &ShortInfo) >= 0 ||
      Shader)
    return false;
  if (Compile(Tokens.data(), static_cast<std::uint32_t>(Tokens.size()), &Shader,
              &Info) ||
      FeMeWarpCreateComputePipeline(Shader, &Pipeline))
    return false;
  if (Info.GroupSize[0] != 5 || Info.GroupSize[1] != 3 ||
      Info.GroupSize[2] != 2) {
    FeMeWarpDestroyCompiledShader(Shader);
    FeMeWarpDestroyComputePipeline(Pipeline);
    return false;
  }
  FeMeWarpDestroyCompiledShader(Shader);
  std::vector<std::uint32_t> Words(196, 0x5a5a5a5a);
  for (unsigned I = 0; I != 180; ++I)
    Words[I] = I;
  std::array<FeMeWarpBufferBinding, 4> Buffers{};
  auto &Buffer = Buffers[0];
  Buffer.Data = Words.data();
  Buffer.SizeInBytes = 180 * sizeof(Words[0]);
  Buffer.Register = CBV ? 3 : 0;
  std::array<std::uint32_t, 8> ConstantsA{7, 0, 0, 0, 13, 0, 0, 0};
  std::array<std::uint32_t, 8> ConstantsB{16, 0, 0, 0, 10, 0, 0, 0};
  if (SingleCBV)
    ConstantsA[0] = ConstantsA[4] = 23;
  if (CBV) {
    for (unsigned I = 1; I < Buffers.size(); ++I) {
      Buffers[I].Data = I == 2 ? ConstantsB.data() : ConstantsA.data();
      Buffers[I].SizeInBytes = sizeof(ConstantsA);
      Buffers[I].Namespace = 3;
      Buffers[I].Register = I == 3 ? 9 : 3;
      Buffers[I].Space = I == 2 ? 7 : 0;
    }
  }
  FeMeWarpDispatchDesc Desc;
  Desc.GroupCount[0] = 3;
  Desc.GroupCount[1] = 2;
  Desc.BufferCount = CBV ? 4 : 1;
  Desc.Buffers = Buffers.data();
  bool Good = true;
  auto Bad = Desc;
  Bad.Version = 1;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad.Version = 2;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad.Version = 3;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad.Version = 4;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad.Version = 5;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad.Version = 6;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad.Version = 7;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad.Version = 8;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad.Version = 9;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad.Version = 10;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad.Version = 11;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad.Version = 12;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad.Version = 13;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad = Desc;
  Bad.Size = offsetof(FeMeWarpDispatchDesc, ValidateBufferAccess);
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad = Desc;
  Bad.BufferAccessContext = &Words;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad = Desc;
  Bad.Size = offsetof(FeMeWarpDispatchDesc, ValidateImageAccess);
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad = Desc;
  Bad.ImageAccessContext = &Words;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad = Desc;
  Bad.Size = offsetof(FeMeWarpDispatchDesc, ValidateExecutionState);
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad = Desc;
  Bad.ExecutionStateContext = &Words;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad = Desc;
  Bad.Size = offsetof(FeMeWarpDispatchDesc, ExecutionFlags);
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad = Desc;
  Bad.ExecutionFlags = FeMeWarpDispatchCooperativeExecution;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad.ExecutionFlags = ~FeMeWarpDispatchKnownFlags;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  for (auto Mapping : {0u, 0x1006u, 0x1007u, 0x3000u, 0x168du}) {
    Buffer.Shader4ComponentMapping = Mapping;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  }
  Buffer.Kind = 2;
  Buffer.Format = DXGI_FORMAT_R32_UINT;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Buffer.Kind = Buffer.Format = 0;
  Buffer.Shader4ComponentMapping = FeMeWarpDefaultComponentMapping;
  std::uint32_t Counter = 0;
  Buffer.CounterData = &Counter;
  Buffer.CounterSizeInBytes = sizeof(Counter);
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Buffer.Kind = 1;
  Buffer.Stride = 4;
  Buffer.CounterSizeInBytes = 3;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Buffer.CounterSizeInBytes = sizeof(Counter);
  Buffer.CounterData = reinterpret_cast<unsigned char *>(&Counter) + 1;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Buffer.CounterData = nullptr;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Buffer.Kind = Buffer.Stride = 0;
  Buffer.CounterSizeInBytes = 0;
  Buffer.Kind = 3;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Buffer.Kind = 0;
  Buffer.Format = DXGI_FORMAT_R32_UINT;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Buffer.Kind = 2;
  Buffer.Format = DXGI_FORMAT_R32_TYPELESS;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Buffer.Format = DXGI_FORMAT_R8G8_B8G8_UNORM;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Buffer.Kind = Buffer.Format = 0;
  // Like stock WARP, an unbound register reads as a null descriptor.
  Bad = Desc;
  Bad.BufferCount = 0;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) == S_OK;
  for (unsigned I = 0; I != 180; ++I)
    Good &= Words[I] == I;
  Bad = Desc;
  Bad.GroupCount[0] = 65536;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad = Desc;
  Bad.GroupCount[0] = 0;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) == 0;
  for (unsigned I = 0; I != 180; ++I)
    Good &= Words[I] == I;
  if (CBV) {
    Bad = Desc;
    Bad.BufferCount = SingleCBV ? 1 : 2;
    auto BeforeNull = Words;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) == S_OK;
    Words = BeforeNull;
    Buffers[1].Kind = 1;
    Buffers[1].Stride = 16;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
    Buffers[1].Kind = Buffers[1].Stride = 0;
    Buffers[3].Register = 3;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
    Buffers[3].Register = 9;
  }
  BufferAccessPolicy Policy;
  Desc.ValidateBufferAccess = BufferAccessPolicy::validate;
  Desc.BufferAccessContext = &Policy;
  Bad = Desc;
  Bad.GroupCount[0] = 0;
  Policy.BlockedIndex = 0;
  Good &=
      FeMeWarpDispatchCompute(Pipeline, &Bad) == S_OK && Policy.Calls[0] == 0;
  auto BeforeDenied = Words;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == E_ACCESSDENIED &&
          Words == BeforeDenied;
  if (!CBV)
    Good &= Policy.Calls[0] == 60 && testWarpHeapPendingShaderAccess(Pipeline);
  Policy.BlockedIndex = CBV ? 3 : ~0u;
  for (unsigned Repeat = 1; Repeat != 4 && Good; ++Repeat) {
    ConstantsA[0] = (SingleCBV ? 23 : 7) + (Repeat - 1) * 5;
    ConstantsA[4] = (SingleCBV ? 23 : 13) + (Repeat - 1) * 5;
    auto PreviousCalls = Policy.Calls[0].load();
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == 0;
    if (!CBV)
      Good &= Policy.Calls[0] - PreviousCalls == 360;
    Good &= Policy.Calls[3] == 0;
    for (unsigned Z = 0; Z != 2; ++Z)
      for (unsigned Y = 0; Y != 6; ++Y)
        for (unsigned X = 0; X != 15; ++X) {
          unsigned Index = (Z * 6 + Y) * 15 + X;
          unsigned Local = (Z * 3 + Y % 3) * 5 + X % 5;
          unsigned Peer = (Local + 1) % 30;
          unsigned PeerIndex =
              ((Peer / 15) * 6 + (Y / 3) * 3 + (Peer / 5) % 3) * 15 +
              (X / 5) * 5 + Peer % 5;
          unsigned Expected = Index + Repeat * (PeerIndex + 23);
          if (CBV)
            Expected += 5 * Repeat * (Repeat - 1) / 2;
          Good &= Words[Index] == Expected;
        }
    for (unsigned I = 180; I != Words.size(); ++I)
      Good &= Words[I] == 0x5a5a5a5a;
  }
  if (CBV && Good) {
    auto Previous = Words;
    Buffers[SingleCBV ? 1 : 2].SizeInBytes = 16;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == 0;
    for (unsigned I = 0; I < 180; ++I) {
      unsigned X = I % 15, Y = I / 15 % 6, Z = I / 90;
      unsigned Peer = (X % 5 + 5 * (Y % 3 + 3 * Z) + 1) % 30;
      unsigned PeerIndex = X / 5 * 5 + Peer % 5 +
                           15 * (Y / 3 * 3 + Peer / 5 % 3 + 6 * (Peer / 15));
      unsigned Bias = X % 2 ? (SingleCBV ? 0 : 23) : 33;
      Good &= Words[I] == Previous[I] + PeerIndex + Bias;
    }
    for (unsigned I = 180; I < Words.size(); ++I)
      Good &= Words[I] == Previous[I];
  }
  if (!CBV && Good) {
    ExecutionPolicy Execution;
    Desc.ValidateExecutionState = ExecutionPolicy::validate;
    Desc.ExecutionStateContext = &Execution;
    auto Before = Words;
    auto PreviousCalls = Policy.Calls[0].load();
    Bad = Desc;
    Bad.ExecutionFlags = ~FeMeWarpDispatchKnownFlags;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) == E_INVALIDARG &&
            Execution.Calls == 0 && Words == Before;
    Bad = Desc;
    Bad.GroupCount[0] = 0;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) == S_OK &&
            Execution.Calls == 0 && Policy.Calls[0] == PreviousCalls &&
            Words == Before;
    Good &=
        FeMeWarpDispatchCompute(Pipeline, &Desc) == DXGI_ERROR_DEVICE_REMOVED &&
        Execution.Calls == 1 && Policy.Calls[0] == PreviousCalls &&
        Words == Before;
    Execution.Calls = 0;
    Execution.CancelAt = 2;
    Good &=
        FeMeWarpDispatchCompute(Pipeline, &Desc) == DXGI_ERROR_DEVICE_REMOVED &&
        Execution.Calls == 2 && Policy.Calls[0] - PreviousCalls == 60;
    for (unsigned I = 0; I < Words.size(); ++I) {
      unsigned Expected = Before[I];
      if (I < 180) {
        unsigned X = I % 15, Y = I / 15 % 6, Z = I / 90;
        if (X < 5 && Y < 3) {
          unsigned Peer = ((Z * 3 + Y) * 5 + X + 1) % 30;
          unsigned PeerIndex =
              ((Peer / 15) * 6 + (Peer / 5) % 3) * 15 + Peer % 5;
          Expected += PeerIndex + 23;
        }
      }
      Good &= Words[I] == Expected;
    }
    Before = Words;
    Execution.Calls = 0;
    Execution.CancelAt = 1;
    Execution.Result = S_FALSE;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == E_UNEXPECTED &&
            Execution.Calls == 1 && Words == Before;
    Execution.Calls = 0;
    Execution.CancelAt = 2;
    Execution.Result = DXGI_ERROR_DEVICE_REMOVED;
    Policy.BlockedIndex = 0;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == E_ACCESSDENIED &&
            Execution.Calls == 1 && Words == Before;
    Execution.Calls = 0;
    Execution.CancelAt = ~0u;
    Policy.BlockedIndex = ~0u;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == S_OK &&
            Execution.Calls == 12;
    for (unsigned I = 0; I < Words.size(); ++I) {
      unsigned Expected = Before[I];
      if (I < 180) {
        unsigned X = I % 15, Y = I / 15 % 6, Z = I / 90;
        unsigned Peer = ((Z * 3 + Y % 3) * 5 + X % 5 + 1) % 30;
        unsigned PeerIndex =
            ((Peer / 15) * 6 + Y / 3 * 3 + (Peer / 5) % 3) * 15 + X / 5 * 5 +
            Peer % 5;
        Expected += PeerIndex + 23;
      }
      Good &= Words[I] == Expected;
    }
    Before = Words;
    PreviousCalls = Policy.Calls[0].load();
    Desc.ExecutionFlags = FeMeWarpDispatchCooperativeExecution;
    Execution.Calls = 0;
    Execution.CancelAt = 3;
    Good &=
        FeMeWarpDispatchCompute(Pipeline, &Desc) == DXGI_ERROR_DEVICE_REMOVED &&
        Execution.Calls == 3 && Policy.Calls[0] == PreviousCalls &&
        Words == Before;
    Execution.Calls = 0;
    Execution.CancelAt = 19;
    Good &=
        FeMeWarpDispatchCompute(Pipeline, &Desc) == DXGI_ERROR_DEVICE_REMOVED &&
        Execution.Calls == 19 && Policy.Calls[0] - PreviousCalls == 8;
    for (unsigned I = 0; I < Words.size(); ++I)
      Good &= Words[I] == Before[I] + (I < 4 ? I + 24 : 0);

    // Opted-in dispatches may validate each binding once and run groups
    // concurrently, each with its own groupshared storage.
    auto ExpectFullDispatch = [&](const std::vector<std::uint32_t> &Prior) {
      bool Match = true;
      for (unsigned I = 0; I < Words.size(); ++I) {
        unsigned Expected = Prior[I];
        if (I < 180) {
          unsigned X = I % 15, Y = I / 15 % 6, Z = I / 90;
          unsigned Peer = ((Z * 3 + Y % 3) * 5 + X % 5 + 1) % 30;
          unsigned PeerIndex =
              ((Peer / 15) * 6 + Y / 3 * 3 + (Peer / 5) % 3) * 15 + X / 5 * 5 +
              Peer % 5;
          Expected += PeerIndex + 23;
        }
        Match &= Words[I] == Expected;
      }
      return Match;
    };
    Desc.ValidateExecutionState = nullptr;
    Desc.ExecutionStateContext = nullptr;
    Desc.ExecutionFlags = FeMeWarpDispatchBindingScopedBufferValidation;
    Before = Words;
    PreviousCalls = Policy.Calls[0].load();
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == S_OK &&
            Policy.Calls[0] - PreviousCalls == 1 && ExpectFullDispatch(Before);
    Desc.ExecutionFlags = FeMeWarpDispatchConcurrentGroups |
                          FeMeWarpDispatchBindingScopedBufferValidation;
    Before = Words;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == S_OK &&
            ExpectFullDispatch(Before);
    Before = Words;
    Policy.BlockedIndex = 0;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == E_ACCESSDENIED &&
            Words == Before;
    Policy.BlockedIndex = ~0u;
  }
  FeMeWarpDestroyComputePipeline(Pipeline);
  return Good;
}

static bool testLoopCancellation(const std::vector<std::uint32_t> &Tokens,
                                 bool AccessFirst) {
  void *Shader = nullptr, *Pipeline = nullptr;
  FeMeWarpCompiledShaderInfo Info;
  if (FeMeWarpCompileDXILProgram(Tokens.data(),
                                 static_cast<std::uint32_t>(Tokens.size()),
                                 &Shader, &Info))
    return false;
  auto Result = FeMeWarpCreateComputePipeline(Shader, &Pipeline);
  FeMeWarpDestroyCompiledShader(Shader);
  if (Result)
    return false;

  std::array<std::uint32_t, 10> Words;
  Words.fill(0x5a5a5a5a);
  FeMeWarpBufferBinding Buffer;
  Buffer.Data = Words.data() + 2;
  Buffer.SizeInBytes = 5 * sizeof(Words[0]);
  FeMeWarpDispatchDesc Desc;
  Desc.BufferCount = 1;
  Desc.Buffers = &Buffer;
  Desc.ExecutionFlags = FeMeWarpDispatchCooperativeExecution;
  ExecutionPolicy Execution;
  Execution.CancelAt = 64;
  Desc.ValidateExecutionState = ExecutionPolicy::validate;
  Desc.ExecutionStateContext = &Execution;
  auto Before = Words;
  auto Empty = Desc;
  Empty.GroupCount[0] = 0;
  bool Good = FeMeWarpDispatchCompute(Pipeline, &Empty) == S_OK &&
              Execution.Calls == 0 && Words == Before;
  for (auto Cause :
       {DXGI_ERROR_DEVICE_REMOVED, DXGI_ERROR_DEVICE_HUNG,
        DXGI_ERROR_DEVICE_RESET, DXGI_ERROR_DRIVER_INTERNAL_ERROR, S_FALSE}) {
    Execution.Calls = 0;
    Execution.Result = Cause;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) ==
                (Cause == S_FALSE ? E_UNEXPECTED : Cause) &&
            Execution.Calls == Execution.CancelAt && Words == Before;
  }
  if (AccessFirst) {
    BufferAccessPolicy Access;
    Access.BlockedIndex = 0;
    Desc.ValidateBufferAccess = BufferAccessPolicy::validate;
    Desc.BufferAccessContext = &Access;
    Execution.Calls = 0;
    Execution.Result = DXGI_ERROR_DEVICE_REMOVED;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == E_ACCESSDENIED &&
            Execution.Calls == 2 && Access.Calls[0] > 0 && Words == Before;
  }
  FeMeWarpDestroyComputePipeline(Pipeline);
  if (!Good)
    std::fprintf(stderr,
                 "Loop cancellation failed: access-first=%u "
                 "execution-calls=%u\n",
                 AccessFirst, Execution.Calls);
  return Good;
}

static bool testCounterGuard(const std::vector<std::uint32_t> &Tokens,
                             bool Branch = false) {
  void *Shader = nullptr, *Pipeline = nullptr;
  FeMeWarpCompiledShaderInfo Info;
  if (FeMeWarpCompileDXILProgram(Tokens.data(),
                                 static_cast<std::uint32_t>(Tokens.size()),
                                 &Shader, &Info))
    return false;
  auto Result = FeMeWarpCreateComputePipeline(Shader, &Pipeline);
  FeMeWarpDestroyCompiledShader(Shader);
  if (Result)
    return false;
  struct Policy {
    bool Deny = true;
    bool HasCounter = true;
    std::atomic<unsigned> Calls{0};
    std::atomic<unsigned> DataCalls{0};
    static std::int32_t validate(void *Context, std::uint32_t Index,
                                 std::uint64_t Offset, std::uint64_t Size,
                                 std::uint32_t Flags) {
      auto &State = *static_cast<Policy *>(Context);
      if (Index || Size != sizeof(std::uint32_t) || Flags > 1 ||
          Offset > 3 * sizeof(std::uint32_t) || (Flags && Offset))
        return E_INVALIDARG;
      if (!Flags) {
        ++State.DataCalls;
        return S_OK;
      }
      ++State.Calls;
      if (!State.HasCounter)
        return E_INVALIDARG;
      return State.Deny ? E_ACCESSDENIED : S_OK;
    }
  } Access;
  std::array<std::uint32_t, 4> Data{11, 22, 33, 44};
  auto Before = Data;
  std::array<std::uint32_t, 3> Counters{0x5a5a5a5a, 19, 0x5a5a5a5a};
  FeMeWarpBufferBinding Buffer;
  Buffer.Data = Data.data();
  Buffer.SizeInBytes = sizeof(Data);
  Buffer.Kind = 1;
  Buffer.Stride = sizeof(Data[0]);
  Buffer.Register = 4;
  Buffer.CounterData = &Counters[1];
  Buffer.CounterSizeInBytes = sizeof(Counters[1]);
  FeMeWarpDispatchDesc Desc;
  Desc.Buffers = &Buffer;
  Desc.BufferCount = 1;
  Desc.GroupCount[0] = 0;
  Desc.ValidateBufferAccess = Policy::validate;
  Desc.BufferAccessContext = &Access;
  auto Dispatch = [&](std::int32_t Expected, const char *Phase) {
    auto Actual = FeMeWarpDispatchCompute(Pipeline, &Desc);
    if (Actual != Expected)
      std::fprintf(stderr,
                   "Counter %s: got 0x%08x, expected 0x%08x; counter/data "
                   "calls %u/%u\n",
                   Phase, static_cast<unsigned>(Actual),
                   static_cast<unsigned>(Expected), Access.Calls.load(),
                   Access.DataCalls.load());
    return Actual == Expected;
  };
  bool Good = Dispatch(S_OK, "empty") && Access.Calls == 0;
  if (!Branch) {
    Desc.GroupCount[0] = 3;
    Good &= Dispatch(E_ACCESSDENIED, "denied") && Access.Calls == 5 &&
            Counters[1] == 19;
    Access.Deny = false;
    Access.Calls = 0;
    Good &= Dispatch(S_OK, "valid") && Access.Calls == 15 &&
            Counters[1] == 34 && Data == Before;
  }
  Buffer.CounterData = nullptr;
  Buffer.CounterSizeInBytes = 0;
  Access.HasCounter = false;
  Access.Calls = 0;
  Desc.GroupCount[0] = 0;
  Good &= Dispatch(S_OK, "missing empty") && Access.Calls == 0;
  Desc.GroupCount[0] = 3;
  if (Branch) {
    Good &= Dispatch(S_OK, "dormant") && Access.Calls == 0 &&
            Access.DataCalls == 15 && Data == Before;
    Data.fill(0xffffffffu);
  }
  Before = Data;
  Good &= Dispatch(E_INVALIDARG, "missing active") && Access.Calls > 0 &&
          Data == Before;
  auto Calls = Access.Calls.load();
  Desc.ValidateBufferAccess = nullptr;
  Desc.BufferAccessContext = nullptr;
  Good &=
      Dispatch(S_OK, "unguarded") && Access.Calls == Calls && Data == Before;
  Desc.ValidateBufferAccess = Policy::validate;
  Desc.BufferAccessContext = &Access;
  Access.Calls = 0;
  Access.DataCalls = 0;
  Buffer.Data = nullptr;
  Buffer.SizeInBytes = 0;
  Good &= Dispatch(S_OK, "null") && Access.Calls == 0 &&
          Access.DataCalls == 0 && Counters[1] == (Branch ? 19u : 34u) &&
          Counters[0] == 0x5a5a5a5a && Counters[2] == 0x5a5a5a5a;
  FeMeWarpDestroyComputePipeline(Pipeline);
  return Good;
}

static FeMeWarpRootSignatureView
rootView(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC &Desc) {
  const auto &Root = Desc.Desc_1_1;
  FeMeWarpRootSignatureView View;
  View.Flags = Root.Flags;
  View.Context = &Desc;
  View.StaticSamplerCount = Root.NumStaticSamplers;
  for (UINT I = 0; I < Root.NumParameters; ++I) {
    const auto &Parameter = Root.pParameters[I];
    View.BindingCount +=
        Parameter.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE
            ? Parameter.DescriptorTable.NumDescriptorRanges
            : 1;
  }
  View.GetBinding = [](const void *Context, std::uint32_t Index,
                       FeMeWarpRootBinding *Output) -> std::int32_t {
    const auto &Root =
        static_cast<const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *>(Context)
            ->Desc_1_1;
    for (UINT I = 0; I < Root.NumParameters; ++I) {
      const auto &Parameter = Root.pParameters[I];
      if (Parameter.ParameterType ==
          D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
        const auto &Table = Parameter.DescriptorTable;
        if (Index < Table.NumDescriptorRanges) {
          const auto &Range = Table.pDescriptorRanges[Index];
          *Output = {sizeof(*Output),
                     std::uint32_t(Range.RangeType) + 1,
                     Range.RegisterSpace,
                     Range.BaseShaderRegister,
                     Range.NumDescriptors,
                     0,
                     std::uint32_t(Parameter.ShaderVisibility)};
          return S_OK;
        }
        Index -= Table.NumDescriptorRanges;
        continue;
      }
      if (Index) {
        --Index;
        continue;
      }
      bool Constants =
          Parameter.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
      *Output = {sizeof(*Output),
                 Parameter.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ? 1u
                 : Parameter.ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV
                     ? 2u
                     : 3u,
                 Constants ? Parameter.Constants.RegisterSpace
                           : Parameter.Descriptor.RegisterSpace,
                 Constants ? Parameter.Constants.ShaderRegister
                           : Parameter.Descriptor.ShaderRegister,
                 1,
                 std::uint32_t(Parameter.ParameterType),
                 std::uint32_t(Parameter.ShaderVisibility)};
      return S_OK;
    }
    return E_INVALIDARG;
  };
  View.GetStaticSampler =
      [](const void *Context, std::uint32_t Index,
         FeMeWarpRootStaticSampler *Output) -> std::int32_t {
    const auto &Root =
        static_cast<const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *>(Context)
            ->Desc_1_1;
    if (Index >= Root.NumStaticSamplers)
      return E_INVALIDARG;
    const auto &Sampler = Root.pStaticSamplers[Index];
    *Output = {sizeof(*Output), Sampler.RegisterSpace, Sampler.ShaderRegister,
               std::uint32_t(Sampler.Filter),
               std::uint32_t(Sampler.ShaderVisibility)};
    return S_OK;
  };
  return View;
}

static bool testRootCompatibility(const std::vector<std::uint32_t> &Tokens) {
  void *Shader = nullptr, *Pipeline = nullptr, *Retained = nullptr;
  FeMeWarpCompiledShaderInfo Info;
  if (FeMeWarpCompileDXILProgram(Tokens.data(),
                                 static_cast<std::uint32_t>(Tokens.size()),
                                 &Shader, &Info))
    return false;
  bool Good = FeMeWarpCreateComputePipeline(Shader, &Pipeline) == 0;
  FeMeWarpDestroyCompiledShader(Shader);
  if (!Good)
    return false;
  Good = FeMeWarpRetainComputePipeline(Pipeline, &Retained) == 0;
  FeMeWarpDestroyComputePipeline(Pipeline);
  if (!Good)
    return false;
  std::array<D3D12_DESCRIPTOR_RANGE1, 3> Ranges{{
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 3, 7,
       D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 2, 9,
       D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 5, 8,
       D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0},
  }};
  std::array<D3D12_ROOT_PARAMETER1, 5> Parameters{};
  for (UINT I = 0; I < 3; ++I) {
    Parameters[I].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    Parameters[I].DescriptorTable = {1, &Ranges[I]};
  }
  Parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  Parameters[3].Descriptor = {0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
  Parameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
  Parameters[4].Descriptor = {4, 6, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC};
  D3D12_VERSIONED_ROOT_SIGNATURE_DESC Desc{};
  Desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
  Desc.Desc_1_1 = {5, Parameters.data(), 0, nullptr,
                   D3D12_ROOT_SIGNATURE_FLAG_NONE};
  auto Check = [&](bool Accepted) {
    ID3DBlob *Blob = nullptr;
    HRESULT Result =
        D3D12SerializeVersionedRootSignature(&Desc, &Blob, nullptr);
    if (FAILED(Result) || !Blob) {
      if (Blob)
        Blob->Release();
      std::fprintf(stderr, "Cannot serialize root fixture: 0x%08lx\n", Result);
      return false;
    }
    auto *Bytes = static_cast<const std::uint8_t *>(Blob->GetBufferPointer());
    auto Size = static_cast<std::uint32_t>(Blob->GetBufferSize());
    auto Expected = Accepted ? S_OK : E_INVALIDARG;
    bool Passed =
        FeMeWarpValidateComputeRootSignature(Retained, Bytes, Size) == Expected;
    auto View = rootView(Desc);
    Passed &=
        FeMeWarpValidateNormalizedComputeRoot(Retained, &View) == Expected;
    Passed &= FeMeWarpValidateComputeRootSignature(Retained, Bytes, 3) ==
              E_INVALIDARG;
    Blob->Release();
    return Passed;
  };
  Good &= Check(true);
  auto Valid = rootView(Desc);
  Good &=
      FeMeWarpValidateNormalizedComputeRoot(nullptr, &Valid) == E_INVALIDARG;
  Good &=
      FeMeWarpValidateNormalizedComputeRoot(Retained, nullptr) == E_INVALIDARG;
  auto *UnreadableShader = reinterpret_cast<void *>(std::uintptr_t(1));
  Good &= FeMeWarpValidateNormalizedComputeRoot(UnreadableShader, nullptr) ==
          E_INVALIDARG;
  auto Invalid = Valid;
  Invalid.Size = 0;
  Good &= FeMeWarpValidateNormalizedComputeRoot(UnreadableShader, &Invalid) ==
          E_INVALIDARG;
  Good &=
      FeMeWarpValidateNormalizedComputeRoot(Retained, &Invalid) == E_INVALIDARG;
  Invalid = Valid;
  Invalid.Flags = 0x80000000u;
  Good &=
      FeMeWarpValidateNormalizedComputeRoot(Retained, &Invalid) == E_INVALIDARG;
  Invalid = Valid;
  Invalid.GetBinding = nullptr;
  Good &=
      FeMeWarpValidateNormalizedComputeRoot(Retained, &Invalid) == E_INVALIDARG;
  Invalid = Valid;
  Invalid.GetBinding = [](const void *, std::uint32_t,
                          FeMeWarpRootBinding *) -> std::int32_t {
    return S_FALSE;
  };
  Good &=
      FeMeWarpValidateNormalizedComputeRoot(Retained, &Invalid) == E_INVALIDARG;
  Invalid.GetBinding = [](const void *, std::uint32_t,
                          FeMeWarpRootBinding *) -> std::int32_t {
    return E_OUTOFMEMORY;
  };
  Good &= FeMeWarpValidateNormalizedComputeRoot(Retained, &Invalid) ==
          E_OUTOFMEMORY;
  Invalid.GetBinding = [](const void *, std::uint32_t,
                          FeMeWarpRootBinding *) -> std::int32_t {
    return E_FAIL;
  };
  Good &= FeMeWarpValidateNormalizedComputeRoot(Retained, &Invalid) == E_FAIL;
  Invalid.GetBinding = [](const void *, std::uint32_t,
                          FeMeWarpRootBinding *Output) -> std::int32_t {
    *Output = {sizeof(*Output), 1, 0, UINT32_MAX, 2, 0, 0};
    return S_OK;
  };
  Good &=
      FeMeWarpValidateNormalizedComputeRoot(Retained, &Invalid) == E_INVALIDARG;
  Invalid = Valid;
  Invalid.StaticSamplerCount = 1;
  Invalid.GetStaticSampler = nullptr;
  Good &=
      FeMeWarpValidateNormalizedComputeRoot(Retained, &Invalid) == E_INVALIDARG;
  Invalid.GetStaticSampler = [](const void *, std::uint32_t,
                                FeMeWarpRootStaticSampler *) -> std::int32_t {
    return S_FALSE;
  };
  Good &=
      FeMeWarpValidateNormalizedComputeRoot(Retained, &Invalid) == E_INVALIDARG;
  Invalid.GetStaticSampler =
      [](const void *, std::uint32_t,
         FeMeWarpRootStaticSampler *Output) -> std::int32_t {
    *Output = {sizeof(*Output), 0, 0, UINT32_MAX, 0};
    return S_OK;
  };
  Good &=
      FeMeWarpValidateNormalizedComputeRoot(Retained, &Invalid) == E_INVALIDARG;
  struct LateFailure {
    FeMeWarpRootSignatureView Valid;
    mutable std::uint32_t Calls = 0;
  } Late{Valid};
  Invalid = Valid;
  Invalid.Context = &Late;
  Invalid.GetBinding = [](const void *Context, std::uint32_t Index,
                          FeMeWarpRootBinding *Output) -> std::int32_t {
    const auto &State = *static_cast<const LateFailure *>(Context);
    if (++State.Calls > State.Valid.BindingCount)
      return E_OUTOFMEMORY;
    return State.Valid.GetBinding(State.Valid.Context, Index, Output);
  };
  Good &= FeMeWarpValidateNormalizedComputeRoot(Retained, &Invalid) ==
          E_OUTOFMEMORY;
  Good &= Check(true);
  Ranges[0].RegisterSpace = 8;
  Good &= Check(false);
  Ranges[0].RegisterSpace = 7;
  Ranges[0].NumDescriptors = 1;
  Good &= Check(false);
  Ranges[0].NumDescriptors = 2;
  Parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
  Good &= Check(false);
  Parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  std::array<D3D12_DESCRIPTOR_RANGE1, 2> Fragmented{Ranges[0], Ranges[0]};
  Fragmented[0].NumDescriptors = Fragmented[1].NumDescriptors = 1;
  Fragmented[1].BaseShaderRegister = 4;
  Fragmented[1].OffsetInDescriptorsFromTableStart = 1;
  Parameters[0].DescriptorTable = {2, Fragmented.data()};
  Good &= Check(false);
  Parameters[0].DescriptorTable = {1, &Ranges[0]};
  auto Texture = Parameters[1];
  Parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  Parameters[1].Descriptor = {2, 9, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
  Good &= Check(false);
  Parameters[1] = Texture;
  auto Constants = Parameters[4];
  Parameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  Parameters[4].Constants = {4, 6, 4};
  Good &= Check(true);
  Parameters[4] = Constants;
  auto SamplerTable = Parameters[2];
  Parameters[2] = Parameters[4];
  D3D12_STATIC_SAMPLER_DESC Sampler{D3D12_FILTER_MIN_MAG_MIP_POINT,
                                    D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                    D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                    D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                    0,
                                    1,
                                    D3D12_COMPARISON_FUNC_NEVER,
                                    D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE,
                                    0,
                                    1000,
                                    5,
                                    8,
                                    D3D12_SHADER_VISIBILITY_ALL};
  Desc.Desc_1_1.NumParameters = 4;
  Desc.Desc_1_1.NumStaticSamplers = 1;
  Desc.Desc_1_1.pStaticSamplers = &Sampler;
  Good &= Check(true);
  std::vector<D3D12_STATIC_SAMPLER_DESC> FullSamplers(2033, Sampler);
  for (UINT I = 0; I < FullSamplers.size(); ++I)
    FullSamplers[I].ShaderRegister = I;
  Desc.Desc_1_1.NumStaticSamplers = static_cast<UINT>(FullSamplers.size());
  Desc.Desc_1_1.pStaticSamplers = FullSamplers.data();
  Good &= Check(true);
  Desc.Desc_1_1.NumStaticSamplers = 1;
  Desc.Desc_1_1.pStaticSamplers = &Sampler;
  Sampler.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
  Good &= Check(false);
  Desc.Desc_1_1.NumParameters = 5;
  Desc.Desc_1_1.NumStaticSamplers = 0;
  Parameters[2] = SamplerTable;
  Good &= Check(true);
  const std::uint8_t InvalidBytes[] = {1, 2, 3};
  Good &= FeMeWarpValidateComputeRootSignature(nullptr, InvalidBytes, 3) ==
          E_INVALIDARG;
  Good &= FeMeWarpValidateComputeRootSignature(Retained, nullptr, 3) ==
          E_INVALIDARG;
  Good &= FeMeWarpValidateComputeRootSignature(Retained, InvalidBytes, 0) ==
          E_INVALIDARG;
  std::vector<std::uint8_t> LargeInvalid(65537);
  Good &= FeMeWarpValidateComputeRootSignature(
              Retained, LargeInvalid.data(),
              static_cast<std::uint32_t>(LargeInvalid.size())) == E_INVALIDARG;
  FeMeWarpBindingRequirement Requirement;
  Good &= FeMeWarpGetComputeBindingRequirement(nullptr, 0, &Requirement) ==
          E_INVALIDARG;
  Good &= FeMeWarpGetComputeBindingRequirement(Retained, 0, nullptr) ==
          E_INVALIDARG;
  Requirement.Size = 0;
  Good &= FeMeWarpGetComputeBindingRequirement(Retained, 0, &Requirement) ==
          E_INVALIDARG;
  Requirement.Size = sizeof(Requirement);
  bool FoundArray = false;
  for (UINT I = 0;; ++I) {
    HRESULT Result =
        FeMeWarpGetComputeBindingRequirement(Retained, I, &Requirement);
    if (Result == S_FALSE)
      break;
    if (FAILED(Result)) {
      Good = false;
      break;
    }
    FoundArray |= Requirement.Namespace == 1 && Requirement.Space == 7 &&
                  Requirement.Register == 3 && Requirement.Count == 2;
  }
  Good &= FoundArray;
  FeMeWarpDestroyComputePipeline(Retained);
  return Good;
}

static bool testRootStride(const std::vector<std::uint32_t> &Tokens,
                           unsigned Namespace, unsigned Stride) {
  void *Shader = nullptr, *Pipeline = nullptr;
  FeMeWarpCompiledShaderInfo Info;
  if (FeMeWarpCompileDXILProgram(Tokens.data(),
                                 static_cast<std::uint32_t>(Tokens.size()),
                                 &Shader, &Info))
    return false;
  HRESULT Result = FeMeWarpCreateComputePipeline(Shader, &Pipeline);
  FeMeWarpDestroyCompiledShader(Shader);
  if (FAILED(Result))
    return false;
  unsigned Register = Namespace == 1 ? 3 : 7;
  UINT64 Address = UINT64{Stride} * 65536;
  // Like stock WARP, any four-byte-aligned base is legal for any stride.
  bool Good =
      FeMeWarpValidateComputeRootBufferAddress(Pipeline, Namespace, 0, Register,
                                               Address) == S_OK &&
      FeMeWarpValidateComputeRootBufferAddress(Pipeline, Namespace, 0, Register,
                                               Address + 4) == S_OK &&
      FeMeWarpValidateComputeRootBufferAddress(Pipeline, Namespace, 0, Register,
                                               Address + Stride - 4) == S_OK &&
      FeMeWarpValidateComputeRootBufferAddress(Pipeline, Namespace, 0, Register,
                                               Address + 1) == E_INVALIDARG &&
      FeMeWarpValidateComputeRootBufferAddress(Pipeline, Namespace, 0, Register,
                                               Address + 6) == E_INVALIDARG &&
      FeMeWarpValidateComputeRootBufferAddress(Pipeline, Namespace, 0, Register,
                                               0) == S_OK &&
      FeMeWarpValidateComputeRootBufferAddress(nullptr, Namespace, 0, Register,
                                               Address) == E_INVALIDARG &&
      FeMeWarpValidateComputeRootBufferAddress(Pipeline, 4, 0, Register,
                                               Address) == E_INVALIDARG;
  FeMeWarpDestroyComputePipeline(Pipeline);
  return Good;
}

static bool testUAVClearPacking() {
  std::array<std::uint8_t, 18> Output;
  std::uint32_t Size = 0;
  const std::uint32_t Uint[] = {0xf1234567, 0x7654abcd, 0x2345fedc, 0x89abcdef};
  const float Float[] = {-0.5f, 0.25f, 1.5f, 0.5f};
  Output.fill(0xad);
  const std::uint8_t Integer[] = {0x67, 0xcd, 0xdc, 0xef};
  if (FeMeWarpPackUAVClear(DXGI_FORMAT_R8G8B8A8_SINT, 0, Uint,
                           Output.data() + 1, &Size) != S_OK ||
      Size != sizeof(Integer) ||
      std::memcmp(Output.data() + 1, Integer, sizeof(Integer)) ||
      Output.front() != 0xad || Output.back() != 0xad)
    return false;
  const std::uint8_t Normalized[] = {0, 64, 255, 128};
  if (FeMeWarpPackUAVClear(DXGI_FORMAT_R8G8B8A8_UNORM, 1, Float,
                           Output.data() + 1, &Size) != S_OK ||
      Size != sizeof(Normalized) ||
      std::memcmp(Output.data() + 1, Normalized, sizeof(Normalized)))
    return false;
  const std::uint16_t Half[] = {0xb800, 0x3400, 0x3e00, 0x3800};
  if (FeMeWarpPackUAVClear(DXGI_FORMAT_R16G16B16A16_FLOAT, 1, Float,
                           Output.data() + 1, &Size) != S_OK ||
      Size != sizeof(Half) ||
      std::memcmp(Output.data() + 1, Half, sizeof(Half)))
    return false;
  const float NaN[] = {std::numeric_limits<float>::quiet_NaN(), 0, 0, 0};
  if (FeMeWarpPackUAVClear(DXGI_FORMAT_R8_UNORM, 1, NaN, Output.data() + 1,
                           &Size) != S_OK ||
      Size != 1 || Output[1])
    return false;
  Output.fill(0xad);
  if (FeMeWarpPackUAVClear(DXGI_FORMAT_R8G8B8A8_SNORM, 1, NaN,
                           Output.data() + 1, &Size) != S_OK ||
      Size != 4 || Output[1])
    return false;
  // Integer clears keep only each packed channel's low bits.
  const std::uint32_t Packed1010102 = 0xedcf3567;
  if (FeMeWarpPackUAVClear(DXGI_FORMAT_R10G10B10A2_UINT, 0, Uint,
                           Output.data() + 1, &Size) != S_OK ||
      Size != 4 || std::memcmp(Output.data() + 1, &Packed1010102, 4))
    return false;
  const std::uint8_t Swizzled[] = {255, 64, 0, 128};
  if (FeMeWarpPackUAVClear(DXGI_FORMAT_B8G8R8A8_UNORM, 1, Float,
                           Output.data() + 1, &Size) != S_OK ||
      Size != sizeof(Swizzled) ||
      std::memcmp(Output.data() + 1, Swizzled, sizeof(Swizzled)))
    return false;
  if (FeMeWarpPackUAVClear(DXGI_FORMAT_A8_UNORM, 1, Float, Output.data() + 1,
                           &Size) != S_OK ||
      Size != 1 || Output[1] != 128)
    return false;
  const std::uint16_t Packed565 = 0x021f;
  if (FeMeWarpPackUAVClear(DXGI_FORMAT_B5G6R5_UNORM, 1, Float,
                           Output.data() + 1, &Size) != S_OK ||
      Size != 2 || std::memcmp(Output.data() + 1, &Packed565, 2))
    return false;
  const auto Unchanged = Output;
  Size = 99;
  if (FeMeWarpPackUAVClear(DXGI_FORMAT_UNKNOWN, 1, Float, Output.data() + 1,
                           &Size) != E_INVALIDARG ||
      Size || Output != Unchanged)
    return false;
  // Like stock WARP, float clears of integer views chop toward zero and
  // saturate each channel.
  const float Wide[] = {-3.75f, 300.5f, -200.0f, 2.5f};
  const std::uint8_t Saturated[] = {0, 255, 0, 2};
  const std::int8_t SignedSaturated[] = {-3, 127, -128, 2};
  if (FeMeWarpPackUAVClear(DXGI_FORMAT_R8G8B8A8_UINT, 1, Wide,
                           Output.data() + 1, &Size) != S_OK ||
      Size != 4 || std::memcmp(Output.data() + 1, Saturated, 4) ||
      FeMeWarpPackUAVClear(DXGI_FORMAT_R8G8B8A8_SINT, 1, Wide,
                           Output.data() + 1, &Size) != S_OK ||
      Size != 4 || std::memcmp(Output.data() + 1, SignedSaturated, 4))
    return false;
  Output = Unchanged;
  if (FeMeWarpPackUAVClear(DXGI_FORMAT_R32_FLOAT, 3, Float, Output.data() + 1,
                           &Size) != E_INVALIDARG ||
      Size || Output != Unchanged)
    return false;
  // Render-target clears encode sRGB and truncate integer channels.
  const std::uint8_t Encoded[] = {0, 137, 255, 128};
  if (FeMeWarpPackUAVClear(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 2, Float,
                           Output.data() + 1, &Size) != S_OK ||
      Size != sizeof(Encoded) ||
      std::memcmp(Output.data() + 1, Encoded, sizeof(Encoded)))
    return false;
  const float Fractional[] = {2.75f, 0, 0, 0};
  std::uint32_t Truncated = 0;
  return FeMeWarpPackUAVClear(DXGI_FORMAT_R32_UINT, 2, Fractional,
                              Output.data() + 1, &Size) == S_OK &&
         Size == 4 && (std::memcpy(&Truncated, Output.data() + 1, 4), true) &&
         Truncated == 2;
}

static bool readDXILProgram(const char *Path,
                            std::vector<std::uint32_t> &Program) {
  FILE *Input = nullptr;
  if (fopen_s(&Input, Path, "rb") || !Input)
    return false;
  std::vector<char> Bytes;
  char Buffer[4096];
  std::size_t Read;
  while ((Read = std::fread(Buffer, 1, sizeof(Buffer), Input)))
    Bytes.insert(Bytes.end(), Buffer, Buffer + Read);
  std::fclose(Input);
  auto Container = llvm::object::DXContainer::create(llvm::MemoryBufferRef(
      llvm::StringRef(Bytes.data(), Bytes.size()), "DXC fixture"));
  if (!Container) {
    llvm::consumeError(Container.takeError());
    return false;
  }
  for (const auto &Part : *Container) {
    if (std::memcmp(Part.Part.Name, "DXIL", 4) ||
        Part.Data.size() % sizeof(std::uint32_t))
      continue;
    Program.resize(Part.Data.size() / sizeof(std::uint32_t));
    std::memcpy(Program.data(), Part.Data.data(), Part.Data.size());
    return Program.size() >= 6;
  }
  return false;
}

// Draws one constant-color triangle covering the pixels with x + y < 7 of an
// 8x8 RGBA8 target, then the same triangle wound counterclockwise, which
// the default back-face culling discards.
static bool testGraphicsDraw(const std::vector<std::uint32_t> &Vertex,
                             const std::vector<std::uint32_t> &Pixel) {
  void *VS = nullptr, *PS = nullptr;
  FeMeWarpCompiledShaderInfo Info;
  if (FeMeWarpCompileDXILProgram(Vertex.data(),
                                 static_cast<std::uint32_t>(Vertex.size()), &VS,
                                 &Info) ||
      FeMeWarpCompileDXILProgram(
          Pixel.data(), static_cast<std::uint32_t>(Pixel.size()), &PS, &Info)) {
    std::fprintf(stderr, "graphics stages did not compile\n");
    return false;
  }
  std::printf("pixel stage=%u\n", Info.Stage);
  FeMeWarpInputElement Elements[2];
  Elements[0].Format = DXGI_FORMAT_R32G32_FLOAT;
  Elements[1].InputRegister = 1;
  Elements[1].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
  Elements[1].AlignedByteOffset = 8;
  FeMeWarpGraphicsPipelineDesc Desc;
  Desc.Raster.Cull = 2;
  Desc.RenderTargetFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  Desc.ElementCount = 2;
  Desc.Elements = Elements;
  void *Pipeline = nullptr;
  bool Passed = true;
  // A missing input-layout element, a swapped stage pair and an
  // unimplemented target format are all refused without a pipeline.
  Desc.ElementCount = 1;
  Passed &= FeMeWarpCreateGraphicsPipeline(VS, PS, &Desc, &Pipeline) ==
                E_INVALIDARG &&
            !Pipeline;
  Desc.ElementCount = 2;
  Passed &= FeMeWarpCreateGraphicsPipeline(PS, VS, &Desc, &Pipeline) ==
                E_INVALIDARG &&
            !Pipeline;
  Desc.RenderTargetFormats[0] = DXGI_FORMAT_R1_UNORM;
  Passed &=
      FeMeWarpCreateGraphicsPipeline(VS, PS, &Desc, &Pipeline) == E_NOTIMPL &&
      !Pipeline;
  Desc.RenderTargetFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  if (!Passed || FeMeWarpCreateGraphicsPipeline(VS, PS, &Desc, &Pipeline) ||
      !Pipeline) {
    std::fprintf(stderr, "graphics pipeline validation failure\n");
    return false;
  }
  FeMeWarpDestroyCompiledShader(VS);
  FeMeWarpDestroyCompiledShader(PS);
  const float Vertices[] = {-1, 1, 1, 0,  0,  1, 1, 1, 1,
                            0,  0, 1, -1, -1, 1, 0, 0, 1};
  const float Reversed[] = {1, 1, 0, 1,  0,  1, -1, 1, 0,
                            1, 0, 1, -1, -1, 0, 1,  0, 1};
  std::array<std::uint32_t, 64> Target;
  Target.fill(0x11111111u);
  FeMeWarpVertexBufferView View{Vertices, 3 * 6 * sizeof(float),
                                6 * sizeof(float)};
  FeMeWarpDrawDesc Draw;
  Draw.Topology = 4; // D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST
  Draw.VertexBufferCount = 1;
  Draw.VertexBuffers = &View;
  float Viewport[6] = {0, 0, 8, 8, 0, 1};
  Draw.ViewportCount = Draw.ScissorCount = 1;
  std::memcpy(Draw.Viewports[0], Viewport, sizeof(Viewport));
  Draw.Scissors[0][2] = Draw.Scissors[0][3] = 8;
  Draw.RenderTargets[0] = {
      Target.data(), sizeof(Target), DXGI_FORMAT_R8G8B8A8_UNORM, 8, 8, 8 * 4};
  Draw.CountPerInstance = 3;
  Draw.InstanceCount = 1;
  if (FeMeWarpDrawGraphics(Pipeline, &Draw))
    Passed = false;
  View.Data = Reversed;
  if (FeMeWarpDrawGraphics(Pipeline, &Draw))
    Passed = false;
  for (unsigned Y = 0; Y != 8; ++Y)
    for (unsigned X = 0; X != 8; ++X) {
      std::uint32_t Want = X + Y < 7 ? 0xff0000ffu : 0x11111111u;
      if (Target[Y * 8 + X] != Want) {
        std::fprintf(stderr, "pixel %u,%u = 0x%08x, want 0x%08x\n", X, Y,
                     Target[Y * 8 + X], Want);
        Passed = false;
      }
    }
  void *Retained = nullptr;
  Passed &= !FeMeWarpRetainGraphicsPipeline(Pipeline, &Retained) &&
            Retained == Pipeline;
  FeMeWarpDestroyGraphicsPipeline(Pipeline);
  FeMeWarpDestroyGraphicsPipeline(Retained);
  return Passed;
}

// Draws a mesh pipeline whose amplification group sends two colors through
// its payload to two mesh groups. Each draws one half of an 8x8 RGBA8 target
// split along its diagonal and a culled full-target primitive.
static bool testMeshDraw(const std::vector<std::uint32_t> &Mesh,
                         const std::vector<std::uint32_t> &Pixel,
                         const std::vector<std::uint32_t> &Amplification) {
  void *MS = nullptr, *PS = nullptr, *AS = nullptr;
  FeMeWarpCompiledShaderInfo Info;
  for (auto [Program, Shader] : {std::pair{&Mesh, &MS}, std::pair{&Pixel, &PS},
                                 std::pair{&Amplification, &AS}})
    if (FeMeWarpCompileDXILProgram(Program->data(),
                                   static_cast<std::uint32_t>(Program->size()),
                                   Shader, &Info)) {
      std::fprintf(stderr, "mesh stages did not compile\n");
      return false;
    }
  FeMeWarpGraphicsPipelineDesc Desc;
  Desc.RenderTargetFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  Desc.MeshShader = MS;
  Desc.AmplificationShader = AS;
  void *Pipeline = nullptr;
  bool Passed = true;
  // A vertex shader alongside a mesh shader and an amplification shader
  // without one are refused.
  Passed &= FeMeWarpCreateGraphicsPipeline(MS, PS, &Desc, &Pipeline) ==
                E_INVALIDARG &&
            !Pipeline;
  Desc.MeshShader = nullptr;
  Passed &= FeMeWarpCreateGraphicsPipeline(nullptr, PS, &Desc, &Pipeline) ==
                E_INVALIDARG &&
            !Pipeline;
  Desc.MeshShader = MS;
  if (!Passed ||
      FeMeWarpCreateGraphicsPipeline(nullptr, PS, &Desc, &Pipeline) ||
      !Pipeline) {
    std::fprintf(stderr, "mesh pipeline validation failure\n");
    return false;
  }
  FeMeWarpDestroyCompiledShader(MS);
  FeMeWarpDestroyCompiledShader(PS);
  FeMeWarpDestroyCompiledShader(AS);
  std::array<std::uint32_t, 64> Target;
  Target.fill(0x11111111u);
  FeMeWarpDrawDesc Draw;
  float Viewport[6] = {0, 0, 8, 8, 0, 1};
  Draw.ViewportCount = Draw.ScissorCount = 1;
  std::memcpy(Draw.Viewports[0], Viewport, sizeof(Viewport));
  Draw.Scissors[0][2] = Draw.Scissors[0][3] = 8;
  Draw.RenderTargets[0] = {
      Target.data(), sizeof(Target), DXGI_FORMAT_R8G8B8A8_UNORM, 8, 8, 8 * 4};
  FeMeWarpGraphicsStatistics Statistics;
  Draw.Statistics = &Statistics;
  // A zero dimension draws nothing.
  Draw.MeshGroupCount[0] = Draw.MeshGroupCount[1] = 1;
  if (FeMeWarpDrawGraphics(Pipeline, &Draw) || Statistics.ASInvocations)
    Passed = false;
  Draw.MeshGroupCount[2] = 1;
  if (FeMeWarpDrawGraphics(Pipeline, &Draw))
    Passed = false;
  std::printf("statistics as=%llu ms=%llu prims=%llu\n",
              static_cast<unsigned long long>(Statistics.ASInvocations),
              static_cast<unsigned long long>(Statistics.MSInvocations),
              static_cast<unsigned long long>(Statistics.MSPrimitives));
  for (unsigned Y = 0; Y != 8; ++Y)
    for (unsigned X = 0; X != 8; ++X) {
      std::uint32_t Got = Target[Y * 8 + X];
      bool Valid = X + Y < 7   ? Got == 0xff0000ffu
                   : X + Y > 7 ? Got == 0xff00ff00u
                               : Got == 0xff0000ffu || Got == 0xff00ff00u;
      if (!Valid) {
        std::fprintf(stderr, "pixel %u,%u = 0x%08x\n", X, Y, Got);
        Passed = false;
      }
    }
  FeMeWarpDestroyGraphicsPipeline(Pipeline);
  return Passed;
}

// Links every ray tracing export of a DXIL library into a pipeline (one
// group per general shader, one hit group of the closest-hit and any-hit
// shaders) and dispatches it over 4x4 rays against a one-triangle scene:
// instance 0 (InstanceID 6, mask 0xff) at identity, and instance 1
// (InstanceID 9, mask 0x02, hit group contribution 1) scaled by 2 in x and
// moved 10 along x, beyond every ray of the first.
//
// With Omm the triangle links a 4-state opacity micromap of subdivision
// level 1 through a UInt16 index buffer holding 0; its micro-triangles 0-3
// are transparent, opaque, unknown-transparent and unknown-opaque. The BLAS
// allows DISABLE_OMMS, and the TLAS holds it three times at identity: mask 1
// without flags, mask 2 with FORCE_OMM_2_STATE and mask 4 with
// DISABLE_OMMS. Each ray writes two uint4s, and the grid runs twice: with
// the pipeline's ALLOW_OPACITY_MICROMAPS and without it.
static bool testRayDispatch(const std::vector<std::uint32_t> &Library,
                            bool Omm = false) {
  std::vector<void *> Exports;
  std::vector<std::string> Names;
  std::vector<std::uint32_t> Stages;
  FeMeWarpCompiledShaderInfo Info;
  for (std::uint32_t Phase = 0; Phase == 0 || Phase < Info.ExportCount;
       ++Phase) {
    Info = {};
    Info.Phase = Phase;
    void *Shader = nullptr;
    if (FeMeWarpCompileDXILProgram(Library.data(),
                                   static_cast<std::uint32_t>(Library.size()),
                                   &Shader, &Info)) {
      std::fprintf(stderr, "library did not compile\n");
      return false;
    }
    std::printf("export %u stage=%u name=%s\n", Phase, Info.Stage,
                Info.ExportName);
    Exports.push_back(Shader);
    Names.push_back(Info.ExportName);
    Stages.push_back(Info.Stage);
  }
  // An out-of-range export is refused.
  Info = {};
  Info.Phase = static_cast<std::uint32_t>(Exports.size());
  void *Shader = nullptr;
  if (FeMeWarpCompileDXILProgram(Library.data(),
                                 static_cast<std::uint32_t>(Library.size()),
                                 &Shader, &Info) >= 0 ||
      Shader)
    return false;
  auto Find = [&](const char *Name) -> void * {
    for (std::size_t I = 0; I < Names.size(); ++I)
      if (Names[I] == Name)
        return Exports[I];
    return nullptr;
  };
  std::array<FeMeWarpRayGroupDesc, 4> Groups{};
  Groups[0].Identifier = 1;
  Groups[0].General = Find("RayGen");
  Groups[1].Identifier = 2;
  Groups[1].General = Find("Miss");
  Groups[2].Identifier = 3;
  Groups[2].ClosestHit = Find("ClosestHit");
  Groups[2].AnyHit = Find("AnyHit");
  Groups[3].Identifier = 4;
  Groups[3].General = Find("Callable");
  FeMeWarpRayPipelineDesc PipelineDesc;
  PipelineDesc.GroupCount = static_cast<std::uint32_t>(Groups.size());
  PipelineDesc.Groups = Groups.data();
  void *Pipeline = nullptr;
  void *PlainPipeline = nullptr;
  bool Passed = true;
  // A hit shader in a general slot, a duplicate identifier and a zero
  // identifier are refused.
  auto Bad = Groups;
  Bad[1].General = Find("ClosestHit");
  PipelineDesc.Groups = Bad.data();
  Passed &= FeMeWarpCreateRayPipeline(&PipelineDesc, &Pipeline) < 0;
  Bad = Groups;
  Bad[1].Identifier = 1;
  Passed &= FeMeWarpCreateRayPipeline(&PipelineDesc, &Pipeline) < 0;
  Bad = Groups;
  Bad[3].Identifier = 0;
  Passed &= FeMeWarpCreateRayPipeline(&PipelineDesc, &Pipeline) < 0;
  PipelineDesc.Groups = Groups.data();
  // So is an unknown pipeline flag.
  PipelineDesc.Flags = 0x80000000u;
  Passed &= FeMeWarpCreateRayPipeline(&PipelineDesc, &Pipeline) < 0;
  PipelineDesc.Flags = 0;
  if (Omm && (FeMeWarpCreateRayPipeline(&PipelineDesc, &PlainPipeline) ||
              !PlainPipeline))
    Passed = false;
  if (Omm)
    PipelineDesc.Flags = FeMeWarpRayPipelineAllowOpacityMicromaps;
  if (!Passed || FeMeWarpCreateRayPipeline(&PipelineDesc, &Pipeline) ||
      !Pipeline) {
    std::fprintf(stderr, "ray pipeline validation failure\n");
    return false;
  }
  for (auto *Export : Exports)
    FeMeWarpDestroyCompiledShader(Export);

  // One triangle over the lower-left half of the unit square at z = 0.
  const float Vertices[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
  FeMeWarpRTGeometry Triangle;
  Triangle.Data = reinterpret_cast<const std::uint8_t *>(Vertices);
  Triangle.DataSize = sizeof(Vertices);
  Triangle.Stride = 12;
  Triangle.Count = 3;
  Triangle.VertexFormat = 1; // R32G32B32Float
  Triangle.TriangleCount = 1;
  FeMeWarpRTBuildInputs Bottom;
  Bottom.GeometryCount = 1;
  Bottom.Geometries = &Triangle;
  std::uint64_t Sizes[3] = {};
  constexpr std::uint64_t BLASAddress = 0x10000, TLASAddress = 0x20000,
                          OMMAddress = 0x30000;
  std::vector<std::uint8_t> OMMArray;
  const std::uint16_t OmmIndex = 0;
  if (Omm) {
    // States 0-3 at 2 bits each, micro-triangle 0 in the low bits.
    const std::uint8_t Bits[1] = {0xe4};
    const std::uint32_t Desc[2] = {0, 1u | (2u << 16)}; // level 1, OC1_4_STATE
    FeMeWarpRTOmmHistogramEntry Histogram{1, 1, 2};
    FeMeWarpRTBuildInputs Array;
    Array.Kind = 3;
    Array.OmmHistogram = &Histogram;
    Array.OmmHistogramCount = 1;
    Array.OmmInputData = Bits;
    Array.OmmInputDataSize = sizeof(Bits);
    Array.OmmDescs = reinterpret_cast<const std::uint8_t *>(Desc);
    Array.OmmDescsSize = sizeof(Desc);
    Array.OmmDescStride = sizeof(Desc);
    std::uint64_t Built = 0;
    if (FeMeWarpRTGetPrebuildInfo(&Array, Sizes) || Sizes[1] || Sizes[2])
      return false;
    OMMArray.resize(Sizes[0]);
    if (FeMeWarpRTBuild(&Array, nullptr, 0, OMMArray.data(), OMMArray.size(),
                        nullptr, &Built))
      return false;
    Triangle.HasOmm = 1;
    Triangle.OmmArrayAddress = OMMAddress;
    Triangle.OmmIndexFormat = 2; // UInt16
    Triangle.OmmIndexData = reinterpret_cast<const std::uint8_t *>(&OmmIndex);
    Triangle.OmmIndexDataSize = sizeof(OmmIndex);
    Bottom.Flags = 0x80; // ALLOW_DISABLE_OMMS
  }
  if (FeMeWarpRTGetPrebuildInfo(&Bottom, Sizes))
    return false;
  std::vector<std::uint8_t> BLAS(Sizes[0]);
  std::uint64_t Used = 0;
  if (FeMeWarpRTBuild(&Bottom, nullptr, 0, BLAS.data(), BLAS.size(), nullptr,
                      &Used))
    return false;
  struct Scene {
    std::vector<std::uint8_t> *BLAS, *TLAS, *OMM;
  };
  std::vector<std::uint8_t> TLAS;
  Scene Memory{&BLAS, &TLAS, &OMMArray};
  FeMeWarpRTResolver Resolver;
  Resolver.Context = &Memory;
  Resolver.ResolveAccelerationStructure =
      [](void *Context, std::uint64_t Address, const std::uint8_t **Data,
         std::uint64_t *Size) -> std::int32_t {
    auto &S = *static_cast<Scene *>(Context);
    auto *Blob = Address == BLASAddress   ? S.BLAS
                 : Address == TLASAddress ? S.TLAS
                 : Address == OMMAddress  ? S.OMM
                                          : nullptr;
    if (!Blob)
      return 0;
    *Data = Blob->data();
    *Size = Blob->size();
    return 1;
  };
  D3D12_RAYTRACING_INSTANCE_DESC Instance{};
  Instance.Transform[0][0] = Instance.Transform[1][1] =
      Instance.Transform[2][2] = 1;
  Instance.InstanceID = 6;
  Instance.InstanceMask = 0xff;
  Instance.AccelerationStructure = BLASAddress;
  D3D12_RAYTRACING_INSTANCE_DESC Instances[2] = {Instance, Instance};
  Instances[1].Transform[0][0] = 2;
  Instances[1].Transform[0][3] = 10;
  Instances[1].InstanceID = 9;
  Instances[1].InstanceMask = 0x02;
  Instances[1].InstanceContributionToHitGroupIndex = 1;
  D3D12_RAYTRACING_INSTANCE_DESC OmmInstances[3] = {Instance, Instance,
                                                    Instance};
  for (unsigned I = 0; I < 3; ++I)
    OmmInstances[I].InstanceMask = 1u << I;
  OmmInstances[1].Flags = D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OMM_2_STATE;
  OmmInstances[2].Flags = D3D12_RAYTRACING_INSTANCE_FLAG_DISABLE_OMMS;
  FeMeWarpRTBuildInputs Top;
  Top.Kind = 2;
  Top.InstanceData =
      reinterpret_cast<const std::uint8_t *>(Omm ? OmmInstances : Instances);
  Top.InstanceDataSize = Omm ? sizeof(OmmInstances) : sizeof(Instances);
  Top.InstanceCount = Omm ? 3 : 2;
  if (FeMeWarpRTGetPrebuildInfo(&Top, Sizes))
    return false;
  TLAS.resize(Sizes[0]);
  if (FeMeWarpRTBuild(&Top, nullptr, 0, TLAS.data(), TLAS.size(), &Resolver,
                      &Used))
    return false;

  // Shader tables: one 32-byte identifier per record, the first eight bytes
  // naming a group. The two hit group and two miss records carry 32 bytes of
  // local data each: the dwords 0x100 + I in hit record 0, 0x200 + I in hit
  // record 1, 0x300 + I and 0x400 + I in the miss records.
  std::array<std::uint64_t, 4> RayGenTable{1}, CallableTable{4};
  std::array<std::uint64_t, 16> HitTable{3}, MissTable{2};
  HitTable[8] = 3;
  MissTable[8] = 2;
  auto FillLocal = [](std::array<std::uint64_t, 16> &Records,
                      std::uint32_t Record, std::uint32_t Base) {
    for (std::uint32_t I = 0; I < 8; I += 2)
      Records[Record * 8 + 4 + I / 2] =
          (std::uint64_t(Base + I + 1) << 32) | (Base + I);
  };
  FillLocal(HitTable, 0, 0x100);
  FillLocal(HitTable, 1, 0x200);
  FillLocal(MissTable, 0, 0x300);
  FillLocal(MissTable, 1, 0x400);
  FeMeWarpDispatchRaysDesc Rays;
  auto Table = [](const auto &Records, std::uint64_t Stride) {
    return FeMeWarpRayTable{
        reinterpret_cast<const std::uint8_t *>(Records.data()), Stride,
        sizeof(Records)};
  };
  Rays.RayGeneration = Table(RayGenTable, 32);
  Rays.Miss = Table(MissTable, 64);
  Rays.HitGroup = Table(HitTable, 64);
  Rays.Callable = Table(CallableTable, 32);
  Rays.Width = Rays.Height = 4;
  Rays.Depth = 1;
  std::uint64_t SceneAddress = TLASAddress;
  std::array<std::array<std::uint32_t, 4>, 32> Output{};
  std::array<FeMeWarpBufferBinding, 2> Buffers{};
  Buffers[0].Data = &SceneAddress;
  Buffers[0].SizeInBytes = sizeof(SceneAddress);
  Buffers[0].Namespace = 1;
  Buffers[1].Data = Output.data();
  Buffers[1].SizeInBytes = Omm ? sizeof(Output) : sizeof(Output) / 2;
  Buffers[1].Kind = 1;
  Buffers[1].Stride = 16;
  FeMeWarpDispatchDesc Desc;
  Desc.BufferCount = static_cast<std::uint32_t>(Buffers.size());
  Desc.Buffers = Buffers.data();
  Desc.RayResolver = &Resolver;
  // A ray pipeline needs a rays descriptor and no prepared workspace.
  void *Workspace = nullptr;
  FeMeWarpDispatchWorkspaceDesc WorkspaceDesc;
  Passed &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0 &&
            !FeMeWarpCreateComputeDispatchWorkspace(Pipeline, &WorkspaceDesc,
                                                    &Workspace) &&
            !Workspace;
  Desc.Rays = &Rays;
  for (void *Run : {Pipeline, PlainPipeline}) {
    if (!Run)
      continue;
    if (!Passed || FeMeWarpDispatchComputeWithWorkspace(Run, nullptr, &Desc)) {
      std::fprintf(stderr, "ray dispatch failed\n");
      Passed = false;
      break;
    }
    for (unsigned Y = 0; Y < 4; ++Y) {
      std::printf("%srow %u:",
                  !Omm              ? ""
                  : Run == Pipeline ? "allow "
                                    : "plain ",
                  Y);
      for (unsigned X = 0; X < 4; ++X)
        for (unsigned Half = 0; Half < (Omm ? 2u : 1u); ++Half) {
          const auto &V = Output[Half * 16 + Y * 4 + X];
          std::printf(" %x,%x,%x,%x", V[0], V[1], V[2], V[3]);
        }
      std::printf("\n");
    }
  }
  FeMeWarpDestroyComputePipeline(Pipeline);
  if (PlainPipeline)
    FeMeWarpDestroyComputePipeline(PlainPipeline);
  return Passed;
}

// Links the node exports of feme/test/Tools/warp-compiler-work-graph.hlsl into
// a work graph by name and dispatches it with two Entry records and one Rec
// record, printing the shared output buffer.
static bool testWorkGraph(const std::vector<std::uint32_t> &Library) {
  std::vector<void *> Exports;
  std::vector<std::string> Names;
  FeMeWarpCompiledShaderInfo Info;
  for (std::uint32_t Phase = 0; Phase == 0 || Phase < Info.ExportCount;
       ++Phase) {
    Info = {};
    Info.Phase = Phase;
    void *Shader = nullptr;
    if (FeMeWarpCompileDXILProgram(Library.data(),
                                   static_cast<std::uint32_t>(Library.size()),
                                   &Shader, &Info)) {
      std::fprintf(stderr, "library did not compile\n");
      return false;
    }
    std::printf("export %u stage=%u name=%s\n", Phase, Info.Stage,
                Info.ExportName);
    Exports.push_back(Shader);
    Names.push_back(Info.ExportName);
  }
  auto Find = [&](const char *Name) -> void * {
    for (std::size_t I = 0; I < Names.size(); ++I)
      if (Names[I] == Name)
        return Exports[I];
    return nullptr;
  };
  enum : std::uint32_t { Entry, Child, Mirror, Leaf, Sink, Rec, NodeCount };
  const std::uint32_t ChildTarget[] = {Child},
                      LeafTargets[] = {Leaf, UINT32_MAX}, SinkTarget[] = {Sink},
                      RecTarget[] = {Rec};
  FeMeWarpWorkGraphOutputDesc EntryOutputs[2], LeafOutput, RecOutput;
  EntryOutputs[0] = {8, 2, UINT32_MAX, 1, ChildTarget};
  EntryOutputs[1] = {8, 1, UINT32_MAX, 2, LeafTargets};
  LeafOutput = {0, 2, UINT32_MAX, 1, SinkTarget};
  RecOutput = {4, 1, UINT32_MAX, 1, RecTarget};
  std::array<FeMeWarpWorkGraphNodeDesc, NodeCount> Nodes{};
  Nodes[Entry].Shader = Find("Entry");
  Nodes[Entry].InputRecordSize = 16;
  Nodes[Entry].MaxDispatchGrid[0] = 4;
  Nodes[Entry].MaxDispatchGrid[1] = Nodes[Entry].MaxDispatchGrid[2] = 1;
  Nodes[Entry].GridComponents = 3;
  Nodes[Entry].OutputCount = 2;
  Nodes[Entry].Outputs = EntryOutputs;
  for (auto Index : {Child, Mirror}) {
    Nodes[Index].Shader = Find(Index == Child ? "Child" : "Mirror");
    Nodes[Index].Launch = FeMeWarpNodeLaunch::Coalescing;
    Nodes[Index].InputRecordSize = 8;
    Nodes[Index].InputMaxRecords = 4;
  }
  Nodes[Mirror].ShareInputOf = Child;
  Nodes[Leaf].Shader = Find("Leaf");
  Nodes[Leaf].Launch = FeMeWarpNodeLaunch::Thread;
  Nodes[Leaf].InputRecordSize = 8;
  Nodes[Leaf].OutputCount = 1;
  Nodes[Leaf].Outputs = &LeafOutput;
  Nodes[Sink].Shader = Find("Sink");
  Nodes[Sink].Launch = FeMeWarpNodeLaunch::Coalescing;
  Nodes[Sink].InputMaxRecords = 8;
  Nodes[Rec].Shader = Find("Rec");
  Nodes[Rec].InputRecordSize = 4;
  Nodes[Rec].DispatchGrid[0] = 2;
  Nodes[Rec].DispatchGrid[1] = Nodes[Rec].DispatchGrid[2] = 1;
  Nodes[Rec].MaxRecursionDepth = 3;
  Nodes[Rec].OutputCount = 1;
  Nodes[Rec].Outputs = &RecOutput;
  FeMeWarpWorkGraphDesc GraphDesc;
  GraphDesc.NodeCount = NodeCount;
  GraphDesc.Nodes = Nodes.data();
  void *Graph = nullptr;
  bool Passed = true;
  // A record size mismatch, a cycle through two nodes and a bad sharer are
  // refused.
  auto Bad = Nodes;
  Bad[Child].InputRecordSize = 12;
  Bad[Mirror].InputRecordSize = 12;
  GraphDesc.Nodes = Bad.data();
  Passed &= FeMeWarpCreateWorkGraph(&GraphDesc, &Graph) < 0 && !Graph;
  Bad = Nodes;
  const std::uint32_t EntryTarget[] = {Entry};
  FeMeWarpWorkGraphOutputDesc Back = {16, 1, UINT32_MAX, 1, EntryTarget};
  Bad[Rec].InputRecordSize = 16;
  Bad[Rec].Outputs = &Back;
  Bad[Entry].Outputs = nullptr;
  Bad[Entry].OutputCount = 0;
  FeMeWarpWorkGraphOutputDesc Forward = {16, 1, UINT32_MAX, 1, RecTarget};
  Bad[Entry].Outputs = &Forward;
  Bad[Entry].OutputCount = 1;
  Passed &= FeMeWarpCreateWorkGraph(&GraphDesc, &Graph) < 0 && !Graph;
  Bad = Nodes;
  Bad[Child].ShareInputOf = Mirror;
  Passed &= FeMeWarpCreateWorkGraph(&GraphDesc, &Graph) < 0 && !Graph;
  GraphDesc.Nodes = Nodes.data();
  if (!Passed || FeMeWarpCreateWorkGraph(&GraphDesc, &Graph) || !Graph) {
    std::fprintf(stderr, "work graph validation failure\n");
    return false;
  }
  for (auto *Export : Exports)
    FeMeWarpDestroyCompiledShader(Export);
  FeMeWarpWorkGraphMemory Memory;
  if (FeMeWarpGetWorkGraphMemory(Graph, &Memory) ||
      Memory.MaxSizeInBytes < Memory.MinSizeInBytes)
    return false;
  std::printf("memory min=%llu granularity=%llu\n",
              static_cast<unsigned long long>(Memory.MinSizeInBytes),
              static_cast<unsigned long long>(Memory.SizeInBytesGranularity));

  std::array<std::uint32_t, 64> Output{};
  FeMeWarpBufferBinding Buffer;
  Buffer.Data = Output.data();
  Buffer.SizeInBytes = sizeof(Output);
  Buffer.Kind = 1;
  Buffer.Stride = 4;
  const std::uint32_t EntryRecords[2][4] = {{3, 1, 1, 5}, {9, 1, 1, 7}};
  const std::uint32_t RecRecord = 0;
  FeMeWarpGraphInput Inputs[2];
  Inputs[0] = {Entry, 2, sizeof(EntryRecords[0]), EntryRecords};
  Inputs[1] = {Rec, 1, sizeof(RecRecord), &RecRecord};
  std::vector<std::uint64_t> Backing(Memory.MinSizeInBytes / 8);
  FeMeWarpDispatchGraphDesc Dispatch;
  Dispatch.Backing = Backing.data();
  Dispatch.BackingSize = 16;
  Dispatch.InputCount = 2;
  Dispatch.Inputs = Inputs;
  std::uint64_t Invocations = 0;
  Dispatch.Invocations = &Invocations;
  FeMeWarpDispatchDesc Desc;
  Desc.BufferCount = 1;
  Desc.Buffers = &Buffer;
  // A work graph needs a graph descriptor and backing memory.
  Passed &= FeMeWarpDispatchCompute(Graph, &Desc) < 0;
  Desc.Graph = &Dispatch;
  if (FeMeWarpDispatchCompute(Graph, &Desc) < 0)
    std::puts("small backing refused");
  Dispatch.BackingSize = Memory.MinSizeInBytes;
  if (!Passed || FeMeWarpDispatchCompute(Graph, &Desc)) {
    std::fprintf(stderr, "work graph dispatch failed\n");
    FeMeWarpDestroyComputePipeline(Graph);
    return false;
  }
  std::printf("invocations=%llu\n",
              static_cast<unsigned long long>(Invocations));
  auto Print = [&](const char *Label, unsigned First, unsigned Count) {
    std::printf("%s", Label);
    for (unsigned I = First; I < First + Count; ++I)
      std::printf(" %u", Output[I]);
  };
  Print("child", 0, 16);
  Print("\nmirror", 16, 16);
  Print("\nleaf", 32, 10);
  Print(" valid", 46, 2);
  std::printf("\nchild records=%u launches=%u\n", Output[48], Output[49]);
  Print("sink", 50, 1);
  Print("\nrec", 52, 4);
  std::printf("\n");
  FeMeWarpDestroyComputePipeline(Graph);
  return Passed;
}

// Links warp-compiler-mesh-node-graph.hlsl's broadcasting Entry and mesh
// nodes Quads and Tiles (each with a mesh pipeline of its export and PS) and
// renders them into a 16x16 R32_UINT target, checking every pixel against
// the rectangles the records describe.
static bool testMeshNodeGraph(const std::vector<std::uint32_t> &Library) {
  std::vector<void *> Exports;
  std::vector<std::string> Names;
  FeMeWarpCompiledShaderInfo Info;
  for (std::uint32_t Phase = 0; Phase == 0 || Phase < Info.ExportCount;
       ++Phase) {
    Info = {};
    Info.Phase = Phase;
    void *Shader = nullptr;
    if (FeMeWarpCompileDXILProgram(Library.data(),
                                   static_cast<std::uint32_t>(Library.size()),
                                   &Shader, &Info)) {
      std::fprintf(stderr, "library did not compile\n");
      return false;
    }
    std::printf("export %u stage=%u name=%s\n", Phase, Info.Stage,
                Info.ExportName);
    Exports.push_back(Shader);
    Names.push_back(Info.ExportName);
  }
  auto Find = [&](const char *Name) -> void * {
    for (std::size_t I = 0; I < Names.size(); ++I)
      if (Names[I] == Name)
        return Exports[I];
    return nullptr;
  };
  constexpr std::uint32_t R32Uint = 42;
  void *Pipelines[2] = {};
  for (int I = 0; I < 2; ++I) {
    FeMeWarpGraphicsPipelineDesc Desc;
    Desc.RenderTargetFormats[0] = R32Uint;
    Desc.MeshShader = Find(I ? "Tiles" : "Quads");
    if (!Desc.MeshShader || !Find("PS") ||
        FeMeWarpCreateGraphicsPipeline(nullptr, Find("PS"), &Desc,
                                       &Pipelines[I])) {
      std::fprintf(stderr, "mesh node pipeline failure\n");
      return false;
    }
  }
  enum : std::uint32_t { Entry, Quads, Tiles, NodeCount };
  const std::uint32_t QuadsTarget[] = {Quads};
  FeMeWarpWorkGraphOutputDesc EntryOutput = {16, 4, UINT32_MAX, 1, QuadsTarget};
  std::array<FeMeWarpWorkGraphNodeDesc, NodeCount> Nodes{};
  Nodes[Entry].Shader = Find("Entry");
  Nodes[Entry].InputRecordSize = 16;
  Nodes[Entry].DispatchGrid[0] = Nodes[Entry].DispatchGrid[1] =
      Nodes[Entry].DispatchGrid[2] = 1;
  Nodes[Entry].OutputCount = 1;
  Nodes[Entry].Outputs = &EntryOutput;
  Nodes[Quads].Shader = Find("Quads");
  Nodes[Quads].Launch = FeMeWarpNodeLaunch::Mesh;
  Nodes[Quads].InputRecordSize = 16;
  Nodes[Quads].MaxDispatchGrid[0] = 4;
  Nodes[Quads].MaxDispatchGrid[1] = Nodes[Quads].MaxDispatchGrid[2] = 1;
  Nodes[Quads].GridComponents = 1;
  Nodes[Quads].GraphicsPipeline = Pipelines[0];
  Nodes[Tiles].Shader = Find("Tiles");
  Nodes[Tiles].Launch = FeMeWarpNodeLaunch::Mesh;
  Nodes[Tiles].InputRecordSize = 16;
  Nodes[Tiles].DispatchGrid[0] = 2;
  Nodes[Tiles].DispatchGrid[1] = Nodes[Tiles].DispatchGrid[2] = 1;
  Nodes[Tiles].GraphicsPipeline = Pipelines[1];
  FeMeWarpWorkGraphDesc GraphDesc;
  GraphDesc.NodeCount = NodeCount;
  void *Graph = nullptr;
  // Mesh launches need their own mesh pipeline, no outputs and a mesh
  // export; a mesh export needs a mesh launch, and a grid field must fit
  // in the record.
  unsigned Refused = 0;
  auto Refuse = [&](auto Break) {
    auto Bad = Nodes;
    Break(Bad);
    GraphDesc.Nodes = Bad.data();
    if (FeMeWarpCreateWorkGraph(&GraphDesc, &Graph) < 0 && !Graph)
      ++Refused;
    else if (Graph)
      FeMeWarpDestroyComputePipeline(std::exchange(Graph, nullptr));
  };
  Refuse([](auto &Bad) { Bad[Quads].GraphicsPipeline = nullptr; });
  Refuse([&](auto &Bad) { Bad[Quads].GraphicsPipeline = Pipelines[1]; });
  Refuse([&](auto &Bad) {
    Bad[Quads].OutputCount = 1;
    Bad[Quads].Outputs = &EntryOutput;
  });
  Refuse([&](auto &Bad) {
    Bad[Entry].Launch = FeMeWarpNodeLaunch::Mesh;
    Bad[Entry].GraphicsPipeline = Pipelines[0];
  });
  Refuse([](auto &Bad) {
    Bad[Tiles].Launch = FeMeWarpNodeLaunch::Broadcasting;
    Bad[Tiles].GraphicsPipeline = nullptr;
  });
  Refuse([](auto &Bad) { Bad[Quads].GridOffset = 16; });
  GraphDesc.Nodes = Nodes.data();
  bool Passed = FeMeWarpCreateWorkGraph(&GraphDesc, &Graph) == 0 && Graph;
  // The graph retains the pipelines and exports.
  for (auto *Pipeline : Pipelines)
    FeMeWarpDestroyGraphicsPipeline(Pipeline);
  for (auto *Export : Exports)
    FeMeWarpDestroyCompiledShader(Export);
  FeMeWarpWorkGraphMemory Memory;
  if (!Passed || FeMeWarpGetWorkGraphMemory(Graph, &Memory)) {
    std::fprintf(stderr, "mesh node graph validation failure\n");
    return false;
  }
  std::printf("memory min=%llu granularity=%llu\n",
              static_cast<unsigned long long>(Memory.MinSizeInBytes),
              static_cast<unsigned long long>(Memory.SizeInBytesGranularity));

  std::array<std::uint32_t, 8> Log{};
  std::array<std::uint32_t, 16> Palette;
  for (std::uint32_t I = 0; I < Palette.size(); ++I)
    Palette[I] = 0xC0DE0000u + I * 0x101u;
  FeMeWarpBufferBinding Buffers[2];
  Buffers[0].Data = Log.data();
  Buffers[0].SizeInBytes = sizeof(Log);
  Buffers[0].Kind = 1;
  Buffers[0].Stride = 4;
  Buffers[1] = Buffers[0];
  Buffers[1].Data = Palette.data();
  Buffers[1].SizeInBytes = sizeof(Palette);
  Buffers[1].Namespace = 1;
  struct Record {
    std::uint32_t X, Y, Size, Color;
  };
  const Record EntryRecord = {0, 0, 0, 0};
  const Record TileRecords[2] = {{0, 10, 2, 5}, {8, 12, 3, 6}};
  FeMeWarpGraphInput Inputs[2];
  Inputs[0] = {Entry, 1, sizeof(Record), &EntryRecord};
  Inputs[1] = {Tiles, 2, sizeof(Record), TileRecords};
  std::vector<std::uint64_t> Backing(Memory.MinSizeInBytes / 8);
  FeMeWarpDispatchGraphDesc Dispatch;
  Dispatch.Backing = Backing.data();
  Dispatch.BackingSize = Memory.MinSizeInBytes;
  Dispatch.InputCount = 2;
  Dispatch.Inputs = Inputs;
  FeMeWarpDispatchDesc Desc;
  Desc.BufferCount = 2;
  Desc.Buffers = Buffers;
  Desc.Graph = &Dispatch;
  constexpr std::uint32_t Clear = 0xDEADBEEFu;
  std::array<std::uint32_t, 256> Target;
  Target.fill(Clear);
  FeMeWarpDrawDesc Draw;
  float Viewport[6] = {0, 0, 16, 16, 0, 1};
  Draw.ViewportCount = Draw.ScissorCount = 1;
  std::memcpy(Draw.Viewports[0], Viewport, sizeof(Viewport));
  Draw.Scissors[0][2] = Draw.Scissors[0][3] = 16;
  Draw.RenderTargets[0] = {Target.data(), sizeof(Target), R32Uint, 16, 16,
                           16 * 4};
  FeMeWarpGraphicsStatistics Statistics;
  Draw.Statistics = &Statistics;
  // A malformed draw descriptor is refused.
  Draw.Size = 0;
  Dispatch.Draw = &Draw;
  if (FeMeWarpDispatchCompute(Graph, &Desc) < 0)
    ++Refused;
  Draw.Size = sizeof(Draw);
  std::printf("refused %u\n", Refused);
  auto Changed = [&] {
    return std::count_if(Target.begin(), Target.end(),
                         [&](std::uint32_t Texel) { return Texel != Clear; });
  };
  // Without draw state, Entry runs and the mesh nodes draw nowhere.
  Dispatch.Draw = nullptr;
  if (FeMeWarpDispatchCompute(Graph, &Desc)) {
    std::fprintf(stderr, "mesh node graph dispatch failed\n");
    FeMeWarpDestroyComputePipeline(Graph);
    return false;
  }
  std::printf("no draw state: log %u pixels %lld\n", Log[0],
              static_cast<long long>(Changed()));
  Log.fill(0);
  Dispatch.Draw = &Draw;
  if (FeMeWarpDispatchCompute(Graph, &Desc)) {
    std::fprintf(stderr, "mesh node graph dispatch failed\n");
    FeMeWarpDestroyComputePipeline(Graph);
    return false;
  }
  FeMeWarpDestroyComputePipeline(Graph);
  std::printf("log %u %u %u %u %u\n", Log[0], Log[1], Log[2], Log[3], Log[4]);
  std::printf("statistics ms=%llu prims=%llu\n",
              static_cast<unsigned long long>(Statistics.MSInvocations),
              static_cast<unsigned long long>(Statistics.MSPrimitives));
  // Entry's records: grid 1 at (0, 0), grid 2 at (8, 0), grid 9 clamped to
  // 4 at (0, 4) and grid 0, dropped; each group draws 4x4 pixels 4 apart.
  std::vector<Record> Rects;
  const Record Quad[] = {{0, 0, 1, 1}, {8, 0, 2, 2}, {0, 4, 4, 3}};
  for (const auto &R : Quad)
    for (std::uint32_t G = 0; G < R.Size; ++G)
      Rects.push_back({R.X + G * 4, R.Y, 4, R.Color});
  for (const auto &R : TileRecords)
    for (std::uint32_t G = 0; G < 2; ++G)
      Rects.push_back({R.X + G * 4, R.Y, R.Size, R.Color});
  unsigned Covered = 0, Mismatches = 0;
  for (std::uint32_t Y = 0; Y < 16; ++Y)
    for (std::uint32_t X = 0; X < 16; ++X) {
      std::uint32_t Expected = Clear;
      for (const auto &R : Rects)
        if (X >= R.X && X < R.X + R.Size && Y >= R.Y && Y < R.Y + R.Size)
          Expected = Palette[R.Color];
      Covered += Expected != Clear;
      if (Target[Y * 16 + X] != Expected && Mismatches++ < 8)
        std::fprintf(stderr, "pixel %u,%u = 0x%08x, expected 0x%08x\n", X, Y,
                     Target[Y * 16 + X], Expected);
    }
  std::printf("pixels %u mismatches %u\n", Covered, Mismatches);
  return Passed && !Mismatches;
}

// A library that calls a function another library defines compiles only
// when that library follows it in the program buffer.
static bool testLibraryLink(const std::vector<std::uint32_t> &Caller,
                            const std::vector<std::uint32_t> &Helper) {
  auto Compiles = [](const std::vector<std::uint32_t> &Program,
                     std::uint32_t Phase, std::uint32_t &Count) {
    FeMeWarpCompiledShaderInfo Info;
    Info.Phase = Phase;
    void *Shader = nullptr;
    if (FeMeWarpCompileDXILProgram(Program.data(),
                                   static_cast<std::uint32_t>(Program.size()),
                                   &Shader, &Info))
      return false;
    Count = Info.ExportCount;
    FeMeWarpDestroyCompiledShader(Shader);
    return true;
  };
  std::uint32_t Count = 1;
  for (std::uint32_t Phase = 0; Phase < Count; ++Phase)
    if (!Compiles(Caller, Phase, Count))
      std::printf("unlinked export %u refused\n", Phase);
  std::vector<std::uint32_t> Truncated(Caller);
  Truncated.insert(Truncated.end(), Helper.begin(), Helper.begin() + 4);
  if (!Compiles(Truncated, 0, Count))
    std::puts("truncated library refused");
  std::vector<std::uint32_t> Linked(Caller);
  Linked.insert(Linked.end(), Helper.begin(), Helper.end());
  return testRayDispatch(Linked);
}

// Dispatches the compute shader of
// feme/test/Tools/warp-compiler-ray-query-pre-sm69.hlsl, compiled for SM 6.5
// (Pre) and SM 6.9 (Post), through compute pipelines with and without
// FeMeWarpPipelineRayQueryPreSM69OpacityMicromaps. Its four threads query the
// centroids of the transparent, opaque, unknown-transparent and
// unknown-opaque micro-triangles of a level 1 4-state OMM over the
// non-opaque triangle (0,0,0) (1,0,0) (0,1,0).
static bool testRayQueryPreSM69(const std::vector<std::uint32_t> &Pre,
                                const std::vector<std::uint32_t> &Post) {
  const float Vertices[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
  // States 0-3 at 2 bits each, micro-triangle 0 in the low bits.
  const std::uint8_t Bits[1] = {0xe4};
  const std::uint32_t OmmDesc[2] = {0, 1u | (2u << 16)}; // level 1, 4-state
  const std::uint16_t OmmIndex = 0;
  FeMeWarpRTOmmHistogramEntry Histogram{1, 1, 2};
  FeMeWarpRTBuildInputs Array;
  Array.Kind = 3;
  Array.OmmHistogram = &Histogram;
  Array.OmmHistogramCount = 1;
  Array.OmmInputData = Bits;
  Array.OmmInputDataSize = sizeof(Bits);
  Array.OmmDescs = reinterpret_cast<const std::uint8_t *>(OmmDesc);
  Array.OmmDescsSize = sizeof(OmmDesc);
  Array.OmmDescStride = sizeof(OmmDesc);
  constexpr std::uint64_t BLASAddress = 0x10000, TLASAddress = 0x20000,
                          OMMAddress = 0x30000;
  FeMeWarpRTGeometry Triangle;
  Triangle.Data = reinterpret_cast<const std::uint8_t *>(Vertices);
  Triangle.DataSize = sizeof(Vertices);
  Triangle.Stride = 12;
  Triangle.Count = 3;
  Triangle.VertexFormat = 1; // R32G32B32Float
  Triangle.TriangleCount = 1;
  Triangle.HasOmm = 1;
  Triangle.OmmArrayAddress = OMMAddress;
  Triangle.OmmIndexFormat = 2; // UInt16
  Triangle.OmmIndexData = reinterpret_cast<const std::uint8_t *>(&OmmIndex);
  Triangle.OmmIndexDataSize = sizeof(OmmIndex);
  FeMeWarpRTBuildInputs Bottom;
  Bottom.GeometryCount = 1;
  Bottom.Geometries = &Triangle;
  D3D12_RAYTRACING_INSTANCE_DESC Instance{};
  Instance.Transform[0][0] = Instance.Transform[1][1] =
      Instance.Transform[2][2] = 1;
  Instance.InstanceMask = 0xff;
  Instance.AccelerationStructure = BLASAddress;
  FeMeWarpRTBuildInputs Top;
  Top.Kind = 2;
  Top.InstanceData = reinterpret_cast<const std::uint8_t *>(&Instance);
  Top.InstanceDataSize = sizeof(Instance);
  Top.InstanceCount = 1;
  std::vector<std::uint8_t> Blobs[3]; // OMM array, BLAS, TLAS.
  FeMeWarpRTResolver Resolver;
  Resolver.Context = Blobs;
  Resolver.ResolveAccelerationStructure =
      [](void *Context, std::uint64_t Address, const std::uint8_t **Data,
         std::uint64_t *Size) -> std::int32_t {
    auto *Blob = static_cast<std::vector<std::uint8_t> *>(Context);
    std::uint64_t Index = Address / 0x10000 % 3;
    if (Address % 0x10000 || Address > OMMAddress || !Address)
      return 0;
    *Data = Blob[Index].data();
    *Size = Blob[Index].size();
    return 1;
  };
  for (auto [Inputs, Blob] :
       {std::pair{&Array, &Blobs[0]}, std::pair{&Bottom, &Blobs[1]},
        std::pair{&Top, &Blobs[2]}}) {
    std::uint64_t Sizes[3] = {}, Used = 0;
    if (FeMeWarpRTGetPrebuildInfo(Inputs, Sizes))
      return false;
    Blob->resize(Sizes[0]);
    if (FeMeWarpRTBuild(Inputs, nullptr, 0, Blob->data(), Blob->size(),
                        &Resolver, &Used))
      return false;
  }
  bool Passed = true;
  for (auto [Program, Name] :
       {std::pair{&Pre, "sm6.5"}, std::pair{&Post, "sm6.9"}}) {
    void *Shader = nullptr;
    FeMeWarpCompiledShaderInfo Info;
    if (FeMeWarpCompileDXILProgram(Program->data(),
                                   static_cast<std::uint32_t>(Program->size()),
                                   &Shader, &Info)) {
      std::fprintf(stderr, "%s query shader did not compile\n", Name);
      return false;
    }
    void *Pipeline = nullptr;
    // An unknown pipeline flag is refused.
    Passed &= FeMeWarpCreateComputePipelineWithFlags(Shader, 0x80000000u,
                                                     &Pipeline) < 0 &&
              !Pipeline;
    for (std::uint32_t Flags :
         {0u, FeMeWarpPipelineRayQueryPreSM69OpacityMicromaps}) {
      if (FeMeWarpCreateComputePipelineWithFlags(Shader, Flags, &Pipeline)) {
        Passed = false;
        continue;
      }
      std::uint64_t SceneAddress = TLASAddress;
      std::array<std::uint32_t, 4> Output{};
      std::array<FeMeWarpBufferBinding, 2> Buffers{};
      Buffers[0].Data = &SceneAddress;
      Buffers[0].SizeInBytes = sizeof(SceneAddress);
      Buffers[0].Namespace = 1;
      Buffers[1].Data = Output.data();
      Buffers[1].SizeInBytes = sizeof(Output);
      Buffers[1].Kind = 1;
      Buffers[1].Stride = 4;
      FeMeWarpDispatchDesc Desc;
      Desc.BufferCount = static_cast<std::uint32_t>(Buffers.size());
      Desc.Buffers = Buffers.data();
      Desc.RayResolver = &Resolver;
      Desc.GroupCount[0] = Desc.GroupCount[1] = Desc.GroupCount[2] = 1;
      Passed &= !FeMeWarpDispatchCompute(Pipeline, &Desc);
      std::printf("%s %s: %x %x %x %x\n", Name, Flags ? "allow" : "plain",
                  Output[0], Output[1], Output[2], Output[3]);
      FeMeWarpDestroyComputePipeline(Pipeline);
    }
    FeMeWarpDestroyCompiledShader(Shader);
  }
  return Passed;
}

int main(int Argc, char **Argv) {
  // These fixtures check the resource-state history, which stock WARP (and so
  // FeMe by default) does not enforce.
  feme::probe::setWarpResourceStateValidationForTest(true);
  // The compiler-storage audits expect destroyed shaders to release their
  // compiles; the DDI fixture enables the cache to test it directly.
  feme::probe::setWarpShaderCacheForTest(false);
  if (Argc == 2 && std::strcmp(Argv[1], "--ddi-linalg-conversion") == 0) {
    if (!testWarpHeapLinearAlgebraConversion())
      return 1;
    std::puts("linear algebra conversion DDIs passed");
    return 0;
  }
  if (Argc == 3 && std::strcmp(Argv[1], "--ddi-gap-report-w8") == 0)
    return testWarpGapReportW8(Argv[2]) ? 0 : 1;
  if (Argc == 3 && std::strcmp(Argv[2], "--dxil-work-graph") == 0) {
    std::vector<std::uint32_t> Library;
    if (!readDXILProgram(Argv[1], Library) || !testWorkGraph(Library))
      return 1;
    std::puts("work graph passed");
    return 0;
  }
  if (Argc == 3 && std::strcmp(Argv[2], "--dxil-mesh-node-graph") == 0) {
    std::vector<std::uint32_t> Library;
    if (!readDXILProgram(Argv[1], Library) || !testMeshNodeGraph(Library))
      return 1;
    std::puts("mesh node graph passed");
    return 0;
  }
  if (Argc == 3 && std::strcmp(Argv[2], "--dxil-ddi-mesh-node-graph") == 0) {
    std::vector<std::uint32_t> Library;
    if (!readDXILProgram(Argv[1], Library) ||
        !testWarpHeapMeshNodeGraph(Library))
      return 1;
    std::puts("mesh node graph DDIs passed");
    return 0;
  }
  if (Argc == 4 && std::strcmp(Argv[2], "--dxil-raytracing-linked") == 0) {
    std::vector<std::uint32_t> Caller, Helper;
    if (!readDXILProgram(Argv[1], Caller) ||
        !readDXILProgram(Argv[3], Helper) || Helper.size() < 6 ||
        !testLibraryLink(Caller, Helper))
      return 1;
    std::puts("ray dispatch passed");
    return 0;
  }
  if (Argc == 4 && std::strcmp(Argv[2], "--dxil-ray-query-pre-sm69") == 0) {
    std::vector<std::uint32_t> Pre, Post;
    if (!readDXILProgram(Argv[1], Pre) || !readDXILProgram(Argv[3], Post) ||
        !testRayQueryPreSM69(Pre, Post))
      return 1;
    std::puts("pre-SM 6.9 ray query passed");
    return 0;
  }
  if (Argc == 3 && (std::strcmp(Argv[2], "--dxil-raytracing") == 0 ||
                    std::strcmp(Argv[2], "--dxil-raytracing-omm") == 0)) {
    std::vector<std::uint32_t> Library;
    if (!readDXILProgram(Argv[1], Library) ||
        !testRayDispatch(Library, Argv[2][17] == '-'))
      return 1;
    std::puts("ray dispatch passed");
    return 0;
  }
  if (Argc == 5 && std::strcmp(Argv[2], "--dxil-mesh") == 0) {
    std::vector<std::uint32_t> Mesh, Pixel, Amplification;
    if (!readDXILProgram(Argv[1], Mesh) || !readDXILProgram(Argv[3], Pixel) ||
        !readDXILProgram(Argv[4], Amplification) ||
        !testMeshDraw(Mesh, Pixel, Amplification))
      return 1;
    std::puts("mesh draw passed");
    return 0;
  }
  if (Argc == 4 && std::strcmp(Argv[2], "--dxil-graphics") == 0) {
    std::vector<std::uint32_t> Vertex, Pixel;
    if (!readDXILProgram(Argv[1], Vertex) || !readDXILProgram(Argv[3], Pixel) ||
        !testGraphicsDraw(Vertex, Pixel))
      return 1;
    std::puts("graphics draw passed");
    return 0;
  }
  if (Argc < 2 ||
      (Argc > 3 &&
       !(Argc == 5 && std::strcmp(Argv[2], "--dxil-root-stride") == 0)))
    return 1;
  if (Argc == 2 && !testUAVClearPacking()) {
    std::fprintf(stderr, "UAV clear packing or output guard failure\n");
    return 1;
  }
  FILE *Input = nullptr;
  if (fopen_s(&Input, Argv[1], "rb") || !Input) {
    std::fprintf(stderr, "Cannot open shader fixture\n");
    return 1;
  }
  std::vector<std::uint32_t> Tokens;
  std::uint32_t Token;
  while (std::fread(&Token, sizeof(Token), 1, Input) == 1)
    Tokens.push_back(Token);
  bool ReadFailed = std::ferror(Input);
  std::fclose(Input);
  if (ReadFailed || Tokens.size() < 3) {
    std::fprintf(stderr, "Cannot read shader fixture\n");
    return 1;
  }
  bool DXIL = Argc >= 3 && std::strncmp(Argv[2], "--dxil", 6) == 0;
  if (DXIL) {
    llvm::StringRef Bytes(reinterpret_cast<const char *>(Tokens.data()),
                          Tokens.size() * sizeof(Tokens[0]));
    auto Container = llvm::object::DXContainer::create(
        llvm::MemoryBufferRef(Bytes, "original DXC fixture"));
    if (!Container) {
      llvm::logAllUnhandledErrors(Container.takeError(), llvm::errs(),
                                  "Cannot read DXIL fixture: ");
      return 1;
    }
    std::vector<std::uint32_t> Program;
    for (const auto &Part : *Container) {
      if (std::memcmp(Part.Part.Name, "DXIL", 4))
        continue;
      if (Part.Data.size() % sizeof(Token))
        return 1;
      Program.resize(Part.Data.size() / sizeof(Token));
      std::memcpy(Program.data(), Part.Data.data(), Part.Data.size());
      break;
    }
    if (Program.size() < 6) {
      std::fprintf(stderr, "Missing DXIL program part\n");
      return 1;
    }
    Tokens = std::move(Program);
  }
  if (Argc == 5 && std::strcmp(Argv[2], "--dxil-root-stride") == 0) {
    unsigned Namespace = std::strcmp(Argv[3], "srv") == 0   ? 1
                         : std::strcmp(Argv[3], "uav") == 0 ? 2
                                                            : 0;
    unsigned Stride = std::strcmp(Argv[4], "12") == 0     ? 12
                      : std::strcmp(Argv[4], "20") == 0   ? 20
                      : std::strcmp(Argv[4], "32") == 0   ? 32
                      : std::strcmp(Argv[4], "2048") == 0 ? 2048
                                                          : 0;
    if (!Namespace || !Stride) {
      std::fprintf(stderr, "Invalid root stride fixture arguments\n");
      return 1;
    }
    bool Good = testRootStride(Tokens, Namespace, Stride);
    std::printf("retained root buffer stride and GPUVA validation %s\n",
                Good ? "PASS" : "FAIL");
    return Good ? 0 : 1;
  }
  if (Argc == 3 && std::strcmp(Argv[2], "--dxil-full-image-range") == 0) {
    bool Good = testWarpCompilerFullImageRange(Tokens);
    std::printf("full image declaration %s\n", Good ? "PASS" : "FAIL");
    return Good ? 0 : 1;
  }
  if (Argc == 3 && std::strcmp(Argv[2], "--dxil-wide-bindings") == 0) {
    bool Good = testWarpCompilerWideBindings(Tokens, false) &&
                testWarpCompilerWideBindingDDIs(Tokens, false);
    std::printf("count-sized native buffer/image/sampler bindings %s\n",
                Good ? "PASS" : "FAIL");
    return Good ? 0 : 1;
  }
  if (Argc == 3 && std::strcmp(Argv[2], "--dxil-multisample") == 0) {
    bool Good = testWarpCompilerMultisample(Tokens);
    std::printf("borrowed multisample image addressing and validation %s\n",
                Good ? "PASS" : "FAIL");
    return Good ? 0 : 1;
  }
  if (Argc == 3 && std::strcmp(Argv[2], "--dxil-runtime-extents") == 0) {
    bool Good = testWarpCompilerWideBindings(Tokens, true) &&
                testWarpCompilerWideBindingDDIs(Tokens, true);
    std::printf("explicit native runtime buffer/image/sampler extents %s\n",
                Good ? "PASS" : "FAIL");
    return Good ? 0 : 1;
  }
  if (Argc == 3 && std::strcmp(Argv[2], "--dxil-typed-runtime-extents") == 0) {
    bool Good = testWarpCompilerWideBindingDDIs(Tokens, true, 2);
    std::printf("owned runtime typed buffer component validation %s\n",
                Good ? "PASS" : "FAIL");
    return Good ? 0 : 1;
  }
  if (Argc == 3 &&
      std::strcmp(Argv[2], "--dxil-structured-runtime-extents") == 0) {
    bool Good = testWarpCompilerWideBindingDDIs(Tokens, true, 1);
    std::printf("owned runtime structured buffer stride validation %s\n",
                Good ? "PASS" : "FAIL");
    return Good ? 0 : 1;
  }
  if (Argc == 3 &&
      std::strcmp(Argv[2], "--dxil-comparison-runtime-extents") == 0) {
    bool Good = testWarpCompilerWideBindingDDIs(Tokens, true, 0, true);
    std::printf("owned runtime sampler comparison mode validation %s\n",
                Good ? "PASS" : "FAIL");
    return Good ? 0 : 1;
  }
  if (Argc == 3 && (std::strcmp(Argv[2], "--dxil-counter-guard") == 0 ||
                    std::strcmp(Argv[2], "--dxil-counter-branch-guard") == 0)) {
    bool Good = testCounterGuard(
        Tokens, std::strcmp(Argv[2], "--dxil-counter-branch-guard") == 0);
    std::printf("executed counter guard %s\n", Good ? "PASS" : "FAIL");
    return Good ? 0 : 1;
  }
  if (Argc == 3 &&
      (std::strcmp(Argv[2], "--dxil-loop-cancellation") == 0 ||
       std::strcmp(Argv[2], "--dxil-access-loop-cancellation") == 0)) {
    bool Good = testLoopCancellation(
        Tokens, std::strcmp(Argv[2], "--dxil-access-loop-cancellation") == 0);
    std::printf("cooperative compute loop cancellation %s\n",
                Good ? "PASS" : "FAIL");
    return Good ? 0 : 1;
  }
  if (Argc == 3 && std::strcmp(Argv[2], "--dxil-owned-image-access") == 0) {
    void *Shader = nullptr, *Pipeline = nullptr;
    FeMeWarpCompiledShaderInfo Info;
    if (FeMeWarpCompileDXILProgram(Tokens.data(),
                                   static_cast<std::uint32_t>(Tokens.size()),
                                   &Shader, &Info))
      return 1;
    auto Result = FeMeWarpCreateComputePipeline(Shader, &Pipeline);
    FeMeWarpDestroyCompiledShader(Shader);
    if (Result)
      return 1;
    bool Good = testWarpHeapPendingImageShaderAccess(Pipeline);
    FeMeWarpDestroyComputePipeline(Pipeline);
    std::printf("owned pending image access and independent subresources %s\n",
                Good ? "PASS" : "FAIL");
    return Good ? 0 : 1;
  }
  if (Argc == 3 && (std::strcmp(Argv[2], "--ddi") == 0 ||
                    std::strcmp(Argv[2], "--dxil-ddi") == 0))
    return testWarpCompilerDDIs(Tokens) ? 0 : 1;
  if (Argc == 3 && std::strcmp(Argv[2], "--dxil-groupshared-memory") == 0)
    return testWarpCompilerGroupSharedMemory(Tokens) ? 0 : 1;
  if (Argc == 3 && (std::strcmp(Argv[2], "--dxil-image-atomics") == 0 ||
                    std::strcmp(Argv[2], "--dxil-signed-image-atomics") == 0)) {
    bool Good = testWarpCompilerImageAtomics(
        Tokens, std::strcmp(Argv[2], "--dxil-signed-image-atomics") == 0);
    std::printf("image atomics %s\n", Good ? "PASS" : "FAIL");
    return Good ? 0 : 1;
  }
  if (Argc == 3 && (std::strcmp(Argv[2], "--dxil-images") == 0 ||
                    std::strcmp(Argv[2], "--dxil-srgb-images") == 0 ||
                    std::strcmp(Argv[2], "--dxil-bc-images") == 0 ||
                    std::strcmp(Argv[2], "--dxil-samplers") == 0 ||
                    std::strcmp(Argv[2], "--dxil-native-heaps") == 0)) {
    bool Sampling = std::strcmp(Argv[2], "--dxil-images") != 0;
    bool NativeHeap = std::strcmp(Argv[2], "--dxil-native-heaps") == 0;
    bool SRGB = std::strcmp(Argv[2], "--dxil-srgb-images") == 0;
    bool BC = std::strcmp(Argv[2], "--dxil-bc-images") == 0;
    bool Good[2]{};
    std::thread First([&] {
      Good[0] = BC     ? testWarpCompilerBCImages(Tokens)
                : SRGB ? testWarpCompilerSRGBImages(Tokens)
                       : testWarpCompilerImages(Tokens, Sampling, NativeHeap);
    });
    std::thread Second([&] {
      Good[1] = BC     ? testWarpCompilerBCImages(Tokens)
                : SRGB ? testWarpCompilerSRGBImages(Tokens)
                       : testWarpCompilerImages(Tokens, Sampling, NativeHeap);
    });
    First.join();
    Second.join();
    bool Passed = Good[0] && Good[1];
    std::puts(
        Passed
            ? "native borrowed image/sampler execution and concurrent PSOs PASS"
            : "native borrowed image/sampler execution and concurrent PSOs "
              "FAIL");
    return Passed ? 0 : 1;
  }
  if (Argc == 3 && std::strcmp(Argv[2], "--dxil-root-compatibility") == 0) {
    bool Passed =
        testRootCompatibility(Tokens) && testWarpCompilerRootDDIs(Tokens);
    std::puts(Passed
                  ? "retained compute root compatibility and native PSOs PASS"
                  : "retained compute root compatibility and native PSOs FAIL");
    return Passed ? 0 : 1;
  }
  if (Argc == 3 && (std::strcmp(Argv[2], "--dispatch") == 0 ||
                    std::strcmp(Argv[2], "--dxil-dispatch") == 0 ||
                    std::strcmp(Argv[2], "--dxil-cbv-dispatch") == 0 ||
                    std::strcmp(Argv[2], "--dxil-single-cbv-dispatch") == 0)) {
    bool Good[2]{};
    bool SingleCBV = std::strcmp(Argv[2], "--dxil-single-cbv-dispatch") == 0;
    bool CBV = SingleCBV || std::strcmp(Argv[2], "--dxil-cbv-dispatch") == 0;
    std::thread First(
        [&] { Good[0] = testDispatch(Tokens, DXIL, CBV, SingleCBV); });
    std::thread Second(
        [&] { Good[1] = testDispatch(Tokens, DXIL, CBV, SingleCBV); });
    First.join();
    Second.join();
    bool Passed = Good[0] && Good[1];
    std::puts(Passed ? "native grouped dispatch and concurrent PSOs PASS"
                     : "native grouped dispatch and concurrent PSOs FAIL");
    return Passed ? 0 : 1;
  }
  bool CompileOnly =
      Argc == 3 && std::strcmp(Argv[2], "--dxil-compile-only") == 0;
  // A hull shader's patch-constant function compiles as phase 1; any other
  // stage rejects a nonzero phase.
  bool PatchConstant =
      Argc == 3 && std::strcmp(Argv[2], "--dxil-patch-constant") == 0;
  bool BadPhase = Argc == 3 && std::strcmp(Argv[2], "--dxil-bad-phase") == 0;
  bool Reject = Argc == 3 && std::strcmp(Argv[2], "--dxil") != 0 &&
                !CompileOnly && !PatchConstant;
  if (Reject) {
    if (std::strcmp(Argv[2], "--bad-length") == 0 ||
        std::strcmp(Argv[2], "--dxil-bad-length") == 0)
      ++Tokens[1];
    else if (std::strcmp(Argv[2], "--bad-opcode") == 0)
      Tokens.back() = 0x010007ff;
    else if (std::strcmp(Argv[2], "--dxil-bad-offset") == 0)
      Tokens[4] = 0xffffffff;
    else if (std::strcmp(Argv[2], "--dxil-bad-size") == 0)
      Tokens[5] = 0xffffffff;
    else if (std::strcmp(Argv[2], "--dxil-bad-kind") == 0)
      Tokens[0] = (Tokens[0] & 0xffff) | (1u << 16);
    else if (std::strcmp(Argv[2], "--dxil-wave-reject") != 0 && !BadPhase)
      return 1;
  }
  for (unsigned Iteration = 0; Iteration != 2; ++Iteration) {
    void *Compiled = nullptr;
    FeMeWarpCompiledShaderInfo Info;
    Info.Phase = PatchConstant || BadPhase ? 1 + Iteration * BadPhase : 0;
    auto Compile = DXIL ? FeMeWarpCompileDXILProgram : FeMeWarpCompileRawDXBC;
    std::int32_t Result =
        Compile(Tokens.data(), static_cast<std::uint32_t>(Tokens.size()),
                &Compiled, &Info);
    if (Reject) {
      if (Result >= 0 || Compiled || Info.HasNativeEntry) {
        std::fprintf(stderr, "Rejected shader acquired an executable object\n");
        return 1;
      }
      continue;
    }
    if (Result || !Compiled ||
        Info.BridgeVersion != FeMeWarpCompilerBridgeVersion ||
        !Info.ArtifactVersion || Info.WaveSize != 4 || !Info.HasNativeEntry) {
      std::fprintf(stderr, "No valid owned native shader: 0x%08x\n",
                   static_cast<unsigned>(Result));
      return 1;
    }
    std::printf("native stage=%u wave=%u artifact=%u group=%u,%u,%u\n",
                Info.Stage, Info.WaveSize, Info.ArtifactVersion,
                Info.GroupSize[0], Info.GroupSize[1], Info.GroupSize[2]);

    void *Pipeline = nullptr;
    FeMeWarpVertexPipelineDesc Desc;
    Result = FeMeWarpCreateVertexPipeline(Compiled, &Desc, &Pipeline);
    if (Info.Stage == 0) {
      if (Result || !Pipeline)
        return 1;
    } else if (Result >= 0 || Pipeline)
      return 1;
    if (Info.Stage == 5) {
      Result = FeMeWarpCreateComputePipeline(Compiled, &Pipeline);
      if (Result || !Pipeline)
        return 1;
    }
    FeMeWarpDestroyCompiledShader(Compiled);
    if (DXIL && Info.Stage == 5 && !CompileOnly) {
      FeMeWarpDispatchDesc Dispatch;
      Dispatch.GroupCount[0] = 2;
      Dispatch.GroupCount[1] = 3;
      if (FeMeWarpDispatchCompute(Pipeline, &Dispatch) ||
          FeMeWarpDispatchCompute(Pipeline, &Dispatch))
        return 1;
    }
    // The shared pipeline retains its native stage after the DDI handle dies.
    if (Pipeline) {
      if (Info.Stage == 0)
        FeMeWarpDestroyVertexPipeline(Pipeline);
      else
        FeMeWarpDestroyComputePipeline(Pipeline);
    }
  }
  std::puts(Reject ? "rejected without object" : "compiled and released twice");
  return 0;
}

//===- WarpCompilerImageTests.cpp - Borrowed image/sampler execution tests
//--===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "..\..\utils\windows-adapter-bootstrap\WarpShaderCompilerABI.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

#include <windows.h>

#include <dxgiformat.h>

struct ImageAccessPolicy {
  const FeMeWarpImageBinding *Images = nullptr;
  unsigned Count = 0;
  bool Deny = false;
  unsigned DeniedIndex = ~0u;
  std::array<std::atomic<unsigned>, 4> Calls{};

  static std::int32_t validate(void *Context, std::uint32_t Index,
                               std::uint64_t Offset, std::uint64_t Size,
                               std::uint32_t Flags) {
    auto &Policy = *static_cast<ImageAccessPolicy *>(Context);
    if (Index >= Policy.Count || Index >= Policy.Calls.size() || Flags ||
        Offset > Policy.Images[Index].SizeInBytes ||
        Size > Policy.Images[Index].SizeInBytes - Offset)
      return E_INVALIDARG;
    ++Policy.Calls[Index];
    return Policy.Deny || Index == Policy.DeniedIndex ? E_ACCESSDENIED : S_OK;
  }
};

static bool testDeniedImageAccess(void *Pipeline,
                                  const FeMeWarpDispatchDesc &Desc) {
  if (!Desc.ImageCount || Desc.ImageCount > 4 || !Desc.Images[0].SizeInBytes)
    return false;
  std::array<FeMeWarpImageBinding, 4> Images{};
  for (unsigned I = 0; I < Desc.ImageCount; ++I)
    Images[I] = Desc.Images[I];
  void *Inaccessible =
      VirtualAlloc(nullptr, static_cast<SIZE_T>(Images[0].SizeInBytes),
                   MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
  if (!Inaccessible) {
    std::fprintf(stderr, "Cannot allocate protected image fixture: %lu\n",
                 GetLastError());
    return false;
  }
  Images[0].Data = Inaccessible;
  ImageAccessPolicy Policy;
  Policy.Images = Images.data();
  Policy.Count = Desc.ImageCount;
  Policy.Deny = true;
  auto Guarded = Desc;
  Guarded.Images = Images.data();
  Guarded.ValidateImageAccess = ImageAccessPolicy::validate;
  Guarded.ImageAccessContext = &Policy;
  Guarded.GroupCount[0] = 0;
  bool Good = FeMeWarpDispatchCompute(Pipeline, &Guarded) == S_OK;
  for (auto &Calls : Policy.Calls)
    Good &= Calls == 0;
  Guarded.GroupCount[0] = Desc.GroupCount[0];
  Good &= FeMeWarpDispatchCompute(Pipeline, &Guarded) == E_ACCESSDENIED &&
          Policy.Calls[0] != 0;
  if (!VirtualFree(Inaccessible, 0, MEM_RELEASE)) {
    std::fprintf(stderr, "Cannot free protected image fixture: %lu\n",
                 GetLastError());
    return false;
  }
  return Good;
}

static bool testUnusedImageAccess(void *Pipeline,
                                  const FeMeWarpDispatchDesc &Desc) {
  if (Desc.ImageCount != 2)
    return false;
  std::array<FeMeWarpImageBinding, 3> Images{Desc.Images[0], Desc.Images[1],
                                             Desc.Images[0]};
  void *Inaccessible =
      VirtualAlloc(nullptr, static_cast<SIZE_T>(Images[2].SizeInBytes),
                   MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
  if (!Inaccessible) {
    std::fprintf(stderr, "Cannot allocate unused image fixture: %lu\n",
                 GetLastError());
    return false;
  }
  Images[2].Data = Inaccessible;
  Images[2].Register = 9;
  ImageAccessPolicy Policy;
  Policy.Images = Images.data();
  Policy.Count = Images.size();
  Policy.DeniedIndex = 2;
  auto Guarded = Desc;
  Guarded.Images = Images.data();
  Guarded.ImageCount = Images.size();
  Guarded.ValidateImageAccess = ImageAccessPolicy::validate;
  Guarded.ImageAccessContext = &Policy;
  bool Good = FeMeWarpDispatchCompute(Pipeline, &Guarded) == S_OK &&
              Policy.Calls[2] == 0;
  if (!VirtualFree(Inaccessible, 0, MEM_RELEASE)) {
    std::fprintf(stderr, "Cannot free unused image fixture: %lu\n",
                 GetLastError());
    return false;
  }
  return Good;
}

bool testWarpCompilerMultisample(const std::vector<std::uint32_t> &Tokens) {
  void *Shader = nullptr, *Original = nullptr, *Pipeline = nullptr;
  FeMeWarpCompiledShaderInfo Info;
  if (FeMeWarpCompileDXILProgram(Tokens.data(),
                                 static_cast<std::uint32_t>(Tokens.size()),
                                 &Shader, &Info))
    return false;
  auto Result = FeMeWarpCreateComputePipeline(Shader, &Original);
  FeMeWarpDestroyCompiledShader(Shader);
  if (Result)
    return false;
  Result = FeMeWarpRetainComputePipeline(Original, &Pipeline);
  FeMeWarpDestroyComputePipeline(Original);
  if (Result)
    return false;

  std::array<std::uint32_t, 128> Output;
  std::array<std::array<std::uint32_t, 256>, 2> Storage;
  std::array<FeMeWarpImageBinding, 3> Images{};
  std::array<FeMeWarpImageMipLayout, 2> Layouts{
      {{32, 160, 384}, {32, 160, 384}}};
  for (unsigned I = 0; I < Images.size(); ++I) {
    auto &Image = Images[I];
    Image.Space = 7;
    Image.Register = 3 + I;
    Image.Dimension = I == 1 ? FeMeWarpImageDimension::Texture2DMSArray
                             : FeMeWarpImageDimension::Texture2DMS;
    Image.Format =
        I == 1 ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R32G32B32A32_UINT;
    Image.SampleCount = 4;
    if (I == 2)
      continue;
    Image.Data = Storage[I].data();
    Image.SizeInBytes = sizeof(Storage[I]);
    Image.Width = Image.Height = 2;
    Image.Depth = Image.MipLevels = Image.MipLayoutCount = 1;
    Image.ArrayLayers = I + 1;
    Image.MipLayouts = &Layouts[I];
  }
  FeMeWarpBufferBinding Buffer;
  Buffer.Data = Output.data() + 4;
  Buffer.SizeInBytes = 100 * sizeof(Output[0]);
  FeMeWarpDispatchDesc Desc;
  Desc.BufferCount = 1;
  Desc.Buffers = &Buffer;
  Desc.ImageCount = Images.size();
  Desc.Images = Images.data();
  ImageAccessPolicy Policy;
  Policy.Images = Images.data();
  Policy.Count = Images.size();
  Desc.ValidateImageAccess = ImageAccessPolicy::validate;
  Desc.ImageAccessContext = &Policy;
  bool Good = true;
  auto Value = [](unsigned Image, unsigned Layer, unsigned X, unsigned Y,
                  unsigned Sample, unsigned Component, unsigned Repeat) {
    std::uint32_t Bits = (Image ? 2000 : 1000) + Layer * 1000 + Y * 100 +
                         X * 10 + Sample * 4 + Component + Repeat * 10000;
    if (Image) {
      float Float = static_cast<float>(Bits);
      std::memcpy(&Bits, &Float, sizeof(Bits));
    }
    return Bits;
  };
  for (unsigned Repeat = 0; Repeat != 2; ++Repeat) {
    Layouts[0].Offset = 32 + Repeat * 16;
    for (unsigned Image = 0; Image != 2; ++Image) {
      Storage[Image].fill(0x5a5a5a5a);
      for (unsigned Layer = 0; Layer != Images[Image].ArrayLayers; ++Layer)
        for (unsigned Y = 0; Y != 2; ++Y)
          for (unsigned X = 0; X != 2; ++X)
            for (unsigned Sample = 0; Sample != 4; ++Sample)
              for (unsigned Component = 0; Component != 4; ++Component) {
                auto Offset = Layouts[Image].Offset + Layer * 384 + Y * 160 +
                              X * 64 + Sample * 16 + Component * 4;
                Storage[Image][Offset / 4] =
                    Value(Image, Layer, X, Y, Sample, Component, Repeat);
              }
    }
    auto Before = Storage;
    Output.fill(0x5a5a5a5a);
    for (auto &Calls : Policy.Calls)
      Calls = 0;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == S_OK &&
            Policy.Calls[0] == 3 && Policy.Calls[1] == 3 &&
            Policy.Calls[2] == 0 && Storage == Before;
    for (unsigned Word = 0; Word != Output.size(); ++Word) {
      std::uint32_t Expected = 0x5a5a5a5a;
      if (Word >= 4 && Word < 104) {
        unsigned Lane = (Word - 4) / 20;
        unsigned Field = (Word - 4) % 20;
        unsigned Component = Field % 4;
        Expected = 0;
        if (Field < 4 && Lane != 2 && Lane != 4)
          Expected = Value(0, 0, Lane & 1, Lane >> 1, Lane, Component, Repeat);
        if (Field >= 4 && Field < 8 && Lane < 3)
          Expected =
              Value(1, Lane & 1, Lane & 1, Lane >> 1, Lane, Component, Repeat);
        if (Field >= 8 && Field < 12)
          Expected = Component < 2 ? 2 : Component == 2 ? 4 : Lane;
        if (Field >= 12 && Field < 16)
          Expected = Component == 3 ? 4 : 2;
      }
      if (Output[Word] != Expected) {
        std::fprintf(stderr,
                     "Multisample repeat %u word %u: got 0x%08x, expected "
                     "0x%08x\n",
                     Repeat, Word, Output[Word], Expected);
        Good = false;
        break;
      }
    }
    if (!Repeat)
      Good &= testDeniedImageAccess(Pipeline, Desc);
    for (unsigned Case = 0; Case != 13; ++Case) {
      auto Invalid = Images;
      auto BadLayouts = Layouts;
      Invalid[0].MipLayouts = &BadLayouts[0];
      auto &Image = Invalid[0];
      switch (Case) {
      case 0:
        Image.SampleCount = 0;
        break;
      case 1:
        Image.SampleCount = 3;
        break;
      case 2:
        Image.SampleCount = 64;
        break;
      case 3:
        Image.Dimension = FeMeWarpImageDimension::Texture2D;
        break;
      case 4:
        Image.ArrayLayers = 2;
        break;
      case 5:
        // A UAV namespace would merely leave the SRV unbound, which reads as
        // a null descriptor; namespace 4 is invalid for any image binding.
        Image.Namespace = 4;
        break;
      case 6:
        Image.MipLevels = 2;
        break;
      case 7:
        BadLayouts[0].RowPitch = 32;
        break;
      case 8:
        BadLayouts[0].SlicePitch = 200;
        break;
      case 9:
        Image.SizeInBytes = BadLayouts[0].Offset + 160 + 128 - 1;
        break;
      case 10:
        Invalid[1].SizeInBytes = Layouts[1].Offset + 384 + 160 + 128 - 1;
        break;
      case 11:
        Image.PlaneCount = 2;
        break;
      case 12:
        Image.Format = DXGI_FORMAT_BC1_UNORM;
        break;
      }
      auto Bad = Desc;
      Bad.Images = Invalid.data();
      Output.fill(0x5a5a5a5a);
      Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) == E_INVALIDARG;
      for (auto Word : Output)
        Good &= Word == 0x5a5a5a5a;
      Good &= Storage == Before;
    }
  }
  FeMeWarpDestroyComputePipeline(Pipeline);
  return Good;
}

bool testWarpCompilerWideBindings(const std::vector<std::uint32_t> &Tokens,
                                  bool RuntimeExtents) {
  constexpr unsigned Count = 300;
  void *Shader = nullptr, *Original = nullptr, *Pipeline = nullptr;
  FeMeWarpCompiledShaderInfo Info;
  if (FeMeWarpCompileDXILProgram(Tokens.data(),
                                 static_cast<std::uint32_t>(Tokens.size()),
                                 &Shader, &Info))
    return false;
  auto Result = FeMeWarpCreateComputePipeline(Shader, &Original);
  FeMeWarpDestroyCompiledShader(Shader);
  if (Result)
    return false;
  Result = FeMeWarpRetainComputePipeline(Original, &Pipeline);
  FeMeWarpDestroyComputePipeline(Original);
  if (Result)
    return false;
  if (RuntimeExtents) {
    unsigned Unbounded = 0;
    for (unsigned I = 0;; ++I) {
      FeMeWarpBindingRequirement Requirement;
      Result = FeMeWarpGetComputeBindingRequirement(Pipeline, I, &Requirement);
      if (Result == S_FALSE)
        break;
      if (Result != S_OK) {
        FeMeWarpDestroyComputePipeline(Pipeline);
        return false;
      }
      Unbounded += Requirement.Count == UINT32_MAX;
      if ((Requirement.Namespace == 4 &&
           (Requirement.Class != 2 || Requirement.SamplerMode != 0)) ||
          (Requirement.Space == 7 && Requirement.Namespace == 1 &&
           (Requirement.Class != 1 || Requirement.ImageKind != 2 ||
            Requirement.ComponentType != 1)) ||
          (Requirement.Class == 0 &&
           (Requirement.Kind != 0 || Requirement.ComponentType != 0))) {
        FeMeWarpDestroyComputePipeline(Pipeline);
        return false;
      }
    }
    if (Unbounded != 4) {
      std::fprintf(stderr, "Expected four unbounded requirements, got %u\n",
                   Unbounded);
      FeMeWarpDestroyComputePipeline(Pipeline);
      return false;
    }
  }

  std::array<std::uint32_t, 24> Output;
  std::vector<std::array<std::uint32_t, 3>> Raw(Count);
  std::vector<std::array<float, 4>> Pixels(Count);
  std::uint32_t Sentinel = 777;
  std::vector<FeMeWarpBufferBinding> Buffers(Count + 1 +
                                             (RuntimeExtents ? 1 : 0));
  std::vector<FeMeWarpImageBinding> Images(Count);
  std::vector<FeMeWarpImageMipLayout> Layouts(Count);
  std::vector<FeMeWarpSamplerBinding> Samplers(Count);
  Buffers[0].Data = Output.data() + 2;
  Buffers[0].SizeInBytes = 20 * sizeof(std::uint32_t);
  if (RuntimeExtents) {
    auto &Buffer = Buffers.back();
    Buffer.Data = &Sentinel;
    Buffer.SizeInBytes = sizeof(Sentinel);
    Buffer.Namespace = 1;
    Buffer.Space = 9;
    Buffer.Register = 2;
  }
  for (unsigned I = 0; I < Count; ++I) {
    unsigned Register = Count - I - 1;
    Raw[I] = {0x5a5a5a5a, 1000 + Register, 0x5a5a5a5a};
    Pixels[I] = {-777, float(100 * Register + 2), float(100 * Register + 10),
                 -777};
    auto &Buffer = Buffers[I + 1];
    Buffer.Data = &Raw[I][1];
    Buffer.SizeInBytes = sizeof(std::uint32_t);
    Buffer.Namespace = 1;
    Buffer.Space = 8;
    Buffer.Register = Register;
    auto &Image = Images[I];
    Image.Data = Pixels[I].data();
    Image.SizeInBytes = sizeof(Pixels[I]);
    Image.Space = 7;
    Image.Register = 3 + Register;
    Image.Format = DXGI_FORMAT_R32_FLOAT;
    Image.Width = 2;
    Image.Height = Image.Depth = Image.MipLevels = Image.MipLayoutCount = 1;
    Layouts[I] = {sizeof(float), 2 * sizeof(float), 2 * sizeof(float)};
    Image.MipLayouts = &Layouts[I];
    Samplers[I].Space = 7;
    Samplers[I].Register = 3 + Register;
    Samplers[I].Filter = Register & 1 ? 0x15 : 0;
  }
  struct AccessPolicy {
    std::array<unsigned, Count + 2> Buffers{};
    std::array<unsigned, Count> Images{};
  } Policy;
  FeMeWarpDispatchDesc Desc;
  Desc.BufferCount = Buffers.size();
  Desc.Buffers = Buffers.data();
  Desc.ImageCount = Images.size();
  Desc.Images = Images.data();
  Desc.SamplerCount = Samplers.size();
  Desc.Samplers = Samplers.data();
  std::array<FeMeWarpRuntimeBindingExtent, 4> Extents{};
  for (unsigned I = 0; I < 3; ++I) {
    Extents[I].Class = I;
    Extents[I].Namespace = I == 2 ? 4 : 1;
    Extents[I].Space = I ? 7 : 8;
    Extents[I].Register = I ? 3 : 0;
    Extents[I].Count = Count;
  }
  Extents[3].Namespace = 1;
  Extents[3].Space = 9;
  Extents[3].Register = 2;
  Extents[3].Count = 1;
  if (RuntimeExtents) {
    Desc.RuntimeExtentCount = Extents.size();
    Desc.RuntimeExtents = Extents.data();
  }
  Desc.BufferAccessContext = &Policy;
  Desc.ValidateBufferAccess = [](void *Context, std::uint32_t Index,
                                 std::uint64_t Offset, std::uint64_t Size,
                                 std::uint32_t Flags) -> std::int32_t {
    auto &State = *static_cast<AccessPolicy *>(Context);
    if (Index >= State.Buffers.size() || Flags ||
        (Index ? Offset || Size != 4 : Offset > 80 || Size > 80 - Offset))
      return E_INVALIDARG;
    ++State.Buffers[Index];
    return S_OK;
  };
  Desc.ImageAccessContext = &Policy;
  Desc.ValidateImageAccess = [](void *Context, std::uint32_t Index,
                                std::uint64_t Offset, std::uint64_t Size,
                                std::uint32_t Flags) -> std::int32_t {
    auto &State = *static_cast<AccessPolicy *>(Context);
    if (Index >= State.Images.size() || Flags || Offset < 4 || Offset > 12 ||
        Size > 12 - Offset)
      return E_INVALIDARG;
    ++State.Images[Index];
    return S_OK;
  };
  bool Good = true;
  for (unsigned Repeat = 0; Repeat < (RuntimeExtents ? 6u : 2u); ++Repeat) {
    Output.fill(0x5a5a5a5a);
    Policy = {};
    if (Repeat == 1) {
      Raw[0][1] += 17;
      Pixels[0][1] += 40;
      Pixels[0][2] += 40;
    }
    for (unsigned I = 0; I < 3; ++I)
      Extents[I].Count = RuntimeExtents && Repeat == 1 ? 299 : Count;
    if (RuntimeExtents && Repeat >= 3)
      Extents[Repeat - 3].Count = 299;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == S_OK;
    for (unsigned Lane = 0; Lane < 5; ++Lane) {
      unsigned Index = Lane == 4 ? 299 : Lane * 86;
      unsigned Row = Count - Index - 1;
      bool Linear = (Index & 1) && Index < Extents[2].Count;
      float Sample =
          100 * Index + (Linear ? 6 : 10) + (Repeat && Index == 299 ? 40 : 0);
      std::uint32_t Bits;
      std::memcpy(&Bits, &Sample, sizeof(Bits));
      bool BufferInRange = Index < Extents[0].Count;
      bool ImageInRange = Index < Extents[1].Count;
      auto RawValue = (BufferInRange ? Raw[Row][1] : 0) +
                      (RuntimeExtents && Lane == 0 ? Sentinel : 0);
      Good &= Output[2 + Lane * 4] == RawValue &&
              Output[3 + Lane * 4] == (ImageInRange ? Bits : 0) &&
              Output[4 + Lane * 4] == Index && Output[5 + Lane * 4] == Lane &&
              (Policy.Buffers[Row + 1] != 0) == BufferInRange &&
              (Policy.Images[Row] != 0) == ImageInRange;
    }
    Good &=
        Sentinel == 777 && (Policy.Buffers[Count + 1] != 0) == RuntimeExtents;
    for (unsigned I : {0u, 1u, 22u, 23u})
      Good &= Output[I] == 0x5a5a5a5a;
    for (unsigned I = 0; I < Count; ++I)
      Good &= Raw[I][0] == 0x5a5a5a5a && Raw[I][2] == 0x5a5a5a5a &&
              Pixels[I][0] == -777 && Pixels[I][3] == -777;
    for (unsigned I = 0; I < Count; ++I) {
      unsigned Register = Count - I - 1;
      bool Selected =
          Register == 299 || (Register <= 258 && Register % 86 == 0);
      Good &=
          (Policy.Buffers[I + 1] != 0) ==
              (Selected && Register < Extents[0].Count) &&
          (Policy.Images[I] != 0) ==
              (Selected && Register < Extents[1].Count) &&
          Raw[I][1] == 1000 + Register + (Repeat && I == 0 ? 17 : 0) &&
          Pixels[I][1] == 100 * Register + 2 + (Repeat && I == 0 ? 40 : 0) &&
          Pixels[I][2] == 100 * Register + 10 + (Repeat && I == 0 ? 40 : 0);
    }
  }
  // Like stock WARP, an unbound register reads as a null descriptor.
  auto Missing = Desc;
  --Missing.ImageCount;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Missing) == S_OK;
  if (RuntimeExtents) {
    auto Rejected = [&](const FeMeWarpDispatchDesc &Invalid) {
      Output.fill(0x5a5a5a5a);
      Policy = {};
      bool Failed = FeMeWarpDispatchCompute(Pipeline, &Invalid) == E_INVALIDARG;
      for (auto Word : Output)
        Failed &= Word == 0x5a5a5a5a;
      for (auto Calls : Policy.Buffers)
        Failed &= Calls == 0;
      for (auto Calls : Policy.Images)
        Failed &= Calls == 0;
      return Failed;
    };
    auto Invalid = Desc;
    Invalid.RuntimeExtents = nullptr;
    Good &= Rejected(Invalid);
    std::array<FeMeWarpRuntimeBindingExtent, 5> Bad{
        Extents[0], Extents[1], Extents[2], Extents[3], Extents[0]};
    Invalid = Desc;
    Invalid.RuntimeExtents = Bad.data();
    Invalid.RuntimeExtentCount = Bad.size();
    Good &= Rejected(Invalid);
    Invalid.RuntimeExtentCount = Extents.size();
    for (unsigned Failure = 0; Failure < 5; ++Failure) {
      Bad[0] = Extents[0];
      if (Failure == 0)
        Bad[0].Namespace = 2;
      else if (Failure == 1)
        Bad[0].Class = 1;
      else if (Failure == 2)
        Bad[0].Size = 0;
      else if (Failure == 3)
        Bad[0].Register = 1;
      else
        Bad[0].Space = 9;
      Good &= Rejected(Invalid);
    }
    Bad[0] = Extents[0];
    Bad[0].Count = UINT32_MAX;
    Good &= Rejected(Invalid);
    Bad[0] = Extents[0];
    Bad[1].Count = UINT32_MAX;
    Good &= Rejected(Invalid);
    for (auto &Extent : Extents)
      Extent.Count = 0;
    Output.fill(0x5a5a5a5a);
    Policy = {};
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == S_OK;
    for (unsigned Lane = 0; Lane < 5; ++Lane)
      Good &= Output[2 + Lane * 4] == 0 && Output[3 + Lane * 4] == 0 &&
              Output[4 + Lane * 4] == (Lane == 4 ? 299 : Lane * 86) &&
              Output[5 + Lane * 4] == Lane;
    for (unsigned I : {0u, 1u, 22u, 23u})
      Good &= Output[I] == 0x5a5a5a5a;
    for (unsigned I = 1; I < Policy.Buffers.size(); ++I)
      Good &= Policy.Buffers[I] == 0;
    for (auto Calls : Policy.Images)
      Good &= Calls == 0;

    struct DescriptorChecks {
      std::array<std::array<unsigned, Count + 2>, 3> Calls{};
      unsigned RejectClass = UINT32_MAX;
      unsigned RejectIndex = UINT32_MAX;
    } Checks;
    for (unsigned I = 0; I < 3; ++I)
      Extents[I].Count = Count;
    Extents[3].Count = 1;
    Desc.ExecutionFlags = FeMeWarpDispatchCooperativeExecution;
    Desc.ValidateExecutionState = [](void *) -> std::int32_t { return S_OK; };
    Desc.DescriptorBindingContext = &Checks;
    Desc.ValidateDescriptorBinding = [](void *Context, std::uint32_t Class,
                                        std::uint32_t Index) -> std::int32_t {
      auto &State = *static_cast<DescriptorChecks *>(Context);
      if (Class >= State.Calls.size() || Index >= State.Calls[Class].size())
        return E_INVALIDARG;
      ++State.Calls[Class][Index];
      return Class == State.RejectClass && Index == State.RejectIndex
                 ? E_INVALIDARG
                 : S_OK;
    };
    Output.fill(0x5a5a5a5a);
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == S_OK;
    for (unsigned I = 0; I < Count; ++I) {
      unsigned Register = Count - I - 1;
      bool Selected = Register == 0 || Register == 86 || Register == 172 ||
                      Register == 258 || Register == 299;
      Good &= (Checks.Calls[0][I + 1] != 0) == Selected &&
              (Checks.Calls[1][I] != 0) == Selected &&
              (Checks.Calls[2][I] != 0) == Selected;
    }
    Good &= Checks.Calls[0][0] != 0 && Checks.Calls[0][Count + 1] == 1;
    for (unsigned Class = 0; Class != 3; ++Class) {
      Checks = {};
      Checks.RejectClass = Class;
      Checks.RejectIndex = Class == 0 ? Count : Count - 1;
      Output.fill(0x5a5a5a5a);
      Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == E_INVALIDARG;
      for (auto Word : Output)
        Good &= Word == 0x5a5a5a5a;
      Good &= Checks.Calls[Class][Checks.RejectIndex] == 1;
    }
    auto BadCallback = Desc;
    BadCallback.ExecutionFlags = 0;
    Good &= Rejected(BadCallback);
    BadCallback = Desc;
    BadCallback.ValidateDescriptorBinding = nullptr;
    Good &= Rejected(BadCallback);
  } else {
    Output.fill(0x5a5a5a5a);
    Desc.RuntimeExtentCount = 1;
    Desc.RuntimeExtents = Extents.data();
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == E_INVALIDARG;
    for (auto Word : Output)
      Good &= Word == 0x5a5a5a5a;
  }
  FeMeWarpDestroyComputePipeline(Pipeline);
  return Good;
}

bool testWarpCompilerFullImageRange(const std::vector<std::uint32_t> &Tokens) {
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
  bool Found = false, Good = true;
  for (unsigned Index = 0;; ++Index) {
    FeMeWarpBindingRequirement Requirement;
    Result =
        FeMeWarpGetComputeBindingRequirement(Pipeline, Index, &Requirement);
    if (Result == 1)
      break;
    if (Result) {
      Good = false;
      break;
    }
    if (Requirement.Namespace == 1) {
      std::printf("Image requirement: space=%u register=%u count=%u\n",
                  Requirement.Space, Requirement.Register, Requirement.Count);
      Found |= Requirement.Space == 7 && Requirement.Register == 3 &&
               Requirement.Count == 128;
    }
  }
  FeMeWarpDestroyComputePipeline(Pipeline);
  return Good && Found;
}

bool testWarpCompilerImageAtomics(const std::vector<std::uint32_t> &Tokens,
                                  bool Signed) {
  void *Shader = nullptr, *Original = nullptr, *Pipeline = nullptr;
  FeMeWarpCompiledShaderInfo Info;
  if (FeMeWarpCompileDXILProgram(Tokens.data(),
                                 static_cast<std::uint32_t>(Tokens.size()),
                                 &Shader, &Info))
    return false;
  auto Result = FeMeWarpCreateComputePipeline(Shader, &Original);
  FeMeWarpDestroyCompiledShader(Shader);
  if (Result)
    return false;
  Result = FeMeWarpRetainComputePipeline(Original, &Pipeline);
  FeMeWarpDestroyComputePipeline(Original);
  if (Result)
    return false;
  std::array<std::uint32_t, 128> Output;
  std::array<std::array<std::uint32_t, 32>, 2> Storage;
  std::array<FeMeWarpImageBinding, 3> Images{};
  std::array<FeMeWarpImageMipLayout, 3> Layouts{};
  for (unsigned I = 0; I < Images.size(); ++I) {
    auto &Image = Images[I];
    Image.Data = I < 2 ? Storage[I].data() : nullptr;
    Image.SizeInBytes = I < 2 ? sizeof(Storage[I]) : 0;
    Image.Space = 7;
    Image.Register = 3 + I;
    Image.Namespace = 2;
    Image.Format = Signed ? DXGI_FORMAT_R32_SINT : DXGI_FORMAT_R32_UINT;
    Image.Dimension = FeMeWarpImageDimension::Texture2D;
    if (I == 2)
      continue;
    Image.Width = 8;
    Image.Height = Image.Depth = Image.ArrayLayers = Image.MipLevels = 1;
    Image.MipLayoutCount = 1;
    Layouts[I] = {32, 64, 64};
    Image.MipLayouts = &Layouts[I];
  }
  FeMeWarpBufferBinding Buffer;
  Buffer.Data = Output.data();
  Buffer.SizeInBytes = sizeof(Output);
  Buffer.Namespace = 2;
  FeMeWarpDispatchDesc Desc;
  Desc.BufferCount = 1;
  Desc.Buffers = &Buffer;
  Desc.ImageCount = Images.size();
  Desc.Images = Images.data();
  bool Good = testDeniedImageAccess(Pipeline, Desc);
  ImageAccessPolicy Policy;
  Policy.Images = Images.data();
  Policy.Count = Desc.ImageCount;
  Desc.ValidateImageAccess = ImageAccessPolicy::validate;
  Desc.ImageAccessContext = &Policy;
  for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
    Output.fill(0x5a5a5a5a);
    for (auto &Data : Storage) {
      Data.fill(0x5a5a5a5a);
      for (unsigned X = 0; X < 8; ++X)
        Data[8 + X] = 0x80000010u + X - 2;
    }
    if (FeMeWarpDispatchCompute(Pipeline, &Desc)) {
      Good = false;
      break;
    }
    for (unsigned Image = 0; Image < 2; ++Image)
      for (unsigned Word = 0; Word < 32; ++Word) {
        std::uint32_t Expected = 0x5a5a5a5a;
        if (Word >= 8 && Word < 16) {
          unsigned X = Word - 8;
          Expected = X >= 2 && X < 6 && ((X - 2) & 1) == Image
                         ? 66
                         : 0x80000010u + X - 2;
        }
        Good &= Storage[Image][Word] == Expected;
      }
    for (unsigned Word = 0; Word < Output.size(); ++Word) {
      std::uint32_t Expected = 0x5a5a5a5a;
      unsigned Record = Word / 16;
      unsigned Field = Word % 16;
      if (Record >= 2 && Record < 6 && Field < 12) {
        unsigned Lane = Record - 2;
        std::uint32_t Or = (Signed ? 0x80000113u : 0x113u) + Lane;
        std::uint32_t Xor = Or ^ 0x80u;
        std::array<std::uint32_t, 12> Values{0x80000010u + Lane,
                                             0x80000013u + Lane,
                                             0x13u + Lane,
                                             Or,
                                             Xor,
                                             Signed ? Xor : 8u,
                                             20,
                                             33,
                                             33,
                                             66,
                                             0,
                                             0};
        Expected = Values[Field];
      }
      Good &= Output[Word] == Expected;
    }
  }
  FeMeWarpDestroyComputePipeline(Pipeline);
  return Good;
}

bool testWarpCompilerImages(const std::vector<std::uint32_t> &Tokens,
                            bool Sampling, bool NativeHeap) {
  void *Shader = nullptr, *Original = nullptr, *Pipeline = nullptr;
  FeMeWarpCompiledShaderInfo Info;
  if (FeMeWarpCompileDXILProgram(Tokens.data(),
                                 static_cast<std::uint32_t>(Tokens.size()),
                                 &Shader, &Info))
    return false;
  auto Result = FeMeWarpCreateComputePipeline(Shader, &Original);
  FeMeWarpDestroyCompiledShader(Shader);
  if (Result)
    return false;
  Result = FeMeWarpRetainComputePipeline(Original, &Pipeline);
  FeMeWarpDestroyComputePipeline(Original);
  if (Result)
    return false;

  std::array<std::uint32_t, 48> Output;
  Output.fill(0x5a5a5a5a);
  FeMeWarpBufferBinding Buffer;
  Buffer.Data = Output.data();
  Buffer.SizeInBytes = 32 * sizeof(Output[0]);
  FeMeWarpDispatchDesc Desc;
  Desc.BufferCount = 1;
  Desc.Buffers = &Buffer;
  std::array<FeMeWarpImageBinding, 4> Images{};
  std::array<std::array<FeMeWarpImageMipLayout, 2>, 4> Layouts{};
  std::array<std::vector<unsigned char>, 4> Storage;
  for (unsigned I = 0; I < Images.size(); ++I) {
    auto &Image = Images[I];
    Storage[I].resize(4096, 0x5a);
    Image.Data = Storage[I].data();
    Image.SizeInBytes = Storage[I].size();
    Image.Space = 7;
    Image.Register = 3 + I % 2;
    Image.Namespace = I < 2 ? 1 : 2;
    Image.Format = DXGI_FORMAT_R32G32B32A32_UINT;
    Image.Dimension = FeMeWarpImageDimension::Texture2DArray;
    Image.Width = Image.Height = I < 2 ? 4 : 2;
    Image.Depth = 1;
    Image.ArrayLayers = 2;
    Image.MipLevels = Image.MipLayoutCount = I < 2 ? 2 : 1;
    Layouts[I][0] = {32, 256, 1024};
    Layouts[I][1] = {2112, 256, 512};
    Image.MipLayouts = Layouts[I].data();
    for (unsigned Mip = 0; Mip < Image.MipLevels; ++Mip)
      for (unsigned Layer = 0; Layer < Image.ArrayLayers; ++Layer)
        for (unsigned Y = 0; Y < Image.Height >> Mip; ++Y)
          for (unsigned X = 0; X < Image.Width >> Mip; ++X) {
            std::array<std::uint32_t, 4> Texel{};
            for (unsigned C = 0; C < Texel.size(); ++C)
              Texel[C] =
                  1000 * I + 100 * Mip + 40 * Layer + 10 * Y + X + 10000 * C;
            auto Offset = Layouts[I][Mip].Offset +
                          Layer * Layouts[I][Mip].SlicePitch +
                          Y * Layouts[I][Mip].RowPitch + X * sizeof(Texel);
            std::memcpy(Storage[I].data() + Offset, Texel.data(),
                        sizeof(Texel));
          }
  }
  Images[0].Shader4ComponentMapping = 0x1000 | 2 | (5 << 6) | (4 << 9);
  std::array<FeMeWarpSamplerBinding, 2> Samplers{};
  std::array<float, 4> Samples{2, 6, 10, 14};
  if (Sampling) {
    for (unsigned I = 0; I < 2; ++I) {
      Images[I] = {};
      auto &Image = Images[I];
      Image.Data = Samples.data();
      Image.SizeInBytes = sizeof(Samples);
      Image.Space = 7;
      Image.Register = 3 + I;
      Image.Format = DXGI_FORMAT_R32_FLOAT;
      Image.Width = Image.Height = 2;
      Image.Depth = 1;
      Image.MipLevels = Image.MipLayoutCount = 1;
      Layouts[I][0] = {0, 8, 16};
      Image.MipLayouts = Layouts[I].data();
      Samplers[I].Space = 7;
      Samplers[I].Register = 3 + I;
      Samplers[I].Filter = I ? 0x15 : 0;
    }
    Desc.SamplerCount = Samplers.size();
    Desc.Samplers = Samplers.data();
  }
  Desc.ImageCount = Sampling ? 2 : 4;
  Desc.Images = Images.data();
  bool Good = true;
  if (NativeHeap) {
    // SM 6.6 heap-direct indexing: slot 0 of each heap is one
    // FeMeWarpDescriptorHeapSpace entry. A point-sampled (0.5, 0.5) read and a
    // Load of texel (0, 0) give 14 and 2.
    Images[2] = Images[0];
    Images[2].Space = FeMeWarpDescriptorHeapSpace;
    Images[2].Register = 0;
    Images[2].DescriptorHeapEntry = true;
    Images[2].MipLayouts = Layouts[0].data();
    Samplers[1] = {};
    Samplers[1].Space = FeMeWarpDescriptorHeapSpace;
    Samplers[1].Register = 0;
    Samplers[1].DescriptorHeapEntry = true;
    Desc.ImageCount = 3;
    Desc.SamplerCount = 2;
    Good = FeMeWarpDispatchCompute(Pipeline, &Desc) == 0;
    bool Image = Output[0] == 0x40000000u;
    for (unsigned I = 0; I < 4; ++I)
      Good &= Output[I] == (Image ? 0x40000000u : 0x41600000u);
    // An empty heap reads null descriptors instead of failing the dispatch: a
    // null image loads zero.
    Output.fill(0x5a5a5a5a);
    Desc.ImageCount = 2;
    Desc.SamplerCount = 1;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == 0;
    for (unsigned I = 0; Image && I < 4; ++I)
      Good &= Output[I] == 0;
    FeMeWarpDestroyComputePipeline(Pipeline);
    return Good;
  }

  auto Bad = Desc;
  Bad.Version = 5;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  Bad = Desc;
  Bad.Images = nullptr;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
  // Like stock WARP, an unbound register reads as a null descriptor.
  Bad = Desc;
  --Bad.ImageCount;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) == S_OK;
  auto Saved = Images[0];
  Images[0] = Images[1];
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Images[0] = Saved;
  for (auto Namespace : {0u, 3u, 4u}) {
    Images[0].Namespace = Namespace;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  }
  Images[0] = Saved;
  Images[0].Data = nullptr;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Images[0] = Saved;
  Images[0].SampleCount = 2;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Images[0] = Saved;
  Images[0].FirstDepthSlice = 1;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Images[0] = Saved;
  Images[0].PlaneCount = 2;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Images[0] = Saved;
  Images[0].Format = DXGI_FORMAT_R32_TYPELESS;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Images[0] = Saved;
  Images[0].Width = 16385;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Images[0] = Saved;
  Images[0].MipLayouts = nullptr;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Images[0] = Saved;
  ++Images[0].MipLayoutCount;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Images[0] = Saved;
  Images[0].MipLevels = Images[0].MipLayoutCount = 16;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Images[0] = Saved;
  Images[0].Dimension = static_cast<FeMeWarpImageDimension>(0);
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Images[0] = Saved;
  auto SavedLayout = Layouts[0][0];
  for (auto Offset :
       {Saved.SizeInBytes, std::numeric_limits<std::uint64_t>::max()}) {
    Layouts[0][0].Offset = Offset;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  }
  Layouts[0][0] = SavedLayout;
  for (auto Pitch : {1ull, std::numeric_limits<std::uint64_t>::max()}) {
    Layouts[0][0].RowPitch = Pitch;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
    Layouts[0][0] = SavedLayout;
    Layouts[0][0].SlicePitch = Pitch;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
    Layouts[0][0] = SavedLayout;
  }
  if (Sampling) {
    Bad = Desc;
    Bad.Samplers = nullptr;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) < 0;
    Bad = Desc;
    --Bad.SamplerCount;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Bad) == S_OK;
    auto SavedSampler = Samplers[0];
    Samplers[0] = Samplers[1];
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
    Samplers[0] = SavedSampler;
    for (auto Filter : {2u, 0x40u, 0x55u | 0x200u}) {
      Samplers[0].Filter = Filter;
      Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
    }
    Samplers[0] = SavedSampler;
    Samplers[0].AddressU = 0;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
    Samplers[0] = SavedSampler;
    Samplers[0].ComparisonFunc = 9;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
    Samplers[0] = SavedSampler;
    Samplers[0].MaxAnisotropy = 17;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
    Samplers[0] = SavedSampler;
    Samplers[0].MaxLOD = -1;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
    Samplers[0] = SavedSampler;
    Samplers[0].BorderColor[0] = std::numeric_limits<float>::quiet_NaN();
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
    Samplers[0] = SavedSampler;
    Samplers[0].Flags = 4;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
    Samplers[0] = SavedSampler;
    // Anisotropic minification and magnification with a point mip filter is
    // valid; anisotropy with point minification is not.
    Samplers[0].Filter = 0x54;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == 0;
    Samplers[0].Filter = 0x50;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
    Samplers[0] = SavedSampler;
  }
  Good &= testDeniedImageAccess(Pipeline, Desc);
  ImageAccessPolicy Policy;
  Policy.Images = Images.data();
  Policy.Count = Desc.ImageCount;
  Desc.ValidateImageAccess = ImageAccessPolicy::validate;
  Desc.ImageAccessContext = &Policy;
  auto Before = Storage;
  for (unsigned Repeat = 0; Repeat < 3 && Good; ++Repeat) {
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == 0;
    for (unsigned I = 0; I < (Sampling ? 8u : 32u); ++I) {
      std::uint32_t Expected;
      if (Sampling) {
        float Value = I % 2 ? 8 : 14;
        std::memcpy(&Expected, &Value, sizeof(Expected));
      } else {
        unsigned Thread = I / 8, C = I % 4, Index = Thread % 2;
        Expected = 1000 * (Index + (I % 8 >= 4 ? 2 : 0)) + 40 + Thread / 2 +
                   10000 * C + (I % 8 < 4 ? 110 : 0);
        if (I % 8 < 4 && !Index)
          Expected = C == 0   ? Expected + 20000
                     : C == 1 ? Expected - 10000
                     : C == 2 ? 1
                              : 0;
      }
      if (Output[I] != Expected) {
        std::fprintf(stderr, "image/sampler word %u: got %u, expected %u\n", I,
                     Output[I], Expected);
        Good = false;
      }
    }
    for (unsigned I = Sampling ? 8 : 32; I < Output.size(); ++I)
      Good &= Output[I] == 0x5a5a5a5a;
    Good &= Storage == Before;
  }
  if (Sampling) {
    Samplers[0].Filter = 0x115;
    Samplers[1].Filter = 0x195;
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == 0;
    for (unsigned I = 0; I < 8; ++I) {
      float Value;
      std::memcpy(&Value, &Output[I], sizeof(Value));
      Good &= Value == (I % 2 ? 14 : 2);
    }
    for (unsigned I = 0; I < 2; ++I) {
      Samplers[I].AddressU = Samplers[I].AddressV = 4;
      Samplers[I].BorderColor[0] = I ? 30 : 20;
    }
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == 0;
    for (unsigned I = 4; I < 8; ++I) {
      float Value;
      std::memcpy(&Value, &Output[I], sizeof(Value));
      Good &= Value == (I % 2 ? 30 : 20);
    }
    // A UINT border color reaches a float image as its raw bits.
    for (unsigned I = 0; I < 2; ++I) {
      Samplers[I].Flags = FeMeWarpSamplerUintBorderColor;
      Samplers[I].BorderColor[0] = std::numeric_limits<float>::quiet_NaN();
      float Border = I ? 31.0f : 21.0f;
      std::memcpy(&Samplers[I].UintBorderColor[0], &Border, sizeof(Border));
    }
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == 0;
    for (unsigned I = 4; I < 8; ++I) {
      float Value;
      std::memcpy(&Value, &Output[I], sizeof(Value));
      Good &= Value == (I % 2 ? 31 : 21);
    }
  }
  Images[0] = {};
  Images[0].Space = 7;
  Images[0].Register = 3;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == 0;
  for (unsigned Thread : {0u, 2u})
    for (unsigned C = 0; C < (Sampling ? 1u : 4u); ++C)
      Good &= Output[Sampling ? Thread : Thread * 8 + C] == 0;
  FeMeWarpDestroyComputePipeline(Pipeline);
  return Good;
}

static bool seedBCSampleBlock(DXGI_FORMAT Format, unsigned Pass,
                              unsigned char *Block,
                              std::array<std::array<double, 4>, 4> &Values) {
  auto Write = [&](unsigned Offset, unsigned Count, unsigned Value) {
    for (unsigned I = 0; I < Count; ++I)
      Block[(Offset + I) / 8] |=
          static_cast<unsigned char>(((Value >> I) & 1) << ((Offset + I) % 8));
  };
  const unsigned Pixels[] = {0, 1, 4, 5};
  for (auto &Value : Values)
    Value = {0, 0, 0, 1};
  switch (Format) {
  case DXGI_FORMAT_BC1_UNORM:
  case DXGI_FORMAT_BC1_UNORM_SRGB:
  case DXGI_FORMAT_BC2_UNORM:
  case DXGI_FORMAT_BC2_UNORM_SRGB:
  case DXGI_FORMAT_BC3_UNORM:
  case DXGI_FORMAT_BC3_UNORM_SRGB: {
    bool BC1 =
        Format == DXGI_FORMAT_BC1_UNORM || Format == DXGI_FORMAT_BC1_UNORM_SRGB;
    bool BC2 =
        Format == DXGI_FORMAT_BC2_UNORM || Format == DXGI_FORMAT_BC2_UNORM_SRGB;
    unsigned ColorOffset = BC1 ? 0 : 64;
    unsigned Red = Pass & 1 ? 255 : 0;
    Write(ColorOffset, 16, Pass & 1 ? 0xf800 : 0);
    Write(ColorOffset + 16, 16, 0xffff);
    for (unsigned I = 0; I < 4; ++I) {
      Write(ColorOffset + 32 + Pixels[I] * 2, 2, I);
      for (unsigned C = 0; C < 3; ++C) {
        unsigned Low = C == 0 ? Red : 0;
        unsigned Value = I == 0   ? Low
                         : I == 1 ? 255
                         : BC1    ? (I == 2 ? (Low + 255) / 2 : 0)
                         : I == 2 ? Low + (255 - Low) * 85 / 256
                                  : 255 - ((255 - Low) * 85 + 255) / 256;
        Values[I][C] = Value / 255.0;
      }
      if (BC1) {
        if (I == 3)
          Values[I][3] = 0;
      } else if (BC2) {
        const unsigned Alpha[] = {1, 5, 10, 15};
        Write(Pixels[I] * 4, 4, Alpha[I]);
        Values[I][3] = Alpha[I] / 15.0;
      } else {
        const unsigned Codes[] = {0, 1, 6, 7};
        const unsigned Alpha[] = {255, 0, 73, 36};
        Write(0, 8, 255);
        Write(16 + Pixels[I] * 3, 3, Codes[I]);
        Values[I][3] = Alpha[I] / 255.0;
      }
    }
    break;
  }
  case DXGI_FORMAT_BC4_UNORM:
  case DXGI_FORMAT_BC4_SNORM:
  case DXGI_FORMAT_BC5_UNORM:
  case DXGI_FORMAT_BC5_SNORM: {
    bool Signed =
        Format == DXGI_FORMAT_BC4_SNORM || Format == DXGI_FORMAT_BC5_SNORM;
    unsigned Channels =
        Format == DXGI_FORMAT_BC5_UNORM || Format == DXGI_FORMAT_BC5_SNORM ? 2
                                                                           : 1;
    for (unsigned C = 0; C < Channels; ++C) {
      bool Reverse = ((Pass & 1) != 0) != (C != 0);
      unsigned Low = Signed ? 156 : 50, High = Signed ? 100 : 200;
      Write(C * 64, 8, Reverse ? Low : High);
      Write(C * 64 + 8, 8, Reverse ? High : Low);
      double Endpoint0 = Reverse ? (Signed ? -100 : 50) : (Signed ? 100 : 200);
      double Endpoint1 = Reverse ? (Signed ? 100 : 200) : (Signed ? -100 : 50);
      const unsigned Codes[] = {2, 3, 6, 7};
      for (unsigned I = 0; I < 4; ++I) {
        unsigned Code = Codes[I];
        Write(C * 64 + 16 + Pixels[I] * 3, 3, Code);
        if (Reverse && Code >= 6) {
          Values[I][C] = Code == 7 ? 1 : (Signed ? -1 : 0);
        } else {
          unsigned Steps = Reverse ? 5 : 7;
          double Interpolated =
              ((Steps + 1 - Code) * Endpoint0 + (Code - 1) * Endpoint1) / Steps;
          double Scaled = Interpolated * (Signed ? 32767.0 / 127.0 : 257.0);
          Values[I][C] = std::trunc(Scaled) / (Signed ? 32767.0 : 65535.0);
        }
      }
    }
    break;
  }
  case DXGI_FORMAT_BC6H_UF16:
  case DXGI_FORMAT_BC6H_SF16: {
    bool Signed = Format == DXGI_FORMAT_BC6H_SF16;
    Write(0, 5, 3);
    for (unsigned Endpoint = 0; Endpoint < 2; ++Endpoint)
      for (unsigned C = 0; C < 3; ++C) {
        unsigned Value =
            Signed ? (C == 0   ? 512
                      : C == 1 ? 511
                               : 0)
                   : (C == 0 || (C == 1) == bool(Pass & 1) ? 1023 : 0);
        Write(5 + Endpoint * 30 + C * 10, 10, Value);
        for (auto &Texel : Values)
          Texel[C] = Signed ? (C == 0   ? -65504
                               : C == 1 ? 65504
                                        : 0)
                            : (Value ? 65504 : 0);
      }
    break;
  }
  case DXGI_FORMAT_BC7_UNORM:
  case DXGI_FORMAT_BC7_UNORM_SRGB: {
    const unsigned char Encoded[] = {0x40, 0x19, 0x99, 0x02, 0x55, 0xf0,
                                     0x90, 0xa8, 0x10, 0x32, 0x54, 0x76,
                                     0x98, 0xba, 0xdc, 0xfe};
    const unsigned Texels[4][4] = {{101, 41, 21, 145},
                                   {107, 48, 27, 141},
                                   {127, 73, 47, 128},
                                   {133, 80, 53, 124}};
    std::memcpy(Block, Encoded, sizeof(Encoded));
    for (unsigned I = 0; I < 4; ++I)
      for (unsigned C = 0; C < 4; ++C)
        Values[I][C] = Texels[I][C] / 255.0;
    break;
  }
  default:
    std::fprintf(stderr, "Unsupported BC fixture format %u\n", Format);
    return false;
  }
  return true;
}

static bool
testWarpCompilerSampledImages(const std::vector<std::uint32_t> &Tokens,
                              DXGI_FORMAT Format) {
  bool Compressed = Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
  bool SRGB = Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
              Format == DXGI_FORMAT_BC1_UNORM_SRGB ||
              Format == DXGI_FORMAT_BC2_UNORM_SRGB ||
              Format == DXGI_FORMAT_BC3_UNORM_SRGB ||
              Format == DXGI_FORMAT_BC7_UNORM_SRGB;
  void *Shader = nullptr, *Original = nullptr, *Pipeline = nullptr;
  FeMeWarpCompiledShaderInfo Info;
  if (FeMeWarpCompileDXILProgram(Tokens.data(),
                                 static_cast<std::uint32_t>(Tokens.size()),
                                 &Shader, &Info))
    return false;
  auto Result = FeMeWarpCreateComputePipeline(Shader, &Original);
  FeMeWarpDestroyCompiledShader(Shader);
  if (Result)
    return false;
  Result = FeMeWarpRetainComputePipeline(Original, &Pipeline);
  FeMeWarpDestroyComputePipeline(Original);
  if (Result)
    return false;

  std::array<unsigned char, 32> Storage;
  Storage.fill(0x5a);
  std::array<std::array<unsigned char, 4>, 4> Texels{{{0, 32, 255, 20},
                                                      {10, 64, 192, 64},
                                                      {11, 128, 128, 128},
                                                      {255, 200, 64, 255}}};
  std::array<std::uint32_t, 56> Output;
  Output.fill(0x5a5a5a5a);
  std::array<FeMeWarpBufferBinding, 2> Buffers{};
  Buffers[0].Data = Output.data();
  Buffers[0].SizeInBytes = 48 * sizeof(Output[0]);
  FeMeWarpImageMipLayout Layout{4, Compressed ? 20u : 12u,
                                Compressed ? 20u : 24u};
  std::array<FeMeWarpImageBinding, 3> Images{};
  std::array<FeMeWarpSamplerBinding, 2> Samplers{};
  for (unsigned I = 0; I < 2; ++I) {
    auto &Image = Images[I];
    Image.Data = Storage.data();
    Image.SizeInBytes = Storage.size();
    Image.Space = 7;
    Image.Register = 3 + I;
    Image.Format = Format;
    Image.Width = Image.Height = 2;
    Image.Depth = 1;
    Image.MipLevels = Image.MipLayoutCount = 1;
    Image.MipLayouts = &Layout;
    Samplers[I].Space = 7;
    Samplers[I].Register = 3 + I;
    Samplers[I].Filter = I ? 0x15 : 0;
  }
  FeMeWarpDispatchDesc Desc;
  Desc.BufferCount = 1;
  Desc.Buffers = Buffers.data();
  Desc.ImageCount = 2;
  Desc.Images = Images.data();
  Desc.SamplerCount = Samplers.size();
  Desc.Samplers = Samplers.data();
  Images[2] = Images[0];
  Images[2].Namespace = 2;
  Images[2].Register = 9;
  Desc.ImageCount = 3;
  bool Good = FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Desc.ImageCount = 2;
  Buffers[1].Data = Storage.data();
  Buffers[1].SizeInBytes = Storage.size();
  Buffers[1].Namespace = 1;
  Buffers[1].Register = 9;
  Buffers[1].Kind = 2;
  Buffers[1].Format = Format;
  Desc.BufferCount = 2;
  Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
  Desc.BufferCount = 1;
  for (auto Word : Output)
    Good &= Word == 0x5a5a5a5a;

  auto OriginalImage = Images[0];
  if (Compressed) {
    unsigned UnitBytes = Format == DXGI_FORMAT_BC1_UNORM ||
                                 Format == DXGI_FORMAT_BC1_UNORM_SRGB ||
                                 Format == DXGI_FORMAT_BC4_UNORM ||
                                 Format == DXGI_FORMAT_BC4_SNORM
                             ? 8
                             : 16;
    for (unsigned Case = 0; Case < 6; ++Case) {
      auto BadLayout = Layout;
      Images[0] = OriginalImage;
      Images[0].MipLayouts = &BadLayout;
      if (Case == 0)
        BadLayout.RowPitch = UnitBytes - 1;
      if (Case == 1)
        BadLayout.SlicePitch = UnitBytes - 1;
      if (Case == 2)
        BadLayout.Offset = Storage.size() - UnitBytes + 1;
      if (Case == 3) {
        Images[0].Width = 5;
        BadLayout.RowPitch = UnitBytes;
      }
      if (Case == 4) {
        Images[0].Height = 5;
        BadLayout.SlicePitch = UnitBytes;
      }
      if (Case == 5)
        Images[0].Dimension = FeMeWarpImageDimension::Texture3D;
      Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) < 0;
    }
    Images[0] = OriginalImage;
    for (auto Word : Output)
      Good &= Word == 0x5a5a5a5a;
  }
  Good &= testDeniedImageAccess(Pipeline, Desc);
  ImageAccessPolicy Policy;
  Policy.Images = Images.data();
  Policy.Count = Desc.ImageCount;
  Desc.ValidateImageAccess = ImageAccessPolicy::validate;
  Desc.ImageAccessContext = &Policy;
  for (unsigned Pass = 0; Pass < 7 && Good; ++Pass) {
    std::array<std::array<double, 4>, 4> Values{};
    Texels[0][0] = Pass;
    if (Compressed) {
      std::array<unsigned char, 16> Block{};
      Good &= seedBCSampleBlock(Format, Pass, Block.data(), Values);
      unsigned UnitBytes = Format == DXGI_FORMAT_BC1_UNORM ||
                                   Format == DXGI_FORMAT_BC1_UNORM_SRGB ||
                                   Format == DXGI_FORMAT_BC4_UNORM ||
                                   Format == DXGI_FORMAT_BC4_SNORM
                               ? 8
                               : 16;
      std::memcpy(Storage.data() + 4, Block.data(), UnitBytes);
    } else {
      for (unsigned Pixel = 0; Pixel < Texels.size(); ++Pixel) {
        std::memcpy(Storage.data() + 4 + Pixel / 2 * 12 + Pixel % 2 * 4,
                    Texels[Pixel].data(), 4);
        for (unsigned C = 0; C < 4; ++C)
          Values[Pixel][C] = Texels[Pixel][C] / 255.0;
      }
    }
    auto Before = Storage;
    bool Clamp = Pass == 1 || Pass == 2;
    bool Border = Pass == 4;
    bool MirrorOnce = Pass == 5;
    bool Mirror = Pass == 6;
    for (auto &Sampler : Samplers) {
      Sampler.AddressU = Sampler.AddressV = MirrorOnce ? 5
                                            : Mirror   ? 2
                                            : Border   ? 4
                                            : Clamp    ? 3
                                                       : 1;
      const float Colors[] = {0.1f, 0.3f, 0.7f, 0.9f};
      std::copy(std::begin(Colors), std::end(Colors), Sampler.BorderColor);
    }
    Images[0] = OriginalImage;
    if (Pass == 2) {
      Images[0] = {};
      Images[0].Space = 7;
      Images[0].Register = 3;
      Images[0].Format = Format;
    }
    Output.fill(0x5a5a5a5a);
    if (Pass == 0)
      Good &= testUnusedImageAccess(Pipeline, Desc);
    Good &= FeMeWarpDispatchCompute(Pipeline, &Desc) == 0;
    auto Decode = [&](unsigned Pixel, unsigned Channel) {
      double Encoded = Values[Pixel][Channel];
      if (!SRGB || Channel == 3)
        return Encoded;
      return Encoded <= 0.04045 ? Encoded / 12.92
                                : std::pow((Encoded + 0.055) / 1.055, 2.4);
    };
    for (unsigned Thread = 0; Thread < 4; ++Thread)
      for (unsigned Operation = 0; Operation < 3; ++Operation)
        for (unsigned Channel = 0; Channel < 4; ++Channel) {
          double Expected = 0;
          if (Operation == 2 && Thread == 3 && Channel == 3 &&
              (Format == DXGI_FORMAT_BC4_UNORM ||
               Format == DXGI_FORMAT_BC4_SNORM ||
               Format == DXGI_FORMAT_BC5_UNORM ||
               Format == DXGI_FORMAT_BC5_SNORM ||
               Format == DXGI_FORMAT_BC6H_UF16 ||
               Format == DXGI_FORMAT_BC6H_SF16))
            Expected = 1;
          if (!(Pass == 2 && !(Thread & 1)) &&
              !(Operation == 2 && Thread == 3)) {
            if (Operation == 2)
              Expected = Decode(Thread, Channel);
            else if (Operation == 1 && Border) {
              const double Colors[] = {0.1, 0.3, 0.7, 0.9};
              bool Scalar = Format == DXGI_FORMAT_BC4_UNORM ||
                            Format == DXGI_FORMAT_BC4_SNORM;
              bool Dual = Format == DXGI_FORMAT_BC5_UNORM ||
                          Format == DXGI_FORMAT_BC5_SNORM;
              bool RGB = Format == DXGI_FORMAT_BC6H_UF16 ||
                         Format == DXGI_FORMAT_BC6H_SF16;
              Expected = Colors[Channel];
              if ((Scalar && Channel > 0) || (Dual && Channel > 1) ||
                  (RGB && Channel == 3))
                Expected = Channel == 3 ? 1 : 0;
            } else if (Operation == 1 && Clamp)
              Expected = Decode(1, Channel);
            else if (Operation == 1 && MirrorOnce)
              Expected = Thread & 1
                             ? (Decode(1, Channel) + Decode(3, Channel)) / 2
                             : Decode(1, Channel);
            else if (Operation == 1 && Mirror && !(Thread & 1))
              Expected = Decode(0, Channel);
            else if (Thread & 1)
              for (unsigned Pixel = 0; Pixel < 4; ++Pixel)
                Expected += Decode(Pixel, Channel) / 4;
            else
              Expected = Decode(3, Channel);
          }
          unsigned Word = Thread * 12 + Operation * 4 + Channel;
          float Actual;
          std::memcpy(&Actual, &Output[Word], sizeof(Actual));
          if (!std::isfinite(Actual) ||
              std::abs(Actual - Expected) > 0.000001) {
            std::fprintf(
                stderr,
                "sampled format %u pass %u word %u: got %.9g, expected %.9g\n",
                Format, Pass, Word, Actual, Expected);
            Good = false;
          }
        }
    for (unsigned I = 48; I < Output.size(); ++I)
      Good &= Output[I] == 0x5a5a5a5a;
    Good &= Storage == Before;
  }
  FeMeWarpDestroyComputePipeline(Pipeline);
  return Good;
}

bool testWarpCompilerSRGBImages(const std::vector<std::uint32_t> &Tokens) {
  return testWarpCompilerSampledImages(Tokens, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
}

bool testWarpCompilerBCImages(const std::vector<std::uint32_t> &Tokens) {
  for (auto Format :
       {DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM_SRGB,
        DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM_SRGB,
        DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM_SRGB,
        DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_SNORM, DXGI_FORMAT_BC5_UNORM,
        DXGI_FORMAT_BC5_SNORM, DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC6H_SF16,
        DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM_SRGB})
    if (!testWarpCompilerSampledImages(Tokens, Format))
      return false;
  return true;
}

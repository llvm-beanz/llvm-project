//===- WarpCompilerArtifact.h - Admitted transported code ---------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef FEME_TOOLS_WARPCOMPILERARTIFACT_H
#define FEME_TOOLS_WARPCOMPILERARTIFACT_H

#include "WarpCompilerProtocol.h"
#include "WarpShaderRuntime.h"
#include "WarpTransportStorage.h"

#include <Windows.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace feme::warp::transport {

struct CompilerModuleArray {
private:
  unsigned *CleanupCounter;

public:
  TransportStorage Storage;
  HMODULE *Data = nullptr;
  std::size_t Bytes = 0;

  explicit CompilerModuleArray(unsigned *CleanupCounter = nullptr)
      : CleanupCounter(CleanupCounter), Storage(CleanupCounter) {}
  void retain();
  std::int32_t release();
  std::int32_t reserve(const FeMeWarpMemoryCallbacks &Memory, std::size_t Count,
                       std::size_t Used = 0);
};

/// Caller-admitted code/reflection ownership. The optional cleanup counter
/// must outlive the artifact, including ownership retained by the runtime.
struct CompilerArtifact {
private:
  unsigned *CleanupCounter;

public:
  struct Section {
    std::size_t Offset = 0, Size = 0, Received = 0, LogicalSize = 0;
    Request Kind = Request::None;
    bool Finalized = false, Registered = false, Described = false;
  };
  static constexpr std::uint32_t ScratchCapacity = 65536;
  static constexpr std::array<unsigned char, 16> Guard{
      0x51, 0x73, 0x98, 0xaf, 0x01, 0x29, 0xb7, 0xc3,
      0x42, 0x64, 0x86, 0xa8, 0x13, 0x35, 0x57, 0x79};

  TransportStorage OwnerBacking, CodeBacking;
  void *Base = nullptr;
  std::size_t Used = 0, Capacity = 0, CodeCapacity = 0;
  std::array<Section, 32> InlineRows{};
  llvm::MutableArrayRef<Section> Sections{InlineRows};
  CompilerModuleArray Imports;
  std::size_t ImportCount = 0;
  unsigned MissingSymbols = 0, Count = 0;
  std::uint64_t Transfers = 0, SectionTransfers = 0;
  RetainedReflection Reflection;
  FeMeWarpMemoryCallbacks Memory;
  TransportStorage Metadata;
  std::size_t MetadataReceived = 0, MetadataExtent = 0;
  llvm::MutableArrayRef<feme::cpu::BoundResourceRange> Ranges;
  llvm::MutableArrayRef<feme::SignatureElementView> SignatureElements;
  llvm::MutableArrayRef<std::uint32_t> SignatureIDs;
  bool Sealed = false;
  /// Code sections are made executable by the worker (parent under ACG).
  bool RemoteProtection = false;

  explicit CompilerArtifact(const FeMeWarpMemoryCallbacks &Memory,
                            unsigned *CleanupCounter = nullptr);
  CompilerArtifact(const CompilerArtifact &) = delete;
  CompilerArtifact &operator=(const CompilerArtifact &) = delete;
  ~CompilerArtifact();
  void release();
  void convertRanges();
  feme::warp::RuntimeShaderDesc
  describeStage(const Message &M,
                feme::cpu::ExecutableStage::StorageOwner Storage);
  std::int32_t allocateArena(std::size_t Bytes);
  static std::int32_t planCapacity(const ArenaPlan &Plan, std::size_t &Bytes,
                                   std::size_t &RowBytes);
  std::int32_t transfer(Message &M);
  bool guardsIntact() const;
  bool containsCode(std::uint64_t Address) const;
  bool valid(const Message &M) const;
  bool validReflection() const;
  feme::warp::ComputeBindingRequirementsView getBindings() const;
};

struct CompilerArtifactDeleter {
  void operator()(CompilerArtifact *Artifact) const;
};
using CompilerArtifactOwner =
    std::unique_ptr<CompilerArtifact, CompilerArtifactDeleter>;

/// Output must be empty. Failure preserves it; callback values are captured
/// before admission. Any cleanup counter must outlive the resulting owner.
std::int32_t createCompilerArtifact(CompilerArtifactOwner &Output,
                                    const FeMeWarpMemoryCallbacks &Memory,
                                    unsigned *CleanupCounter = nullptr);

} // namespace feme::warp::transport

#endif

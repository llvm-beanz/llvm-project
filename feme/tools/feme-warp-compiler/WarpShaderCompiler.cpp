//===- WarpShaderCompiler.cpp - Raw DDI bytecode to shared CPU JIT
//----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "..\..\utils\windows-adapter-bootstrap\WarpRayTracingABI.h"
#include "..\..\utils\windows-adapter-bootstrap\WarpShaderCompilerABI.h"
#include "WarpCompilerInternal.h"
#include "WarpRootValidation.h"
#include "WarpShaderRuntime.h"
#include "WarpStageOwnership.h"

#include "feme/Core/Context.h"
#include "feme/Core/Module.h"
#include "feme/Core/ShaderStage.h"
#include "feme/Dialect/DXSA/IR/DXSA.h"
#include "feme/Graphics/Tessellation.h"
#include "feme/Import/DXIL/DXILImporter.h"
#include "feme/Target/CPU/CompiledStage.h"
#include "feme/Target/DXSA/BinaryParser.h"
#include "feme/Transforms/DXIL/MetadataRaising.h"
#include "feme/Transforms/DXIL/OpRaising.h"
#include "feme/Transforms/DXIL/RootBindingPlan.h"
#include "feme/Transforms/DXIL/SignatureImport.h"
#include "feme/Translate/DXSA/DXSATranslator.h"

#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/BinaryFormat/DXContainer.h"
#include "llvm/ExecutionEngine/SectionMemoryManager.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IntrinsicsDirectX.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Linker/Linker.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Cloning.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>

#include <Windows.h>
#include <dxgiformat.h>

using namespace feme::warp;

namespace {
constexpr std::int32_t InvalidArgument = static_cast<std::int32_t>(0x80070057u);
constexpr std::int32_t CompileFailure = static_cast<std::int32_t>(0x80004005u);
// DXGI_ERROR_UNSUPPORTED: a valid program using a feature FeMe refuses.
constexpr std::int32_t Unsupported = static_cast<std::int32_t>(0x887A0004u);
constexpr std::int32_t OutOfMemory = static_cast<std::int32_t>(0x8007000eu);

struct StageAllocationState
    : llvm::ThreadSafeRefCountedBase<StageAllocationState> {
  CompilerMemoryLease Charge;
  std::atomic<std::int32_t> JITFailure{0};
  explicit StageAllocationState(CompilerMemoryLease &&Charge)
      : Charge(std::move(Charge)) {}
  void recordJITFailure(std::int32_t Result) {
    std::int32_t Expected = 0;
    JITFailure.compare_exchange_strong(Expected, Result);
  }
};

class StageMemoryMapper final
    : public llvm::SectionMemoryManager::MemoryMapper {
  struct Block {
    CompilerMemoryLease Charge;
    llvm::sys::MemoryBlock Memory;
    Block *Next = nullptr;
    explicit Block(CompilerMemoryLease &&Charge) : Charge(std::move(Charge)) {}
  };
  llvm::IntrusiveRefCntPtr<StageAllocationState> State;
  Block *Blocks = nullptr;

  llvm::sys::MemoryBlock fail(std::error_code &EC, std::int32_t Result,
                              llvm::StringRef Message) {
    llvm::errs() << "FeMe WARP compiler: " << Message << "\n";
    State->recordJITFailure(Result);
    EC = std::make_error_code(std::errc::not_enough_memory);
    return {};
  }

public:
  explicit StageMemoryMapper(
      llvm::IntrusiveRefCntPtr<StageAllocationState> State)
      : State(std::move(State)) {}
  ~StageMemoryMapper() override {
    while (Blocks) {
      auto *Current = std::exchange(Blocks, Blocks->Next);
      if (auto EC = llvm::sys::Memory::releaseMappedMemory(Current->Memory))
        llvm::errs() << "FeMe WARP compiler: JIT cleanup failed; retaining "
                        "allocation charge: "
                     << EC.message() << "\n";
      else {
        CompilerMemoryLease Charge(std::move(Current->Charge));
        delete Current;
      }
    }
  }
  llvm::sys::MemoryBlock
  allocateMappedMemory(llvm::SectionMemoryManager::AllocationPurpose,
                       std::size_t NumBytes,
                       const llvm::sys::MemoryBlock *NearBlock, unsigned Flags,
                       std::error_code &EC) override {
    SYSTEM_INFO Info{};
    GetSystemInfo(&Info);
    std::size_t Granularity = Info.dwAllocationGranularity;
    constexpr auto Maximum = std::numeric_limits<std::size_t>::max();
    if (!NumBytes || !Granularity || NumBytes > Maximum - (Granularity - 1))
      return fail(EC, OutOfMemory, "JIT mapping extent overflow");
    auto Rounded = ((NumBytes + Granularity - 1) / Granularity) * Granularity;
    if (Rounded > Maximum - sizeof(Block))
      return fail(EC, OutOfMemory, "JIT mapping bookkeeping extent overflow");
    CompilerMemoryLease Charge;
    auto Result =
        Charge.reserve(State->Charge.callbacks(), Rounded + sizeof(Block));
    if (Result)
      return fail(EC, Result, "JIT mapped memory admission failed");
    auto Pending =
        std::unique_ptr<Block>(new (std::nothrow) Block(std::move(Charge)));
    if (!Pending)
      return fail(EC, OutOfMemory, "JIT mapping bookkeeping allocation failed");
    Pending->Memory =
        llvm::sys::Memory::allocateMappedMemory(Rounded, NearBlock, Flags, EC);
    if (EC || !Pending->Memory.base())
      return fail(EC, OutOfMemory, "JIT mapped memory allocation failed");
    assert(Pending->Memory.allocatedSize() == Rounded &&
           "Windows JIT mapping exceeded its admitted allocation extent");
    Pending->Next = Blocks;
    Blocks = Pending.release();
    return Blocks->Memory;
  }
  std::error_code protectMappedMemory(const llvm::sys::MemoryBlock &Memory,
                                      unsigned Flags) override {
    auto EC = llvm::sys::Memory::protectMappedMemory(Memory, Flags);
    if (EC)
      llvm::errs() << "FeMe WARP compiler: JIT protection failed: "
                   << EC.message() << "\n";
    return EC;
  }
  std::error_code releaseMappedMemory(llvm::sys::MemoryBlock &Memory) override {
    auto **Link = &Blocks;
    while (*Link && (*Link)->Memory.base() != Memory.base())
      Link = &(*Link)->Next;
    if (!*Link) {
      llvm::errs() << "FeMe WARP compiler: untracked JIT mapping release\n";
      return std::make_error_code(std::errc::invalid_argument);
    }
    if (auto EC = llvm::sys::Memory::releaseMappedMemory(Memory)) {
      llvm::errs() << "FeMe WARP compiler: JIT mapping release failed: "
                   << EC.message() << "\n";
      return EC;
    }
    auto *Retired = *Link;
    *Link = Retired->Next;
    CompilerMemoryLease Charge(std::move(Retired->Charge));
    delete Retired;
    return {};
  }
};

struct StageMemoryMapperOwner {
  CompilerMemoryLease Charge;
  StageMemoryMapper Mapper;
  StageMemoryMapperOwner(CompilerMemoryLease &&Charge,
                         llvm::IntrusiveRefCntPtr<StageAllocationState> State)
      : Charge(std::move(Charge)), Mapper(std::move(State)) {}
};

// Destroy the section manager and its mappings before their mapper and lease.
class StageMemoryManager final : private StageMemoryMapperOwner,
                                 public llvm::SectionMemoryManager {
public:
  StageMemoryManager(CompilerMemoryLease &&Charge,
                     llvm::IntrusiveRefCntPtr<StageAllocationState> State)
      : StageMemoryMapperOwner(std::move(Charge), std::move(State)),
        llvm::SectionMemoryManager(&Mapper) {}
};

std::int32_t
compileStage(feme::Context &Context, feme::Module Module,
             feme::ShaderStage Stage, void **Compiled,
             FeMeWarpCompiledShaderInfo *Info,
             feme::cpu::COFFMemoryManagerFactory CreateMemoryManager,
             feme::cpu::COFFObjectLoadedCallback NotifyLoaded,
             feme::cpu::COFFSymbolLookup LookupSymbol) {
  if ((Info->Memory && (CreateMemoryManager || NotifyLoaded || LookupSymbol)) ||
      ((NotifyLoaded || LookupSymbol) && !CreateMemoryManager)) {
    llvm::errs()
        << "FeMe WARP compiler: alternate linker cannot bypass admission\n";
    return InvalidArgument;
  }
  bool EmitUnwindTables = bool(CreateMemoryManager);
  llvm::ModuleAnalysisManager Analyses;
  feme::dxil::OpRaisingPass(/*ResidencyStatus=*/true)
      .run(Module.getLLVMModule(), Analyses);
  feme::dxil::MetadataRaisingPass().run(Module.getLLVMModule(), Analyses);
  // A DXIL library compiles one ray-tracing export, selected by ordinal.
  std::string LibraryExport;
  if (Stage == feme::ShaderStage::Library) {
    llvm::SmallVector<const llvm::Function *, 8> Exports;
    for (const auto &F : Module.getLLVMModule())
      if (auto S = feme::getShaderStage(F); S && feme::isRayTracingStage(*S))
        Exports.push_back(&F);
    if (Info->Phase >= Exports.size()) {
      llvm::errs() << "FeMe WARP shader compiler: invalid library export\n";
      return InvalidArgument;
    }
    const llvm::Function *Export = Exports[Info->Phase];
    LibraryExport = feme::getEntryPointName(*Export).str();
    if (LibraryExport.empty() ||
        LibraryExport.size() >= sizeof(Info->ExportName)) {
      llvm::errs() << "FeMe WARP shader compiler: invalid export name\n";
      return CompileFailure;
    }
    Stage = *feme::getShaderStage(*Export);
    Info->ExportCount = Exports.size();
    std::memset(Info->ExportName, 0, sizeof(Info->ExportName));
    std::memcpy(Info->ExportName, LibraryExport.data(), LibraryExport.size());
  }
  feme::dxil::ShaderBindingRequirements Bindings;
  bool HasBindings = feme::warp::stageHasBindings(Stage);
  if (!LibraryExport.empty()) {
    // The ordinal has selected the export.
  } else if (Info->Phase > 1 ||
             (Info->Phase && Stage != feme::ShaderStage::Hull)) {
    llvm::errs() << "FeMe WARP shader compiler: invalid stage phase\n";
    return InvalidArgument;
  }
  // A hull shader's control-point phase and patch-constant function compile
  // as separate entries; the patch-constant one writes the patch outputs.
  auto SelectsEntry = [&](const llvm::Function &F) {
    if (feme::getShaderStage(F) != Stage)
      return false;
    if (!LibraryExport.empty())
      return feme::getEntryPointName(F) == LibraryExport;
    if (Stage != feme::ShaderStage::Hull)
      return true;
    auto Sig = feme::dxil::getEntrySignature(F);
    bool PatchConstant =
        Sig && llvm::any_of(Sig->Elements, [](const feme::SignatureElement &E) {
          return E.Direction == feme::SignatureDirection::PatchOutput;
        });
    return PatchConstant == (Info->Phase == 1);
  };
  std::string EntryName;
  const llvm::Function *Entry = nullptr;
  for (const auto &F : Module.getLLVMModule())
    if (SelectsEntry(F)) {
      if (Entry) {
        llvm::errs() << "FeMe WARP shader compiler: ambiguous entry\n";
        return CompileFailure;
      }
      Entry = &F;
    }
  if (Entry && (Stage == feme::ShaderStage::Hull || !LibraryExport.empty()))
    EntryName = feme::getEntryPointName(*Entry).str();
  if (HasBindings) {
    if (!Entry) {
      llvm::errs() << "FeMe WARP shader compiler: missing entry\n";
      return CompileFailure;
    }
    auto Requirements = feme::dxil::getShaderBindingRequirements(*Entry);
    if (!Requirements)
      return report(Requirements.takeError());
    Bindings = std::move(*Requirements);
    // DXC encodes unsized arrays as zero; root coverage uses UINT32_MAX.
    for (auto &Binding : Bindings)
      if (!Binding.Count)
        Binding.Count = UINT32_MAX;
  }
  bool NativeImageHeap = false;
  for (const auto &F : Module.getLLVMModule())
    if (F.getIntrinsicID() == llvm::Intrinsic::dx_resource_handlefromheap)
      if (auto *Ty = llvm::dyn_cast<llvm::TargetExtType>(F.getReturnType()))
        if (Ty->getName() == "dx.Texture" || Ty->getName() == "dx.MSTexture" ||
            Ty->getName() == "dx.Sampler")
          NativeImageHeap |= !F.use_empty();
  feme::cpu::StageCompileOptions Options;
  Options.Stage = Stage;
  Options.EntryPoint = EntryName;
  Options.WaveSize = 4;
  Options.PromoteInferredRootConstants = false;
  bool RuntimeBindings = llvm::any_of(Bindings, [](const auto &Binding) {
    return !Binding.Count || Binding.Count == UINT32_MAX;
  });
  if (auto *Flag = llvm::mdconst::dyn_extract_or_null<llvm::ConstantInt>(
          Module.getLLVMModule().getModuleFlag("feme.cpu.unbounded_bindings"));
      Flag && !Flag->isZero() && !RuntimeBindings)
    return report(llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "native runtime opt-in requires an unbounded compute declaration"));
  if (RuntimeBindings &&
      !Module.getLLVMModule().getModuleFlag("feme.cpu.unbounded_bindings"))
    Module.getLLVMModule().addModuleFlag(llvm::Module::Warning,
                                         "feme.cpu.unbounded_bindings", 1);
  if (Stage == feme::ShaderStage::Compute)
    Module.getLLVMModule().addModuleFlag(llvm::Module::Warning,
                                         "feme.cpu.cooperative_execution", 1);
  constexpr auto Maximum = std::numeric_limits<std::uint64_t>::max();
  std::uint64_t Bytes = sizeof(SharedShader) + sizeof(feme::cpu::CompiledStage);
  auto AddBytes = [&](std::uint64_t Count, std::uint64_t ElementSize = 1) {
    if (Count > Maximum / ElementSize || Count * ElementSize > Maximum - Bytes)
      return false;
    Bytes += Count * ElementSize;
    return true;
  };
  if (!AddBytes(Bindings.capacity(), sizeof(Bindings[0]))) {
    llvm::errs() << "FeMe WARP compiler: binding capacity overflow\n";
    return OutOfMemory;
  }
  for (const auto &Binding : Bindings)
    if (!AddBytes(Binding.Function.capacity()) || !AddBytes(1)) {
      llvm::errs() << "FeMe WARP compiler: binding name capacity overflow\n";
      return OutOfMemory;
    }
  CompilerMemoryLease Charge, WrapperCharge, AllocationStateCharge;
  auto Admitted = Charge.reserve(Info->Memory, Bytes);
  if (!Admitted)
    Admitted = WrapperCharge.reserve(Info->Memory, sizeof(CompiledShader));
  if (!Admitted)
    Admitted = AllocationStateCharge.reserve(Info->Memory,
                                             sizeof(StageAllocationState));
  if (Admitted)
    return Admitted;
  llvm::IntrusiveRefCntPtr<SharedShader> Storage(
      new (std::nothrow) SharedShader(std::move(Charge), std::move(Bindings),
                                      HasBindings, NativeImageHeap));
  if (!Storage) {
    llvm::errs() << "FeMe WARP compiler: shared shader allocation failed\n";
    return OutOfMemory;
  }
  llvm::IntrusiveRefCntPtr<StageAllocationState> Allocations(new (
      std::nothrow) StageAllocationState(std::move(AllocationStateCharge)));
  if (!Allocations) {
    llvm::errs() << "FeMe WARP compiler: stage allocation state failed\n";
    return OutOfMemory;
  }
  if (Info->Memory)
    CreateMemoryManager = [Allocations](const llvm::MemoryBuffer &)
        -> std::unique_ptr<llvm::RTDyldMemoryManager> {
      CompilerMemoryLease Charge;
      auto Result = Charge.reserve(Allocations->Charge.callbacks(),
                                   sizeof(StageMemoryManager));
      if (Result) {
        llvm::errs() << "FeMe WARP compiler: JIT manager admission failed\n";
        Allocations->recordJITFailure(Result);
        return nullptr;
      }
      auto Manager = std::unique_ptr<StageMemoryManager>(new (
          std::nothrow) StageMemoryManager(std::move(Charge), Allocations));
      if (!Manager) {
        llvm::errs() << "FeMe WARP compiler: JIT manager allocation failed\n";
        Allocations->recordJITFailure(OutOfMemory);
      }
      return Manager;
    };
  std::optional<feme::graphics::GeometryState> Geometry;
  if (Stage == feme::ShaderStage::Geometry) {
    for (const auto &F : Module.getLLVMModule())
      if (feme::getShaderStage(F) == Stage)
        Geometry = feme::graphics::getGeometryState(F);
    if (!Geometry || !feme::warp::decodeGeometryState(
                         feme::warp::encodeGeometryState(*Geometry))) {
      llvm::errs() << "FeMe WARP shader compiler: unsupported geometry state\n";
      return CompileFailure;
    }
  }
  std::optional<std::array<std::uint32_t, 3>> MeshWords;
  if (Stage == feme::ShaderStage::Mesh ||
      Stage == feme::ShaderStage::Amplification) {
    bool Amplification = Stage == feme::ShaderStage::Amplification;
    std::optional<feme::warp::MeshStageState> State;
    if (Entry) {
      State.emplace();
      unsigned Threads = 1;
      llvm::SmallVector<llvm::StringRef, 3> Dims;
      Entry->getFnAttribute("hlsl.numthreads")
          .getValueAsString()
          .split(Dims, ',');
      for (llvm::StringRef Dim : Dims) {
        unsigned Value = 0;
        if (Dims.size() != 3 || Dim.getAsInteger(10, Value) || !Value ||
            Value > 128)
          Threads = 0;
        Threads *= Value;
      }
      State->Threads = Threads > 128 ? 0 : Threads;
      if (Entry->getFnAttribute(feme::dxil::getPayloadBytesAttrName())
              .getValueAsString()
              .getAsInteger(10, State->PayloadBytes))
        State->PayloadBytes = UINT32_MAX;
      if (!Amplification) {
        auto Mesh = feme::graphics::getMeshState(*Entry);
        if (Mesh)
          State->Mesh = *Mesh;
        else
          State.reset();
      }
    }
    if (State)
      MeshWords = feme::warp::encodeMeshStageState(*State, Amplification);
    if (!State || State->PayloadBytes > 16384 ||
        !feme::warp::decodeMeshStageState(*MeshWords, Amplification)) {
      llvm::errs() << "FeMe WARP shader compiler: unsupported mesh state\n";
      return CompileFailure;
    }
  }
  std::optional<std::array<std::uint32_t, 3>> TessellationWords;
  if (Stage == feme::ShaderStage::Hull || Stage == feme::ShaderStage::Domain) {
    bool Domain = Stage == feme::ShaderStage::Domain;
    std::optional<feme::graphics::TessellationState> State;
    if (Entry && Domain) {
      llvm::StringRef Name =
          Entry->getFnAttribute("feme.tessellation.domain").getValueAsString();
      State.emplace();
      if (Name == "isoline")
        State->Domain = feme::graphics::TessellatorDomain::Isoline;
      else if (Name == "triangle")
        State->Domain = feme::graphics::TessellatorDomain::Triangle;
      else if (Name == "quad")
        State->Domain = feme::graphics::TessellatorDomain::Quad;
      else
        State.reset();
    } else if (Entry) {
      State = feme::graphics::getTessellationState(*Entry);
    }
    if (State)
      TessellationWords = feme::warp::encodeTessellationState(*State, Domain);
    if (!TessellationWords ||
        !feme::warp::decodeTessellationState(*TessellationWords, Domain)) {
      llvm::errs()
          << "FeMe WARP shader compiler: unsupported tessellation state\n";
      return CompileFailure;
    }
  }
  auto Result = feme::cpu::CompiledStage::create(
      Context, std::move(Module), Options, std::move(CreateMemoryManager),
      EmitUnwindTables, std::move(NotifyLoaded), std::move(LookupSymbol));
  if (!Result) {
    auto Reported = report(Result.takeError());
    auto Failure = Allocations->JITFailure.load();
    return Failure ? Failure : Reported;
  }
  if (auto Failure = Allocations->JITFailure.load())
    return Failure;
  if (!(*Result)->EntryFn) {
    llvm::errs() << "FeMe WARP shader compiler: missing native entry point\n";
    return CompileFailure;
  }
  if (Geometry)
    (*Result)->GroupSize = feme::warp::encodeGeometryState(*Geometry);
  if (TessellationWords)
    (*Result)->GroupSize = *TessellationWords;
  if (MeshWords)
    (*Result)->GroupSize = *MeshWords;
  Bytes = 0;
  const auto &Native = **Result;
  const auto &Resources = Native.getResourceInfo();
  if (!AddBytes(Resources.EntryName.capacity()) || !AddBytes(1) ||
      !AddBytes(Resources.StaticHeapIndices.capacity(),
                sizeof(std::uint32_t)) ||
      !AddBytes(Resources.BoundRanges.capacity(),
                sizeof(feme::cpu::BoundResourceRange)) ||
      !AddBytes(Native.Signature.capacity()) ||
      (Native.ReferenceInvocationMutex &&
       !AddBytes(sizeof(*Native.ReferenceInvocationMutex)))) {
    llvm::errs() << "FeMe WARP compiler: native reflection capacity overflow\n";
    return OutOfMemory;
  }
  Admitted = Storage->ReflectionCharge.reserve(Info->Memory, Bytes);
  if (Admitted) {
    llvm::errs() << "FeMe WARP compiler: native reflection admission failed\n";
    return Admitted;
  }
  std::shared_ptr<feme::cpu::CompiledStage> Owned;
  Admitted = feme::warp::shareStage(std::move(*Result), Info->Memory, Owned);
  if (Admitted)
    return Admitted;
  Storage->Stage = std::move(Owned);
  return feme::warp::wrapShader(Storage.get(), std::move(WrapperCharge),
                                Compiled, Info);
}
} // namespace

std::int32_t
feme::warp::compileRawDXBC(const std::uint32_t *Tokens, std::uint32_t Count,
                           void **Compiled, FeMeWarpCompiledShaderInfo *Info,
                           cpu::COFFMemoryManagerFactory CreateMemoryManager,
                           cpu::COFFObjectLoadedCallback NotifyLoaded,
                           cpu::COFFSymbolLookup LookupSymbol) {
  if (Compiled)
    *Compiled = nullptr;
  if (!Tokens || !Compiled || !Info || Info->Size != sizeof(*Info) ||
      Info->BridgeVersion != FeMeWarpCompilerBridgeVersion || Count < 2 ||
      Count > 4 * 1024 * 1024 || Tokens[1] != Count) {
    llvm::errs() << "FeMe WARP shader compiler: invalid token buffer or ABI\n";
    return InvalidArgument;
  }
  auto Major = (Tokens[0] >> 4) & 0xf;
  if (Major != 4 && Major != 5) {
    llvm::errs() << "FeMe WARP shader compiler: expected legacy DXBC tokens\n";
    return InvalidArgument;
  }
  feme::ShaderStage Stage;
  switch (Tokens[0] >> 16) {
  case 0:
    Stage = feme::ShaderStage::Fragment;
    break;
  case 1:
    Stage = feme::ShaderStage::Vertex;
    break;
  case 2:
    Stage = feme::ShaderStage::Geometry;
    break;
  case 3:
    Stage = feme::ShaderStage::Hull;
    break;
  case 4:
    Stage = feme::ShaderStage::Domain;
    break;
  case 5:
    Stage = feme::ShaderStage::Compute;
    break;
  default:
    llvm::errs() << "FeMe WARP shader compiler: unsupported DXBC stage\n";
    return InvalidArgument;
  }
  feme::Context Context;
  Context.getMLIRContext().getOrLoadDialect<feme::dxsa::DXSADialect>();
  llvm::SourceMgr Source;
  Source.AddNewSourceBuffer(
      llvm::MemoryBuffer::getMemBuffer(
          llvm::StringRef(reinterpret_cast<const char *>(Tokens),
                          static_cast<std::size_t>(Count) * sizeof(*Tokens)),
          "WARP DDI shader", false),
      llvm::SMLoc());
  auto Parsed = feme::dxsa::deserialize(Source, &Context.getMLIRContext());
  if (!Parsed) {
    llvm::errs() << "FeMe WARP shader compiler: token deserialization failed\n";
    return CompileFailure;
  }
  feme::dxsa::DXSAToLLVMIRTranslator Translator;
  auto Module =
      Translator.translate(feme::Module::fromMLIR(std::move(Parsed)), Context);
  if (!Module)
    return report(Module.takeError());
  return compileStage(Context, std::move(*Module), Stage, Compiled, Info,
                      std::move(CreateMemoryManager), std::move(NotifyLoaded),
                      std::move(LookupSymbol));
}

// Links the definitions of the external functions that a DXIL library calls
// from the other libraries of its state object (DXR library linking). Only
// the needed functions and their callees are linked; the other libraries'
// entry points and metadata are not.
static std::int32_t linkLibraryFunctions(llvm::Module &Destination,
                                         llvm::ArrayRef<std::uint32_t> Others,
                                         const feme::DXILImporter &Importer,
                                         feme::Context &Context) {
  auto Unresolved = [&] {
    return llvm::any_of(Destination, [](const llvm::Function &F) {
      return F.isDeclaration() && !F.isIntrinsic() && !F.use_empty() &&
             !F.getName().starts_with("dx.");
    });
  };
  constexpr std::size_t BitcodeBase =
      offsetof(llvm::dxbc::ProgramHeader, Bitcode);
  while (!Others.empty() && Unresolved()) {
    llvm::dxbc::ProgramHeader Header;
    if (Others.size() < sizeof(Header) / sizeof(Others[0])) {
      llvm::errs() << "FeMe WARP DXIL compiler: invalid linked library\n";
      return InvalidArgument;
    }
    std::memcpy(&Header, Others.data(), sizeof(Header));
    std::size_t Bytes =
        static_cast<std::size_t>(Header.Size) * sizeof(Others[0]);
    if (Header.Size < 6 || Header.Size > Others.size() ||
        Header.ShaderKind != 6 || Header.getMajorVersion() != 6 ||
        Header.Unused || std::memcmp(Header.Bitcode.Magic, "DXIL", 4) ||
        Header.Bitcode.MajorVersion != 1 || Header.Bitcode.Unused ||
        Header.Bitcode.Offset < sizeof(Header.Bitcode) ||
        Header.Bitcode.Offset > Bytes - BitcodeBase || !Header.Bitcode.Size ||
        Header.Bitcode.Size > Bytes - BitcodeBase - Header.Bitcode.Offset) {
      llvm::errs() << "FeMe WARP DXIL compiler: invalid linked library\n";
      return InvalidArgument;
    }
    auto *Data = reinterpret_cast<const char *>(Others.data()) + BitcodeBase +
                 Header.Bitcode.Offset;
    auto Source = Importer.import(
        llvm::MemoryBufferRef(llvm::StringRef(Data, Header.Bitcode.Size),
                              "WARP DDI linked DXIL library"),
        {}, Context);
    if (!Source)
      return report(Source.takeError());
    auto Clone = llvm::CloneModule(Source->getLLVMModule());
    while (!Clone->named_metadata_empty())
      Clone->eraseNamedMetadata(&*Clone->named_metadata_begin());
    if (llvm::Linker::linkModules(Destination, std::move(Clone),
                                  llvm::Linker::LinkOnlyNeeded)) {
      llvm::errs() << "FeMe WARP DXIL compiler: library linking failed\n";
      return CompileFailure;
    }
    Others = Others.drop_front(Header.Size);
  }
  return 0;
}

std::int32_t feme::warp::compileDXILProgram(
    const std::uint32_t *Program, std::uint32_t Count, void **Compiled,
    FeMeWarpCompiledShaderInfo *Info,
    cpu::COFFMemoryManagerFactory CreateMemoryManager,
    cpu::COFFObjectLoadedCallback NotifyLoaded,
    cpu::COFFSymbolLookup LookupSymbol) {
  if (Compiled)
    *Compiled = nullptr;
  if (!Program || !Compiled || !Info || Info->Size != sizeof(*Info) ||
      Info->BridgeVersion != FeMeWarpCompilerBridgeVersion || Count < 6 ||
      Count > 4 * 1024 * 1024) {
    llvm::errs() << "FeMe WARP DXIL compiler: invalid program buffer or ABI\n";
    return InvalidArgument;
  }
  llvm::dxbc::ProgramHeader Header;
  std::memcpy(&Header, Program, sizeof(Header));
  constexpr std::size_t BitcodeBase =
      offsetof(llvm::dxbc::ProgramHeader, Bitcode);
  std::size_t Bytes =
      static_cast<std::size_t>(std::min(Header.Size, Count)) * sizeof(*Program);
  // Libraries (kind 6) carry ray-tracing exports, behind the experimental
  // ray-tracing gate.
  bool Library = Header.ShaderKind == 6;
  // A library may be followed by the other DXIL libraries of its state
  // object, which define the external functions that it calls.
  if ((Library ? Header.Size > Count || Header.Size < 6
               : Header.Size != Count) ||
      Header.getMajorVersion() != 6 ||
      (Header.ShaderKind > 6 && Header.ShaderKind != 13 &&
       Header.ShaderKind != 14) ||
      (Library && !FeMeWarpExperimentalRayTracing()) || Header.Unused ||
      std::memcmp(Header.Bitcode.Magic, "DXIL", 4) ||
      Header.Bitcode.MajorVersion != 1 || Header.Bitcode.Unused ||
      Header.Bitcode.Offset < sizeof(Header.Bitcode) ||
      Header.Bitcode.Offset > Bytes - BitcodeBase || !Header.Bitcode.Size ||
      Header.Bitcode.Size > Bytes - BitcodeBase - Header.Bitcode.Offset) {
    llvm::errs()
        << "FeMe WARP DXIL compiler: invalid supported-stage program header\n";
    return InvalidArgument;
  }
  auto *Data = reinterpret_cast<const char *>(Program) + BitcodeBase +
               Header.Bitcode.Offset;
  feme::Context Context;
  feme::DXILImporter Importer;
  auto Module = Importer.import(
      llvm::MemoryBufferRef(llvm::StringRef(Data, Header.Bitcode.Size),
                            "WARP DDI DXIL program"),
      {}, Context);
  if (!Module)
    return report(Module.takeError());
  if (Library && Header.Size < Count) {
    if (auto Result = linkLibraryFunctions(
            Module->getLLVMModule(),
            llvm::ArrayRef(Program + Header.Size, Count - Header.Size),
            Importer, Context))
      return Result;
  }
  auto *Model = Module->getLLVMModule().getNamedMetadata("dx.shaderModel");
  auto *Description =
      Model && Model->getNumOperands() == 1 ? Model->getOperand(0) : nullptr;
  auto *Kind = Description && Description->getNumOperands() == 3
                   ? llvm::dyn_cast<llvm::MDString>(Description->getOperand(0))
                   : nullptr;
  auto *Major = Kind ? llvm::mdconst::dyn_extract<llvm::ConstantInt>(
                           Description->getOperand(1))
                     : nullptr;
  auto *Minor = Kind ? llvm::mdconst::dyn_extract<llvm::ConstantInt>(
                           Description->getOperand(2))
                     : nullptr;
  constexpr llvm::StringLiteral KindNames[] = {"ps", "vs",  "gs", "hs", "ds",
                                               "cs", "lib", "ms", "as"};
  constexpr feme::ShaderStage KindStages[] = {
      feme::ShaderStage::Fragment,     feme::ShaderStage::Vertex,
      feme::ShaderStage::Geometry,     feme::ShaderStage::Hull,
      feme::ShaderStage::Domain,       feme::ShaderStage::Compute,
      feme::ShaderStage::Library,      feme::ShaderStage::Mesh,
      feme::ShaderStage::Amplification};
  unsigned KindIndex =
      Header.ShaderKind > 6 ? Header.ShaderKind - 6 : Header.ShaderKind;
  if (!Kind || Kind->getString() != KindNames[KindIndex] || !Major || !Minor ||
      !Major->getType()->isIntegerTy(32) ||
      !Minor->getType()->isIntegerTy(32) ||
      Major->getZExtValue() != Header.getMajorVersion() ||
      Minor->getZExtValue() != Header.getMinorVersion()) {
    llvm::errs()
        << "FeMe WARP DXIL compiler: program/metadata stage mismatch\n";
    return InvalidArgument;
  }
  // Inline ray queries compile under the experimental ray-tracing gate.
  // Pipeline ray-tracing operations only reach this path from non-library
  // stages, where they are invalid; refuse them before they reach the CPU
  // target so that pipeline creation fails cleanly.
  for (const llvm::Function &F : Module->getLLVMModule()) {
    llvm::StringRef Name = F.getName();
    if (!Name.consume_front("dx.op."))
      continue;
    constexpr llvm::StringLiteral Refused[] = {
        "traceRay", "reportHit", "callShader", "acceptHitAndEndSearch",
        "ignoreHit"};
    if (!FeMeWarpExperimentalRayTracing() &&
        (Name.starts_with("allocateRayQuery") ||
         Name.starts_with("rayQuery_"))) {
      llvm::errs() << "FeMe WARP DXIL compiler: unsupported operation '"
                   << F.getName() << "'\n";
      return Unsupported;
    }
    if (!Library && llvm::any_of(Refused, [&](llvm::StringRef Prefix) {
          return Name.starts_with(Prefix);
        })) {
      llvm::errs() << "FeMe WARP DXIL compiler: unsupported operation '"
                   << F.getName() << "'\n";
      return Unsupported;
    }
  }
  return compileStage(Context, std::move(*Module), KindStages[KindIndex],
                      Compiled, Info, std::move(CreateMemoryManager),
                      std::move(NotifyLoaded), std::move(LookupSymbol));
}

const feme::cpu::ExecutableStage &
feme::warp::getExecutableStage(void *Compiled) {
  return *static_cast<CompiledShader *>(Compiled)->Storage->Stage;
}

llvm::ArrayRef<feme::dxil::ShaderBindingRequirement>
feme::warp::getOriginalBindingRequirements(void *Compiled) {
  return static_cast<CompiledShader *>(Compiled)->Storage->Bindings;
}

bool feme::warp::usesNativeImageOrSamplerHeap(void *Compiled) {
  return static_cast<CompiledShader *>(Compiled)
      ->Storage->UsesNativeImageOrSamplerHeap;
}

std::int32_t FeMeWarpCompileRawDXBC(const std::uint32_t *Tokens,
                                    std::uint32_t Count, void **Compiled,
                                    FeMeWarpCompiledShaderInfo *Info) {
  return feme::warp::compileRawDXBC(Tokens, Count, Compiled, Info, {});
}

std::int32_t FeMeWarpCompileDXILProgram(const std::uint32_t *Program,
                                        std::uint32_t Count, void **Compiled,
                                        FeMeWarpCompiledShaderInfo *Info) {
  return feme::warp::compileDXILProgram(Program, Count, Compiled, Info, {});
}

std::int32_t FeMeWarpValidateComputeRootSignature(void *Shader,
                                                  const std::uint8_t *Root,
                                                  std::uint32_t RootSize) {
  if (!Shader || !Root || !RootSize) {
    llvm::errs() << "FeMe WARP root signature: invalid input\n";
    return InvalidArgument;
  }
  auto *Object = static_cast<CompiledShader *>(Shader)->Storage.get();
  if (Object->Stage->getStage() != feme::ShaderStage::Compute ||
      !Object->HasBindings) {
    llvm::errs() << "FeMe WARP root signature: missing compute requirements\n";
    return InvalidArgument;
  }
  auto Plan = feme::dxil::RootBindingPlan::read(
      {reinterpret_cast<const char *>(Root), RootSize});
  if (!Plan) {
    llvm::logAllUnhandledErrors(Plan.takeError(), llvm::errs(),
                                "FeMe WARP root signature: ");
    return InvalidArgument;
  }
  if (Object->ImportedBindings) {
    auto Requirements = Object->getBindings();
    auto View = Plan->getView();
    for (size_t I = 0; I < Requirements.Count; ++I)
      if (auto Failure = View.checkShaderBinding(
              Requirements.Get(Requirements.Context, I).Root,
              llvm::dxbc::ShaderVisibility::All)) {
        llvm::errs() << "FeMe WARP root signature: imported binding failure="
                     << static_cast<unsigned>(Failure.Kind)
                     << " requirement=" << I << "\n";
        return InvalidArgument;
      }
    return 0;
  }
  if (auto Error = Plan->checkShaderBindings(
          Object->Bindings, llvm::dxbc::ShaderVisibility::All)) {
    llvm::logAllUnhandledErrors(std::move(Error), llvm::errs(),
                                "FeMe WARP root signature: ");
    return InvalidArgument;
  }
  return 0;
}

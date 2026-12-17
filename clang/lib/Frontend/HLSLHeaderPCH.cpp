//===- HLSLHeaderPCH.cpp - Cached HLSL default header ---------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "clang/AST/ASTContext.h"
#include "clang/Basic/DiagnosticFrontend.h"
#include "clang/Basic/FileManager.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendActions.h"
#include "clang/Frontend/MultiplexConsumer.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "clang/Serialization/ASTReader.h"
#include "clang/Serialization/ASTWriter.h"
#include "clang/Serialization/ModuleCache.h"
#include "llvm/Support/AdvisoryLock.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/HashBuilder.h"
#include "llvm/Support/MD5.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/TimeProfiler.h"
#include "llvm/Support/VirtualFileSystem.h"

using namespace clang;

namespace {
class HLSLHeaderPCHAction : public GeneratePCHAction {
  SmallVectorImpl<char> &Output;

  std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &CI,
                                                 StringRef InFile) override {
    auto Buffer = std::make_shared<PCHBuffer>();
    const auto &Opts = CI.getFrontendOpts();
    std::vector<std::unique_ptr<ASTConsumer>> Consumers;
    Consumers.push_back(std::make_unique<PCHGenerator>(
        CI.getPreprocessor(), CI.getModuleCache(), Opts.OutputFile, "", Buffer,
        CI.getCodeGenOpts(), Opts.ModuleFileExtensions,
        /*AllowASTWithErrors=*/false, Opts.IncludeTimestamps));
    Consumers.push_back(CI.getPCHContainerWriter().CreatePCHContainerGenerator(
        CI, std::string(InFile), Opts.OutputFile,
        std::make_unique<llvm::raw_svector_ostream>(Output), Buffer));
    return std::make_unique<MultiplexConsumer>(std::move(Consumers));
  }

public:
  explicit HLSLHeaderPCHAction(SmallVectorImpl<char> &Output)
      : Output(Output) {}
};
} // namespace

bool CompilerInstance::prepareHLSLDefaultHeaderPCH() {
  const auto &Opts = getFrontendOpts();
  const auto &PPOpts = getPreprocessorOpts();
  if (Opts.HLSLPCHCachePath.empty() || !getLangOpts().HLSL ||
      !getLangOpts().IncludeDefaultHeader || getLangOpts().Modules ||
      Opts.ProgramAction == frontend::GeneratePCH ||
      !PPOpts.ImplicitPCHInclude.empty() || !PPOpts.ChainedIncludes.empty() ||
      PPOpts.PrecompiledPreambleBytes.first != 0)
    return true;

  auto Invocation = std::make_shared<CompilerInvocation>(getInvocation());
  auto &HeaderOpts = Invocation->getHeaderSearchOpts();
  HeaderOpts.ModulesStrictContextHash = true;
  HeaderOpts.ModulesIgnoreMacros.clear();
  HeaderOpts.ModulesIgnoreSearchPaths.clear();

  auto CWD = getVirtualFileSystem().getCurrentWorkingDirectory();
  if (!CWD) {
    getDiagnostics().Report(diag::err_fe_unable_to_open_output)
        << Opts.HLSLPCHCachePath << CWD.getError().message();
    return false;
  }
  llvm::HashBuilder<llvm::MD5, llvm::endianness::native> Hash;
  Hash.add(Invocation->computeContextHash(), *CWD);
  Hash.addRange(PPOpts.MacroIncludes);
  llvm::MD5::MD5Result Digest;
  Hash.getHasher().final(Digest);
  SmallString<32> Key;
  llvm::MD5::stringifyResult(Digest, Key);
  SmallString<256> Path(Opts.HLSLPCHCachePath);
  getFileManager().makeAbsolutePath(Path);
  llvm::sys::path::append(Path, "hlsl-" + Key + ".pch");

  auto Input = llvm::MemoryBuffer::getMemBuffer("", "<hlsl builtins>");
  auto &FEOpts = Invocation->getFrontendOpts();
  FEOpts.HLSLPCHCachePath.clear();
  FEOpts.ProgramAction = frontend::GeneratePCH;
  FEOpts.Inputs = {
      FrontendInputFile(Input->getMemBufferRef(), InputKind(Language::HLSL))};
  FEOpts.OutputFile = std::string(Path);
  auto &PCHPPOpts = Invocation->getPreprocessorOpts();
  PCHPPOpts.Includes = {"hlsl.h"};
  PCHPPOpts.RetainRemappedFileBuffers = true;
  Invocation->getDependencyOutputOpts() = DependencyOutputOptions();

  auto CreateInstance = [&]() -> std::unique_ptr<CompilerInstance> {
    auto Other = std::make_unique<CompilerInstance>(
        std::make_shared<CompilerInvocation>(*Invocation),
        getPCHContainerOperations());
    Other->setVirtualFileSystem(getVirtualFileSystemPtr());
    Other->createDiagnostics(
        new ForwardingDiagnosticConsumer(getDiagnosticClient()));
    if (!Other->createTarget())
      return nullptr;
    return Other;
  };

  auto Validate = [&]() {
    llvm::TimeTraceScope TimeScope("ValidateHLSLHeaderPCH", Path);
    auto Other = CreateInstance();
    if (!Other)
      return ASTReader::Failure;
    Other->createFileManager();
    Other->createSourceManager();
    Other->getHeaderSearchOpts().ModulesValidateSystemHeaders = true;
    Other->createPreprocessor(TU_Prefix);
    Other->createASTContext();
    Other->createASTReader();
    Other->getASTContext().setExternalSource(Other->getASTReader());
    return Other->getASTReader()->ReadAST(
        ModuleFileName::makeExplicit(Path), serialization::MK_PCH,
        SourceLocation(),
        ASTReader::ARR_Missing | ASTReader::ARR_OutOfDate |
            ASTReader::ARR_ConfigurationMismatch |
            ASTReader::ARR_VersionMismatch);
  };
  auto IsUsable = [&]() -> std::optional<bool> {
    switch (Validate()) {
    case ASTReader::Success:
      return true;
    case ASTReader::Missing:
    case ASTReader::OutOfDate:
    case ASTReader::ConfigurationMismatch:
    case ASTReader::VersionMismatch:
      return false;
    case ASTReader::Failure:
    case ASTReader::HadErrors:
      return std::nullopt;
    }
    llvm_unreachable("unknown AST read result");
  };

  std::optional<bool> Usable = IsUsable();
  if (!Usable)
    return false;
  if (*Usable) {
    getPreprocessorOpts().ImplicitPCHInclude = std::string(Path);
    return true;
  }

  if (std::error_code EC = llvm::sys::fs::create_directories(
          llvm::sys::path::parent_path(Path))) {
    getDiagnostics().Report(diag::err_fe_unable_to_open_output)
        << Path << EC.message();
    return false;
  }
  while (true) {
    auto Lock = getModuleCache().getLock(Path);
    auto Owned = Lock->tryLock();
    if (!Owned) {
      getDiagnostics().Report(diag::err_fe_unable_to_open_output)
          << Path << llvm::toString(Owned.takeError());
      return false;
    }
    if (*Owned) {
      Usable = IsUsable();
      if (!Usable)
        return false;
      if (!*Usable) {
        llvm::TimeTraceScope TimeScope("BuildHLSLHeaderPCH", Path);
        auto Other = CreateInstance();
        if (!Other)
          return false;
        SmallString<0> Output;
        HLSLHeaderPCHAction Action(Output);
        if (!Other->ExecuteAction(Action))
          return false;
        off_t Size;
        time_t ModTime;
        auto Written = getModuleCache().write(
            Path, llvm::MemoryBuffer::getMemBufferCopy(Output, Path), Size,
            ModTime);
        if (!Written) {
          getDiagnostics().Report(diag::err_fe_unable_to_open_output)
              << Path << Written.getError().message();
          return false;
        }
      }
      getPreprocessorOpts().ImplicitPCHInclude = std::string(Path);
      return true;
    }
    switch (Lock->waitForUnlockFor(
        std::chrono::seconds(Opts.ImplicitModulesLockTimeoutSeconds))) {
    case llvm::WaitForUnlockResult::Success:
    case llvm::WaitForUnlockResult::OwnerDied:
      break;
    case llvm::WaitForUnlockResult::Timeout:
      getDiagnostics().Report(diag::err_fe_unable_to_open_output)
          << Path << "timed out waiting for the HLSL PCH cache lock";
      return false;
    }
  }
}

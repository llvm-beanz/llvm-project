//===--- RTDyldObjectLinkingLayerTest.cpp - RTDyld linking layer tests ---===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/ExecutionEngine/Orc/RTDyldObjectLinkingLayer.h"
#include "OrcTestCommon.h"
#include "llvm/ExecutionEngine/ExecutionEngine.h"
#include "llvm/ExecutionEngine/Orc/CompileUtils.h"
#include "llvm/ExecutionEngine/Orc/IRCompileLayer.h"
#include "llvm/ExecutionEngine/RuntimeDyld.h"
#include "llvm/ExecutionEngine/SectionMemoryManager.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/ObjectYAML/yaml2obj.h"
#include "llvm/Testing/Support/Error.h"
#include "gtest/gtest.h"
#include <string>

using namespace llvm;
using namespace llvm::orc;

namespace {

static std::unique_ptr<object::ObjectFile>
createAllocationTestObject(SmallVectorImpl<char> &Storage, StringRef Body) {
  std::string Yaml = (Twine(R"(--- !ELF
FileHeader:
  Class: ELFCLASS64
  Data: ELFDATA2LSB
  Type: ET_REL
  Machine: EM_X86_64
)") + Body)
                         .str();
  return yaml::yaml2ObjectFile(
      Storage, Yaml, [](const Twine &Error) { ADD_FAILURE() << Error.str(); });
}

static void testAllocationFailure(StringRef Body, StringRef Message) {
  class RejectingMemoryManager : public SectionMemoryManager {
  public:
    uint8_t *allocateCodeSection(uintptr_t, unsigned, unsigned,
                                 StringRef) override {
      return nullptr;
    }
    uint8_t *allocateDataSection(uintptr_t, unsigned, unsigned, StringRef,
                                 bool) override {
      return nullptr;
    }
  } MemMgr;

  SmallVector<char, 0> Storage;
  auto Obj = createAllocationTestObject(Storage, Body);
  ASSERT_TRUE(Obj);
  RuntimeDyld Dyld(MemMgr, MemMgr);
  Dyld.loadObject(*Obj);
  ASSERT_TRUE(Dyld.hasError());
  EXPECT_EQ(Dyld.getErrorString().trim(), Message);

  SectionMemoryManager RecoveryMemMgr;
  RuntimeDyld Recovery(RecoveryMemMgr, RecoveryMemMgr);
  Recovery.loadObject(*Obj);
  EXPECT_FALSE(Recovery.hasError()) << Recovery.getErrorString().str();
  EXPECT_NE(Recovery.getSymbolLocalAddress("foo"), nullptr);
}

TEST(RTDyldObjectLinkingLayerTest, ReportsCodeAllocationFailure) {
  testAllocationFailure(R"(
Sections:
  - Name: .text
    Type: SHT_PROGBITS
    Flags: [SHF_ALLOC, SHF_EXECINSTR]
    Content: '00'
Symbols:
  - Name: foo
    Type: STT_FUNC
    Binding: STB_GLOBAL
    Section: .text
)",
                        "Unable to allocate section memory!");
}

TEST(RTDyldObjectLinkingLayerTest, ReportsDataAllocationFailure) {
  testAllocationFailure(R"(
Sections:
  - Name: .data
    Type: SHT_PROGBITS
    Flags: [SHF_ALLOC, SHF_WRITE]
    Content: '00'
Symbols:
  - Name: foo
    Type: STT_OBJECT
    Binding: STB_GLOBAL
    Section: .data
)",
                        "Unable to allocate section memory!");
}

TEST(RTDyldObjectLinkingLayerTest, ReportsCommonAllocationFailure) {
  testAllocationFailure(R"(
Symbols:
  - Name: foo
    Type: STT_OBJECT
    Binding: STB_GLOBAL
    Index: SHN_COMMON
    Value: 8
    Size: 8
)",
                        "Unable to allocate memory for common symbols!");
}

TEST(RTDyldObjectLinkingLayerTest, SectionContentStaysWithinAllocation) {
  class TrackingMemoryManager : public SectionMemoryManager {
  public:
    SmallVector<std::pair<unsigned, uintptr_t>, 2> Allocations;

    uint8_t *allocateCodeSection(uintptr_t Size, unsigned Alignment,
                                 unsigned SectionID, StringRef Name) override {
      Allocations.emplace_back(SectionID, Size);
      return SectionMemoryManager::allocateCodeSection(Size, Alignment,
                                                       SectionID, Name);
    }

    uint8_t *allocateDataSection(uintptr_t Size, unsigned Alignment,
                                 unsigned SectionID, StringRef Name,
                                 bool ReadOnly) override {
      Allocations.emplace_back(SectionID, Size);
      return SectionMemoryManager::allocateDataSection(
          Size, Alignment, SectionID, Name, ReadOnly);
    }
  } MemMgr;
  SmallVector<char, 0> Storage;
  auto Obj = yaml::yaml2ObjectFile(
      Storage, R"(--- !COFF
header:
  Machine: IMAGE_FILE_MACHINE_ARM64
sections:
  - Name: .text
    Characteristics: [IMAGE_SCN_CNT_CODE, IMAGE_SCN_MEM_EXECUTE, IMAGE_SCN_MEM_READ]
    SectionData: 'C0035FD6'
  - Name: .rdata
    Characteristics: [IMAGE_SCN_CNT_INITIALIZED_DATA, IMAGE_SCN_MEM_READ]
    SectionData: '0102030405060708'
symbols:
  - Name: foo
    Value: 0
    SectionNumber: 1
    SimpleType: IMAGE_SYM_TYPE_NULL
    ComplexType: IMAGE_SYM_DTYPE_FUNCTION
    StorageClass: IMAGE_SYM_CLASS_EXTERNAL
  - Name: bar
    Value: 0
    SectionNumber: 2
    SimpleType: IMAGE_SYM_TYPE_NULL
    ComplexType: IMAGE_SYM_DTYPE_NULL
    StorageClass: IMAGE_SYM_CLASS_EXTERNAL
)",
      [](const Twine &Error) { ADD_FAILURE() << Error.str(); });
  ASSERT_TRUE(Obj);
  RuntimeDyld Dyld(MemMgr, MemMgr);
  Dyld.loadObject(*Obj);
  ASSERT_FALSE(Dyld.hasError()) << Dyld.getErrorString().str();
  ASSERT_EQ(MemMgr.Allocations.size(), 2U);
  for (auto [ID, Size] : MemMgr.Allocations) {
    auto Content = Dyld.getSectionContent(ID);
    EXPECT_FALSE(Content.empty());
    EXPECT_LE(Content.size(), Size);
  }
}

TEST(RTDyldObjectLinkingLayerTest, UnallocatedSectionContentIsEmpty) {
  SectionMemoryManager MemMgr;
  SmallVector<char, 0> Storage;
  auto Obj = createAllocationTestObject(Storage, R"(
Sections:
  - Name: .debug_info
    Type: SHT_PROGBITS
    Content: '01020304'
Symbols:
  - Name: foo
    Type: STT_OBJECT
    Binding: STB_GLOBAL
    Section: .debug_info
)");
  ASSERT_TRUE(Obj);
  RuntimeDyld Dyld(MemMgr, MemMgr);
  Dyld.loadObject(*Obj);
  ASSERT_FALSE(Dyld.hasError()) << Dyld.getErrorString().str();
  auto ID = Dyld.getSymbolSectionID("foo");
  ASSERT_NE(ID, ~0U);
  EXPECT_EQ(Dyld.getSectionLoadAddress(ID), 0U);
  EXPECT_TRUE(Dyld.getSectionContent(ID).empty());
}

TEST(RTDyldObjectLinkingLayerTest, ReportsMemoryManagerCreationFailure) {
  SmallVector<char, 0> Storage;
  auto Obj = createAllocationTestObject(Storage, R"(
Symbols:
  - Name: foo
    Type: STT_OBJECT
    Binding: STB_GLOBAL
    Index: SHN_COMMON
    Value: 8
    Size: 8
)");
  ASSERT_TRUE(Obj);
  std::string ReportedError;
  ExecutionSession ES(std::make_unique<UnsupportedExecutorProcessControl>());
  ES.setErrorReporter(
      [&](Error Err) { ReportedError = toString(std::move(Err)); });
  auto &JD = ES.createBareJITDylib("main");
  RTDyldObjectLinkingLayer ObjLayer(
      ES,
      [](const MemoryBuffer &) -> std::unique_ptr<RuntimeDyld::MemoryManager> {
        return nullptr;
      });
  ASSERT_THAT_ERROR(
      ObjLayer.add(JD, MemoryBuffer::getMemBufferCopy(Obj->getData())),
      Succeeded());
  EXPECT_THAT_EXPECTED(ES.lookup({&JD}, ES.intern("foo")), Failed());
  EXPECT_EQ(ReportedError, "Unable to create RuntimeDyld memory manager");
  EXPECT_THAT_ERROR(ES.endSession(), Succeeded());
}

// Returns whether a non-alloc section was passed to the memory manager.
static bool testSetProcessAllSections(std::unique_ptr<MemoryBuffer> Obj,
                                      bool ProcessAllSections) {
  class MemoryManagerWrapper : public SectionMemoryManager {
  public:
    MemoryManagerWrapper(bool &NonAllocSeen) : NonAllocSeen(NonAllocSeen) {}
    uint8_t *allocateDataSection(uintptr_t Size, unsigned Alignment,
                                 unsigned SectionID, StringRef SectionName,
                                 bool IsReadOnly) override {
      // We check for ".note.GNU-stack" here because it is currently the only
      // non-alloc section seen in the module. If this changes in future any
      // other non-alloc section would do here.
      if (SectionName == ".note.GNU-stack")
        NonAllocSeen = true;
      return SectionMemoryManager::allocateDataSection(
          Size, Alignment, SectionID, SectionName, IsReadOnly);
    }

  private:
    bool &NonAllocSeen;
  };

  bool NonAllocSectionSeen = false;

  ExecutionSession ES(std::make_unique<UnsupportedExecutorProcessControl>());
  auto &JD = ES.createBareJITDylib("main");
  auto Foo = ES.intern("foo");

  RTDyldObjectLinkingLayer ObjLayer(
      ES, [&NonAllocSectionSeen](const MemoryBuffer &) {
        return std::make_unique<MemoryManagerWrapper>(NonAllocSectionSeen);
      });

  auto OnResolveDoNothing = [](Expected<SymbolMap> R) {
    cantFail(std::move(R));
  };

  ObjLayer.setProcessAllSections(ProcessAllSections);
  cantFail(ObjLayer.add(JD, std::move(Obj)));
  ES.lookup(LookupKind::Static, makeJITDylibSearchOrder(&JD),
            SymbolLookupSet(Foo), SymbolState::Resolved, OnResolveDoNothing,
            NoDependenciesToRegister);

  if (auto Err = ES.endSession())
    ES.reportError(std::move(Err));

  return NonAllocSectionSeen;
}

TEST(RTDyldObjectLinkingLayerTest, TestSetProcessAllSections) {
  LLVMContext Context;
  auto M = std::make_unique<Module>("", Context);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));

  // These values are only here to ensure that the module is non-empty.
  // They are no longer relevant to the test.
  Constant *StrConstant = ConstantDataArray::getString(Context, "forty-two");
  auto *GV =
      new GlobalVariable(*M, StrConstant->getType(), true,
                         GlobalValue::ExternalLinkage, StrConstant, "foo");
  GV->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
  GV->setAlignment(Align(1));

  // Initialize the native target in case this is the first unit test
  // to try to build a TM.
  OrcNativeTarget::initialize();
  std::unique_ptr<TargetMachine> TM(EngineBuilder().selectTarget(
      M->getTargetTriple(), "", "", SmallVector<std::string, 1>()));
  if (!TM)
    GTEST_SKIP();

  auto Obj = cantFail(SimpleCompiler(*TM)(*M));

  EXPECT_FALSE(testSetProcessAllSections(
      MemoryBuffer::getMemBufferCopy(Obj->getBuffer()), false))
      << "Non-alloc section seen despite ProcessAllSections being false";
  EXPECT_TRUE(testSetProcessAllSections(std::move(Obj), true))
      << "Expected to see non-alloc section when ProcessAllSections is true";
}

TEST(RTDyldObjectLinkingLayerTest, TestOverrideObjectFlags) {

  OrcNativeTarget::initialize();

  std::unique_ptr<TargetMachine> TM(
      EngineBuilder().selectTarget(Triple("x86_64-unknown-linux-gnu"), "", "",
                                   SmallVector<std::string, 1>()));

  if (!TM)
    GTEST_SKIP();

  // Our compiler is going to modify symbol visibility settings without telling
  // ORC. This will test our ability to override the flags later.
  class FunkySimpleCompiler : public SimpleCompiler {
  public:
    FunkySimpleCompiler(TargetMachine &TM) : SimpleCompiler(TM) {}

    Expected<CompileResult> operator()(Module &M) override {
      auto *Foo = M.getFunction("foo");
      assert(Foo && "Expected function Foo not found");
      Foo->setVisibility(GlobalValue::HiddenVisibility);
      return SimpleCompiler::operator()(M);
    }
  };

  // Create a module with two void() functions: foo and bar.
  ThreadSafeModule M;
  {
    auto Ctx = std::make_unique<LLVMContext>();
    ModuleBuilder MB(*Ctx, TM->getTargetTriple().str(), "dummy");
    MB.getModule()->setDataLayout(TM->getTargetTriple().computeDataLayout());

    Function *FooImpl = MB.createFunctionDecl(
        FunctionType::get(Type::getVoidTy(*Ctx), {}, false), "foo");
    BasicBlock *FooEntry = BasicBlock::Create(*Ctx, "entry", FooImpl);
    IRBuilder<> B1(FooEntry);
    B1.CreateRetVoid();

    Function *BarImpl = MB.createFunctionDecl(
        FunctionType::get(Type::getVoidTy(*Ctx), {}, false), "bar");
    BasicBlock *BarEntry = BasicBlock::Create(*Ctx, "entry", BarImpl);
    IRBuilder<> B2(BarEntry);
    B2.CreateRetVoid();

    M = ThreadSafeModule(MB.takeModule(), std::move(Ctx));
  }

  // Create a simple stack and set the override flags option.
  ExecutionSession ES{std::make_unique<UnsupportedExecutorProcessControl>()};
  auto &JD = ES.createBareJITDylib("main");
  auto Foo = ES.intern("foo");
  RTDyldObjectLinkingLayer ObjLayer(ES, [](const MemoryBuffer &) {
    return std::make_unique<SectionMemoryManager>();
  });
  IRCompileLayer CompileLayer(ES, ObjLayer,
                              std::make_unique<FunkySimpleCompiler>(*TM));

  ObjLayer.setOverrideObjectFlagsWithResponsibilityFlags(true);

  cantFail(CompileLayer.add(JD, std::move(M)));
  ES.lookup(
      LookupKind::Static, makeJITDylibSearchOrder(&JD), SymbolLookupSet(Foo),
      SymbolState::Resolved,
      [](Expected<SymbolMap> R) { cantFail(std::move(R)); },
      NoDependenciesToRegister);

  if (auto Err = ES.endSession())
    ES.reportError(std::move(Err));
}

TEST(RTDyldObjectLinkingLayerTest, TestAutoClaimResponsibilityForSymbols) {

  OrcNativeTarget::initialize();

  std::unique_ptr<TargetMachine> TM(
      EngineBuilder().selectTarget(Triple("x86_64-unknown-linux-gnu"), "", "",
                                   SmallVector<std::string, 1>()));

  if (!TM)
    GTEST_SKIP();

  // Our compiler is going to add a new symbol without telling ORC.
  // This will test our ability to auto-claim responsibility later.
  class FunkySimpleCompiler : public SimpleCompiler {
  public:
    FunkySimpleCompiler(TargetMachine &TM) : SimpleCompiler(TM) {}

    Expected<CompileResult> operator()(Module &M) override {
      Function *BarImpl = Function::Create(
          FunctionType::get(Type::getVoidTy(M.getContext()), {}, false),
          GlobalValue::ExternalLinkage, "bar", &M);
      BasicBlock *BarEntry =
          BasicBlock::Create(M.getContext(), "entry", BarImpl);
      IRBuilder<> B(BarEntry);
      B.CreateRetVoid();

      return SimpleCompiler::operator()(M);
    }
  };

  // Create a module with two void() functions: foo and bar.
  ThreadSafeModule M;
  {
    auto Ctx = std::make_unique<LLVMContext>();
    ModuleBuilder MB(*Ctx, TM->getTargetTriple().str(), "dummy");
    MB.getModule()->setDataLayout(TM->getTargetTriple().computeDataLayout());

    Function *FooImpl = MB.createFunctionDecl(
        FunctionType::get(Type::getVoidTy(*Ctx), {}, false), "foo");
    BasicBlock *FooEntry = BasicBlock::Create(*Ctx, "entry", FooImpl);
    IRBuilder<> B(FooEntry);
    B.CreateRetVoid();

    M = ThreadSafeModule(MB.takeModule(), std::move(Ctx));
  }

  // Create a simple stack and set the override flags option.
  ExecutionSession ES{std::make_unique<UnsupportedExecutorProcessControl>()};
  auto &JD = ES.createBareJITDylib("main");
  auto Foo = ES.intern("foo");
  RTDyldObjectLinkingLayer ObjLayer(ES, [](const MemoryBuffer &) {
    return std::make_unique<SectionMemoryManager>();
  });
  IRCompileLayer CompileLayer(ES, ObjLayer,
                              std::make_unique<FunkySimpleCompiler>(*TM));

  ObjLayer.setAutoClaimResponsibilityForObjectSymbols(true);

  cantFail(CompileLayer.add(JD, std::move(M)));
  ES.lookup(
      LookupKind::Static, makeJITDylibSearchOrder(&JD), SymbolLookupSet(Foo),
      SymbolState::Resolved,
      [](Expected<SymbolMap> R) { cantFail(std::move(R)); },
      NoDependenciesToRegister);

  if (auto Err = ES.endSession())
    ES.reportError(std::move(Err));
}

TEST(RTDyldObjectLinkingLayerTest, TestMemoryBufferNamePropagation) {
  OrcNativeTarget::initialize();

  std::unique_ptr<TargetMachine> TM(
      EngineBuilder().selectTarget(Triple("x86_64-unknown-linux-gnu"), "", "",
                                   SmallVector<std::string, 1>()));

  if (!TM)
    GTEST_SKIP();

  // Create a module with two void() functions: foo and bar.
  ThreadSafeModule M;
  {
    auto Ctx = std::make_unique<LLVMContext>();
    ModuleBuilder MB(*Ctx, TM->getTargetTriple().str(), "dummy");
    MB.getModule()->setDataLayout(TM->getTargetTriple().computeDataLayout());

    Function *FooImpl = MB.createFunctionDecl(
        FunctionType::get(Type::getVoidTy(*Ctx), {}, false), "foo");
    BasicBlock *FooEntry = BasicBlock::Create(*Ctx, "entry", FooImpl);
    IRBuilder<> B1(FooEntry);
    B1.CreateRetVoid();

    M = ThreadSafeModule(MB.takeModule(), std::move(Ctx));
  }

  ExecutionSession ES{std::make_unique<UnsupportedExecutorProcessControl>()};
  auto &JD = ES.createBareJITDylib("main");
  auto Foo = ES.intern("foo");
  std::string ObjectIdentifer;

  RTDyldObjectLinkingLayer ObjLayer(
      ES, [&ObjectIdentifer](const MemoryBuffer &Obj) {
        // Capture the name of the object so that we can confirm that it
        // contains the module name.
        ObjectIdentifer = Obj.getBufferIdentifier().str();
        return std::make_unique<SectionMemoryManager>();
      });
  IRCompileLayer CompileLayer(ES, ObjLayer,
                              std::make_unique<SimpleCompiler>(*TM));

  // Capture the module name before we move the module.
  std::string ModuleName = M.getModuleUnlocked()->getName().str();

  cantFail(CompileLayer.add(JD, std::move(M)));
  ES.lookup(
      LookupKind::Static, makeJITDylibSearchOrder(&JD), SymbolLookupSet(Foo),
      SymbolState::Resolved,
      [](Expected<SymbolMap> R) { cantFail(std::move(R)); },
      NoDependenciesToRegister);

  if (auto Err = ES.endSession())
    ES.reportError(std::move(Err));

  EXPECT_TRUE(ObjectIdentifer.find(ModuleName) != std::string::npos);
}

} // end anonymous namespace

; RUN: split-file %s %t
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 -S %t/shader.ll -o %t/w4.ll
; RUN: clang -O0 -std=c++17 -I %S/../../../../include %t/w4.ll %t/main.cpp -o %t/w4
; RUN: %t/w4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 -S %t/shader.ll -o %t/w8.ll
; RUN: clang -O0 -std=c++17 -I %S/../../../../include %t/w8.ll %t/main.cpp -o %t/w8
; RUN: %t/w8 | FileCheck %s
; RUN: sed -e 's/icmp ne i32 %flag/icmp eq i32 %flag/' -e 's/label %check, label %resource.exit/label %resource.exit, label %check/' %t/shader.ll > %t/inverted.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 -S %t/inverted.ll -o %t/inverted4.ll
; RUN: clang -O0 -std=c++17 -I %S/../../../../include %t/inverted4.ll %t/main.cpp -o %t/inverted4
; RUN: %t/inverted4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 -S %t/inverted.ll -o %t/inverted8.ll
; RUN: clang -O0 -std=c++17 -I %S/../../../../include %t/inverted8.ll %t/main.cpp -o %t/inverted8
; RUN: %t/inverted8 | FileCheck %s

; A uniform resource exit precedes a divergent exit. Once some lanes have
; exited, their masked reads must not turn the prefix into divergent control.
; Check both exit reasons, carried values, and inactive lanes of partial waves.
; A later loop also consumes the captured exit reason.
; CHECK: uniform-prefix-exit-pass

;--- shader.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %offset32 = mul i32 %id, 4
  %offset = zext i32 %offset32 to i64
  br label %header
header:
  %i = phi i32 [0, %entry], [%next, %latch]
  br label %prefix
prefix:
  %read.offset32 = mul i32 %i, 4
  %read.offset = zext i32 %read.offset32 to i64
  %flag = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 0,
      i64 %read.offset, i1 true)
  %keep = icmp ne i32 %flag, 0
  br i1 %keep, label %check, label %resource.exit
resource.exit:
  br label %Flow
check:
  %stop = icmp uge i32 %i, %id
  br label %Flow
Flow:
  %exit = phi i1 [true, %resource.exit], [%stop, %check]
  %reason = phi i32 [2, %resource.exit], [3, %check]
  br i1 %exit, label %loop.exit.guard, label %latch
latch:
  %next = add i32 %i, 1
  br label %header
loop.exit.guard:
  br label %second.header
second.header:
  %j = phi i32 [0, %loop.exit.guard], [%next.j, %second.back]
  %more.j = icmp ult i32 %j, 3
  br i1 %more.j, label %second.body, label %second.done
second.body:
  %run.second = icmp eq i32 %reason, 3
  br i1 %run.second, label %second.back, label %second.done
second.back:
  %next.j = add i32 %j, 1
  br label %second.header
second.done:
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 1, i64 %offset, i32 %i, i1 true)
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 2, i64 %offset, i32 %reason, i1 true)
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 3, i64 %offset, i32 %j, i1 true)
  ret void
}
declare i32 @llvm.dx.thread.id(i32)
declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="9,1,1" }

;--- main.cpp
#include "feme/Target/CPU/RuntimeABI.h"
#include <cstdio>
#include <cstdlib>

static int Stop, Output[3][11];
static unsigned Reads;
static feme::cpu::FemeDescriptor Descriptors[4];
extern "C" void feme_cpu_entry_main(const feme::cpu::FemeDispatchArgs *);

#define STRINGIFY_IMPL(x) #x
#define STRINGIFY(x) STRINGIFY_IMPL(x)
extern "C" int
load(void *, unsigned, unsigned, unsigned long long, bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.load.raw.i32");
extern "C" int load(void *Heap, unsigned Count, unsigned Index,
                    unsigned long long Offset, bool Mask) {
  if (!Mask)
    return 0;
  if (Heap != Descriptors || Count != 4 || Index != 0 || Offset % 4 ||
      Offset / 4 > 8)
    std::abort();
  ++Reads;
  return Offset / 4 < static_cast<unsigned>(Stop);
}
extern "C" void
store(void *, unsigned, unsigned, unsigned long long, int, bool) __asm__(
    STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.store.raw.i32");
extern "C" void store(void *Heap, unsigned Count, unsigned Index,
                      unsigned long long Offset, int Value, bool Mask) {
  if (!Mask)
    return;
  if (Heap != Descriptors || Count != 4 || Index < 1 || Index > 3 ||
      Offset % 4 || Offset / 4 >= 9)
    std::abort();
  Output[Index - 1][1 + Offset / 4] = Value;
}

int main() {
  feme::cpu::FemeDispatchArgs Args = {};
  Args.Resources.ResourceHeap = Descriptors;
  Args.Resources.ResourceHeapCount = 4;
  Args.GroupCount[0] = Args.GroupCount[1] = Args.GroupCount[2] = 1;
  for (int Limit = 0; Limit != 11; ++Limit) {
    Stop = Limit;
    for (auto &Row : Output)
      for (int &Value : Row)
        Value = -99;
    Reads = 0;
    feme_cpu_entry_main(&Args);
    unsigned ExpectedReads = 0;
    for (int Lane = 0; Lane != 9; ++Lane) {
      int Expected = Lane < Stop ? Lane : Stop;
      int Reason = Stop <= Lane ? 2 : 3;
      int Iterations = Reason == 3 ? 3 : 0;
      ExpectedReads += Expected + 1;
      if (Output[0][Lane + 1] != Expected || Output[1][Lane + 1] != Reason ||
          Output[2][Lane + 1] != Iterations) {
        std::printf("stop=%d lane=%d: %d,%d,%d expected %d,%d,%d\n", Stop, Lane,
                    Output[0][Lane + 1], Output[1][Lane + 1],
                    Output[2][Lane + 1], Expected, Reason, Iterations);
        return 1;
      }
    }
    for (const auto &Row : Output)
      if (Row[0] != -99 || Row[10] != -99)
        return 1;
    if (Reads != ExpectedReads) {
      std::printf("stop=%d reads=%u expected=%u\n", Stop, Reads, ExpectedReads);
      return 1;
    }
  }
  std::puts("uniform-prefix-exit-pass");
}

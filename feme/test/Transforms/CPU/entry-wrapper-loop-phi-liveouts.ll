; RUN: split-file %s %t
; RUN: sed 's/COUNT/0/g' %t/shader.ll > %t/zero.ll
; RUN: sed 's/COUNT/1/g' %t/shader.ll > %t/one.ll
; RUN: sed 's/COUNT/5/g' %t/shader.ll > %t/five.ll
; RUN: feme-opt --llvm -passes=feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 -S %t/zero.ll -o %t/zero4.ll
; RUN: clang -O0 -std=c++17 -I %S/../../../include %t/zero4.ll %t/main.cpp -o %t/zero4
; RUN: %t/zero4 0 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 -S %t/one.ll -o %t/one4.ll
; RUN: clang -O0 -std=c++17 -I %S/../../../include %t/one4.ll %t/main.cpp -o %t/one4
; RUN: %t/one4 1 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=4 -S %t/five.ll -o %t/five4.ll
; RUN: clang -O0 -std=c++17 -I %S/../../../include %t/five4.ll %t/main.cpp -o %t/five4
; RUN: %t/five4 5 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 -S %t/zero.ll -o %t/zero8.ll
; RUN: clang -O0 -std=c++17 -I %S/../../../include %t/zero8.ll %t/main.cpp -o %t/zero8
; RUN: %t/zero8 0 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 -S %t/one.ll -o %t/one8.ll
; RUN: clang -O0 -std=c++17 -I %S/../../../include %t/one8.ll %t/main.cpp -o %t/one8
; RUN: %t/one8 1 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry,verify -feme-cpu-wave-size=8 -S %t/five.ll -o %t/five8.ll
; RUN: clang -O0 -std=c++17 -I %S/../../../include %t/five8.ll %t/main.cpp -o %t/five8
; RUN: %t/five8 5 | FileCheck %s

; Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
; See https://llvm.org/LICENSE.txt for license information.
; SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

; A latch merge phi must stay with its per-wave predecessors, not be cloned
; into the scalar wrapper. Both it and a genuine scalar induction are read
; directly after the loop, on either side of a suffix barrier.
; CHECK: loop-phi-liveouts-pass

;--- shader.ll
@results = external global [5 x float]
define void @main() #0 {
entry:
  br label %header
header:
  %i = phi i32 [0, %entry], [%next.i, %latch]
  %acc = phi float [1.0, %entry], [%next.acc, %latch]
  %scalar = phi float [7.0, %entry], [%next.scalar, %latch]
  %next.scalar = fadd float %scalar, 0.5
  %more = icmp ult i32 %i, COUNT
  br i1 %more, label %body, label %after
body:
  %odd = and i32 %i, 1
  %add = icmp eq i32 %odd, 0
  br i1 %add, label %update, label %latch
update:
  %added = fadd float %acc, 1.5
  br label %latch
latch:
  %next.acc = phi float [%added, %update], [%acc, %body]
  %next.i = add i32 %i, 1
  br label %header
after:
  %p1 = getelementptr [5 x float], ptr @results, i32 0, i32 1
  store float %acc, ptr %p1
  call void @llvm.dx.group.memory.barrier.with.group.sync()
  %p2 = getelementptr [5 x float], ptr @results, i32 0, i32 2
  store float %scalar, ptr %p2
  %p3 = getelementptr [5 x float], ptr @results, i32 0, i32 3
  %count = uitofp i32 %i to float
  store float %count, ptr %p3
  ret void
}
declare void @llvm.dx.group.memory.barrier.with.group.sync()
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="9,1,1" }

;--- main.cpp
#include "feme/Target/CPU/RuntimeABI.h"
#include <cstdio>
#include <cstdlib>

extern "C" {
float results[5];
void feme_cpu_entry_main(const feme::cpu::FemeDispatchArgs *);
}

int main(int argc, char **argv) {
  if (argc != 2)
    return 1;
  unsigned Count = std::strtoul(argv[1], nullptr, 10);
  float Expected = 1.0f;
  for (unsigned I = 0; I < Count; ++I)
    if (I % 2 == 0)
      Expected += 1.5f;
  feme::cpu::FemeDispatchArgs Args = {};
  Args.GroupCount[0] = Args.GroupCount[1] = Args.GroupCount[2] = 1;
  for (unsigned Repeat = 0; Repeat < 3; ++Repeat) {
    for (float &Value : results)
      Value = -123.0f;
    feme_cpu_entry_main(&Args);
    if (results[0] != -123.0f || results[1] != Expected ||
        results[2] != 7.0f + 0.5f * Count || results[3] != Count ||
        results[4] != -123.0f) {
      std::fprintf(stderr, "count %u: %g %g %g %g %g\n", Count, results[0],
                   results[1], results[2], results[3], results[4]);
      return 1;
    }
  }
  std::puts("loop-phi-liveouts-pass");
}

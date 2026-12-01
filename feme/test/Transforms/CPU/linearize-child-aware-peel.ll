; RUN: split-file %s %t
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/shader.ll -o %t/w4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w4.ll | clang -O0 -x ir - -c -o %t/w4.o
; RUN: clang -O0 %t/w4.o %t/harness.c -o %t/run4
; RUN: %t/run4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/shader.ll -o %t/w8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w8.ll | clang -O0 -x ir - -c -o %t/w8.o
; RUN: clang -O0 %t/w8.o %t/harness.c -o %t/run8
; RUN: %t/run8 | FileCheck %s
; RUN: sed 's/icmp eq i32 %%next.j, 2/icmp eq i32 %%next.j, %%child.limit/' %t/shader.ll > %t/divergent.ll
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/divergent.ll -o %t/d4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/d4.ll | clang -O0 -x ir - -c -o %t/d4.o
; RUN: clang -O0 %t/d4.o %t/harness.c -o %t/divergent4
; RUN: %t/divergent4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/divergent.ll -o %t/d8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/d8.ll | clang -O0 -x ir - -c -o %t/d8.o
; RUN: clang -O0 %t/d8.o %t/harness.c -o %t/divergent8
; RUN: %t/divergent8 | FileCheck %s

; A parent diamond contains a child cycle and reconverges before a second
; diamond. Peeling the child's constant merge input must not turn the
; second diamond into a shared tail of the first. The peel's safety probe
; must look through the child, just as the eventual body flattener does.
; Reduced from cov-inst-combine-select-findlsb-uaddcarry.
; CHECK: child-aware-peel-pass

;--- shader.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %offset32 = mul i32 %id, 4
  %offset = zext i32 %offset32 to i64
  %odd = and i32 %id, 1
  %take = icmp ne i32 %odd, 0
  %child.limit = add i32 %id, 1
  %flag = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 0, i1 true)
  %keep = icmp ne i32 %flag, 0
  br label %outer
outer:
  %i = phi i32 [0, %entry], [%next.i, %latch]
  %limit = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 1, i64 %offset, i1 true)
  %more = icmp ult i32 %i, %limit
  br i1 %more, label %body, label %done
body:
  br i1 %take, label %child, label %merge
merge:
  %choose = phi i1 [false, %child.exit], [%keep, %body]
  br i1 %choose, label %direct, label %relay
direct:
  br label %latch
relay:
  br label %latch
child:
  %j = phi i32 [0, %body], [%next.j, %child]
  %next.j = add i32 %j, 1
  %child.done = icmp eq i32 %next.j, 2
  br i1 %child.done, label %child.exit, label %child
child.exit:
  br label %merge
latch:
  %value = phi i32 [10, %direct], [20, %relay]
  %result = add i32 %value, %i
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 2, i64 %offset, i32 %result, i1 true)
  %next.i = add i32 %i, 1
  br label %outer
done:
  ret void
}
declare i32 @llvm.dx.thread.id(i32)
declare i32 @feme.cpu.resource.load.raw.i32(ptr, i32, i32, i64, i1)
declare void @feme.cpu.resource.store.raw.i32(ptr, i32, i32, i64, i32, i1)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="7,1,1" }

;--- harness.c
typedef __UINT32_TYPE__ u32;
typedef __INT32_TYPE__ i32;
typedef __UINT64_TYPE__ u64;
extern int puts(const char *);
extern int printf(const char *, ...);
extern void abort(void);
typedef struct {
  void *heap;
  u32 heap_count;
  void *images;
  u32 image_count;
  void *samplers;
  u32 sampler_count;
  void *constants;
  u32 constant_size;
  void *subpass;
  u32 subpass_count;
  void *reserved[2];
} Resources;
typedef struct {
  Resources resources;
  u32 group_id[3], group_count[3];
  void *shared, *guard, *ranges;
  u32 range_count;
  void *reserved[1];
} Args;
extern void feme_cpu_entry_main(Args *);
static i32 Flag, Output[9];
#define STRINGIFY_IMPL(x) #x
#define STRINGIFY(x) STRINGIFY_IMPL(x)
i32 load(void *, u32, u32, u64, _Bool)
    __asm__(STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.load.raw.i32");
i32 load(void *heap, u32 count, u32 index, u64 offset, _Bool mask) {
  if (!mask)
    return 0;
  if (heap != Output || count != 3 || offset % 4 || offset >= 28)
    abort();
  if (index == 0 && offset == 0)
    return Flag;
  if (index == 1)
    return offset / 4;
  abort();
}
void store(void *, u32, u32, u64, i32, _Bool)
    __asm__(STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.store.raw.i32");
void store(void *heap, u32 count, u32 index, u64 offset, i32 value, _Bool mask) {
  if (!mask)
    return;
  if (heap != Output || count != 3 || index != 2 || offset % 4 || offset >= 28)
    abort();
  Output[1 + offset / 4] = value;
}
int main(void) {
  Args args = {0};
  args.resources.heap = Output;
  args.resources.heap_count = 3;
  args.group_count[0] = args.group_count[1] = args.group_count[2] = 1;
  for (Flag = 0; Flag != 2; ++Flag) {
    for (unsigned i = 0; i != 9; ++i)
      Output[i] = -99;
    feme_cpu_entry_main(&args);
    for (unsigned lane = 0; lane != 7; ++lane) {
      i32 expected = lane ? (Flag && !(lane % 2) ? 10 : 20) + lane - 1 : -99;
      if (Output[1 + lane] != expected) {
        printf("flag=%d lane=%u: %d != %d\n", Flag, lane,
               Output[1 + lane], expected);
        return 1;
      }
    }
    if (Output[0] != -99 || Output[8] != -99)
      return 1;
  }
  puts("child-aware-peel-pass");
  return 0;
}

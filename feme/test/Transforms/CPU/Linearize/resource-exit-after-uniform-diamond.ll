; RUN: split-file %s %t
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/shader.ll -o %t/w4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w4.ll | clang -O0 -x ir - -c -o %t/w4.o
; RUN: clang -O0 %t/w4.o %t/harness.c -o %t/run4
; RUN: %t/run4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/shader.ll -o %t/w8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w8.ll | clang -O0 -x ir - -c -o %t/w8.o
; RUN: clang -O0 %t/w8.o %t/harness.c -o %t/run8
; RUN: %t/run8 | FileCheck %s

; A resource-dependent exit follows a uniform diamond inside a child loop.
; Masking the diamond's reads must not leave the exit branch divergent for
; the parent's later visit. Reduced from the divide-by-uniform CTS shader.
; CHECK: resource-exit-pass

;--- shader.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %offset32 = mul i32 %id, 4
  %offset = zext i32 %offset32 to i64
  br label %outer
outer:
  %i = phi i32 [1, %entry], [%next.i, %outer.back]
  %more.i = icmp slt i32 %i, 4
  br i1 %more.i, label %inner.entry, label %outer.done
outer.done:
  br label %Flow6
inner.entry:
  br label %inner
inner:
  %j = phi i32 [1, %inner.entry], [%next.j, %inner.back]
  %more.j = icmp slt i32 %j, 5
  br i1 %more.j, label %body, label %inner.done
inner.done:
  br label %Flow
body:
  %threshold = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 0, i64 0, i1 true)
  %skip = icmp sgt i32 %i, %threshold
  br i1 %skip, label %skip.body, label %read.check
skip.body:
  br label %Flow4
read.check:
  %limit = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 1, i64 0, i1 true)
  %keep = icmp slt i32 %j, %limit
  br label %Flow4
Flow4:
  %normal = phi i1 [true, %skip.body], [false, %read.check]
  %stay = phi i1 [%skip, %skip.body], [%keep, %read.check]
  br i1 %stay, label %increment, label %check.exit
check.exit:
  br label %Flow5
increment:
  %inc = add i32 %j, 1
  %stamp0 = mul i32 %i, 10
  %stamp = add i32 %stamp0, %j
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 2, i64 %offset, i32 %stamp, i1 true)
  br label %Flow5
Flow5:
  %carried.j = phi i32 [%inc, %increment], [poison, %check.exit]
  %stop = phi i1 [false, %increment], [true, %check.exit]
  br label %Flow
Flow:
  %next.j = phi i32 [%carried.j, %Flow5], [poison, %inner.done]
  %completed = phi i1 [%normal, %Flow5], [true, %inner.done]
  %exit.inner = phi i1 [%stop, %Flow5], [true, %inner.done]
  br i1 %exit.inner, label %inner.guard, label %inner.back
inner.back:
  br label %inner
inner.guard:
  br i1 %completed, label %outer.increment, label %outer.exit
outer.increment:
  %inc.i = add i32 %i, 1
  br label %Flow7
outer.exit:
  br label %Flow7
Flow7:
  %carried.i = phi i32 [%inc.i, %outer.increment], [poison, %outer.exit]
  %stop.outer = phi i1 [false, %outer.increment], [true, %outer.exit]
  br label %Flow6
Flow6:
  %next.i = phi i32 [%carried.i, %Flow7], [poison, %outer.done]
  %all.done = phi i1 [false, %Flow7], [true, %outer.done]
  %exit.outer = phi i1 [%stop.outer, %Flow7], [true, %outer.done]
  br i1 %exit.outer, label %outer.guard, label %outer.back
outer.back:
  br label %outer
outer.guard:
  br i1 %all.done, label %success, label %done
success:
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 3, i64 %offset, i32 1, i1 true)
  br label %done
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
static i32 Threshold, Limit, Output[2][9];
#define STRINGIFY_IMPL(x) #x
#define STRINGIFY(x) STRINGIFY_IMPL(x)
i32 load(void *, u32, u32, u64, _Bool)
    __asm__(STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.load.raw.i32");
i32 load(void *heap, u32 count, u32 index, u64 offset, _Bool mask) {
  if (!mask)
    return 0;
  if (heap != Output || count != 4 || offset || index > 1)
    abort();
  return index ? Limit : Threshold;
}
void store(void *, u32, u32, u64, i32, _Bool)
    __asm__(STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.store.raw.i32");
void store(void *heap, u32 count, u32 index, u64 offset, i32 value, _Bool mask) {
  if (!mask)
    return;
  if (heap != Output || count != 4 || index < 2 || index > 3 ||
      offset % 4 || offset >= 28)
    abort();
  Output[index - 2][1 + offset / 4] = value;
}
int main(void) {
  Args args = {0};
  args.resources.heap = Output;
  args.resources.heap_count = 4;
  args.group_count[0] = args.group_count[1] = args.group_count[2] = 1;
  for (Threshold = 0; Threshold != 4; ++Threshold)
    for (Limit = 1; Limit != 7; ++Limit) {
      for (unsigned row = 0; row != 2; ++row)
        for (unsigned lane = 0; lane != 9; ++lane)
          Output[row][lane] = -99;
      i32 stamp = -99, completed = 1;
      for (i32 i = 1; i < 4 && completed; ++i)
        for (i32 j = 1; j < 5; ++j) {
          if (i <= Threshold && j >= Limit) {
            completed = 0;
            break;
          }
          stamp = 10 * i + j;
        }
      feme_cpu_entry_main(&args);
      for (unsigned row = 0; row != 2; ++row)
        for (unsigned lane = 0; lane != 9; ++lane) {
          i32 expected = lane && lane < 8
                             ? (row ? (completed ? 1 : -99) : stamp)
                             : -99;
          if (Output[row][lane] != expected) {
            printf("threshold=%d limit=%d row=%u lane=%u: %d != %d\n",
                   Threshold, Limit, row, lane, Output[row][lane], expected);
            return 1;
          }
        }
    }
  puts("resource-exit-pass");
  return 0;
}

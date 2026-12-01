; RUN: split-file %s %t
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=4 -S %t/shader.ll -o %t/w4.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w4.ll | clang -O0 -x ir - -c -o %t/w4.o
; RUN: clang -O0 %t/w4.o %t/harness.c -o %t/run4
; RUN: %t/run4 | FileCheck %s
; RUN: feme-opt --llvm -passes=feme-cpu-linearize,feme-cpu-simdize,feme-cpu-lower-wave,feme-cpu-wrap-entry -feme-cpu-wave-size=8 -S %t/shader.ll -o %t/w8.ll
; RUN: grep -v -e '^target datalayout' -e '^target triple' %t/w8.ll | clang -O0 -x ir - -c -o %t/w8.o
; RUN: clang -O0 %t/w8.o %t/harness.c -o %t/run8
; RUN: %t/run8 | FileCheck %s

; A resource-gated child has a divergent bound and an early return. Its
; parent's bypass retains its state but exits the parent, unlike the
; child's normal zero-trip exit. Check iteration outputs, loop live-outs,
; and skipped body work, including the inactive eighth lane.
; CHECK: gated-child-bypass-pass

;--- shader.ll
define void @main(ptr %resource_heap, i32 %resource_heap_count,
    ptr %sampler_heap, i32 %sampler_heap_count,
    ptr %root_constants, i32 %root_constant_size,
    ptr %image_heap, i32 %image_heap_count) #0 {
entry:
  %id = call i32 @llvm.dx.thread.id(i32 0)
  %offset32 = mul i32 %id, 4
  %offset = zext i32 %offset32 to i64
  %bypass.value = add i32 %id, 100
  %limit = add i32 %id, 102
  br label %outer
outer:
  %i = phi i32 [0, %entry], [%next.i, %outer.latch]
  %saved = phi i32 [%bypass.value, %entry], [%value, %outer.latch]
  %more = icmp ult i32 %i, %id
  %switch = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 0,
      i64 %offset, i1 true)
  %enter = icmp ne i32 %switch, 0
  br i1 %enter, label %child.entry, label %bypass
child.entry:
  br label %child
child:
  %j = phi i32 [%saved, %child.entry], [%child.next, %child.backedge]
  %child.more = icmp ult i32 %j, %limit
  br i1 %child.more, label %body, label %normal
body:
  %flag = call i32 @feme.cpu.resource.load.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count, i32 1, i64 0, i1 true)
  %early = icmp ne i32 %flag, 0
  br i1 %early, label %early.exit, label %child.latch
child.latch:
  %next.j = add i32 %j, 1
  br label %body.merge
normal:
  br label %child.dispatch
early.exit:
  br label %body.merge
body.merge:
  %body.next = phi i32 [%next.j, %child.latch], [poison, %early.exit]
  %body.exit = phi i1 [false, %child.latch], [true, %early.exit]
  br label %child.dispatch
child.dispatch:
  %child.next = phi i32 [poison, %normal], [%body.next, %body.merge]
  %keep = phi i1 [true, %normal], [false, %body.merge]
  %exit = phi i1 [true, %normal], [%body.exit, %body.merge]
  br i1 %exit, label %child.done, label %child.backedge
child.backedge:
  br label %child
child.done:
  br label %merge
bypass:
  br label %merge
merge:
  %continue = phi i1 [false, %bypass], [%keep, %child.done]
  %value = phi i32 [%saved, %bypass], [%j, %child.done]
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 2, i64 %offset, i32 %value, i1 true)
  %repeat = and i1 %more, %continue
  br i1 %repeat, label %outer.latch, label %done
outer.latch:
  %next.i = add i32 %i, 1
  br label %outer
done:
  call void @feme.cpu.resource.store.raw.i32(
      ptr %resource_heap, i32 %resource_heap_count,
      i32 3, i64 %offset, i32 %value, i1 true)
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

// Match the compute wrapper's public FemeDispatchArgs prefix and tail.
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

static i32 Switch[7], Stop, Output[2][9];
static unsigned GateReads, BodyReads;
#define STRINGIFY_IMPL(x) #x
#define STRINGIFY(x) STRINGIFY_IMPL(x)
i32 load(void *, u32, u32, u64, _Bool)
    __asm__(STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.load.raw.i32");
i32 load(void *heap, u32 count, u32 index, u64 offset, _Bool mask) {
  if (!mask)
    return 0;
  if (heap != Switch || count != 4 || offset % 4) {
    printf("invalid load: count=%u index=%u offset=%llu\n", count, index,
           (unsigned long long)offset);
    abort();
  }
  if (index == 0 && offset < sizeof(Switch)) {
    ++GateReads;
    return Switch[offset / 4];
  }
  if (index == 1 && offset == 0) {
    ++BodyReads;
    return Stop;
  }
  printf("out-of-bounds load: index=%u offset=%llu\n", index,
         (unsigned long long)offset);
  abort();
}
void store(void *, u32, u32, u64, i32, _Bool)
    __asm__(STRINGIFY(__USER_LABEL_PREFIX__) "feme.cpu.resource.store.raw.i32");
void store(void *heap, u32 count, u32 index, u64 offset, i32 value, _Bool mask) {
  if (!mask)
    return;
  if (heap != Switch || count != 4 || (index != 2 && index != 3) || offset % 4 ||
      offset >= sizeof(Switch)) {
    printf("invalid store: count=%u index=%u offset=%llu\n", count, index,
           (unsigned long long)offset);
    abort();
  }
  Output[index - 2][1 + offset / 4] = value;
}
int main(void) {
  Args args = {0};
  args.resources.heap = Switch;
  args.resources.heap_count = 4;
  args.group_count[0] = args.group_count[1] = args.group_count[2] = 1;
  for (unsigned pattern = 0; pattern != 3; ++pattern)
    for (Stop = 0; Stop != 2; ++Stop) {
      for (unsigned lane = 0; lane != 7; ++lane)
        Switch[lane] = pattern == 0 || (pattern == 2 && lane % 2);
      for (unsigned buffer = 0; buffer != 2; ++buffer)
        for (unsigned i = 0; i != 9; ++i)
          Output[buffer][i] = -99;
      GateReads = BodyReads = 0;
      feme_cpu_entry_main(&args);
      unsigned expected_gate_reads = 0, expected_body_reads = 0;
      for (unsigned lane = 0; lane != 7; ++lane) {
        i32 expected = lane + (Switch[lane] && !Stop ? 102 : 100);
        for (unsigned buffer = 0; buffer != 2; ++buffer)
          if (Output[buffer][1 + lane] != expected) {
            printf("pattern=%u stop=%d buffer=%u lane=%u: %d != %d\n",
                   pattern, Stop, buffer, lane, Output[buffer][1 + lane],
                   expected);
            return 1;
          }
        expected_gate_reads += Switch[lane] && !Stop ? lane + 1 : 1;
        if (Switch[lane])
          expected_body_reads += Stop ? 1 : 2;
      }
      for (unsigned buffer = 0; buffer != 2; ++buffer)
        if (Output[buffer][0] != -99 || Output[buffer][8] != -99) {
          printf("buffer=%u guards=%d,%d\n", buffer, Output[buffer][0],
                 Output[buffer][8]);
          return 1;
        }
      if (GateReads != expected_gate_reads || BodyReads != expected_body_reads) {
        printf("gate=%u/%u body=%u/%u\n", GateReads, expected_gate_reads,
               BodyReads, expected_body_reads);
        return 1;
      }
    }
  puts("gated-child-bypass-pass");
  return 0;
}

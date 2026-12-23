; RUN: feme-opt --llvm -passes=feme-cpu-linearize,verify -S %s | FileCheck %s

; A uniform diamond's `live.merge`/`sideeffect.merge` phis go at the head of
; the reconvergence block, ahead of any debug records attached to its first
; instruction. Inserting them after the records (by building at an
; `Instruction *` rather than the block's iterator) asserts.

; CHECK-LABEL: end:
; CHECK-NEXT: %live.merge = phi i1
; CHECK-NEXT: %sideeffect.merge = phi i1
; CHECK-NEXT: #dbg_value(i32 %u
define void @main(ptr %p, i32 %u) #0 !dbg !5 {
entry:
  %c = icmp eq i32 %u, 0
  br i1 %c, label %t, label %f
t:
  store i32 1, ptr %p
  br label %end
f:
  store i32 2, ptr %p
  br label %end
end:
    #dbg_value(i32 %u, !9, !DIExpression(), !10)
  %tid = call i32 @llvm.dx.thread.id(i32 0)
  %cdiv = icmp eq i32 %tid, 0
  br i1 %cdiv, label %div.t, label %div.f
div.t:
  store i32 3, ptr %p
  br label %div.end
div.f:
  br label %div.end
div.end:
  ret void
}
declare i32 @llvm.dx.thread.id(i32)
attributes #0 = { "hlsl.shader"="compute" "hlsl.numthreads"="4,1,1" }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!3, !4}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "test", isOptimized: false, runtimeVersion: 0, emissionKind: FullDebug)
!1 = !DIFile(filename: "test.hlsl", directory: "/")
!3 = !{i32 2, !"Dwarf Version", i32 4}
!4 = !{i32 2, !"Debug Info Version", i32 3}
!5 = distinct !DISubprogram(name: "main", scope: !1, file: !1, line: 1, type: !6, scopeLine: 1, spFlags: DISPFlagDefinition, unit: !0, retainedNodes: !8)
!6 = !DISubroutineType(types: !7)
!7 = !{null}
!8 = !{}
!9 = !DILocalVariable(name: "u", scope: !5, file: !1, line: 1, type: !11)
!10 = !DILocation(line: 1, scope: !5)
!11 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)

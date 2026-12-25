; RUN: split-file %s %t.dir
; RUN: llc -mtriple=i8080-unknown-v6clang -filetype=obj %t.dir/layout.ll -o %t.o
; RUN: llvm-objdump -t %t.o | FileCheck %s
; RUN: llc -mtriple=i8080-unknown-v6clang -v6clang-report-page-placement %t.dir/index.ll -o %t.s 2>&1 | FileCheck %s --check-prefix=RANK --implicit-check-not="page candidate:"
; RUN: llc -mtriple=i8080-unknown-v6clang -v6clang-auto-page-placement -verify-machineinstrs %t.dir/tables.ll -o - | FileCheck %s --check-prefix=TABLE
; RUN: llc -mtriple=i8080-unknown-v6clang -verify-machineinstrs %t.dir/tables.ll -o - | FileCheck %s --check-prefix=PLAIN

;--- layout.ll
; The section already begins on a page. Do not waste another page before
; the anchor or move explicitly placed data into ordinary BSS.
; CHECK-DAG: 00000000 {{.*}} .bss {{.*}}anchor
; CHECK-DAG: 00000007 {{.*}} .bss {{.*}}filler
; CHECK-DAG: 00000000 {{.*}} .bss.pack.window {{.*}}window
@filler = global [7 x i8] zeroinitializer, align 1
@window = global [7 x i8] zeroinitializer, section ".bss.pack.window", align 1
@anchor = global [7 x i8] zeroinitializer, align 256

;--- index.ll
; RANK: V6CLANG page candidate: indexed score={{[1-9][0-9]*}}
@indexed = internal global [256 x i8] zeroinitializer
@linear = internal global [256 x i8] zeroinitializer

define void @copy(ptr %indices) {
entry:
  br label %loop
loop:
  %i = phi i16 [ 0, %entry ], [ %next, %loop ]
  %p = getelementptr i8, ptr %indices, i16 %i
  %x = load i8, ptr %p
  %ix = zext i8 %x to i16
  %src = getelementptr [256 x i8], ptr @indexed, i16 0, i16 %ix
  %byte = load volatile i8, ptr %src
  %dst = getelementptr i8, ptr @linear, i16 %i
  store volatile i8 %byte, ptr %dst
  %next = add i16 %i, 1
  %done = icmp eq i16 %next, 256
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

;--- tables.ll
; TABLE-LABEL: lookup:
; TABLE-DAG: >(wave)
; TABLE-DAG: >(ramp)
; TABLE-DAG: >(words)
; TABLE-DAG: LXI {{[BDH]}}, weak_table
; TABLE-DAG: LXI {{[BDH]}}, fixed_table
; TABLE-DAG: LXI {{[BDH]}}, declared
; PLAIN-LABEL: lookup:
; PLAIN-NOT: >(
; PLAIN: RET
@wave = internal constant [8 x i8] c"abcdefgh"
@ramp = dso_local global [8 x i8] c"12345678"
@words = internal constant [4 x i16] [i16 9, i16 4, i16 5, i16 1]
@weak_table = weak dso_local global [8 x i8] c"ABCDEFGH"
@fixed_table = internal constant [8 x i8] c"QRSTUVWX", section ".fixed"
@declared = external global [8 x i8]

define void @lookup(i8 %seed) {
entry:
  br label %loop
loop:
  %x = phi i8 [ %seed, %entry ], [ %next, %loop ]
  %wide = zext i8 %x to i16
  %idx = and i16 %wide, 7
  %a = getelementptr i8, ptr @wave, i16 %idx
  %v = load volatile i8, ptr %a
  %b = getelementptr i8, ptr @ramp, i16 %idx
  store volatile i8 %v, ptr %b
  %w = and i16 %wide, 3
  %c = getelementptr i16, ptr @words, i16 %w
  %word = load volatile i16, ptr %c
  %d = getelementptr i8, ptr @weak_table, i16 %idx
  %v2 = load volatile i8, ptr %d
  %e = getelementptr i8, ptr @fixed_table, i16 %idx
  %v3 = load volatile i8, ptr %e
  %f = getelementptr i8, ptr @declared, i16 %idx
  %next = load volatile i8, ptr %f
  %done = icmp eq i8 %next, 0
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

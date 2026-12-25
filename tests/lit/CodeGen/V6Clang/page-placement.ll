; RUN: split-file %s %t.dir
; RUN: llc -mtriple=i8080-unknown-v6clang -filetype=obj %t.dir/layout.ll -o %t.o
; RUN: llvm-objdump -t %t.o | FileCheck %s
; RUN: llc -mtriple=i8080-unknown-v6clang -v6clang-report-page-placement %t.dir/index.ll -o %t.s 2>&1 | FileCheck %s --check-prefix=RANK --implicit-check-not="page candidate:"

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

; RUN: llc -mtriple=i8080-unknown-v6clang -filetype=obj %s -o %t
; RUN: llvm-objdump -t %t | FileCheck %s

; The section already begins on a page. Do not waste another page before
; the anchor or move explicitly placed data into ordinary BSS.
; CHECK-DAG: 00000000 {{.*}} .bss {{.*}}anchor
; CHECK-DAG: 00000007 {{.*}} .bss {{.*}}filler
; CHECK-DAG: 00000000 {{.*}} .bss.pack.window {{.*}}window
@filler = global [7 x i8] zeroinitializer, align 1
@window = global [7 x i8] zeroinitializer, section ".bss.pack.window", align 1
@anchor = global [7 x i8] zeroinitializer, align 256

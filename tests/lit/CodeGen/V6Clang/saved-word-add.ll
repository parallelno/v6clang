; RUN: split-file %s %t
; RUN: llc -mtriple=i8080-unknown-v6clang -run-pass=v6clang-xchg-opt -verify-machineinstrs %t/add.mir -o - | FileCheck %s

; CHECK-LABEL: name: overwrite
; CHECK-NOT: XCHG
; CHECK-NOT: PUSH
; CHECK: DAD {{.*}}$de
; CHECK-NEXT: $b = MOVrr {{.*}}$h
; CHECK-NEXT: $c = MOVrr {{.*}}$l
; CHECK-NEXT: $hl = LHLD
; CHECK-NEXT: RET
; CHECK-LABEL: name: live_low
; CHECK: XCHG
; CHECK-NEXT: PUSH
; CHECK: POP
; CHECK-NEXT: XCHG
; CHECK-NEXT: $a = MOVrr $l

;--- add.mir
---
name: overwrite
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $hl, $de
    XCHG implicit-def $de, implicit-def $hl, implicit $de, implicit $hl
    PUSH $hl, implicit-def $sp, implicit $sp
    DAD $de, implicit-def $hl, implicit-def $flags, implicit $hl
    $b = MOVrr $h
    $c = MOVrr $l
    $hl = POP implicit-def $sp, implicit $sp
    XCHG implicit-def $de, implicit-def $hl, implicit $de, implicit $hl
    $hl = LHLD 16384
    RET implicit $hl, implicit $de, implicit $bc, implicit-def $sp, implicit $sp
...
---
name: live_low
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $hl, $de
    XCHG implicit-def $de, implicit-def $hl, implicit $de, implicit $hl
    PUSH $hl, implicit-def $sp, implicit $sp
    DAD $de, implicit-def $hl, implicit-def $flags, implicit $hl
    $b = MOVrr $h
    $c = MOVrr $l
    $hl = POP implicit-def $sp, implicit $sp
    XCHG implicit-def $de, implicit-def $hl, implicit $de, implicit $hl
    $a = MOVrr $l
    $hl = LHLD 16384
    RET implicit $a, implicit $hl, implicit $de, implicit $bc, implicit-def $sp, implicit $sp

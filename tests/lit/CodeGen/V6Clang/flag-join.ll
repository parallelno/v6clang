; RUN: split-file %s %t
; RUN: llc -mtriple=i8080-unknown-v6clang -run-pass=v6clang-redundant-flag-elim -verify-machineinstrs %t/flags.mir -o - | FileCheck %s

; CHECK-LABEL: name: carry
; CHECK-NOT: RLC
; CHECK: ADDr
; CHECK: JNZ
; CHECK: ADDr
; CHECK-NEXT: {{.*}}INRr
; CHECK-NOT: RLC
; CHECK-NOT: ORAr
; CHECK: JC %bb.4
; CHECK-LABEL: name: inverted
; CHECK: JZ
; CHECK: JNC %bb.4
; CHECK-LABEL: name: clobber
; CHECK: ORI
; CHECK: ORAr
; CHECK: JNZ %bb.4
; CHECK-LABEL: name: mismatch
; CHECK: RLC
; CHECK: ORAr
; CHECK: JNZ %bb.4

;--- flags.mir
---
name: carry
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $e, $b
    $a = MOVrr $e
    $a = RLC $a, implicit-def $flags
    $a = ANI $a, 1, implicit-def $flags
    $d = MOVrr $a
    $a = MOVrr $e
    $a = ADDr $a, $a, implicit-def $flags
    $c = MOVrr $a
    JNZ %bb.2, implicit $flags
  bb.1:
    liveins: $b
    $a = MOVrr $b
    $e = MOVrr $a
    $a = ADDr $a, $a, implicit-def $flags
    $a = ORI $a, 1, implicit-def $flags
    $c = MOVrr $a
    $a = MOVrr $e
    $a = RLC $a, implicit-def $flags
    $a = ANI $a, 1, implicit-def $flags
    $d = MOVrr $a
  bb.2:
    liveins: $d, $c
    $a = MOVrr $d
    $a = ORAr $a, $a, implicit-def $flags
    $d = MOVrr $c
    JNZ %bb.4, implicit $flags
  bb.3:
    RET implicit-def $sp, implicit $sp
  bb.4:
    RET implicit-def $sp, implicit $sp
...
---
name: inverted
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $e, $b
    $a = MOVrr $e
    $a = RLC $a, implicit-def $flags
    $a = ANI $a, 1, implicit-def $flags
    $d = MOVrr $a
    $a = MOVrr $e
    $a = ADDr $a, $a, implicit-def $flags
    $c = MOVrr $a
    JZ %bb.2, implicit $flags
  bb.1:
    liveins: $b
    $a = MOVrr $b
    $e = MOVrr $a
    $a = ADDr $a, $a, implicit-def $flags
    $a = ORI $a, 1, implicit-def $flags
    $c = MOVrr $a
    $a = MOVrr $e
    $a = RLC $a, implicit-def $flags
    $a = ANI $a, 1, implicit-def $flags
    $d = MOVrr $a
  bb.2:
    liveins: $d, $c
    $a = MOVrr $d
    $a = ORAr $a, $a, implicit-def $flags
    $d = MOVrr $c
    JZ %bb.4, implicit $flags
  bb.3:
    RET implicit-def $sp, implicit $sp
  bb.4:
    RET implicit-def $sp, implicit $sp
...
---
name: clobber
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $e, $b
    $a = MOVrr $e
    $a = RLC $a, implicit-def $flags
    $a = ANI $a, 1, implicit-def $flags
    $d = MOVrr $a
    $a = MOVrr $e
    $a = ADDr $a, $a, implicit-def $flags
    $c = MOVrr $a
    JNZ %bb.2, implicit $flags
  bb.1:
    liveins: $b
    $a = MOVrr $b
    $e = MOVrr $a
    $a = ADDr $a, $a, implicit-def $flags
    $a = ORI $a, 1, implicit-def $flags
    $c = MOVrr $a
    STC implicit-def $flags
    $a = MOVrr $e
    $a = RLC $a, implicit-def $flags
    $a = ANI $a, 1, implicit-def $flags
    $d = MOVrr $a
  bb.2:
    liveins: $d, $c
    $a = MOVrr $d
    $a = ORAr $a, $a, implicit-def $flags
    $d = MOVrr $c
    JNZ %bb.4, implicit $flags
  bb.3:
    RET implicit-def $sp, implicit $sp
  bb.4:
    RET implicit-def $sp, implicit $sp
...
---
name: mismatch
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $e, $b
    $a = MOVrr $e
    $a = RLC $a, implicit-def $flags
    $a = ANI $a, 1, implicit-def $flags
    $d = MOVrr $a
    $a = MOVrr $b
    $a = ADDr $a, $a, implicit-def $flags
    $c = MOVrr $a
    JNZ %bb.2, implicit $flags
  bb.1:
    liveins: $b
    $a = MOVrr $b
    $e = MOVrr $a
    $a = ADDr $a, $a, implicit-def $flags
    $a = ORI $a, 1, implicit-def $flags
    $c = MOVrr $a
    $a = MOVrr $e
    $a = RLC $a, implicit-def $flags
    $a = ANI $a, 1, implicit-def $flags
    $d = MOVrr $a
  bb.2:
    liveins: $d, $c
    $a = MOVrr $d
    $a = ORAr $a, $a, implicit-def $flags
    $d = MOVrr $c
    JNZ %bb.4, implicit $flags
  bb.3:
    RET implicit-def $sp, implicit $sp
  bb.4:
    RET implicit-def $sp, implicit $sp

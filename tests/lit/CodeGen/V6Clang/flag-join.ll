; RUN: split-file %s %t
; RUN: llc -mtriple=i8080-unknown-v6clang -run-pass=v6clang-redundant-flag-elim -verify-machineinstrs %t/flags.mir -o - | FileCheck %s

; CHECK-LABEL: name: rotate_zero
; CHECK-NOT: $d = MOVrr
; CHECK: RAR
; CHECK-NEXT: {{.*}}$b = MOVrr
; CHECK-NEXT: {{.*}}$a = MOVrr {{(killed )?}}$c
; CHECK-NEXT: {{.*}}RAR
; CHECK-NEXT: {{.*}}$c = MOVrr
; CHECK-NEXT: JNC %bb.2
; CHECK-LABEL: name: rotate_nonzero
; CHECK-NOT: $e = MOVrr
; CHECK: RAR
; CHECK-NEXT: {{.*}}$b = MOVrr
; CHECK-NEXT: JC %bb.2
; CHECK-LABEL: name: rotate_live
; CHECK: $d = MOVrr
; CHECK: ANI
; CHECK-NEXT: JZ %bb.2
; CHECK-LABEL: name: direct_add
; CHECK-NOT: MOVrr
; CHECK: JC %bb.2
; CHECK-NOT: LXI
; CHECK: DAD {{(killed )?}}$de
; CHECK-LABEL: name: live_half
; CHECK: JC %bb.2
; CHECK: LXI 0
; CHECK: DAD {{(killed )?}}$de
; CHECK-LABEL: name: live_carry
; CHECK: JNC %bb.2
; CHECK: LXI 0
; CHECK: DAD {{(killed )?}}$de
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
; CHECK: $e = MVIr 42
; CHECK-NEXT: {{.*}}$a = MOVrr $e
; CHECK: JZ
; CHECK: $e = MOVrr $a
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
name: rotate_zero
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $bc
    $d = MOVrr $c
    $a = MOVrr $b
    $a = ORAr $a, $a, implicit-def $flags
    $a = RAR $a, implicit-def $flags, implicit $flags
    $b = MOVrr $a
    $a = MOVrr $c
    $a = RAR $a, implicit-def $flags, implicit $flags
    $c = MOVrr $a
    $a = MOVrr $d
    $a = ANI $a, 1, implicit-def $flags
    JZ %bb.2, implicit $flags
  bb.1:
    RET implicit-def $sp, implicit $sp
  bb.2:
    liveins: $bc
    RET implicit $bc, implicit-def $sp, implicit $sp
...
---
name: rotate_nonzero
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $b, $flags
    $e = MOVrr $b
    $a = MOVrr $b
    $a = RAR $a, implicit-def $flags, implicit $flags
    $b = MOVrr $a
    $a = MOVrr $e
    $a = ANI $a, 1, implicit-def $flags
    JNZ %bb.2, implicit $flags
  bb.1:
    RET implicit-def $sp, implicit $sp
  bb.2:
    liveins: $b
    RET implicit $b, implicit-def $sp, implicit $sp
...
---
name: rotate_live
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $c, $e, $flags
    $d = MOVrr $c
    $a = MOVrr $c
    $a = RAR $a, implicit-def $flags, implicit $flags
    $c = MOVrr $a
    $a = MOVrr $d
    $a = ANI $a, 1, implicit-def $flags
    JZ %bb.2, implicit $flags
  bb.1:
    RET implicit-def $sp, implicit $sp
  bb.2:
    liveins: $de
    RET implicit $de, implicit-def $sp, implicit $sp
...
---
name: direct_add
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $de, $hl, $flags
    $b = MOVrr $d
    $c = MOVrr $e
    JNC %bb.2, implicit $flags
  bb.1:
    liveins: $hl
    $bc = LXI 0
  bb.2:
    liveins: $bc, $hl
    DAD $bc, implicit-def $hl, implicit-def $flags, implicit $hl
    RET implicit $hl, implicit-def $sp, implicit $sp
...
---
name: live_half
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $bc, $hl, $flags
    $d = MOVrr $b
    $e = MOVrr $c
    JC %bb.2, implicit $flags
  bb.1:
    liveins: $hl
    $de = LXI 0
  bb.2:
    liveins: $de, $hl
    DAD $de, implicit-def $hl, implicit-def $flags, implicit $hl
    RET implicit $hl, implicit $e, implicit-def $sp, implicit $sp
...
---
name: live_carry
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $bc, $hl, $flags
    $d = MOVrr $b
    $e = MOVrr $c
    JNC %bb.2, implicit $flags
  bb.1:
    liveins: $hl
    $de = LXI 0
  bb.2:
    liveins: $de, $hl
    DAD $de, implicit-def $hl, implicit-def $flags, implicit $hl
    RET implicit $hl, implicit $flags, implicit-def $sp, implicit $sp
...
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
    liveins: $b
    $e = MVIr 42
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
    liveins: $d, $c, $e
    $a = MOVrr $d
    $a = ORAr $a, $a, implicit-def $flags
    $d = MOVrr $c
    JZ %bb.4, implicit $flags
  bb.3:
    liveins: $e
    RET implicit $e, implicit-def $sp, implicit $sp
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

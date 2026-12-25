; RUN: split-file %s %t
; RUN: llc -mtriple=i8080-unknown-v6clang -run-pass=v6clang-xchg-opt -verify-machineinstrs %t/add.mir -o - | FileCheck %s

; CHECK-LABEL: name: indexed_live_low
; CHECK: PUSH $hl
; CHECK: DAD $bc
; CHECK: $hl = POP
; CHECK: $a = MOVrr $l
; CHECK-NEXT: $hl = LXI 42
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
; CHECK-LABEL: name: reload_pairs
; CHECK: $de = LXI 1234
; CHECK-NEXT: $hl = LXI 5678
; CHECK-NEXT: DAD
; CHECK-NEXT: $bc = LXI 42
; CHECK-NEXT: $a = MOVrr {{.*}}$l
; CHECK-NEXT: $a = XRAr {{.*}}$h,
; CHECK-NEXT: $l = MOVrr {{.*}}$a
; CHECK-NEXT: RET
; CHECK-LABEL: name: byte_update
; CHECK: $a = MVIr 17
; CHECK-NEXT: $d = MVIr 0
; CHECK-NEXT: $e = MOVrr $a
; CHECK-NEXT: $hl = LHLD
; CHECK-NEXT: DAD
; CHECK-NEXT: SHLD
; CHECK-NEXT: RET
; CHECK-LABEL: name: live_counter
; CHECK: $c = MVIr 17
; CHECK: XCHG
; CHECK: $a = MOVrr $c
; CHECK-LABEL: name: implicit_pair
; CHECK: XCHG
; CHECK-NEXT: $a = MOVrr $e
; CHECK-NEXT: DAD
; CHECK-NEXT: XCHG

;--- add.mir
---
name: indexed_live_low
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $bc, $de
    $h = MOVrr $b
    $l = MOVrr $c
    $bc = LXI 16384
    PUSH $hl, implicit-def $sp, implicit $sp
    $h = MVIr 0
    $l = MOVrr $e
    DAD $bc, implicit-def $hl, implicit-def $flags, implicit $hl
    XCHG implicit-def $de, implicit-def $hl, implicit $de, implicit $hl
    $hl = POP implicit-def $sp, implicit $sp
    $b = MOVrr $h
    $c = MOVrr $l
    $a = MOVrr $l
    $hl = LXI 42
    RET implicit $a, implicit $hl, implicit $de, implicit $bc, implicit-def $sp, implicit $sp
...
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
...
---
name: reload_pairs
tracksRegLiveness: true
body: |
  bb.0:
    $hl = LXI 1234
    $de = LXI 5678
    XCHG implicit-def $de, implicit-def $hl, implicit $de, implicit $hl
    DAD $de, implicit-def $hl, implicit-def $flags, implicit $hl
    XCHG implicit-def $de, implicit-def $hl, implicit $de, implicit $hl
    $bc = LXI 42
    $a = MOVrr $e
    $a = XRAr $a, $d, implicit-def $flags
    $e = MOVrr $a
    XCHG implicit-def $de, implicit-def $hl, implicit $de, implicit $hl
    RET implicit $hl, implicit $de, implicit $bc, implicit-def $sp, implicit $sp
...
---
name: byte_update
tracksRegLiveness: true
body: |
  bb.0:
    $c = MVIr 17
    $h = MVIr 0
    $l = MOVrr $c
    XCHG implicit-def $de, implicit-def $hl, implicit undef $de, implicit $hl
    $hl = LHLD 16384
    DAD $de, implicit-def $hl, implicit-def $flags, implicit $hl
    SHLD $hl, 16384
    $a = MOVrr $c
    RET implicit $a, implicit-def $sp, implicit $sp
...
---
name: live_counter
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $b
    $c = MVIr 17
    $h = MVIr 0
    $l = MOVrr $c
    XCHG implicit-def $de, implicit-def $hl, implicit undef $de, implicit $hl
    $hl = LHLD 16384
    DAD $de, implicit-def $hl, implicit-def $flags, implicit $hl
    SHLD $hl, 16384
    $a = MOVrr $c
    RET implicit $a, implicit $bc, implicit-def $sp, implicit $sp
...
---
name: implicit_pair
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $hl, $de
    XCHG implicit-def $de, implicit-def $hl, implicit $de, implicit $hl
    $a = MOVrr $e
    DAD $de, implicit-def $hl, implicit-def $flags, implicit $hl
    XCHG implicit-def $de, implicit-def $hl, implicit $de, implicit $hl
    RET implicit $a, implicit $hl, implicit $de, implicit-def $sp, implicit $sp

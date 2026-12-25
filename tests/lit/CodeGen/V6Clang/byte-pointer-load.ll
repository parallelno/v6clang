; RUN: split-file %s %t
; RUN: llc -mtriple=i8080-unknown-v6clang -run-pass=postrapseudos -verify-machineinstrs %t/load.mir -o - | FileCheck %s
; RUN: llc -mtriple=i8080-unknown-v6clang -start-after=postrapseudos -verify-machineinstrs %t/save.mir -o %t/save.s

;--- load.mir
--- |
  define i8 @copy_byte() { ret i8 0 }
  define i8 @load_via_de() { ret i8 0 }
  define i16 @swap_with_live_a() { ret i16 0 }
...
# A is live across the copy. BC dies at the load, not before it.
# CHECK-LABEL: name: copy_byte
# CHECK: $l = MOVrr $a
# CHECK-NEXT: $a = LDAX $bc
# CHECK-NEXT: $h = MOVrr $a
# CHECK-NEXT: $a = MOVrr $l
---
name: copy_byte
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $a, $bc, $de
    $h = V6CLANG_LOAD8_P killed $bc
    V6CLANG_STORE8_P killed $h, $de
    RET implicit $a, implicit-def $sp, implicit $sp
...
# The old HL is undefined; only the newly loaded L is used.
# CHECK-LABEL: name: load_via_de
# CHECK: XCHG {{.*}}implicit undef $hl
# CHECK-NEXT: $e = MOVrM
# CHECK-NEXT: XCHG
---
name: load_via_de
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $a, $de
    $l = V6CLANG_LOAD8_P $de
    RET implicit $a, implicit $l, implicit-def $sp, implicit $sp
...

# CHECK-LABEL: name: swap_with_live_a
# CHECK: PUSH $psw
# CHECK-NEXT: $a = MOVrr $e
# CHECK-NEXT: $e = MOVrr $d
# CHECK-NEXT: $d = MOVrr $a
# CHECK-NEXT: $psw = POP
---
name: swap_with_live_a
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $a, $de
    $de = V6CLANG_BUILD_PAIR $d, $e
    RET implicit $a, implicit $de, implicit-def $sp, implicit $sp
...

;--- save.mir
--- |
  define i8 @saved_byte() { ret i8 0 }
...
# Folding the save through B extends L past its original kill.
---
name: saved_byte
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $l
    $a = MOVrr $l
    $b = MOVrr $a
    $a = MOVrr killed $l
    STA $a, 300
    $a = MOVrr killed $b
    RET implicit $a, implicit-def $sp, implicit $sp
...

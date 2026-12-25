; RUN: split-file %s %t
; RUN: llc -mtriple=i8080-unknown-v6clang -run-pass=v6clang-loadstore-opt -verify-machineinstrs %t/cursor.mir -o - | FileCheck %s

;--- cursor.mir

# CHECK-LABEL: name: fields
# CHECK: MOVMr
# CHECK-NEXT: {{.*}}INX
# CHECK-NEXT: MOVMr
# CHECK-NEXT: {{.*}}DCX
# CHECK-NEXT: MOVMr
# CHECK-NEXT: DAD {{.*}}$bc
---
name: fields
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $bc, $de, $a
    $h = MOVrr $d
    $l = MOVrr $e
    $hl = INX $hl
    MOVMr $a, implicit $hl
    $hl = LXI 2
    DAD $de, implicit-def $hl, implicit-def $flags, implicit $hl
    MOVMr $a, implicit $hl
    $hl = LXI 1
    DAD $de, implicit-def $hl, implicit-def $flags, implicit $hl
    MOVMr $a, implicit $hl
    DAD $bc, implicit-def $hl, implicit-def $flags, implicit $hl
    RET implicit $hl, implicit-def $sp, implicit $sp
...

# CHECK-LABEL: name: stride
# CHECK: $hl = LXI 5
# CHECK: DAD {{.*}}$bc
# CHECK-NEXT: MOVMr
# CHECK-NEXT: DAD {{.*}}$de
# CHECK-NEXT: MOVMr
# CHECK: $hl = LXI 15
---
name: stride
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $bc, $a
    $de = LXI 5
    $hl = LXI 5
    DAD $bc, implicit-def $hl, implicit-def $flags, implicit $hl
    MOVMr $a, implicit $hl
    $hl = LXI 10
    DAD $bc, implicit-def $hl, implicit-def $flags, implicit $hl
    MOVMr $a, implicit $hl
    $e = MOVrr $a
    $hl = LXI 15
    DAD $bc, implicit-def $hl, implicit-def $flags, implicit $hl
    DAD $de, implicit-def $hl, implicit-def $flags, implicit $hl
    RET implicit $hl, implicit-def $sp, implicit $sp
...

# CHECK-LABEL: name: restore_base
# CHECK: MOVMr
# CHECK-NEXT: {{.*}}DCX
# CHECK-NEXT: RET
---
name: restore_base
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $bc, $a
    $h = MOVrr $b
    $l = MOVrr $c
    $hl = INX $hl
    MOVMr $a, implicit $hl
    $h = MOVrr $b
    $l = MOVrr $c
    RET implicit $hl, implicit-def $sp, implicit $sp
...

# CHECK-LABEL: name: invalidations
# CHECK: $hl = LXI 1
# CHECK: $hl = LXI 2
# CHECK: $hl = LXI 3
# CHECK-NEXT: DAD
# CHECK-NEXT: {{.*}}RAL
---
name: invalidations
tracksRegLiveness: true
body: |
  bb.0:
    liveins: $bc, $a
    $l = MOVrr $c
    $h = MOVrr $b
    $b = MOVrr $a
    $hl = LXI 1
    DAD $bc, implicit-def $hl, implicit-def $flags, implicit $hl
    $l = MOVrr $a
    $hl = LXI 2
    DAD $bc, implicit-def $hl, implicit-def $flags, implicit $hl
    $hl = LXI 3
    DAD $bc, implicit-def $hl, implicit-def $flags, implicit $hl
    $a = RAL $a, implicit-def $flags, implicit $flags
    DAD $bc, implicit-def $hl, implicit-def $flags, implicit $hl
    RET implicit $a, implicit-def $sp, implicit $sp

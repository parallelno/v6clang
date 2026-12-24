; RUN: split-file %s %t
; RUN: llc -mtriple=i8080-unknown-v6clang -run-pass=v6clang-acc-planning -verify-machineinstrs %t/order.mir -o - | FileCheck %s

; CHECK-LABEL: name: interleaved
; CHECK: %5:gr16 = V6CLANG_ADD16 %2, %3
; CHECK-NEXT: %7:gr16 = V6CLANG_XOR16 %5, %2
; CHECK-NEXT: %4:gr16 = V6CLANG_ADD16 %0, %1
; CHECK-NEXT: %6:gr16 = V6CLANG_XOR16 %4, %0
; CHECK-LABEL: name: live_flags
; CHECK: %4:gr16 = V6CLANG_ADD16
; CHECK-NEXT: %5:gr16 = V6CLANG_ADD16
; CHECK-NEXT: %6:gr16 = V6CLANG_XOR16
; CHECK-NEXT: %7:gr16 = V6CLANG_XOR16
; CHECK-NEXT: JNZ
; CHECK-LABEL: name: fits
; CHECK: %3:gr16 = V6CLANG_ADD16
; CHECK-NEXT: %4:gr16 = V6CLANG_ADD16
; CHECK-NEXT: %5:gr16 = V6CLANG_XOR16
; CHECK-NEXT: %6:gr16 = V6CLANG_XOR16

;--- order.mir
---
name: interleaved
tracksRegLiveness: true
body: |
  bb.0:
    %0:gr16 = LXI 1
    %1:gr16 = LXI 2
    %2:gr16 = LXI 3
    %3:gr16 = LXI 4
    %4:gr16 = V6CLANG_ADD16 %0, %1, implicit-def dead $a, implicit-def dead $flags
    %5:gr16 = V6CLANG_ADD16 %2, %3, implicit-def dead $a, implicit-def dead $flags
    %6:gr16 = V6CLANG_XOR16 %4, killed %0, implicit-def dead $a, implicit-def dead $flags
    %7:gr16 = V6CLANG_XOR16 %5, killed %2, implicit-def dead $a, implicit-def dead $flags
    $hl = COPY %6
    $de = COPY %7
    RET implicit-def $sp, implicit $sp, implicit $hl, implicit $de
...
---
name: live_flags
tracksRegLiveness: true
body: |
  bb.0:
    %0:gr16 = LXI 1
    %1:gr16 = LXI 2
    %2:gr16 = LXI 3
    %3:gr16 = LXI 4
    %4:gr16 = V6CLANG_ADD16 %0, %1, implicit-def dead $a, implicit-def dead $flags
    %5:gr16 = V6CLANG_ADD16 %2, %3, implicit-def dead $a, implicit-def dead $flags
    %6:gr16 = V6CLANG_XOR16 %4, %0, implicit-def dead $a, implicit-def dead $flags
    %7:gr16 = V6CLANG_XOR16 %5, %2, implicit-def dead $a, implicit-def $flags
    JNZ %bb.2, implicit $flags
  bb.1:
    $hl = COPY %6
    RET implicit-def $sp, implicit $sp, implicit $hl
  bb.2:
    $hl = COPY %7
    RET implicit-def $sp, implicit $sp, implicit $hl
...
---
name: fits
tracksRegLiveness: true
body: |
  bb.0:
    %0:gr16 = LXI 1
    %1:gr16 = LXI 2
    %2:gr16 = LXI 3
    %3:gr16 = V6CLANG_ADD16 %0, %1, implicit-def dead $a, implicit-def dead $flags
    %4:gr16 = V6CLANG_ADD16 %2, %1, implicit-def dead $a, implicit-def dead $flags
    %5:gr16 = V6CLANG_XOR16 %3, %0, implicit-def dead $a, implicit-def dead $flags
    %6:gr16 = V6CLANG_XOR16 %4, %2, implicit-def dead $a, implicit-def dead $flags
    $hl = COPY %5
    $de = COPY %6
    RET implicit-def $sp, implicit $sp, implicit $hl, implicit $de
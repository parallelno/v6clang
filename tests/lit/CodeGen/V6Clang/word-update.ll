; RUN: llc -march=v6clang -O2 -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -march=v6clang -O2 -v6clang-disable-acc-planning -verify-machineinstrs < %s | FileCheck %s --check-prefix=BASIC

; CHECK-LABEL: paired:
; CHECK: DAD D
; CHECK-NEXT: MOV C, M
; CHECK-NEXT: INX H
; CHECK-NEXT: MOV B, M
; CHECK-NEXT: INX H
; CHECK-NEXT: MOV A, M
; CHECK-NEXT: INX H
; CHECK-NEXT: MOV H, M
; CHECK-NOT: DAD
; CHECK: ADD M
; CHECK-NEXT: MOV M, A
; CHECK-NEXT: INX H
; CHECK-NEXT: MOV A, B
; CHECK-NEXT: ADC M
; CHECK-NEXT: MOV M, A
; CHECK-NEXT: INX H
; CHECK-NOT: DAD
; CHECK: ADD M
; CHECK: ADC M
; CHECK: RET
; BASIC-LABEL: paired:
; BASIC: ADC M
; BASIC: DAD
; BASIC: ADC M
define void @paired(ptr %base) {
  %next = getelementptr i16, ptr %base, i16 1
  %src = getelementptr i16, ptr %base, i16 2
  %src2 = getelementptr i16, ptr %base, i16 3
  %dx = load i16, ptr %src, align 1
  %x = load i16, ptr %base, align 1
  %sum = add i16 %dx, %x
  store i16 %sum, ptr %base, align 1
  %dy = load i16, ptr %src2, align 1
  %y = load i16, ptr %next, align 1
  %sum2 = add i16 %dy, %y
  store i16 %sum2, ptr %next, align 1
  ret void
}

; CHECK-LABEL: descending_source:
; CHECK: DAD
; CHECK: MOV {{[A-L]}}, M
; CHECK: DCX H
; CHECK-NEXT: DCX H
; CHECK-NEXT: DCX H
; CHECK-NEXT: MOV A, M
; CHECK-NOT: DAD
; CHECK: ADC M
; CHECK-NOT: DAD
; CHECK: ADC M
; CHECK: RET
define void @descending_source(ptr %base) {
  %next = getelementptr i16, ptr %base, i16 1
  %src = getelementptr i16, ptr %base, i16 3
  %src2 = getelementptr i16, ptr %base, i16 2
  %dx = load i16, ptr %src, align 1
  %x = load i16, ptr %base, align 1
  %sum = add i16 %dx, %x
  store i16 %sum, ptr %base, align 1
  %dy = load i16, ptr %src2, align 1
  %y = load i16, ptr %next, align 1
  %sum2 = add i16 %dy, %y
  store i16 %sum2, ptr %next, align 1
  br label %exit
exit:
  ret void
}

; CHECK-LABEL: live_word:
; CHECK-NOT: SHLD
; CHECK: ADC M
; CHECK: DAD
; CHECK: ADC M
; CHECK: RET
define i16 @live_word(ptr %base, i16 %extra) {
  %next = getelementptr i16, ptr %base, i16 1
  %src = getelementptr i16, ptr %base, i16 2
  %src2 = getelementptr i16, ptr %base, i16 3
  %dx = load i16, ptr %src, align 1
  %x = load i16, ptr %base, align 1
  %sum = add i16 %dx, %x
  store i16 %sum, ptr %base, align 1
  %dy = load i16, ptr %src2, align 1
  %y = load i16, ptr %next, align 1
  %sum2 = add i16 %dy, %y
  store i16 %sum2, ptr %next, align 1
  ret i16 %extra
}

; CHECK-LABEL: borrow:
; CHECK: MOV A, M
; CHECK-NEXT: SUB E
; CHECK-NEXT: MOV M, A
; CHECK-NEXT: INX H
; CHECK-NEXT: MOV A, M
; CHECK-NEXT: SBB D
; CHECK-NEXT: MOV M, A
; CHECK-NEXT: DCX H
; CHECK-NEXT: RET
define ptr @borrow(ptr %base, i16 %amount) {
  %old = load i16, ptr %base, align 1
  %new = sub i16 %old, %amount
  store i16 %new, ptr %base, align 1
  ret ptr %base
}

; CHECK-LABEL: ordered:
; CHECK-NOT: ADC M
; CHECK: RET
define void @ordered(ptr %base, i16 %amount) {
  %old = load volatile i16, ptr %base, align 1
  %new = add i16 %amount, %old
  store volatile i16 %new, ptr %base, align 1
  ret void
}

; CHECK-LABEL: dependent:
; CHECK: ADC M
; CHECK: MOV M, A
; CHECK: MOV {{[A-L]}}, M
; CHECK: ADC M
define void @dependent(ptr %base, i16 %amount) {
  %old = load i16, ptr %base, align 1
  %new = add i16 %amount, %old
  store i16 %new, ptr %base, align 1
  %overlap = getelementptr i8, ptr %base, i16 1
  %source = load i16, ptr %overlap, align 1
  %next = getelementptr i16, ptr %base, i16 1
  %other = load i16, ptr %next, align 1
  %result = add i16 %source, %other
  store i16 %result, ptr %next, align 1
  ret void
}
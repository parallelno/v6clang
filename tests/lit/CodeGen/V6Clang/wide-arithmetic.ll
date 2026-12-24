; RUN: llc -march=v6clang -O2 -verify-machineinstrs < %s | FileCheck %s

; Register pressure may separate the halves. Do not rely on flags surviving
; that gap: save the low carry as a byte and restore it before the first ADC.
; CHECK-LABEL: accumulate:
; CHECK:      DAD D
; CHECK-NEXT: SBB A
; CHECK:      RRC
; CHECK:      MOV A, L
; CHECK-NEXT: ADC E
; CHECK-NEXT: MOV L, A
; CHECK-NEXT: MOV A, H
; CHECK-NEXT: ADC D
define i32 @accumulate(i32 %x, i8 %count) {
entry:
  br label %loop
loop:
  %sum = phi i32 [ 0, %entry ], [ %next, %loop ]
  %i = phi i8 [ %count, %entry ], [ %dec, %loop ]
  %next = add i32 %sum, %x
  %dec = sub i8 %i, 1
  %done = icmp eq i8 %dec, 0
  br i1 %done, label %exit, label %loop
exit:
  ret i32 %next
}

; CHECK-LABEL: subtract_loop:
; CHECK: SUB E
; CHECK: SBB D
; CHECK: SBB A
; CHECK: RRC
; CHECK: SBB E
; CHECK: SBB D
define i32 @subtract_loop(i32 %x, i8 %count) {
entry:
  br label %loop
loop:
  %sum = phi i32 [ 65536, %entry ], [ %next, %loop ]
  %i = phi i8 [ %count, %entry ], [ %dec, %loop ]
  %next = sub i32 %sum, %x
  %dec = sub i8 %i, 1
  %done = icmp eq i8 %dec, 0
  br i1 %done, label %exit, label %loop
exit:
  ret i32 %next
}

; CHECK-LABEL: maximum:
; CHECK:      CMP E
; CHECK-NEXT: MOV A, H
; CHECK-NEXT: SBB D
; CHECK-NEXT: SBB A
; CHECK:      RRC
; CHECK:      MOV A, L
; CHECK-NEXT: SBB E
; CHECK-NEXT: MOV A, H
; CHECK-NEXT: SBB D
; CHECK-NEXT: SBB A
define i32 @maximum(i32 %x, i32 %y) {
  %r = call i32 @llvm.umax.i32(i32 %x, i32 %y)
  ret i32 %r
}
declare i32 @llvm.umax.i32(i32, i32)

; CHECK-LABEL: shift13:
; CHECK:      MOV A, E
; CHECK-NEXT: DAD H
; CHECK-NEXT: ADC A
; CHECK-COUNT-4: ADC A
; CHECK-NEXT: MOV D, A
; CHECK-NEXT: MOV E, H
; CHECK-NEXT: MOV H, L
; CHECK-NEXT: MVI L, 0
define i32 @shift13(i32 %x) {
  %r = shl i32 %x, 13
  ret i32 %r
}

; CHECK-LABEL: shift5:
; CHECK:      MOV A, H
; CHECK-COUNT-5: DAD H
; CHECK-NEXT: XCHG
; CHECK-COUNT-5: DAD H
; CHECK-COUNT-3: RRC
; CHECK:      ANI 0x1f
; CHECK-NEXT: ORA L
; CHECK-NEXT: MOV L, A
define i32 @shift5(i32 %x) {
  %r = shl i32 %x, 5
  ret i32 %r
}

; CHECK-LABEL: truncated:
; CHECK-NOT:  ADC A
; CHECK:      RET
define i16 @truncated(i32 %x) {
  %r = shl i32 %x, 13
  %lo = trunc i32 %r to i16
  ret i16 %lo
}

; CHECK-LABEL: mix_shift:
; CHECK: MOV B, H
; CHECK: ADC A
; CHECK: XRA D
; CHECK: XRA E
; CHECK: XRA B
; CHECK: MOV L, C
define i32 @mix_shift(i32 %x) {
  %shift = shl i32 %x, 13
  %r = xor i32 %x, %shift
  ret i32 %r
}

; CHECK-LABEL: right13:
; CHECK-COUNT-3: RLC
; CHECK-COUNT-3: ADC A
; CHECK: ORA E
; CHECK: MVI D, 0
define i32 @right13(i32 %x) {
  %r = lshr i32 %x, 13
  ret i32 %r
}

; CHECK-LABEL: high_result:
; CHECK: CALL right13
; CHECK: {{XCHG|MOV H, D}}
; CHECK: RET
define i16 @high_result(i32 %x) {
  %value = call i32 @right13(i32 %x)
  %hi = lshr i32 %value, 16
  %r = trunc i32 %hi to i16
  ret i16 %r
}

@stored = global i16 0
@other = global i16 0

; CHECK-LABEL: store_high:
; CHECK: XCHG
; CHECK-NEXT: SHLD stored
; CHECK-NEXT: XCHG
; CHECK-NEXT: LHLD other
; CHECK-NEXT: DAD D
define i16 @store_high(i32 %x) {
  %hi = lshr i32 %x, 16
  %word = trunc i32 %hi to i16
  store volatile i16 %word, ptr @stored
  %v = load volatile i16, ptr @other
  %r = add i16 %word, %v
  ret i16 %r
}

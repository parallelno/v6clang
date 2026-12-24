; RUN: llc -march=v6clang -O2 -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -march=v6clang -O2 -stop-after=postrapseudos < %s | FileCheck %s --check-prefix=MIR

@v = global i16 7

; MIR: SHLD $hl, @v :: (volatile store (s16)
; MIR: $hl = LHLD @v :: (volatile {{.*}}load (s16)
; CHECK-LABEL: roundtrip:
; CHECK: SHLD v
; CHECK: LHLD v
define i16 @roundtrip(i16 %unused, i16 %x) {
  store volatile i16 %x, ptr @v
  %y = load volatile i16, ptr @v
  %sum = add i16 %x, %y
  ret i16 %sum
}

; A call can observe the store and modify the value, even without volatile.
declare void @observe()
; CHECK-LABEL: ordinary:
; CHECK: SHLD v
; CHECK: CALL observe
; CHECK: LHLD v
define i16 @ordinary(i16 %x) {
  store i16 %x, ptr @v
  call void @observe()
  %y = load i16, ptr @v
  ret i16 %y
}

; CHECK-LABEL: select_eq:
; CHECK: XRA
; CHECK: ORA
; CHECK: J{{N?}}Z
define i8 @select_eq(i16 %x) {
  %eq = icmp eq i16 %x, 123
  %r = select i1 %eq, i8 7, i8 9
  ret i8 %r
}

; CHECK-LABEL: select_ne:
; CHECK: XRA
; CHECK: XRA
; CHECK: ORA
; CHECK: J{{N?}}Z
define i16 @select_ne(i16 %x, i16 %y) {
  %ne = icmp ne i16 %x, %y
  %r = select i1 %ne, i16 1234, i16 4567
  ret i16 %r
}

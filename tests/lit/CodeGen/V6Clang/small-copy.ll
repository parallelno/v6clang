; RUN: llc -mtriple=i8080-unknown-v6clang -O2 -verify-machineinstrs < %s | FileCheck %s

declare void @llvm.memcpy.p0.p0.i16(ptr, ptr, i16, i1 immarg)
declare void @llvm.memmove.p0.p0.i16(ptr, ptr, i16, i1 immarg)
declare void @llvm.lifetime.start.p0(i64 immarg, ptr)
declare void @llvm.lifetime.end.p0(i64 immarg, ptr)

define void @copy3(ptr %dst, ptr %src) {
; CHECK-LABEL: copy3:
; CHECK:      ;APP
; CHECK-NEXT: LDAX D
; CHECK-NEXT: MOV M, A
; CHECK-NEXT: INX H
; CHECK-NEXT: INX D
; CHECK-NEXT: LDAX D
; CHECK-NEXT: MOV M, A
; CHECK-NEXT: INX H
; CHECK-NEXT: INX D
; CHECK-NEXT: LDAX D
; CHECK-NEXT: MOV M, A
; CHECK-NEXT: ;NO_APP
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 3, i1 false)
  ret void
}

define void @exchange5(ptr %left, ptr %right) {
; CHECK-LABEL: exchange5:
; CHECK:      ;APP
; CHECK-NEXT: LDAX D
; CHECK-NEXT: MOV B, M
; CHECK-NEXT: MOV M, A
; CHECK-NEXT: MOV A, B
; CHECK-NEXT: STAX D
; CHECK-NEXT: INX H
; CHECK-NEXT: INX D
; CHECK-COUNT-4: STAX D
; CHECK-NEXT: ;NO_APP
; CHECK-NOT: ;APP
; CHECK: RET
  %tmp = alloca [5 x i8]
  call void @llvm.lifetime.start.p0(i64 5, ptr %tmp)
  call void @llvm.memcpy.p0.p0.i16(ptr %tmp, ptr %left, i16 5, i1 false)
  call void @llvm.memcpy.p0.p0.i16(ptr %left, ptr %right, i16 5, i1 false)
  call void @llvm.memcpy.p0.p0.i16(ptr %right, ptr %tmp, i16 5, i1 false)
  call void @llvm.lifetime.end.p0(i64 5, ptr %tmp)
  ret void
}

; A read after the copies must still observe the saved bytes.
define i8 @observed_tmp(ptr %left, ptr %right) {
; CHECK-LABEL: observed_tmp:
; CHECK-COUNT-3: ;APP
; CHECK: RET
  %tmp = alloca [5 x i8]
  call void @llvm.memcpy.p0.p0.i16(ptr %tmp, ptr %left, i16 5, i1 false)
  call void @llvm.memcpy.p0.p0.i16(ptr %left, ptr %right, i16 5, i1 false)
  call void @llvm.memcpy.p0.p0.i16(ptr %right, ptr %tmp, i16 5, i1 false)
  %saved = load volatile i8, ptr %tmp
  ret i8 %saved
}

define void @leave_alone(ptr %dst, ptr %src, i16 %n) {
; CHECK-LABEL: leave_alone:
; CHECK-NOT: ;APP
; CHECK: {{(CALL|JMP)}} memcpy
; CHECK-NOT: ;APP
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 5, i1 true)
  call void @llvm.memmove.p0.p0.i16(ptr %dst, ptr %src, i16 5, i1 false)
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 %n, i1 false)
  call void @llvm.memcpy.p0.p0.i16(ptr %dst, ptr %src, i16 9, i1 false)
  ret void
}

; RUN: llc -march=v6clang -O2 -verify-machineinstrs < %s | FileCheck %s

; CHECK-LABEL: pages:
; CHECK-NOT: DAD
; CHECK: MVI {{[A-Z]}}, 0xa0
; CHECK-NOT: DAD
; CHECK: MVI {{[A-Z]}}, 0xc0
; CHECK-NOT: DAD
; CHECK: RET
define void @pages(i8 %value) {
entry:
  br label %loop
loop:
  %ptr = phi ptr [ inttoptr (i16 32768 to ptr), %entry ], [ %next, %loop ]
  %remaining = phi i8 [ 64, %entry ], [ %dec, %loop ]
  store volatile i8 %value, ptr %ptr
  %second = getelementptr i8, ptr %ptr, i16 8192
  store volatile i8 %value, ptr %second
  %third = getelementptr i8, ptr %ptr, i16 16384
  store volatile i8 %value, ptr %third
  %next = getelementptr i8, ptr %ptr, i16 1
  %dec = sub i8 %remaining, 1
  %done = icmp eq i8 %dec, 0
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; CHECK-LABEL: crossing:
; CHECK-NOT: MVI {{[A-Z]}}, 0xa0
; CHECK-NOT: MVI {{[A-Z]}}, 0xc0
; CHECK: RET
define void @crossing(i8 %value) {
entry:
  br label %loop
loop:
  %ptr = phi ptr [ inttoptr (i16 33023 to ptr), %entry ], [ %next, %loop ]
  %second = getelementptr i8, ptr %ptr, i16 8192
  store volatile i8 %value, ptr %second
  %third = getelementptr i8, ptr %ptr, i16 16384
  store volatile i8 %value, ptr %third
  %next = getelementptr i8, ptr %ptr, i16 1
  %done = icmp eq ptr %next, inttoptr (i16 33026 to ptr)
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; CHECK-LABEL: count_at_least_once:
; CHECK: DCX
; CHECK-NOT: SBB
; CHECK: JNZ
define void @count_at_least_once(ptr %base, i16 %limit) {
entry:
  br label %loop
loop:
  %index = phi i16 [ 0, %entry ], [ %inc, %loop ]
  %ptr = phi ptr [ %base, %entry ], [ %next, %loop ]
  %value = phi i8 [ 42, %entry ], [ %advance, %loop ]
  store volatile i8 %value, ptr %ptr
  %advance = add i8 %value, 3
  %next = getelementptr i8, ptr %ptr, i16 1
  %inc = add nuw i16 %index, 1
  %more = icmp ult i16 %inc, %limit
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

; CHECK-LABEL: read_bits:
; CHECK-NOT: DAD H
; CHECK: RLC
; CHECK-NOT: DAD H
; CHECK: RET
define i8 @read_bits(ptr %src, i8 %count) {
entry:
  br label %loop
loop:
  %state = phi i16 [ 128, %entry ], [ %next, %join ]
  %left = phi i8 [ %count, %entry ], [ %dec, %join ]
  %byte = and i16 %state, 255
  %high = lshr i16 %byte, 7
  %bit = trunc i16 %high to i8
  %shift = shl i16 %byte, 1
  %rest = and i16 %state, 127
  %empty = icmp eq i16 %rest, 0
  br i1 %empty, label %refill, label %join
refill:
  %input = load volatile i8, ptr %src
  %wide = zext i8 %input to i16
  %fresh = shl i16 %wide, 1
  %marked = or i16 %fresh, 1
  %first = lshr i8 %input, 7
  br label %join
join:
  %next = phi i16 [ %shift, %loop ], [ %marked, %refill ]
  %result = phi i8 [ %bit, %loop ], [ %first, %refill ]
  %dec = sub i8 %left, 1
  %done = icmp eq i8 %dec, 0
  br i1 %done, label %exit, label %loop
exit:
  ret i8 %result
}
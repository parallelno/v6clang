; RUN: llc -march=v6clang -O2 -disable-lsr -print-before=codegenprepare -o %t < %s 2>&1 | FileCheck %s

; Feed the target pass the post-LSR shapes directly.

target triple = "i8080-unknown-v6clang"

@buf = global [256 x i8] zeroinitializer
%point = type { i16, i16, i8 }
@points = global [16 x %point] zeroinitializer

; CHECK-LABEL: define void @copy_offset(
; CHECK: %related = phi ptr
; CHECK: store i8 %c, ptr %related
; CHECK: getelementptr i8, ptr %related, i16 1
define void @copy_offset() {
entry:
  br label %loop
loop:
  %p = phi ptr [ @buf, %entry ], [ %next, %loop ]
  %q = getelementptr i8, ptr %p, i16 128
  %next = getelementptr inbounds i8, ptr %p, i16 1
  %c = load i8, ptr %p
  store i8 %c, ptr %q
  %done = icmp eq i8 %c, 0
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; CHECK-LABEL: define i16 @length_offset(
; CHECK: %scan = phi ptr
; CHECK: load i8, ptr %scan
; CHECK: %scan.end = phi ptr
; CHECK: ptrtoint ptr %scan.end to i16
; CHECK: sub i16
define i16 @length_offset() {
entry:
  br label %loop
loop:
  %i = phi i16 [ -1, %entry ], [ %next, %loop ]
  %p = getelementptr i8, ptr @buf, i16 %i
  %q = getelementptr i8, ptr %p, i16 129
  %c = load i8, ptr %q
  %next = add i16 %i, 1
  %done = icmp eq i8 %c, 0
  br i1 %done, label %exit, label %loop
exit:
  %length = phi i16 [ %next, %loop ]
  ret i16 %length
}

; CHECK-LABEL: define void @adjacent(
; CHECK: %remaining = phi i8
; CHECK: %adjacent = getelementptr i8, ptr %p, i16 5
; CHECK: load i16, ptr %adjacent
; CHECK: sub i8 %remaining, 1
define void @adjacent(i8 %n) {
entry:
  %limit = zext i8 %n to i16
  %empty = icmp eq i16 %limit, 0
  br i1 %empty, label %exit, label %pre
pre:
  br label %loop
loop:
  %p = phi ptr [ @points, %pre ], [ %next, %latch ]
  %i = phi i16 [ 0, %pre ], [ %inc, %latch ]
  %inc = add nuw i16 %i, 1
  %next = getelementptr inbounds %point, ptr %p, i16 1
  %q = getelementptr i8, ptr %p, i16 5
  %v = load i16, ptr %q
  %swap = icmp slt i16 %v, 0
  br i1 %swap, label %store, label %latch
store:
  store i16 %v, ptr %p
  br label %latch
latch:
  %more = icmp ult i16 %inc, %limit
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

; With no entry guard a zero bound must run once, not 256 times.
; CHECK-LABEL: define void @unguarded(
; CHECK-NOT: %remaining
; CHECK: ret void
define void @unguarded(i8 %n) {
entry:
  %limit = zext i8 %n to i16
  br label %loop
loop:
  %i = phi i16 [ 0, %entry ], [ %inc, %loop ]
  store volatile i8 1, ptr @buf
  %inc = add i16 %i, 1
  %more = icmp ult i16 %inc, %limit
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

; CHECK-LABEL: define void @backwards(
; CHECK: %reverse.field = phi ptr
; CHECK: load i8, ptr %reverse.field
; CHECK: getelementptr %point, ptr %reverse.field, i16 -1
define void @backwards() {
entry:
  br label %loop
loop:
  %i = phi i16 [ 0, %entry ], [ %inc, %loop ]
  %rev = xor i16 %i, 15
  %p = getelementptr inbounds [16 x %point], ptr @points, i16 0, i16 %rev, i32 2
  %c = load i8, ptr %p
  %out = getelementptr i8, ptr @buf, i16 %i
  store i8 %c, ptr %out
  %inc = add nuw nsw i16 %i, 1
  %done = icmp eq i16 %inc, 16
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; A single byte counts up, and both associations of the same three
; wrapping terms use one sum. The initial word increment is the index.
; CHECK-LABEL: define i16 @paired_counters(
; CHECK: %count = phi i8 [ 0, %entry ]
; CHECK-NOT: %previous = phi
; CHECK: [[INDEX:%.*]] = zext i8 %count to i16
; CHECK: %used = add i16 %a, %bc
; CHECK-NOT: %again =
; CHECK: %out = add i16 %used, [[INDEX]]
; CHECK: icmp eq i8 %tick, 32
define i16 @paired_counters(i16 %a, i16 %b, i16 %c) {
entry:
  br label %loop
loop:
  %count = phi i8 [ 32, %entry ], [ %tick, %loop ]
  %previous = phi i16 [ -1, %entry ], [ %next, %loop ]
  %bc = add i16 %b, %c
  %used = add i16 %a, %bc
  %ab = add i16 %a, %b
  %again = add i16 %ab, %c
  %partial = add i16 %previous, %again
  %out = add i16 %partial, 1
  %next = add i16 %previous, 1
  %tick = add i8 %count, -1
  %done = icmp eq i8 %tick, 0
  br i1 %done, label %exit, label %loop
exit:
  %result = xor i16 %out, %used
  ret i16 %result
}

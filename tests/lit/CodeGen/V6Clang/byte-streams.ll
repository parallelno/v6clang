; RUN: llc -march=v6clang -O2 -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=i8080-unknown-v6clang -start-after=virtregrewriter -v6clang-disable-spill-forwarding %S/Inputs/patch-byte.mir -o - | FileCheck %S/Inputs/patch-byte.mir
; RUN: llc -mtriple=i8080-unknown-v6clang -start-after=virtregrewriter %S/Inputs/patch-byte.mir -o - | FileCheck %S/Inputs/patch-byte.mir --check-prefix=FORWARD
; RUN: llc -mtriple=i8080-unknown-v6clang -start-after=block-placement -verify-machineinstrs %S/Inputs/loop-constants.mir -o - | FileCheck %S/Inputs/loop-constants.mir

target triple = "i8080-unknown-v6clang"

@a = dso_local global [1024 x i8] zeroinitializer
@b = dso_local global [1024 x i8] zeroinitializer

; Both the low- and high-byte endpoint checks branch back after the MVI.
; CHECK-LABEL: sum_bytes:
; CHECK: MVI B, 0
; CHECK-NEXT: [[SUM:\.LBB[0-9_]+]]:
; CHECK: LDAX D
; CHECK-NEXT: MOV C, A
; CHECK-NEXT: DAD B
; CHECK: JNZ [[SUM]]
; CHECK: JNZ [[SUM]]
define i16 @sum_bytes() {
entry:
  br label %loop
loop:
  %i = phi i16 [0, %entry], [%next, %loop]
  %sum = phi i16 [0, %entry], [%out, %loop]
  %p = getelementptr i8, ptr @a, i16 %i
  %v = load i8, ptr %p
  %wide = zext i8 %v to i16
  %out = add i16 %sum, %wide
  %next = add nuw i16 %i, 1
  %done = icmp eq i16 %next, 256
  br i1 %done, label %exit, label %loop
exit:
  ret i16 %out
}

; CHECK-LABEL: offset_fill:
; CHECK: LXI H, a+100
; CHECK: MVI [[FILL:[BCDE]]], 7
; CHECK: MVI [[COUNT:[BCDE]]], 0x4b
; CHECK: [[GROUP:\.LBB[0-9_]+]]:
; CHECK-COUNT-4: MOV M, [[FILL]]
; CHECK-NEXT: INX H
; CHECK-NEXT: DCR [[COUNT]]
; CHECK-NEXT: JNZ [[GROUP]]
; CHECK-NOT: a+400
; CHECK: RET
define void @offset_fill() {
entry:
  br label %loop
loop:
  %i = phi i16 [100, %entry], [%next, %loop]
  %p = getelementptr i8, ptr @a, i16 %i
  store i8 7, ptr %p
  %next = add i16 %i, 1
  %done = icmp eq i16 %next, 400
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

@wide = dso_local global [2056 x i8] zeroinitializer

; CHECK-LABEL: full_counter:
; CHECK: MVI [[FULL:[BCDE]]], 0
; CHECK-COUNT-8: MOV M,
; CHECK: DCR [[FULL]]
; CHECK-NEXT: JNZ
define void @full_counter() {
entry:
  br label %loop
loop:
  %index = phi i16 [0, %entry], [%next, %loop]
  %addr = getelementptr i8, ptr @wide, i16 %index
  store i8 7, ptr %addr
  %next = add i16 %index, 1
  %done = icmp eq i16 %next, 2048
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; CHECK-LABEL: too_many_groups:
; CHECK-COUNT-8: MOV M,
; CHECK-NOT: DCR
; CHECK: wide+2056
; CHECK: wide+2056
define void @too_many_groups() {
entry:
  br label %loop
loop:
  %index = phi i16 [0, %entry], [%next, %loop]
  %addr = getelementptr i8, ptr @wide, i16 %index
  store i8 7, ptr %addr
  %next = add i16 %index, 1
  %done = icmp eq i16 %next, 2056
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; CHECK-LABEL: dynamic_fill:
; CHECK: INX H
; CHECK-NEXT: DCR
; CHECK-NEXT: JNZ [[BODY:\.LBB[0-9_]+]]
; CHECK: DCR
; CHECK-NEXT: JNZ [[BODY]]
define void @dynamic_fill(ptr %base, i8 %v, i16 %n) {
entry:
  br label %loop
loop:
  %p = phi ptr [%base, %entry], [%next, %loop]
  %count = phi i16 [%n, %entry], [%dec, %loop]
  store i8 %v, ptr %p
  %next = getelementptr i8, ptr %p, i16 1
  %dec = add i16 %count, -1
  %done = icmp eq i16 %dec, 0
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; Keep the unsigned index test but materialize the base only once.
; CHECK-LABEL: mark:
; CHECK: LXI {{.}}, a
; CHECK: .LBB{{[0-9_]+}}:
; CHECK-NOT: LXI {{.}}, a
; CHECK: STAX
; CHECK-NEXT: DAD B
; CHECK-NEXT: XCHG
; CHECK-NEXT: DAD B
; CHECK-NEXT: XCHG
; CHECK: MVI A, 3
; CHECK-NEXT: CMP H
; CHECK-NEXT: JNC
define void @mark(i16 %start, i16 %step) {
entry:
  br label %loop
loop:
  %i = phi i16 [%start, %entry], [%next, %loop]
  %p = getelementptr i8, ptr @a, i16 %i
  store i8 0, ptr %p
  %next = add i16 %i, %step
  %more = icmp ult i16 %next, 1024
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

; CHECK-LABEL: update:
; CHECK: LDAX
; CHECK: ADD M
; CHECK-NEXT: MOV M, A
define void @update(i8 %n) {
entry:
  br label %loop
loop:
  %p = phi ptr [@a, %entry], [%pn, %loop]
  %q = phi ptr [@b, %entry], [%qn, %loop]
  %c = phi i8 [%n, %entry], [%cn, %loop]
  %x = load i8, ptr %p
  store volatile i8 %x, ptr inttoptr (i16 -2046 to ptr)
  %y = load i8, ptr %q
  %sum = add i8 %x, %y
  store i8 %sum, ptr %q
  %pn = getelementptr i8, ptr %p, i16 256
  %qn = getelementptr i8, ptr %q, i16 256
  %cn = add i8 %c, -1
  %done = icmp eq i8 %cn, 0
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; CHECK-LABEL: shift_sign:
; CHECK: ADD A
; CHECK-NEXT: JNC
; CHECK: XRI 7
define i8 @shift_sign(i8 %x, i8 %y) {
  %v = xor i8 %x, %y
  %sign = icmp slt i8 %v, 0
  %shift = shl i8 %v, 1
  %adjusted = xor i8 %shift, 7
  %result = select i1 %sign, i8 %adjusted, i8 %shift
  %next = add i8 %result, 1
  ret i8 %next
}

; An odd step wraps once per page, not once per buffer.
; CHECK-LABEL: pages:
; CHECK: MVI [[PAGES:[BCDE]]], 4
; CHECK: MOV M, A
; CHECK-NEXT: INX H
; CHECK-NEXT: ADI 7
; CHECK-NEXT: JNZ [[PAGE:\.LBB[0-9_]+]]
; CHECK: DCR [[PAGES]]
; CHECK-NEXT: JNZ [[PAGE]]
define void @pages() {
entry:
  br label %loop
loop:
  %v = phi i8 [0, %entry], [%vn, %loop]
  %i = phi i16 [0, %entry], [%in, %loop]
  %p = getelementptr i8, ptr @a, i16 %i
  store i8 %v, ptr %p
  %vn = add i8 %v, 7
  %in = add i16 %i, 1
  %done = icmp eq i16 %in, 1024
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; CHECK-LABEL: masked:
; CHECK: ADD A
; CHECK-NEXT: ADD A
; CHECK-NEXT: ADD {{[BCDEHL]}}
; CHECK-NOT: DAD H
; CHECK: JNZ
define void @masked() {
entry:
  br label %loop
loop:
  %i = phi i16 [0, %entry], [%next, %loop]
  %lo = and i16 %i, 255
  %mul = mul i16 %lo, 5
  %next = add i16 %mul, 1
  %idx = and i16 %next, 255
  %p = getelementptr i8, ptr @a, i16 %idx
  store i8 3, ptr %p
  %done = icmp eq i16 %idx, 0
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; CHECK-LABEL: nested:
; CHECK: LXI H, a
; CHECK: XRA M
; CHECK-NOT: PUSH
; CHECK: INX H
; CHECK-NEXT: DCR
; CHECK-NEXT: JNZ
define i8 @nested() {
entry:
  br label %outer
outer:
  %i = phi i16 [0, %entry], [%in, %latch]
  %v = phi i8 [0, %entry], [%vn, %latch]
  %p = getelementptr i8, ptr @a, i16 %i
  %x = load i8, ptr %p
  %start = xor i8 %v, %x
  br label %inner
inner:
  %n = phi i8 [8, %outer], [%dec, %inner]
  %acc = phi i8 [%start, %outer], [%vn, %inner]
  %vn = add i8 %acc, 3
  %dec = add i8 %n, -1
  %stop = icmp eq i8 %dec, 0
  br i1 %stop, label %latch, label %inner
latch:
  %in = add i16 %i, 1
  %done = icmp eq i16 %in, 64
  br i1 %done, label %exit, label %outer
exit:
  ret i8 %vn
}

; The low half of HL holds the zero extension byte across iterations.
; With A live and the address in BC, the immediate store must preserve L.
; CHECK-LABEL: masked_store:
; CHECK: ADI 3
; CHECK: PUSH H
; CHECK: DAD D
; CHECK-NOT: POP H
; CHECK: MVI M, 3
; CHECK-NEXT: POP H
; CHECK: JNZ
define void @masked_store() {
entry:
  br label %loop
loop:
  %i = phi i16 [0, %entry], [%next, %loop]
  %lo = and i16 %i, 255
  %mul = mul i16 %lo, 9
  %next = add i16 %mul, 3
  %idx = and i16 %next, 255
  %p = getelementptr i8, ptr @a, i16 %idx
  store i8 3, ptr %p
  %done = icmp eq i16 %idx, 0
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; A direct store preserves the carry from the shift.
; CHECK-LABEL: shift_store:
; CHECK: ADD A
; CHECK-NEXT: STA b
; CHECK-NEXT: J{{N?}}C
define void @shift_store(ptr %p) {
  %x = load i8, ptr %p
  %s = shl i8 %x, 1
  store i8 %s, ptr @b
  %sign = icmp slt i8 %x, 0
  br i1 %sign, label %yes, label %no
yes:
  store volatile i8 1, ptr %p
  ret void
no:
  store volatile i8 2, ptr %p
  ret void
}

; Two fields accessed in different blocks should share one running base.
; CHECK-LABEL: fields:
; CHECK: LXI {{.}}, a
; CHECK-NOT: LXI {{.}}, a{{$}}
; CHECK: RET
define i16 @fields() {
entry:
  br label %loop
loop:
  %i = phi i16 [0, %entry], [%next, %latch]
  %sum = phi i16 [0, %entry], [%out, %latch]
  %base = getelementptr i8, ptr @a, i16 %i
  %tag = getelementptr i8, ptr %base, i16 4
  %v = load i8, ptr %tag
  %skip = icmp eq i8 %v, 0
  br i1 %skip, label %latch, label %add
add:
  %again = getelementptr i8, ptr @a, i16 %i
  %x = load i16, ptr %again, align 1
  %updated = add i16 %sum, %x
  br label %latch
latch:
  %out = phi i16 [%sum, %loop], [%updated, %add]
  %next = add i16 %i, 5
  %done = icmp eq i16 %next, 80
  br i1 %done, label %exit, label %loop
exit:
  ret i16 %out
}

; The entry guard and nuw make a borrow equivalent to reaching the limit.
; CHECK-LABEL: bounded_mark:
; CHECK: STAX D
; CHECK: DAD B
; CHECK: SUB C
; CHECK: SBB B
; CHECK-NEXT: MOV H, A
; CHECK-NEXT: JNC
define void @bounded_mark(i16 %step) {
entry:
  %ok = icmp ult i16 %step, 512
  br i1 %ok, label %pre, label %exit
pre:
  %start = shl nuw i16 %step, 1
  br label %loop
loop:
  %i = phi i16 [%start, %pre], [%in, %loop]
  %p = getelementptr i8, ptr @a, i16 %i
  store i8 0, ptr %p
  %in = add nuw i16 %i, %step
  %more = icmp ult i16 %in, 1024
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

; CHECK-LABEL: rotate_bytes:
; CHECK: MVI {{.}}, 0x40
; CHECK-COUNT-4: XRA M
; CHECK-NEXT: INX H
; CHECK-NEXT: RLC
; CHECK-NEXT: DCR
; CHECK-NEXT: JNZ
define i8 @rotate_bytes() {
entry:
  br label %loop
loop:
  %i = phi i16 [0, %entry], [%in, %loop]
  %v = phi i8 [90, %entry], [%vn, %loop]
  %p = getelementptr i8, ptr @a, i16 %i
  %x = load i8, ptr %p
  %y = xor i8 %v, %x
  %vn = call i8 @llvm.fshl.i8(i8 %y, i8 %y, i8 1)
  %in = add i16 %i, 1
  %done = icmp eq i16 %in, 256
  br i1 %done, label %exit, label %loop
exit:
  ret i8 %vn
}
declare i8 @llvm.fshl.i8(i8, i8, i8)

; CHECK-LABEL: no_unroll:
; CHECK: ADI 2
; CHECK-NOT: ADI 2
; CHECK: JNZ
define void @no_unroll() {
entry:
  br label %loop
loop:
  %v = phi i8 [0, %entry], [%vn, %loop]
  %i = phi i16 [0, %entry], [%in, %loop]
  %p = getelementptr i8, ptr @b, i16 %i
  store i8 %v, ptr %p
  %vn = add i8 %v, 2
  %in = add i16 %i, 1
  %done = icmp eq i16 %in, 256
  br i1 %done, label %exit, label %loop, !llvm.loop !0
exit:
  ret void
}
!0 = distinct !{!0, !1}
!1 = !{!"llvm.loop.unroll.disable"}

; Both word recurrences fit in bytes, but the stored words keep their
; original little-endian layout. The last byte follows without a rebase.
; CHECK-LABEL: records:
; CHECK: LXI H, a
; CHECK-NOT: SHLD
; CHECK: MOV M, {{.}}
; CHECK-NEXT: INX H
; CHECK-NEXT: MVI M, 0
; CHECK-NEXT: INX H
; CHECK-NEXT: MOV M, {{.}}
; CHECK-NEXT: INX H
; CHECK-NEXT: MVI M, 0
; CHECK-NEXT: INX H
; CHECK-NEXT: MOV M, {{.}}
; CHECK-NEXT: INX H
define void @records() {
entry:
  br label %loop
loop:
  %p = phi ptr [@a, %entry], [%pn, %loop]
  %i = phi i8 [0, %entry], [%in, %loop]
  %x = phi i16 [0, %entry], [%xn, %loop]
  %y = phi i16 [40, %entry], [%yn, %loop]
  store i16 %x, ptr %p, align 1
  %q = getelementptr i8, ptr %p, i16 2
  store i16 %y, ptr %q, align 1
  %c = and i8 %i, 7
  %r = getelementptr i8, ptr %p, i16 4
  store i8 %c, ptr %r
  %yn = add nsw i16 %y, -1
  %pn = getelementptr i8, ptr %p, i16 5
  %in = add nuw i8 %i, 1
  %xn = add nuw i16 %x, 5
  %done = icmp eq i16 %yn, 24
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; The fourth stored value is 259, so the high byte cannot be constant zero.
; CHECK-LABEL: wide_values:
; CHECK-NOT: MVI M, 0
; CHECK: JNZ
define void @wide_values() {
entry:
  br label %loop
loop:
  %p = phi ptr [@a, %entry], [%pn, %loop]
  %v = phi i16 [250, %entry], [%vn, %loop]
  store i16 %v, ptr %p, align 1
  %pn = getelementptr i8, ptr %p, i16 2
  %vn = add nuw i16 %v, 3
  %done = icmp eq i16 %vn, 298
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

// RUN: clang -target i8080-unknown-v6clang -O2 -mllvm -verify-machineinstrs -S %s -o - | FileCheck %s

#include <string.h>

typedef unsigned char byte;

// CHECK-LABEL: delta:
// CHECK: SUB B
// CHECK-NEXT: MOV L, A
// CHECK-NEXT: SBB A
// CHECK-NEXT: MOV H, A
unsigned delta(byte x, byte y) { return (unsigned)x - y; }

// CHECK-LABEL: mask:
// CHECK: CMP B
// CHECK-NEXT: SBB A
// CHECK-NEXT: RET
byte mask(byte x, byte y) { return -(x < y); }

// CHECK-LABEL: inverted:
// CHECK: CMP B
// CHECK-NEXT: SBB A
// CHECK-NEXT: CMA
// CHECK-NEXT: ANI 1
byte inverted(byte x, byte y) { return x >= y; }

extern byte page[256] __attribute__((aligned(256)));
extern byte unaligned[256];

// CHECK-LABEL: lookup:
// CHECK: MOV L, A
// CHECK-NEXT: MVI H, >(page)
// CHECK-NEXT: MOV A, M
byte lookup(byte i) { return page[i]; }

// CHECK-LABEL: fixed:
// CHECK: MOV L, A
// CHECK-NEXT: MVI H, 0x7b
// CHECK-NEXT: MOV A, M
byte fixed(byte i) { return ((byte *)0x7b00)[i]; }

// CHECK-LABEL: ordinary:
// CHECK-NOT: >(unaligned)
// CHECK: DAD
byte ordinary(byte i) { return unaligned[i]; }

// CHECK-LABEL: copy_bytes:
// CHECK: RZ
// CHECK: DCX B
// CHECK-NEXT: INR B
// CHECK-NEXT: INR C
// CHECK: [[LOOP:\.LBB[0-9_]+]]:
// CHECK: LDAX D
// CHECK-NEXT: MOV M, A
// CHECK-NEXT: INX H
// CHECK-NEXT: INX D
// CHECK-NEXT: DCR C
// CHECK-NEXT: JNZ [[LOOP]]
// CHECK: DCR B
// CHECK-NEXT: JNZ [[LOOP]]
void copy_bytes(byte *dst, const byte *src, unsigned n) {
    while (n--)
        *dst++ = *src++;
}

// The caller must see both the return value and the memory written by memcpy.
// CHECK-LABEL: copy_first:
// CHECK: CALL memcpy
// CHECK: MOV A, M
// CHECK: RET
byte copy_first(byte *dst, const byte *src, unsigned n) {
    return *(byte *)memcpy(dst, src, n);
}

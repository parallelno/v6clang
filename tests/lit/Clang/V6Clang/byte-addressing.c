// RUN: clang -target i8080-unknown-v6clang -O2 -mllvm -verify-machineinstrs -S %s -o - | FileCheck %s --check-prefixes=CHECK,PAGE
// RUN: clang -target i8080-unknown-v6clang -Os -mllvm -verify-machineinstrs -S %s -o - | FileCheck %s --check-prefix=PAGE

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

extern unsigned words[128] __attribute__((aligned(256)));
extern byte *tiles[128] __attribute__((aligned(256)));
extern unsigned wider[256] __attribute__((aligned(256)));
extern unsigned plain[128];

// PAGE-LABEL: masked_byte:
// PAGE: ANI 0x1f
// PAGE-NEXT: MOV L, A
// PAGE-NEXT: MVI H, >(page)
byte masked_byte(byte i) { return page[i & 31]; }

// PAGE-LABEL: low_byte:
// PAGE-NOT: DAD
// PAGE: MVI H, >(page)
byte low_byte(unsigned i) { return page[i & 255]; }

// PAGE-LABEL: masked_word:
// PAGE-NOT: ANI
// PAGE: ADD A
// PAGE-NEXT: MOV L, A
// PAGE-NEXT: MVI H, >(words)
// PAGE-NOT: DAD
// PAGE: RET
unsigned masked_word(byte i) { return words[i & 127]; }

// PAGE-LABEL: narrower_table:
// PAGE: ANI 0x3f
// PAGE-NEXT: ADD A
// PAGE-NEXT: MOV L, A
// PAGE-NEXT: MVI H, >(words)
unsigned narrower_table(byte i) { return words[i & 63]; }

// PAGE-LABEL: wide_index:
// PAGE: ADD A
// PAGE-NEXT: MOV L, A
// PAGE-NEXT: MVI H, >(words)
unsigned wide_index(unsigned i) { return words[i & 127]; }

// PAGE-LABEL: tile_pointer:
// PAGE: ADD A
// PAGE-NEXT: MOV L, A
// PAGE-NEXT: MVI H, >(tiles)
byte *tile_pointer(byte i) { return tiles[i & 127]; }

// PAGE-LABEL: fixed_word:
// PAGE: ADD A
// PAGE-NEXT: MOV L, A
// PAGE-NEXT: MVI H, 0x70
unsigned fixed_word(byte i) { return ((unsigned *)0x7000)[i & 127]; }

// PAGE-LABEL: spans_pages:
// PAGE-NOT: >(wider)
// PAGE: DAD H
unsigned spans_pages(byte i) { return wider[i]; }

// PAGE-LABEL: unaligned_word:
// PAGE-NOT: >(plain)
// PAGE: LXI {{[BDH]}}, plain
unsigned unaligned_word(byte i) { return plain[i & 127]; }

extern volatile byte halves[2][128] __attribute__((aligned(256)));
extern volatile unsigned banks[2][64] __attribute__((aligned(256)));

// PAGE-LABEL: upper_byte:
// PAGE-NOT: ANI
// PAGE: ORI 0x80
// PAGE-NEXT: MOV L, A
// PAGE-NEXT: MVI H, >(halves)
// PAGE-NEXT: MOV A, M
byte upper_byte(byte i) { return halves[1][i & 127]; }

// PAGE-LABEL: upper_store:
// PAGE: ORI 0x80
// PAGE-NEXT: MOV L, A
// PAGE-NEXT: MVI H, >(halves)
// PAGE-NEXT: MOV M, B
void upper_store(byte i, byte v) { halves[1][i & 127] = v; }

// PAGE-LABEL: biased_imm:
// PAGE: ANI 0x1f
// PAGE-NEXT: ADI 0x11
// PAGE-NEXT: MOV L, A
// PAGE-NEXT: MVI H, >(halves)
// PAGE-NEXT: MVI M, 0x2a
void biased_imm(byte i) { halves[0][17 + (i & 31)] = 42; }

// PAGE-LABEL: upper_word:
// PAGE: ADD A
// PAGE-NEXT: ORI 0x80
// PAGE-NEXT: MOV E, A
// PAGE-NEXT: MVI D, >(banks)
// PAGE-NOT: PUSH
// PAGE: MOV M, E
// PAGE-NEXT: INX H
// PAGE-NEXT: MOV M, D
// PAGE-NEXT: XCHG
// PAGE-NEXT: RET
unsigned upper_word(byte i, unsigned v) {
    banks[1][i & 63] = v;
    return v;
}

// PAGE-LABEL: store_word:
// PAGE: ADD A
// PAGE-NEXT: MOV E, A
// PAGE-NEXT: MVI D, >(words)
// PAGE-NEXT: XCHG
// PAGE-NEXT: MOV M, E
// PAGE-NEXT: INX H
// PAGE-NEXT: MOV M, D
// PAGE-NEXT: RET
void store_word(byte i, unsigned v) { words[i & 127] = v; }

// PAGE-LABEL: biased_word:
// PAGE: ANI 0x1f
// PAGE-NEXT: ADD A
// PAGE-NEXT: ADI 0x10
// PAGE-NEXT: MOV E, A
// PAGE-NEXT: MVI D, >(words)
void biased_word(byte i, unsigned v) { words[8 + (i & 31)] = v; }

// PAGE-LABEL: flat_upper:
// PAGE: ORI 0x80
// PAGE-NEXT: MOV L, A
// PAGE-NEXT: MVI H, >(page)
byte flat_upper(byte i) { return page[128 + (i & 127)]; }

extern byte pages[2][256] __attribute__((aligned(256)));

// PAGE-LABEL: next_page:
// PAGE-NOT: >(pages)
// PAGE: LXI {{[BDH]}}, pages+256
byte next_page(byte i) { return pages[1][i & 31]; }

// PAGE-LABEL: fixed_upper:
// PAGE: ORI 0x80
// PAGE-NEXT: MOV L, A
// PAGE-NEXT: MVI H, 0x70
// PAGE-NEXT: MOV M, B
void fixed_upper(byte i, byte v) { ((volatile byte *)0x7080)[i & 127] = v; }

// PAGE-LABEL: crossing_byte:
// PAGE: LXI {{[BDH]}}, 0x7081
// PAGE: DAD
void crossing_byte(byte i, byte v) { ((volatile byte *)0x7081)[i & 127] = v; }

// PAGE-LABEL: crossing_word:
// PAGE: DAD H
void crossing_word(byte i, unsigned v) { ((volatile unsigned *)0x7081)[i & 63] = v; }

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

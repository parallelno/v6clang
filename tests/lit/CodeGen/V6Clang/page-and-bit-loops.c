// RUN: clang -target i8080-unknown-v6clang -O2 -mllvm -verify-machineinstrs -S %s -o - | FileCheck %s

unsigned char stream[256];

// CHECK-LABEL: read_stream:
// CHECK-NOT: RLC
// CHECK: ADD{{[ \t]+}}A
// CHECK-NEXT: STA
// CHECK-NEXT: JNZ
// CHECK: ADD{{[ \t]+}}A
// CHECK-NEXT: INR{{[ \t]+}}A
// CHECK-NOT: RLC
// CHECK: JC
unsigned read_stream(void) {
  unsigned char state = 128, offset = 0;
  unsigned total = 0;
  for (unsigned index = 0; index < 512; ++index) {
    unsigned char top = state >> 7;
    state <<= 1;
    if (!state) {
      unsigned char byte = stream[offset++];
      top = byte >> 7;
      state = (byte << 1) | 1;
    }
    if (top)
      total += index;
  }
  return total;
}

// CHECK-LABEL: sum_pages:
// CHECK-NOT: SHLD
// CHECK: DAD
// CHECK-NOT: SHLD
// CHECK: DAD
// CHECK-NOT: SHLD
// CHECK: DAD
// CHECK-NOT: SHLD
// CHECK: DAD
// CHECK-NOT: SHLD
// CHECK: RET
unsigned sum_pages(void) {
  volatile unsigned char *cursor = (volatile unsigned char *)0x8040;
  unsigned total = 0;
  for (unsigned char remaining = 64; remaining; --remaining) {
    --cursor;
    total += cursor[0] + cursor[0x2000] + cursor[0x4000] + cursor[0x6000];
  }
  return total;
}
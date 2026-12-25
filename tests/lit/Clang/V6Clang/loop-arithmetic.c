// RUN: clang -target i8080-unknown-v6clang -O2 -mllvm -verify-machineinstrs -S %s -o - | FileCheck %s
// RUN: clang -target i8080-unknown-v6clang -Os -mllvm -verify-machineinstrs -S %s -o - | FileCheck %s

// CHECK-LABEL: sum:
// CHECK: SHLD [[TOTAL:[^ ]+]]
// CHECK: LHLD [[TOTAL]]
// CHECK-NEXT: DAD [[PAIR:[BD]]]
// CHECK-NEXT: SHLD [[TOTAL]]
// CHECK-NEXT: INX [[PAIR]]
// CHECK-NEXT: CMP {{[CE]}}
// CHECK-NEXT: JNZ
// CHECK: LHLD [[TOTAL]]
// CHECK-NEXT: RET
unsigned sum(void) {
  volatile unsigned total = 9;
  for (unsigned i = 3; i < 194; i++)
    total += i;
  return total;
}

// CHECK-LABEL: periodic:
// CHECK: SHLD [[ACC:[^ ]+]]
// CHECK-NOT: CALL
// CHECK: CALL __v6clang_udiv_small
// CHECK: LHLD [[ACC]]
// CHECK: SHLD [[ACC]]
// CHECK-NOT: CALL
// CHECK: LHLD [[ACC]]
// CHECK-NEXT: RET
unsigned periodic(void) {
  volatile unsigned total = 0;
  for (unsigned i = 1; i < 100; i++)
    total += i * i / (i % 7 + 1);
  return total;
}

// CHECK-LABEL: bounded:
// CHECK: __v6clang_udiv_small
unsigned bounded(unsigned x, unsigned y) { return x / ((y & 127) + 1); }

// CHECK-LABEL: possible_zero:
// CHECK: __udivhi3
unsigned possible_zero(unsigned x, unsigned y) { return x / (y & 127); }

// CHECK-LABEL: larger:
// CHECK: __udivhi3
unsigned larger(unsigned x, unsigned y) { return x / ((y & 255) + 1); }

// CHECK-LABEL: signed_div:
// CHECK: __divhi3
int signed_div(int x, int y) { return x / ((y & 127) + 1); }

// CHECK-LABEL: wrapping:
// CHECK: __udivhi3
unsigned wrapping(void) {
  volatile unsigned total = 0;
  for (unsigned i = 240; i < 270; i++)
    total += (unsigned char)i % 7;
  return total;
}

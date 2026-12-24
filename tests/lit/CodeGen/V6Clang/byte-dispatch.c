// RUN: clang -target i8080-unknown-v6clang -O2 -mllvm -verify-machineinstrs -S %s -o - | FileCheck %s
// RUN: clang -target i8080-unknown-v6clang -Os -mllvm -verify-machineinstrs -S %s -o - | FileCheck %s

// CHECK-LABEL: dense:
// CHECK: ANI 7
// CHECK: CPI 3
// CHECK: CPI 5
// CHECK-NOT: CPI 4
// CHECK-NOT: CPI 2
// CHECK-NOT: CPI 5
// CHECK: CPI 6
unsigned dense(const unsigned char *data, unsigned state) {
  for (unsigned char index = 0; index < 16; ++index) {
    switch (data[index] & 7) {
    case 0: state += index; break;
    case 1: state ^= 1234; break;
    case 2: state += 49; break;
    case 3: state >>= 1; break;
    case 4: state -= index; break;
    case 5: state ^= index; break;
    case 6: state <<= 1; break;
    default: ++state; break;
    }
  }
  return state;
}

// CHECK-LABEL: sparse:
// CHECK: CPI 0x83
// CHECK-NEXT: JZ
// CHECK: CPI 4
// CHECK-NEXT: JNZ [[DEFAULT:[.A-Za-z0-9_]+]]
// CHECK: CPI 2
// CHECK-NEXT: JC
// CHECK: CPI 9
// CHECK-NEXT: JNZ [[DEFAULT]]
// CHECK: [[DEFAULT]]:
// CHECK: RET
unsigned sparse(unsigned char selector, unsigned state) {
  switch (selector) {
  case 3: return state + 5;
  case 4: return state ^ 32;
  case 6: return state >> 1;
  case 7: case 8: return state - 1;
  case 9: return state << 1;
  case 131: return state + 7;
  default: return state ^ 255;
  }
}
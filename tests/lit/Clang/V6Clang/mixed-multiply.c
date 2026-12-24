// RUN: clang -target i8080-unknown-v6clang -O2 -S %s -o - | FileCheck %s

// CHECK-LABEL: signed_product:
// CHECK: __v6clang_mul_s8
unsigned signed_product(unsigned x, signed char y) { return x * y; }

// CHECK-LABEL: masked_product:
// CHECK: __v6clang_mul_u8
unsigned masked_product(unsigned x, unsigned y) { return (x & 63) * y; }

// CHECK-LABEL: full_product:
// CHECK: __mulhi3
unsigned full_product(unsigned x, unsigned y) { return (x & 511) * y; }

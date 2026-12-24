// RUN: clang -target i8080-unknown-v6clang -O2 -mllvm -verify-machineinstrs -S %s -o - | FileCheck %s
// RUN: clang -target i8080-unknown-v6clang -Os -mllvm -verify-machineinstrs -S %s -o - | FileCheck %s
// RUN: clang -target i8080-unknown-v6clang -O2 -mllvm -mv6clang-no-spill-patched-reload -S %s -o - | FileCheck %s --check-prefix=OFF
// RUN: clang -target i8080-unknown-v6clang -O2 -g -c %s -o %t.o -mllvm -print-before=v6clang-loadstore-opt -mllvm -filter-print-funcs=byte_limit 2>&1 | FileCheck %s --check-prefix=DEBUG

extern int values[512];

// CHECK-LABEL: byte_limit:
// CHECK: XRA L
// CHECK-NEXT: MOV L, A
// CHECK-NEXT: STA [[BOUND:[.A-Za-z0-9_]+]]+1
// CHECK: MOV A, C
// CHECK-NEXT: [[BOUND]]:
// CHECK-NEXT: SUI 0
// CHECK-NEXT: MOV A, B
// CHECK-NEXT: SBI 0
// CHECK-NEXT: JC
// OFF-LABEL: byte_limit:
// OFF-NOT: .LLo61_
// OFF: RET
// DEBUG-LABEL: Machine code for function byte_limit:
// DEBUG-NOT: SUI
// DEBUG: SBBr
// DEBUG-NOT: SUI
// DEBUG: JC %bb.
void byte_limit(void) {
  for (unsigned pass = 0; pass < 31; ++pass)
    for (unsigned index = 0; index < (pass ^ 31); ++index)
      if (values[index] > values[index + 1]) {
        int saved = values[index];
        values[index] = values[index + 1];
        values[index + 1] = saved;
      }
}

// CHECK-LABEL: word_limit:
// CHECK-NOT: SUI 0
// CHECK: SBB
// CHECK: JC
// CHECK: RET
void word_limit(unsigned limit) {
  for (unsigned pass = 0; pass < 31; ++pass)
    for (unsigned index = 0; index < (pass ^ limit); ++index)
      if (values[index] > values[index + 1]) {
        int saved = values[index];
        values[index] = values[index + 1];
        values[index + 1] = saved;
      }
}
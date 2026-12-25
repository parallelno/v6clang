// RUN: clang -target i8080-unknown-v6clang -O2 -mllvm -verify-machineinstrs -S %s -o - | FileCheck %s
// RUN: clang -target i8080-unknown-v6clang -Os -mllvm -verify-machineinstrs -c %s -o %t.o
// RUN: clang -target i8080-unknown-v6clang -O2 -mllvm -v6clang-disable-acc-planning -S %s -o - | FileCheck %s --check-prefix=OFF

unsigned char marks[768];

// CHECK-LABEL: mark_multiples:
// CHECK: JC
// CHECK: LXI H, marks
// CHECK: DAD [[STEP:[BD]]]
// CHECK-NEXT: DAD [[STEP]]
// CHECK-NEXT: MVI A, <(marks+767)
// CHECK-NEXT: SUB L
// CHECK-NEXT: MOV {{[CE]}}, A
// CHECK-NEXT: MVI A, >(marks+767)
// CHECK-NEXT: SBB H
// CHECK-NEXT: MOV {{[BD]}}, A
// CHECK: JNC
// OFF-LABEL: mark_multiples:
// OFF-NOT: marks+767
// OFF: RET
__attribute__((noinline)) int mark_multiples(void) {
  int count = 0;
  for (int step = 2; step < 768; ++step) {
    if (!marks[step])
      continue;
    ++count;
    for (int index = step + step; index < 768; index += step)
      marks[index] = 0;
  }
  return count;
}

// CHECK-LABEL: variable_start:
// CHECK-NOT: marks+767
// CHECK: RET
void variable_start(unsigned start, unsigned step) {
  for (unsigned index = start; index < 768; index += step)
    marks[index] = 0;
}
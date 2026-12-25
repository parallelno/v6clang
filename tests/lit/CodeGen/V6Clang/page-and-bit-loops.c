// RUN: clang -target i8080-unknown-v6clang -O2 -mllvm -verify-machineinstrs -S %s -o - | FileCheck %s

unsigned char stream[256];

// CHECK-LABEL: read_stream:
// CHECK-NOT: RLC
// CHECK: STA [[STATE:[^+ ]+]]+1
// CHECK-NOT: RLC
// CHECK: [[STATE]]:
// CHECK-NEXT: MVI A, 0
// CHECK-NEXT: ADD{{[ \t]+}}A
// CHECK-NEXT: STA [[STATE]]+1
// CHECK-NEXT: JNZ
// CHECK: [[POS:\.LLo61_[0-9]+]]:
// CHECK-NEXT: MVI E, 0
// CHECK-NEXT: MOV A, E
// CHECK-NEXT: SHLD [[SUM:[^+ ]+]]+1
// CHECK-NEXT: LXI H, stream
// CHECK-NEXT: MVI D, 0
// CHECK-NEXT: DAD D
// CHECK-NEXT: XCHG
// CHECK-NEXT: [[SUM]]:
// CHECK-NEXT: LXI H, 0
// CHECK-NEXT: INR A
// CHECK-NEXT: STA [[POS]]+1
// CHECK-NEXT: LDAX D
// CHECK-NEXT: ADD{{[ \t]+}}A
// CHECK-NEXT: INR{{[ \t]+}}A
// CHECK-NEXT: STA [[STATE]]+1
// CHECK-NOT: RLC
// CHECK-NOT: MOV D, B
// CHECK: JNC [[SKIP:\.LBB[0-9_]+]]
// CHECK-NOT: LXI
// CHECK: DAD B
// CHECK-NEXT: [[SKIP]]:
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

// CHECK-LABEL: mask_prefix:
// CHECK: INR [[INDEX:[BCDE]]]
// CHECK-NEXT: MOV A, [[INDEX]]
// CHECK-NEXT: CPI
void mask_prefix(void) {
  for (unsigned char index = 0; index < 160; ++index)
    stream[index] = -(stream[index] < index);
}

static const unsigned char *cursor;
static unsigned char pending, remaining;

static unsigned char next_bit(void) {
  if (!remaining) {
    pending = *cursor++;
    remaining = 8;
  }
  unsigned char top = pending >> 7;
  pending <<= 1;
  --remaining;
  return top;
}

// CHECK-LABEL: refill:
// CHECK: SHLD cursor
// CHECK-NEXT: DCX H
// CHECK-NEXT: SHLD [[PATCH:[^+ ]+]]+1
// CHECK-NEXT: INX H
// CHECK: [[PATCH]]:
// CHECK-NEXT: LXI H, 0
unsigned refill(void) {
  cursor = stream;
  remaining = 0;
  int total = 0;
  for (int index = 0; index < 352; ++index)
    total = next_bit() ? total + index : total ^ 37;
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

int main(void) { return refill(); }
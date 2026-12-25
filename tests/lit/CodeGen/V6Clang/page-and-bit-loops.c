// RUN: clang -target i8080-unknown-v6clang -O2 -mno-v6clang-auto-page-placement -mllvm -verify-machineinstrs -S %s -o - | FileCheck %s
// RUN: clang -target i8080-unknown-v6clang -O2 -mllvm -verify-machineinstrs -S %s -o - | FileCheck %s --check-prefix=AUTO
// RUN: clang -target i8080-unknown-v6clang -Os -fwrapv -mllvm -verify-machineinstrs -S %s -o - | FileCheck %s --check-prefix=SIGN

unsigned char stream[256];

// AUTO-LABEL: read_stream:
// AUTO: MVI D, >(stream)
// AUTO-NOT: DAD D
// AUTO: LDAX D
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
// CHECK-NEXT: LXI D, 0
// CHECK-NEXT: MOV A, E
// CHECK-NEXT: SHLD [[SUM:[^+ ]+]]+1
// CHECK-NEXT: LXI H, stream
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

// SIGN-LABEL: refill:
// SIGN: ORA H
// SIGN-NEXT: {{\.LLo61_[0-9]+}}:
// SIGN-NEXT: LXI H, 0
// SIGN-NEXT: JM
// CHECK-LABEL: refill:
// CHECK: SHLD [[TOTAL:[^+ ]+]]+1
// CHECK: SHLD cursor
// CHECK-NEXT: MOV B, H
// CHECK-NEXT: MOV C, L
// CHECK-NEXT: DCX H
// CHECK-NEXT: {{\.LBB[0-9_]+}}:
// CHECK-NEXT: MOV A, M
// CHECK: STA pending
// CHECK-NEXT: [[TOTAL]]:
// CHECK-NEXT: LXI H, 0
// CHECK-NEXT: JC [[ADD:\.LBB[0-9_]+]]
// CHECK-NOT: LHLD
// CHECK: [[ADD]]:
// CHECK-NEXT: DAD D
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

struct Record {
  unsigned char height, skip;
  unsigned dst, src;
};

// CHECK-LABEL: record_fields:
// CHECK: ADI 4
// CHECK: MVI {{[BDH]}}, 0x70
// CHECK: CPI 0xa8
// CHECK-NEXT: JNZ
void record_fields(unsigned value) {
  volatile struct Record *records = (volatile struct Record *)0x7000;
  for (unsigned i = 0; i < 28; ++i) {
    records[i].height = value;
    records[i].src = value;
  }
}

// CHECK-LABEL: record_window:
// CHECK: LXI {{[BDH]}}, 0x7058
// CHECK: DAD
// CHECK: JNZ
// CHECK-NOT: JNZ
// CHECK: RET
void record_window(unsigned char value) {
  volatile struct Record *records = (volatile struct Record *)0x7058;
  for (unsigned i = 0; i < 28; ++i)
    records[i].height = value;
}

// CHECK-LABEL: crossing_window:
// CHECK: LXI {{[BDH]}}, 0x7059
// CHECK: JNZ
// CHECK: JNZ
// CHECK: RET
void crossing_window(unsigned char value) {
  volatile struct Record *records = (volatile struct Record *)0x7059;
  for (unsigned i = 0; i < 28; ++i)
    records[i].height = value;
}

// CHECK-LABEL: tile_sum:
// CHECK-NOT: SHLD
// CHECK: INX
// CHECK: ANI 0x1f
// CHECK-NEXT: JNZ
// CHECK-NOT: JNZ
// CHECK: RET
unsigned tile_sum(unsigned char tile) {
  volatile unsigned char *p = (volatile unsigned char *)0x6000 + (tile & 127) * 32;
  unsigned sum = 0;
  for (unsigned i = 0; i < 32; ++i)
    sum += p[i];
  return sum;
}

unsigned char source[5 * 256] __attribute__((aligned(256)));
unsigned char destination[5 * 256];

// AUTO-LABEL: add_columns:
// AUTO: >(destination)
// AUTO: ADD M
// AUTO-NEXT: MOV M, A
// CHECK-LABEL: add_columns:
// CHECK: LDAX {{[BD]}}
// CHECK-NEXT: STA 0xf802
// CHECK-NEXT: ADD M
// CHECK-NEXT: MOV M, A
// CHECK-NEXT: INR H
// SIGN-LABEL: add_columns:
// SIGN: STA 0xf802
// SIGN-NEXT: ADD M
// SIGN-NEXT: MOV M, A
void add_columns(void) {
  unsigned char x = 0;
  do {
    x = x * 5 + 1;
    const unsigned char *s = source + x;
    unsigned char *d = destination + x;
    for (unsigned char n = 4; n; --n) {
      *(volatile unsigned char *)0xf802 = *s;
      *d += *s;
      s += 256;
      d += 256;
    }
  } while (x);
}

int main(void) { return refill(); }
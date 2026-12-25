// RUN: clang -target i8080-unknown-v6clang -O2 -S %s -o - | FileCheck %s --check-prefix=PAGE
// RUN: clang -target i8080-unknown-v6clang -O2 -mno-v6clang-auto-page-placement -S %s -o - | FileCheck %s --check-prefix=COMPACT
// RUN: clang -target i8080-unknown-v6clang -O3 -mv6clang-auto-page-placement -S %s -o - | FileCheck %s --check-prefix=PAGE
// RUN: clang -target i8080-unknown-v6clang -Os -S %s -o - | FileCheck %s --check-prefix=COMPACT
// RUN: clang -target i8080-unknown-v6clang -Os -mv6clang-auto-page-placement -S %s -o - | FileCheck %s --check-prefix=PAGE
// RUN: clang -target i8080-unknown-v6clang -O2 -DGROUP -S %s -o - | FileCheck %s --check-prefix=GROUP
// RUN: clang -target i8080-unknown-v6clang -O2 -DGROUP -DCOLD_ONLY -S %s -o - | FileCheck %s --check-prefix=COLD
// RUN: clang -target i8080-unknown-v6clang -O2 -Wl,--defsym=__stack_top=0x2c0 %s -o %t.rom 2>&1 | FileCheck %s --check-prefix=RETRY
// RUN: clang -target i8080-unknown-v6clang -O2 -mno-v6clang-auto-page-placement %s -Wl,--defsym=__stack_top=0x2c0 -o %t.compact.rom
// RUN: diff %t.rom %t.compact.rom
// RUN: not clang -target i8080-unknown-v6clang -O2 -DEXPLICIT -Wl,--defsym=__stack_top=0x2c0 %s -o %t.large.rom 2>&1 | FileCheck %s --check-prefix=FULL

// PAGE: MVI {{[BDH]}}, >(table)
// PAGE: .comm table,256,256
// COMPACT-NOT: >(table)
// COMPACT: .comm table,256,1
// GROUP-DAG: .comm table,256,256
// GROUP-DAG: .comm other,256,256
// COLD: .comm other,256,1
// RETRY: retrying without automatic page placement
// FULL: V6CLANG image overlaps stack or exceeds 16-bit memory

#ifdef EXPLICIT
__attribute__((aligned(256)))
#endif
static volatile unsigned char table[256];
#ifdef GROUP
static volatile unsigned char other[256];
#endif
volatile unsigned char seed;

int main(void) {
  unsigned char x = seed;
#ifdef GROUP
  for (unsigned i = 0; i < 20; ++i)
    x = other[x];
#endif
#ifndef COLD_ONLY
  for (unsigned i = 0; i < 100; ++i)
    for (unsigned j = 0; j < 100; ++j)
      x = table[x];
#endif
  return x;
}

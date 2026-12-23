# V6CLANG benchmark results

See [setup and reproduction](README.md).

## Shared C benchmarks

Cycle counts and ROM sizes for pure-C benchmarks compiled with each i8080-capable compiler and run on `v6emul`. The number in parentheses is the cycle ratio relative to v6clang -O2.

| Program | v6clang-O2 | v6clang-O1 | v6clang-Os | c8080 | z88dk |
|---|---|---|---|---|---|
| bsort | **97 B** / <span style="color:gray">3,297,044 cc</span> (**1.00x**) | **97 B** / <span style="color:gray">3,297,044 cc</span> (**1.00x**) | **97 B** / <span style="color:gray">3,297,044 cc</span> (**1.00x**) | **212 B** / <span style="color:gray">10,908,100 cc</span> (**3.31x**) | **1204 B** / <span style="color:gray">24,400,688 cc</span> (**7.40x**) |
| sieve | **214 B** / <span style="color:gray">4,119,096 cc</span> (**1.00x**) | **199 B** / <span style="color:gray">4,319,088 cc</span> (**1.05x**) | **199 B** / <span style="color:gray">4,319,088 cc</span> (**1.05x**) | **195 B** / <span style="color:gray">5,158,148 cc</span> (**1.25x**) | **9135 B** / <span style="color:gray">11,444,112 cc</span> (**2.78x**) |
| fib_crc | **158 B** / <span style="color:gray">53,272 cc</span> (**1.00x**) | **158 B** / <span style="color:gray">53,272 cc</span> (**1.00x**) | **158 B** / <span style="color:gray">53,272 cc</span> (**1.00x**) | **308 B** / <span style="color:gray">268,204 cc</span> (**5.03x**) | **1155 B** / <span style="color:gray">284,048 cc</span> (**5.33x**) |
| fannkuch | **318 B** / <span style="color:gray">25,335,884 cc</span> (**1.00x**) | **321 B** / <span style="color:gray">25,385,468 cc</span> (**1.00x**) | **318 B** / <span style="color:gray">25,335,884 cc</span> (**1.00x**) | **373 B** / <span style="color:gray">32,033,296 cc</span> (**1.26x**) | **1440 B** / <span style="color:gray">59,145,260 cc</span> (**2.33x**) |
| lfsr16 | **90 B** / <span style="color:gray">730,452 cc</span> (**1.00x**) | **90 B** / <span style="color:gray">730,452 cc</span> (**1.00x**) | **90 B** / <span style="color:gray">730,452 cc</span> (**1.00x**) | **176 B** / <span style="color:gray">2,623,212 cc</span> (**3.59x**) | **1019 B** / <span style="color:gray">4,473,860 cc</span> (**6.12x**) |

All compilers produced the same checksum byte per program (`bsort`=0x98, `sieve`=0xEC, `fib_crc`=0x2B, `fannkuch`=0x10, `lfsr16`=0x1D), confirming the ROMs are functionally equivalent.

## Compiler invocations

- **v6clang**: `clang -target i8080-unknown-v6clang -O2 prog.c -o prog.rom`
- **c8080**: `c8080 -Ocpm prog.c -o prog.com -a prog.asm` (CP/M `.COM`, ORG=0x0100)
- **z88dk**: `zcc +cpm -clib=8080 -m8080 -compiler=sccz80 -SO3 -O3 -create-app prog.c`
  with the BDOS region (0x0000-0x00FF) stubbed out by the runner so the CP/M crt0 returns from `BDOS` calls harmlessly.

## Assembly runtime benchmarks

| Benchmark | Cycles | Description |
|---|---:|---|
| bench_divhi3 | 2,741,688 | Benchmark: 1000 divisions using __divhi3 |
| bench_memcpy64 | 5,144 | Benchmark: memcpy 64-byte block |
| bench_memset256 | 15,640 | Benchmark: memset 256-byte block |
| bench_mulhi3 | 985,688 | Benchmark: 1000 multiplications using __mulhi3 |

## x80cc comparison kernels

Both toolchains run at `-O2`; x80cc uses `--target=test -fno-localise -fno-eval-loops`.
Each ROM's empty-main probe removes its own
startup and shutdown cost; `k_none` removes the remaining entry overhead.
Checksums are the expected 16-bit values in HL. Recursive `k_fib` is excluded.

| Kernel | v6clang ROM / cycles | x80cc image / cycles | V6/x80 | Expected HL |
|---|---:|---:|---:|---:|
| k_sum | 35 B / folded | 241 B / 7,232 | - | `0x4E84` |
| k_fill | 66 B / 24,636 | 263 B / 30,840 | 0.80x | `0x7F80` |
| k_bytes | 86 B / 21,308 | 267 B / 24,468 | 0.87x | `0x005A` |
| k_crc | 87 B / 38,008 | 273 B / 44,472 | 0.85x | `0x0000` |
| k_sort | 254 B / 183,456 | 496 B / 192,784 | 0.95x | `0x06A0` |
| k_sieve | 161 B / 284,676 | 323 B / 291,188 | 0.98x | `0x00AC` |
| k_string | 164 B / 60,156 | 329 B / 87,968 | 0.68x | `0x2310` |
| k_muldiv | 35 B / folded | 696 B / 221,200 | - | `0xE5E1` |
| k_struct | 131 B / 8,264 | 361 B / 11,692 | 0.71x | `0xFF90` |
| k_calls | 80 B / 24,656 | 291 B / 32,116 | 0.77x | `0x27B6` |
| k_long | 35 B / folded | 652 B / 67,604 | - | `0xB2E8` |
| k_memset | 126 B / 32,268 | 279 B / 52,016 | 0.62x | `0x0855` |
| k_columns | 137 B / 174,224 | 327 B / 196,308 | 0.89x | `0x1E00` |
| k_bits | 192 B / 104,012 | 340 B / 118,400 | 0.88x | `0xCD14` |

**Geometric mean V6/x80: 0.811x** across 11 kernels timed on both compilers (excluding compile-time-folded results).

## Reproducing

```
python tests/benchmarks/run_benchmarks.py
```

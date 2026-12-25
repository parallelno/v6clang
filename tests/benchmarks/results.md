# V6CLANG benchmark results

See [setup and reproduction](README.md).

## Shared C benchmarks

Cycle counts and ROM sizes for pure-C benchmarks compiled with each i8080-capable compiler and run on `v6emul`. The number in parentheses is the cycle ratio relative to v6clang -O2.

| Program | v6clang-O2 | v6clang-O1 | v6clang-Os | c8080 | z88dk |
|---|---|---|---|---|---|
| bsort | **97 B** / <span style="color:gray">3,297,044 cc</span> (**1.00x**) | **97 B** / <span style="color:gray">3,297,044 cc</span> (**1.00x**) | **97 B** / <span style="color:gray">3,297,044 cc</span> (**1.00x**) | **229 B** / <span style="color:gray">10,908,212 cc</span> (**3.31x**) | **1206 B** / <span style="color:gray">24,400,688 cc</span> (**7.40x**) |
| sieve | **213 B** / <span style="color:gray">4,119,092 cc</span> (**1.00x**) | **198 B** / <span style="color:gray">4,319,084 cc</span> (**1.05x**) | **198 B** / <span style="color:gray">4,319,084 cc</span> (**1.05x**) | **212 B** / <span style="color:gray">5,158,260 cc</span> (**1.25x**) | **9137 B** / <span style="color:gray">11,444,112 cc</span> (**2.78x**) |
| fib_crc | **150 B** / <span style="color:gray">44,056 cc</span> (**1.00x**) | **150 B** / <span style="color:gray">44,056 cc</span> (**1.00x**) | **150 B** / <span style="color:gray">44,056 cc</span> (**1.00x**) | **325 B** / <span style="color:gray">268,316 cc</span> (**6.09x**) | **1157 B** / <span style="color:gray">284,048 cc</span> (**6.45x**) |
| fannkuch | **285 B** / <span style="color:gray">17,115,928 cc</span> (**1.00x**) | **318 B** / <span style="color:gray">24,245,948 cc</span> (**1.42x**) | **315 B** / <span style="color:gray">24,196,364 cc</span> (**1.41x**) | **390 B** / <span style="color:gray">32,033,408 cc</span> (**1.87x**) | **1442 B** / <span style="color:gray">59,145,260 cc</span> (**3.46x**) |
| lfsr16 | **90 B** / <span style="color:gray">730,452 cc</span> (**1.00x**) | **90 B** / <span style="color:gray">730,452 cc</span> (**1.00x**) | **90 B** / <span style="color:gray">730,452 cc</span> (**1.00x**) | **193 B** / <span style="color:gray">2,623,324 cc</span> (**3.59x**) | **1021 B** / <span style="color:gray">4,473,860 cc</span> (**6.12x**) |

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
| bench_memcpy64 | 3,632 | Benchmark: memcpy 64-byte block |
| bench_memset256 | 15,640 | Benchmark: memset 256-byte block |
| bench_mulhi3 | 985,688 | Benchmark: 1000 multiplications using __mulhi3 |

## x80cc comparison kernels

Local x80cc: `x80cc 0.13.0 (r2907) -- C23 compiler for the Intel 8080 / Zilog Z80 family`.

V6CLANG runs at `-O2`; x80cc uses `-O3 --target=test`.
Cycles exclude each ROM's measured startup and shutdown, plus the remaining
`k_none` entry overhead. Extra image bytes are measured relative to each
compiler and optimization level's `k_none` image and include kernel-specific data and padding.
Checksums are the expected 16-bit values in HL. Recursive `k_fib` is excluded.

Subtracted `k_none` image sizes: V6CLANG -O2: 35 B, x80cc -O3: 436 B.

| Kernel | V6CLANG -O2 bytes / cycles | x80cc -O3 bytes / cycles | V6/x80 -O3 | Expected HL |
|---|---:|---:|---:|---:|
| k_sum | 23 B / 15,260 | 26 B / 15,272 | 1.00x | `0x4E84` |
| k_fill | 31 B / 24,636 | 36 B / 30,840 | 0.80x | `0x7F80` |
| k_bytes | 51 B / 21,308 | 60 B / 22,036 | 0.97x | `0x005A` |
| k_crc | 52 B / 38,008 | 46 B / 42,680 | 0.89x | `0x0000` |
| k_sort | 190 B / 154,396 | 213 B / 179,472 | 0.86x | `0x06A0` |
| k_sieve | 95 B / 267,780 | 96 B / 291,188 | 0.92x | `0x00AC` |
| k_muldiv | 119 B / 99,144 | 503 B / 213,452 | 0.46x | `0xE5E1` |
| k_struct | 95 B / 8,136 | 134 B / 11,692 | 0.70x | `0xFF90` |
| k_calls | 45 B / 24,656 | 0 B / folded | - | `0x27B6` |
| k_memset | 79 B / 31,328 | 55 B / 52,056 | 0.60x | `0x0855` |
| k_columns | 87 B / 151,696 | 100 B / 196,308 | 0.77x | `0x1E00` |
| k_bits | 145 B / 98,172 | 113 B / 118,400 | 0.83x | `0xCD14` |
| k_strings | 365 B / 187,432 | 320 B / 194,884 | 0.96x | `0xFF4E` |
| k_structs | 393 B / 67,408 | 366 B / 89,052 | 0.76x | `0xE82A` |
| k_longs | 219 B / 60,192 | 254 B / 63,328 | 0.95x | `0x6353` |
| k_pressure | 344 B / 39,856 | 371 B / 48,032 | 0.83x | `0x20C7` |
| k_page_lookup | 47 B / 22,844 | 69 B / 28,552 | 0.80x | `0x61E0` |
| k_plane_write | 92 B / 26,968 | 109 B / 27,868 | 0.97x | `0x5F80` |
| k_copy_dynamic | 95 B / 62,940 | 116 B / 81,612 | 0.77x | `0x7F87` |
| k_delta8 | 66 B / 47,936 | 60 B / 63,136 | 0.76x | `0x009B` |
| k_carry_mask | 71 B / 53,324 | 58 B / 59,292 | 0.90x | `0x205B` |
| k_bitreader | 80 B / 64,412 | 90 B / 102,172 | 0.63x | `0x159E` |
| k_state_dispatch | 188 B / 58,648 | 171 B / 67,228 | 0.87x | `0x0766` |
| k_page_word_lookup | 92 B / 75,428 | 106 B / 104,600 | 0.72x | `0xFB00` |
| k_page_word_store | 96 B / 91,704 | 105 B / 137,292 | 0.67x | `0xE780` |
| k_page_records | 183 B / 27,236 | 217 B / 36,288 | 0.75x | `0x8EF8` |
| k_page_tiles | 140 B / 971,908 | 165 B / 1,308,328 | 0.74x | `0x6E00` |
| k_lut_byte | 286 B / 70,036 | 77 B / 85,096 | 0.82x | `0xFAC5` |
| k_lut_word | 286 B / 110,676 | 59 B / 137,292 | 0.81x | `0xDF80` |
| k_lut_shared | 542 B / 127,012 | 69 B / 133,252 | 0.95x | `0xF6D0` |
| k_lut_mixed | 286 B / 119,360 | 73 B / 150,492 | 0.79x | `0xF900` |

**Geometric mean V6CLANG -O2 / x80cc -O3: 0.799x** across 30 kernels timed on both compilers (excluding compile-time-folded results).

## Complex workloads

- **LZ4 RAM-disk unpacker:** 35,378 packed bytes to 65,536 bytes across four banks, checked byte for byte.
- **Fixed-point JPEG renderer:** 1,500 packed bytes to a centered 48×32 picture using all four screen planes. The screenshot must match the hardware palette for every pixel, and at least 95% of the indices must match the FFmpeg reference.
- **Tile-map renderer:** 32×32 tiles with vertical flips and color inversion. All 32,768 bytes of the four 256×256 screen planes are checked.
- **Grid pathfinder:** four-way breadth-first search on a 64×48 obstacle map. All 3,072 distances are checked against Dijkstra's algorithm.

V6CLANG runs at `-O2`; x80cc uses `-O3 --target=test`.
Full ROM includes input data. Executable code includes startup and linked routines, but excludes data. Cycles exclude startup, shutdown and entry overhead; JPEG cycles include display setup and raster settling.

| Workload | Compiler | Full ROM | Executable code | Cycles | Output check |
|---|---|---:|---:|---:|---|
| LZ4 RAM-disk unpacker | V6CLANG | 36,024 B | 630 B | 7,119,396 | PASS |
| LZ4 RAM-disk unpacker | x80cc | 35,981 B | 585 B | 7,415,772 | PASS |
| Fixed-point JPEG renderer | V6CLANG | 5,184 B | 3,035 B | 75,222,056 | PASS |
| Fixed-point JPEG renderer | x80cc | 5,346 B | 3,700 B | 91,712,924 | PASS |
| Tile-map renderer | V6CLANG | 3,345 B | 273 B | 9,171,728 | PASS |
| Tile-map renderer | x80cc | 3,369 B | 295 B | 9,931,280 | PASS |
| Grid pathfinder | V6CLANG | 3,518 B | 446 B | 2,838,072 | PASS |
| Grid pathfinder | x80cc | 3,328 B | 254 B | 3,333,116 | PASS |

## Reproducing

```
python tests/benchmarks/run_benchmarks.py
```

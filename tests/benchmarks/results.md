# V6CLANG benchmark results

See [setup and reproduction](README.md).

## Shared C benchmarks

Cycle counts and ROM sizes for pure-C benchmarks compiled with each i8080-capable compiler and run on `v6emul`. The number in parentheses is the cycle ratio relative to v6clang -O2.

| Program | v6clang-O2 | v6clang-O1 | v6clang-Os | c8080 | z88dk |
|---|---|---|---|---|---|
| bsort | FAIL (build failed) | FAIL (build failed) | FAIL (build failed) | FAIL (wrong checksum) | FAIL (wrong checksum) |
| sieve | FAIL (build failed) | FAIL (build failed) | FAIL (build failed) | FAIL (wrong checksum) | FAIL (wrong checksum) |
| fib_crc | FAIL (build failed) | FAIL (build failed) | FAIL (build failed) | FAIL (wrong checksum) | FAIL (wrong checksum) |
| fannkuch | FAIL (build failed) | FAIL (build failed) | FAIL (build failed) | FAIL (wrong checksum) | FAIL (wrong checksum) |
| lfsr16 | FAIL (build failed) | FAIL (build failed) | FAIL (build failed) | FAIL (wrong checksum) | FAIL (wrong checksum) |

All compilers produced the same checksum byte per program (`bsort`=0x98, `sieve`=0xEC, `fib_crc`=0x2B, `fannkuch`=0x10, `lfsr16`=0x1D), confirming the ROMs are functionally equivalent.

## Compiler invocations

- **v6clang**: `clang -target i8080-unknown-v6clang -O2 prog.c -o prog.rom`
- **c8080**: `c8080 -Ocpm prog.c -o prog.com -a prog.asm` (CP/M `.COM`, ORG=0x0100)
- **z88dk**: `zcc +cpm -clib=8080 -m8080 -compiler=sccz80 -SO3 -O3 -create-app prog.c`
  with the BDOS region (0x0000-0x00FF) stubbed out by the runner so the CP/M crt0 returns from `BDOS` calls harmlessly.

## Assembly runtime benchmarks

| Benchmark | Cycles | Description |
|---|---:|---|
| bench_divhi3 | FAIL | Benchmark: 1000 divisions using __divhi3 |
| bench_memcpy64 | FAIL | Benchmark: memcpy 64-byte block |
| bench_memset256 | FAIL | Benchmark: memset 256-byte block |
| bench_mulhi3 | FAIL | Benchmark: 1000 multiplications using __mulhi3 |

## x80cc comparison kernels

Local x80cc: `x80cc 0.13.0 (r2907) -- C23 compiler for the Intel 8080 / Zilog Z80 family`.

V6CLANG runs at `-O2`; x80cc uses `-O2` and `-O3` with `--target=test`.
Cycles exclude each ROM's measured startup and shutdown, plus the remaining
`k_none` entry overhead. Extra image bytes are measured relative to each
compiler and optimization level's `k_none` image and include kernel-specific data and padding.
Checksums are the expected 16-bit values in HL. Recursive `k_fib` is excluded.

| Kernel | V6CLANG -O2 bytes / cycles | x80cc -O2 bytes / cycles | x80cc -O3 bytes / cycles | V6/x80 -O3 | Expected HL |
|---|---:|---:|---:|---:|---:|
| k_sum | FAIL | FAIL | FAIL | - | `0x4E84` |
| k_fill | FAIL | FAIL | FAIL | - | `0x7F80` |
| k_bytes | FAIL | FAIL | FAIL | - | `0x005A` |
| k_crc | FAIL | FAIL | FAIL | - | `0x0000` |
| k_sort | FAIL | FAIL | FAIL | - | `0x06A0` |
| k_sieve | FAIL | FAIL | FAIL | - | `0x00AC` |
| k_string | FAIL | FAIL | FAIL | - | `0x2310` |
| k_muldiv | FAIL | FAIL | FAIL | - | `0xE5E1` |
| k_struct | FAIL | FAIL | FAIL | - | `0xFF90` |
| k_calls | FAIL | FAIL | FAIL | - | `0x27B6` |
| k_long | FAIL | FAIL | FAIL | - | `0xB2E8` |
| k_memset | FAIL | FAIL | FAIL | - | `0x0855` |
| k_columns | FAIL | FAIL | FAIL | - | `0x1E00` |
| k_bits | FAIL | FAIL | FAIL | - | `0xCD14` |
| k_strings | FAIL | FAIL | FAIL | - | `0xFF4E` |
| k_structs | FAIL | FAIL | FAIL | - | `0xE82A` |
| k_longs | FAIL | FAIL | FAIL | - | `0x6353` |
| k_pressure | FAIL | FAIL | FAIL | - | `0x20C7` |
| k_page_lookup | FAIL | FAIL | FAIL | - | `0x61E0` |
| k_plane_write | FAIL | FAIL | FAIL | - | `0x5F80` |
| k_copy_dynamic | FAIL | FAIL | FAIL | - | `0x7F87` |
| k_delta8 | FAIL | FAIL | FAIL | - | `0x009B` |
| k_carry_mask | FAIL | FAIL | FAIL | - | `0x205B` |
| k_bitreader | FAIL | FAIL | FAIL | - | `0x159E` |
| k_state_dispatch | FAIL | FAIL | FAIL | - | `0x0766` |

## Decompression workloads

- **LZ4 RAM-disk unpacker:** 35,378 packed bytes to 65,536 bytes across four banks, checked byte for byte.
- **Fixed-point JPEG renderer:** 1,500 packed bytes to a centered 48×32 picture using all four screen planes. The screenshot must match the hardware palette for every pixel, and at least 95% of the indices must match the FFmpeg reference.

V6CLANG runs at `-O2`; x80cc uses `-O3 --target=test`.
Full ROM includes packed data. Executable code includes startup and linked routines, but excludes data. Cycles exclude startup, shutdown and entry overhead; JPEG cycles include display setup and raster settling.

| Workload | Compiler | Full ROM | Executable code | Cycles | Output check |
|---|---|---:|---:|---:|---|
| LZ4 RAM-disk unpacker | V6CLANG | - | - | - | FAIL |
| LZ4 RAM-disk unpacker | x80cc | - | - | - | FAIL |
| Fixed-point JPEG renderer | V6CLANG | - | - | - | FAIL |
| Fixed-point JPEG renderer | x80cc | - | - | - | FAIL |

## Reproducing

```
python tests/benchmarks/run_benchmarks.py
```

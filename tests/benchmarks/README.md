# V6CLANG benchmarks

Head-to-head cycle-count comparison of **v6clang** (this repo) against other
i8080-capable C compilers, run on the cycle-accurate `v6emul` emulator.

The [single results report](results.md) covers the shared C benchmarks,
the assembly runtime benchmarks in [`runtime/`](runtime/), and the x80cc
comparison kernels. The M12 integration tests still print their own timings
to the console; they do not generate a separate benchmark report.

## Compilers covered

| Compiler | Source | Acquisition |
|---|---|---|
| v6clang  | this repo | already built; uses `llvm-build/bin/clang.exe` |
| c8080    | https://github.com/Aleksey-F-Morozov/c8080 | separately installed executable configured by `C8080` |
| z88dk    | https://github.com/z88dk/z88dk             | optional installation root configured by `Z88DK`; skipped if unavailable |
| x80cc    | https://github.com/CityAceE/x80cc         | optional `X80CC` executable for its comparison kernels |
| ACK      | https://github.com/davidgiven/ack          | not yet integrated (Windows build is non-trivial) |

SDCC is intentionally not benchmarked: it has no pure-8080 target — its
`-mz80` output uses `JR` / `DJNZ` / `IX` instructions that the i8080 cannot
execute.

## Benchmark programs

These five programs use pure ANSI C, no stdlib calls, deterministic inputs, finite
runtime, and end with `bench_finish(checksum)` which writes a single byte to
port 0xED then HLTs.

| Program | Source | What it stresses |
|---|---|---|
| `bsort`    | [src/bsort.c](src/bsort.c)       | bubble-sort 255 i8 values + sum reduction (loops, i8 ALU, indexing) |
| `sieve`    | [src/sieve.c](src/sieve.c)       | Sieve of Eratosthenes over [0..7999] (pointer arithmetic, byte memory; port of z88dk benchmark) |
| `fib_crc`  | [src/fib_crc.c](src/fib_crc.c)   | 24 Fibonacci steps + CRC-16 over the byte stream (i16 add / shift / xor) |
| `fannkuch` | [src/fannkuch.c](src/fannkuch.c) | classic Anderson/Rettig pancake-flip benchmark, N=7 (port of z88dk benchmark; nested loops, byte arrays, in-place reverse) |
| `lfsr16`   | [src/lfsr16.c](src/lfsr16.c)     | 16-bit Galois LFSR (poly 0xB400) for 4096 iterations (i16 shift + conditional i16 xor with 16-bit constant) |

Correctness invariant: every compiler must produce the same checksum byte for
each program (`bsort`=0x98, `sieve`=0xEC, `fib_crc`=0x2B, `fannkuch`=0x10,
`lfsr16`=0x1D). The runner aborts with a non-zero exit code on mismatch.

## Per-compiler glue

[src/bench.h](src/bench.h) selects a `bench_finish()` definition based on the
active compiler:

* `__V6CLANG__` — uses `__builtin_v6clang_out(0xED, ...)` + `__builtin_v6clang_hlt()`.
* `__C8080_COMPILER` — `__global` function, `out (0xED), a; halt` in inline asm.
* `__SCCZ80` / `__Z88DK` — pops the stack-passed argument and emits `OUT` + `HLT` via `#asm`.

ROM packaging:

* **v6clang** emits a flat ROM that loads at 0x0100 directly; `crt0.s` from
  compiler-rt zeroes BSS, sets SP, calls `main`, and HLTs on return.
* **c8080** emits a CP/M `.COM` (ORG=0x0100). The runner loads it at 0x0100
  directly; the c8080 crt does not use BDOS for our programs.
* **z88dk**'s CP/M crt0 calls BDOS at 0x0005. The runner builds a small
  in-memory image containing a tiny stub (`JMP 0x0100` at 0, `RET` at 0x0005)
  followed by the `.COM` payload at 0x0100, then loads it at 0x0000.

## Running

```powershell
python tests/benchmarks/run_benchmarks.py
```

This compiles every (compiler × program) combination, executes each ROM
through `v6emul`, validates checksums, and writes the result table to
[`results.md`](results.md). A failed benchmark returns a nonzero exit code.

The driver also emits one assembly listing per (compiler × opt-level) pair
into `tests/benchmarks/build/listings/` for side-by-side analysis.
Existing reference listings are kept separately in [`asm/`](asm/):

* `v6clang_<prog>_<O1|O2|Os>.s` — clang `-S` output.
* `c8080_<prog>.asm` — c8080 native listing (`-a`).
* `z88dk_<prog>.asm` — sccz80 output (`-S`).

Prerequisites:

* Python 3.9+
* `llvm-build/bin/clang.exe` exists
* `V6ASM` points to the installed `v6asm.exe` for the four assembly benchmarks
* Optional: `C8080` points to the installed `c8080.exe`
* `V6EMUL` points to the installed `v6emul.exe`
* Optional: `Z88DK` points to the installation root containing `bin/zcc.exe` and `lib/config`; if absent, the runner skips only the z88dk submatrix

### x80cc comparison kernels

The same command runs 27 non-recursive kernels from the
[bundled CC0 comparison fixture](src/x80cc_kernels.c). This includes
`k_strings`, `k_structs`, and `k_longs`, which read volatile input so
their work cannot be folded away, and `k_pressure`, which keeps eight
words live across a loop. `k_sum` and `k_muldiv` use volatile accumulators
so the timed work includes a load and store on every iteration.
Eleven local kernels exercise aligned RAM indexing (`k_page_lookup`), four
screen planes (`k_plane_write`), a runtime-length byte copy (`k_copy_dynamic`),
widening subtraction (`k_delta8`), comparison masks (`k_carry_mask`),
sentinel-based bit reading (`k_bitreader`) and a switch (`k_state_dispatch`).
The four additional page tests use identical fixed RAM on both compilers:
`k_page_word_lookup` and `k_page_word_store` scatter accesses across 128
words at `0x7000`, `k_page_records` walks 28 six-byte records there, and
`k_page_tiles` visits all 128 32-byte tiles in `0x6000` through `0x6FFF`.
To test a different revision that defines the same kernels, set `X80CC_BENCH`
to the directory containing its `kernels.c`. The runner removes only
`fib` and `k_fib` from the V6CLANG copy.

Extract the [x80cc Windows 0.13.0 release](https://github.com/CityAceE/x80cc/releases/tag/v0.13.0)
under `tests/benchmarks/build/x80cc` so that `x80cc-*/bin/x80cc.exe` is discoverable, or set
`X80CC` to the executable directly. Put `sjasmplus.exe` alongside `x80cc.exe`
or on `PATH` for the test target. Without x80cc, V6CLANG still runs against
the reference checksums. V6CLANG uses `-O2`; x80cc uses `-O3`
with `--target=test`. All 27 kernels
must halt with their expected 16-bit checksum in HL. For timing, the
runner subtracts each ROM's startup and shutdown cycles measured with
`main` replaced by a return instruction, then subtracts the corrected
`k_none` baseline. For size, it subtracts the matching compiler and
optimization level's `k_none` image size. The reported extra bytes include
any kernel-specific data and padding, not just instructions.

### Complex workloads

The [LZ4 block decoder](src/lz4_unpack.c) benchmarks a real asset-loading
workload separately from the upstream comparison. The runner packs four
16 KiB banks of tiles into standard LZ4 blocks and builds the same decoder
and data with both compilers. The decoder writes directly into RAM-disk 0
through the Vector-06C's `0xA000`–`0xDFFF` window. Its hot path must track
the compressed input, output pointer, match source, lengths, and bounds
on the 8080's three general-purpose register pairs.

The runner checks that each LZ4 **full ROM** (the complete generated image) is
strictly between 32 and 42 KiB and does not overlap the mapped window.
It compares all 65,536 unpacked bytes against the original data in the
emulator's physical RAM-disk dump.

The [fixed-point JPEG renderer](src/jpeg_unpack.c) decodes a bundled 48×32
baseline JPEG with three full-resolution components. It parses the file's
quantization and Huffman tables, runs a two-pass integer inverse discrete cosine
transform, converts the decoded samples to RGB, and draws a centered image in
the Vector-06C's four screen planes. The runner compares the resulting palette
indices with a reference prepared from FFmpeg, allowing up to 5% disagreement
for differences in rounding. It separately checks that the emulator screenshot
uses the programmed RGB color at every picture pixel. Passing captures are
saved as `build/jpeg-v6clang.bmp` and `build/jpeg-x80cc.bmp`.

The [tile-map renderer](src/tile_map.c) draws 1,024 cells from 64 planar
8×8 tiles. Each cell can flip its tile vertically and invert its four-bit
colors. The runner renders a reference from the original pixel indices
and compares every byte of screen RAM (`0x8000`–`0xFFFF`).

The [grid pathfinder](src/grid_path.c) runs a four-way breadth-first search
from `(1, 1)` on a 64×48 obstacle map with a solid border. The runner uses
Dijkstra's algorithm to verify every 16-bit distance, including `0xFFFF`
for walls and unreachable cells. Both new workloads use deterministic
inputs and place the stack below the output buffer at `0x8000`.

The runner keeps the latest ROMs directly in `build/` as
`v6clang_<workload>_O2.rom` and `x80cc_<workload>_O3.rom`, where the
workload is `lz4_unpack`, `jpeg_unpack`, `tile_map` or `grid_path`.
The empty-main timing probes are not retained.

The results report **full ROM** and **executable code** separately. Executable
code is the linked `.text` size for V6CLANG and the assembled instruction byte
count for x80cc, including startup, shutdown and support routines but excluding
compressed payloads and other data. Timing excludes startup, shutdown and empty
entry overhead; the JPEG workload includes display setup and raster settling.
None of these workloads requires the upstream `kernels.c` fixture. All run with
V6CLANG even if the optional x80cc toolchain is absent.

## Adding a new compiler

1. Install the toolchain separately and configure it through an environment variable.
2. Pick a unique predefined macro (for example `__SDCC` or `__ACK`) and add a
   `bench_finish()` definition to [src/bench.h](src/bench.h) guarded by that
   macro.
3. Add a `build_<name>(prog)` function to
   [run_benchmarks.py](run_benchmarks.py), returning a `Result`, and include
   it in the matrix and the report column list.

## Adding a new program

1. Drop `src/<name>.c` next to the existing benchmarks. It must:
   * be self-contained (no stdlib),
   * end with `bench_finish(checksum)`,
   * pick deterministic inputs and have finite, bounded runtime.
2. Add `<name>` to the `PROGRAMS` list and its expected checksum to `EXPECTED`
   in [run_benchmarks.py](run_benchmarks.py).

## Backend notes (v6clang gotchas observed)

Workarounds applied while authoring the benchmarks. These also live in
`/memories/repo/v6clang-backend.md`:

* `int` loop counters where the loop range fits in 8 bits push the i8080 GPR
  set hard. Prefer `u8` indices.
* Helper functions that LLVM might inline back together can blow regalloc;
  `__attribute__((noinline))` (guarded by
  `defined(__V6CLANG__) || __GNUC__ || __clang__`) keeps live ranges short.
* Computing `j + p` and storing back as `u8` may trigger an `__mulhi3`
  reference in the current toolchain — use a `u16` loop variable instead.
* Heavy constant folding at -O2 can collapse a whole benchmark to a single
  `OUT`. Add a `volatile` seed at the top of `main` to defeat it.

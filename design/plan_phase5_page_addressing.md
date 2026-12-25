# Phase 5: Page-relative addressing on the 8080

Status: P1-P3 implemented. Baseline `f760b19`.
P1-P3 are implementation priorities,
not compiler options. Keep the existing ABI, object placement and C semantics.

## 1. Problem

### Current behavior

The [byte-addressing tests](../tests/lit/Clang/V6Clang/byte-addressing.c)
cover a byte index into an aligned symbol or fixed page. A word table
indexed by `i & 127` instead gets a mask, zero extension, 16-bit doubling
and base addition. A store may also save and restore a live pair.

### Desired behavior

For a known page base and a displacement in 0..255, construct the address
from its independent bytes. Apply this to ordinary typed indexing without
requiring casts, new builtins or alignment changes behind the user's back.
For other layouts preserve the generic path unless a separate proof applies.

### Root cause

[DAG selection](../llvm/lib/Target/V6Clang/V6ClangISelDAGToDAG.cpp#L343)
mostly looks for an explicit zero-high byte pair. Masking, scaling and
folding a field offset into a relocation can hide the same property.
Loop induction can also replace an index with an advancing full pointer;
an address matcher alone will not recover every such opportunity.

## 2. Strategy

### Approach: prove the final displacement, then reuse the page pseudo

| Priority | Transformation | Required proof |
|---|---|---|
| P1 | Masked byte index, scaled word or pointer index | Known page base; final byte displacement fits |
| P2 | Stores and constant subobject offsets | P1 plus legal memory operations, addend and live-register accounting |
| P3 | Record cursors and multi-page arrays of fixed-size records | Bounds on every accessed byte, page transitions and live-out pointers |

### Why this works

For `B & 255 == 0` and `0 <= d <= 255`, `B + d` has high byte `B >> 8`
and low byte `d`. For a byte `i`, `2 * (i & 127) == trunc8(2 * i)`.
This is not true for an unrestricted index into 256 words. A one-page
word access starts at most at 254. Forming a start address and walking
the entire object without carry are different proofs.

### Summary of changes

Reuse [page expansion](../llvm/lib/Target/V6Clang/V6ClangInstrInfo.cpp#L963)
and `MO_HI8`. Prefer one shared address rule to separate load/store rewrites.
No automatic object alignment, new linker policy, or hard-coded kernel names.
Use the [benchmark assessment](#benchmark-assessment) for prioritization.

## 3. Implementation steps

### Step 3.1 - Read references and freeze baseline [x]

Read sections 6 and 8, inspect the existing byte tests, generated IR,
legalized DAG and machine instructions before and after register allocation.
Record compiler revision, build options, checksums, linker maps, section
sizes and cycle counts. Compare unchanged workloads separately from
explicitly aligned experiments. Keep each milestone independently testable.

### Step 3.2 - P1: test and select bounded byte displacements [x]

1. Add failing cases in the existing byte-addressing test for `page[i & 31]`,
   `page[wordIndex & 255]`, `words[i & 127]` and a 128-entry pointer LUT.
   Include fixed pages, commuted address operands and an unaligned control.
2. Identify the base independently of operand order. Retain the existing
   checks for valid address space, relocation, symbol alignment and flags.
   Ask DAG known-bits/range information whether the upper byte is zero.
   If legalization loses that fact, match only proved mask/scale shapes
   before it is lost. Do not introduce an expensive full-width calculation
   merely to extract its low half.
3. Build the cheap byte expression using legal target operations; reuse
   `V6CLANG_PAGE_ADDR`. Preserve any other full-width uses, flag outputs,
   chains and glue. Do not duplicate a shared computation at a loss.
   Verify the generated word lookup has one byte doubling and no base `DAD`.
   Keep `INX H` for the adjacent byte; `INR L` changes flags and saves no bytes.
4. Reject unknown high bits, signed negative indices, non-page bases and
   unrestricted 256-word tables. Run P1 checks before extending the matcher.

### Step 3.3 - P2: stores and subobjects [x]

Test stores first: P1 may already cover them. Only adjust pair allocation
or load/store planning if the new address increases spills. Exercise the
stored value live in HL and byte aliases live across formation. Keep the
original memory node, access count, order, volatility and alignment.

For `(base + K) + d`, prove `0 <= K + d <= 255` before extracting the
high byte of the original page base. For a contained transfer of width W
also prove `K + d + W <= 256`. Start with K=128 and a masked 7-bit index.
Reject page-crossing, negative or unrepresentable addends and unsupported
target flags. Do not truncate an arbitrary relocation or infer alignment
from a particular link map. Test `-O2` and `-Os` before continuing.

### Step 3.4 - P3: page windows and multi-page layouts [x]

Inspect [loop induction](../llvm/lib/Target/V6Clang/V6ClangLoopPointerInduction.cpp#L494)
and [accumulator planning](../llvm/lib/Target/V6Clang/V6ClangAccumulatorPlanning.cpp#L651)
first. Keep existing high-byte steps for multiples of 256. Target repeated
base additions, pointer comparisons or reloads, not cheap `INX` in isolation.

* Window: with known base low byte L, prove `L + lastOffset + width <= 256`.
  A 28 x 6 queue fits at L=88, not 89. Preserve L in the address. Require
  an explicit compiler-visible guarantee; a small object alone is not one.
* Multi-page: for a page-aligned 128 x 32 tile array, high byte is
  `high(base) + (tile >> 3)` and low byte is `((tile & 7) << 5) | within`
  for `within < 32`. Compare setup and register pressure with a normal
  pointer walk. Do not drop the tile's page number. Test tiles 7/8 and 127.
* Check zero trips, reverse walks, final live one-past pointers, flag users,
  aliasing and carry across boundaries. Retain a full-width step at exits
  when required. Reject if the proof or cost model is insufficient.

### Step 3.5 - Build, mirror and run targeted lit tests [complete]

Follow the [build guide](../docs/V6ClangBuildGuide.md) and repository
[mirror script](../scripts/sync_llvm_mirror.ps1) for each milestone.
Build the affected compiler tools with [build.ps1](../scripts/build.ps1).
Run the byte-addressing and [page-loop](../tests/lit/CodeGen/V6Clang/page-and-bit-loops.c)
tests with `-verify-machineinstrs` at both optimization levels. Inspect
relocations with `llvm-objdump` and compare final instructions, not just IR.

### Step 3.6 - Integration, regression and documentation [complete]

* Add a focused [feature test](../tests/features/) with typed and independent
  reference accesses in separate translation units. Check all 256 byte
  indices, distinct high/low data, sentinel neighbors, offsets 254/255/256,
  unaligned and multi-page controls. Include nonzero base low bytes and
  volatile access order. Compare against a host oracle and run in v6emul.
* Keep the four read/write combinations linked at identical addresses
  when isolating timing. Separately measure normal GC-linked ROM, BSS span,
  startup clearing, padding and hot cycles. Record assembly, expected versus
  observed values and commands in the feature's `result.txt`.
* Run the [benchmark runner](../tests/benchmarks/run_benchmarks.py) and
  regression suite. Compare P1, P1+P2 and combined builds to the same
  baseline. Preserve all checksums, screen output and device access order.
  Investigate any regression before accepting; no slower hot loops for
  density alone. Keep aligned variants out of published cross-compiler
  comparisons unless every compiler gets the same placement contract.
* Document supported source patterns, limitations and padding costs in
  the architecture/build guides. Update measured results only after a real
  run. Sync the mirror, mark completed steps and record deviations here.

## 4. Expected results

Local isolated `-O2` probes at baseline, not predictions for entire kernels.
Targets were achieved by equivalent narrow-offset C, not backend changes.

| Typed operation | Current bytes | Target bytes | Measured saving per operation |
|---|---:|---:|---:|
| Masked word read | 15 | 9 | 40 clocks |
| Masked word store | 22 | 10 | 84 clocks |
| Masked pointer lookup | 15 | 9 | Not timed |

The controlled run wrote 128 words and read 256 values. All four mixed
implementations passed; totals were 294,860 clocks for typed operations
and 273,868 for both narrow operations. Reproduce the deltas with identical
layout. Treat smaller or faster alternatives as acceptable if verified.

### P1 implementation results

The selector recognizes immediate masks before or after extension, including
one-bit `SHL16_DAD` of an index masked to at most 127. It keeps smaller
masks and uses the existing page pseudo. This also benefits stores without
a store-specific change. General addends and cursor rewrites remain out of
scope. The isolated word read/store and pointer read reached 9/10/9 bytes.

| New kernel | Before bytes / clocks | P1 bytes / clocks | Clocks saved |
|---|---:|---:|---:|
| `k_page_word_lookup` | 100 / 82,108 | 98 / 75,452 | 6,656 |
| `k_page_word_store` | 102 / 100,920 | 96 / 91,704 | 9,216 |
| `k_page_records` | 208 / 30,652 | 208 / 30,652 | 0 |
| `k_page_tiles` | 163 / 1,039,492 | 163 / 1,039,492 | 0 |

The [published matrix](../tests/benchmarks/results.md) now includes these
four fixed-address kernels. All prior rows were unchanged. The 29-kernel
matrix passed on V6CLANG and both x80cc levels, including the new checksums.
All 201 lit tests passed. Instead of a separate feature directory, the
[emulator suite](../tests/run_emulator_tests.py) checks every byte index
against a masked read and a full two-page read at five optimization levels.

### P2 implementation results

Compared with `70e2a6a`, the selector now accounts for positive symbol
addends, fixed page offsets and biases folded into masked word indices.
It checks the widest selected transfer before folding a bias. An upper-half
byte lookup or store is 7 bytes; a word store at `banks[1][i & 63]` that
returns its input is 12 bytes without spills. A plain masked word store
fell from 10 to 9 bytes by skipping a dead register exchange. Live halves
still force restoration. The page word lookup also passes machine verification
when the incoming HL is undefined and both halves are dead.

The reduced 27-kernel matrix showed `k_page_records` at 207 B / 30,540
clocks (down 1 B / 112 clocks). JPEG fell from 4,696 to 4,693 ROM bytes
and from 75,366,460 to 75,359,944 clocks. Other benchmark rows were
unchanged, including the already optimized P1 word kernels. The emulator
subobject test writes all 256 byte indices, checks both word bytes and
neighbor sentinels, and verifies the returned value at five optimization
levels. Assembly controls cover offset 255, a crossing word, a crossing
byte range and an addend of 256.

### P3 results

Compared with P2 (`e62015e`), V6CLANG `-O2`:

| Kernel | P2 bytes / clocks | P3 bytes / clocks | Fewer clocks |
|---|---:|---:|---:|
| `k_page_records` | 207 / 30,540 | 183 / 27,236 | 10.82% |
| `k_page_tiles` | 163 / 1,039,492 | 140 / 971,908 | 6.50% |
| `k_page_word_lookup` | 98 / 75,452 | 92 / 75,428 | 0.03% |

Other rows were unchanged. Narrowing record comparisons alone took 30,716
clocks. Rebuilding every field from a byte IV also increased register
pressure. Keeping the pointer and folding only offsets of three or more
bytes on page-aligned bases won on both size and time.

The tile fill uses a byte countdown. The read loop keeps the selected
tile's full address but tests `low(next) & 31` instead of reloading a
word endpoint. The emulator checks all 128 tiles, reverse reads, skipped
fills and returned one-past pointers. Assembly checks distinguish the
28-record windows at offsets 88 and 89.

### Benchmark assessment

Baseline investigation at `f760b19`, before any Phase 5 code. The existing
[25 comparison kernels](../tests/benchmarks/src/x80cc_kernels.c) plus
`k_none` were compiled at `-O2` and emulated twice: unchanged and with
`__attribute__((aligned(256)))` on the definitions of `buf`, `arr`, `flags`,
`screen`, `points` and `text` in a temporary fixture. All 52 runs matched
the [runner's checksums](../tests/benchmarks/run_benchmarks.py#L65).
Only `k_columns`, `k_bitreader` and `k_strings` changed net clocks.
Separate single-object trials isolate the effects below. No benchmark
source changes are required or proposed for the published suite.

| Kernel and opt-in placement | Bytes before -> after | Clocks before -> after | Change in BSS end |
|---|---:|---:|---:|
| `k_columns`: screen only | 102 -> 93 | 174,224 -> 161,936 | +231 B |
| `k_columns`: flags only | 102 -> 99 | 174,224 -> 209,040 | +311 B |
| `k_columns`: both | 102 -> 89 | 174,224 -> 159,888 | +487 B |
| `k_bitreader`: buf | 90 -> 80 | 67,996 -> 64,412 | +131 B |
| `k_strings`: text | 365 -> 548 | 187,432 -> 187,240 | +183 B |
| Shared `fannkuch`: perm only | 315 -> 285 | 24,196,364 -> 17,142,216 | +439 B |

For `k_*`, use `measure_kernel` with the V6CLANG compiler and expected HL,
subtract `k_none` bytes and clocks, and compare `__bss_end` from the map.
This removes startup, including padding clear time. Shared `fannkuch` uses
full ROM and total `run_emul` clocks, checksum `0x10` in all five layouts.
The end-address delta is the change in the entire linked footprint, not
an additional cost to add to the ROM delta. Placement alone already
enables these gains; **do not attribute them to P1-P3**.

| Priority | Best existing tests | What still needs work |
|---|---|---|
| P1 | `k_bitreader`, `k_columns`, [fannkuch](../tests/benchmarks/src/fannkuch.c#L40) | Byte indexing controls. The first two use byte positions even though the column buffers span four pages. No exact hot masked word LUT in the matrix. |
| P1/P2 | [JPEG](../tests/benchmarks/src/jpeg_unpack.c#L133), `k_sort` | Try aligned `coeff[zigzag[k]]`, quantization pointer lookup, indexed word stores and adjacent elements. Require a real range proof, not just observed JPEG values. `k_sort` uses cursors and constant final loads; aligning `arr` alone saved nothing. |
| P2 | `k_strings`, `k_struct`, `k_structs`, `fannkuch` | Offset 128, record fields, neighboring bytes and stores. Aligning `buf` alone did not help strings. `text` padding is not worth 192 clocks by default. |
| P3 | `k_structs`, `k_struct`, `k_sort`, `k_plane_write`, JPEG | Forward/reverse five-byte records, word-pair walking, fixed planes and 64-byte pixel blocks. Both points kernels were unchanged with aligned `points`. Plane addressing already selects page bytes; inspect the remaining loop-exit pair compare. |
| Controls | `k_page_lookup`, `k_plane_write` | Fixed-address page selection is already active. Preserve volatile ordering and do not count arithmetic used for summation as address overhead. |

`k_columns` with only `flags` aligned is a mandatory negative performance
test: post-RA code saves and restores HL around `ADD M` in the inner loop.
The ROM shrank while clocks increased by 20%. Recheck all four placements.
For `fannkuch`, aligning `perm1` or `count` alone did not reduce ROM or
total clocks. Try packing rather than dedicating pages to every small array.

Lower priority: `k_fill`, `k_bytes`, `k_crc`, `k_delta8`, `k_carry_mask`,
`k_state_dispatch`, `k_bits` and `k_string` mostly walk pointers. An `& 7`
on a loaded value is not a masked address. `k_sieve`, `k_memset`,
`k_copy_dynamic`, shared `sieve` and [LZ4](../tests/benchmarks/src/lz4_unpack.c)
cross pages; never truncate their main cursors. The four LZ4 bank descriptors
are a small, infrequent exception. Shared `bsort` has a local array without
a page guarantee. Arithmetic-only kernels, shared `fib_crc`/`lfsr16` and
handwritten runtime assembly are regression controls, not primary targets.
JPEG, LZ4 and shared workloads other than `fannkuch` were assessed from
source, not retimed. Add dedicated scaled-word, subobject and tile probes
alongside these tests to measure the new compiler work directly.

## 5. Risks and mitigations

| Risk | Mitigation |
|---|---|
| High bits discarded too early | Prove the complete displacement, retain negative controls |
| Alignment padding dominates savings | Keep alignment opt-in; account for ROM, RAM and startup separately |
| Narrow update corrupts flags or exit pointer | Check liveness, one-past uses and boundary iterations |
| Existing induction already cheaper | Compare post-RA code and measured clocks; decline regressions |
| Linker-only facts mistaken for IR facts | Require actual declaration/alignment proof; never assume a window starts at zero |

## 6. Relationship to other improvements

Build on [Phase 2](./plan_phase2_address_and_flags.md) and
[Phase 4](./plan_phase4_code_density.md), especially BC preservation and
patched reloads. Do not undo existing flag reuse or count existing page
addressing as a new win. [Packed BSS](../lld/ELF/V6ClangPackedSections.cpp)
distinguishes anchors and windows; its NOBITS input sections require
alignment 1. It is not a placement mechanism for initialized constant LUTs.

## 7. Future enhancements

Consider compiler-visible window metadata only after P3 shows a measured
benefit. Keep automatic layout, cross-object packing and loop splitting
outside this plan. Add a dedicated word/pointer LUT benchmark if existing
workloads do not exercise the P1/P2 cases.

## 8. References

* [Architecture](../docs/V6ClangArchitecture.md), [build guide](../docs/V6ClangBuildGuide.md)
* [Benchmark methodology](../tests/benchmarks/README.md) and [results](../tests/benchmarks/results.md)
* [v6emul CLI](../tools/v6emul/docs/cli.md) and [v6asm CLI](../tools/v6asm/docs/cli.md)
* Old Tower `f4fd518`: [table layout](https://github.com/DenisGrachev/OldTowerVector06c/blob/f4fd518/include/tables.a80)
  and [sprite traversal](https://github.com/DenisGrachev/OldTowerVector06c/blob/f4fd518/include/sprites.a80).

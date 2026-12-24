# Phase 3: Immediate operands and dispatch

An invariant is a value that stays fixed for one invocation of a loop. It
can change on the next outer iteration. A patch site is an instruction whose
immediate bytes are written at runtime. O61 uses a patch site as spill storage:
`SHLD` writes two consecutive bytes of `LXI`, or `STA` writes one byte of
`MVI`. `MO_PATCH_IMM` and a label identify the operand at instruction offset
`+1`. A patched operand is not a compile-time constant.

```mermaid
flowchart LR
  A[Static stack eligibility] --> B[O61 spill and reload selection]
  B --> C[Patch writer and labeled reload]
  C --> D{Single use and high byte proven zero?}
  D -->|No| E[Keep word reload]
  D -->|Yes| F[Check control flow, aliases and cost]
  F -->|Safe and cheaper| G[Patch the arithmetic operand directly]
  F -->|Otherwise| E
```

## Work order

| Batch | Scope | Decision |
| --- | --- | --- |
| 3A (#12) | Reuse an existing word patch for a byte operand | Implemented for zero-high unsigned bounds. |
| 3B (#15) | Dense byte switches | Implemented compare reuse and unreachable default elimination. |
| 3C (#14) | Alternating row direction | Deferred: no proven net saving in the measured nests. |
| Follow-up | Spill placement | Preserve an addend in DE and load patched operands into their final registers. |

Keep stack-pointer streaming deferred. Do not add comparison kernels or
change their C algorithms. The [current report](../tests/benchmarks/results.md)
has a 0.848x geometric mean against x80cc `-O3` over 20 timed kernels.

## Assembly survey

Use the [runner](../tests/benchmarks/run_benchmarks.py) sources and target
`i8080-unknown-v6clang`. Emit `-S` for the five shared programs at `-O1`,
`-O2` and `-Os`; compile the nonrecursive comparison fixture at `-O2` with
each of the 25 `KERNEL` definitions and `k_none`. Generate the JPEG and LZ4
payload headers with the runner and inspect both measured and empty entries.
The four handwritten runtime benchmarks are regression controls, not compiler
optimization sites.

At `-O2`, count distinct O61 labels inside backward jump spans. Flag a label
if at least one enclosing span has no direct `STA` or `SHLD` to that label.
This screens existing reloads only. It is neither a dominance proof nor a
dynamic frequency measurement. Layout can omit paths or include unrelated
blocks. Counts include emitted functions, even if not linked into the ROM.

| Assembly unit | Patch sites in spans | Flagged | Interpretation |
| --- | ---: | ---: | --- |
| bsort / fib_crc / lfsr16 | 1 / 2 / 1 | 0 / 0 / 0 | No lead from this screen. |
| fannkuch | 7 | 1 | `CPI` already consumes the patched byte at `-O2` and `-Os`. |
| sieve | 6 | 1 | Word stride feeds address arithmetic; no immediate `DAD` on 8080. |
| Comparison module, `KERNEL=k_pressure` | 59 | 2 | `k_sort` and `k_structs` bounds, not `k_pressure` state. |
| LZ4 | 9 | 4 | Full pointers, short-circuit byte compares and shared slot reads. |
| JPEG | 57 | 10 | Includes duplicate code in `main` and `k_jpeg_unpack`. |

Count the common kernel module once. Separately check each generated `main`:
only `k_sort` has a flagged site there. `k_structs` and `k_strings` call the
out-of-line functions. `k_structs` has additional references to the bound
slot; classify every reference before considering reuse. Do not split an
`SHLD` into two noncontiguous immediate fields. LZ4 reads the end pointer
as a full word elsewhere. JPEG's `MVI A, patched; ADD H` costs 12 cycles,
the same as `MOV A,H; ADI patched`. Do not count this as a speedup.

## 3A: Bound patch

The [sort loop](../tests/benchmarks/src/x80cc_kernels.c#L93) compares an
incrementing word index against a bound in 1..31. The bound is invariant for
one inner loop, not the entire function. The signed array-element comparison
is unrelated. The existing [MVI fold](../llvm/lib/Target/V6Clang/V6ClangPeephole.cpp)
already transfers byte patch labels to ALU consumers. The new fold runs after
allocation and leaves the policy for generating self-modifying code unchanged.

| Location | Before | After |
| --- | --- | --- |
| Outer writer, `H=0` and `A=L` | `SHLD bound+1` | `STA bound+1` |
| Inner latch | `bound: LXI D,0; MOV A,C; SUB E; MOV A,B; SBB D; JC loop` | `MOV A,C; bound: SUI 0; MOV A,B; SBI 0; JC loop` |

`SUI` sets the low-byte borrow. `MOV` preserves it and `SBI 0` subtracts
the known zero high byte plus borrow. This retains the full unsigned word
comparison even for an index above 255. Never write a word into the new
one-byte field: the second byte would overwrite the next opcode.

### Paired experiment

Extract `k_sort` with `llvm-extract` from optimized target IR, compile with
`llc -march=v6clang -O2`, and link with a common driver defining `int arr[32]`
and returning `k_sort()`. Reassemble the unmodified control and a copy with
only the two substitutions above. Run both with `run_kernel_rom`. For the
early alternative, truncate both operands of the unsigned latch comparison
to `i8` in the extracted IR before `llc`.

| Isolated ROM | Raw bytes | Raw cycles | HL |
| --- | ---: | ---: | --- |
| Control, object and reassembled versions | 233 | 161,280 | `0x06A0` |
| Early comparison narrowing | 231 | 183,996 | `0x06A0` |
| Late assembly substitution | 232 | 159,172 | `0x06A0` |

The early form introduces five `STA` sites and a `PUSH`/`POP` pair in the
loop body. The late form saves four cycles per comparison and four per write:
`496 * 4 + 31 * 4 = 2,108` cycles. The full runner confirmed the same saving
for inlined `k_sort`: 193 to 192 adjusted bytes and 156,512 to 154,404 cycles
(-1.35%), checksum `0x06A0`. No other report row changed.

### Implementation and coverage

O61 records private HL word patches before it can remove the last static
slot. The peephole uses that provenance, not the presence of a surviving
stack object. It excludes functions with debug subprograms, calls or inline
assembly and rejects shared storage. The writer must dominate the loop
header from outside the loop. The latch must end in `JC` or `JNC` to it.

The [C regression](../tests/lit/CodeGen/V6Clang/patched-word-bound.c) checks
the patch at `-O2` and `-Os`, an unknown high byte, disabled O61 and debug
object emission. The object relocation targeted `SUI+1`. Separate emulator
runs repeated the patched 1..31 case and exercised the word fallback with
limits 0, 1, 31, 255 and 256, including zero trips and crossing `0x00ff`.
Both modes matched the host reference (`0xF460`).

### Implementation gates

1. Start from [O61](../llvm/lib/Target/V6Clang/V6ClangSpillPatchedReload.cpp)
   ownership, before debug frame references are finalized. Retain static-stack,
   writable-code and opt-out conditions. Require one writer and one labeled
   reload, no secondary reads, address escapes, shared slots or word-sized
   debug references. Reject ambiguous metadata. Do not rely on label spelling.
2. Prove the writer dominates the inner loop and the patch remains unchanged
   on every incoming path and backedge. In the first version require a local
   zero definition of H and `MOV L,A` with no clobber or alternate entry.
   Reject opaque calls, inline assembly, bundles and unmodeled effects.
3. Match a complete unsigned borrow chain using the loaded pair's low and
   high halves. Require the pair and its aliases dead on all outgoing edges,
   no other entry or symbol in the sequence and no intervening flag use.
   Preserve A, flags and debug locations. Transfer the patch label and target
   flag only to `SUI`. Recompute liveness and verify the emitted relocation.
4. Use [target costs](../llvm/lib/Target/V6Clang/V6ClangInstrCost.h) for the
   writer and each use, including any new moves. Keep the original on ties.
   Check size mode independently. Do not duplicate a patch for an unproven win.
5. Test matches and refusals with MIR and end-to-end C. Include bounds 0, 1,
   31, 255 and 256; indices just below, equal, above and crossing `0x00ff`;
   zero trips, repeated outer invocations, live pair halves, unknown H,
   changed A, shared readers, non-dominating writers and O61 disabled.

## 3B: Switch lowering

The [eight-way dispatch](../tests/benchmarks/src/x80cc_kernels.c#L451) masks
the selector with 7 and branches through a compare tree beginning with
`CPI 3; JM` and `CPI 5; JP`. Baseline: 200 bytes, 60,184 cycles, `0x0766`.
The selector repeats `1,0,3,2,5,4,7,6` 24 times. The original tree executes
2, 3, 4, 3, 4, 3, 4 and 4 tests for selectors 0 through 7 respectively.
The following costs exclude the common load, mask and case bodies.

| Strategy | Dispatch bytes | Mean cycles per selector |
| --- | ---: | ---: |
| Original compare tree | 44 | 66 |
| Balanced unsigned tree, three tests per path | 34 | 58.5 |
| Eight three-byte `JMP` entries with unaligned base | 37 | 68 |
| Simplified compare tree | 32 | 58 |

The balanced tree uses `ORA A` instead of `CPI` for the 0/1 split. The
table needs no range check after `ANI 7`. With BC and DE live, one possible
sequence is `MOV L,A; ADD A; ADD L; LXI H,table; ADD L; MOV L,A; MOV A,H;
ACI 0; MOV H,A; PCHL`. It needs a base relocation and eight case addresses.
The cost includes the selected `JMP` but assumes free HL. Preserving live HL
with a push and case-entry pops costs another 28 cycles. These alternatives
are instruction cost models, not measured ROMs. Generic `BR_JT` and `BRIND`
remain disabled in [target lowering](../llvm/lib/Target/V6Clang/V6ClangISelLowering.cpp).

The [branch pass](../llvm/lib/Target/V6Clang/V6ClangBranchOpt.cpp) walks up to
eight single-entry edges backwards. It filters the 256 possible accumulator
values by each taken or fallthrough condition, including the sign bit of the
wrapped byte subtraction for `JM`/`JP`. A preceding `ANI` can restrict the
set further. A final `CPI; JNZ` can disappear only if the comparison must be
equal and the fallthrough does not need the flags. Separately, an identical
unpatched `CPI` across a single incoming branch reuses its predecessor's flags.

The two impossible defaults save `48 * 20` cycles. Reusing the `CPI 5` flags
on the upper arm saves `72 * 8` more. The [regression](../tests/lit/CodeGen/V6Clang/byte-dispatch.c)
checks dense and sparse switches, including holes and shared destinations.
All 256 input bytes matched the host checksum `0xB1C2` at `-O2`, `-Os` and
with branch optimization disabled.

The complete runner measured 188 bytes and 58,648 cycles for `k_state_dispatch`
(`0x0766`), matching the predicted 1,536-cycle reduction. Flag reuse also
removed a repeated `CPI 0x69` in `k_string`: 129 to 127 bytes and 60,156 to
57,980 cycles (`0x2310`). All other workloads were unchanged.

## 3C: Traversal and spills

Serpentine traversal reverses alternate rows to reuse a cursor instead of
resetting it. Require proven independent row elements, no observable access
order changes and a reset cost exceeding direction control and extra spills.
`k_columns` writes a volatile port, JPEG emits ordered plane stores, and
sorting and prefix flips depend on prior writes. Do not reverse these loops
wholesale. Defer implementation until a legal, profitable nest is identified.

The [JPEG inverse transform](../tests/benchmarks/src/jpeg_unpack.c#L72) is
distinct from the ordered screen writes. Each 8-by-8 pass already advances
the basis and transposed output cursors inside the inner loop. The next row
needs a different input vector even if the direction changes. Reversing
alternate rows could avoid reloading the basis address, but needs opposite
strides and endpoint handling. It does not remove the cursor saves across
`dot8`. LZ4 match copies can overlap, and the sieve changes its stride and
starting multiple on each outer iteration. None provides a demonstrated win.

### Preserving an addend

`k_pressure` changes all eight state words. The [exchange pass](../llvm/lib/Target/V6Clang/V6ClangXchgOpt.cpp)
handles one temporary save separately from loop-invariant patching. With
`HL=x` and `DE=y` at entry, both sequences leave `BC=x+y` and `DE=y`:

| Before | After |
| --- | --- |
| `XCHG; PUSH H; DAD D` | `DAD D` |
| `MOV B,H; MOV C,L; SHLD patch+1` | `MOV B,H; MOV C,L; SHLD patch+1` |
| `POP H; XCHG; LHLD next` | `LHLD next` |

Commuting the addition preserves carry. The original restores `HL=x` before
the load, whereas the shorter sequence leaves `HL=x+y`. An immediate full
overwrite is therefore required. The optional store must target an O61
patch. The [MIR regression](../tests/lit/CodeGen/V6Clang/saved-word-add.ll)
checks the overwrite and rejects an intervening low-byte read.

Compared with [2D](plan_phase2_address_and_flags.md), each of 32 iterations
saves two exchanges and one push/pop pair: `32 * (4 + 16 + 12 + 4) = 1,152`
cycles. The runner confirmed 361 to 357 bytes and 42,056 to 40,904 cycles
(`0x20C7`), with all other workloads unchanged. The 256-input aggregate
remained `0xBA82` at `-O2` and `-Os`;
the inlined `-O2` driver exercised the fold.

### Reload placement

The exchange pass keeps patch instructions at their original addresses
relative to their labels. It changes register operands, not the immediate
fields or their writers. Three cases avoid moving a freshly reloaded value:

* Two consecutive `LXI` loads into HL and DE followed by `XCHG` can load
   directly into the opposite pairs.
* Between two exchanges, rename H/L and D/E in register moves and XORs.
   An `LXI B` reload is independent of the pair exchange. Memory operations
   and implicit HL users such as `DAD` stop the match.
* When a byte reload feeds both a word update and a later copy into A,
   load A directly and copy it to E. `LHLD; DAD D; SHLD` leaves
   A intact. The original byte register must be dead after the copy,
   including through a live BC pair or a successor.

In the inlined `k_pressure` loop, six exchanges and one `MOV A,C` disappear
per iteration, plus six exchanges on exit. The emulator charges four cycles
for `XCHG` and eight for `MOV A,C` (opcode `0x79`), giving
`32 * (6 * 4 + 8) + 6 * 4 = 1,048` cycles. The backend's `MOVrr` estimate
of four cycles understates this saving by 128 cycles. These transformations
reduce both size and time under either estimate.

The full runner measured 357 to 344 bytes and 40,904 to 39,856 cycles
(`0x20C7`). The 256-input aggregate stayed `0xBA82` in both modes. `k_sort`
and `k_longs` each saved two bytes and eight cycles; `sieve` saved one byte
and four cycles in each V6CLANG build. No other workload changed.

## Validation

Mirror changed backend files into `llvm-project` before rebuilding. Run
focused `-verify-machineinstrs` tests, `tests/run_all.py --no-benchmarks`,
and the complete benchmark runner into a separate report. Compare all
checksums, ROM sizes, cycles, LZ4 bytes and JPEG screen output with the
baseline. Treat the existing Windows `debug-v6asm-mixed.test` path mismatch
separately. Publish only verified runner results, not assembly projections.
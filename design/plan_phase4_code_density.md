# Phase 4: Smaller 8080 sequences without slower loops

## Terms and dependencies

A **cursor** is the address of the current element. A **stride** is the
increment in bytes. **Distance** is the unsigned byte offset from the cursor
to the last legal element, inclusive of zero. A **preheader** is the block
that initializes these values before control enters a loop. A **patch** is
a spill stored in the immediate operand of a later instruction.

```mermaid
flowchart LR
    Bounds[Loop bounds and stride proofs] --> Init[Cursor and distance initialization]
    Init --> Select[8080 instruction selection]
    Select --> RA[Register allocation]
    RA --> Spill[Spills and patched reloads]
    Spill --> ROM[Linked ROM]
    Costs[Instruction sizes and clocks] --> Select
    ROM --> Check[Emulator checksum and clocks]
    Empty[Same ROM with main returning immediately] --> Check
```

The [timing model](../docs/V6ClangInstructionTimings.md) prices candidate
sequences. The [benchmark runner](../tests/benchmarks/run_benchmarks.py)
measures the linked result. It subtracts each image's own startup and shutdown,
then subtracts `k_none` for that compiler and mode. Reported bytes are the
extra ROM footprint, including data and padding, not just instruction bytes.

## 4A: Loop setup

Start with [k_sieve](../tests/benchmarks/src/x80cc_kernels.c#L110). Its fill
writes 1,024 bytes. Its scan counts primes and marks multiples starting at
`j = 2*i` while `j < 1024`. V6CLANG inlines it into `main`; x80cc jumps from
`_main` to the sieve routine. Compare those executed paths, not unused labels.

### Measurements

The [published results](../tests/benchmarks/results.md) use V6CLANG `-O2`
and x80cc `-O3 --target=test`. Both compiler transformations reproduced the
assembly measurements on v6emul `38094e6`. The combined compiler ROM was
byte-identical to the combined assembly probe.
All runs returned `HL = 0x00AC` (172). The reassembled control matched the
compiler ROM byte for byte, including the packed entry point and BSS layout.

| Variant | ROM bytes | Raw clocks | Extra bytes | Adjusted clocks |
|---|---:|---:|---:|---:|
| Before 4A / assembly control | 161 | 451,928 | 126 | 284,676 |
| Cursor-derived distance only | 136 | 435,632 | 101 | 268,380 |
| Cursor plus fill countdown | 130 | 435,032 | 95 | 267,780 |
| x80cc reference | 340 | n/a | 96 | 291,188 |

The runner independently confirmed the control and combined result after
startup removal: 284,688 and 267,792 clocks. `k_none` costs 35 bytes and 12
clocks for V6CLANG. The intermediate row uses the measured raw delta with the
same BSS length and startup path. The combined target saves 31 bytes and
16,896 clocks relative to V6CLANG. Keep the benchmark source unchanged.

### Compiler results

The [accumulator planner](../llvm/lib/Target/V6Clang/V6ClangAccumulatorPlanning.cpp)
follows hoisted `LXI` definitions and replaces the shared doubled index only
when both results feed loop PHIs. The [post-RA expansion](../llvm/lib/Target/V6Clang/V6ClangInstrInfo.cpp)
emits the relocated subtraction and selects a spare byte for eligible fills.
The fill optimization also reduced `k_memset` from 91 to 79 bytes and from
32,268 to 31,328 clocks. No other benchmark row changed. The 20-kernel
geometric mean fell from 0.848x to 0.844x.

At both `-O2` and `-Os`, the full 1,024-byte sieve buffer matched a host
reference. Separate offset fills preserved the surrounding bytes at lengths
0, 8, 64, 300, 1024, 1027, 2040, 2048 and 2056 in both modes. The existing
size-mode unrolling restriction remains in effect.

### 4A.1: Derive distance from the cursor

Both compilers already advance the cursor and subtract the stride in the
marking loop. The opportunity is before it. V6CLANG computes `2*i`, patches
two reloads with that value, and saves and restores the stride through a
third patch and a stack round trip. x80cc keeps the doubled index in DE and
uses immediate bytes for the bound, but still saves the cursor on the stack.

At the existing guarded entry, BC holds `i`. Set HL to `base + 2*i` and
compute DE as `(base + limit - 1) - HL`. The base cancels in 16-bit arithmetic.
For a relocatable base, extract both bytes **after** adding the offset. The
measured replacement for the setup between the guard and first store is:

```asm
LXI H, flags
DAD B
DAD B
MVI A, <(flags+1023)
SUB L
MOV E, A
MVI A, >(flags+1023)
SBB H
MOV D, A
```

BC remains intact. `MOV` and `MVI` preserve the borrow from `SUB` to `SBB`.
The first store still uses HL; the existing distance update and `JNC` remain
unchanged. Setup falls from 38 bytes / 244 clocks to 13 bytes / 76 clocks.
The 97 primes below 512 enter this path, explaining `97 * 168 = 16,296`
clocks saved. The outer guard still skips marking for larger primes.

1. Start at the [distance initialization](../llvm/lib/Target/V6Clang/V6ClangLoopPointerInduction.cpp#L238).
   Trace the paired preheader values through SelectionDAG and pre-RA MIR.
   Preserve the existing initial-bound and non-wrapping step proofs. Check
   whether IR simplification would cancel the shared cursor before selection.
2. Prefer a paired lowering before allocation if independent selection keeps
   both the index and cursor live. Require the same base, byte units, a
   representable constant last-element relocation, and a cheap cursor recipe.
   Model A and FLAGS clobbers and output/stride interference. Do not match
   specific register names, patch numbers, array names or sieve constants.
3. Reject unsupported address spaces, lost pointer provenance, unknown bounds,
   extra uses requiring the original index, or a non-profitable sequence.
   Do not introduce an out-of-object `inbounds` GEP or infer ordering from a
   wrapped address. Never remove patch stores by assuming they are private.
4. Test relocated bases crossing a page, low-byte borrow and no borrow, first
   and last valid starts, zero-trip guards, and a final distance equal to the
   stride. Include negative cases for different bases and live clobbers.

### 4A.2: Count unrolled groups

V6CLANG compares both address bytes against the end of the fill. x80cc uses
a split countdown. Here the exact trip count after unrolling fits one byte.
Use `MVI C,128` before the group and `DCR C; JNZ fill` after it. Preserve all
eight `MOV M,B; INX H` pairs and the final pointer. C is overwritten by
`LXI B,2` before its next use in this example.

The old exit check costs 24 clocks per group plus four high-byte checks.
The new path costs eight clocks once and 20 per group. This saves six bytes
and `128 * 4 + 4 * 24 - 8 = 600` clocks **on top of** 4A.1.

Review the existing countdown logic in the loop induction pass first. Require
an exact positive group count, unchanged remainder handling, and a free byte
without live pair aliases. Preserve live-out flags or decline. Test 1, 128,
255 and 256 groups (zero encoding only for a proved 256 iterations), plus
zero trips, 257 groups, partial groups and register pressure. Reject changes
that add spills or change the number or order of visible accesses.

## 4B: Byte arithmetic and bit streams

The carry flag holds the next input bit. A patched reload is an instruction
whose immediate bytes are written at run time by a spill store. The store
and the label on the reload must stay paired.

| Kernel | Phase 4A bytes / clocks | Phase 4B bytes / clocks | Clocks saved |
|---|---:|---:|---:|
| `k_bitreader` | 107 / 92,012 | 102 / 77,724 | 14,288 |
| `k_carry_mask` | 72 / 54,860 | 71 / 53,324 | 1,536 |
| `k_bits` | 156 / 103,532 | 155 / 102,332 | 1,200 |
| `k_struct` | 96 / 8,264 | 95 / 8,136 | 128 |

The [full matrix](../tests/benchmarks/results.md) showed no other workload
changes. The 20-kernel geometric mean cycle ratio against x80cc `-O3` fell
from 0.844x to 0.835x.

* **Conditional add.** After carry reuse, `MOV D,B; MOV E,C; JC add;
  LXI D,0; add: DAD D` becomes `JNC skip; DAD B; skip:`. The zero path
  skips the add entirely. Require a real zero, dead temporary pair (including
  both halves) and dead outgoing flags: even adding zero changes carry.
  Invert the branch weights with the condition. Six input streams at `-O2`
  and `-Os` matched a host reference, including 16-bit wraparound.
* **Byte update.** `MOV A,E; INR A; MOV E,A` becomes `INR E; MOV A,E`.
  Both results remain available for a following nonzero compare. `DCR` works
  the same way. The update preserves carry, and the move preserves all flags.
  Removing one move saves eight clocks on each of 192 iterations.
* **Cursor restoration.** When the load/store pass selects a one-step walk,
  `PUSH H; DCX H; SHLD patch+1; POP H` becomes `DCX H; SHLD patch+1; INX H`.
  The opposite direction uses `DCX` to restore HL. The pointer update and
  patch store remain ordered. Replacing the 28-clock save/restore with an
  eight-clock inverse step saves 20 clocks on each of 60 refills.

## 4C: Repeated work in string and shift loops

Two identical loop bodies can have different continuations. Outlining the
two eight-byte string copy loops into a subroutine would replace 16 bytes
with eight bytes of code, one `RET` and two three-byte `CALL`s (including
their address operands). Saving one byte would cost `16 * (24 + 12) = 576`
clocks across eight outer iterations. Keep the loops inline.

**Independent cursor loads.** In both reversal preheaders, a pointer takes
a step and immediately undoes it around a load of another register pair.
`DCX H; LXI B,buf+128; INX H` reduces to `LXI B,buf+128`. The relocation
and flags are unchanged. Reject stack steps, dependent loads, protected
instructions and mismatched pairs. Both directions work modulo 65536.
The cursor-only build changed just `k_strings`: 369 to 365 bytes and
187,688 to 187,432 clocks (`2 * 8 * 16` saved), checksum `0xFF4E`.

**Rotate carry.** The two byte loops in `fib_crc` each use `RAR` to shift
the low byte through carry. Carry then holds the old bit zero. Instead of
saving that byte before the shift and executing `MOV A,D; ANI 1; JZ` after
it, branch with `JNC` immediately after the result store. `JNZ` becomes
`JC`. Require the same unmodified source, an unused saved copy, and dead
accumulator, saved register and flags on both outgoing edges.

This removes two moves and one immediate mask per copy, with no new branch
or relocation. Across 24 words, two bytes per word and eight bits per byte,
the saving is `384 * 24 = 9,216` clocks. The combined build reduced
`fib_crc` from 158 to 150 bytes and 53,272 to 44,056 clocks in all three
reported V6CLANG modes. No other benchmark rows changed beyond `k_strings`.

## 4D: Remove copies exposed by carry reuse

After the carry rewrite, the normal path can load the state directly into
A instead of using `MVI E,0; MOV A,E`. Retarget the existing `MVI` only when
the copy is the last use of the temporary. Its patch label and immediate
remain in place, so both `STA label+1` stores still update the same byte.
On refill, `LDAX D; MOV E,A; ADD A` loses the move only if E is dead.

For `k_bitreader`, 512 normal steps and 64 refills each save one eight-clock
move. The emulator measured 102 to 100 bytes and 77,724 to 73,116 clocks
with checksum `0x159E`. Six streams matched the host reference at `-O2` and
`-Os`. The 20-kernel cycle ratio fell from 0.835x to 0.832x.

## 4E: Preserve BC during indexed address formation

With a byte index in E and the address needed in DE, keep BC in place.
Load the base into HL and clear D to zero-extend E:

```asm
LXI H,base
MVI D,0
DAD D
XCHG
```

The sum and carry are unchanged because the operands of `DAD` are reversed.
After `XCHG`, HL contains the index instead of the saved BC. Require an
immediate full overwrite of HL; even a read of L before it prevents the fold.
The following patched reload keeps its label and immediate.

Five fewer register moves and one fewer `PUSH`/`POP` pair save seven bytes
and 68 clocks per refill. Across 64 refills, `k_bitreader` fell from 100 B /
73,116 clocks to 93 B / 68,764 clocks with checksum `0x159E`. Six streams
matched the reference at both `-O2` and `-Os`. The 20-kernel cycle ratio fell
from 0.832x to 0.830x; all other workloads were unchanged.

## 4F: Forward a patched byte through address setup

The refill position is the runtime immediate of `MVI E,0`. Capture it with
`MOV A,E` before `XCHG` overwrites E. The later `INR A` and `STA` then
update the same patch without reloading its byte with `LDA`.

Require a matching patch symbol in the same block and no intervening read
or write of A. Permit only register address setup and `SHLD` to a distinct
private patch. Keep the original labelled immediate and both patch stores.

Replacing a three-byte, 16-clock load with a one-byte, eight-clock move
saves 512 clocks over 64 refills. `k_bitreader` measured 91 B / 68,252 clocks
with checksum `0x159E`, down from 93 B / 68,764 clocks. All other benchmark
rows were unchanged. Six streams matched the reference at `-O2` and `-Os`.

## 4G: Zero-extend a patched byte with LXI

The 8080 encodes the low byte of an `LXI` immediate at the same offset as
the byte in `MVI`. Replacing labelled `MVI E,0` and a later `MVI D,0` with
`LXI D,0` keeps `STA label+1` writing only E's immediate. The high byte at
`label+2` stays zero. The same layout applies to BC and HL.

Combine after byte forwarding so `MOV A,E` still captures the position.
Require a real, unpatched zero for the high byte. Between loads, permit only
plain `MOV`, `SHLD` and `LXI` instructions that neither read the high byte
nor overwrite either half, including through the pair.

One `LXI` costs 3 bytes and 12 clocks versus 4 bytes and 16 clocks for two
`MVI`s. Across 64 refills, `k_bitreader` fell from 91 B / 68,252 clocks to
90 B / 67,996 clocks with checksum `0x159E`. The LZ4 executable fell from
631 to 630 bytes and saved 540 clocks. The 20-kernel ratio reached 0.829x.

## 4H: Share a reload and delay a cursor step

When both single-entry successors load HL from the same patch, move the
labelled `LXI H` before the conditional jump. It preserves flags, so the
other arm no longer needs `LHLD`. In `k_bits`, this reduced 155 B / 102,332
clocks to 152 B / 100,572 clocks. The 220 additions each save eight clocks.

On refill, copy the advanced cursor into BC before stepping HL back to the
byte being read. This removes the temporary patched store, inverse step and
reload. Require an unshared patch and intervening copies that preserve HL.
Keep the actual cursor store. Across 60 refills this saved another 2,400
clocks, reaching 145 B / 98,172 clocks with checksum `0xCD14`.

For byte zero tests with A dead, `XRA A; CMP H` tests zero minus H. This
preserves equality but can reverse the sign. Reserve that sequence for
branches that consume only Z. `XRA A; ORA H` sets sign and parity from H
itself at the same size and cost. The 352-bit `refill` fixture now matches
all six reference streams at both `-O2` and `-Os` with `-fwrapv`, including
61,776 for the all-ones stream.

Keep `k_memset` as a speed control: its larger image buys a substantial cycle
advantage. Do not trade that away simply to match another compiler's size.
No new comparison kernels, workload changes or stack-pointer streaming.

## Acceptance

- Implement 4A.1 and 4A.2 independently. Compare each to its immediate control
  and the combined build to [the baseline](../tests/benchmarks/results.md).
- Add preheader and loop tests with `-verify-machineinstrs` at `-O2` and
  `-Os`. Check emitted relocations and executable behavior, not label numbers.
  Compare the entire marked buffer against a reference in isolated tests;
  the count alone cannot detect every incorrect write.
- Rebuild the mirrored backend. Run focused lit tests, the full non-benchmark
  suites and the complete benchmark matrix with the fixed emulator. Track
  the existing Windows `debug-v6asm-mixed.test` failure separately.
- Require unchanged checksums, smaller code and no slowdown on the target
  path. Investigate every regression individually, including `-O1`, shared
  programs and decompression. Keep the 20-kernel cycle ratio at or below
  0.848x; do not use a rounded mean to hide regressions.
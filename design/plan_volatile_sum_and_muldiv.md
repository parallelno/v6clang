# Closing the volatile sum and unsigned arithmetic gaps

Status: P1–P4 implemented and measured against `601dbba`. Original investigation
baseline: `fed1e4c`. Do not change the [benchmark source](../tests/benchmarks/src/x80cc_kernels.c),
its volatile accesses, or its expected checksums.

## Implementation results

Measurements from the non-recursive fixture at `-O2`, with each stage
enabled cumulatively. The tables below this section describe the original
investigation and hand-written prototypes, not the final generated code.

| Stage | Kernel | Net bytes | Clocks | HL |
|---|---|---:|---:|---|
| P1 pair IV and invariant bound | `k_sum` | 23 | 15,260 | `0x4E84` |
| P2 biased period | `k_muldiv` | 190 | 295,036 | `0xE5E1` |
| P3 bounded divider | `k_muldiv` | 179 | 114,460 | `0xE5E1` |
| P4 square recurrence and dead truncation removal | `k_muldiv` | 119 | 99,144 | `0xE5E1` |

[Accumulator planning](../llvm/lib/Target/V6Clang/V6ClangAccumulatorPlanning.cpp)
retains the original memory operations. The compact loop meets the gate
without unrolling. [Loop arithmetic](../llvm/lib/Target/V6Clang/V6ClangLoopArithmetic.cpp)
runs before LSR, restricting recurrences to single-block loops with at least
eight known trips and no wrap among the values consumed. The first version
of P4 used 143 bytes / 105,620 clocks: removing a dead truncation left by
P2 let LSR discard the redundant original counter.

[Type narrowing](../llvm/lib/Target/V6Clang/V6ClangTypeNarrowing.cpp) proves
the divisor range after LSR. The final arithmetic loop calls only
`__v6clang_udiv_small`. Emulator batches checked all 65,536 dividends for
every divisor from 1 to 128 against host division at `-O2`, and all
dividends for 1, 3, 7, 127 and 128 at `-Os`. The generic helper still
returns quotient `0xffff` and remainder zero for division by zero.

The guarded period regression also exposed a parallel-copy bug in
`V6CLANG_BUILD_PAIR`: building DE from low D and high E overwrote D
before reading it. Expansion now orders overlapping copies and uses A
for a true swap, preserving it when live.

## 1. Reproduced baseline

The [runner](../tests/benchmarks/run_benchmarks.py#L470) measures net bytes
and Vector-06C clocks: subtract the same ROM's empty-main overhead, then
subtract `k_none`. Bytes include linked helpers and padding, not just the loop.

| Kernel | V6CLANG -O2 | x80cc -O3 | HL |
|---|---:|---:|---:|
| `k_sum` | 31 B / 32,848 | 26 B / 15,272 | `0x4E84` |
| `k_muldiv` | 237 B / 592,852 | 503 B / 213,452 | `0xE5E1` |

Two independent problems. Neither needs page alignment, constant folding,
benchmark-specific recognition or a global increase in unroll thresholds.

## 2. P1 - Keep the volatile word update in HL

[The sum](../tests/benchmarks/src/x80cc_kernels.c#L42) has 200 iterations.
CodeGenPrepare already has a good byte IV, zero-extended for the word add.
After `virtregrewriter`, A holds the IV and L holds the invariant zero.
`BUILD_PAIR` builds DE every trip. `LOAD16_G` targets BC but needs HL,
so it saves live L with `PUSH H`/`POP H`. The add targets DE, clobbers A
in the pseudo, and needs copies and exchanges. The save is **correct**:
removing it without changing allocation previously corrupted the sum.
x80cc instead keeps the index pair live and uses HL for the memory update.

### Measured target

Temporary naked `main` probes, with a volatile word in BSS, used this
schedule. The initial store and final reread are both required.

```asm
        LXI H,0
        SHLD total
        LXI B,1
        MVI A,201
loop:   LHLD total
        DAD B
        SHLD total
        INX B
        CMP C
        JNZ loop
        LHLD total
        RET
```

| Schedule | Net bytes | Clocks |
|---|---:|---:|
| Pair IV, A countdown (`DCR A; JNZ`) | 23 | 16,060 |
| Pair IV, invariant exclusive bound in A | 23 | 15,260 |
| Same, two updates per test | 31 | 13,660 |
| Same, four updates per test | 47 | 12,860 |

1. In [accumulator planning](../llvm/lib/Target/V6Clang/V6ClangAccumulatorPlanning.cpp),
   recognize a single-block fixed-trip loop containing a direct word load,
   an add of a zero-extended unit IV, and a store back to the same address.
   Require single-use intermediates, no calls or interfering accesses, and
   prove the **used** values fit a byte. Start with constant bounds, no
   escaping IV and no wrap. Do not reorder, combine or delete volatile
   operations. Match by data flow, not symbol name or trip count.
2. Hoist pair initialization and carry the pair rather than rebuilding it.
   Prefer BC/DE for the IV and HL for the load/add/store. Inspect MIR before
   and after allocation. If hints fail, use a constrained DAD form with
   accurate A/flag effects, not weaker liveness checks in
   [pseudo expansion](../llvm/lib/Target/V6Clang/V6ClangInstrInfo.cpp#L2698).
   Keep a bound in A only if the entire update preserves A. Otherwise use
   the countdown or ordinary comparison. Check exit sense and flag users.
3. Ship the compact loop first. Consider two-way unrolling separately only
   at speed settings with even exact trips and a measured size budget.
   Preserve each intermediate volatile store and reload.

**Gate:** at most 26 B and 16,100 clocks; aim for 15,260. Check the
inlined main as well as the standalone function. No per-trip stack traffic,
pair rebuild or `XCHG` in the simple case.

## 3. P2 - Replace periodic unsigned remainders before LSR

For [the arithmetic loop](../tests/benchmarks/src/x80cc_kernels.c#L129),
the pre-LSR IR still contains `urem i8 (trunc i16 i), 7` followed by
`+1`. Loop Strength Reduction (LSR) rewrites this into a quotient,
multiply and subtraction. By CodeGenPrepare there are three byte PHIs
starting at 1, 2 and 1. Each of 99 trips executes:

1. `__udivhi3` for the promoted byte quotient by 7;
2. `__mulqi3` to multiply that quotient back by 7;
3. `__v6clang_mul_u8` for the square;
4. `__udivhi3` for the actual quotient.

That is 396 loop calls, excluding nested calls, with patched spills across
them. x80cc keeps one index and calls remainder, multiply and divide. Its
larger linked runtime also has specialized cases. A faster divider alone
does not remove the redundant work.

1. Run a narrow IR transform **before** generic LSR. The current
   [target IR passes](../llvm/lib/Target/V6Clang/V6ClangTargetMachine.cpp#L197)
   run after `TargetPassConfig::addIRPasses()`, too late to see `urem`.
   Use the target pipeline, not a generic LLVM change. Skip `optnone`.
2. Match an unsigned unit-step recurrence with constant start and small
   constant non-power-of-two modulus `m`. Use ScalarEvolution to prove no
   wrap in the actual remainder input, including any truncation. Initially
   require a preheader, single latch, exact bounded trip count and no
   simultaneous quotient use. Leave signed, wrapping and unknown cases alone.
3. Carry `r = start % m`, advance by one, reset at `m`. For a single-use
   `r+1`, carry the biased value directly: here start at 2, advance through
   7, reset to 1. Prove the bias and reset comparison representable. Preserve
   entry guards, poison semantics, all other IV uses and the original exit.
   Make the divisor range visible to P3; verify it survives LSR.

**Gate:** only square and final quotient calls remain; no multiply-back
or extra quotient. Target <= 200 B / 310,000 clocks. Reject a transformation
that introduces more spills than it saves on small trip counts.

## 4. P3 - Specialize unsigned quotient by a proven small divisor

The [runtime](../compiler-rt/lib/builtins/v6clang/include/v6clang_arith.h#L203)
uses 16 rounds with a two-byte remainder, trial subtraction, repeated
subtraction on success, and PSW stack traffic to preserve the counter.
For the remaining division, the dividend needs 16 bits but the divisor
is 1..7. Do not narrow the dividend or quotient.

1. Add a separate header-only quotient helper for `1 <= d <= 128` using
   the normal word ABI (HL dividend/result, DE divisor). Remainder A starts
   at zero. Each round shifts the next dividend bit into A. Since `r < d`,
   `2*r + bit <= 255`; no ninth bit is lost. `DAD H` clears bit zero,
   so `INR L` sets the quotient bit without a carry into H.

   ```asm
           XRA A
           MVI B,4
   round:  ; Repeat the following step four times with distinct skip labels.
           DAD H
           RAL
           CMP E
           JC skip
           SUB E
           INR L
   skip:   ; ... three more steps ...
           DCR B
           JNZ round
           RET
   ```

2. Follow the existing [narrow multiply lowering](../llvm/lib/Target/V6Clang/V6ClangTypeNarrowing.cpp#L432)
   and runtime conventions. Prove the range at the selection point, or
   select while the original expression still exposes it. Give ordinary
   constant/power-of-two simplifications priority. Keep the existing ABI,
   call masks and generic paths for zero, larger or unknown divisors,
   signed operations and shared quotient/remainder. Do not break fused
   divmod. Check helper inclusion and garbage collection across TUs.
3. Prefer four steps per branch for speed; test a compact loop for `-Os`.
   Account for linking both division bodies if a generic call remains.

**Gate with P2:** <= 210 B / 150,000 clocks. Aim for 120,208 clocks at
`-O2`. P2 and P3 together are the main win; P4 is not a prerequisite.

## 5. P4 - Optional strength reduction of repeated squares

For an unsigned, non-wrapping unit IV, initialize `sq = start*start` and
update `sq += 2*i + 1` after consuming the old value. Preserve the original
product width and modular behavior; do not infer new `nuw`/`nsw` flags.
Require a profitable trip count and compare live ranges across the divide.
Test a derived increment before introducing another carried difference.
In the generic-divider probe a separate delta cost 2 B and 2,760 clocks
more than deriving the increment. Avoid rewriting unrelated multiplies.

**Gate with P2/P3:** <= 150 B / 110,000 clocks, no multiplication libcall.
Keep this separate from P2 so either optimization can be evaluated alone.

## 6. Evidence and verification

Temporary C variants kept `volatile unsigned s`, 99 ordered updates and
the final read. The helper was a naked function with the step above.
All rows returned `0xE5E1`. These are measured opportunities, **not**
results from a modified backend. The division-only probes used explicit
helper calls, so allocation and inlining can differ from automatic lowering.

| Arithmetic variant | Net bytes | Clocks |
|---|---:|---:|
| Original | 237 | 592,852 |
| Square recurrence only | 171 | 576,872 |
| Small divider only for final quotient, four steps | 294 | 417,856 |
| Small divider for both quotients, four steps | 213 | 294,424 |
| Periodic denominator only | 190 | 295,204 |
| Periodic denominator + square recurrence | 120 | 275,024 |
| Periodic denominator + small divider, one step | 172 | 143,968 |
| Periodic denominator + small divider, four steps | 196 | 120,208 |
| Both recurrences + small divider, one step | 104 | 123,792 |
| Both recurrences + small divider, four steps | 128 | 100,032 |
| Both recurrences + small divider, fully unrolled | 218 | 91,320 |

For each stage:

- Inspect `-print-before=loop-reduce`, `-print-after=codegenprepare`,
  `-print-after=virtregrewriter`, map and final assembly with the runner's
  non-recursive fixture. Add lit checks at `-O2` and `-Os` with machine
  verification. Check volatile access order and counts, not just final HL.
- Exercise zero/one/odd trips, different starts, byte boundaries, live
  halves, extra IV users and a wrapping truncated counter (255 to 0).
  Test moduli 3, 7, 10, powers of two and unknown divisors. Compare
  intermediate sequences against a host reference, not only final sums.
- Validate the divider against host integer division across all 16-bit
  dividends for divisors 1..128 in batches, including 127 and 128.
  Verify fallback at 0, 129, 255 and 256, and unchanged signed/divmod
  behavior. Test runtime zero semantics directly, not C division by zero.
- Run [emulator regressions](../tests/run_emulator_tests.py), lit and
  the full benchmark matrix including runtime arithmetic, JPEG and LZ4.
  Compare size and clocks against the preceding stage. Keep published
  fixtures unchanged and report any regressions before enabling by default.

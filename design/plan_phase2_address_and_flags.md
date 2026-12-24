# Phase 2: Address and flag reuse

An HL cursor is a running address in the 8080 HL register pair. Flag reuse
means consuming two results of one instruction before either flag is overwritten.
These are independent work items: the bitreader does not depend on HL planning.

## Work order

Keep the original roadmap IDs for cross-reference.

| ID | Work | Status |
| --- | --- | --- |
| 6 | Group constant-stride memory accesses | Bounded page offsets and local reuse of an existing constant pair implemented. |
| 7 | Track dynamic HL cursors | 2A: local BC/DE-relative tracking implemented. |
| 13 | Reuse multiple flags from one instruction (moved from Phase 3) | 2C: byte doubling supplies zero and carry across a checked two-way join. |
| 5 follow-up | Reduce dynamic copy register pressure | Countdown conversion implemented for fill and checksum loops. The copy loop already ran without spills. |
| 8 | Perform multi-byte arithmetic directly against memory | 2B: in-place i16 add and subtract implemented. |
| 9 | Schedule independent structure field accesses | 2B: contiguous pairs of independent word updates implemented. |
| 10 | Account for register pressure when choosing traversal order | 2D: pressure-scored arithmetic traversal and bidirectional source cursors implemented. |

Phase 3 retains #12 (loop-invariant immediate patching), #14 (serpentine
traversal) and #15 (switch lowering). Stack-based fills (#11) remain deferred.

## 2A: Local address reuse

After register allocation, the [load/store pass](../llvm/lib/Target/V6Clang/V6ClangLoadStoreOpt.cpp)
tracks `HL = base + offset` modulo 65536 within one block. A pair copy or
`LXI H, offset; DAD base` establishes the relation. Moving either pair changes
the offset. `XCHG` negates it for DE; it does not justify discarding a live DE.
Unknown writes to either half, calls, inline assembly and patched instructions
invalidate the relation. Memory operations stay in source order.

Compare the cost of rebuilding with `INX`/`DCX` steps and, for a known stride
already in the other pair, a single `DAD`. Use the target's size, balanced or
speed cost model. Only replace an addition when a later instruction overwrites
carry before any flag use. Do not allocate a scratch pair or add spills.
Grouping across blocks and reordering accesses are outside this local pass.

Acceptance: verify forward and reverse steps, stride reuse, partial writes and
live carry with the [MIR cases](../tests/lit/CodeGen/V6Clang/dynamic-cursor.ll).
Compare `-O2` ROM bytes, emulator cycles and checksums for `k_struct`, `k_structs`,
`k_columns`, `k_pressure` and `k_plane_write`. Check `-Os` and the runtime suites.

## 2B: Memory arithmetic and traversal

The [selector](../llvm/lib/Target/V6Clang/V6ClangISelDAGToDAG.cpp) combines
a simple, single-use word load, add or subtract, and store to the same pointer.
The load chain must feed the store directly or through a single-use join whose
other dependencies are preserved. Volatile and atomic accesses are excluded.
The [expander](../llvm/lib/Target/V6Clang/V6ClangInstrInfo.cpp) uses `ADD M`
and `ADC M` for addition. Subtraction loads each destination byte into A before
`SUB` or `SBB` to preserve operand order. `INX H` leaves carry intact. Restore
the pointer if live, or advance it to the following field when requested.

The [pre-allocation planner](../llvm/lib/Target/V6Clang/V6ClangAccumulatorPlanning.cpp)
can load two adjacent source words before updating two adjacent destinations
when the common base and byte offsets prove the ranges disjoint. Both operands
and the pointer occupy all three pairs. Keep the original load order for a
live-through virtual value or an outgoing control-flow edge. This choice is
local, not a general forward/reverse loop cost model. The [regressions](../tests/lit/CodeGen/V6Clang/word-update.ll)
cover both schedules, borrow, pointer restoration, overlap and volatile access.

The reverse `k_plane_write` checksum holds the sum in HL rather than a pointer.
It needs a different allocation strategy; `k_pressure` and `k_plane_write`
did not improve in this batch.

## Measurements

Adjusted Vector-06C cycles at `-O2`, excluding the empty entry point:

| Kernel | Phase 1 | Before 2A |
| --- | ---: | ---: |
| `k_plane_write` | 53,848 | 32,088 |
| `k_bitreader` | 206,952 | 132,708 |
| `k_copy_dynamic` | 101,064 | 62,940 |

Only two benchmark rows changed in 2A. All reported checksums stayed the same.

| Kernel | Before 2A | After 2A | ROM bytes before / after |
| --- | ---: | ---: | ---: |
| `k_structs` | 71,020 | 70,764 | 418 / 415 |
| `k_bits` | 104,012 | 103,532 | 157 / 156 |

In `k_structs`, HL already equals `DE + 3` after the second field store.
One `INX H` replaces `LXI H, 4; DAD D`, saving 16 cycles per iteration.
The other focus kernels (`k_struct`, `k_columns`, `k_pressure` and
`k_plane_write`) were unchanged.

2B compared with 2A, with unchanged checksums and JPEG screen output:

| Workload | Before 2B | After 2B | ROM bytes before / after |
| --- | ---: | ---: | ---: |
| `k_structs` | 70,764 | 67,408 | 415 / 393 |
| `k_sort` | 160,544 | 156,512 | 197 / 193 |
| Fixed-point JPEG renderer | 75,441,724 | 75,366,460 | 4,711 / 4,707 |

## 2C: Flag sharing and page reductions

For a byte in A, `ADD A` sets Z exactly when `A & 127` was zero and
copies the original bit 7 into CY. The planner removes the redundant mask
when only its zero test matters. The [late flag pass](../llvm/lib/Target/V6Clang/V6ClangRedundantFlagElim.cpp)
checks both incoming paths before replacing a materialized bit test with
`JC` or `JNC`. The normal path retains CY across the zero branch. Refilling
discards the old carry: doubling the new byte establishes its own CY, and
`INR A` sets the low sentinel bit of the even result without changing CY.
The fold requires an overwritten bit temporary and dead outgoing A and flags.
The [MIR cases](../tests/lit/CodeGen/V6Clang/flag-join.ll) cover both senses,
an intervening flag write and a mismatched source.

For a loop-carried word sum of zero-extended bytes from several pages,
the planner materializes each zero high byte in the destination pair.
This frees the register holding a shared zero and lets HL keep the sum
across all four volatile loads without reordering them. It does not address
the unrelated live words in `k_pressure` (unchanged at 46,540 cycles).

Adjusted [benchmark results](../tests/benchmarks/results.md) at `-O2`:

| Kernel | Before 2C | After 2C | ROM bytes before / after | Checksum |
| --- | ---: | ---: | ---: | ---: |
| `k_bitreader` | 132,708 | 92,012 | 126 / 107 | `0x159E` |
| `k_plane_write` | 32,088 | 26,968 | 104 / 92 | `0x5F80` |

The [loop regressions](../tests/lit/CodeGen/V6Clang/page-and-bit-loops.c)
compile to 83 and 48 bytes at `-Os` (102 and 60 with both passes disabled).
At `-O2` and `-Os`, emulator sums matched direct bit indexing for zero,
all-one, alternating, mixed and alternating high-bit-only refill streams.

## 2D: Pressure-aware traversal

A traversal is the order in which the compiler evaluates independent
dependencies. It does not reverse loop iterations. The [planner](../llvm/lib/Target/V6Clang/V6ClangAccumulatorPlanning.cpp)
works before allocation, while each virtual register has one definition.
For arithmetic regions of 4 to 64 instructions with more than three input
words, it compares the original order with two dependency-first orders.
These visit word outputs from opposite ends and leave independent byte
outputs until last. Memory accesses, calls and live physical flags separate
regions. No arithmetic moves across these boundaries.

The score estimates evictions from BC, DE and HL. Both operands must fit
before their last uses release space for the result. An HL-only value can
also displace another HL-only value. Only a strictly lower estimate changes
the order. The score models local reuse, not the allocator's full live ranges.
The [MIR tests](../tests/lit/CodeGen/V6Clang/word-traversal.ll) cover an
interleaved computation, live flags and a region that fits in three pairs.

For adjacent word updates, the destination advances while the source can
step forward or backward by two bytes. Preloading requires disjoint source
and destination ranges and no extra live-through value. The pressure check
follows single-successor paths, considering only the incoming PHI edge,
and declines on a branch or exhausted scan budget. The [cursor test](../tests/lit/CodeGen/V6Clang/word-update.ll)
checks three decrements from the high byte of one word to the low byte of
its predecessor. The exchange pass removes the surrounding swaps.

| `k_pressure` at `-O2` | Before 2D | After 2D |
| --- | ---: | ---: |
| Adjusted cycles | 46,540 | 42,056 |
| Adjusted ROM bytes | 379 | 361 |
| `SHLD` per iteration | 14 | 13 |
| `LHLD` / `LXI` per iteration | 9 / 9 | 8 / 8 |
| `XCHG` per iteration | 18 | 11 |

The checksum remains `0x20C7`. The sum over all 256 byte inputs matched
the host reference (`0xBA82`) at `-O2` and `-Os`. Eight loop-carried words
still exceed the three available pairs. The kernel remains 2,056 cycles
above the 40,000-cycle target.
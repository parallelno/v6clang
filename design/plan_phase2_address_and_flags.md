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
| 13 | Reuse multiple flags from one instruction (moved from Phase 3) | Byte-state narrowing implemented; flag sharing pending in 2C. |
| 5 follow-up | Reduce dynamic copy register pressure | Countdown conversion implemented for fill and checksum loops. The copy loop already ran without spills. |
| 8 | Perform multi-byte arithmetic directly against memory | 2B: in-place i16 add and subtract implemented. |
| 9 | Schedule independent structure field accesses | 2B: contiguous pairs of independent word updates implemented. |
| 10 | Account for register pressure when choosing traversal order | 2B: local preload guard implemented. General traversal planning remains open. |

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

## 2C: Bitreader (#13)

The [Phase 1 results](../tests/benchmarks/results.md) report 206,952 cycles
at V6CLANG `-O2` versus 102,172 at x80cc `-O3`. These are whole-kernel
measurements, not a breakdown of flag costs.

1. At `4e5f979`, generate assembly for [k_bitreader](../tests/benchmarks/src/x80cc_kernels.c#L430)
   with the comparison runner's flags. Compare the normal and refill paths
   separately. Count repeated shifts, bit extractions, zero tests and spills
   in the 512-iteration loop. If flag work is already shared or insignificant,
   record the actual dominant cost before changing the backend.
2. For a byte in A, `ADD A` leaves the shifted byte in A, the original bit 7
   in CY and the zero test in Z. A zero branch can select refill while a
   subsequent carry branch on the normal path consumes CY. On refill the
   old CY is the sentinel, not data: use the new byte's bit 7 and insert a
   low sentinel bit. Do not assume CY is set for an arbitrary zero input.
3. Only share flags where the producer reaches each use on every relevant
   path without a clobber. Test both branch senses, refill, intervening
   flag writes and joins with different producers. Keep the C kernel unchanged.
4. Compare generated code and emulator cycles before and after at `-O2`;
   require checksum `0x159E`. Check `-Os` size and run codegen and runtime
   regressions. Test additional streams of zeros, ones and alternating bits
   against a reference reader, including the first bit after every refill.
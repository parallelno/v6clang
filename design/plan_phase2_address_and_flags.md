# Phase 2: Address and flag reuse

An HL cursor is a running address in the 8080 HL register pair. Flag reuse
means consuming two results of one instruction before either flag is overwritten.
These are independent work items: the bitreader does not depend on HL planning.

## Work order

Keep the original roadmap IDs for cross-reference.

| ID | Work | First check |
| --- | --- | --- |
| 6 | Group constant-stride memory accesses | Inspect `k_plane_write` for repeated base calculations. |
| 7 | Track dynamic HL cursors | Compare cursor adjustments with rebuilding the address. |
| 13 | Reuse multiple flags from one instruction (moved from Phase 3) | Check `k_bitreader` as described below. |
| 5 follow-up | Investigate dynamic copy register pressure | Separate spills from loop setup and checksum costs in `k_copy_dynamic`. |
| 8 | Perform multi-byte arithmetic directly against memory | Preserve carry between bytes. |
| 9 | Schedule independent structure field accesses | Respect aliasing, volatile and atomic ordering. |
| 10 | Account for register pressure when choosing traversal order | Measure spills and reloads alongside cycles. |

Phase 3 retains #12 (loop-invariant immediate patching), #14 (serpentine
traversal) and #15 (switch lowering). Stack-based fills (#11) remain deferred.

## #13: Bitreader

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
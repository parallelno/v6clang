# Phase 6: data placement on the 8080

Baseline `fed1e4c`. Distinguish compiler improvements from user-supplied
alignment. The unmodified [fannkuch](../tests/benchmarks/src/fannkuch.c)
still takes 24,196,364 clocks. Aligning only `perm` takes 17,142,216
clocks but moves `__bss_end` up 439 bytes. Both return `0x10`.

## P0 - Correct aligned aggregate accesses [implemented]

Group `perm`, `perm1` and `count`, in that order, into one 256-aligned
structure. Reproduce the wrong `0x00` result at `-O2`, compare the
generated code with natural alignment and isolate the first wrong
operation. Fix the responsible lowering or optimization, not the C
algorithm. Add a regression and check both layouts at `-O0`, `-O1`,
`-O2`, `-O3` and `-Os`. Keep the published benchmark unchanged.

The failure was in post-RA byte loads, not alignment arithmetic. In the
copy loop, `MOV B,A; LDAX B` overwrote the address high byte before
reading it. Exclude both BC halves and the destination when saving A.
Use PSW if no byte is available. Mark unused incoming HL on the DE load
exchange, and clear intervening stale kills when forwarding MOV sources.
The [machine regressions](../tests/lit/CodeGen/V6Clang/byte-pointer-load.ll)
cover these cases. Both grouped layouts now pass machine verification
and return `0x10` at all five levels. At `-O2` the aligned group takes
18,257,320 clocks (290 ROM bytes), versus 24,619,724 (317 bytes) for
the naturally aligned group. These are not the separate-array layouts.

## P1 - Reduce register pressure [implemented]

Trace allocation and preservation around `ADD M` in `k_columns`.
Measure neither, screen only, flags only and both aligned against
174,224 / 161,936 / 209,040 / 159,888 net clocks respectively. Remove
avoidable pair saves without losing live halves or condition flags.

Reserve HL before allocation for a single page-stepped read/add/write
cursor. The other cursor can use LDAX. With `-O2`, all four layouts
return `0x1E00`; `-Os` also emits direct `ADD M; MOV M,A`.

| Placement | Before bytes / clocks | P1 bytes / clocks |
|---|---:|---:|
| Neither | 102 / 174,224 | 102 / 174,224 |
| Screen | 93 / 161,936 | 93 / 161,936 |
| Flags | 99 / 209,040 | 91 / 157,840 |
| Both | 89 / 159,888 | 87 / 151,696 |

## P2 - Reduce padding [implemented]

Try placing page anchors before small fillers. Inspect maps for both
gaps in `fannkuch`; preserve input alignment, section GC, BSS clearing
and the existing packed-window guarantees. Compare ROM size, BSS end
and startup clocks separately. Do not infer IR alignment from a map.

Move the byte-aligned prefix of ordinary shared BSS behind its first
page anchor and intervening objects. Skip explicit sections, separate
data sections and already aligned prefixes. This removes an internal
gap, not the required gap between the image and the aligned section.
With `perm` aligned, `__bss_end` falls from `0x408` to `0x316` (242 bytes
saved), ROM stays 285 bytes, and clocks fall from 17,142,216 to 17,128,640.
The unmodified program remains 315 bytes / 24,196,364 clocks. All four
column timings match P1.

## P3 - Identify placement candidates [implemented]

Rank eligible internal objects by hot indexed accesses, distinguishing
page-relative opportunities from cheap pointer walks. Report estimates
before changing layout. Prefer `perm` over `perm1` and `count`; use
the two point kernels and `k_sort` as negative controls.

`-mllvm -v6clang-report-page-placement` prints a stable ranking of
internal zero-initialized arrays using loop block frequency relative to
function entry. Scores are static weights, not measured trip counts.
Count direct byte addressing with a dedicated zero extension, not shared
extensions, pointer walks, or constant field offsets. The sole candidate
in `fannkuch` is `perm`. P3 is analysis only: all five permutation layouts
and four column layouts retained P2 timings and checksums.

## P4 - Automatic placement by default at -O2 [implemented]

Enable speed-oriented placement at `-O2` with explicit overrides
`-mv6clang-auto-page-placement` and `-mno-v6clang-auto-page-placement`.
Compare combinations, not just individual arrays. Allow padding without
an arbitrary budget when it improves execution time including startup.
The complete program, buffers, stack and reserved regions must fit
without overlap or wrap in `0x0000` through `0xFFFF`. Check final layout
at link time and fall back to a valid compact layout if needed, without
violating compiler assumptions or explicit user alignment.

Validate checksums, net kernel clocks and whole-program costs against
disabled and manually aligned layouts. Test near-capacity images and run
the full benchmark matrix, lit and emulator regressions.

The Clang driver enables the policy at `-O2`. Charge 56 clocks per
possible padding byte against 24 clocks per weighted index. Contiguous
whole-page candidates in shared BSS pay for one leading gap together.
This is a static cost estimate, not a guarantee about final register
allocation. Objects with external linkage or custom sections are not
promoted. In particular, the column buffers still require opt-in alignment.

The unchanged `fannkuch` now takes 17,128,640 clocks and 285 ROM bytes
instead of 24,196,364 and 315. The linked end rises from `0x251` to
`0x316`. The opt-out and two capacity-limited source builds (stack top
`0x300` or stack reservation `0xFD00`) all reproduced the compact layout
and checksum `0x10`. No other published benchmark changed. P1 column
results were retained. See the [architecture](../docs/V6ClangArchitecture.md)
for the limits of link-time recovery and stack reservation.

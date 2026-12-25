/* v6clang.ld - Default linker script for V6CLANG (Vector-06c / i8080) targets.
 *
 * Used by clang's V6CLANG driver as the default `-T` argument for ld.lld.
 * The user can override it with their own `-T script.ld`, or tweak
 * specific symbols with e.g.:
 *   -Wl,--defsym=__stack_top=0xF000   (move initial SP)
 *   -Wl,--defsym=__stack_size=0x100   (reserve 256 bytes below SP)
 *   -Wl,--defsym=__entry=myStart      (use a function other than `main`)
 *
 * Memory map:
 *   0x0000 .. 0x00FF  - reserved (V6CLANG boot vector area)
 *   0x0100 ..         - .text, .rodata, .data, .bss.pack, .bss in that order
 *   __stack_top = 0x0000 - first PUSH wraps SP to 0xFFFE (top of RAM)
 *
 * crt0 places `_start` in `.text._start`, and the KEEP clause below
 * pins it at 0x0100 regardless of link order.
 */

ENTRY(_start)

SECTIONS {
  . = 0x0100;
  .text   : { KEEP(*(.text._start)) *(.text*) }
  .rodata : { *(.rodata*) }
  .data   : { *(.data*) }
  .bss.pack : {
    *(.bss.pack.align)
    *(.bss.pack.window)
    *(.bss.pack)
  }
  .bss    : { *(.bss .bss.* COMMON) }
  __bss_end = .;
  /* Skip the alignment gap before the first live zero-fill section. */
  __bss_start = SIZEOF(.bss.pack) ? ADDR(.bss.pack) :
                SIZEOF(.bss) ? ADDR(.bss) : __bss_end;
  PROVIDE(__stack_top = 0x0000);
  /* At minimum crt0 pushes the return address of __entry. */
  PROVIDE(__stack_size = 2);
  ASSERT(__stack_top <= 0xFFFF && __stack_size >= 2 &&
         __stack_size <= 0x10000 &&
         __bss_end + __stack_size <= (__stack_top == 0 ? 0x10000 : __stack_top),
         "V6CLANG image overlaps stack or exceeds 16-bit memory")
  /* Default C entry alias.  Override with -Wl,--defsym=__entry=myStart.
   * PROVIDE is a no-op when --defsym already defines __entry. */
  PROVIDE(__entry = main);
}

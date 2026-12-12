/* Link the CFabric ARM32 object with the startup stub for QEMU virt. */
ENTRY(_start)
SECTIONS {
  . = 0x40010000;
  .text : { *(.text.start) *(.text.putchar) *(.text) *(.text.*) }
  .rodata : { *(.rodata) *(.rodata.*) }
  .data : { *(.data) *(.data.*) }
  .bss : { *(.bss) *(.bss.*) *(COMMON) }
}

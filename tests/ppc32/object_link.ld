/* Link the CFabric PPC32 object with the startup stub for QEMU bamboo. */
ENTRY(_start)
SECTIONS {
  . = 0x01000000;
  .text : { *(.text.start) *(.text.putchar) *(.text) *(.text.*) }
  .rodata : { *(.rodata) *(.rodata.*) }
  .data : { *(.data) *(.data.*) *(.sdata) *(.sdata.*) }
  .bss : { *(.bss) *(.bss.*) *(.sbss) *(.sbss.*) *(COMMON) }
}

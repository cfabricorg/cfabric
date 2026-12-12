/* Link the CFabric MIPS32 object with the startup stub for QEMU malta. */
ENTRY(_start)
SECTIONS {
  . = 0x80100000;
  .text : { *(.text.start) *(.text.putchar) *(.text) *(.text.*) }
  .rodata : { *(.rodata) *(.rodata.*) }
  .data : { *(.data) *(.data.*) *(.sdata) *(.sdata.*) }
  .bss : { *(.bss) *(.bss.*) *(.sbss) *(.sbss.*) *(COMMON) }
}

# AVR5 firmware for the ATmega328P

Build the [Arduino Uno LED example](../examples/avr_blink.c) with CFabric.
The compiler emits machine code directly, so no AVR assembler or linker is required.

```sh
make cfabric
./cfabric --arch=avr -o blink.ihex examples/avr_blink.c
./cfabric --target=atmega328p -o blink.bin examples/avr_blink.c
```

Both target options select the same device. The suffixes `.ihex`, `.hex`,
`.IHEX` and `.HEX` select Intel HEX with byte addresses, 16-byte data
records and an end-of-file record. Other suffixes produce a raw flash image
starting at address zero. Use `.bin` for QEMU.

## Execution and memory

Reset code disables interrupts, initializes the stack at 0x08ff, clears
globals, copies string literals from flash to SRAM and runs global
initializers before calling `main(void)` or `kmain(void)`. Returning leaves
the result in r25:r24 and enters a permanent loop.

The image must fit in 32 KiB of flash. Allow for any bootloader space on
your board when programming it. Globals, strings and the stack share 2 KiB
of SRAM. CFabric checks individual frame sizes against available SRAM.
Allow room for nested calls, arguments and recursion as well.

## C support

The experimental backend supports integer arithmetic, control flow, arrays,
pointers, direct and indirect calls and volatile memory-mapped I/O.
Use data-space addresses for I/O registers. Bytes are 8 bits, `int`,
`short` and pointers are 16 bits, and `long` is 32 bits with limited
two-word arithmetic support. Use byte or 16-bit scalar arguments and
return values. Function pointers hold word addresses. CFabric uses its
own stack calling convention.

The target defines `__AVR__`, `__AVR_ARCH__` (5) and
`__AVR_ATmega328P__`. It has no hosted runtime, AVR libc, Arduino core,
interrupt handlers, inline assembly or floating-point support.

## Tests

`make test-avr` compares Intel HEX records and checksums with raw images,
checks diagnostics and runs the programs at `-O0` and `-O2` on QEMU's
`uno` machine when `qemu-system-avr` is available. The execution checks
verify the return value, final program counter and restored stack pointer.

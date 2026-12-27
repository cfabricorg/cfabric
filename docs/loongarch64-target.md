# LoongArch64

CFabric emits little-endian ELF64 for LA64 with the LP64D calling convention.
The experimental backend supports scalar integer and floating-point operations,
variadic functions, variable-length arrays, computed jumps and integer atomics.

## Build and run

The same self-contained program can be built in three forms.

```sh
echo 'int main(void) { return 42; }' > answer.c
./cfabric --arch=loongarch64 -o kernel.elf answer.c
./cfabric --target=loongarch64-linux -o answer answer.c
./cfabric --target=loongarch64-linux -c -o answer.o answer.c
```

For bare metal, start QEMU with its monitor on the terminal.

```sh
qemu-system-loongarch64 -M virt -m 1G -kernel kernel.elf -display none -monitor stdio
```

Enter `info registers` to see the result in `r4` (`a0`), then `quit`.
Startup at `0x200000` sets the stack to `0x7000000`, enables the FPU,
runs global initializers and calls the entry function. After return the
processor loops with the result in `a0`.

The Linux executable reads `argc` and `argv` from the process stack and uses
the Linux exit syscall. Run it on a LoongArch64 Linux host or with
`qemu-loongarch64 ./answer`. The expected exit status is 42.
`--arch=la64 --exe` selects the same startup. Standalone images have no
libc. Use `-c` and a LoongArch64 toolchain to link external functions.

## Verification

`make test-loongarch64` checks instruction encodings, ELF headers, relocations
and Linux startup. The suite runs bare-metal programs when system QEMU is
installed and runs the Linux executable when user-mode QEMU is installed.
`python3 tests/coverage/object_matrix.py loongarch64` checks compilation and
ELF identity across the C corpus without linking or executing the programs.

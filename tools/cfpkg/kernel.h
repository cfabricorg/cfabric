#ifndef CFPKG_KERNEL_H
#define CFPKG_KERNEL_H

/* Linux kernel build support: Kconfig output generation Phase 1
 * (.config -> include/generated/autoconf.h + include/config/auto.conf)
 * and the internal binary tools the kernel image pipeline needs
 * (deterministic ar, objcopy -O binary, stored-block gzip, mkpiggy),
 * so a kernel build driven by cfpkg needs no external binutils
 * helpers for those steps. */
int cfpkg_cmd_kernel(int argc, char **argv);

#endif

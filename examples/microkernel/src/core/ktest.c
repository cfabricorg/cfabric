/* Minimal in-kernel test runner. Emits one deterministic line per check:
 *
 *   KTEST PASS <name>
 *   KTEST FAIL <name> got=0x... want=0x...
 *   MICROKERNEL PASS <n>/<n>
 *   MICROKERNEL FAIL <pass>/<total>
 */
#ifndef CF_MK_CORE_KTEST_C
#define CF_MK_CORE_KTEST_C

#include <stdint.h>

static uint32_t ktest_passed;
static uint32_t ktest_failed;

void ktest_u64(const char *name, uint64_t got, uint64_t want) {
    if (got == want) {
        ktest_passed++;
        con_puts("KTEST PASS ");
        con_puts(name);
        con_putc('\n');
    } else {
        ktest_failed++;
        con_puts("KTEST FAIL ");
        con_puts(name);
        con_puts(" got=");
        con_put_hex64(got);
        con_puts(" want=");
        con_put_hex64(want);
        con_putc('\n');
    }
}

void ktest_true(const char *name, int cond) {
    ktest_u64(name, cond ? 1u : 0u, 1u);
}

int ktest_summary(void) {
    uint32_t total = ktest_passed + ktest_failed;
    if (ktest_failed == 0) {
        con_puts("MICROKERNEL PASS ");
    } else {
        con_puts("MICROKERNEL FAIL ");
    }
    con_put_dec64((uint64_t)ktest_passed);
    con_putc('/');
    con_put_dec64((uint64_t)total);
    con_putc('\n');
    return ktest_failed == 0;
}

#endif

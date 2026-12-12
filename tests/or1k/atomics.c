/* PPC32 atomic builtins probe.
 *
 * Compiled twice: natively by the host compiler and by CFabric for PPC32
 * (putchar -> NS16550A UART under QEMU bamboo).  The two outputs must match
 * byte for byte.  Single-threaded, so the values - not the ordering - are
 * what is checked. */
int putchar(int c);

static void print_hex(unsigned v) {
    int i;
    for (i = 28; i >= 0; i -= 4) {
        unsigned d = (v >> i) & 15u;
        putchar(d < 10u ? (int)('0' + d) : (int)('a' + d - 10u));
    }
    putchar('\n');
}

int x = 10;

int main(void) {
    int exp;

    __atomic_store_n(&x, 5, __ATOMIC_SEQ_CST);
    print_hex(__atomic_load_n(&x, __ATOMIC_SEQ_CST));        /* 5 */
    print_hex(__atomic_fetch_add(&x, 7, __ATOMIC_SEQ_CST));   /* old 5, x=12 */
    print_hex(__atomic_add_fetch(&x, 3, __ATOMIC_SEQ_CST));   /* new 15 */
    print_hex(__atomic_fetch_sub(&x, 5, __ATOMIC_SEQ_CST));   /* old 15, x=10 */
    print_hex(__atomic_fetch_and(&x, 6, __ATOMIC_SEQ_CST));   /* old 10, x=2 */
    print_hex(__atomic_fetch_or(&x, 8, __ATOMIC_SEQ_CST));    /* old 2, x=10 */
    print_hex(__atomic_fetch_xor(&x, 3, __ATOMIC_SEQ_CST));   /* old 10, x=9 */
    print_hex(__atomic_exchange_n(&x, 21, __ATOMIC_SEQ_CST)); /* old 9, x=21 */

    exp = 20;
    print_hex(__atomic_compare_exchange_n(&x, &exp, 33, 0,
                                         __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)); /* fail */
    print_hex((unsigned)exp);                                 /* 21 */
    exp = 21;
    print_hex(__atomic_compare_exchange_n(&x, &exp, 33, 0,
                                         __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)); /* ok */
    print_hex(__atomic_load_n(&x, __ATOMIC_SEQ_CST));         /* 33 */
    print_hex((unsigned)exp);                                 /* 21 */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return 0;
}

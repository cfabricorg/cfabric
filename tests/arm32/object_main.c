/* ARM32 ELF32 object-mode probe.  Compiled with `-c` by CFabric and linked
 * with ld.lld against object_start.s, or compiled natively (CF_HOST_TEST)
 * to produce the reference output. */
int putchar(int c);

static const char msg[] = "arm32 object link ok\n";
int g_count = 5;
int g_arr[3] = {10, 20, 30};

static int helper(int x) { return x * 3 + g_count; }

int kmain(void) {
    const char *s = msg;
    int sum = 0;
    int i;
    while (*s) putchar(*s++);
    for (i = 0; i < 3; i++) sum += g_arr[i];
    putchar('0' + (helper(sum) % 10));
    putchar('\n');
    return 0;
}

#ifdef CF_HOST_TEST
int main(void) { return kmain(); }
#endif

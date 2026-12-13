/* Computed goto: a dispatch loop with backward jumps, a local table of label
 * addresses, and label-address identity.  The JVM encodes an address-taken
 * label as its dense id plus one and dispatches with a tableswitch. */
static long gsum;

long run(void) {
    long acc = 0;
    int trace[16], n = 0, i = 0;
    void *next = &&start;
start:
    trace[n++] = 0;
    if (i++ < 3) { next = &&loop; goto *next; }
    goto done;
loop:
    trace[n++] = 1;
    if (i++ < 6) { next = (i & 1) ? &&loop : &&start; goto *next; }
done:
    acc += n * 100 + i;

    {
        void *tab[] = { &&a, &&b, &&c };
        int s = 0, steps = 0;
        goto *tab[0];
    a: gsum += 1; steps++; s = 1; goto *tab[s];
    b: gsum += 10; steps++; s = 2; goto *tab[s];
    c: gsum += 100; steps++;
       if (steps < 5) { s = 0; goto *tab[s]; }
    }
    acc += gsum;

    {
        void *p = &&fin, *q = &&fin;
        acc += (p == q) + (p != 0);
    }
fin:
    return acc & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
#include <stdio.h>
int main(void) { printf("%lld\n", (long long)run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif

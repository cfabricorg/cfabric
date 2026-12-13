/* Global array traffic through the shadow heap: all integer widths. */
static unsigned char bytes[256];
static short words[128];
static int ints[64];
static long longs[16];

long run(void) {
    for (int i = 0; i < 256; i++) bytes[i] = (unsigned char)(i * 7 + 3);
    for (int i = 0; i < 128; i++) words[i] = (short)(i * -37);
    for (int i = 0; i < 64; i++) ints[i] = i * 100003;
    for (int i = 0; i < 16; i++) longs[i] = (long)i * 1000000007L;
    long sum = 0;
    for (int i = 0; i < 256; i++) sum += bytes[i];
    for (int i = 0; i < 128; i++) sum += words[i];
    for (int i = 0; i < 64; i++) sum += ints[i];
    for (int i = 0; i < 16; i++) sum += longs[i];
    unsigned long u = (unsigned long)longs[15] + (unsigned long)0xFFFFFFFFu;
    return (sum ^ (long)u) & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
#include <stdio.h>
int main(void) { printf("%lld\n", (long long)run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif

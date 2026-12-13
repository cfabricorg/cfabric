/* Memory model mix: a global that is only indexed directly can live in a Java
 * primitive array, while one whose address escapes (or is viewed at a
 * different width) must stay in the shadow heap.  Both paths have to agree. */
static int direct[64];     /* indexed only -> direct array */
static int escaped[64];    /* address taken -> shadow heap */
static int viewed[4];      /* read through an unsigned char* -> shadow heap */
static short mixed_view[8];/* same-width views: direct */

long run(void) {
    for (int i = 0; i < 64; i++) direct[i] = i * 7 + 1;
    int *p = escaped;
    for (int i = 0; i < 64; i++) p[i] = i * 3 + 2;
    p[10] += direct[10];

    viewed[0] = 0x01020304;
    unsigned char *bytes = (unsigned char *)viewed;
    long le = (long)bytes[0] | ((long)bytes[1] << 8) |
               ((long)bytes[2] << 16) | ((long)bytes[3] << 24);

    for (int i = 0; i < 8; i++) mixed_view[i] = (short)(i * -13);
    long sum = le;
    for (int i = 0; i < 64; i++) sum += direct[i] + escaped[i];
    for (int i = 0; i < 8; i++) sum += mixed_view[i];
    return sum & 0x7FFFFFFF;
}

#ifdef CF_NATIVE_MAIN
#include <stdio.h>
int main(void) { printf("%lld\n", (long long)run()); return 0; }
#else
int main(void) { return (int)run(); }
#endif

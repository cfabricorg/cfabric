/* C99 6.5.15: the conditional operator applies the integer promotions to both
 * arms before choosing the common type. The branch-independent path stored the
 * true arm as its own narrow type, so a `uint16_t` true arm turned the false
 * arm's -1 into 0xFFFF - and the memchr-style peek below returned 65535
 * instead of -1. Found while porting the TypeScript JSON parser, whose parser
 * is built on exactly this idiom. Runtime values only, so nothing folds. */
#include <stdio.h>

static volatile unsigned long s_at;
static volatile unsigned long s_len;
static volatile int s_flag;

static unsigned short table[4] = { 49, 50, 51, 0 };
static unsigned char bytes[4] = { 7, 8, 9, 0 };

static int peek_ushort(unsigned long at, unsigned long n) {
    return at < n ? table[at] : -1;
}

static int peek_uchar(unsigned long at, unsigned long n) {
    return at < n ? bytes[at] : -1;
}

/* An impure arm takes the branching path, which is where the truncation was. */
static int side(void) {
    return -1;
}

static int peek_branching(unsigned long at, unsigned long n) {
    return at < n ? table[at] : side();
}

int main(void) {
    s_len = 4;
    for (s_at = 0; s_at < 5; s_at++) {
        printf("%d %d %d\n", peek_ushort(s_at, s_len), peek_uchar(s_at, s_len),
               peek_branching(s_at, s_len));
    }

    /* The merged type is int, so the arm that is not taken keeps its sign. */
    s_flag = 0;
    {
        unsigned short narrow = 40000;
        int chosen = s_flag ? narrow : -1;
        printf("%d %d\n", chosen, (int)sizeof(s_flag ? narrow : -1));
    }
    return 0;
}

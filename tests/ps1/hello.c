int putchar(int c);

static int mul(int a, int b) { return a * b; }

int main(void) {
    int v = mul(6, 7);
    putchar('0' + v / 10);
    putchar('0' + v % 10);
    putchar(10);

    int z = __builtin_clz(1);   /* 31 */
    putchar('0' + z / 10);
    putchar('0' + z % 10);
    putchar(10);
    return 0;
}

#include <stdio.h>
static int cells[16], nxt[16];
static int bit(int l, int c, int r) { return (110 >> ((l << 2) | (c << 1) | r)) & 1; }
int main(void) {
    for (int i = 15; i >= 0; i--) cells[i] = 0;
    cells[14] = 1;
    int acc = 0;
    for (int g = 8; g > 0; g--) {
        for (int i = 15; i >= 0; i--) {
            int l = i > 0 ? cells[i - 1] : 0;
            int c = cells[i];
            int r = i + 1 < 16 ? cells[i + 1] : 0;
            nxt[i] = bit(l, c, r);
        }
        for (int i = 15; i >= 0; i--) cells[i] = nxt[i];
        int h = 0;
        for (int i = 15; i >= 0; i--) h = (h * 31 + cells[i]) % 65521;
        acc = (acc * 31 + h) % 65521;
    }
    printf("%d\n", acc);
    return 0;
}

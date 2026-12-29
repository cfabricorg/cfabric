/* Mixed arithmetic arms must select the common type. Remainder and side
 * effects keep these conditionals on the branching path. */
#include <stdio.h>

static volatile int selected;
static int calls;
static double value(void) {
    calls++;
    return 3.125;
}

static float sample(int mode, int i) {
    return mode == 2 ? 0 : (i % 37 - 18) * 0.03125f;
}

int main(void) {
    float rows[4];
    for (int i = 0; i < 4; i++) {
        selected = i;
        rows[i] = selected == 2 ? 0 : (i % 37 - 18) * 0.03125f;
        int n = 7;
        float a = selected ? n++ : 1.25f;
        double b = selected ? -1.5f : value();
        double c = selected ? 4000000000u : value();
        printf("%.6f %.6f %.2f %.3f %.3f %d %d\n", (double)rows[i],
               (double)sample(selected, i), (double)a, b, c, n, calls);
    }
    return 0;
}

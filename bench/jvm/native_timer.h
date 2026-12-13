/* Native-side timing for the JVM benchmark corpus.
 *
 * The JVM harness times a method in-process, so the native reference must be
 * measured in-process too: a process-per-run wall clock would charge the C
 * compile (~5 ms) and process startup to every workload.
 *
 * Each benchmark expands CF_TIMED_MAIN(expr, warmup, reps), which runs the
 * workload `warmup` times, then `reps` times inside one clock window, and
 * prints "<result> <ms per call>".
 */
#include <stdio.h>
#include <time.h>

/* Opaque zero: keeps an aggressive compiler from hoisting the timed call out
 * of its loop (the argument is provably runtime, but always 0). */
static volatile int cf_zero = 0;

#define CF_UNUSED(x) ((void)(x))

static double cf_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

#define CF_TIMED_MAIN(expr, warmup, reps)                    \
    int main(int argc, char **argv) {                        \
        CF_UNUSED(argv);                                     \
        long value = 0;                                      \
        for (int i = 0; i < (warmup); i++) value = (expr);   \
        double t0 = cf_now_ms();                             \
        for (int i = 0; i < (reps); i++) value = (expr);     \
        double dt = (cf_now_ms() - t0) / (double)(reps);     \
        printf("%lld %.4f\n", (long long)value, dt);         \
        return 0;                                            \
    }

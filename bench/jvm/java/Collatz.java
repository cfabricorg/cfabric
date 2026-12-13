/* javac baseline for bench/jvm/collatz.c. */
public final class Collatz {
    static long collatz(int n) {
        long total = 0;
        for (int i = 1; i <= n; i++) {
            long x = i;
            while (x != 1) {
                x = (x & 1) != 0 ? 3 * x + 1 : x >>> 1;
                total++;
            }
        }
        return total;
    }
    public static long f_collatz(long n) { return collatz((int) n); }
    public static long f_bench(long n) { return collatz((int) n); }
}

/* javac baseline for bench/jvm/sieve.c.  A Java byte[] gets real bounds-check
 * elimination and vectorization, unlike the CFabric shadow-heap helpers. */
public final class Sieve {
    static final int N = 2000000;
    static final byte[] composite = new byte[N];

    static long sieve(long n) {
        long count = 0;
        for (int i = 0; i < n; i++) composite[i] = 0;
        for (int i = 2; i < n; i++) {
            if (composite[i] == 0) {
                count++;
                for (int j = i * 2; j < n; j += i) composite[j] = 1;
            }
        }
        return count;
    }
    public static long f_sieve(long n) { return sieve(n); }
    public static long f_bench(long n) { return sieve(n); }
}

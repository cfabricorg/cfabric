/* javac baseline for bench/jvm/copy_i64.c. */
public final class CopyI64 {
    static final int N = 262144, PASSES = 8;
    static final long[] src = new long[N];
    static final long[] dst = new long[N];

    static long copy_i64(int n) {
        for (int i = 0; i < n; i++) src[i] = (long) i * 1000003L + 7;
        for (int k = 0; k < PASSES; k++) {
            for (int i = 0; i < n; i++) dst[i] = src[i] + k;
            for (int i = 0; i < n; i++) src[i] = dst[i] ^ (long) k;
        }
        long mix = 0;
        for (int i = 0; i < n; i += 32) mix ^= dst[i];
        return mix & 0x7FFFFFFFL;
    }
    public static long f_bench(long n) { return copy_i64((int) n); }
}

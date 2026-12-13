/* javac baseline for bench/jvm/scale_i32.c. */
public final class ScaleI32 {
    static final int N = 1048576, PASSES = 9;
    static final int[] a = new int[N];

    static long scale_i32(int n) {
        for (int i = 0; i < n; i++) a[i] = i + 1;
        for (int k = 0; k < PASSES; k++)
            for (int i = 0; i < n; i++) a[i] = a[i] * 3 + 1;
        long sum = 0;
        for (int i = 0; i < n; i += 64) sum += a[i];
        return sum & 0x7FFFFFFFL;
    }
    public static long f_bench(long n) { return scale_i32((int) n); }
}

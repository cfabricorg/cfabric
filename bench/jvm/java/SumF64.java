/* javac baseline for bench/jvm/sum_f64.c. */
public final class SumF64 {
    static final int N = 1048576, PASSES = 4;
    static final double[] d = new double[N];

    static long sum_f64(int n) {
        for (int i = 0; i < n; i++) d[i] = (double) i * 0.5 + 1.0;
        double s = 0.0;
        for (int k = 0; k < PASSES; k++)
            for (int i = 0; i < n; i++) s += d[i] * 0.25;
        return (long) (s / 1000.0);
    }
    public static long f_bench(long n) { return sum_f64((int) n); }
}

/* javac baseline for bench/jvm/fib.c: same algorithm, same ABI. */
public final class Fib {
    static long fib(long n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
    public static long f_fib(long n) { return fib(n); }
    public static long f_bench(long n) { return fib((int) n); }
}

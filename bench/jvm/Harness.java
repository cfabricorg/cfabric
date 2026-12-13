import java.lang.invoke.MethodHandle;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.MethodType;

/* Calls `static long f_<name>(long)` on a class by name, with a fixed warmup
 * and measurement window.  The same harness times the CFabric-emitted class
 * and the javac baseline, so the reflective indirection is cancelled out.
 *
 * usage: java Harness <class> <method> <arg> <warmupMs> <measureMs> */
public final class Harness {
    public static void main(String[] args) throws Throwable {
        String cls = args[0];
        String method = args[1];
        long arg = Long.parseLong(args[2]);
        long warmMs = Long.parseLong(args[3]);
        long measMs = Long.parseLong(args[4]);

        MethodHandle mh = MethodHandles.lookup().findStatic(
                Class.forName(cls), method,
                MethodType.methodType(long.class, long.class));

        long sink = 0;
        long start = System.nanoTime();
        long warmEnd = start + warmMs * 1_000_000L;
        long calls = 0;
        while (System.nanoTime() < warmEnd) {
            sink ^= (long) mh.invokeExact(arg);
            calls++;
        }

        start = System.nanoTime();
        long end = start + measMs * 1_000_000L;
        calls = 0;
        while (System.nanoTime() < end) {
            sink ^= (long) mh.invokeExact(arg);
            calls++;
        }
        long elapsed = System.nanoTime() - start;

        System.out.printf("calls=%d nsop=%.1f sink=%d%n",
                calls, calls == 0 ? -1.0 : (double) elapsed / (double) calls, sink);
    }
}

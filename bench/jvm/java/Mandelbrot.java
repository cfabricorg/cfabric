/* javac baseline for bench/jvm/mandelbrot.c. */
public final class Mandelbrot {
    static final int W = 512, H = 512, ITERS = 200;
    static final byte[] img = new byte[W * H];

    static long mandelbrot(int w, int h, int iters) {
        for (int y = 0; y < h; y++) {
            double ci = (double) y / (double) h * 2.0 - 1.0;
            for (int x = 0; x < w; x++) {
                double cr = (double) x / (double) w * 3.0 - 2.0;
                double zr = 0.0, zi = 0.0;
                int i = 0;
                while (i < iters && zr * zr + zi * zi < 4.0) {
                    double t = zr * zr - zi * zi + cr;
                    zi = 2.0 * zr * zi + ci;
                    zr = t;
                    i++;
                }
                img[y * w + x] = (byte) (i * 255 / iters);
            }
        }
        long hsh = 2166136261L;
        for (int k = 0; k < w * h; k++) {
            hsh = (hsh ^ (img[k] & 0xFF)) * 16777619L;
            hsh &= 0x7FFFFFFFL;
        }
        return hsh;
    }
    public static long f_mandelbrot(long n) { return mandelbrot(W, H, ITERS); }
    public static long f_bench(long n) { return mandelbrot(W, H, ITERS); }
}

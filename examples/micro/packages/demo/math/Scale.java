package demo.math;

public class Scale {
    private final int factor;
    public Scale(int factor) { this.factor = factor; }
    public int apply(int x) { return factor * x; }
    public static int twice(int x) { return x * 2; }
}

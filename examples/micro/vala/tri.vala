using GLib;

public class SumSqApp {
    public static int main () {
        var acc = 0;
        for (int i = 1; i <= 10; i++) {
            acc += i * i;
        }
        stdout.printf ("%d\n", acc);
        return 0;
    }
}

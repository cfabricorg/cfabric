public class ControlFlow {
    public static void main(String[] args) {
        int n = 0;
        do {
            n++;
            if (n == 2) continue;
            System.out.println(n);
        } while (n < 3);

        for (int lo = 1, hi = 4; lo < hi; lo++, hi--) {
            System.out.println(hi - lo);
        }
    }
}

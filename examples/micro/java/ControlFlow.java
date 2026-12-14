public class ControlFlow {
    public static void main(String[] args) {
        int n = 0;
        do {
            n++;
            if (n == 2) continue;
            System.out.println(n);
        } while (n < 3);
        assert n == 3 : "unexpected loop count";

        for (int lo = 1, hi = 4; lo < hi; lo++, hi--) {
            System.out.println(hi - lo);
        }

        int[][] rows = {{0, 9}, {4, 5}, {6}};
        outer: for (int[] row : rows) {
            for (int value : row) {
                if (value == 0) continue outer;
                System.out.println(value);
                if (value == 5) break outer;
            }
        }
    }
}

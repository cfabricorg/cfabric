public class MultiCatch {
    static void check(int n) {
        try {
            if (n == 0) throw new Empty();
            if (n < 0) throw new IllegalArgumentException("negative");
            int[] values = {1};
            System.out.println(values[n]);
        } catch (Empty | IllegalArgumentException | ArrayIndexOutOfBoundsException e) {
            if (e instanceof ArrayIndexOutOfBoundsException) System.out.println("bounds");
            else System.out.println(e.getMessage());
            throw e;
        }
    }

    public static void main(String[] args) {
        for (int n = -1; n <= 1; n++) {
            try { check(n); }
            catch (RuntimeException e) { System.out.println(e instanceof Empty); }
        }
    }
}

class Empty extends RuntimeException {
    Empty() { super("empty"); }
}

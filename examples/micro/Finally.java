public class Finally {
    static int choose(int n) {
        try {
            if (n < 0) throw new IllegalArgumentException("negative");
            return n * 2;
        } catch (IllegalArgumentException ex) {
            System.out.println(ex.getMessage());
            return 0;
        } finally {
            System.out.println("cleanup");
        }
    }

    public static void main(String[] args) {
        System.out.println(choose(4));
        System.out.println(choose(-1));
        try {
            try {
                throw new IllegalStateException("propagated");
            } finally {
                System.out.println("inner");
            }
        } catch (RuntimeException ex) {
            System.out.println(ex.getMessage());
        } finally {
            System.out.println("outer");
        }
    }
}

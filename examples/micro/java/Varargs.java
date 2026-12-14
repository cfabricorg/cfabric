public class Varargs {
    int total;
    Varargs(int... numbers) {
        for (var n : numbers) total += n;
    }

    static int sum(int start, int... numbers) {
        return start + new Varargs(numbers).total;
    }
    static String pick(int x) { return "one"; }
    static String pick(int... values) { return "many"; }

    public static void main(String... args) {
        System.out.println(sum(3));
        System.out.println(sum(3, 5, 7));
        int[] values = {1, 2};
        System.out.println(sum(3, values));
        System.out.println(pick(7));
        System.out.println(pick(7, 8));
        System.out.println(args.length);
    }
}

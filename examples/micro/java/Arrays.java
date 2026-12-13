public class Arrays {
    static int sum(int[] values) {
        int total = 0;
        for (int n : values) total += n;
        return total;
    }

    public static void main(String[] args) {
        int[] numbers = {2, 3, 5};
        int[][] rows = new int[2][numbers.length];
        rows[0] = numbers;
        for (int i = 0; i < numbers.length; i++) {
            rows[1][i] = numbers[i] * 2;
        }
        for (int[] row : rows) System.out.println(sum(row));
        for (String arg : args) System.out.println(arg);
        try {
            System.out.println(numbers[numbers.length]);
        } catch (IndexOutOfBoundsException ex) {
            System.out.println("out of bounds");
        }
    }
}

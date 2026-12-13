import java.util.function.IntBinaryOperator;
import java.util.function.IntUnaryOperator;

public class Lambdas {
    static IntUnaryOperator add(int delta) {
        return x -> x + delta;
    }

    static int fold(int[] values, IntBinaryOperator combine) {
        int result = 0;
        for (int value : values) result = combine.applyAsInt(result, value);
        return result;
    }

    public static void main(String[] args) {
        IntUnaryOperator plusTwo = add(2);
        int[] values = {10, 12, 18};
        int total = fold(values, (a, b) -> a + b);
        System.out.println(plusTwo.applyAsInt(total));

        Describe label = (int n) -> {
            return "Sum = " + n;
        };
        Runnable report = () -> System.out.println(label.text(total));
        report.run();
    }
}

@FunctionalInterface
interface Describe {
    String text(int value);
}

import java.util.function.IntBinaryOperator;

public class Inference {
    int factor = 2;

    public static void main(String[] args) {
        final var scale = new Inference();
        var values = new int[]{3, 5, 7};
        var total = 0;
        for (var n : values) total += n;
        for (var i = 0; i < 3; i++) total++;
        IntBinaryOperator add = (var a, var b) -> a + b;
        var text = "result=" + add.applyAsInt(total, scale.factor);
        System.out.println(text);
    }
}

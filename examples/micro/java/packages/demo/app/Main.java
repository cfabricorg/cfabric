package demo.app;

import demo.math.Scale;

public class Main {
    public static void main(String[] args) {
        Scale scale = new Scale(6);
        System.out.println(scale.apply(7));
        System.out.println(demo.math.Scale.twice(7));
    }
}

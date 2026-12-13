public class Interfaces {
    static void describe(Shape shape) {
        System.out.println(shape.label() + shape.area());
    }

    public static void main(String[] args) {
        Shape[] shapes = {new Square(4), new Triangle()};
        for (Shape shape : shapes) describe(shape);
    }
}

interface Measurable {
    int area();
}

interface Shape extends Measurable {
    default String label() { return "Area = "; }
}

class Square implements Shape {
    final int side;
    Square(int side) { this.side = side; }
    @Override public int area() { return side * side; }
}

class Triangle implements Shape {
    @Override public int area() { return 6; }
    @Override public String label() { return "Triangle = "; }
}

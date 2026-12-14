public class Shapes {
    public static void main(String[] args) {
        Shape shape = new Square(6);
        System.out.println(shape.describe());
    }
}

abstract class Shape {
    final String name;
    Shape(String name) { this.name = name; }
    abstract int area();
    String describe() { return name + " " + area(); }
}

class Square extends Shape {
    int side;
    Square(int n) { super("square"); side = n; }
    @Override int area() { return side * side; }
}

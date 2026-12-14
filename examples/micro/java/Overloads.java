public class Overloads {
    static String label(Object x) { return "object"; }
    static String label(String s) { return "string"; }
    static String label(long n) { return "long"; }
    static String label(double n) { return "double"; }

    public static void main(String[] args) {
        Base ref = new Child();
        System.out.println(ref.add(4));
        System.out.println(ref.add(4, 5));
        System.out.println(label(null));
        System.out.println(label(2));
        System.out.println(label(2.5));
        Object o = "text";
        System.out.println(label(o));
    }
}

class Base {
    int add(int x) { return x; }
    int add(int x, int y) { return x + y; }
}

class Child extends Base {
    @Override int add(int x) { return super.add(x) + 1; }
}

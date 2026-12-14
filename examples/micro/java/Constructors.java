public class Constructors extends Value {
    static int created;
    final int number = ++created;
    Constructors() { this(7); }
    Constructors(int n) { super(n); }
    Constructors(String label) { super(label); }

    public static void main(String[] args) {
        Constructors a = new Constructors();
        Constructors b = new Constructors("second");
        System.out.println(a.label);
        System.out.println(b.label);
        System.out.println(b.number);
    }
}

class Value {
    final String label;
    Value(int n) { this("value " + n); }
    Value(String s) { label = s; }
}

public class Nulls {
    int value;
    int read() { return value; }

    public static void main(String[] args) {
        Nulls obj = null;
        String s = obj == null ? null : "set";
        System.out.println(s);
        System.out.println("value=" + s);
        int[] data = null;
        System.out.println(null == data);
        try { obj.read(); } catch (NullPointerException e) { System.out.println("method"); }
        try { obj.value = 3; } catch (NullPointerException e) { System.out.println("field"); }
        try { throw null; } catch (NullPointerException e) { System.out.println("throw"); }
    }
}

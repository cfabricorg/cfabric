public class Patterns {
    static int read(Object value) {
        if (!(value instanceof Point point)) return -1;
        return point.x;
    }

    public static void main(String[] args) {
        Object[] values = {new Point(7), "text", new int[]{3, 5}, null};
        for (Object value : values) {
            if (value instanceof Point p && p.x > 0) System.out.println(p.x);
            if (value instanceof String text) System.out.println(text);
            System.out.println(value instanceof int[] a ? a.length : read(value));
        }
    }
}

class Point {
    final int x;
    Point(int x) { this.x = x; }
}

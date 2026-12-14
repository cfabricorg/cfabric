public class ToString {
    public static void main(String[] args) {
        Item item = new Order("coffee", 2);
        Object value = item;
        System.out.println(item);
        System.out.println("Order: " + value);
        System.out.println(value.toString());
        System.out.println(Status.READY + " (" + Status.READY.name() + ")");
    }

    enum Status {
        READY, SENT;
        @Override public String toString() {
            return this == READY ? "Ready for pickup" : "On the way";
        }
    }
}

class Item {
    final String name;
    Item(String name) { this.name = name; }
    @Override public String toString() { return name; }
}

class Order extends Item {
    final int count;
    Order(String name, int count) {
        super(name);
        this.count = count;
    }
    @Override public String toString() { return count + " x " + super.toString(); }
}

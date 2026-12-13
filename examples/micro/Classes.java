public class Classes {
    public static void main(String[] args) {
        final Counter counter = new StepCounter(10, 3);
        counter.advance();
        counter.advance();
        System.out.println("Count = " + counter.value());
        System.out.println("Doubled = " + Counter.twice(counter.value()));

        try {
            counter.add(-1);
            System.out.println("unreachable");
        } catch (IllegalArgumentException ex) {
            System.out.println("Rejected: " + ex.getMessage());
        }
        System.out.println("Still " + counter.value());
    }
}

class Counter {
    static final int FACTOR = 2;
    private int count;

    Counter(int start) {
        this.count = start;
    }

    void advance() {
        add(1);
    }

    void add(int amount) {
        if (amount < 0) {
            throw new IllegalArgumentException("negative increment");
        }
        count += amount;
    }

    int value() {
        return count;
    }

    static int twice(int n) {
        return n * FACTOR;
    }
}

class StepCounter extends Counter {
    private final int step;

    StepCounter(int start, int step) {
        super(start);
        this.step = step;
    }

    @Override
    void advance() {
        super.add(step);
    }
}

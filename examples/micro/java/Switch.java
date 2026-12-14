public class Switch {
    static final int FIVE = 5;

    static int scale(int n) {
        return switch (n) {
            case 1, 2 -> n * 21;
            default -> throw new IllegalArgumentException("out of range");
        };
    }

    public static void main(String[] args) {
        for (int n = 1; n <= 5; n++) {
            switch (n) {
                case 1:
                    System.out.print("one, ");
                case 2:
                    System.out.println("two");
                    break;
                default:
                    continue;
                case FIVE:
                    System.out.println("five");
            }
        }

        System.out.println(scale(2));
        try {
            System.out.println(scale(3));
        } catch (IllegalArgumentException ex) {
            System.out.println(ex.getMessage());
        }

        for (String word : args) {
            switch (word) {
                case "hi", "hey" -> System.out.println("hello");
                default -> { System.out.println(word); }
            }
        }
    }
}

public class Switch {
    static final int FIVE = 5;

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

        for (String word : args) {
            switch (word) {
                case "hi", "hey" -> System.out.println("hello");
                default -> { System.out.println(word); }
            }
        }
    }
}

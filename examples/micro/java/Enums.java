public class Enums {
    enum Status { READY, DONE }

    static final Coin[] COINS = Coin.values();

    public static void main(String[] args) {
        for (var coin : COINS) {
            System.out.println(coin.name() + " " + coin.ordinal() + " " + coin.cents());
        }
        var copy = Coin.values();
        copy[0] = Coin.DIME;
        System.out.println(Coin.values()[0]);
        System.out.println(Coin.valueOf("DIME") == Coin.DIME);
        System.out.println(switch (Status.READY) {
            case READY -> "start";
            case DONE -> "end";
        });
        try { Coin.valueOf("missing"); }
        catch (IllegalArgumentException ex) { System.out.println("missing"); }
    }
}

enum Coin {
    PENNY(1), DIME(10);
    final int value;
    Coin(int n) { value = n; }
    int cents() { return value; }
}

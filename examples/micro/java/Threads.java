public class Threads {
    public static void main(String[] args) throws InterruptedException {
        int[] values = new int[2];
        Thread worker = new Thread(() -> {
            values[0] = 40;
            System.out.println(Thread.currentThread().getName());
        }, "worker");
        Thread second = new Counter(values);
        worker.start();
        second.start();
        worker.join();
        second.join();
        System.out.println(values[0] + values[1]);
        System.out.println(worker.isAlive());
        try { worker.start(); }
        catch (IllegalThreadStateException e) { System.out.println("already started"); }
    }
}

class Counter extends Thread {
    final int[] values;
    Counter(int[] values) { this.values = values; }
    @Override public void run() { values[1] = 2; }
}

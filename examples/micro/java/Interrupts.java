public class Interrupts {
    public static void main(String[] args) throws InterruptedException {
        Thread sleeper = new Thread(() -> {
            try {
                Thread.sleep(60000);
            } catch (InterruptedException e) {
                Thread self = Thread.currentThread();
                System.out.println(self.isInterrupted());
                self.interrupt();
                System.out.println(self.isInterrupted());
                System.out.println(Thread.interrupted());
                System.out.println(Thread.interrupted());
            }
        });
        sleeper.start();
        sleeper.join(5);
        sleeper.interrupt();
        sleeper.join();

        Thread parent = Thread.currentThread();
        Thread waiter = new Thread(() -> {
            try {
                parent.join();
            } catch (InterruptedException e) {
                System.out.println("join interrupted");
                System.out.println(Thread.interrupted());
            }
        });
        waiter.start();
        waiter.interrupt();
        waiter.join();
    }
}

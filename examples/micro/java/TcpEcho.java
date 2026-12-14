import java.io.IOException;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;

public class TcpEcho {
    // Artificial latency so overlapping clients and partial reads are exercised.
    static final long DELAY_MS = 50;

    static void pause() {
        try {
            Thread.sleep(DELAY_MS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    static void echo(ServerSocket listener) {
        try {
            Socket peer = listener.accept();
            try {
                var in = peer.getInputStream();
                var out = peer.getOutputStream();
                byte[] buffer = new byte[64];
                int n;
                while ((n = in.read(buffer)) != -1) {
                    pause();
                    out.write(buffer, 0, n);
                }
            } finally {
                peer.close();
            }
        } catch (IOException e) {
            System.out.println(e.getMessage());
        }
    }

    public static void main(String[] args) throws IOException, InterruptedException {
        var local = InetAddress.getLoopbackAddress();
        var listener = new ServerSocket(0, 1, local);
        Thread worker = new Thread(() -> echo(listener));
        worker.start();
        try {
            Socket client = new Socket(local, listener.getLocalPort());
            try {
                var out = client.getOutputStream();
                out.write(42);
                Thread.sleep(DELAY_MS);
                out.write(255);
                client.shutdownOutput();
                var in = client.getInputStream();
                System.out.println(in.read());
                System.out.println(in.read());
                System.out.println(in.read());
            } finally {
                client.close();
            }
        } finally {
            listener.close();
            worker.join();
        }
    }
}

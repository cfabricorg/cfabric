public class Exceptions {
    static class Missing extends LookupFailure {
        Missing(int code) { super(code, "not found"); }
    }

    static void report(LookupFailure problem) throws LookupFailure {
        try {
            throw problem;
        } catch (LookupFailure e) {
            System.out.println(e.code);
            throw e;
        } finally {
            System.out.println("cleanup");
        }
    }

    public static void main(String[] args) {
        Missing original = new Missing(404);
        try {
            report(original);
        } catch (Missing e) {
            System.out.println(e == original);
            System.out.println(e.getMessage());
        } catch (Exception e) {
            System.out.println("unexpected");
        }
    }
}

class LookupFailure extends Exception {
    final int code;
    LookupFailure(int code, String message) {
        super(message);
        this.code = code;
    }
}

import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.invoke.MethodHandle;
import static java.lang.foreign.ValueLayout.ADDRESS;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;

public class Foreign {
    public static void main(String[] args) throws Throwable {
        Linker linker = Linker.nativeLinker();
        MethodHandle abs = linker.downcallHandle(
            linker.defaultLookup().findOrThrow("abs"),
            FunctionDescriptor.of(JAVA_INT, JAVA_INT));
        MethodHandle strlen = linker.downcallHandle(
            linker.defaultLookup().findOrThrow("strlen"),
            FunctionDescriptor.of(JAVA_LONG, ADDRESS));

        int magnitude = (int) abs.invokeExact(-42);
        System.out.println("abs = " + magnitude);
        try (Arena arena = Arena.ofConfined()) {
            MemorySegment text = arena.allocateFrom("Hello World");
            long bytes = (long) strlen.invokeExact(text);
            System.out.println("strlen = " + bytes);
        }
    }
}

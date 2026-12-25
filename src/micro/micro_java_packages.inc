#include "policy.h"
/* Each compilation unit has its own import scope. Keep source bytes alive
 * through lowering because the tokens are borrowed slices. Package names
 * consist solely of identifier components joined with a slash. */
enum { J_IMPORTS = 512, J_PACKAGES = 256, J_PATH = 4096 };
typedef struct {
    int package, first, last, imports, end_imports, requested;
    uint32_t debug_file;
    const char *source;
    CfStr type_name;
} JUnit;
typedef struct { int package, name; } JImport;
static JUnit units[J_CLASSES];
static struct { int package; CfStr name; } defined[J_CLASSES];
static JImport imports[J_IMPORTS];
static char packages[J_PACKAGES][512], source_bytes[SRC_BUF_INITIAL_SIZE];
static struct {
    int count, nimports, npackages, ndefined;
    bool exceptions, object;
    size_t used;
    char root[J_PATH], dir[J_PATH];
} files;

static int package_of(int token) {
    return units[tokens[token].unit].package;
}

static int class_id(int token) {
    JUnit *u = &units[tokens[token].unit];
    int explicit = tokens[token].package, best = 0, implicit = 0;
    for (int p = u->imports; !explicit && p < u->end_imports; p++)
        if (imports[p].name && same(imports[p].name, token)) explicit = imports[p].package;
    for (int c = 1; c <= j.nclass; c++) {
        int n = classes[c].name;
        if (!same(n, token)) continue;
        int outer = classes[c].enclosing;
        if (outer && !(token > classes[outer].body && token < tokens[classes[outer].body].match)) continue;
        int pkg = package_of(n);
        if (explicit) {
            if (pkg == explicit) return c;
            continue;
        }
        if (pkg == u->package) return c;
        if (!strcmp(packages[pkg], "java/lang")) implicit = c;
        for (int p = u->imports; p < u->end_imports; p++) {
            if (imports[p].name || imports[p].package != pkg) continue;
            if (best && best != c) JERR(token, "ambiguous Java import '%.*s'", NAME(token));
            best = c;
        }
    }
    return best ? best : implicit;
}

static int intern_package(const char *text, int start) {
    for (int i = 1; i <= files.npackages; i++) if (!strcmp(text, packages[i])) return i;
    if (files.npackages + 1 == J_PACKAGES) JERR(start, "too many Java packages");
    memcpy(packages[++files.npackages], text, strlen(text) + 1);
    return files.npackages;
}

/* [start,end) is a dotted path without the trailing dot. */
static int package_path(int start, int end) {
    char text[sizeof(*packages)];
    int len = 0;
    for (int p = start; p < end; p += 2) {
        if (!at(p, ID) || (p > start && !at(p - 1, '.'))) JERR(p, "invalid Java package");
        int n = snprintf(text + len, sizeof(text) - len, "%s%.*s", len ? "/" : "", NAME(p));
        if (n < 0 || (size_t)n >= sizeof(text) - len) JERR(p, "Java package name too long");
        len += n;
    }
    if (!len) JERR(start, "empty Java package name");
    return intern_package(text, start);
}

static void source_root(const char *path, int pkg) {
    if (!path) return;
    const char *slash = strrchr(path, '/');
    size_t len = slash ? (size_t)(slash - path + 1) : 0;
    if (len >= sizeof(files.dir)) cf_die(0, "Java source path too long");
    memcpy(files.dir, path, len);
    size_t plen = strlen(packages[pkg]);
    if (plen && len > plen && (len == plen + 1 || path[len - plen - 2] == '/') &&
        !memcmp(path + len - plen - 1, packages[pkg], plen)) len -= plen + 1;
    memcpy(files.root, path, len);
}

static bool source_known(int pkg, int token) {
    for (int i = 0; i < files.ndefined; i++)
        if (defined[i].package == pkg && cf_str_eq(defined[i].name, tokens[token].text)) return true;
    for (int i = 1; i < files.count; i++)
        if (units[i].package == pkg && cf_str_eq(units[i].type_name, tokens[token].text)) return true;
    return false;
}

/* Load the exception hierarchy as one unit. Explicit throws and runtime
 * faults then have the same object layout and use normal virtual dispatch. */
#define JAVA_EXCEPTIONS(X) \
    X(Exception, Throwable) X(RuntimeException, Exception) \
    X(IllegalArgumentException, RuntimeException) X(IllegalStateException, RuntimeException) \
    X(IllegalThreadStateException, IllegalArgumentException) X(InterruptedException, Exception) \
    X(ArithmeticException, RuntimeException) X(NullPointerException, RuntimeException) \
    X(IndexOutOfBoundsException, RuntimeException) X(UnsupportedOperationException, RuntimeException) \
    X(ArrayIndexOutOfBoundsException, IndexOutOfBoundsException) X(NegativeArraySizeException, RuntimeException) \
    X(Error, Throwable) X(AssertionError, Error)
#define EX_CLASS(T, B) "class " #T " extends " #B " { " #T "() {} " #T "(String s) { super(s); } } "
static const char exception_source[] =
    "package java.lang; class Throwable { String detailMessage; Throwable() {} "
    "Throwable(String s) { detailMessage = s; } String getMessage() { return detailMessage; } } "
    JAVA_EXCEPTIONS(EX_CLASS);
#undef EX_CLASS
#define EX_INDEX(T, B) EX_##T,
enum { EX_Throwable, JAVA_EXCEPTIONS(EX_INDEX) EX_COUNT };
#undef EX_INDEX
#define EX_NAME(T, B) #T,
static bool exception_name(int token) {
    static const char *const names[] = {"Throwable", JAVA_EXCEPTIONS(EX_NAME)};
    for (int i = 0; i < EX_COUNT; i++) if (named(token, names[i])) return true;
    return false;
}
#undef EX_NAME
#undef JAVA_EXCEPTIONS

static const char thread_source[] =
    "package java.lang; public class Thread implements Runnable { "
    "private Runnable task; private String threadName; "
    "public Thread() { this(null, nextName()); } "
    "public Thread(String name) { this(null, name); } "
    "public Thread(Runnable target) { this(target, nextName()); } "
    "public Thread(Runnable target, String name) { task = target; setName(name); } "
    "public void run() { if (task != null) task.run(); } "
    "public final String getName() { return threadName; } "
    "public final void setName(String name) { if (name == null) throw new NullPointerException(); threadName = name; } "
    "private static native String nextName(); "
    "public static native Thread currentThread(); "
    "public native void start(); public native void interrupt(); "
    "public native boolean isInterrupted(); public static native boolean interrupted(); "
    "public final void join() throws InterruptedException { join(0); } "
    "public final native void join(long millis) throws InterruptedException; "
    "public final native boolean isAlive(); public static native void sleep(long millis) throws InterruptedException; }";

static const char io_exception_source[] =
    "package java.io; public class IOException extends Exception { "
    "public IOException() {} public IOException(String message) { super(message); } }";

static const char stream_source[] =
    "package java.io; import java.net.Socket; "
    "public abstract class InputStream { "
    "public native int read(); "
    "public int read(byte[] b) { return read(b, 0, b.length); } "
    "public int read(byte[] b, int off, int len) { return receive(b, off, len); } "
    "private native int receive(byte[] b, int off, int len); public native void close(); } "
    "public abstract class OutputStream { "
    "public native void write(int b); "
    "public void write(byte[] b) { write(b, 0, b.length); } "
    "public void write(byte[] b, int off, int len) { sendBytes(b, off, len); } "
    "private native void sendBytes(byte[] b, int off, int len); "
    "public void flush() {} public native void close(); }";

static const char socket_source[] =
    "package java.net; import java.io.InputStream; import java.io.OutputStream; import java.io.IOException; "
    "public class Socket { "
    "public Socket(String host, int port) { open(host, port); } "
    "public Socket(InetAddress addr, int port) { this(addr.getHostAddress(), port); } "
    "private native void open(String host, int port); "
    "public native InputStream getInputStream(); public native OutputStream getOutputStream(); "
    "public native void shutdownOutput(); public native int getLocalPort(); public native int getPort(); "
    "public native void close(); public native boolean isClosed(); } "
    "public class ServerSocket { "
    "public ServerSocket(int port) { this(port, 50, null); } "
    "public ServerSocket(int port, int backlog) { this(port, backlog, null); } "
    "public ServerSocket(int port, int backlog, InetAddress addr) { listen(port, backlog, addr); } "
    "private native void listen(int port, int backlog, InetAddress addr); "
    "public native Socket accept(); public native int getLocalPort(); "
    "public native void close(); public native boolean isClosed(); } "
    "public class InetAddress { "
    "public static InetAddress getLoopbackAddress() { return new InetAddress(); } "
    "public String getHostAddress() { return \"127.0.0.1\"; } } "
    "public class SocketException extends IOException { "
    "public SocketException() {} public SocketException(String message) { super(message); } } "
    "public class UnknownHostException extends IOException { "
    "public UnknownHostException() {} public UnknownHostException(String message) { super(message); } }";

/* Parse built-in classes as Java so ordinary type checks and dispatch apply. */
static const char *standard_class(int pkg, int token) {
    if (!strcmp(packages[pkg], "java/io")) {
        if (named(token, "IOException")) return io_exception_source;
        if (named(token, "InputStream") || named(token, "OutputStream")) return stream_source;
    }
    if (!strcmp(packages[pkg], "java/net") && (named(token, "Socket") || named(token, "ServerSocket") ||
        named(token, "InetAddress") || named(token, "SocketException") || named(token, "UnknownHostException")))
        return socket_source;
    if (!strcmp(packages[pkg], "java/lang") && named(token, "Thread")) return thread_source;
    if (!strcmp(packages[pkg], "java/lang") && named(token, "Runnable"))
        return "package java.lang; public interface Runnable { void run(); }";
    if (strcmp(packages[pkg], "java/util/function")) return NULL;
#define FUNCTIONAL(name, signature) \
    if (named(token, #name)) return "package java.util.function; public interface " #name " { " signature "; }"
    FUNCTIONAL(IntUnaryOperator, "int applyAsInt(int x)");
    FUNCTIONAL(IntBinaryOperator, "int applyAsInt(int x, int y)");
    FUNCTIONAL(IntPredicate, "boolean test(int x)");
    FUNCTIONAL(IntConsumer, "void accept(int x)");
    FUNCTIONAL(IntSupplier, "int getAsInt()");
    FUNCTIONAL(BooleanSupplier, "boolean getAsBoolean()");
    FUNCTIONAL(LongUnaryOperator, "long applyAsLong(long x)");
    FUNCTIONAL(DoubleUnaryOperator, "double applyAsDouble(double x)");
#undef FUNCTIONAL
    return NULL;
}

static void queue_source(int pkg, int token, const char *source) {
    if (files.count == J_CLASSES) JERR(token, "too many Java files");
    units[files.count++] = (JUnit){.package = pkg, .source = source, .requested = token,
                                   .type_name = tokens[token].text};
}

/* The inherited signature is needed even if the program never spells Object. */
static void load_object(int token) {
    if (files.object) return;
    files.object = true;
    queue_source(intern_package("java/lang", token), token,
                 "package java.lang; public class Object { public String toString() {} }");
    units[files.count - 1].type_name = CF_STR_LIT("Object");
}

static bool load_type(int pkg, int token, bool inline_code) {
    if (source_known(pkg, token)) return true;
    if (!strcmp(packages[pkg], "java/lang") && named(token, "Object")) {
        load_object(token);
        return true;
    }
    if (!strcmp(packages[pkg], "java/lang") && exception_name(token)) {
        if (!files.exceptions) queue_source(pkg, token, exception_source);
        files.exceptions = true;
        return true;
    }
    const char *builtin = standard_class(pkg, token);
    if (builtin) {
        /* Multiple imports can name different classes in the same built-in unit. */
        for (int i = 1; i < files.count; i++) if (units[i].source == builtin) return true;
        queue_source(pkg, token, builtin);
        return true;
    }
    char path[J_PATH];
    for (int i = inline_code ? 0 : -2; i < (int)g_cf.inc_dir_count; i++) {
        if (i == -2 && pkg != units[0].package) continue;
        const char *root = i == -2 ? files.dir : i == -1 ? files.root : g_cf.inc_dirs[i];
        const char *prefix = i == -2 ? "" : packages[pkg];
        int n = snprintf(path, sizeof(path), "%s%s%s%s%.*s.java", root, i >= 0 ? "/" : "",
                         prefix, *prefix ? "/" : "", NAME(token));
        if (n < 0 || (size_t)n >= sizeof(path)) JERR(token, "Java source path too long");
        FILE *fp = cf_safe_fopen(path);
        if (!fp) continue;
        char *data = source_bytes + files.used;
        size_t room = sizeof(source_bytes) - files.used;
        size_t size = fread(data, 1, room, fp);
        bool failed = ferror(fp);
        fclose(fp);
        if (failed || size == room) JERR(token, "cannot read Java source or source limit exceeded: %s", path);
        data[size] = 0;
        files.used += size + 1;
        queue_source(pkg, token, data);
        if (CF_DEBUG) units[files.count - 1].debug_file = cf_debug_file(path);
        return true;
    }
    return false;
}

static void unit_header(JUnit *u, const char *path) {
    int pkg = 0;
    if (take(K_PACKAGE)) {
        int start = name();
        while (take('.')) name();
        pkg = package_path(start, j.pos);
        expect(';');
    }
    if (u->requested && pkg != u->package)
        JERR(u->requested, "Java package mismatch for '%.*s'", CF_STR_FMT(u->type_name));
    u->package = pkg;
    if (!u->requested) source_root(path, pkg);
    u->imports = files.nimports;
    while (take(K_IMPORT)) {
        bool shared = take(K_STATIC);
        int start = name(), last = start;
        while (take('.')) {
            if (take('*')) { last = 0; break; }
            last = name();
        }
        int end = j.pos;
        expect(';');
        if (end - start >= 5 && named(start, "java") && named(start + 2, "lang") &&
            (named(start + 4, "foreign") || named(start + 4, "invoke"))) continue;
        if (shared) JERR(start, "unsupported Java static import");
        if (files.nimports == J_IMPORTS) JERR(start, "too many Java imports");
        int from = package_path(start, end - 2);
        for (int i = u->imports; last && i < files.nimports; i++)
            if (imports[i].name && same(imports[i].name, last) && imports[i].package != from)
                JERR(last, "conflicting Java imports for '%.*s'", NAME(last));
        imports[files.nimports++] = (JImport){from, last};
    }
    u->end_imports = files.nimports;
    u->first = j.pos;
    u->last = j.ntokens;
    bool declared = !u->requested;
    for (int i = u->first; i < u->last; i++) {
        if (at(i, '{')) i = tokens[i].match;
        else if (at(i, K_CLASS) || at(i, K_INTERFACE) || at(i, K_ENUM)) {
            if (files.ndefined == J_CLASSES) JERR(i, "too many Java classes");
            defined[files.ndefined].package = pkg;
            defined[files.ndefined++].name = tokens[i + 1].text;
            if (cf_str_eq(tokens[i + 1].text, u->type_name)) declared = true;
        }
    }
    if (!declared) JERR(u->requested, "missing Java type '%.*s' in source", CF_STR_FMT(u->type_name));
}

/* Discover referenced siblings and wildcard imports without compiling every
 * file in a directory. Collapse resolved package qualifiers to one type token. */
static void load_sources(const char *src, const char *path) {
    memset(&files, 0, sizeof(files));
    units[files.count++] = (JUnit){.source = src};
    if (CF_DEBUG) units[0].debug_file = 1;
    for (int unit = 0; unit < files.count; unit++) {
        JUnit *u = &units[unit];
        j.pos = j.ntokens + 1;
        tokenize(u->source, unit);
        unit_header(u, path);
        for (int k = u->imports; k < u->end_imports; k++) {
            JImport imp = imports[k];
            if (imp.name && !load_type(imp.package, imp.name, !path))
                JERR(imp.name, "cannot find Java import '%.*s'", NAME(imp.name));
        }
        int dst = u->first, open = 0;
        for (int i = u->first; i <= u->last; i++) {
            JToken t = tokens[i];
            if (named(i, "toString") && at(i + 1, '(')) load_object(i);
            if (at(i, ID) && !at(i - 1, '.')) {
                if (islower((unsigned char)*t.text.ptr)) {
                    int last = i;
                    while (at(last + 1, '.') && at(last + 2, ID)) {
                        last += 2;
                        if (!isupper((unsigned char)*tokens[last].text.ptr)) continue;
                        int pkg = package_path(i, last - 1);
                        if (load_type(pkg, last, !path)) {
                            i = last;
                            t = tokens[i];
                            t.package = pkg;
                        }
                        break;
                    }
                } else if (isupper((unsigned char)*t.text.ptr) && !at(i - 1, K_CLASS) &&
                           !at(i - 1, K_INTERFACE) && !at(i - 1, K_ENUM) && !named(i, "String") && !named(i, "System")) {
                    bool explicit = false;
                    for (int k = u->imports; k < u->end_imports; k++)
                        if (imports[k].name && same(imports[k].name, i)) explicit = true;
                    if (!explicit && !load_type(u->package, i, !path)) {
                        if (named(i, "Runnable") || named(i, "Thread") || named(i, "Object") || exception_name(i))
                            load_type(intern_package("java/lang", i), i, !path);
                        for (int k = u->imports; k < u->end_imports; k++)
                            if (!imports[k].name) load_type(imports[k].package, i, !path);
                    }
                }
            }
            if (t.match > i) { t.match = open; open = dst; }
            else if (t.match) {
                t.match = open;
                open = tokens[t.match].match;
                tokens[t.match].match = dst;
            }
            tokens[dst++] = t;
        }
        u->last = j.ntokens = dst - 1;
    }
    for (int i = 1; i <= 3; i++) tokens[j.ntokens + i] = (JToken){.text = CF_STR_LIT("")};
    j.pos = units[0].first;
}

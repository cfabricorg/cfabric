/* Each declaration belongs to the header that supplies its real C prototype.
 * Keep the hosted entries in preamble order. Explicit entries become visible
 * only when a module includes that header, directly or through another file. */
typedef enum { V_BASE_HEADER, V_HOST_HEADER, V_POSIX_HEADER, V_EXPLICIT_HEADER } VHeaderScope;
typedef struct {
    const char *path;
    VHeaderScope scope;
    const char *const *names;
} VHeaderSpec;

#define HEADER(path, scope, ...) {path, scope, (const char *const[]){__VA_ARGS__, NULL}}
static const VHeaderSpec bridge_headers[] = {
    HEADER("stdlib.h", V_BASE_HEADER,
           "malloc", "calloc", "realloc", "free", "aligned_alloc", "posix_memalign", "abort", "exit",
           "_Exit", "atexit", "getenv", "setenv", "unsetenv", "putenv", "system", "realpath", "mkstemp",
           "mkdtemp", "atoi", "atol", "atoll", "atof", "strtod", "strtof", "strtol", "strtoul", "strtoll",
           "strtoull", "abs", "labs", "llabs", "qsort", "bsearch", "rand", "srand", "random", "srandom"),
    HEADER("signal.h", V_HOST_HEADER,
           "signal", "raise", "kill", "sigaction", "sigemptyset", "sigaddset", "sigprocmask", "pthread_kill"),
    HEADER("pthread.h", V_POSIX_HEADER,
           "pthread_create", "pthread_join", "pthread_detach", "pthread_self", "pthread_equal", "pthread_exit",
           "pthread_cancel", "pthread_once", "pthread_attr_init", "pthread_attr_destroy", "pthread_attr_setstacksize",
           "pthread_mutex_init", "pthread_mutex_destroy", "pthread_mutex_lock", "pthread_mutex_trylock",
           "pthread_mutex_unlock", "pthread_mutexattr_init", "pthread_mutexattr_destroy", "pthread_mutexattr_settype",
           "pthread_cond_init", "pthread_cond_destroy", "pthread_cond_signal", "pthread_cond_broadcast",
           "pthread_cond_wait", "pthread_cond_timedwait", "pthread_rwlock_init", "pthread_rwlock_destroy",
           "pthread_rwlock_rdlock", "pthread_rwlock_wrlock", "pthread_rwlock_unlock", "pthread_key_create",
           "pthread_key_delete", "pthread_setspecific", "pthread_getspecific", "pthread_sigmask"),
    HEADER("time.h", V_POSIX_HEADER,
           "time", "clock", "clock_gettime", "clock_getres", "nanosleep", "gmtime", "gmtime_r", "localtime",
           "localtime_r", "mktime", "strftime", "strptime", "difftime", "timegm", "tzset"),
    HEADER("sys/select.h", V_POSIX_HEADER, "select", "pselect", "FD_SET", "FD_ZERO", "FD_ISSET", "FD_CLR"),
    HEADER("termios.h", V_POSIX_HEADER,
           "tcgetattr", "tcsetattr", "tcflush", "tcdrain", "cfmakeraw", "cfsetispeed", "cfsetospeed"),
    HEADER("unistd.h", V_POSIX_HEADER,
           "read", "write", "pread", "pwrite", "close", "pipe", "lseek", "dup", "dup2", "unlink", "rmdir",
           "chdir", "getcwd", "access", "readlink", "symlink", "link", "fsync", "truncate", "ftruncate",
           "getpid", "getppid", "getuid", "getgid", "geteuid", "getegid", "gethostname", "isatty", "ttyname",
           "sysconf", "sleep", "usleep", "alarm", "fork", "execv", "execve", "execvp", "_exit", "getopt"),
    HEADER("sys/stat.h", V_POSIX_HEADER,
           "stat", "fstat", "lstat", "mkdir", "chmod", "fchmod", "umask", "mkfifo", "S_ISDIR", "S_ISREG"),
    HEADER("sys/socket.h", V_POSIX_HEADER,
           "socket", "socketpair", "bind", "listen", "connect", "accept", "shutdown", "send", "recv", "sendto",
           "recvfrom", "sendmsg", "recvmsg", "getsockname", "getpeername", "getsockopt", "setsockopt"),
    HEADER("netdb.h", V_POSIX_HEADER,
           "getaddrinfo", "freeaddrinfo", "getnameinfo", "gai_strerror", "gethostbyname", "gethostbyaddr"),
    HEADER("arpa/inet.h", V_POSIX_HEADER,
           "inet_ntop", "inet_pton", "inet_addr", "inet_ntoa", "htonl", "htons", "ntohl", "ntohs"),
    HEADER("stdio.h", V_EXPLICIT_HEADER,
           "printf", "fprintf", "sprintf", "snprintf", "vprintf", "vfprintf", "vsnprintf", "scanf", "fscanf",
           "sscanf", "fopen", "fdopen", "freopen", "fclose", "fflush", "fread", "fwrite", "fseek", "ftell",
           "rewind", "feof", "ferror", "fileno", "getchar", "putchar", "puts", "fputs", "fgets", "fgetc",
           "fputc", "getdelim", "getline", "perror", "remove", "rename", "tmpfile", "popen", "pclose", "setvbuf"),
    HEADER("string.h", V_EXPLICIT_HEADER,
           "memcpy", "memmove", "memset", "memcmp", "memchr", "strlen", "strnlen", "strcmp", "strncmp", "strcpy",
           "strncpy", "strdup", "strndup", "strcat", "strncat", "strchr", "strrchr", "strstr", "strerror", "strtok"),
    HEADER("dirent.h", V_EXPLICIT_HEADER, "opendir", "closedir", "readdir", "rewinddir", "dirfd", "scandir"),
    HEADER("fcntl.h", V_EXPLICIT_HEADER, "open", "openat", "fcntl", "creat"),
    HEADER("sys/ioctl.h", V_EXPLICIT_HEADER, "ioctl"),
    HEADER("poll.h", V_EXPLICIT_HEADER, "poll", "ppoll"),
    HEADER("sys/poll.h", V_EXPLICIT_HEADER, "poll", "ppoll"),
    HEADER("sys/time.h", V_EXPLICIT_HEADER, "gettimeofday", "settimeofday", "getitimer", "setitimer"),
    HEADER("sys/mman.h", V_EXPLICIT_HEADER, "mmap", "munmap", "mprotect", "msync", "mlock", "munlock", "madvise"),
    HEADER("dlfcn.h", V_EXPLICIT_HEADER, "dlopen", "dlclose", "dlsym", "dlerror", "dladdr"),
};
#undef HEADER

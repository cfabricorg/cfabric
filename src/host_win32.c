/* Windows x64 host compatibility layer for the CFabric compiler.
 *
 * The compiler itself is C99 with a small host surface: anonymous memory
 * protection, process/file helpers, dynamic symbol lookup and a few POSIX
 * spellings used by shared frontend/runtime code.  This file provides those
 * services on a Windows host (including a CFabric --target=x86_64-windows
 * self-hosted build) without depending on a Windows SDK.  On POSIX hosts it
 * is an empty translation unit; the normal libc implementations are used. */
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <errno.h>

#ifdef _WIN32
#include <stdio.h>
#include <io.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <dlfcn.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <time.h>

typedef unsigned long DWORD;
typedef int BOOL;
typedef void *HMODULE;
typedef intptr_t HLOCAL;

extern void *VirtualAlloc(void *, size_t, DWORD, DWORD);
extern BOOL VirtualFree(void *, size_t, DWORD);
extern BOOL VirtualProtect(void *, size_t, DWORD, DWORD *);
extern BOOL FlushInstructionCache(void *, const void *, size_t);
extern void *GetCurrentProcess(void);
extern DWORD GetLastError(void);
extern HMODULE LoadLibraryA(const char *);
extern void *GetProcAddress(HMODULE, const char *);
extern BOOL FreeLibrary(HMODULE);
extern HMODULE GetModuleHandleA(const char *);
extern unsigned long long GetTickCount64(void);
extern DWORD GetFullPathNameA(const char *, DWORD, char *, char **);
extern DWORD GetCurrentDirectoryA(DWORD, char *);
extern void *FindFirstFileA(const char *, void *);
extern BOOL FindNextFileA(void *, void *);
extern BOOL FindClose(void *);
extern DWORD GetFileAttributesA(const char *);
#ifndef _MSC_VER
extern char *_mktemp(char *);
extern int _mkdir(const char *);
extern int _isatty(int);
extern int _putenv_s(const char *, const char *);
extern int _gmtime64_s(struct tm *, const long long *);
extern intptr_t _getpid(void);
#endif
extern int MoveFileExA(const char *, const char *, unsigned long);

#define CF_WIN_INVALID_HANDLE ((void *)(intptr_t)-1)
#define CF_WIN_INVALID_ATTRS 0xFFFFFFFFu
#define CF_WIN_PAGE_NOACCESS 0x01u
#define CF_WIN_PAGE_READONLY 0x02u
#define CF_WIN_PAGE_READWRITE 0x04u
#define CF_WIN_PAGE_EXECUTE_READ 0x20u
#define CF_WIN_PAGE_EXECUTE_READWRITE 0x40u
#define CF_WIN_MEM_COMMIT 0x1000u
#define CF_WIN_MEM_RESERVE 0x2000u
#define CF_WIN_MEM_RELEASE 0x8000u

static DWORD win_page_prot(int prot) {
    int exec = (prot & PROT_EXEC) != 0;
    int write = (prot & PROT_WRITE) != 0;
    if (exec) return write ? CF_WIN_PAGE_EXECUTE_READWRITE : CF_WIN_PAGE_EXECUTE_READ;
    if (write) return CF_WIN_PAGE_READWRITE;
    return prot ? CF_WIN_PAGE_READONLY : CF_WIN_PAGE_NOACCESS;
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd, long long offset) {
    (void)addr; (void)flags; (void)offset;
    if (fd >= 0 || length == 0) { errno = EINVAL; return MAP_FAILED; }
    void *p = VirtualAlloc((void *)0, length, CF_WIN_MEM_RESERVE | CF_WIN_MEM_COMMIT,
                           win_page_prot(prot));
    return p ? p : MAP_FAILED;
}

int munmap(void *addr, size_t length) {
    (void)length;
    if (!addr) return 0;
    return VirtualFree(addr, 0, CF_WIN_MEM_RELEASE) ? 0 : -1;
}

int mprotect(void *addr, size_t length, int prot) {
    DWORD old = 0;
    if (!addr || !length) return 0;
    return VirtualProtect(addr, length, win_page_prot(prot), &old) ? 0 : -1;
}

int64_t cf_win_now_ns(void) {
    return (int64_t)(GetTickCount64() * 1000000ULL);
}

void cf_win_flush_icache(void *ptr, size_t length) {
    FlushInstructionCache(GetCurrentProcess(), ptr, length);
}

int cf_win_hw_threads(void) {
    const char *n = getenv("NUMBER_OF_PROCESSORS");
    int v = n ? atoi(n) : 0;
    return v > 0 ? v : 4;
}

/* --- file / process compatibility --------------------------------------- */

#ifndef _MSC_VER
ssize_t read(int fd, void *buf, size_t count) {
    return _read(fd, buf, (unsigned int)count);
}

ssize_t write(int fd, const void *buf, size_t count) {
    return _write(fd, buf, (unsigned int)count);
}

int close(int fd) { return _close(fd); }
int dup(int fd) { return _dup(fd); }
int dup2(int oldfd, int newfd) { return _dup2(oldfd, newfd); }
int isatty(int fd) { return _isatty(fd); }
/* Windows has no execute permission bit and _access() rejects X_OK (1). */
int access(const char *path, int mode) { return _access(path, mode & ~1); }
int chdir(const char *path) { return _chdir(path); }
int unlink(const char *path) { return _unlink(path); }
int rename(const char *from, const char *to) {
    /* POSIX rename replaces an existing destination. */
    if (MoveFileExA(from, to, 0x1u /* MOVEFILE_REPLACE_EXISTING */)) return 0;
    errno = EEXIST;
    return -1;
}
int rmdir(const char *path) { return _rmdir(path); }
int getpid(void) { return (int)_getpid(); }
#endif
int pipe(int fds[2]) { return _pipe(fds, 4096, 0); }
pid_t setsid(void) { errno = ENOSYS; return -1; }
int openat(int fd, const char *path, int flags, ...) { (void)fd; (void)path; (void)flags; errno = ENOSYS; return -1; }

#ifndef _MSC_VER
char **environ = (char **)0;
#endif

ssize_t getline(char **lineptr, size_t *n, FILE *stream) {
    if (!lineptr || !n || !stream) { errno = EINVAL; return -1; }
    if (!*lineptr || !*n) {
        *n = 128;
        *lineptr = (char *)malloc(*n);
        if (!*lineptr) { *n = 0; return -1; }
    }
    size_t len = 0;
    for (;;) {
        int c = fgetc(stream);
        if (c == EOF) {
            if (len == 0) return -1;
            break;
        }
        if (len + 2 > *n) {
            size_t next = (*n) * 2;
            char *p = (char *)realloc(*lineptr, next);
            if (!p) return -1;
            *lineptr = p;
            *n = next;
        }
        (*lineptr)[len++] = (char)c;
        if (c == '\n') break;
    }
    (*lineptr)[len] = 0;
    return (ssize_t)len;
}

#ifndef _MSC_VER
long double strtold(const char *s, char **end) {
    return (long double)strtod(s, end);
}
#endif

int lstat(const char *path, struct stat *st) {
    return stat(path, st);
}

#ifndef _MSC_VER
int open(const char *path, int flags, ...) {
    int mode = 0;
    if (flags & (O_CREAT | O_TRUNC)) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    return _open(path, flags | O_BINARY, mode);
}

char *getcwd(char *buf, size_t size) {
    DWORD need = GetCurrentDirectoryA(0, (char *)0);
    if (!need) return (char *)0;
    if (!buf) {
        size_t n = need;
        if (size && size < n) n = size;
        if (n < need) n = need;
        buf = (char *)malloc(n);
        if (!buf) return (char *)0;
        size = n;
    }
    if (!size) { errno = EINVAL; return (char *)0; }
    DWORD got = GetCurrentDirectoryA((DWORD)size, buf);
    if (!got || got >= (DWORD)size) {
        if (buf && !size) free(buf);
        errno = ERANGE;
        return (char *)0;
    }
    return buf;
}
#endif

char *realpath(const char *path, char *resolved) {
    if (!path) { errno = EINVAL; return (char *)0; }
    DWORD need = GetFullPathNameA(path, 0, (char *)0, (char **)0);
    if (!need) return (char *)0;
    char *out = resolved;
    size_t alloc = 0;
    if (!out) {
        alloc = (size_t)need + 2;
        out = (char *)malloc(alloc);
        if (!out) return (char *)0;
    }
    DWORD got = GetFullPathNameA(path, (DWORD)alloc ? (DWORD)alloc : (DWORD)need,
                                 out, (char **)0);
    if (!got || got >= (DWORD)(alloc ? alloc : (size_t)need)) {
        if (!resolved) free(out);
        errno = ENAMETOOLONG;
        return (char *)0;
    }
    if (GetFileAttributesA(out) == CF_WIN_INVALID_ATTRS) {
        if (!resolved) free(out);
        errno = ENOENT;
        return (char *)0;
    }
    return out;
}

pid_t fork(void) {
    errno = ENOSYS;
    return -1;
}

pid_t waitpid(pid_t pid, int *status, int options) {
    (void)pid; (void)options;
    if (status) *status = 1;
    errno = ECHILD;
    return -1;
}

#ifndef _MSC_VER
int execv(const char *path, char *const argv[]) { (void)path; (void)argv; errno = ENOSYS; return -1; }
int execvp(const char *path, char *const argv[]) { (void)path; (void)argv; errno = ENOSYS; return -1; }
int execl(const char *path, const char *arg, ...) { (void)path; (void)arg; errno = ENOSYS; return -1; }
int execlp(const char *path, const char *arg, ...) { (void)path; (void)arg; errno = ENOSYS; return -1; }
#endif
unsigned int alarm(unsigned int seconds) { (void)seconds; return 0; }
long sysconf(int name) {
    (void)name;
    return cf_win_hw_threads();
}
int getopt(int argc, char *const *argv, const char *opts) {
    (void)argc; (void)argv; (void)opts;
    return -1;
}

static int win_temp_dir(char *buf, size_t cap) {
    const char *t = getenv("TMPDIR");
    if (!t || !*t) t = getenv("TMP");
    if (!t || !*t) t = getenv("TEMP");
    if (!t || !*t) t = ".";
    size_t n = strlen(t);
    if (n + 2 > cap) return -1;
    memcpy(buf, t, n);
    buf[n] = 0;
    if (n && buf[n - 1] != '/' && buf[n - 1] != '\\') {
        buf[n++] = '\\';
        buf[n] = 0;
    }
    return (int)n;
}

int mkstemps(char *tmpl, int suffixlen) {
    if (!tmpl || suffixlen < 0) { errno = EINVAL; return -1; }
    size_t len = strlen(tmpl);
    if ((size_t)suffixlen + 6u > len) { errno = EINVAL; return -1; }
    char suffix[64];
    if ((size_t)suffixlen >= sizeof(suffix)) { errno = EINVAL; return -1; }
    memcpy(suffix, tmpl + len - (size_t)suffixlen, (size_t)suffixlen + 1u);
    tmpl[len - (size_t)suffixlen] = '\0';
    if (!_mktemp(tmpl)) return -1;
    memcpy(tmpl + strlen(tmpl), suffix, (size_t)suffixlen + 1u);
    return open(tmpl, O_RDWR | O_CREAT | O_EXCL | O_BINARY, 0600);
}

int mkstemp(char *tmpl) {
    if (!tmpl || strlen(tmpl) < 6) { errno = EINVAL; return -1; }
    if (!_mktemp(tmpl)) { errno = EEXIST; return -1; }
    return _open(tmpl, O_RDWR | O_CREAT | O_EXCL | O_BINARY, 0600);
}

char *mkdtemp(char *tmpl) {
    if (!tmpl || strlen(tmpl) < 6) { errno = EINVAL; return (char *)0; }
    if (!_mktemp(tmpl)) { errno = EEXIST; return (char *)0; }
    if (_mkdir(tmpl) != 0) return (char *)0;
    return tmpl;
}

/* --- directory shim over FindFirstFileA -------------------------------- */

typedef struct {
    DWORD dwFileAttributes;
    DWORD ftCreationTimeLo, ftCreationTimeHi;
    DWORD ftLastAccessTimeLo, ftLastAccessTimeHi;
    DWORD ftLastWriteTimeLo, ftLastWriteTimeHi;
    DWORD nFileSizeHigh;
    DWORD nFileSizeLow;
    DWORD dwReserved0;
    DWORD dwReserved1;
    char cFileName[260];
    char cAlternateFileName[14];
} CfWinFindDataA;

struct DIR {
    void *handle;
    CfWinFindDataA data;
    struct dirent entry;
    int started;
};

DIR *opendir(const char *path) {
    if (!path || !*path) return (DIR *)0;
    size_t len = strlen(path);
    char *pattern = (char *)malloc(len + 3);
    if (!pattern) return (DIR *)0;
    memcpy(pattern, path, len);
    if (len && (pattern[len - 1] == '/' || pattern[len - 1] == '\\')) len--;
    pattern[len++] = '\\';
    pattern[len++] = '*';
    pattern[len] = 0;
    DIR *d = (DIR *)calloc(1, sizeof(*d));
    if (!d) { free(pattern); return (DIR *)0; }
    d->handle = FindFirstFileA(pattern, &d->data);
    free(pattern);
    if (d->handle == CF_WIN_INVALID_HANDLE) { free(d); return (DIR *)0; }
    d->started = 0;
    return d;
}

struct dirent *readdir(DIR *d) {
    if (!d) return (struct dirent *)0;
    if (d->started) {
        if (!FindNextFileA(d->handle, &d->data)) return (struct dirent *)0;
    }
    d->started = 1;
    memset(&d->entry, 0, sizeof(d->entry));
    strncpy(d->entry.d_name, d->data.cFileName, sizeof(d->entry.d_name) - 1);
    return &d->entry;
}

int closedir(DIR *d) {
    if (!d) return -1;
    if (d->handle != CF_WIN_INVALID_HANDLE) FindClose(d->handle);
    free(d);
    return 0;
}

void rewinddir(DIR *d) {
    (void)d;
}

/* --- dynamic loading ---------------------------------------------------- */

static void *win_default_modules[6];
static int win_default_modules_ready;

static void win_init_modules(void) {
    if (win_default_modules_ready) return;
    win_default_modules_ready = 1;
    win_default_modules[0] = GetModuleHandleA((const char *)0);
    win_default_modules[1] = GetModuleHandleA("ucrtbase.dll");
    win_default_modules[2] = GetModuleHandleA("msvcrt.dll");
    win_default_modules[3] = GetModuleHandleA("kernel32.dll");
}

void *dlopen(const char *path, int flags) {
    (void)flags;
    if (!path || !*path) return (void *)0;
    return LoadLibraryA(path);
}

void *dlsym(void *handle, const char *name) {
    if (!name) return (void *)0;
    if (!handle) {
        win_init_modules();
        for (int i = 0; i < 4; i++) {
            void *m = win_default_modules[i];
            if (!m) continue;
            void *sym = GetProcAddress(m, name);
            if (sym) return sym;
        }
        return (void *)0;
    }
    return GetProcAddress(handle, name);
}

int dlclose(void *handle) {
    return handle ? (FreeLibrary(handle) ? 0 : -1) : 0;
}

char *dlerror(void) {
    static char msg[96];
    snprintf(msg, sizeof(msg), "Windows error %lu", GetLastError());
    return msg;
}

int poll(struct pollfd *fds, nfds_t nfds, int timeout) {
    (void)fds; (void)nfds; (void)timeout;
    return -1;
}

typedef struct {
    char *dst;
    size_t cap;
    size_t len;
} WinSnprintfState;

static void win_sn_putc(WinSnprintfState *s, char c) {
    if (s->cap > 0 && s->len < s->cap - 1) s->dst[s->len] = c;
    s->len++;
}

static void win_sn_write(WinSnprintfState *s, const char *text, size_t n) {
    for (size_t i = 0; i < n; i++) win_sn_putc(s, text[i]);
}

static void win_sn_pad(WinSnprintfState *s, char c, long count) {
    while (count-- > 0) win_sn_putc(s, c);
}

static int win_vsnprintf(char *dst, size_t cap, const char *fmt, va_list ap) {
    WinSnprintfState st;
    st.dst = dst;
    st.cap = cap;
    st.len = 0;
    const char *f = fmt;
    while (*f) {
        if (*f != '%') {
            win_sn_putc(&st, *f++);
            continue;
        }
        f++;
        if (*f == '%') {
            win_sn_putc(&st, '%');
            f++;
            continue;
        }
        int minus = 0, plus = 0, space = 0, hash = 0, zero = 0;
        for (;;) {
            if (*f == '-') minus = 1;
            else if (*f == '+') plus = 1;
            else if (*f == ' ') space = 1;
            else if (*f == '#') hash = 1;
            else if (*f == '0') zero = 1;
            else break;
            f++;
        }
        long width = 0;
        if (*f == '*') {
            width = va_arg(ap, int);
            f++;
            if (width < 0) {
                minus = 1;
                width = -width;
            }
        } else {
            while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        }
        long precision = -1;
        if (*f == '.') {
            f++;
            precision = 0;
            if (*f == '*') {
                precision = va_arg(ap, int);
                f++;
                if (precision < 0) precision = -1;
            } else {
                while (*f >= '0' && *f <= '9') precision = precision * 10 + (*f++ - '0');
            }
        }
        enum { LEN_INT, LEN_LONG, LEN_LLONG } length = LEN_INT;
        if (*f == 'h') {
            f++;
            if (*f == 'h') f++;
        } else if (*f == 'l') {
            f++;
            if (*f == 'l') {
                length = LEN_LLONG;
                f++;
            } else
                length = LEN_LONG;
        } else if (*f == 'z' || *f == 'j' || *f == 't') {
            length = LEN_LLONG;
            f++;
        } else if (*f == 'L') {
            length = LEN_LLONG;
            f++;
        }
        char conv = *f ? *f++ : '\0';
        if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X' ||
            conv == 'o') {
            unsigned long long mag;
            int negative = 0;
            if (conv == 'd' || conv == 'i') {
                long long sv;
                if (length == LEN_LLONG)
                    sv = va_arg(ap, long long);
                else if (length == LEN_LONG)
                    sv = va_arg(ap, long);
                else
                    sv = va_arg(ap, int);
                if (sv < 0) {
                    negative = 1;
                    mag = (unsigned long long)(-(sv + 1)) + 1;
                } else
                    mag = (unsigned long long)sv;
            } else {
                if (length == LEN_LLONG)
                    mag = va_arg(ap, unsigned long long);
                else if (length == LEN_LONG)
                    mag = va_arg(ap, unsigned long);
                else
                    mag = va_arg(ap, unsigned int);
            }
            char digits[32];
            int nd = 0;
            unsigned base = conv == 'o' ? 8 : (conv == 'x' || conv == 'X') ? 16 : 10;
            const char *digits_alpha = conv == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
            if (mag == 0 && precision != 0) digits[nd++] = '0';
            while (mag) {
                digits[nd++] = digits_alpha[mag % base];
                mag /= base;
            }
            long zeros = precision > nd ? precision - nd : 0;
            const char *prefix = "";
            long prefix_len = 0;
            char sign = 0;
            if (conv == 'd' || conv == 'i') {
                if (negative) sign = '-';
                else if (plus) sign = '+';
                else if (space) sign = ' ';
            }
            if (hash && (conv == 'x' || conv == 'X')) {
                prefix = conv == 'X' ? "0X" : "0x";
                prefix_len = 2;
            }
            long content = (sign ? 1 : 0) + prefix_len + zeros + nd;
            long pad = width > content ? width - content : 0;
            int zero_pad = zero && !minus && precision < 0;
            if (!minus) win_sn_pad(&st, ' ', zero_pad ? 0 : pad);
            if (sign) win_sn_putc(&st, sign);
            if (prefix_len) win_sn_write(&st, prefix, 2);
            if (zero_pad) win_sn_pad(&st, '0', pad);
            win_sn_pad(&st, '0', zeros);
            for (int i = nd - 1; i >= 0; i--) win_sn_putc(&st, digits[i]);
            if (minus) win_sn_pad(&st, ' ', pad);
        } else if (conv == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            size_t sl = 0;
            if (precision >= 0) {
                while (sl < (size_t)precision && s[sl]) sl++;
            } else
                sl = strlen(s);
            long pad = width > (long)sl ? width - (long)sl : 0;
            if (!minus) win_sn_pad(&st, ' ', pad);
            win_sn_write(&st, s, sl);
            if (minus) win_sn_pad(&st, ' ', pad);
        } else if (conv == 'c') {
            char c = (char)va_arg(ap, int);
            long pad = width > 1 ? width - 1 : 0;
            if (!minus) win_sn_pad(&st, ' ', pad);
            win_sn_putc(&st, c);
            if (minus) win_sn_pad(&st, ' ', pad);
        } else if (conv == 'p') {
            void *ptr = va_arg(ap, void *);
            char digits[32];
            int nd = 0;
            unsigned long long v = (unsigned long long)(uintptr_t)ptr;
            if (!v) digits[nd++] = '0';
            while (v) {
                digits[nd++] = "0123456789abcdef"[v & 0xf];
                v >>= 4;
            }
            long content = 2 + nd;
            long pad = width > content ? width - content : 0;
            if (!minus) win_sn_pad(&st, ' ', pad);
            win_sn_write(&st, "0x", 2);
            for (int i = nd - 1; i >= 0; i--) win_sn_putc(&st, digits[i]);
            if (minus) win_sn_pad(&st, ' ', pad);
        } else if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' || conv == 'g' ||
                   conv == 'G' || conv == 'a' || conv == 'A') {
            /* Minimal %f (the others are unused by cfpkg format calls). */
            long double v = (long double)va_arg(ap, double);
            int prec = precision >= 0 ? (int)precision : 6;
            char buf[128];
            int pos = 0;
            if (v < 0) {
                buf[pos++] = '-';
                v = -v;
            } else if (plus)
                buf[pos++] = '+';
            else if (space)
                buf[pos++] = ' ';
            unsigned long long ip = (unsigned long long)v;
            long double frac = v - (long double)ip;
            char tmp[32];
            int tn = 0;
            if (ip == 0) tmp[tn++] = '0';
            while (ip) {
                tmp[tn++] = (char)('0' + (ip % 10));
                ip /= 10;
            }
            while (tn) buf[pos++] = tmp[--tn];
            /* round half up at the last kept digit */
            long double scale = 1.0L;
            for (int i = 0; i < prec; i++) scale *= 10.0L;
            unsigned long long scaled = (unsigned long long)(frac * scale + 0.5L);
            if (prec > 0) {
                if (scaled >= (unsigned long long)scale) {
                    /* carry into integer part (rare; re-render simply) */
                    buf[pos++] = '.';
                    for (int i = 0; i < prec; i++) buf[pos++] = '0';
                } else {
                    buf[pos++] = '.';
                    char fbuf[32];
                    int fn = 0;
                    unsigned long long sv = scaled;
                    for (int i = 0; i < prec; i++) {
                        fbuf[fn++] = (char)('0' + (sv % 10));
                        sv /= 10;
                    }
                    while (fn) buf[pos++] = fbuf[--fn];
                }
            }
            long pad = width > pos ? width - pos : 0;
            if (!minus) win_sn_pad(&st, ' ', pad);
            win_sn_write(&st, buf, (size_t)pos);
            if (minus) win_sn_pad(&st, ' ', pad);
        } else if (conv) {
            win_sn_putc(&st, '%');
            win_sn_putc(&st, conv);
        }
    }
    if (cap > 0) dst[st.len < cap ? st.len : cap - 1] = '\0';
    return st.len > 0x7fffffffu ? 0x7fffffff : (int)st.len;
}


#ifndef _MSC_VER
int vsnprintf(char *dst, size_t cap, const char *fmt, va_list ap) {
    return win_vsnprintf(dst, cap, fmt, ap);
}
int snprintf(char *dst, size_t cap, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = win_vsnprintf(dst, cap, fmt, ap);
    va_end(ap);
    return r;
}
int vsprintf(char *dst, const char *fmt, va_list ap) {
    return win_vsnprintf(dst, (size_t)-1, fmt, ap);
}
int sprintf(char *dst, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = win_vsnprintf(dst, (size_t)-1, fmt, ap);
    va_end(ap);
    return r;
}
#endif

int setenv(const char *name, const char *value, int overwrite) {
    if (!overwrite && getenv(name)) return 0;
    return _putenv_s(name, value);
}
int unsetenv(const char *name) { return _putenv_s(name, ""); }
#ifndef _MSC_VER
long double fabsl(long double x) { return x < 0 ? -x : x; }
long double frexpl(long double x, int *exp) {
    return (long double)frexp((double)x, exp);
}
long double ldexpl(long double x, int exp) {
    return (long double)ldexp((double)x, exp);
}
#endif
int nanosleep(const struct timespec *req, struct timespec *rem) {
    (void)req; (void)rem;
    return 0;
}

int vdprintf(int fd, const char *fmt, va_list ap) {
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf((char *)0, 0, fmt, copy);
    va_end(copy);
    if (n <= 0) return n;
    char *buf = (char *)malloc((size_t)n + 1);
    if (!buf) return -1;
    vsnprintf(buf, (size_t)n + 1, fmt, ap);
    int rc = (int)write(fd, buf, (size_t)n);
    free(buf);
    return rc;
}

int clock_gettime(int clk, struct timespec *ts) {
    (void)clk;
    if (!ts) { errno = EINVAL; return -1; }
    unsigned long long ms = GetTickCount64();
    ts->tv_sec = (long long)(ms / 1000ULL);
    ts->tv_nsec = (long)((ms % 1000ULL) * 1000000ULL);
    return 0;
}

/* --- single-process pthread fallbacks ---------------------------------- */

int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a) { (void)m; (void)a; return 0; }
int pthread_mutex_destroy(pthread_mutex_t *m) { (void)m; return 0; }
int pthread_mutex_lock(pthread_mutex_t *m) { (void)m; return 0; }
int pthread_mutex_unlock(pthread_mutex_t *m) { (void)m; return 0; }
int pthread_mutex_trylock(pthread_mutex_t *m) { (void)m; return -1; }
int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a) { (void)c; (void)a; return 0; }
int pthread_cond_destroy(pthread_cond_t *c) { (void)c; return 0; }
int pthread_cond_signal(pthread_cond_t *c) { (void)c; return 0; }
int pthread_cond_broadcast(pthread_cond_t *c) { (void)c; return 0; }
int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) { (void)c; (void)m; return 0; }
int pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg) {
    (void)t; (void)a; (void)fn; (void)arg;
    errno = ENOSYS;
    return -1;
}
int pthread_join(pthread_t t, void **ret) { (void)t; (void)ret; return 0; }
int pthread_detach(pthread_t t) { (void)t; return 0; }
pthread_t pthread_self(void) { return 1; }
int pthread_equal(pthread_t a, pthread_t b) { return a == b; }
void pthread_exit(void *v) { (void)v; }
int pthread_once(pthread_once_t *once, void (*fn)(void)) {
    if (once && !*once) { *once = 1; fn(); }
    return 0;
}
int pthread_key_create(pthread_key_t *key, void (*dtor)(void *)) {
    static unsigned int next_key = 1;
    (void)dtor;
    if (key) *key = next_key++;
    return 0;
}
int pthread_key_delete(pthread_key_t key) { (void)key; return 0; }
void *pthread_getspecific(pthread_key_t key) { (void)key; return (void *)0; }
int pthread_setspecific(pthread_key_t key, const void *value) { (void)key; (void)value; return 0; }

#ifndef _MSC_VER
cf_sighandler_t signal(int sig, cf_sighandler_t handler) {
    (void)sig; (void)handler;
    return (cf_sighandler_t)0;
}
#endif
int kill(int pid, int sig) { (void)pid; (void)sig; return -1; }

int posix_spawn(int *pid, const char *path, const posix_spawn_file_actions_t *fa,
                const posix_spawnattr_t *attr, char *const *argv, char *const *envp) {
    (void)pid; (void)path; (void)fa; (void)attr; (void)argv; (void)envp;
    errno = ENOSYS;
    return ENOSYS;
}
int posix_spawnp(int *pid, const char *path, const posix_spawn_file_actions_t *fa,
                 const posix_spawnattr_t *attr, char *const *argv, char *const *envp) {
    (void)pid; (void)path; (void)fa; (void)attr; (void)argv; (void)envp;
    errno = ENOSYS;
    return ENOSYS;
}

#ifndef _MSC_VER
int gmtime_s(struct tm *result, const long long *timep) {
    if (!timep || !result) return 1;
    return _gmtime64_s(result, timep);
}
#endif

struct tm *gmtime_r(const time_t *timep, struct tm *result) {
    if (!timep || !result) return (struct tm *)0;
    if (_gmtime64_s(result, (const long long *)timep) != 0) return (struct tm *)0;
    return result;
}

#ifdef CF_WIN_HOST_MSVCRT
/* When the compiler itself is built for Wine's msvcrt, route the Windows
 * header's stdio stream accessor to msvcrt's own FILE array. */
extern char *__iob_func(void);
FILE *__acrt_iob_func(unsigned idx) {
    return (FILE *)(__iob_func() + (size_t)idx * 48u);
}
#endif

/* The initial Windows-host compiler build is the C / x86 kernel toolchain.
 * Keep the ARM64 image-writer entry points linkable but diagnose them as
 * unavailable until that backend is ported to the Windows host surface. */
struct CfDwarf;
bool cf_arm64_write_elf(FILE *out) { (void)out; return false; }
bool cf_arm64_write_elf_osabi(FILE *out, unsigned char osabi) { (void)out; (void)osabi; return false; }
bool cf_arm64_write_macho(FILE *out) { (void)out; return false; }
bool cf_arm64_write_macho_platform(FILE *out, uint32_t platform) { (void)out; (void)platform; return false; }
void cf_arm64_referenced_externs(bool used[8192]) { (void)used; }
bool cf_arm64_write_macho_executable(const char *path, const char *identifier) { (void)path; (void)identifier; return false; }
bool cf_arm64_write_macho_dylib(const char *path, const char *identifier, const char *install_name) {
    (void)path; (void)identifier; (void)install_name; return false;
}
int cf_arm64_link_files(const char *const *paths, int count, const char *out_path, bool shared) {
    (void)paths; (void)count; (void)out_path; (void)shared; errno = ENOSYS; return 1;
}
int cf_arm64_write_elf_executable(const char *path) { (void)path; errno = ENOSYS; return 1; }
int cf_arm64_write_elf_shared(const char *path, const char *soname) { (void)path; (void)soname; errno = ENOSYS; return 1; }
int cf_arm64_link_elf_files(const char *const *paths, int count, const char *out_path, bool shared) {
    (void)paths; (void)count; (void)out_path; (void)shared; errno = ENOSYS; return 1;
}
void *cf_arm64_capture_object(void) { return (void *)0; }
void cf_arm64_release_object(void *object) { (void)object; }
int cf_arm64_link_objects(void *const *objects, int count, const char *out_path,
                          const char *identifier, bool shared, bool elf, struct CfDwarf *dbg) {
    (void)objects; (void)count; (void)out_path; (void)identifier; (void)shared; (void)elf; (void)dbg;
    errno = ENOSYS; return 1;
}
bool cf_arm64_stage_macho_executable(const char *path, const char *identifier, char *stage) {
    (void)path; (void)identifier; (void)stage; return false;
}
int cf_pe_arm64_write(const char *path, bool linked) { (void)path; (void)linked; errno = ENOSYS; return 1; }
int cf_pe_arm64_write_dll(const char *path, bool linked) { (void)path; (void)linked; errno = ENOSYS; return 1; }
uint32_t cf_coff_arm64_write(const char *path) { (void)path; errno = ENOSYS; return 1; }
int cf_arm64_link_pe_files(const char *const *paths, int count, const char *out_path, bool shared) {
    (void)paths; (void)count; (void)out_path; (void)shared; errno = ENOSYS; return 1;
}
#else
typedef int cf_host_win32_unused;
#endif

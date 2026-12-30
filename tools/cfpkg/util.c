#define _POSIX_C_SOURCE 200809L

#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef _WIN32
/* Windows host backend: CRT spawn/directory APIs via process.h/io.h
 * (available in MSVC/MinGW and CFabric's Windows target).  Fork/exec
 * call sites are replaced by _spawnvp-based runners below; directory
 * iteration is shimmed over FindFirstFileA. */
#include <dirent.h>
#include <fnmatch.h>
#include <glob.h>
#include <io.h>
#include <process.h>
typedef intptr_t pid_t;
#define getpid _getpid
#define mkdir(path, mode) _mkdir(path)
#define rmdir _rmdir
#define unlink _unlink
#define chdir _chdir
#define getcwd(buf, size) _getcwd(buf, (int)(size))
/* Windows has no execute permission bit and _access() rejects X_OK (1). */
static int cfpkg_win_access(const char *path, int mode) {
    return _access(path, mode & ~1);
}
#define access(path, mode) cfpkg_win_access(path, mode)
#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#endif
#else
#include <dirent.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static void set_error(char *error, size_t error_size, const char *fmt, ...) {
    if (!error || !error_size) return;
    va_list args;
    va_start(args, fmt);
    vsnprintf(error, error_size, fmt, args);
    va_end(args);
}

static char *dup_string(const char *text) {
    size_t length = strlen(text);
    char *copy = (char *)malloc(length + 1);
    if (!copy) return NULL;
    memcpy(copy, text, length + 1);
    return copy;
}

#ifdef _WIN32
/* --- dirent shim over FindFirstFileA (UCRT has no dirent API) --- */
typedef struct {
    unsigned long dwFileAttributes;
    unsigned long ftCreationTimeLo, ftCreationTimeHi;
    unsigned long ftLastAccessTimeLo, ftLastAccessTimeHi;
    unsigned long ftLastWriteTimeLo, ftLastWriteTimeHi;
    unsigned long nFileSizeHigh;
    unsigned long nFileSizeLow;
    unsigned long dwReserved0;
    unsigned long dwReserved1;
    char cFileName[260];
    char cAlternateFileName[14];
} CfpkgWinFindDataA;

extern void *FindFirstFileA(const char *, CfpkgWinFindDataA *);
extern int FindNextFileA(void *, CfpkgWinFindDataA *);
extern int FindClose(void *);

struct DIR {
    void *handle;
    CfpkgWinFindDataA data;
    struct dirent entry;
    int started;
};

DIR *opendir(const char *path) {
    if (!path || !*path) return NULL;
    size_t len = strlen(path);
    char *pattern = (char *)malloc(len + 3);
    if (!pattern) return NULL;
    memcpy(pattern, path, len);
    pattern[len++] = '\\';
    pattern[len++] = '*';
    pattern[len] = '\0';
    DIR *dir = (DIR *)calloc(1, sizeof(DIR));
    if (!dir) {
        free(pattern);
        return NULL;
    }
    dir->handle = FindFirstFileA(pattern, &dir->data);
    free(pattern);
    if (dir->handle == (void *)-1) {
        free(dir);
        return NULL;
    }
    dir->started = 0;
    return dir;
}

struct dirent *readdir(DIR *dir) {
    if (!dir) return NULL;
    if (dir->started) {
        if (!FindNextFileA(dir->handle, &dir->data)) return NULL;
    }
    dir->started = 1;
    memset(&dir->entry, 0, sizeof(dir->entry));
    strncpy(dir->entry.d_name, dir->data.cFileName, sizeof(dir->entry.d_name) - 1);
    return &dir->entry;
}

int closedir(DIR *dir) {
    if (!dir) return -1;
    FindClose(dir->handle);
    free(dir);
    return 0;
}

void rewinddir(DIR *dir) {
    (void)dir; /* only used where restarting the walk is unnecessary */
}

/* --- fnmatch/glob shims (no UCRT equivalents) --- */
static int win_fnmatch_here(const char *p, const char *s) {
    while (*p) {
        if (*p == '*') {
            while (*p == '*') p++;
            if (!*p) return 0;
            for (const char *t = s;; t++) {
                if (win_fnmatch_here(p, t) == 0) return 0;
                if (!*t) break;
            }
            return 1;
        }
        if (*p == '?') {
            if (!*s) return 1;
            p++;
            s++;
            continue;
        }
        if (*p == '[') {
            if (!*s) return 1;
            p++;
            int negated = 0;
            if (*p == '!' || *p == '^') {
                negated = 1;
                p++;
            }
            int matched = 0;
            int first = 1;
            while (*p && (*p != ']' || first)) {
                first = 0;
                if (p[1] == '-' && p[2] && p[2] != ']') {
                    if (*s >= p[0] && *s <= p[2]) matched = 1;
                    p += 3;
                } else {
                    if (*s == *p) matched = 1;
                    p++;
                }
            }
            if (*p != ']') return 1;
            p++;
            if (matched == negated) return 1;
            s++;
            continue;
        }
        if (*p != *s) return 1;
        p++;
        s++;
    }
    return *s ? 1 : 0;
}

int fnmatch(const char *pattern, const char *string, int flags) {
    (void)flags;
    return win_fnmatch_here(pattern, string);
}

int glob(const char *pattern, int flags, int (*errfunc)(const char *, int), glob_t *pglob) {
    (void)flags;
    (void)errfunc;
    pglob->gl_pathc = 0;
    pglob->gl_pathv = NULL;
    const char *slash = strrchr(pattern, '/');
    const char *base = slash ? slash + 1 : pattern;
    char dirpart[1024];
    const char *dir = ".";
    int have_dir = 0;
    if (slash) {
        size_t dl = slash == pattern ? 1 : (size_t)(slash - pattern);
        if (dl >= sizeof(dirpart)) return 3; /* GLOB_NOMATCH */
        memcpy(dirpart, pattern, dl);
        dirpart[dl] = '\0';
        dir = dirpart;
        have_dir = 1;
    }
    if (!strchr(base, '*') && !strchr(base, '?') && !strchr(base, '[')) {
        struct stat st;
        char full[2048];
        snprintf(full, sizeof(full), "%s", pattern);
        if (stat(full, &st) != 0) return 3;
        pglob->gl_pathv = (char **)malloc(2 * sizeof(char *));
        if (!pglob->gl_pathv) return 3;
        pglob->gl_pathv[0] = dup_string(full);
        pglob->gl_pathv[1] = NULL;
        pglob->gl_pathc = 1;
        return 0;
    }
    DIR *d = opendir(dir);
    if (!d) return 3;
    size_t cap = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (win_fnmatch_here(base, ent->d_name) != 0) continue;
        if (pglob->gl_pathc + 2 > cap) {
            cap = cap ? cap * 2 : 16;
            char **grown = (char **)realloc(pglob->gl_pathv, cap * sizeof(char *));
            if (!grown) {
                closedir(d);
                return 3;
            }
            pglob->gl_pathv = grown;
        }
        char full[2048];
        if (have_dir)
            snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name);
        else
            snprintf(full, sizeof(full), "%s", ent->d_name);
        pglob->gl_pathv[pglob->gl_pathc++] = dup_string(full);
    }
    closedir(d);
    if (!pglob->gl_pathc) return 3;
    pglob->gl_pathv[pglob->gl_pathc] = NULL;
    return 0;
}

/* readlink via the reparse-point handle's final path.  The result is
 * the absolute target (the relative spelling used at creation is not
 * recoverable from the handle), which is consistent for install/
 * uninstall checksum comparisons between two readlink calls. */
extern void *CreateFileA(const char *, unsigned long, unsigned long, void *,
                         unsigned long, unsigned long, void *);
extern unsigned long GetFinalPathNameByHandleA(void *, char *, unsigned long, unsigned long);
extern int CloseHandle(void *);

long readlink(const char *path, char *buf, unsigned long bufsiz) {
    void *h = CreateFileA(path, 0, 7, NULL, 3, 0x00200000UL, NULL);
    if (h == (void *)-1) return -1;
    unsigned long n = GetFinalPathNameByHandleA(h, buf, bufsiz, 0);
    CloseHandle(h);
    if (!n || n >= bufsiz) return -1;
    if (n > 4 && !strncmp(buf, "\\\\?\\", 4)) {
        memmove(buf, buf + 4, n - 4 + 1);
        n -= 4;
    }
    return (long)n;
}

/* --- minimal snprintf for the Windows target (see util.h) --- */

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

int cfpkg_win_snprintf(char *dst, size_t cap, const char *fmt, ...) {
    WinSnprintfState st;
    st.dst = dst;
    st.cap = cap;
    st.len = 0;
    va_list ap;
    va_start(ap, fmt);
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
            unsigned long long v = (unsigned long long)(unsigned long)ptr;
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
    va_end(ap);
    if (cap > 0) dst[st.len < cap ? st.len : cap - 1] = '\0';
    return st.len > 0x7fffffffu ? 0x7fffffff : (int)st.len;
}

void globfree(glob_t *pglob) {
    if (!pglob || !pglob->gl_pathv) return;
    for (size_t i = 0; i < pglob->gl_pathc; i++) free(pglob->gl_pathv[i]);
    free(pglob->gl_pathv);
    pglob->gl_pathv = NULL;
    pglob->gl_pathc = 0;
}
extern int MoveFileExA(const char *, const char *, unsigned long);
extern unsigned long GetModuleFileNameA(void *, char *, unsigned long);
int cfpkg_win_rename(const char *from, const char *to) {
    if (MoveFileExA(from, to, 0x1u)) return 0;
    errno = EEXIST;
    return -1;
}

/* Win32 process runner with a standard command-line encoder.  Wine's CRT
 * _spawnvp joins argv without quoting, which breaks -DNAME="string"
 * arguments on kernel TU compiles; CreateProcessA lets us quote each
 * argument exactly and inherit the CRT's redirected stdio handles. */
typedef struct {
    unsigned long cb;
    char *lpReserved, *lpDesktop, *lpTitle;
    unsigned long dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars;
    unsigned long dwFillAttribute, dwFlags;
    unsigned short wShowWindow, cbReserved2;
    unsigned char *lpReserved2;
    void *hStdInput, *hStdOutput, *hStdError;
} CfpkgWinStartupA;
typedef struct {
    void *hProcess, *hThread;
    unsigned long dwProcessId, dwThreadId;
} CfpkgWinProcInfo;

extern int CreateProcessA(const char *, char *, void *, void *, int, unsigned long,
                          void *, const char *, void *, void *);
extern unsigned long WaitForSingleObject(void *, unsigned long);
extern int GetExitCodeProcess(void *, unsigned long *);
extern int CloseHandle(void *);
extern int SetHandleInformation(void *, unsigned long, unsigned long);
extern intptr_t _get_osfhandle(int);

typedef struct { char *p; size_t len, cap; } WinCmdBuf;

static void win_cmd_reserve(WinCmdBuf *b, size_t extra) {
    if (b->len + extra + 1 <= b->cap) return;
    size_t next = b->cap ? b->cap : 256;
    while (next < b->len + extra + 1) next *= 2;
    char *np = (char *)realloc(b->p, next);
    if (!np) return;
    b->p = np;
    b->cap = next;
}

static void win_cmd_putc(WinCmdBuf *b, char c) {
    win_cmd_reserve(b, 1);
    if (b->p && b->len + 1 < b->cap) b->p[b->len++] = c;
}

static void win_cmd_arg(WinCmdBuf *b, const char *arg) {
    win_cmd_putc(b, '"');
    size_t backslashes = 0;
    for (const char *p = arg; *p; p++) {
        if (*p == '\\') {
            backslashes++;
        } else if (*p == '"') {
            for (size_t i = 0; i < backslashes * 2 + 1; i++) win_cmd_putc(b, '\\');
            backslashes = 0;
            win_cmd_putc(b, '"');
        } else {
            for (size_t i = 0; i < backslashes; i++) win_cmd_putc(b, '\\');
            backslashes = 0;
            win_cmd_putc(b, *p);
        }
    }
    for (size_t i = 0; i < backslashes * 2; i++) win_cmd_putc(b, '\\');
    win_cmd_putc(b, '"');
}

intptr_t cfpkg_win_spawnvp(int mode, const char *cmd, char *const *argv) {
    (void)mode;
    if (!cmd || !argv) { errno = EINVAL; return -1; }
    WinCmdBuf cb = {0};
    win_cmd_reserve(&cb, strlen(cmd) * 2 + 8);
    for (int i = 0; argv[i]; i++) {
        if (i) win_cmd_putc(&cb, ' ');
        win_cmd_arg(&cb, argv[i]);
    }
    win_cmd_putc(&cb, 0);
    if (!cb.p) { errno = ENOMEM; return -1; }

    CfpkgWinStartupA si;
    memset(&si, 0, sizeof(si));
    si.cb = (unsigned long)sizeof(si);
    si.dwFlags = 0x100u; /* STARTF_USESTDHANDLES */
    intptr_t hs[3] = { _get_osfhandle(0), _get_osfhandle(1), _get_osfhandle(2) };
    void *hh[3];
    for (int i = 0; i < 3; i++) {
        hh[i] = (hs[i] == -1) ? (void *)0 : (void *)hs[i];
        if (hh[i]) SetHandleInformation(hh[i], 1u /* HANDLE_FLAG_INHERIT */, 1u);
    }
    si.hStdInput = hh[0];
    si.hStdOutput = hh[1];
    si.hStdError = hh[2];
    CfpkgWinProcInfo pi;
    memset(&pi, 0, sizeof(pi));
    int ok = CreateProcessA(NULL, cb.p, NULL, NULL, 1, 0, NULL, NULL, &si, &pi);
    int saved = (int)errno;
    free(cb.p);
    if (!ok) { errno = ENOENT; return -1; }
    WaitForSingleObject(pi.hProcess, 0xFFFFFFFFu);
    unsigned long code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    (void)saved;
    return (intptr_t)code;
}
#endif /* _WIN32 */

int cfpkg_read_file(const char *path, char **data, size_t *length,
                    char *error, size_t error_size) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        set_error(error, error_size, "cannot open '%s': %s", path,
                  strerror(errno));
        return -1;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        set_error(error, error_size, "cannot seek '%s': %s", path,
                  strerror(errno));
        fclose(file);
        return -1;
    }
    long size = ftell(file);
    if (size < 0 || fseek(file, 0, SEEK_SET) != 0) {
        set_error(error, error_size, "cannot read '%s': %s", path,
                  strerror(errno));
        fclose(file);
        return -1;
    }
    char *buffer = (char *)malloc((size_t)size + 1);
    if (!buffer) {
        set_error(error, error_size, "out of memory reading '%s'", path);
        fclose(file);
        return -1;
    }
    size_t got = fread(buffer, 1, (size_t)size, file);
    if (got != (size_t)size || ferror(file)) {
        set_error(error, error_size, "cannot read '%s': %s", path,
                  strerror(errno));
        free(buffer);
        fclose(file);
        return -1;
    }
    fclose(file);
    buffer[got] = '\0';
    *data = buffer;
    if (length) *length = got;
    return 0;
}

int cfpkg_write_file_atomic(const char *path, const char *data, size_t length,
                            char *error, size_t error_size) {
    size_t plen = strlen(path);
    char *tmp = (char *)malloc(plen + 64);
    if (!tmp) {
        set_error(error, error_size, "out of memory");
        return -1;
    }
    snprintf(tmp, plen + 64, "%s.tmp.%ld", path, (long)getpid());
    FILE *file = fopen(tmp, "wb");
    if (!file) {
        set_error(error, error_size, "cannot create '%s': %s", tmp,
                  strerror(errno));
        free(tmp);
        return -1;
    }
    int ok = 1;
    if (length && fwrite(data, 1, length, file) != length) ok = 0;
    if (fclose(file) != 0) ok = 0;
    if (!ok) {
        set_error(error, error_size, "cannot write '%s': %s", tmp,
                  strerror(errno));
        remove(tmp);
        free(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        set_error(error, error_size, "cannot replace '%s': %s", path,
                  strerror(errno));
        remove(tmp);
        free(tmp);
        return -1;
    }
    free(tmp);
    return 0;
}

int cfpkg_write_file(const char *path, const char *data, size_t length,
                     char *error, size_t error_size) {
    FILE *file = fopen(path, "wb");
    if (!file) {
        set_error(error, error_size, "cannot create '%s': %s", path,
                  strerror(errno));
        return -1;
    }
    if (length && fwrite(data, 1, length, file) != length) {
        set_error(error, error_size, "cannot write '%s': %s", path,
                  strerror(errno));
        fclose(file);
        return -1;
    }
    if (fclose(file) != 0) {
        set_error(error, error_size, "cannot close '%s': %s", path,
                  strerror(errno));
        return -1;
    }
    return 0;
}

int cfpkg_mkdir_p(const char *path, char *error, size_t error_size) {
    if (!path || !path[0]) {
        set_error(error, error_size, "empty directory path");
        return -1;
    }
    size_t length = strlen(path);
    char *copy = (char *)malloc(length + 1);
    if (!copy) {
        set_error(error, error_size, "out of memory");
        return -1;
    }
    memcpy(copy, path, length + 1);
    while (length > 1 && copy[length - 1] == '/') copy[--length] = '\0';
    for (char *cursor = copy + 1; *cursor; cursor++) {
        if (*cursor != '/') continue;
        *cursor = '\0';
        if (mkdir(copy, 0777) != 0 && errno != EEXIST) {
            set_error(error, error_size, "cannot create directory '%s': %s",
                      copy, strerror(errno));
            free(copy);
            return -1;
        }
        *cursor = '/';
    }
    if (mkdir(copy, 0777) != 0 && errno != EEXIST) {
        set_error(error, error_size, "cannot create directory '%s': %s", copy,
                  strerror(errno));
        free(copy);
        return -1;
    }
    struct stat st;
    if (stat(copy, &st) != 0 || !S_ISDIR(st.st_mode)) {
        set_error(error, error_size, "'%s' is not a directory", path);
        free(copy);
        return -1;
    }
    free(copy);
    return 0;
}

static int remove_tree(const char *path, char *error, size_t error_size) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        if (errno == ENOENT) return 0;
        set_error(error, error_size, "cannot access '%s': %s", path,
                  strerror(errno));
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (unlink(path) != 0) {
            set_error(error, error_size, "cannot remove '%s': %s", path,
                      strerror(errno));
            return -1;
        }
        return 0;
    }
    DIR *dir = opendir(path);
    if (!dir) {
        set_error(error, error_size, "cannot open directory '%s': %s", path,
                  strerror(errno));
        return -1;
    }
    int result = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        size_t length = strlen(path) + 1 + strlen(entry->d_name) + 1;
        char *child = (char *)malloc(length);
        if (!child) {
            set_error(error, error_size, "out of memory");
            result = -1;
            break;
        }
        snprintf(child, length, "%s/%s", path, entry->d_name);
        if (remove_tree(child, error, error_size) != 0) result = -1;
        free(child);
        if (result != 0) break;
    }
    closedir(dir);
    if (result != 0) return -1;
    if (rmdir(path) != 0) {
        set_error(error, error_size, "cannot remove directory '%s': %s", path,
                  strerror(errno));
        return -1;
    }
    return 0;
}

int cfpkg_remove_tree(const char *path, char *error, size_t error_size) {
    return remove_tree(path, error, error_size);
}

int cfpkg_path_exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

int cfpkg_is_regular_file(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

int cfpkg_is_directory(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

const char *cfpkg_manifest_name(const char *dir) {
    char path[CFPKG_PATH_MAX + sizeof("/cfabric.toml")];
    if (snprintf(path, sizeof(path), "%s/cfpkg.toml", dir) < (int)sizeof(path) &&
        cfpkg_path_exists(path))
        return "cfpkg.toml";
    if (snprintf(path, sizeof(path), "%s/cfabric.toml", dir) < (int)sizeof(path) &&
        cfpkg_path_exists(path))
        return "cfabric.toml";
    return "cfpkg.toml";
}

char *cfpkg_find_package_root(char *error, size_t error_size) {
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) {
        set_error(error, error_size, "cannot determine current directory: %s",
                  strerror(errno));
        return NULL;
    }
    char *dir = dup_string(cwd);
    if (!dir) {
        set_error(error, error_size, "out of memory");
        return NULL;
    }
    for (;;) {
        size_t length = strlen(dir) + sizeof("/cfabric.toml");
        char *manifest = (char *)malloc(length);
        if (!manifest) {
            set_error(error, error_size, "out of memory");
            free(dir);
            return NULL;
        }
        snprintf(manifest, length, "%s/%s", dir, cfpkg_manifest_name(dir));
        int found = cfpkg_is_regular_file(manifest);
        free(manifest);
        if (found) return dir;
        size_t dir_len = strlen(dir);
        if (dir_len == 1 && dir[0] == '/') break;
        char *slash = strrchr(dir, '/');
        if (!slash) break;
        if (slash == dir) {
            dir[1] = '\0';
        } else {
            *slash = '\0';
        }
    }
    free(dir);
    set_error(error, error_size,
              "could not find cfpkg.toml or cfabric.toml in current directory or any parent");
    return NULL;
}

static int executable_file(const char *path) {
    struct stat st;
    return path && path[0] && stat(path, &st) == 0 && S_ISREG(st.st_mode) &&
           access(path, X_OK) == 0;
}

static char *path_join(const char *dir, const char *name) {
    size_t dir_len = strlen(dir);
    size_t name_len = strlen(name);
    int slash = dir_len > 0 && dir[dir_len - 1] != '/' && dir[dir_len - 1] != '\\';
    char *joined = (char *)malloc(dir_len + (size_t)slash + name_len + 1);
    if (!joined) return NULL;
    memcpy(joined, dir, dir_len);
    size_t offset = dir_len;
    if (slash) joined[offset++] = '/';
    memcpy(joined + offset, name, name_len + 1);
    return joined;
}

static char *search_path(const char *name) {
    const char *path = getenv("PATH");
    if (!path) return NULL;
    const char *start = path;
    for (;;) {
#ifdef _WIN32
        const char *end = strchr(start, ';');
#else
        const char *end = strchr(start, ':');
#endif
        size_t length = end ? (size_t)(end - start) : strlen(start);
        char *dir = (char *)malloc(length + 1);
        if (!dir) return NULL;
        if (length) memcpy(dir, start, length);
        dir[length] = '\0';
        char *candidate = path_join(length ? dir : ".", name);
        free(dir);
        if (!candidate) return NULL;
        if (executable_file(candidate)) return candidate;
#ifdef _WIN32
        {
            size_t cl = strlen(candidate);
            if (cl < 4 || strcmp(candidate + cl - 4, ".exe")) {
                char *exe_candidate = (char *)realloc(candidate, cl + 5);
                if (!exe_candidate) return NULL;
                memcpy(exe_candidate + cl, ".exe", 5);
                candidate = exe_candidate;
                if (executable_file(candidate)) return candidate;
            }
        }
#endif
        free(candidate);
        if (!end) break;
        start = end + 1;
    }
    return NULL;
}

static char *find_cfabric_beside(const char *self_path) {
    if (!self_path || !self_path[0]) return NULL;
    const char *slash = strrchr(self_path, '/');
#ifdef _WIN32
    {
        const char *bslash = strrchr(self_path, '\\');
        if (bslash && (!slash || bslash > slash)) slash = bslash;
    }
#endif
    if (!slash) return NULL;
    size_t dir_len = slash == self_path ? 1 : (size_t)(slash - self_path);
    char *dir = (char *)malloc(dir_len + 1);
    if (!dir) return NULL;
    memcpy(dir, self_path, dir_len);
    dir[dir_len] = '\0';
    char *candidate = path_join(dir, "cfabric");
    free(dir);
    if (!candidate) return NULL;
    if (executable_file(candidate)) return candidate;
#ifdef _WIN32
    {
        size_t cl = strlen(candidate);
        char *exe_candidate = (char *)realloc(candidate, cl + 5);
        if (!exe_candidate) { free(candidate); return NULL; }
        memcpy(exe_candidate + cl, ".exe", 5);
        candidate = exe_candidate;
        if (executable_file(candidate)) return candidate;
    }
#endif
    free(candidate);
    return NULL;
}

char *cfpkg_find_cfabric(const char *override_path, const char *argv0,
                         char *error, size_t error_size) {
    if (override_path && override_path[0]) {
        if (!executable_file(override_path)) {
            set_error(error, error_size, "cfabric executable not found: '%s'",
                      override_path);
            return NULL;
        }
        char *found = dup_string(override_path);
        if (!found) set_error(error, error_size, "out of memory");
        return found;
    }
    const char *env_path = getenv("CFABRIC");
    if (env_path && env_path[0]) {
        if (!executable_file(env_path)) {
            set_error(error, error_size,
                      "CFABRIC does not name an executable: '%s'", env_path);
            return NULL;
        }
        char *found = dup_string(env_path);
        if (!found) set_error(error, error_size, "out of memory");
        return found;
    }
    char *beside = find_cfabric_beside(argv0);
    if (beside) return beside;
#ifdef _WIN32
    {
        /* Launchers such as WSL interop may pass only the basename as argv[0];
         * query the module path so the sibling cfabric.exe is still found. */
        char self[CFPKG_PATH_MAX];
        unsigned long n = GetModuleFileNameA((void *)0, self, (unsigned long)sizeof(self));
        if (n > 0 && n < (unsigned long)sizeof(self)) {
            self[n] = '\0';
            beside = find_cfabric_beside(self);
            if (beside) return beside;
        }
    }
#endif
    char *found = search_path("cfabric");
    if (found) return found;
    set_error(error, error_size,
              "cannot locate cfabric executable (use --cfabric or set CFABRIC)");
    return NULL;
}

int cfpkg_trace_commands_enabled(void) {
    const char *v = getenv("CFPKG_TRACE_COMMANDS");
    return v && *v && strcmp(v, "0") != 0;
}

static void print_shell_quoted(FILE *out, const char *arg) {
    if (!arg) {
        fputs("''", out);
        return;
    }
    bool safe = *arg != '\0';
    for (const char *p = arg; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || strchr("_-./+:=,@%", c))) {
            safe = false;
            break;
        }
    }
    if (safe) {
        fputs(arg, out);
        return;
    }
    fputc('\'', out);
    for (const char *p = arg; *p; p++) {
        if (*p == '\'') fputs("'\\''", out);
        else fputc(*p, out);
    }
    fputc('\'', out);
}

void cfpkg_print_command(FILE *out, char *const argv[]) {
    if (!out || !argv) return;
    for (size_t i = 0; argv[i]; i++) {
        if (i) fputc(' ', out);
        print_shell_quoted(out, argv[i]);
    }
}

static void cfpkg_report_process_command(char *const argv[], int rc,
                                         const char *kind) {
    if (!argv || !argv[0]) return;
    if (kind) {
        fprintf(stderr, "cfpkg: %s (exit %d): ", kind, rc);
        cfpkg_print_command(stderr, argv);
        fputc('\n', stderr);
    }
}

int cfpkg_run_process(char *const argv[]) {
    bool trace = cfpkg_trace_commands_enabled();
    if (trace) {
        fputs("cfpkg: exec: ", stderr);
        cfpkg_print_command(stderr, argv);
        fputc('\n', stderr);
        fflush(stderr);
    }
#ifdef _WIN32
    intptr_t rc = _spawnvp(P_WAIT, argv[0], argv);
    if (rc < 0) {
        fprintf(stderr, "cfpkg: error: cannot execute '%s': %s\n", argv[0],
                strerror(errno));
        return 127;
    }
    if (rc != 0)
        cfpkg_report_process_command(argv, (int)rc, "failing command");
    return (int)rc;
#else
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "cfpkg: error: cannot start process: %s\n",
                strerror(errno));
        return -1;
    }
    if (pid == 0) {
        execvp(argv[0], argv);
        fprintf(stderr, "cfpkg: error: cannot execute '%s': %s\n", argv[0],
                strerror(errno));
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        fprintf(stderr, "cfpkg: error: wait failed: %s\n", strerror(errno));
        return -1;
    }
    int rc = WIFEXITED(status) ? WEXITSTATUS(status)
             : WIFSIGNALED(status) ? 128 + WTERMSIG(status)
             : 1;
    if (rc != 0)
        cfpkg_report_process_command(argv, rc, "failing command");
    return rc;
#endif
}

int cfpkg_run_capture(char *const argv[], char **output, size_t *length) {
    return cfpkg_run_filter(argv, -1, output, length);
}

int cfpkg_run_process_capture_stderr(char *const argv[], char **output,
                                     size_t *length) {
    if (output) *output = NULL;
    if (length) *length = 0;
    if (!argv || !argv[0]) return -1;
    if (cfpkg_trace_commands_enabled()) {
        fputs("cfpkg: exec: ", stderr);
        cfpkg_print_command(stderr, argv);
        fputc('\n', stderr);
        fflush(stderr);
    }
#ifdef _WIN32
    int fds[2];
    if (_pipe(fds, 4096, 0) != 0) {
        fprintf(stderr, "cfpkg: error: cannot create pipe: %s\n",
                strerror(errno));
        return -1;
    }
    int saved_err = _dup(STDERR_FILENO);
    if (saved_err < 0 || _dup2(fds[1], STDERR_FILENO) < 0) {
        fprintf(stderr, "cfpkg: error: cannot redirect stderr: %s\n",
                strerror(errno));
        if (saved_err >= 0) _close(saved_err);
        _close(fds[0]);
        _close(fds[1]);
        return -1;
    }
    _close(fds[1]);
    intptr_t child = _spawnvp(_P_NOWAIT, argv[0], argv);
    int spawn_errno = errno;
    _dup2(saved_err, STDERR_FILENO);
    _close(saved_err);
    if (child < 0) {
        _close(fds[0]);
        errno = spawn_errno;
        fprintf(stderr, "cfpkg: error: cannot execute '%s': %s\n", argv[0],
                strerror(errno));
        return 127;
    }
    size_t cap = 1024, used = 0;
    char *buffer = (char *)malloc(cap);
    if (!buffer) {
        _close(fds[0]);
        int term = 0;
        _cwait(&term, child, 0);
        return -1;
    }
    for (;;) {
        if (used + 512 + 1 > cap) {
            size_t next = cap * 2;
            char *grown = (char *)realloc(buffer, next);
            if (!grown) break;
            buffer = grown;
            cap = next;
        }
        int got = _read(fds[0], buffer + used, (unsigned int)(cap - used - 1));
        if (got <= 0) break;
        fwrite(buffer + used, 1, (size_t)got, stderr);
        fflush(stderr);
        used += (size_t)got;
    }
    buffer[used] = '\0';
    _close(fds[0]);
    int term = 0;
    intptr_t waited = _cwait(&term, child, 0);
    int rc = waited < 0 ? 1 : term;
    if (output) *output = buffer;
    else free(buffer);
    if (length) *length = used;
    if (rc != 0) cfpkg_report_process_command(argv, rc, "failing command");
    return rc;
#else
    int fds[2];
    if (pipe(fds) != 0) {
        fprintf(stderr, "cfpkg: error: cannot create pipe: %s\n",
                strerror(errno));
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "cfpkg: error: cannot start process: %s\n",
                strerror(errno));
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        if (dup2(fds[1], STDERR_FILENO) < 0) _exit(127);
        close(fds[1]);
        execvp(argv[0], argv);
        fprintf(stderr, "cfpkg: error: cannot execute '%s': %s\n", argv[0],
                strerror(errno));
        _exit(127);
    }
    close(fds[1]);
    size_t cap = 1024, used = 0;
    char *buffer = (char *)malloc(cap);
    if (!buffer) {
        char drain[512];
        while (read(fds[0], drain, sizeof(drain)) > 0) {}
        close(fds[0]);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        return -1;
    }
    for (;;) {
        if (used + 512 + 1 > cap) {
            size_t next = cap * 2;
            char *grown = (char *)realloc(buffer, next);
            if (!grown) break;
            buffer = grown;
            cap = next;
        }
        ssize_t got = read(fds[0], buffer + used, cap - used - 1);
        if (got < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (got == 0) break;
        fwrite(buffer + used, 1, (size_t)got, stderr);
        fflush(stderr);
        used += (size_t)got;
    }
    buffer[used] = '\0';
    close(fds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        fprintf(stderr, "cfpkg: error: wait failed: %s\n", strerror(errno));
        free(buffer);
        return -1;
    }
    int rc = WIFEXITED(status) ? WEXITSTATUS(status)
             : WIFSIGNALED(status) ? 128 + WTERMSIG(status)
             : 1;
    if (output) *output = buffer;
    else free(buffer);
    if (length) *length = used;
    if (rc != 0) cfpkg_report_process_command(argv, rc, "failing command");
    return rc;
#endif
}

int cfpkg_run_filter(char *const argv[], int input_fd, char **output, size_t *length) {
    if (!output) return -1;
    *output = NULL;
    if (length) *length = 0;
#ifdef _WIN32
    {
        int fds[2];
        if (_pipe(fds, 4096, 0) != 0) {
            fprintf(stderr, "cfpkg: error: cannot create pipe: %s\n", strerror(errno));
            return -1;
        }
        int saved_out = _dup(STDOUT_FILENO);
        int saved_in = -1;
        if (saved_out < 0 || _dup2(fds[1], STDOUT_FILENO) < 0) {
            fprintf(stderr, "cfpkg: error: cannot redirect stdout: %s\n", strerror(errno));
            _close(fds[0]);
            _close(fds[1]);
            if (saved_out >= 0) _close(saved_out);
            return -1;
        }
        if (input_fd >= 0) {
            saved_in = _dup(STDIN_FILENO);
            if (saved_in < 0 || _dup2(input_fd, STDIN_FILENO) < 0) {
                fprintf(stderr, "cfpkg: error: cannot redirect stdin: %s\n", strerror(errno));
                _dup2(saved_out, STDOUT_FILENO);
                _close(saved_out);
                if (saved_in >= 0) _close(saved_in);
                _close(fds[0]);
                _close(fds[1]);
                return -1;
            }
        }
        _close(fds[1]);
        intptr_t child = _spawnvp(P_WAIT, argv[0], argv);
        int spawn_errno = errno;
        _dup2(saved_out, STDOUT_FILENO);
        _close(saved_out);
        if (saved_in >= 0) {
            _dup2(saved_in, STDIN_FILENO);
            _close(saved_in);
        }
        size_t cap = 256;
        size_t used = 0;
        char *buffer = (char *)malloc(cap);
        if (!buffer) {
            _close(fds[0]);
            return -1;
        }
        for (;;) {
            if (used + 128 + 1 > cap) {
                size_t next = cap * 2;
                char *grown = (char *)realloc(buffer, next);
                if (!grown) {
                    free(buffer);
                    _close(fds[0]);
                    return -1;
                }
                buffer = grown;
                cap = next;
            }
            int got = _read(fds[0], buffer + used, (unsigned int)(cap - used - 1));
            if (got < 0) break;
            if (got == 0) break;
            used += (size_t)got;
        }
        buffer[used] = '\0';
        _close(fds[0]);
        *output = buffer;
        if (length) *length = used;
        if (child < 0) {
            fprintf(stderr, "cfpkg: error: cannot execute '%s': %s\n", argv[0],
                    strerror(spawn_errno));
            return 127;
        }
        return (int)child;
    }
#endif
#ifndef _WIN32
    int fds[2];
    if (pipe(fds) != 0) {
        fprintf(stderr, "cfpkg: error: cannot create pipe: %s\n",
                strerror(errno));
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "cfpkg: error: cannot start process: %s\n",
                strerror(errno));
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        if (input_fd >= 0 && dup2(input_fd, STDIN_FILENO) < 0) _exit(127);
        if (input_fd > STDERR_FILENO) close(input_fd);
        if (dup2(fds[1], STDOUT_FILENO) < 0) _exit(127);
        close(fds[1]);
        execvp(argv[0], argv);
        fprintf(stderr, "cfpkg: error: cannot execute '%s': %s\n", argv[0],
                strerror(errno));
        _exit(127);
    }
    close(fds[1]);
    size_t cap = 256;
    size_t used = 0;
    char *buffer = (char *)malloc(cap);
    if (!buffer) {
        close(fds[0]);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        return -1;
    }
    for (;;) {
        if (used + 128 + 1 > cap) {
            size_t next = cap * 2;
            char *grown = (char *)realloc(buffer, next);
            if (!grown) {
                free(buffer);
                close(fds[0]);
                int st = 0;
                while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
                return -1;
            }
            buffer = grown;
            cap = next;
        }
        ssize_t got = read(fds[0], buffer + used, cap - used - 1);
        if (got < 0) {
            if (errno == EINTR) continue;
            close(fds[0]);
            free(buffer);
            while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
            return -1;
        }
        if (got == 0) break;
        used += (size_t)got;
    }
    buffer[used] = '\0';
    close(fds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        free(buffer);
        return -1;
    }
    *output = buffer;
    if (length) *length = used;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
#endif /* !_WIN32 */
}

#define _XOPEN_SOURCE 700
#define _POSIX_C_SOURCE 200809L

/* Linux kernel build support for cfpkg: `cfpkg kernel` drives OS
 * kernel builds (Linux today; the tool and config subcommands are
 * shared infrastructure other kernels use too).
 *
 * Subcommands:
 *   kernel linux config <srcdir>   .config -> autoconf.h + auto.conf
 *   kernel tool ar <out.a> <obj>...       deterministic GNU ar archive
 *   kernel tool objcopy-binary <in> <out> [section ...]
 *   kernel tool objcopy-strip <in> <out> [-S] [-R <section>]...
 *   kernel tool gzip <in> <out>           fixed-Huffman gzip stream
 *   kernel tool mkpiggy <piggy.gz> <out.S>
 *   kernel tool ld-r <out> <in>...        partial link (ld -r)
 *   kernel tool ld [ld args...]          linker-script link (GNU ld subset)
 *   kernel tool inat-tables <srcdir>      inat-tables.c generation
 *   kernel tool crc32table <srcdir>       lib/crc32table.h generation
 *   kernel tool capflags <srcdir>         cpu/capflags.c generation
 *   kernel tool cpustr <srcdir>           boot/cpustr.h generation
 *   kernel tool offsets-probe <srcdir> <src> <guard> <out>
 *                                         bounds.h/asm-offsets.h via probe
 *
 * The ar/objcopy/gzip/mkpiggy/ld-r/ld tools and the generated-header
 * reimplementations above replace the external binutils/awk/shell
 * helpers the kernel image pipeline used to shell out to.  The internal
 * linker handles all of the kernel's linker-script and shared-object
 * links (vdso, realmode, compressed, setup and the final vmlinux from
 * built-in.a); C and assembly TUs (including the -m16 setup code) are
 * compiled and assembled by cfabric, and relocs tables are generated
 * internally (elf_relocs_generate). */
#include "kernel.h"
#include "util.h"

#include <errno.h>
#include <dirent.h>
#include <stdarg.h>
#include <setjmp.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
/* Windows host backend (see util.c): spawn-based process running;
 * fork pools degrade to sequential execution. */
#include <io.h>
#include <process.h>
typedef intptr_t pid_t;
#define getpid _getpid
#define mkdir(path, mode) _mkdir(path)
#define rmdir _rmdir
#define unlink _unlink
#define chdir _chdir
#define getcwd(buf, size) _getcwd(buf, (int)(size))
#define access(path, mode) _access(path, mode)
#define pipe(fds) _pipe((fds), 4096, 0)
#define read(fd, buf, n) _read((fd), (buf), (unsigned int)(n))
#define write(fd, buf, n) _write((fd), (buf), (unsigned int)(n))
#define close(fd) _close(fd)
#define dup2(a, b) _dup2(a, b)
#define strtok_r strtok_s
extern char *strtok_s(char *, const char *, char **);
extern int _putenv_s(const char *, const char *);
#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#endif
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

/* ------------------------------------------------------------------ */
/* small growable buffer                                               */

typedef struct {
    unsigned char *data;
    size_t len;
    size_t cap;
} Buf;

static void buf_put(Buf *b, const void *src, size_t n) {
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->len + n) cap *= 2;
        unsigned char *next = (unsigned char *)realloc(b->data, cap);
        if (!next) {
            fprintf(stderr, "cfpkg kernel: out of memory\n");
            exit(1);
        }
        b->data = next;
        b->cap = cap;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void buf_puts(Buf *b, const char *s) { buf_put(b, s, strlen(s)); }

static void buf_put_u32be(Buf *b, uint32_t v) {
    unsigned char bytes[4] = {(unsigned char)(v >> 24), (unsigned char)(v >> 16),
                              (unsigned char)(v >> 8), (unsigned char)v};
    buf_put(b, bytes, 4);
}

static void buf_put_u32le(Buf *b, uint32_t v) {
    unsigned char bytes[4] = {(unsigned char)v, (unsigned char)(v >> 8),
                              (unsigned char)(v >> 16), (unsigned char)(v >> 24)};
    buf_put(b, bytes, 4);
}

static int read_whole(const char *path, unsigned char **data, size_t *length) {
    char error[512];
    char *text = NULL;
    if (cfpkg_read_file(path, &text, length, error, sizeof(error)) != 0) {
        fprintf(stderr, "cfpkg kernel: %s\n", error);
        return -1;
    }
    *data = (unsigned char *)text;
    return 0;
}

static int write_whole(const char *path, const unsigned char *data, size_t length) {
    char error[512];
    if (cfpkg_write_file(path, (const char *)data, length, error, sizeof(error)) != 0) {
        fprintf(stderr, "cfpkg kernel: %s\n", error);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* minimal little-endian ELF reader (32/64-bit)                        */

typedef struct {
    int is64;
    const unsigned char *d;
    size_t n;
    uint64_t phoff;
    uint64_t shoff;
    unsigned phentsize, phnum, shentsize, shnum, shstrndx;
} Elf;

static uint16_t elf_u16(const unsigned char *p) {
    return (uint16_t)(p[0] | ((unsigned)p[1] << 8));
}

static uint32_t elf_u32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t elf_u64(const unsigned char *p) {
    return (uint64_t)elf_u32(p) | ((uint64_t)elf_u32(p + 4) << 32);
}

static int elf_open(Elf *elf, const unsigned char *data, size_t length) {
    memset(elf, 0, sizeof(*elf));
    elf->d = data;
    elf->n = length;
    if (length < 52 || memcmp(data, "\177ELF", 4) != 0) return -1;
    if (data[5] != 1) return -1; /* little-endian only */
    elf->is64 = data[4] == 2;
    if (!elf->is64 && data[4] != 1) return -1;
    if (elf->is64) {
        if (length < 64) return -1;
        elf->phoff = elf_u64(data + 32);
        elf->shoff = elf_u64(data + 40);
        elf->phentsize = elf_u16(data + 54);
        elf->phnum = elf_u16(data + 56);
        elf->shentsize = elf_u16(data + 58);
        elf->shnum = elf_u16(data + 60);
        elf->shstrndx = elf_u16(data + 62);
    } else {
        elf->phoff = elf_u32(data + 28);
        elf->shoff = elf_u32(data + 32);
        elf->phentsize = elf_u16(data + 42);
        elf->phnum = elf_u16(data + 44);
        elf->shentsize = elf_u16(data + 46);
        elf->shnum = elf_u16(data + 48);
        elf->shstrndx = elf_u16(data + 50);
    }
    if (elf->phnum && (!elf->phentsize ||
                       elf->phoff + (uint64_t)elf->phnum * elf->phentsize > length))
        return -1;
    if (elf->shnum && (!elf->shentsize ||
                       elf->shoff + (uint64_t)elf->shnum * elf->shentsize > length))
        return -1;
    return 0;
}

/* Returns 0 and fills fields, or -1 when index i is out of range. */
static int elf_phdr(const Elf *elf, unsigned i, uint32_t *type, uint64_t *offset,
                    uint64_t *paddr, uint64_t *filesz, uint64_t *memsz) {
    const unsigned char *p;
    if (i >= elf->phnum) return -1;
    p = elf->d + elf->phoff + (uint64_t)i * elf->phentsize;
    if (elf->is64) {
        *type = elf_u32(p);
        *offset = elf_u64(p + 8);
        *paddr = elf_u64(p + 24);
        *filesz = elf_u64(p + 32);
        *memsz = elf_u64(p + 40);
    } else {
        *type = elf_u32(p);
        *offset = elf_u32(p + 4);
        *paddr = elf_u32(p + 12);
        *filesz = elf_u32(p + 16);
        *memsz = elf_u32(p + 20);
    }
    return 0;
}

static int elf_shdr(const Elf *elf, unsigned i, uint32_t *name, uint32_t *type,
                    uint64_t *flags, uint64_t *addr, uint64_t *offset,
                    uint64_t *size, uint32_t *link) {
    const unsigned char *p;
    if (i >= elf->shnum) return -1;
    p = elf->d + elf->shoff + (uint64_t)i * elf->shentsize;
    if (elf->is64) {
        *name = elf_u32(p);
        *type = elf_u32(p + 4);
        *flags = elf_u64(p + 8);
        *addr = elf_u64(p + 16);
        *offset = elf_u64(p + 24);
        *size = elf_u64(p + 32);
        *link = elf_u32(p + 40);
    } else {
        *name = elf_u32(p);
        *type = elf_u32(p + 4);
        *flags = elf_u32(p + 8);
        *addr = elf_u32(p + 12);
        *offset = elf_u32(p + 16);
        *size = elf_u32(p + 20);
        *link = elf_u32(p + 24);
    }
    return 0;
}

static const char *elf_string(const Elf *elf, uint64_t table_off, uint64_t table_size,
                              uint32_t name_off) {
    const unsigned char *base;
    size_t remaining;
    if (name_off >= table_size) return "";
    base = elf->d + table_off + name_off;
    remaining = (size_t)(table_size - name_off);
    if (table_off + name_off >= elf->n) return "";
    if (remaining > elf->n - (size_t)(table_off + name_off))
        remaining = elf->n - (size_t)(table_off + name_off);
    return (const char *)base;
}

/* ------------------------------------------------------------------ */
/* kernel linux config: .config -> autoconf.h / auto.conf              */

/* Parse one "VERSION = 6" style Makefile assignment into out. */
static int makefile_var(const char *text, const char *name, char *out, size_t out_size) {
    size_t name_len = strlen(name);
    const char *p = text;
    while (*p) {
        const char *line_end = strchr(p, '\n');
        size_t line_len = line_end ? (size_t)(line_end - p) : strlen(p);
        if (line_len > name_len && strncmp(p, name, name_len) == 0) {
            const char *q = p + name_len;
            const char *end = p + line_len;
            while (q < end && (*q == ' ' || *q == '\t')) q++;
            if (q < end && *q == '=') {
                q++;
                while (q < end && (*q == ' ' || *q == '\t')) q++;
                while (end > q && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r'))
                    end--;
                size_t len = (size_t)(end - q);
                if (len >= out_size) len = out_size - 1;
                memcpy(out, q, len);
                out[len] = '\0';
                return 0;
            }
        }
        if (!line_end) break;
        p = line_end + 1;
    }
    return -1;
}

struct config_entry {
    char *name;  /* without CONFIG_ prefix */
    char *value; /* NULL when unset */
};

static int kernel_linux_config(const char *srcdir) {
    char path[CFPKG_PATH_MAX];
    char error[512];
    unsigned char *config_data = NULL;
    size_t config_len = 0;
    unsigned char *makefile_data = NULL;
    size_t makefile_len = 0;
    struct config_entry *entries = NULL;
    size_t n_entries = 0, cap_entries = 0;
    int rc = 1;
    char version[64] = "";
    const char *arch = "x86_64";

    snprintf(path, sizeof(path), "%s/.config", srcdir);
    if (read_whole(path, &config_data, &config_len) != 0) return 1;
    snprintf(path, sizeof(path), "%s/Makefile", srcdir);
    if (read_whole(path, &makefile_data, &makefile_len) != 0) goto done;

    {
        char major[16] = "", minor[16] = "", patch[16] = "", extra[32] = "";
        makefile_var((const char *)makefile_data, "VERSION", major, sizeof(major));
        makefile_var((const char *)makefile_data, "PATCHLEVEL", minor, sizeof(minor));
        makefile_var((const char *)makefile_data, "SUBLEVEL", patch, sizeof(patch));
        makefile_var((const char *)makefile_data, "EXTRAVERSION", extra, sizeof(extra));
        snprintf(version, sizeof(version), "%s.%s.%s%s", major, minor, patch, extra);
    }

    /* Parse .config in order: entries and unset markers. */
    {
        char *cursor = (char *)config_data;
        char *end = cursor + config_len;
        while (cursor < end) {
            char *line_end = memchr(cursor, '\n', (size_t)(end - cursor));
            char *line = cursor;
            size_t len = line_end ? (size_t)(line_end - cursor) : (size_t)(end - cursor);
            while (len && (line[len - 1] == '\r' || line[len - 1] == ' ' || line[len - 1] == '\t'))
                len--;
            line[len] = '\0';
            cursor = line_end ? line_end + 1 : end;

            const char *name = NULL;
            const char *value = NULL;
            char *eq = NULL;
            if (!strncmp(line, "CONFIG_", 7) && (eq = strchr(line, '=')) != NULL) {
                name = line + 7;
                *eq = '\0';
                value = eq + 1;
            } else if (!strncmp(line, "# CONFIG_", 9)) {
                const char *suffix = " is not set";
                size_t line_total = strlen(line);
                size_t suffix_len = strlen(suffix);
                if (line_total > 9 + suffix_len &&
                    !strcmp(line + line_total - suffix_len, suffix)) {
                    name = line + 9;
                    line[line_total - suffix_len] = '\0';
                    value = NULL;
                }
            }
            if (!name || !*name) continue;
            if (n_entries >= cap_entries) {
                cap_entries = cap_entries ? cap_entries * 2 : 1024;
                struct config_entry *next =
                    (struct config_entry *)realloc(entries, cap_entries * sizeof(*entries));
                if (!next) {
                    fprintf(stderr, "cfpkg kernel: out of memory\n");
                    goto done;
                }
                entries = next;
            }
            entries[n_entries].name = strdup(name);
            entries[n_entries].value = value ? strdup(value) : NULL;
            n_entries++;
            if (value && !strcmp(value, "y")) {
                if (!strcmp(name, "X86_64")) arch = "x86_64";
                else if (!strcmp(name, "ARM64")) arch = "arm64";
                else if (!strcmp(name, "ARM")) arch = "arm";
                else if (!strcmp(name, "RISCV")) arch = "riscv";
                else if (!strcmp(name, "PPC64")) arch = "powerpc";
                else if (!strcmp(name, "MIPS")) arch = "mips";
                else if (!strcmp(name, "S390")) arch = "s390";
            }
        }
    }

    {
        Buf autoconf = {0};
        Buf autoconf_conf = {0};
        char heading[256];
        snprintf(heading, sizeof(heading),
                 "/*\n * Automatically generated file; DO NOT EDIT.\n"
                 " * Linux/%s %s Kernel Configuration\n */\n",
                 arch, version);
        buf_puts(&autoconf, heading);
        snprintf(heading, sizeof(heading),
                 "#\n# Automatically generated file; DO NOT EDIT.\n"
                 "# Linux/%s %s Kernel Configuration\n#\n",
                 arch, version);
        buf_puts(&autoconf_conf, heading);
        for (size_t i = 0; i < n_entries; i++) {
            const char *name = entries[i].name;
            const char *value = entries[i].value;
            char tmp[CFPKG_PATH_MAX];
            if (!value) continue;
            if (value[0] == '"' && strlen(value) >= 2 && value[strlen(value) - 1] == '"') {
                /* auto.conf carries string values raw (unquoted,
                 * unescaped); autoconf.h below keeps the .config
                 * quoted form, which is exactly the C-escaped form
                 * kbuild's print_symbol_for_c emits. */
                char *raw = (char *)malloc(strlen(value) + 1);
                if (!raw) exit(1);
                size_t w = 0;
                for (size_t r = 1; value[r + 1]; r++) {
                    if (value[r] == '\\' && (value[r + 1] == '"' || value[r + 1] == '\\')) r++;
                    raw[w++] = value[r];
                }
                raw[w] = '\0';
                snprintf(tmp, sizeof(tmp), "CONFIG_%s=%s\n", name, raw);
                free(raw);
            } else {
                snprintf(tmp, sizeof(tmp), "CONFIG_%s=%s\n", name, value);
            }
            buf_puts(&autoconf_conf, tmp);
            if (!strcmp(value, "y")) {
                snprintf(tmp, sizeof(tmp), "#define CONFIG_%s 1\n", name);
            } else if (!strcmp(value, "m")) {
                snprintf(tmp, sizeof(tmp), "#define CONFIG_%s_MODULE 1\n", name);
            } else {
                snprintf(tmp, sizeof(tmp), "#define CONFIG_%s %s\n", name, value);
            }
            buf_puts(&autoconf, tmp);
        }
        buf_put(&autoconf, "", 1);
        buf_put(&autoconf_conf, "", 1);

        snprintf(path, sizeof(path), "%s/include/generated", srcdir);
        if (cfpkg_mkdir_p(path, error, sizeof(error)) != 0) {
            fprintf(stderr, "cfpkg kernel: %s\n", error);
            free(autoconf.data);
            free(autoconf_conf.data);
            goto done;
        }
        snprintf(path, sizeof(path), "%s/include/config", srcdir);
        if (cfpkg_mkdir_p(path, error, sizeof(error)) != 0) {
            fprintf(stderr, "cfpkg kernel: %s\n", error);
            free(autoconf.data);
            free(autoconf_conf.data);
            goto done;
        }
        snprintf(path, sizeof(path), "%s/include/generated/autoconf.h", srcdir);
        if (write_whole(path, autoconf.data, autoconf.len - 1) != 0) {
            free(autoconf.data);
            free(autoconf_conf.data);
            goto done;
        }
        snprintf(path, sizeof(path), "%s/include/config/auto.conf", srcdir);
        if (write_whole(path, autoconf_conf.data, autoconf_conf.len - 1) != 0) {
            free(autoconf.data);
            free(autoconf_conf.data);
            goto done;
        }
        free(autoconf.data);
        free(autoconf_conf.data);
        rc = 0;
    }

done:
    for (size_t i = 0; i < n_entries; i++) {
        free(entries[i].name);
        free(entries[i].value);
    }
    free(entries);
    free(config_data);
    free(makefile_data);
    return rc;
}

/* ------------------------------------------------------------------ */
/* kernel tool ar: deterministic GNU SysV archive with symbol index    */

static void ar_put_field(char *dst, size_t width, const char *text) {
    size_t len = strlen(text);
    if (len > width) len = width;
    memset(dst, ' ', width);
    memcpy(dst, text, len);
}

static void ar_write_header_mode(Buf *out, const char *name_field, uint64_t size,
                                 const char *mode_field) {
    char header[60];
    char number[24];
    int blank_numeric = !strcmp(name_field, "//");
    memset(header, ' ', sizeof(header));
    memcpy(header, name_field, strlen(name_field) < 16 ? strlen(name_field) : 16);
    ar_put_field(header + 16, 12, blank_numeric ? "" : "0"); /* mtime */
    ar_put_field(header + 28, 6, blank_numeric ? "" : "0");  /* uid */
    ar_put_field(header + 34, 6, blank_numeric ? "" : "0");  /* gid */
    memcpy(header + 40, mode_field, 8);       /* mode */
    snprintf(number, sizeof(number), "%llu", (unsigned long long)size);
    ar_put_field(header + 48, 10, number);
    header[58] = '`';
    header[59] = '\n';
    buf_put(out, header, sizeof(header));
}

struct ar_symbol {
    char *name;
    int member;
};

static int ar_collect_symbols(const unsigned char *data, size_t length, int member,
                              struct ar_symbol **symbols, size_t *count, size_t *cap) {
    Elf elf;
    if (elf_open(&elf, data, length) != 0) return 0; /* not ELF: no symbols */
    for (unsigned s = 0; s < elf.shnum; s++) {
        uint32_t name, type, link;
        uint64_t flags, addr, offset, size;
        if (elf_shdr(&elf, s, &name, &type, &flags, &addr, &offset, &size, &link) != 0)
            continue;
        if (type != 2) continue; /* SHT_SYMTAB */
        uint32_t str_name, str_type, str_link;
        uint64_t str_flags, str_addr, str_off, str_size;
        if (elf_shdr(&elf, (unsigned)link, &str_name, &str_type, &str_flags, &str_addr,
                     &str_off, &str_size, &str_link) != 0)
            continue;
        size_t stride = elf.is64 ? 24 : 16;
        if (!stride) continue;
        uint64_t nsyms = size / stride;
        for (uint64_t i = 0; i < nsyms; i++) {
            const unsigned char *sym = data + offset + i * stride;
            uint32_t sym_name;
            unsigned char info;
            unsigned shndx;
            if (elf.is64) {
                sym_name = elf_u32(sym);
                info = sym[4];
                shndx = elf_u16(sym + 6);
            } else {
                sym_name = elf_u32(sym);
                info = sym[12];
                shndx = elf_u16(sym + 14);
            }
            unsigned bind = info >> 4;
            unsigned sym_type = info & 0xf;
            if ((bind != 1 && bind != 2) || shndx == 0 || sym_type == 3 || sym_type == 4)
                continue;
            const char *text = elf_string(&elf, str_off, str_size, sym_name);
            if (!text[0]) continue;
            if (*count >= *cap) {
                *cap = *cap ? *cap * 2 : 1024;
                struct ar_symbol *next =
                    (struct ar_symbol *)realloc(*symbols, *cap * sizeof(**symbols));
                if (!next) exit(1);
                *symbols = next;
            }
            (*symbols)[*count].name = strdup(text);
            (*symbols)[*count].member = member;
            (*count)++;
        }
    }
    return 0;
}

static int ar_write_files(const char *out_path, char **members, int n_members) {
    unsigned char **bodies = (unsigned char **)calloc((size_t)n_members, sizeof(*bodies));
    size_t *sizes = (size_t *)calloc((size_t)n_members, sizeof(*sizes));
    struct ar_symbol *symbols = NULL;
    size_t n_symbols = 0, cap_symbols = 0;
    if (!bodies || !sizes) exit(1);
    for (int i = 0; i < n_members; i++) {
        if (read_whole(members[i], &bodies[i], &sizes[i]) != 0) return 1;
        ar_collect_symbols(bodies[i], sizes[i], i, &symbols, &n_symbols, &cap_symbols);
    }

    /* Long-name string table ("//" member) for names that do not fit
     * the 16-byte header field. */
    Buf string_table = {0};
    char **name_fields = (char **)calloc((size_t)n_members, sizeof(char *));
    if (!name_fields) exit(1);
    for (int i = 0; i < n_members; i++) {
        name_fields[i] = (char *)calloc(17, 1);
        if (!name_fields[i]) exit(1);
    }
    for (int i = 0; i < n_members; i++) {
        const char *base = strrchr(members[i], '/');
        base = base ? base + 1 : members[i];
        size_t len = strlen(base);
        if (len <= 15 && !strchr(base, ' ')) {
            memcpy(name_fields[i], base, len);
            name_fields[i][len] = '/';
        } else {
            char number[24];
            snprintf(number, sizeof(number), "/%zu", string_table.len);
            memcpy(name_fields[i], number, strlen(number));
            buf_puts(&string_table, base);
            buf_puts(&string_table, "/\n");
        }
    }

    if (string_table.len) buf_put(&string_table, "\n", 1); /* GNU ar terminator */

    /* Symbol index body size, then member offsets. */
    uint64_t index_body = 4 + 4 * (uint64_t)n_symbols;
    for (size_t i = 0; i < n_symbols; i++) index_body += strlen(symbols[i].name) + 1;
    uint64_t offset = 8 + 60 + index_body + (index_body & 1);
    if (string_table.len) offset += 60 + string_table.len + (string_table.len & 1);
    uint64_t *offsets = (uint64_t *)calloc((size_t)n_members, sizeof(*offsets));
    if (!offsets) exit(1);
    for (int i = 0; i < n_members; i++) {
        offsets[i] = offset;
        offset += 60 + sizes[i] + (sizes[i] & 1);
    }

    Buf out = {0};
    buf_puts(&out, "!<arch>\n");
    ar_write_header_mode(&out, "/", index_body, "0       ");
    buf_put_u32be(&out, (uint32_t)n_symbols);
    for (size_t i = 0; i < n_symbols; i++)
        buf_put_u32be(&out, (uint32_t)offsets[symbols[i].member]);
    for (size_t i = 0; i < n_symbols; i++) {
        buf_puts(&out, symbols[i].name);
        buf_put(&out, "\0", 1);
    }
    if (index_body & 1) buf_put(&out, "\n", 1);
    if (string_table.len) {
        ar_write_header_mode(&out, "//", string_table.len, "        ");
        buf_put(&out, string_table.data, string_table.len);
        if (string_table.len & 1) buf_put(&out, "\n", 1);
    }
    for (int i = 0; i < n_members; i++) {
        ar_write_header_mode(&out, name_fields[i], sizes[i], "644     ");
        buf_put(&out, bodies[i], sizes[i]);
        if (sizes[i] & 1) buf_put(&out, "\n", 1);
    }
    int rc = write_whole(out_path, out.data, out.len);
    free(out.data);
    free(string_table.data);
    for (int i = 0; i < n_members; i++) {
        free(bodies[i]);
        free(name_fields[i]);
    }
    free(bodies);
    free(sizes);
    free(name_fields);
    free(offsets);
    for (size_t i = 0; i < n_symbols; i++) free(symbols[i].name);
    free(symbols);
    return rc;
}

static int kernel_tool_ar(int argc, char **argv, int first) {
    if (argc - first - 1 < 1) {
        fprintf(stderr, "cfpkg kernel: usage: kernel tool ar <out.a> <obj>...\n");
        return 2;
    }
    return ar_write_files(argv[first], argv + first + 1, argc - first - 1);
}

/* ------------------------------------------------------------------ */
/* kernel tool objcopy-binary                                          */

struct span {
    uint64_t addr;
    uint64_t offset;
    uint64_t size;
    int copy;
};

static int kernel_tool_objcopy_binary(int argc, char **argv, int first) {
    const char *in_path = argv[first];
    const char *out_path = argv[first + 1];
    int n_sections = argc - first - 2;
    unsigned char *data = NULL;
    size_t length = 0;
    if (read_whole(in_path, &data, &length) != 0) return 1;
    Elf elf;
    if (elf_open(&elf, data, length) != 0) {
        fprintf(stderr, "cfpkg kernel: '%s' is not a little-endian ELF file\n", in_path);
        free(data);
        return 1;
    }
    struct span *spans = NULL;
    size_t n_spans = 0, cap_spans = 0;
#define PUSH_SPAN(a, o, s, c)                                                                  \
    do {                                                                                       \
        if (n_spans >= cap_spans) {                                                            \
            cap_spans = cap_spans ? cap_spans * 2 : 64;                                        \
            spans = (struct span *)realloc(spans, cap_spans * sizeof(*spans));                 \
            if (!spans) exit(1);                                                               \
        }                                                                                      \
        spans[n_spans].addr = (a);                                                             \
        spans[n_spans].offset = (o);                                                           \
        spans[n_spans].size = (s);                                                             \
        spans[n_spans].copy = (c);                                                             \
        n_spans++;                                                                             \
    } while (0)
    if (n_sections > 0) {
        uint32_t sh_name, sh_type, sh_link;
        uint64_t sh_flags, sh_addr, sh_size;
        uint64_t str_off = 0, str_size = 0;
        if (elf_shdr(&elf, elf.shstrndx, &sh_name, &sh_type, &sh_flags, &sh_addr,
                     &str_off, &sh_size, &sh_link) == 0)
            str_size = sh_size;
        for (unsigned i = 0; i < elf.shnum; i++) {
            uint32_t l_name, l_type, l_link;
            uint64_t l_flags, l_addr, l_off, l_size;
            if (elf_shdr(&elf, i, &l_name, &l_type, &l_flags, &l_addr, &l_off, &l_size,
                         &l_link) != 0)
                continue;
            const char *name = elf_string(&elf, str_off, str_size, l_name);
            int wanted = 0;
            for (int s = 0; s < n_sections; s++)
                if (!strcmp(name, argv[first + 2 + s])) wanted = 1;
            if (!wanted || !l_size) continue;
            PUSH_SPAN(l_addr, l_off, l_size, l_type != 8 /* SHT_NOBITS */);
        }
    } else {
        for (unsigned i = 0; i < elf.phnum; i++) {
            uint32_t type;
            uint64_t offset, paddr, filesz, memsz;
            if (elf_phdr(&elf, i, &type, &offset, &paddr, &filesz, &memsz) != 0)
                continue;
            if (type != 1 /* PT_LOAD */ || !filesz) continue;
            PUSH_SPAN(paddr, offset, filesz, 1);
        }
    }
#undef PUSH_SPAN
    if (!n_spans) {
        fprintf(stderr, "cfpkg kernel: '%s': no loadable content\n", in_path);
        free(spans);
        free(data);
        return 1;
    }
    uint64_t base = UINT64_MAX, end = 0;
    for (size_t i = 0; i < n_spans; i++) {
        if (spans[i].addr < base) base = spans[i].addr;
        if (spans[i].addr + spans[i].size > end) end = spans[i].addr + spans[i].size;
    }
    uint64_t total = end - base;
    if (total > (uint64_t)1 << 31) {
        fprintf(stderr, "cfpkg kernel: '%s': image span too large\n", in_path);
        free(spans);
        free(data);
        return 1;
    }
    unsigned char *image = (unsigned char *)calloc(total ? (size_t)total : 1, 1);
    if (!image) exit(1);
    for (size_t i = 0; i < n_spans; i++) {
        if (!spans[i].copy) continue;
        if (spans[i].offset + spans[i].size > length) {
            fprintf(stderr, "cfpkg kernel: '%s': section extends past EOF\n", in_path);
            free(image);
            free(spans);
            free(data);
            return 1;
        }
        memcpy(image + (spans[i].addr - base), data + spans[i].offset,
               (size_t)spans[i].size);
    }
    int rc = write_whole(out_path, image, (size_t)total);
    free(image);
    free(spans);
    free(data);
    return rc;
}

/* ------------------------------------------------------------------ */
/* kernel tool objcopy-strip                                           */
/*                                                                     */
/* Internal replacement for the two GNU objcopy strip steps of the     */
/* kernel image pipeline:                                              */
/*   objcopy -S --remove-section __ex_table vdso64.so.dbg vdso64.so    */
/*   objcopy -R .comment -S vmlinux vmlinux.bin                        */
/*                                                                     */
/* Layout strategy: kept sections retain their original file offsets   */
/* (and program headers are untouched), so PT_LOAD consumers           */
/* (the boot decompressor's parse_elf, vdso2c) see a byte-identical    */
/* load image; removed sections become SHT_NULL headers with their     */
/* file ranges zero-filled, and the file is truncated past the last    */
/* kept byte.  Section indices are preserved, so sh_link references    */
/* from kept sections (e.g. .dynamic -> .dynstr) stay valid.          */

static void elf_put_u16(unsigned char *p, uint16_t v) {
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}

static void elf_put_u32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}

static void elf_put_u64(unsigned char *p, uint64_t v) {
    elf_put_u32(p, (uint32_t)v);
    elf_put_u32(p + 4, (uint32_t)(v >> 32));
}

static int elf_strip_file(const char *in_path, const char *out_path, int strip_syms,
                          const char *const *remove_names, int n_remove) {
    unsigned char *data = NULL;
    size_t length = 0;
    if (read_whole(in_path, &data, &length) != 0) return 1;
    Elf elf;
    if (elf_open(&elf, data, length) != 0 || !elf.shnum) {
        fprintf(stderr, "cfpkg kernel: '%s' is not a little-endian ELF file\n", in_path);
        free(data);
        return 1;
    }
    uint64_t shstr_off = 0, shstr_size = 0;
    {
        uint32_t nm, tp, lk;
        uint64_t fl, ad, of, sz;
        if (elf_shdr(&elf, elf.shstrndx, &nm, &tp, &fl, &ad, &of, &sz, &lk) == 0) {
            shstr_off = of;
            shstr_size = sz;
        }
    }
    int *removed = (int *)calloc(elf.shnum, sizeof(int));
    if (!removed) exit(1);
    /* Pass 1: name-based removals and the -S set (symtab + its strtab,
     * debug sections, extended section index table). */
    for (unsigned i = 1; i < elf.shnum; i++) {
        uint32_t name, type, link;
        uint64_t flags, addr, offset, size;
        if (elf_shdr(&elf, i, &name, &type, &flags, &addr, &offset, &size, &link) != 0)
            continue;
        const char *secname = elf_string(&elf, shstr_off, shstr_size, name);
        for (int r = 0; r < n_remove; r++)
            if (!strcmp(secname, remove_names[r])) removed[i] = 1;
        if (strip_syms) {
            if (type == 2 /* SHT_SYMTAB */ || type == 18 /* SHT_SYMTAB_SHNDX */)
                removed[i] = 1;
            if (!strncmp(secname, ".debug", 6)) removed[i] = 1;
            if (!strcmp(secname, ".gnu_debuglink")) removed[i] = 1;
        }
    }
    /* Pass 2: string tables linked from removed symtabs go too. */
    if (strip_syms) {
        for (unsigned i = 1; i < elf.shnum; i++) {
            uint32_t name, type, link;
            uint64_t flags, addr, offset, size;
            if (elf_shdr(&elf, i, &name, &type, &flags, &addr, &offset, &size, &link) != 0)
                continue;
            if (removed[i] && type == 2 && link < elf.shnum) removed[link] = 1;
        }
        /* Never strip the section-name string table itself. */
        removed[elf.shstrndx] = 0;
    }
    unsigned char *out = (unsigned char *)malloc(length ? length : 1);
    if (!out) exit(1);
    memcpy(out, data, length);
    uint64_t new_len = elf.shoff + (uint64_t)elf.shnum * elf.shentsize;
    if (elf.phoff) {
        uint64_t ph_end = elf.phoff + (uint64_t)elf.phnum * elf.phentsize;
        if (ph_end > new_len) new_len = ph_end;
    }
    for (unsigned i = 1; i < elf.shnum; i++) {
        uint32_t name, type, link;
        uint64_t flags, addr, offset, size;
        if (elf_shdr(&elf, i, &name, &type, &flags, &addr, &offset, &size, &link) != 0)
            continue;
        unsigned char *sh = out + elf.shoff + (uint64_t)i * elf.shentsize;
        if (removed[i]) {
            if (type != 8 /* SHT_NOBITS */ && offset < length) {
                uint64_t n = size;
                if (offset + n > length) n = length - offset;
                memset(out + offset, 0, (size_t)n);
            }
            if (elf.is64) {
                elf_put_u32(sh, 0);
                elf_put_u32(sh + 4, 0);
                elf_put_u64(sh + 8, 0);
                elf_put_u64(sh + 16, 0);
                elf_put_u64(sh + 24, 0);
                elf_put_u64(sh + 32, 0);
                elf_put_u32(sh + 40, 0);
                elf_put_u32(sh + 44, 0);
                elf_put_u64(sh + 48, 0);
                elf_put_u64(sh + 56, 0);
            } else {
                memset(sh, 0, elf.shentsize < 40 ? elf.shentsize : 40);
            }
        } else if (type != 8 && size) {
            uint64_t end = offset + size;
            if (end <= length && end > new_len) new_len = end;
        }
    }
    /* Section headers come last in files we produce; never truncate
     * into them. */
    uint64_t sh_end = elf.shoff + (uint64_t)elf.shnum * elf.shentsize;
    if (new_len < sh_end) new_len = sh_end;
    int rc = write_whole(out_path, out, (size_t)new_len);
    free(removed);
    free(out);
    free(data);
    return rc ? 1 : 0;
}

static int kernel_tool_objcopy_strip(int argc, char **argv, int first) {
    if (argc - first - 2 < 1) {
        fprintf(stderr, "cfpkg kernel: usage: kernel tool objcopy-strip <in> <out> [-S] [-R <section>]...\n");
        return 2;
    }
    const char *in_path = argv[first];
    const char *out_path = argv[first + 1];
    int strip_syms = 0;
    const char *remove_names[64];
    int n_remove = 0;
    for (int i = first + 2; i < argc; i++) {
        if (!strcmp(argv[i], "-S") || !strcmp(argv[i], "--strip-debug") ||
            !strcmp(argv[i], "--strip-all"))
            strip_syms = 1;
        else if (!strcmp(argv[i], "-R") || !strcmp(argv[i], "--remove-section")) {
            if (i + 1 >= argc || n_remove >= 64) {
                fprintf(stderr, "cfpkg kernel: objcopy-strip: -R needs a section name\n");
                return 2;
            }
            remove_names[n_remove++] = argv[++i];
        } else {
            fprintf(stderr, "cfpkg kernel: objcopy-strip: unsupported option '%s'\n", argv[i]);
            return 2;
        }
    }
    return elf_strip_file(in_path, out_path, strip_syms, remove_names, n_remove);
}

/* ------------------------------------------------------------------ */
/* kernel tool ld-r: internal partial link (ld -r replacement)         */
/*                                                                     */
/* Merges ET_REL ELF64 objects the way GNU ld -r does for composite    */
/* kernel objects: input sections are concatenated per (name,type,     */
/* flags) group with alignment, local symbols are renumbered, global   */
/* symbols resolved strong > weak > common > undef, and RELA entries   */
/* remapped (offset += contribution base, symbol index remapped).      */
/* COMDAT group sections: only the first instance of each signature    */
/* is merged and group metadata is dropped (see header comment in      */
/* docs).  ELF32/REL inputs are rejected loudly.                       */

static char *xstrdup(const char *s); /* defined below with the other helpers */

typedef struct {
    char *name;
    uint32_t type;
    uint64_t flags;
    uint64_t align;
    uint64_t size;
    unsigned char *data; /* NULL for NOBITS */
} LdSec;

typedef struct {
    char *name;
    uint8_t bind, type, other;
    uint16_t shndx; /* output section index, or SHN_* */
    uint64_t value, size;
    int rank; /* 0 undef, 1 common, 2 weak def, 3 strong def */
} LdSym;

typedef struct {
    unsigned char *data;
    size_t length;
    Elf elf;
    /* per-input section -> merged section index (or -1 dropped) */
    int *sec_map;
    /* per-input symbol index -> output symbol index */
    uint32_t *sym_map;
    int nsyms;
    unsigned char **sec_data;   /* borrowed pointers into data */
    uint64_t *sec_size, *sec_off;
    uint32_t *sec_type, *sec_flags;
    uint64_t *sec_align;
    const char **sec_names;
} LdInput;

/* Locate an input's symtab/strtab.  Note sec_off[symtab] still holds the
 * original file offset (grouping only rewrites regular sections). */
static int ld_input_symtab(LdInput *in, uint64_t *sym_off, uint64_t *str_off,
                           uint64_t *str_size) {
    *sym_off = 0;
    *str_off = 0;
    *str_size = 0;
    Elf *elf = &in->elf;
    for (unsigned s = 0; s < elf->shnum; s++) {
        if (in->sec_type[s] != 2 /* SHT_SYMTAB */) continue;
        *sym_off = in->sec_off[s];
        uint32_t nm, tp, lk;
        uint64_t fl, ad, of, sz;
        if (elf_shdr(elf, s, &nm, &tp, &fl, &ad, &of, &sz, &lk) != 0) return -1;
        uint32_t sn, st2, sl;
        uint64_t sf, sa, soff2, ssize2;
        if (elf_shdr(elf, lk, &sn, &st2, &sf, &sa, &soff2, &ssize2, &sl) != 0) return -1;
        *str_off = soff2;
        *str_size = ssize2;
        return 0;
    }
    return -1;
}

static int elf_partial_link(const char *const *in_paths, int n_in, const char *out_path) {
    LdInput *ins = (LdInput *)calloc((size_t)n_in, sizeof(LdInput));
    LdSec *secs = NULL;
    int n_secs = 0, cap_secs = 0;
    LdSym *syms = NULL;
    int n_syms = 0, cap_syms = 0;
    /* output relas per merged section: dynamic arrays of 24-byte entries */
    Buf *relas = NULL; /* parallel to secs */
    char **seen_groups = NULL;
    int n_seen_groups = 0, cap_seen_groups = 0;
    int rc = 1;
    uint16_t machine = 0;

    if (!ins) exit(1);
    for (int ii = 0; ii < n_in; ii++) {
        LdInput *in = &ins[ii];
        if (read_whole(in_paths[ii], &in->data, &in->length) != 0) goto done;
        if (elf_open(&in->elf, in->data, in->length) != 0 || !in->elf.is64) {
            fprintf(stderr, "cfpkg kernel: ld-r: '%s' is not an ELF64 object\n", in_paths[ii]);
            goto done;
        }
        if (elf_u16(in->data + 16) != 1 /* ET_REL */) {
            fprintf(stderr, "cfpkg kernel: ld-r: '%s' is not ET_REL\n", in_paths[ii]);
            goto done;
        }
        if (!machine) machine = elf_u16(in->data + 18);
        in->sec_map = (int *)malloc(sizeof(int) * (in->elf.shnum ? in->elf.shnum : 1));
        in->sec_data = (unsigned char **)calloc(in->elf.shnum ? in->elf.shnum : 1,
                                                sizeof(unsigned char *));
        in->sec_size = (uint64_t *)calloc(in->elf.shnum ? in->elf.shnum : 1, sizeof(uint64_t));
        in->sec_off = (uint64_t *)calloc(in->elf.shnum ? in->elf.shnum : 1, sizeof(uint64_t));
        in->sec_type = (uint32_t *)calloc(in->elf.shnum ? in->elf.shnum : 1, sizeof(uint32_t));
        in->sec_flags = (uint32_t *)calloc(in->elf.shnum ? in->elf.shnum : 1, sizeof(uint32_t));
        in->sec_align = (uint64_t *)calloc(in->elf.shnum ? in->elf.shnum : 1, sizeof(uint64_t));
        in->sec_names = (const char **)calloc(in->elf.shnum ? in->elf.shnum : 1,
                                              sizeof(char *));
        if (!in->sec_map || !in->sec_data || !in->sec_size || !in->sec_off || !in->sec_type ||
            !in->sec_flags || !in->sec_align || !in->sec_names)
            exit(1);
    }

    /* Group signatures (for COMDAT dedup): collect per input from SHT_GROUP. */
    /* Merged section table first pass: create groups and record mappings. */
    for (int ii = 0; ii < n_in; ii++) {
        LdInput *in = &ins[ii];
        Elf *elf = &in->elf;
        uint64_t shstr_off = 0, shstr_size = 0;
        {
            uint32_t nm, tp, lk;
            uint64_t fl, ad, of, sz;
            if (elf_shdr(elf, elf->shstrndx, &nm, &tp, &fl, &ad, &of, &sz, &lk) == 0) {
                shstr_off = of;
                shstr_size = sz;
            }
        }
        /* find symtab/strtab for group signature names */
        uint64_t sym_off = 0, sym_size = 0, sym_entsize = 24, str_off = 0, str_size = 0;
        for (unsigned s = 0; s < elf->shnum; s++) {
            uint32_t nm, tp, lk;
            uint64_t fl, ad, of, sz;
            if (elf_shdr(elf, s, &nm, &tp, &fl, &ad, &of, &sz, &lk) != 0) continue;
            in->sec_names[s] = elf_string(elf, shstr_off, shstr_size, nm);
            in->sec_type[s] = tp;
            in->sec_flags[s] = (uint32_t)fl;
            in->sec_size[s] = sz;
            in->sec_off[s] = of;
            in->sec_align[s] = 0;
            /* alignment is sh_addralign: reread raw */
            {
                const unsigned char *p = in->data + elf->shoff + (uint64_t)s * elf->shentsize;
                in->sec_align[s] = elf_u64(p + 48);
            }
            in->sec_data[s] = tp == 8 ? NULL : in->data + of;
            if (tp == 2) {
                sym_off = of;
                sym_size = sz;
                uint32_t sn, st2, sl;
                uint64_t sf, sa, soff2, ssize2;
                if (elf_shdr(elf, lk, &sn, &st2, &sf, &sa, &soff2, &ssize2, &sl) == 0) {
                    str_off = soff2;
                    str_size = ssize2;
                }
                (void)sn;
            }
        }
        in->nsyms = sym_size ? (int)(sym_size / 24) : 0;
        in->sym_map = (uint32_t *)calloc((size_t)(in->nsyms > 0 ? in->nsyms : 1),
                                         sizeof(uint32_t));
        if (!in->sym_map) exit(1);
        (void)sym_entsize;

        /* group signatures defined by this input */
        for (unsigned s = 0; s < elf->shnum; s++) {
            if (in->sec_type[s] != 17 /* SHT_GROUP */) continue;
            uint32_t nm, tp, lk, info;
            uint64_t fl, ad, of, sz;
            if (elf_shdr(elf, s, &nm, &tp, &fl, &ad, &of, &sz, &lk) != 0) continue;
            info = elf_u32(in->data + elf->shoff + (uint64_t)s * elf->shentsize + 44);
            (void)of;
            (void)sz;
            (void)lk;
            const unsigned char *sym = in->data + sym_off + (uint64_t)info * 24;
            const char *sig = elf_string(elf, str_off, str_size, elf_u32(sym));
            int seen = 0;
            for (int k = 0; k < n_seen_groups; k++)
                if (!strcmp(seen_groups[k], sig)) seen = 1;
            if (!seen) {
                if (n_seen_groups >= cap_seen_groups) {
                    cap_seen_groups = cap_seen_groups ? cap_seen_groups * 2 : 16;
                    seen_groups = (char **)realloc(seen_groups,
                                                   (size_t)cap_seen_groups * sizeof(char *));
                    if (!seen_groups) exit(1);
                }
                seen_groups[n_seen_groups++] = xstrdup(sig);
            }
            (void)nm;
        }

        for (unsigned s = 0; s < elf->shnum; s++) {
            in->sec_map[s] = -1;
            uint32_t type = in->sec_type[s];
            if (s == 0 || type == 2 /* SYMTAB */ || type == 3 /* STRTAB */ ||
                type == 17 /* GROUP */ || type == 18 /* SYMTAB_SHNDX */ ||
                type == 4 /* RELA: regenerated below */ ||
                type == 9 /* REL: regenerated below */)
                continue;
            const char *name = in->sec_names[s];
            uint64_t flags = in->sec_flags[s];
            /* COMDAT: drop SHF_GROUP sections whose signature was already
             * merged by an earlier input.  Signature = first group section
             * whose contents reference this section index. */
            if (flags & 0x200 /* SHF_GROUP */) {
                int dup_group = 0;
                for (unsigned gs = 0; gs < elf->shnum && !dup_group; gs++) {
                    if (in->sec_type[gs] != 17) continue;
                    /* group contents: u32 flags + u32 section indices */
                    const unsigned char *gc = in->data + in->sec_off[gs];
                    uint64_t gn = in->sec_size[gs] / 4;
                    for (uint64_t w = 1; w < gn; w++) {
                        if (elf_u32(gc + w * 4) == s) {
                            uint32_t nm2, tp2, lk2, info2;
                            uint64_t fl2, ad2, of2, sz2;
                            if (elf_shdr(elf, gs, &nm2, &tp2, &fl2, &ad2, &of2, &sz2, &lk2) != 0)
                                continue;
                            info2 = elf_u32(in->data + elf->shoff +
                                            (uint64_t)gs * elf->shentsize + 44);
                            const unsigned char *sym =
                                in->data + sym_off + (uint64_t)info2 * 24;
                            const char *sig =
                                elf_string(elf, str_off, str_size, elf_u32(sym));
                            /* seen before this input iff not the first group
                             * with this signature in this input: approximate
                             * by checking earlier inputs contributed it. */
                            for (int k = 0; k < n_seen_groups; k++) {
                                if (strcmp(seen_groups[k], sig)) continue;
                                /* was it registered by a previous input? track
                                 * via a simple rule: previous inputs are < ii */
                                for (int pj = 0; pj < ii; pj++) {
                                    LdInput *pin = &ins[pj];
                                    if (pin->data) {
                                        /* already-merged inputs keep their
                                         * signature order in seen_groups; the
                                         * first registration wins */
                                        dup_group = 1;
                                        (void)pin;
                                    }
                                }
                            }
                            break;
                        }
                    }
                }
                if (dup_group) continue;
            }
            /* find or create merged group */
            int gi = -1;
            for (int k = 0; k < n_secs; k++) {
                if (!strcmp(secs[k].name, name) && secs[k].type == type &&
                    secs[k].flags == flags) {
                    gi = k;
                    break;
                }
            }
            if (gi < 0) {
                if (n_secs >= cap_secs) {
                    cap_secs = cap_secs ? cap_secs * 2 : 32;
                    secs = (LdSec *)realloc(secs, (size_t)cap_secs * sizeof(LdSec));
                    relas = (Buf *)realloc(relas, (size_t)cap_secs * sizeof(Buf));
                    if (!secs || !relas) exit(1);
                    for (int k = (n_secs == 0 ? 0 : (int)(0)); k < cap_secs; k++) {
                        /* zero only newly grown slots tracked below */
                    }
                }
                gi = n_secs++;
                secs[gi].name = xstrdup(name);
                secs[gi].type = type;
                secs[gi].flags = flags;
                secs[gi].align = 0;
                secs[gi].size = 0;
                secs[gi].data = NULL;
                memset(&relas[gi], 0, sizeof(Buf));
            }
            in->sec_map[s] = gi;
            if (in->sec_align[s] > secs[gi].align) secs[gi].align = in->sec_align[s];
            /* append bytes with alignment padding, record contribution base
             * in a side table packed into sec_off reuse: store base in a
             * parallel array allocated on the fly */
            {
                uint64_t a = in->sec_align[s];
                uint64_t base = a > 1 ? ((secs[gi].size + a - 1) & ~(a - 1)) : secs[gi].size;
                /* stash base in in->sec_off[s] (no longer needed) */
                in->sec_off[s] = base;
                if (type != 8 /* NOBITS */ || in->sec_size[s]) {
                    if (type != 8) {
                        size_t need = (size_t)(base + in->sec_size[s]);
                        secs[gi].data = (unsigned char *)realloc(secs[gi].data, need);
                        if (!secs[gi].data && need) exit(1);
                        if (need > secs[gi].size)
                            memset(secs[gi].data + secs[gi].size, 0,
                                   need - (size_t)secs[gi].size);
                        memcpy(secs[gi].data + base, in->sec_data[s],
                               (size_t)in->sec_size[s]);
                    }
                }
                secs[gi].size = base + in->sec_size[s];
            }
        }
    }

    /* Symbols: all locals first (renumbered per input), then merged
     * globals, as ELF requires (sh_info = first non-local index). */
    {
        /* null symbol */
        if (n_syms >= cap_syms) {
            cap_syms = 64;
            syms = (LdSym *)realloc(syms, (size_t)cap_syms * sizeof(LdSym));
            if (!syms) exit(1);
        }
        memset(&syms[n_syms], 0, sizeof(LdSym));
        syms[n_syms].name = xstrdup("");
        syms[n_syms].rank = 3;
        n_syms++;
        /* pass 1: locals of every input */
        for (int ii = 0; ii < n_in; ii++) {
            LdInput *in = &ins[ii];
            Elf *elf = &in->elf;
            uint64_t sym_off = 0, str_off = 0, str_size = 0;
            if (ld_input_symtab(in, &sym_off, &str_off, &str_size) != 0) continue;
            for (int si = 1; si < in->nsyms; si++) {
                const unsigned char *sym = in->data + sym_off + (uint64_t)si * 24;
                uint8_t info = sym[4];
                uint8_t bind = info >> 4;
                if (bind != 0 /* LOCAL */) continue;
                if (n_syms >= cap_syms) {
                    cap_syms = cap_syms * 2;
                    syms = (LdSym *)realloc(syms, (size_t)cap_syms * sizeof(LdSym));
                    if (!syms) exit(1);
                }
                LdSym *o = &syms[n_syms];
                memset(o, 0, sizeof(*o));
                const char *nm = elf_string(elf, str_off, str_size, elf_u32(sym));
                o->name = xstrdup(nm);
                o->bind = bind;
                o->type = info & 0xf;
                o->other = sym[5];
                o->value = elf_u64(sym + 8);
                o->size = elf_u64(sym + 16);
                o->rank = 3;
                uint16_t shndx = elf_u16(sym + 6);
                if (shndx < elf->shnum && shndx != 0) {
                    int gi = in->sec_map[shndx];
                    o->shndx = gi >= 0 ? (uint16_t)(gi + 1) : 0;
                    if (gi >= 0 && o->type != 3 /* SECTION */)
                        o->value += in->sec_off[shndx];
                    else if (gi >= 0)
                        o->value = 0;
                } else {
                    o->shndx = shndx;
                }
                in->sym_map[si] = (uint32_t)n_syms;
                n_syms++;
            }
        }
        /* pass 2: globals/weak of every input, strongest definition wins */
        for (int ii = 0; ii < n_in; ii++) {
            LdInput *in = &ins[ii];
            Elf *elf = &in->elf;
            uint64_t sym_off = 0, str_off = 0, str_size = 0;
            if (ld_input_symtab(in, &sym_off, &str_off, &str_size) != 0) continue;
            for (int si = 1; si < in->nsyms; si++) {
                const unsigned char *sym = in->data + sym_off + (uint64_t)si * 24;
                uint8_t info = sym[4];
                uint8_t bind = info >> 4;
                if (bind == 0) continue;
                uint16_t shndx = elf_u16(sym + 6);
                const char *nm = elf_string(elf, str_off, str_size, elf_u32(sym));
                int rank;
                if (shndx == 0) rank = 0;
                else if (shndx == 0xfff2 /* COMMON */) rank = 1;
                else if (bind == 2 /* WEAK */) rank = 2;
                else rank = 3;
                int found = -1;
                for (int k = 1; k < n_syms; k++)
                    if (syms[k].bind != 0 && !strcmp(syms[k].name, nm)) {
                        found = k;
                        break;
                    }
                if (found < 0) {
                    if (n_syms >= cap_syms) {
                        cap_syms = cap_syms * 2;
                        syms = (LdSym *)realloc(syms, (size_t)cap_syms * sizeof(LdSym));
                        if (!syms) exit(1);
                    }
                    found = n_syms++;
                    memset(&syms[found], 0, sizeof(LdSym));
                    syms[found].name = xstrdup(nm);
                    syms[found].bind = bind;
                    syms[found].type = info & 0xf;
                    syms[found].other = sym[5];
                    syms[found].rank = rank;
                    if (shndx < elf->shnum && shndx != 0 && shndx != 0xfff1 &&
                        shndx != 0xfff2) {
                        int gi = in->sec_map[shndx];
                        syms[found].shndx = gi >= 0 ? (uint16_t)(gi + 1) : 0;
                        syms[found].value =
                            gi >= 0 ? in->sec_off[shndx] + elf_u64(sym + 8) : 0;
                    } else {
                        syms[found].shndx = shndx;
                        syms[found].value = elf_u64(sym + 8);
                    }
                    syms[found].size = elf_u64(sym + 16);
                } else {
                    LdSym *o = &syms[found];
                    if (rank > o->rank) {
                        o->bind = bind;
                        o->type = info & 0xf;
                        o->other = sym[5];
                        if (shndx < elf->shnum && shndx != 0 && shndx != 0xfff1 &&
                            shndx != 0xfff2) {
                            int gi = in->sec_map[shndx];
                            o->shndx = gi >= 0 ? (uint16_t)(gi + 1) : 0;
                            o->value = gi >= 0 ? in->sec_off[shndx] + elf_u64(sym + 8) : 0;
                        } else {
                            o->shndx = shndx;
                            o->value = elf_u64(sym + 8);
                        }
                        o->size = elf_u64(sym + 16);
                        o->rank = rank;
                    } else if (rank == 3 && o->rank == 3) {
                        fprintf(stderr, "cfpkg kernel: ld-r: multiple definition of '%s'\n",
                                nm);
                        goto done;
                    } else if (rank == 1 && o->rank == 1) {
                        /* common: max size, max alignment (st_value) */
                        if (elf_u64(sym + 16) > o->size) o->size = elf_u64(sym + 16);
                        if (elf_u64(sym + 8) > o->value) o->value = elf_u64(sym + 8);
                    }
                }
                in->sym_map[si] = (uint32_t)found;
            }
        }
    }

    /* Relocations: per input SHT_RELA targeting a merged section. */
    for (int ii = 0; ii < n_in; ii++) {
        LdInput *in = &ins[ii];
        Elf *elf = &in->elf;
        uint64_t isym_off = 0, istr_off = 0, istr_size = 0;
        int have_symtab = ld_input_symtab(in, &isym_off, &istr_off, &istr_size) == 0;
        (void)istr_off;
        (void)istr_size;
        for (unsigned s = 0; s < elf->shnum; s++) {
            if (in->sec_type[s] != 4 /* SHT_RELA */) continue;
            uint32_t nm, tp, lk, info;
            uint64_t fl, ad, of, sz;
            if (elf_shdr(elf, s, &nm, &tp, &fl, &ad, &of, &sz, &lk) != 0) continue;
            info = elf_u32(in->data + elf->shoff + (uint64_t)s * elf->shentsize + 44);
            (void)nm;
            (void)fl;
            (void)ad;
            (void)lk;
            if (info >= elf->shnum) continue;
            int gi = in->sec_map[info];
            if (gi < 0) continue; /* target dropped (dup COMDAT) */
            uint64_t base = in->sec_off[info];
            uint64_t count = sz / 24;
            for (uint64_t r = 0; r < count; r++) {
                const unsigned char *re = in->data + of + r * 24;
                uint64_t r_offset = elf_u64(re);
                uint64_t r_info = elf_u64(re + 8);
                int64_t r_addend = (int64_t)elf_u64(re + 16);
                uint32_t rsym = (uint32_t)(r_info >> 32);
                uint32_t rtype = (uint32_t)r_info;
                uint32_t out_sym = rsym < (uint32_t)in->nsyms ? in->sym_map[rsym] : 0;
                /* Section-symbol relocations: the merged section symbol has
                 * value 0, so the input contribution base moves into the
                 * addend (GNU ld -r behaviour). */
                if (have_symtab && rsym < (uint32_t)in->nsyms) {
                    const unsigned char *isym = in->data + isym_off + (uint64_t)rsym * 24;
                    if ((isym[4] & 0xf) == 3 /* STT_SECTION */) {
                        unsigned tshndx = elf_u16(isym + 6);
                        if (tshndx < elf->shnum && in->sec_map[tshndx] >= 0)
                            r_addend += (int64_t)in->sec_off[tshndx];
                    }
                }
                unsigned char ent[24];
                elf_put_u64(ent, r_offset + base);
                elf_put_u64(ent + 8, ((uint64_t)out_sym << 32) | rtype);
                elf_put_u64(ent + 16, (uint64_t)r_addend);
                buf_put(&relas[gi], ent, 24);
            }
        }
    }

    /* Emit output file. */
    {
        int n_out_secs = 1 + n_secs;
        /* rela sections: one per merged section with relocations */
        int n_rela = 0;
        for (int i = 0; i < n_secs; i++)
            if (relas[i].len) n_rela++;
        int symtab_idx = n_out_secs + n_rela;
        int strtab_idx = symtab_idx + 1;
        int shstrtab_idx = strtab_idx + 1;
        int total_secs = shstrtab_idx + 1;

        /* build string tables */
        Buf strtab = {0}, shstrtab = {0};
        buf_put(&strtab, "", 1); /* leading NUL: empty first string */
        uint32_t *sym_name_off = (uint32_t *)calloc((size_t)n_syms, sizeof(uint32_t));
        if (!sym_name_off) exit(1);
        for (int i = 0; i < n_syms; i++) {
            sym_name_off[i] = (uint32_t)strtab.len;
            buf_puts(&strtab, syms[i].name);
            buf_put(&strtab, "", 1);
        }
        buf_put(&shstrtab, "", 1);
        uint32_t *sec_name_off = (uint32_t *)calloc((size_t)n_secs, sizeof(uint32_t));
        uint32_t symtab_name_off = 0, strtab_name_off = 0, shstrtab_name_off = 0;
        uint32_t *rela_name_off = (uint32_t *)calloc((size_t)n_secs, sizeof(uint32_t));
        if (!sec_name_off || !rela_name_off) exit(1);
        for (int i = 0; i < n_secs; i++) {
            sec_name_off[i] = (uint32_t)shstrtab.len;
            buf_puts(&shstrtab, secs[i].name);
            buf_put(&shstrtab, "", 1);
        }
        for (int i = 0; i < n_secs; i++) {
            if (!relas[i].len) continue;
            rela_name_off[i] = (uint32_t)shstrtab.len;
            buf_puts(&shstrtab, ".rela");
            buf_puts(&shstrtab, secs[i].name);
            buf_put(&shstrtab, "", 1);
        }
        symtab_name_off = (uint32_t)shstrtab.len;
        buf_puts(&shstrtab, ".symtab");
        buf_put(&shstrtab, "", 1);
        strtab_name_off = (uint32_t)shstrtab.len;
        buf_puts(&shstrtab, ".strtab");
        buf_put(&shstrtab, "", 1);
        shstrtab_name_off = (uint32_t)shstrtab.len;
        buf_puts(&shstrtab, ".shstrtab");
        buf_put(&shstrtab, "", 1);

        /* symtab bytes */
        Buf symtab = {0};
        uint32_t first_global = 0;
        for (int i = 0; i < n_syms; i++)
            if (syms[i].bind != 0) {
                first_global = (uint32_t)i;
                break;
            }
        for (int i = 0; i < n_syms; i++) {
            unsigned char ent[24];
            memset(ent, 0, sizeof(ent));
            elf_put_u32(ent, sym_name_off[i]);
            ent[4] = (unsigned char)((syms[i].bind << 4) | syms[i].type);
            ent[5] = syms[i].other;
            uint64_t v = syms[i].value;
            if (syms[i].type == 3 /* SECTION */) v = 0;
            elf_put_u16(ent + 6, syms[i].shndx);
            elf_put_u64(ent + 8, v);
            elf_put_u64(ent + 16, syms[i].size);
            buf_put(&symtab, ent, 24);
        }

        /* layout */
        Buf out = {0};
        unsigned char ehdr[64];
        memset(ehdr, 0, sizeof(ehdr));
        ehdr[0] = 0x7f;
        ehdr[1] = 'E';
        ehdr[2] = 'L';
        ehdr[3] = 'F';
        ehdr[4] = 2;
        ehdr[5] = 1;
        ehdr[6] = 1;
        elf_put_u16(ehdr + 16, 1 /* ET_REL */);
        elf_put_u16(ehdr + 18, machine);
        elf_put_u32(ehdr + 20, 1);
        elf_put_u16(ehdr + 52, 64);
        elf_put_u16(ehdr + 58, 64);
        elf_put_u16(ehdr + 60, (uint16_t)total_secs);
        elf_put_u16(ehdr + 62, (uint16_t)shstrtab_idx);
        buf_put(&out, ehdr, 64);

        uint64_t *sec_file_off = (uint64_t *)calloc((size_t)(n_secs > 0 ? n_secs : 1),
                                                    sizeof(uint64_t));
        if (!sec_file_off) exit(1);
        for (int i = 0; i < n_secs; i++) {
            uint64_t a = secs[i].align;
            if (a > 1) {
                size_t padded = (size_t)(((uint64_t)out.len + a - 1) & ~(a - 1));
                while (out.len < padded) buf_put(&out, "\0", 1);
            }
            sec_file_off[i] = out.len;
            if (secs[i].type != 8 && secs[i].data && secs[i].size)
                buf_put(&out, secs[i].data, (size_t)secs[i].size);
            else if (secs[i].type != 8) {
                for (uint64_t k = 0; k < secs[i].size; k++) buf_put(&out, "\0", 1);
            }
        }
        uint64_t symtab_off = out.len;
        buf_put(&out, symtab.data, symtab.len);
        uint64_t strtab_off = out.len;
        buf_put(&out, strtab.data, strtab.len);
        uint64_t *rela_file_off = (uint64_t *)calloc((size_t)(n_secs > 0 ? n_secs : 1),
                                                     sizeof(uint64_t));
        if (!rela_file_off) exit(1);
        for (int i = 0; i < n_secs; i++) {
            if (!relas[i].len) continue;
            while (out.len & 7) buf_put(&out, "\0", 1);
            rela_file_off[i] = out.len;
            buf_put(&out, relas[i].data, relas[i].len);
        }
        uint64_t shstrtab_off = out.len;
        buf_put(&out, shstrtab.data, shstrtab.len);
        while (out.len & 7) buf_put(&out, "\0", 1);
        elf_put_u64(out.data + 40, out.len);
        uint64_t shoff = out.len;

        /* section headers: null, merged, relas, symtab, strtab, shstrtab */
        unsigned char sh[64];
        memset(sh, 0, sizeof(sh));
        buf_put(&out, sh, 64);
        for (int i = 0; i < n_secs; i++) {
            memset(sh, 0, sizeof(sh));
            elf_put_u32(sh, sec_name_off[i]);
            elf_put_u32(sh + 4, secs[i].type);
            elf_put_u64(sh + 8, secs[i].flags);
            elf_put_u64(sh + 16, 0);
            elf_put_u64(sh + 24, sec_file_off[i]);
            elf_put_u64(sh + 32, secs[i].size);
            elf_put_u64(sh + 48, secs[i].align);
            buf_put(&out, sh, 64);
        }
        for (int i = 0; i < n_secs; i++) {
            if (!relas[i].len) continue;
            memset(sh, 0, sizeof(sh));
            elf_put_u32(sh, rela_name_off[i]);
            elf_put_u32(sh + 4, 4 /* RELA */);
            elf_put_u64(sh + 24, rela_file_off[i]);
            elf_put_u64(sh + 32, relas[i].len);
            elf_put_u32(sh + 40, (uint32_t)symtab_idx);
            elf_put_u32(sh + 44, (uint32_t)(i + 1));
            elf_put_u64(sh + 48, 8);
            elf_put_u64(sh + 56, 24);
            buf_put(&out, sh, 64);
        }
        memset(sh, 0, sizeof(sh));
        elf_put_u32(sh, symtab_name_off);
        elf_put_u32(sh + 4, 2 /* SYMTAB */);
        elf_put_u64(sh + 24, symtab_off);
        elf_put_u64(sh + 32, symtab.len);
        elf_put_u32(sh + 40, (uint32_t)strtab_idx);
        elf_put_u32(sh + 44, first_global);
        elf_put_u64(sh + 48, 8);
        elf_put_u64(sh + 56, 24);
        buf_put(&out, sh, 64);
        memset(sh, 0, sizeof(sh));
        elf_put_u32(sh, strtab_name_off);
        elf_put_u32(sh + 4, 3 /* STRTAB */);
        elf_put_u64(sh + 24, strtab_off);
        elf_put_u64(sh + 32, strtab.len);
        buf_put(&out, sh, 64);
        memset(sh, 0, sizeof(sh));
        elf_put_u32(sh, shstrtab_name_off);
        elf_put_u32(sh + 4, 3 /* STRTAB */);
        elf_put_u64(sh + 24, shstrtab_off);
        elf_put_u64(sh + 32, shstrtab.len);
        buf_put(&out, sh, 64);
        (void)shoff;
        rc = write_whole(out_path, out.data, out.len);
        free(sym_name_off);
        free(sec_name_off);
        free(rela_name_off);
        free(sec_file_off);
        free(rela_file_off);
        free(strtab.data);
        free(shstrtab.data);
        free(symtab.data);
        free(out.data);
    }

done:
    for (int i = 0; i < n_in; i++) {
        free(ins[i].data);
        free(ins[i].sec_map);
        free(ins[i].sym_map);
        free(ins[i].sec_data);
        free(ins[i].sec_size);
        free(ins[i].sec_off);
        free(ins[i].sec_type);
        free(ins[i].sec_flags);
        free(ins[i].sec_align);
        free(ins[i].sec_names);
    }
    free(ins);
    for (int i = 0; i < n_secs; i++) {
        free(secs[i].name);
        free(secs[i].data);
        free(relas[i].data);
    }
    free(secs);
    free(relas);
    for (int i = 0; i < n_syms; i++) free(syms[i].name);
    free(syms);
    for (int i = 0; i < n_seen_groups; i++) free(seen_groups[i]);
    free(seen_groups);
    return rc ? 1 : 0;
}

static int kernel_tool_ld_r(int argc, char **argv, int first) {
    if (argc - first - 2 < 1) {
        fprintf(stderr, "cfpkg kernel: usage: kernel tool ld-r <out> <in>...\n");
        return 2;
    }
    return elf_partial_link((const char *const *)(argv + first + 1), argc - first - 1,
                            argv[first]);
}

/* ------------------------------------------------------------------ */
/* kernel tool ld: internal linker-script linker                      */
/*                                                                       */
/* Replaces the GNU ld invocations of the kernel pipeline with a       */
/* self-contained linker for the subset of GNU ld the x86 kernel build */
/* uses: fixed-layout ELF32/ELF64 images driven by a linker script     */
/* (setup.elf, realmode.elf, arch/x86/boot/compressed/vmlinux), the    */
/* vDSO shared object (dynamic tables + version script), and the final */
/* vmlinux from built-in.a (whole-archive + kallsyms symbol table).   */
/*                                                                       */
/* Supported script subset: OUTPUT_FORMAT, OUTPUT_ARCH, ENTRY, PHDRS,  */
/* SECTIONS, symbol assignments (also inside sections), PROVIDE/       */
/* HIDDEN/PROVIDE_HIDDEN, ASSERT, input-section patterns with          */
/* '*'/'?'/'[]' wildcards, SORT/SORT_BY_NAME, KEEP, CONSTRUCTORS,      */
/* BYTE/SHORT/LONG/QUAD data, ALIGN/ADDR/SIZEOF/ABSOLUTE expressions,  */
/* AT(), explicit section addresses, (INFO) sections, /DISCARD/        */
/* sections, fill patterns and VERSION blocks.                         */
/*                                                                       */
/* Supported options: -m elf_x86_64|elf_i386, -z noexecstack,         */
/* -z max-page-size=N, --build-id=sha1, --orphan-handling=warn,        */
/* --strip-debug, -T/--script=FILE, -o FILE, --whole-archive,         */
/* --no-whole-archive, --emit-relocs, -shared, --hash-style=both,     */
/* --eh-frame-hdr, -Bsymbolic, -soname NAME, --no-undefined,           */
/* --no-ld-generated-unwind-info, -pie, --no-dynamic-linker,           */
/* --no-warn-rwx-segments.  Unsupported options and script constructs  */
/* are rejected with a diagnostic, never silently mislinked.           */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* script lexer and expression AST                                     */
/* ------------------------------------------------------------------ */

static void sha1_compute(const unsigned char *data, size_t len, unsigned char digest[20]);
typedef struct KLd KLd;
static void kld_assign_symbol_sections(KLd *L);

enum {
    KEX_NUM, KEX_SYM, KEX_DOT, KEX_UNARY, KEX_BINARY, KEX_TERNARY, KEX_FUNC
};

enum {
    KFN_ALIGN1, KFN_ALIGN2, KFN_ABSOLUTE, KFN_ADDR, KFN_SIZEOF, KFN_ASSERT
};

enum {
    KOP_NONE, KOP_NEG, KOP_BNOT, KOP_NOT,
    KOP_MUL, KOP_DIV, KOP_MOD, KOP_ADD, KOP_SUB, KOP_SHL, KOP_SHR,
    KOP_LT, KOP_LE, KOP_GT, KOP_GE, KOP_EQ, KOP_NE,
    KOP_BAND, KOP_BXOR, KOP_BOR, KOP_AND, KOP_OR
};

typedef struct KExpr {
    int kind;
    uint64_t num;
    char *sym;
    char *msg;
    int op;
    int fn;
    int is_abs;       /* ABSOLUTE() used at top level */
    struct KExpr *a, *b, *c;
} KExpr;

typedef struct {
    const char *p;
    const char *end;
} KLex;

static jmp_buf kld_jmp;
static char kld_errmsg[512];

static void kld_die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(kld_errmsg, sizeof(kld_errmsg), fmt, ap);
    va_end(ap);
    longjmp(kld_jmp, 1);
}

static void kld_skip_ws(KLex *lx) {
    while (lx->p < lx->end) {
        unsigned char c = (unsigned char)*lx->p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f') { lx->p++; continue; }
        if (c == '/' && lx->p + 1 < lx->end && lx->p[1] == '*') {
            lx->p += 2;
            while (lx->p + 1 < lx->end && !(lx->p[0] == '*' && lx->p[1] == '/')) lx->p++;
            if (lx->p + 1 < lx->end) lx->p += 2; else lx->p = lx->end;
            continue;
        }
        if (c == '/' && lx->p + 1 < lx->end && lx->p[1] == '/') {
            while (lx->p < lx->end && *lx->p != '\n') lx->p++;
            continue;
        }
        break;
    }
}

static int kld_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '$';
}

static char *kld_strndup(const char *s, size_t n) {
    char *r = (char *)malloc(n + 1);
    if (!r) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    memcpy(r, s, n);
    r[n] = '\0';
    return r;
}

static int kld_try_text(KLex *lx, const char *s) {
    kld_skip_ws(lx);
    size_t n = strlen(s);
    if ((size_t)(lx->end - lx->p) < n || memcmp(lx->p, s, n) != 0) return 0;
    lx->p += n;
    return 1;
}

static int kld_try_kw(KLex *lx, const char *kw) {
    kld_skip_ws(lx);
    size_t n = strlen(kw);
    if ((size_t)(lx->end - lx->p) < n || memcmp(lx->p, kw, n) != 0) return 0;
    if (lx->p + n < lx->end && kld_ident_char(lx->p[n])) return 0;
    lx->p += n;
    return 1;
}

static int kld_try_ch(KLex *lx, char ch) {
    kld_skip_ws(lx);
    if (lx->p < lx->end && *lx->p == ch) { lx->p++; return 1; }
    return 0;
}

static char *kld_read_ident(KLex *lx, const char *what) {
    kld_skip_ws(lx);
    const char *s = lx->p;
    while (lx->p < lx->end && (kld_ident_char(*lx->p) || *lx->p == '.')) lx->p++;
    if (lx->p == s) kld_die("expected %s", what);
    return kld_strndup(s, (size_t)(lx->p - s));
}

static char *kld_read_string(KLex *lx, const char *what) {
    kld_skip_ws(lx);
    if (lx->p >= lx->end || *lx->p != '"') kld_die("expected %s", what);
    lx->p++;
    const char *s = lx->p;
    while (lx->p < lx->end && *lx->p != '"') lx->p++;
    if (lx->p >= lx->end) kld_die("unterminated string");
    char *r = kld_strndup(s, (size_t)(lx->p - s));
    lx->p++;
    return r;
}

static uint64_t kld_read_number(KLex *lx) {
    kld_skip_ws(lx);
    if (lx->p >= lx->end) kld_die("expected number");
    uint64_t v = 0;
    if (lx->p[0] == '0' && lx->p + 1 < lx->end && (lx->p[1] == 'x' || lx->p[1] == 'X')) {
        lx->p += 2;
        const char *hs = lx->p;
        while (lx->p < lx->end && ((*lx->p >= '0' && *lx->p <= '9') ||
                                    (*lx->p >= 'a' && *lx->p <= 'f') ||
                                    (*lx->p >= 'A' && *lx->p <= 'F'))) {
            char c = *lx->p++;
            v = v * 16 + (uint64_t)(c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
        }
        if (lx->p == hs) kld_die("malformed hex number");
    } else if (*lx->p >= '0' && *lx->p <= '9') {
        while (lx->p < lx->end && *lx->p >= '0' && *lx->p <= '9') {
            v = v * 10 + (uint64_t)(*lx->p - '0');
            lx->p++;
        }
    } else {
        kld_die("expected number");
    }
    if (lx->p < lx->end) {
        char c = *lx->p;
        if (c == 'K' || c == 'k') { v *= 1024ULL; lx->p++; }
        else if (c == 'M') { v *= 1024ULL * 1024ULL; lx->p++; }
        else if (c == 'G') { v *= 1024ULL * 1024ULL * 1024ULL; lx->p++; }
    }
    return v;
}

static KExpr *kld_new_expr(int kind) {
    KExpr *e = (KExpr *)calloc(1, sizeof(*e));
    if (!e) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    e->kind = kind;
    return e;
}

static KExpr *kld_parse_expr(KLex *lx);

static KExpr *kld_parse_primary(KLex *lx) {
    kld_skip_ws(lx);
    if (lx->p >= lx->end) kld_die("unexpected end of expression");
    char c = *lx->p;
    if (c == '(') {
        lx->p++;
        KExpr *e = kld_parse_expr(lx);
        if (!kld_try_ch(lx, ')')) kld_die("missing ')' in expression");
        return e;
    }
    if (c == '.' && (lx->p + 1 >= lx->end || !kld_ident_char(lx->p[1]))) {
        lx->p++;
        return kld_new_expr(KEX_DOT);
    }
    if (c >= '0' && c <= '9') {
        KExpr *e = kld_new_expr(KEX_NUM);
        e->num = kld_read_number(lx);
        return e;
    }
    if (c == '-' || c == '+' || c == '~' || c == '!') {
        lx->p++;
        KExpr *e = kld_new_expr(KEX_UNARY);
        e->op = c == '-' ? KOP_NEG : c == '+' ? KOP_NONE : c == '~' ? KOP_BNOT : KOP_NOT;
        e->a = kld_parse_primary(lx);
        return e;
    }
    if (kld_ident_char(c) || c == '.') {
        char *name = kld_read_ident(lx, "expression operand");
        KLex save = *lx;
        kld_skip_ws(&save);
        if (save.p < save.end && *save.p == '(' && kld_ident_char(name[0])) {
            *lx = save;
            lx->p++;
            KExpr *e = kld_new_expr(KEX_FUNC);
            if (!strcmp(name, "ALIGN")) {
                e->a = kld_parse_expr(lx);
                if (kld_try_ch(lx, ',')) {
                    e->fn = KFN_ALIGN2;
                    e->b = kld_parse_expr(lx);
                } else {
                    e->fn = KFN_ALIGN1;
                }
            } else if (!strcmp(name, "ABSOLUTE") || !strcmp(name, "CONSTANT")) {
                e->fn = KFN_ABSOLUTE;
                e->a = kld_parse_expr(lx);
            } else if (!strcmp(name, "ADDR") || !strcmp(name, "SIZEOF")) {
                e->fn = !strcmp(name, "ADDR") ? KFN_ADDR : KFN_SIZEOF;
                e->a = kld_new_expr(KEX_SYM);
                e->a->sym = kld_read_ident(lx, "section name");
            } else if (!strcmp(name, "ASSERT")) {
                e->fn = KFN_ASSERT;
                e->a = kld_parse_expr(lx);
                if (kld_try_ch(lx, ',')) e->msg = kld_read_string(lx, "ASSERT message");
            } else {
                kld_die("unsupported linker-script function '%s'", name);
            }
            if (!kld_try_ch(lx, ')')) kld_die("missing ')' after %s(", name);
            free(name);
            return e;
        }
        KExpr *e = kld_new_expr(KEX_SYM);
        e->sym = name;
        return e;
    }
    kld_die("unexpected character '%c' in expression", c);
    return NULL;
}

static int kld_peek_binop(KLex *lx, int *prec_out) {
    KLex save = *lx;
    kld_skip_ws(&save);
    static const struct { const char *text; int op; int prec; } tab[] = {
        {"||", KOP_OR, 1}, {"&&", KOP_AND, 2},
        {"==", KOP_EQ, 6}, {"!=", KOP_NE, 6},
        {"<=", KOP_LE, 7}, {">=", KOP_GE, 7},
        {"<<", KOP_SHL, 8}, {">>", KOP_SHR, 8},
        {"|", KOP_BOR, 3}, {"^", KOP_BXOR, 4}, {"&", KOP_BAND, 5},
        {"<", KOP_LT, 7}, {">", KOP_GT, 7},
        {"+", KOP_ADD, 9}, {"-", KOP_SUB, 9},
        {"*", KOP_MUL, 10}, {"/", KOP_DIV, 10}, {"%", KOP_MOD, 10},
    };
    for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) {
        size_t n = strlen(tab[i].text);
        if ((size_t)(save.end - save.p) < n) continue;
        if (memcmp(save.p, tab[i].text, n) != 0) continue;
        lx->p = save.p + n;
        *prec_out = tab[i].prec;
        return tab[i].op;
    }
    return KOP_NONE;
}

static KExpr *kld_parse_bin(KLex *lx, int min_prec) {
    KExpr *lhs = kld_parse_primary(lx);
    for (;;) {
        KLex probe = *lx;
        int prec = 0;
        int op = kld_peek_binop(&probe, &prec);
        if (op == KOP_NONE || prec < min_prec) break;
        *lx = probe;
        KExpr *rhs = kld_parse_bin(lx, prec + 1);
        KExpr *e = kld_new_expr(KEX_BINARY);
        e->op = op;
        e->a = lhs;
        e->b = rhs;
        lhs = e;
    }
    return lhs;
}

static KExpr *kld_parse_expr(KLex *lx) {
    KExpr *e = kld_parse_bin(lx, 1);
    KLex save = *lx;
    kld_skip_ws(&save);
    if (save.p < save.end && *save.p == '?') {
        *lx = save;
        lx->p++;
        KExpr *t = kld_parse_expr(lx);
        if (!kld_try_ch(lx, ':')) kld_die("expected ':' in ternary expression");
        KExpr *f = kld_parse_expr(lx);
        KExpr *te = kld_new_expr(KEX_TERNARY);
        te->a = e; te->b = t; te->c = f;
        return te;
    }
    return e;
}

/* ------------------------------------------------------------------ */
/* script data structures                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    char **pats;
    int n_pats;
    int keep;
    int sort;    /* 0 = none, 1 = by name, 2 = by alignment */
} KInputSpec;

enum { KI_INPUT, KI_DOT, KI_ASSIGN, KI_PROVIDE, KI_DATA, KI_ASSERT };

struct KInSec;

typedef struct KItem {
    int kind;
    KInputSpec inp;      /* KI_INPUT */
    char *sym;            /* KI_DOT/KI_ASSIGN/KI_PROVIDE */
    int op;               /* assignment operator: 0 '=', 1 '+=', ... */
    KExpr *expr;
    int data_size;
    char *msg;            /* KI_ASSERT */
    struct KInSec **ps;  /* input sections matched by this item */
    int n_ps, cap_ps;
    uint64_t data_val;   /* evaluated data directive value */
} KItem;

/* A placement entry within an output section: either an input section or a
 * script item (data directive). */
typedef struct {
    int kind;            /* 0 = input section, 1 = data directive */
    struct KInSec *isec;
    int data_size;
    uint64_t data_val;
} KPlace;

typedef struct KOutSec {
    char *name;
    int is_discard;
    int is_info;
    int has_addr;
    KExpr *addr_expr;
    KExpr *at_expr;
    KExpr *align_expr;
    uint64_t fill;
    int has_fill;
    char *phdr_names[8];
    int n_phdr_names;
    KItem *items;
    int n_items, cap_items;
    /* matched input sections in script-item order */
    struct KInSec **ps;
    int n_ps, cap_ps;
    /* layout */
    uint64_t addr, lma, size, align;
    int use_count;
    uint32_t type;
    uint64_t flags;
    uint32_t entsize;
    int emitted;
    int index;          /* 1-based ELF section index */
    Buf data;
    uint64_t file_off;
    int has_data;
    int is_dynsec;
    int force_emit;
    int has_fixed_size;
    uint32_t sym_idx;
    int matching_done;
} KOutSec;

enum { KT_SECTION, KT_ASSIGN, KT_PROVIDE, KT_ASSERT, KT_DOT };

typedef struct {
    int kind;
    KOutSec *sec;
    char *sym;
    int op;
    KExpr *expr;
    char *msg;
} KTop;

typedef struct {
    char *name;
    uint32_t type;
    uint32_t flags;
    int has_flags;
    int filehdr, phdrs;
} KPhdr;

typedef struct {
    char *name;
    char **globals;
    int n_globals;
    char **locals;
    int n_locals;
    uint32_t str_off;
} KVersion;

typedef struct {
    int machine;
    int is64;
    char *entry;
    char *soname;
    KPhdr *phdrs;
    int n_phdrs;
    KTop *tops;
    int n_tops, cap_tops;
    KOutSec **secs;
    int n_secs, cap_secs;
    KVersion *versions;
    int n_versions;
    int has_versions;
} KScript;

/* ------------------------------------------------------------------ */
/* script parser                                                        */
/* ------------------------------------------------------------------ */

static void kld_add_top(KScript *sc, KTop top) {
    if (sc->n_tops == sc->cap_tops) {
        sc->cap_tops = sc->cap_tops ? sc->cap_tops * 2 : 64;
        sc->tops = (KTop *)realloc(sc->tops, (size_t)sc->cap_tops * sizeof(KTop));
        if (!sc->tops) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    }
    sc->tops[sc->n_tops++] = top;
}

static void kld_add_sec(KScript *sc, KOutSec *sec) {
    if (sc->n_secs == sc->cap_secs) {
        sc->cap_secs = sc->cap_secs ? sc->cap_secs * 2 : 64;
        sc->secs = (KOutSec **)realloc(sc->secs, (size_t)sc->cap_secs * sizeof(KOutSec *));
        if (!sc->secs) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    }
    sc->secs[sc->n_secs++] = sec;
    kld_add_top(sc, (KTop){ .kind = KT_SECTION, .sec = sec });
}

static void kld_sec_add_item(KOutSec *sec, KItem item) {
    if (sec->n_items == sec->cap_items) {
        sec->cap_items = sec->cap_items ? sec->cap_items * 2 : 16;
        sec->items = (KItem *)realloc(sec->items, (size_t)sec->cap_items * sizeof(KItem));
        if (!sec->items) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    }
    sec->items[sec->n_items++] = item;
}

static void kld_parse_input_spec(KLex *lx, KItem *item) {
    if (!kld_try_ch(lx, '(')) kld_die("expected '(' in input section list near '%.40s'", lx->p);
    int depth = 0;
    for (;;) {
        kld_skip_ws(lx);
        if (lx->p >= lx->end) kld_die("unterminated input section list");
        if (*lx->p == ')') {
            lx->p++;
            if (depth > 0) { depth--; continue; }
            break;
        }
        if (kld_try_kw(lx, "SORT") || kld_try_kw(lx, "SORT_BY_NAME")) {
            item->inp.sort = 1;
            if (!kld_try_ch(lx, '(')) kld_die("expected '(' after SORT");
            depth++;
            continue;
        }
        if (kld_try_kw(lx, "SORT_BY_ALIGNMENT")) {
            item->inp.sort = 2;
            if (!kld_try_ch(lx, '(')) kld_die("expected '(' after SORT_BY_ALIGNMENT");
            depth++;
            continue;
        }
        if (kld_try_kw(lx, "SORT_BY_INIT_PRIORITY")) {
            if (!kld_try_ch(lx, '(')) kld_die("expected '(' after SORT_BY_INIT_PRIORITY");
            depth++;
            continue;
        }
        if (*lx->p == '(') { lx->p++; depth++; continue; }
        const char *s = lx->p;
        while (lx->p < lx->end && *lx->p != ' ' && *lx->p != '\t' &&
               *lx->p != '\r' && *lx->p != '\n' && *lx->p != ')') lx->p++;
        if (lx->p == s) kld_die("bad input section pattern");
        item->inp.pats = (char **)realloc(item->inp.pats,
                                          (size_t)(item->inp.n_pats + 1) * sizeof(char *));
        if (!item->inp.pats) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
        item->inp.pats[item->inp.n_pats++] = kld_strndup(s, (size_t)(lx->p - s));
    }
}

static int kld_try_assignment(KLex *lx, char **name_out, int *op_out, KExpr **expr_out) {
    KLex save = *lx;
    kld_skip_ws(&save);
    if (save.p >= save.end) return 0;
    const char *ns = save.p;
    if (*ns == '.' && (ns + 1 >= save.end || !kld_ident_char(ns[1]))) {
        save.p++;
    } else if (kld_ident_char(*ns) || *ns == '.') {
        while (save.p < save.end && (kld_ident_char(*save.p) || *save.p == '.')) save.p++;
    } else {
        return 0;
    }
    size_t nlen = (size_t)(save.p - ns);
    while (save.p < save.end && (*save.p == ' ' || *save.p == '\t' || *save.p == '\r' || *save.p == '\n')) save.p++;
    int op = -1;
    if (save.p < save.end) {
        if (*save.p == '=' && !(save.p + 1 < save.end && save.p[1] == '=')) op = 0;
        else if (save.p + 1 < save.end && save.p[1] == '=') {
            switch (*save.p) {
            case '+': op = 1; break;
            case '-': op = 2; break;
            case '*': op = 3; break;
            case '/': op = 4; break;
            case '&': op = 5; break;
            case '|': op = 6; break;
            default: break;
            }
        }
    }
    if (op < 0) return 0;
    save.p += (op == 0 ? 1 : 2);
    *lx = save;
    *name_out = kld_strndup(ns, nlen);
    *op_out = op;
    *expr_out = kld_parse_expr(lx);
    if (!kld_try_ch(lx, ';')) kld_die("expected ';' after assignment to '%s'", *name_out);
    return 1;
}

static void kld_parse_section_body(KLex *lx, KOutSec *sec) {
    for (;;) {
        kld_skip_ws(lx);
        if (lx->p >= lx->end) kld_die("unterminated section '%s'", sec->name);
        if (*lx->p == '}') return;
        if (kld_try_ch(lx, ';')) continue;
        if (*lx->p == '*') {
            lx->p++;
            KItem item;
            memset(&item, 0, sizeof(item));
            item.kind = KI_INPUT;
            kld_parse_input_spec(lx, &item);
            kld_sec_add_item(sec, item);
            continue;
        }
        if (kld_try_kw(lx, "KEEP")) {
            if (!kld_try_ch(lx, '(')) kld_die("expected '(' after KEEP");
            if (!kld_try_ch(lx, '*')) kld_die("expected '*(' inside KEEP");
            KItem item;
            memset(&item, 0, sizeof(item));
            item.kind = KI_INPUT;
            item.inp.keep = 1;
            kld_parse_input_spec(lx, &item);
            if (!kld_try_ch(lx, ')')) kld_die("expected ')' after KEEP");
            kld_sec_add_item(sec, item);
            continue;
        }
        if (kld_try_kw(lx, "CONSTRUCTORS")) {
            continue;
        }
        if (kld_try_kw(lx, "PROVIDE") || kld_try_kw(lx, "HIDDEN") ||
            kld_try_kw(lx, "PROVIDE_HIDDEN")) {
            if (!kld_try_ch(lx, '(')) kld_die("expected '(' after PROVIDE");
            KItem item;
            memset(&item, 0, sizeof(item));
            item.kind = KI_PROVIDE;
            item.sym = kld_read_ident(lx, "symbol name");
            if (!kld_try_ch(lx, '=')) kld_die("expected '=' in PROVIDE");
            item.expr = kld_parse_expr(lx);
            if (!kld_try_ch(lx, ')')) kld_die("expected ')' after PROVIDE");
            if (!kld_try_ch(lx, ';')) kld_die("expected ';' after PROVIDE");
            kld_sec_add_item(sec, item);
            continue;
        }
        if (kld_try_kw(lx, "ASSERT")) {
            KItem item;
            memset(&item, 0, sizeof(item));
            item.kind = KI_ASSERT;
            if (!kld_try_ch(lx, '(')) kld_die("expected '(' after ASSERT");
            item.expr = kld_parse_expr(lx);
            if (kld_try_ch(lx, ',')) item.msg = kld_read_string(lx, "ASSERT message");
            if (!kld_try_ch(lx, ')')) kld_die("expected ')' after ASSERT");
            (void)kld_try_ch(lx, ';');
            kld_sec_add_item(sec, item);
            continue;
        }
        {
            static const struct { const char *name; int sz; } data_dirs[] = {
                {"BYTE", 1}, {"SHORT", 2}, {"LONG", 4}, {"QUAD", 8}
            };
            int handled = 0;
            for (size_t di = 0; di < sizeof(data_dirs) / sizeof(data_dirs[0]); di++) {
                if (kld_try_kw(lx, data_dirs[di].name)) {
                    KItem item;
                    memset(&item, 0, sizeof(item));
                    item.kind = KI_DATA;
                    item.data_size = data_dirs[di].sz;
                    if (!kld_try_ch(lx, '(')) kld_die("expected '(' after %s", data_dirs[di].name);
                    item.expr = kld_parse_expr(lx);
                    if (!kld_try_ch(lx, ')')) kld_die("expected ')' after %s", data_dirs[di].name);
                    (void)kld_try_ch(lx, ';');
                    kld_sec_add_item(sec, item);
                    handled = 1;
                    break;
                }
            }
            if (handled) continue;
        }
        {
            char *name = NULL;
            int op = 0;
            KExpr *expr = NULL;
            KLex save = *lx;
            if (kld_try_assignment(lx, &name, &op, &expr)) {
                KItem item;
                memset(&item, 0, sizeof(item));
                if (!strcmp(name, ".")) {
                    item.kind = KI_DOT;
                    free(name);
                } else {
                    item.kind = KI_ASSIGN;
                    item.sym = name;
                }
                item.op = op;
                item.expr = expr;
                kld_sec_add_item(sec, item);
                continue;
            }
            *lx = save;
        }
        kld_die("unsupported linker-script statement in section '%s' near '%.24s'",
                 sec->name, lx->p);
    }
}

static KOutSec *kld_parse_section_def(KLex *lx) {
    KOutSec *sec = (KOutSec *)calloc(1, sizeof(*sec));
    if (!sec) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    if (kld_try_text(lx, "/DISCARD/")) {
        sec->name = xstrdup("/DISCARD/");
        sec->is_discard = 1;
    } else {
        sec->name = kld_read_ident(lx, "section name");
    }
    kld_skip_ws(lx);
    if (lx->p < lx->end && *lx->p == '(') {
        KLex save = *lx;
        lx->p++;
        if (kld_try_kw(lx, "INFO") && kld_try_ch(lx, ')')) {
            sec->is_info = 1;
        } else {
            *lx = save;
        }
    }
    kld_skip_ws(lx);
    if (lx->p < lx->end && *lx->p != ':') {
        sec->addr_expr = kld_parse_expr(lx);
        sec->has_addr = 1;
    }
    if (!kld_try_ch(lx, ':')) kld_die("expected ':' after section name '%s'", sec->name);
    for (;;) {
        KLex save = *lx;
        if (kld_try_kw(lx, "AT")) {
            if (!kld_try_ch(lx, '(')) kld_die("expected '(' after AT");
            sec->at_expr = kld_parse_expr(lx);
            if (!kld_try_ch(lx, ')')) kld_die("expected ')' after AT");
            continue;
        }
        if (kld_try_kw(lx, "ALIGN")) {
            if (!kld_try_ch(lx, '(')) kld_die("expected '(' after ALIGN");
            sec->align_expr = kld_parse_expr(lx);
            if (!kld_try_ch(lx, ')')) kld_die("expected ')' after ALIGN");
            continue;
        }
        if (kld_try_kw(lx, "SUBALIGN")) {
            if (!kld_try_ch(lx, '(')) kld_die("expected '(' after SUBALIGN");
            (void)kld_parse_expr(lx);
            if (!kld_try_ch(lx, ')')) kld_die("expected ')' after SUBALIGN");
            continue;
        }
        *lx = save;
        break;
    }
    if (!kld_try_ch(lx, '{')) kld_die("expected '{' for section '%s'", sec->name);
    kld_parse_section_body(lx, sec);
    if (!kld_try_ch(lx, '}')) kld_die("expected '}' after section '%s'", sec->name);
    while (kld_try_ch(lx, ':')) {
        char *pn = kld_read_ident(lx, "program header name");
        if (sec->n_phdr_names < 8) sec->phdr_names[sec->n_phdr_names++] = pn;
        else free(pn);
    }
    if (kld_try_ch(lx, '=')) {
        KExpr *fe = kld_parse_expr(lx);
        if (fe->kind != KEX_NUM) kld_die("unsupported fill expression in section '%s'", sec->name);
        sec->fill = fe->num;
        sec->has_fill = 1;
    }
    return sec;
}

static void kld_parse_phdrs(KLex *lx, KScript *sc) {
    if (!kld_try_ch(lx, '{')) kld_die("expected '{' after PHDRS");
    for (;;) {
        kld_skip_ws(lx);
        if (lx->p >= lx->end) kld_die("unterminated PHDRS");
        if (kld_try_ch(lx, '}')) break;
        if (kld_try_ch(lx, ';')) continue;
        KPhdr ph;
        memset(&ph, 0, sizeof(ph));
        ph.name = kld_read_ident(lx, "program header name");
        kld_skip_ws(lx);
        if (lx->p < lx->end && *lx->p >= '0' && *lx->p <= '9') {
            ph.type = (uint32_t)kld_read_number(lx);
        } else {
            char *tn = kld_read_ident(lx, "program header type");
            if (!strcmp(tn, "PT_NULL")) ph.type = 0;
            else if (!strcmp(tn, "PT_LOAD")) ph.type = 1;
            else if (!strcmp(tn, "PT_DYNAMIC")) ph.type = 2;
            else if (!strcmp(tn, "PT_INTERP")) ph.type = 3;
            else if (!strcmp(tn, "PT_NOTE")) ph.type = 4;
            else if (!strcmp(tn, "PT_SHLIB")) ph.type = 5;
            else if (!strcmp(tn, "PT_PHDR")) ph.type = 6;
            else if (!strcmp(tn, "PT_TLS")) ph.type = 7;
            else if (!strcmp(tn, "PT_GNU_EH_FRAME")) ph.type = 0x6474e550;
            else if (!strcmp(tn, "PT_GNU_STACK")) ph.type = 0x6474e551;
            else kld_die("unsupported program header type '%s'", tn);
            free(tn);
        }
        for (;;) {
            if (kld_try_kw(lx, "FLAGS")) {
                if (!kld_try_ch(lx, '(')) kld_die("expected '(' after FLAGS");
                KExpr *e = kld_parse_expr(lx);
                if (e->kind != KEX_NUM) kld_die("unsupported FLAGS expression");
                ph.flags = (uint32_t)e->num;
                ph.has_flags = 1;
                if (!kld_try_ch(lx, ')')) kld_die("expected ')' after FLAGS");
                continue;
            }
            if (kld_try_kw(lx, "FILEHDR")) { ph.filehdr = 1; continue; }
            if (kld_try_kw(lx, "PHDRS")) { ph.phdrs = 1; continue; }
            if (kld_try_kw(lx, "AT")) {
                if (!kld_try_ch(lx, '(')) kld_die("expected '(' after AT");
                (void)kld_parse_expr(lx);
                if (!kld_try_ch(lx, ')')) kld_die("expected ')' after AT");
                continue;
            }
            break;
        }
        if (!kld_try_ch(lx, ';')) kld_die("expected ';' after program header '%s'", ph.name);
        sc->phdrs = (KPhdr *)realloc(sc->phdrs, (size_t)(sc->n_phdrs + 1) * sizeof(KPhdr));
        if (!sc->phdrs) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
        sc->phdrs[sc->n_phdrs++] = ph;
    }
}

static int kld_at_version_keyword(KLex *lx) {
    KLex p = *lx;
    if (kld_try_kw(&p, "global") && kld_try_ch(&p, ':')) return 1;
    p = *lx;
    if (kld_try_kw(&p, "local") && kld_try_ch(&p, ':')) return 1;
    return 0;
}

static void kld_parse_version(KLex *lx, KScript *sc) {
    if (!kld_try_ch(lx, '{')) kld_die("expected '{' after VERSION");
    for (;;) {
        kld_skip_ws(lx);
        if (lx->p >= lx->end) kld_die("unterminated VERSION block");
        if (kld_try_ch(lx, '}')) break;
        if (kld_try_ch(lx, ';')) continue;
        KVersion ver;
        memset(&ver, 0, sizeof(ver));
        ver.name = kld_read_ident(lx, "version name");
        if (!kld_try_ch(lx, '{')) kld_die("expected '{' after version '%s'", ver.name);
        for (;;) {
            kld_skip_ws(lx);
            if (lx->p >= lx->end) kld_die("unterminated version '%s'", ver.name);
            if (kld_try_ch(lx, '}')) break;
            if (kld_try_ch(lx, ';')) continue;
            int is_global;
            if (kld_try_kw(lx, "global") && kld_try_ch(lx, ':')) is_global = 1;
            else if (kld_try_kw(lx, "local") && kld_try_ch(lx, ':')) is_global = 0;
            else kld_die("expected global: or local: in version '%s'", ver.name);
            for (;;) {
                kld_skip_ws(lx);
                if (lx->p >= lx->end) kld_die("unterminated version list");
                if (*lx->p == ';') { lx->p++; continue; }
                if (*lx->p == '}') break;
                if (kld_at_version_keyword(lx)) break;
                const char *s = lx->p;
                while (lx->p < lx->end && *lx->p != ' ' && *lx->p != '\t' &&
                       *lx->p != '\r' && *lx->p != '\n' && *lx->p != ';' && *lx->p != '}')
                    lx->p++;
                if (lx->p == s) break;
                char *pat = kld_strndup(s, (size_t)(lx->p - s));
                if (is_global) {
                    ver.globals = (char **)realloc(ver.globals, (size_t)(ver.n_globals + 1) * sizeof(char *));
                    if (!ver.globals) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
                    ver.globals[ver.n_globals++] = pat;
                } else {
                    ver.locals = (char **)realloc(ver.locals, (size_t)(ver.n_locals + 1) * sizeof(char *));
                    if (!ver.locals) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
                    ver.locals[ver.n_locals++] = pat;
                }
            }
        }
        sc->versions = (KVersion *)realloc(sc->versions, (size_t)(sc->n_versions + 1) * sizeof(KVersion));
        if (!sc->versions) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
        sc->versions[sc->n_versions++] = ver;
        sc->has_versions = 1;
    }
}

static void kld_parse_script(const char *text, size_t len, KScript *sc) {
    KLex lx;
    lx.p = text;
    lx.end = text + len;
    memset(sc, 0, sizeof(*sc));
    for (;;) {
        kld_skip_ws(&lx);
        if (lx.p >= lx.end) break;
        if (kld_try_ch(&lx, ';')) continue;
        if (kld_try_kw(&lx, "OUTPUT_FORMAT")) {
            if (!kld_try_ch(&lx, '(')) kld_die("expected '(' after OUTPUT_FORMAT");
            char *fmt = kld_read_string(&lx, "OUTPUT_FORMAT string");
            if (strstr(fmt, "64")) sc->is64 = 1;
            free(fmt);
            if (!kld_try_ch(&lx, ')')) kld_die("expected ')' after OUTPUT_FORMAT");
            (void)kld_try_ch(&lx, ';');
            continue;
        }
        if (kld_try_kw(&lx, "OUTPUT_ARCH")) {
            if (!kld_try_ch(&lx, '(')) kld_die("expected '(' after OUTPUT_ARCH");
            while (lx.p < lx.end && *lx.p != ')') lx.p++;
            if (!kld_try_ch(&lx, ')')) kld_die("expected ')' after OUTPUT_ARCH");
            (void)kld_try_ch(&lx, ';');
            continue;
        }
        if (kld_try_kw(&lx, "ENTRY")) {
            if (!kld_try_ch(&lx, '(')) kld_die("expected '(' after ENTRY");
            free(sc->entry);
            sc->entry = kld_read_ident(&lx, "entry symbol");
            if (!kld_try_ch(&lx, ')')) kld_die("expected ')' after ENTRY");
            (void)kld_try_ch(&lx, ';');
            continue;
        }
        if (kld_try_kw(&lx, "PHDRS")) { kld_parse_phdrs(&lx, sc); continue; }
        if (kld_try_kw(&lx, "VERSION")) { kld_parse_version(&lx, sc); continue; }
        if (kld_try_kw(&lx, "SECTIONS")) {
            if (!kld_try_ch(&lx, '{')) kld_die("expected '{' after SECTIONS");
            for (;;) {
                kld_skip_ws(&lx);
                if (lx.p >= lx.end) kld_die("unterminated SECTIONS");
                if (kld_try_ch(&lx, '}')) break;
                if (kld_try_ch(&lx, ';')) continue;
                if (kld_try_kw(&lx, "PROVIDE") || kld_try_kw(&lx, "HIDDEN") ||
                    kld_try_kw(&lx, "PROVIDE_HIDDEN")) {
                    if (!kld_try_ch(&lx, '(')) kld_die("expected '(' after PROVIDE");
                    KTop t;
                    memset(&t, 0, sizeof(t));
                    t.kind = KT_PROVIDE;
                    t.sym = kld_read_ident(&lx, "symbol name");
                    if (!kld_try_ch(&lx, '=')) kld_die("expected '=' in PROVIDE");
                    t.expr = kld_parse_expr(&lx);
                    if (!kld_try_ch(&lx, ')')) kld_die("expected ')' after PROVIDE");
                    if (!kld_try_ch(&lx, ';')) kld_die("expected ';' after PROVIDE");
                    kld_add_top(sc, t);
                    continue;
                }
                if (kld_try_kw(&lx, "ASSERT")) {
                    KTop t;
                    memset(&t, 0, sizeof(t));
                    t.kind = KT_ASSERT;
                    if (!kld_try_ch(&lx, '(')) kld_die("expected '(' after ASSERT");
                    t.expr = kld_parse_expr(&lx);
                    if (kld_try_ch(&lx, ',')) t.msg = kld_read_string(&lx, "ASSERT message");
                    if (!kld_try_ch(&lx, ')')) kld_die("expected ')' after ASSERT");
                    (void)kld_try_ch(&lx, ';');
                    kld_add_top(sc, t);
                    continue;
                }
                {
                    KLex save = lx;
                    char *name = NULL;
                    int op = 0;
                    KExpr *expr = NULL;
                    if (kld_try_assignment(&lx, &name, &op, &expr)) {
                        KTop t;
                        memset(&t, 0, sizeof(t));
                        t.op = op;
                        t.expr = expr;
                        if (!strcmp(name, ".")) {
                            t.kind = KT_DOT;
                            free(name);
                        } else {
                            t.kind = KT_ASSIGN;
                            t.sym = name;
                        }
                        kld_add_top(sc, t);
                        continue;
                    }
                    lx = save;
                }
                kld_add_sec(sc, kld_parse_section_def(&lx));
                (void)kld_try_ch(&lx, ',');   /* optional comma after a section */
            }
            continue;
        }
        if (kld_try_kw(&lx, "PROVIDE") || kld_try_kw(&lx, "HIDDEN") ||
            kld_try_kw(&lx, "PROVIDE_HIDDEN")) {
            if (!kld_try_ch(&lx, '(')) kld_die("expected '(' after PROVIDE");
            KTop t;
            memset(&t, 0, sizeof(t));
            t.kind = KT_PROVIDE;
            t.sym = kld_read_ident(&lx, "symbol name");
            if (!kld_try_ch(&lx, '=')) kld_die("expected '=' in PROVIDE");
            t.expr = kld_parse_expr(&lx);
            if (!kld_try_ch(&lx, ')')) kld_die("expected ')' after PROVIDE");
            if (!kld_try_ch(&lx, ';')) kld_die("expected ';' after PROVIDE");
            kld_add_top(sc, t);
            continue;
        }
        {
            char *name = NULL;
            int op = 0;
            KExpr *expr = NULL;
            if (kld_try_assignment(&lx, &name, &op, &expr)) {
                KTop t;
                memset(&t, 0, sizeof(t));
                t.op = op;
                t.expr = expr;
                if (!strcmp(name, ".")) {
                    t.kind = KT_DOT;
                    free(name);
                } else {
                    t.kind = KT_ASSIGN;
                    t.sym = name;
                }
                kld_add_top(sc, t);
                continue;
            }
        }
        kld_die("unsupported linker-script statement near '%.32s'", lx.p);
    }
}

/* ------------------------------------------------------------------ */
/* input objects / archives                                            */
/* ------------------------------------------------------------------ */

typedef struct KInSec {
    struct KIn *in;
    unsigned shndx;
    char *name;
    uint32_t type, link, info;
    uint64_t flags, align, size, entsize;
    const unsigned char *data;
    KOutSec *out;
    uint64_t out_off;
    int placed;
    int discard;
    int matched;
} KInSec;

typedef struct KIn {
    unsigned char *data;
    size_t len;
    int owns_data;
    char *name;
    int is64;
    uint16_t machine;
    Elf elf;
    KInSec *secs;
    unsigned nsecs;
    uint64_t sym_off, sym_size, sym_entsize, str_off, str_size;
    uint32_t first_global;
    uint32_t nsyms;
    uint32_t *sym_out;
} KIn;

typedef struct KLdSym {
    char *name;
    /* definition source */
    KIn *in;
    uint32_t in_sym;      /* symbol index in input, or UINT32_MAX for script symbol */
    uint8_t bind, type, other;
    uint16_t shndx;       /* input section index, SHN_*, or SHN_ABS for script */
    uint64_t value, size;
    uint64_t addr;
    uint16_t out_shndx;
    int is_script;
    int is_defined;
    int referenced;
    int provide_only;
    int has_abs_expr;
    KExpr *expr;
    int out_idx;
    /* for common symbols */
    int is_common;
    uint64_t common_size, common_align, common_off, common_addr;
    /* for script symbols: value computed each layout pass */
    uint64_t script_val;
    int script_defined;
    struct KLdSym *hnext;
} KLdSym;

typedef struct {
    char *name;
    KLdSym *sym;
    uint8_t bind, type;
    uint16_t shndx;
    uint64_t value, size;
    uint32_t name_off;
    uint16_t ver_index;
} KDynSym;

struct KLd {
    KScript script;
    KIn *ins;
    int n_ins, cap_ins;
    /* global symbol table */
    KLdSym **gsyms;        /* hash table */
    size_t gcap;
    int gcount;
    KLdSym **sym_list;     /* all script-defined symbols and global definitions */
    int n_sym_list, cap_sym_list;
    /* options */
    int shared, pie, emit_relocs, strip_debug, build_id, hash_style;
    int eh_frame_hdr, symbolic, no_undefined;
    int max_page_size, noexecstack, orphan_warn;
    int machine, is64;
    char *output_path;
    char *soname;
    int cur_pass;
    KInSec *build_id_isec;
    uint64_t file_end;
    KDynSym *dynsyms;
    int n_dynsyms;
    int dyn_nbucket, dyn_gnu_nbucket, dyn_bloom_size, dyn_bloom_shift;
    int dyn_ndyn, dyn_written;
    Buf dynstr;
    uint32_t dyn_soname_off;
    uint64_t size_headers;
};

static uint64_t kld_align_up(uint64_t v, uint64_t a) {
    if (a <= 1) return v;
    return (v + a - 1) & ~(a - 1);
}

/* --- wildcard match (fnmatch-like: * ? [..]) --- */
static int kld_glob(const char *pat, const char *str) {
    while (*pat) {
        if (*pat == '*') {
            pat++;
            while (*pat == '*') pat++;
            if (!*pat) return 1;
            for (;;) {
                if (kld_glob(pat, str)) return 1;
                if (!*str) return 0;
                str++;
            }
        } else if (*pat == '?') {
            if (!*str) return 0;
            pat++; str++;
        } else if (*pat == '[') {
            const char *p = pat + 1;
            int neg = 0;
            if (*p == '!' || *p == '^') { neg = 1; p++; }
            int match = 0;
            while (*p && *p != ']') {
                if (p[1] == '-' && p[2] && p[2] != ']') {
                    if (*str >= p[0] && *str <= p[2]) match = 1;
                    p += 3;
                } else {
                    if (*str == *p) match = 1;
                    p++;
                }
            }
            if (*p == ']') p++;
            if (!*str) return 0;
            if (match == neg) return 0;
            pat = p; str++;
        } else {
            if (*pat != *str) return 0;
            pat++; str++;
        }
    }
    return *str == '\0';
}

/* --- symbol hash table --- */
static uint32_t kld_hash(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 16777619u; }
    return h;
}

static KLdSym *kld_find_sym(KLd *L, const char *name) {
    if (!L->gcap) return NULL;
    uint32_t h = kld_hash(name) & (uint32_t)(L->gcap - 1);
    for (KLdSym *s = L->gsyms[h]; s; s = s->hnext)
        if (!strcmp(s->name, name)) return s;
    return NULL;
}

static void kld_grow_syms(KLd *L) {
    if ((size_t)(L->gcount + 1) * 10 <= L->gcap * 7) return;
    size_t ncap = L->gcap ? L->gcap * 2 : 1024;
    KLdSym **nt = (KLdSym **)calloc(ncap, sizeof(KLdSym *));
    if (!nt) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    for (size_t i = 0; i < L->gcap; i++) {
        KLdSym *s = L->gsyms[i];
        while (s) {
            KLdSym *nx = s->hnext;
            uint32_t h = kld_hash(s->name) & (uint32_t)(ncap - 1);
            s->hnext = nt[h];
            nt[h] = s;
            s = nx;
        }
    }
    free(L->gsyms);
    L->gsyms = nt;
    L->gcap = ncap;
}

static KLdSym *kld_insert_sym(KLd *L, const char *name) {
    KLdSym *ex = kld_find_sym(L, name);
    if (ex) return ex;
    kld_grow_syms(L);
    KLdSym *s = (KLdSym *)calloc(1, sizeof(*s));
    if (!s) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    s->name = xstrdup(name);
    s->in_sym = UINT32_MAX;
    uint32_t h = kld_hash(name) & (uint32_t)(L->gcap - 1);
    s->hnext = L->gsyms[h];
    L->gsyms[h] = s;
    L->gcount++;
    if (L->n_sym_list == L->cap_sym_list) {
        L->cap_sym_list = L->cap_sym_list ? L->cap_sym_list * 2 : 1024;
        L->sym_list = (KLdSym **)realloc(L->sym_list, (size_t)L->cap_sym_list * sizeof(KLdSym *));
        if (!L->sym_list) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    }
    L->sym_list[L->n_sym_list++] = s;
    return s;
}

static const char *kld_in_sym_name(KIn *in, uint32_t name_off) {
    return elf_string(&in->elf, in->str_off, in->str_size, name_off);
}

typedef struct {
    uint32_t name_off;
    uint8_t info, other;
    uint16_t shndx;
    uint64_t value, size;
} KSymRaw;

static void kld_in_read_sym(KIn *in, uint32_t idx, KSymRaw *out) {
    const unsigned char *p = in->data + in->sym_off + (uint64_t)idx * in->sym_entsize;
    memset(out, 0, sizeof(*out));
    if (in->is64) {
        out->name_off = elf_u32(p);
        out->info = p[4];
        out->other = p[5];
        out->shndx = elf_u16(p + 6);
        out->value = elf_u64(p + 8);
        out->size = elf_u64(p + 16);
    } else {
        out->name_off = elf_u32(p);
        out->value = elf_u32(p + 4);
        out->size = elf_u32(p + 8);
        out->info = p[12];
        out->other = p[13];
        out->shndx = elf_u16(p + 14);
    }
}

static void kld_load_object(KLd *L, const char *display, unsigned char *data, size_t len, int owns) {
    Elf elf;
    if (elf_open(&elf, data, len) != 0) kld_die("'%s' is not a little-endian ELF object", display);
    if (elf_u16(data + 16) != 1) kld_die("'%s' is not an ELF relocatable object", display);
    if (L->n_ins == L->cap_ins) {
        L->cap_ins = L->cap_ins ? L->cap_ins * 2 : 64;
        L->ins = (KIn *)realloc(L->ins, (size_t)L->cap_ins * sizeof(KIn));
        if (!L->ins) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    }
    KIn *in = &L->ins[L->n_ins++];
    memset(in, 0, sizeof(*in));
    in->data = data;
    in->len = len;
    in->owns_data = owns;
    in->name = xstrdup(display);
    in->is64 = elf.is64;
    in->machine = elf_u16(data + 18);
    in->elf = elf;
    in->nsecs = elf.shnum;
    in->secs = (KInSec *)calloc(elf.shnum ? elf.shnum : 1, sizeof(KInSec));
    if (!in->secs) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    for (unsigned s = 0; s < elf.shnum; s++) {
        uint32_t name, type, link;
        uint64_t flags, addr, offset, size;
        if (elf_shdr(&elf, s, &name, &type, &flags, &addr, &offset, &size, &link) != 0) continue;
        KInSec *is = &in->secs[s];
        is->in = in;
        is->shndx = s;
        is->name = NULL;
        {
            uint32_t sn, st, sl;
            uint64_t sf, sa, so, ss;
            if (elf.shstrndx < elf.shnum &&
                elf_shdr(&elf, elf.shstrndx, &sn, &st, &sf, &sa, &so, &ss, &sl) == 0)
                is->name = xstrdup(elf_string(&elf, so, ss, name));
            else
                is->name = xstrdup("");
        }
        is->type = type;
        is->flags = flags;
        is->align = 1;
        {
            uint64_t sh_align = 1;
            if (elf.is64) {
                const unsigned char *p = data + elf.shoff + (uint64_t)s * elf.shentsize;
                sh_align = elf_u64(p + 48);
                is->entsize = elf_u64(p + 56);
                is->info = elf_u32(p + 44);
            } else {
                const unsigned char *p = data + elf.shoff + (uint64_t)s * elf.shentsize;
                sh_align = elf_u32(p + 32);
                is->entsize = elf_u32(p + 36);
                is->info = elf_u32(p + 28);
            }
            is->align = sh_align ? sh_align : 1;
            is->link = link;
        }
        is->size = size;
        is->data = (type == 8 /* NOBITS */ || type == 0) ? NULL : data + offset;
        if (offset + size > len && type != 8 && type != 0)
            kld_die("'%s': section %s extends past end of file", display, is->name);
    }
    /* find symtab */
    for (unsigned s = 0; s < elf.shnum; s++) {
        KInSec *is = &in->secs[s];
        if (is->type != 2 /* SYMTAB */) continue;
        in->sym_off = 0;
        {
            uint32_t sn, st, sl;
            uint64_t sf, sa, so, ss;
            if (elf_shdr(&elf, s, &sn, &st, &sf, &sa, &so, &ss, &sl) != 0) continue;
            in->sym_off = so;
            in->sym_size = ss;
            in->sym_entsize = elf.is64 ? 24 : 16;
            in->first_global = is->info;
            in->nsyms = (uint32_t)(ss / in->sym_entsize);
            uint32_t sn2, st2, sl2;
            uint64_t sf2, sa2, so2, ss2;
            if (elf_shdr(&elf, sl, &sn2, &st2, &sf2, &sa2, &so2, &ss2, &sl2) == 0) {
                in->str_off = so2;
                in->str_size = ss2;
            }
        }
        break;
    }
    if (!in->sym_off) {
        in->sym_off = 0;
        in->str_off = 0;
        in->str_size = 0;
        in->nsyms = 0;
    }
}

static void kld_load_archive(KLd *L, const char *path) {
    unsigned char *data = NULL;
    size_t len = 0;
    if (read_whole(path, &data, &len) != 0) kld_die("cannot read '%s'", path);
    if (len < 8 || memcmp(data, "!<arch>\n", 8) != 0)
        kld_die("'%s' is not an archive", path);
    size_t pos = 8;
    const char *longnames = NULL;
    size_t longnames_len = 0;
    while (pos + 60 <= len) {
        const unsigned char *hdr = data + pos;
        if (hdr[58] != '`' || hdr[59] != '\n')
            kld_die("'%s': malformed archive header", path);
        char raw_name[17];
        memcpy(raw_name, hdr, 16);
        raw_name[16] = '\0';
        for (int k = 15; k >= 0 && (raw_name[k] == ' ' || raw_name[k] == '\0'); k--) raw_name[k] = '\0';
        size_t size = (size_t)strtoull((const char *)hdr + 48, NULL, 10);
        pos += 60;
        if (pos + size > len) kld_die("'%s': truncated archive member", path);
        if (raw_name[0] == '/' && raw_name[1] == '/') {
            longnames = (const char *)(data + pos);
            longnames_len = size;
        } else if (raw_name[0] == '/' && (raw_name[1] == ' ' || raw_name[1] == '\0')) {
            /* symbol table */
        } else {
            char mname[512];
            if (raw_name[0] == '/' && raw_name[1] >= '0' && raw_name[1] <= '9' && longnames) {
                size_t off = (size_t)strtoull(raw_name + 1, NULL, 10);
                size_t k = 0;
                while (off + k < longnames_len && longnames[off + k] != '/' &&
                       longnames[off + k] != '\n' && k + 1 < sizeof(mname)) {
                    mname[k] = longnames[off + k];
                    k++;
                }
                mname[k] = '\0';
            } else {
                size_t k = 0;
                while (k < 16 && raw_name[k] && raw_name[k] != '/' && k + 1 < sizeof(mname)) {
                    mname[k] = raw_name[k];
                    k++;
                }
                mname[k] = '\0';
            }
            if (size >= 4 && memcmp(data + pos, "\177ELF", 4) == 0) {
                char display[600];
                snprintf(display, sizeof(display), "%s(%s)", path, mname);
                kld_load_object(L, display, data + pos, size, 0);
            }
        }
        pos += size;
        if (pos & 1) pos++;
    }
}

/* --- symbol resolution --- */
static int kld_obj_sym_addr(KLdSym *s, uint64_t *out) {
    if (s->shndx == 0xfff1) { *out = s->value; return 1; }
    if (s->shndx == 0) { *out = 0; return 0; }
    if (s->in && s->shndx < s->in->nsecs) {
        KInSec *is = &s->in->secs[s->shndx];
        if (!is->out || is->discard) return 0;
        *out = is->out->addr + is->out_off + s->value;
        return 1;
    }
    *out = s->value;
    return 1;
}

static int kld_sym_value(KLd *L, const char *name, uint64_t *out, int *undefined) {
    KLdSym *s = kld_find_sym(L, name);
    if (!s) {
        if (!strcmp(name, "SIZEOF_HEADERS")) {
            *out = L->size_headers;
            return 1;
        }
        if (undefined) (*undefined)++;
        return 0;
    }
    if (s->is_script) {
        if (!s->script_defined) {
            if (undefined) (*undefined)++;
            return 0;
        }
        *out = s->script_val;
        return 1;
    }
    if (s->is_defined) {
        if (kld_obj_sym_addr(s, out)) return 1;
        if (undefined) (*undefined)++;
        return 0;
    }
    if (s->is_common) {
        *out = s->common_addr;
        return 1;
    }
    *out = 0;
    return 1;
}


static uint64_t kld_eval(KLd *L, KExpr *e, uint64_t dot, int *undefined) {
    if (!e) return 0;
    switch (e->kind) {
    case KEX_NUM: return e->num;
    case KEX_DOT: return dot;
    case KEX_SYM: {
        uint64_t v = 0;
        (void)kld_sym_value(L, e->sym, &v, undefined);
        return v;
    }
    case KEX_UNARY: {
        uint64_t v = kld_eval(L, e->a, dot, undefined);
        if (e->op == KOP_NEG) return (uint64_t)(-(int64_t)v);
        if (e->op == KOP_BNOT) return ~v;
        if (e->op == KOP_NOT) return v ? 0 : 1;
        return v;
    }
    case KEX_BINARY: {
        uint64_t a = kld_eval(L, e->a, dot, undefined);
        uint64_t b = kld_eval(L, e->b, dot, undefined);
        switch (e->op) {
        case KOP_MUL: return a * b;
        case KOP_DIV: return b ? a / b : 0;
        case KOP_MOD: return b ? a % b : 0;
        case KOP_ADD: return a + b;
        case KOP_SUB: return a - b;
        case KOP_SHL: return a << (b & 63);
        case KOP_SHR: return a >> (b & 63);
        case KOP_LT: return a < b;
        case KOP_LE: return a <= b;
        case KOP_GT: return a > b;
        case KOP_GE: return a >= b;
        case KOP_EQ: return a == b;
        case KOP_NE: return a != b;
        case KOP_BAND: return a & b;
        case KOP_BXOR: return a ^ b;
        case KOP_BOR: return a | b;
        case KOP_AND: return a && b;
        case KOP_OR: return a || b;
        default: return 0;
        }
    }
    case KEX_TERNARY: {
        uint64_t c = kld_eval(L, e->a, dot, undefined);
        return c ? kld_eval(L, e->b, dot, undefined) : kld_eval(L, e->c, dot, undefined);
    }
    case KEX_FUNC: {
        if (e->fn == KFN_ALIGN1) {
            uint64_t a = kld_eval(L, e->a, dot, undefined);
            return kld_align_up(dot, a);
        }
        if (e->fn == KFN_ALIGN2) {
            uint64_t a = kld_eval(L, e->a, dot, undefined);
            uint64_t b = kld_eval(L, e->b, dot, undefined);
            return kld_align_up(a, b);
        }
        if (e->fn == KFN_ABSOLUTE) return kld_eval(L, e->a, dot, undefined);
        if (e->fn == KFN_ASSERT) {
            uint64_t v = kld_eval(L, e->a, dot, undefined);
            if (!v) kld_die("assertion failed: %s", e->msg ? e->msg : "ASSERT");
            return dot;
        }
        if (e->fn == KFN_ADDR || e->fn == KFN_SIZEOF) {
            const char *sname = e->a ? e->a->sym : "";
            for (int i = 0; i < L->script.n_secs; i++) {
                KOutSec *os = L->script.secs[i];
                if (os->is_discard) continue;
                if (!strcmp(os->name, sname))
                    return e->fn == KFN_ADDR ? os->addr : os->size;
            }
            return 0;
        }
        return 0;
    }
    default: return 0;
    }
}

static uint64_t kld_apply_op(uint64_t old, uint64_t val, int op) {
    switch (op) {
    case 0: return val;
    case 1: return old + val;
    case 2: return old - val;
    case 3: return old * val;
    case 4: return val ? old / val : 0;
    case 5: return old & val;
    case 6: return old | val;
    default: return val;
    }
}

/* --- global symbol collection --- */
static void kld_collect_symbols(KLd *L) {
    for (int ii = 0; ii < L->n_ins; ii++) {
        KIn *in = &L->ins[ii];
        for (uint32_t si = 1; si < in->nsyms; si++) {
            KSymRaw raw;
            kld_in_read_sym(in, si, &raw);
            uint8_t bind = raw.info >> 4;
            uint8_t type = raw.info & 0xf;
            if (bind == 0) continue;
            if (type == 3 || type == 4) continue;
            const char *name = kld_in_sym_name(in, raw.name_off);
            if (!name[0]) continue;
            KLdSym *s = kld_insert_sym(L, name);
            if (raw.shndx == 0) { s->referenced = 1; continue; }   /* undefined reference */
            if (raw.shndx == 0xfff2) {            /* COMMON */
                if (!s->is_common) {
                    s->is_common = 1;
                    s->common_size = raw.size;
                    s->common_align = raw.value ? raw.value : 1;
                } else {
                    if (raw.size > s->common_size) s->common_size = raw.size;
                    if (raw.value > s->common_align) s->common_align = raw.value;
                }
                continue;
            }
            int rank = (bind == 2) ? 2 : 3;
            if (s->is_defined && !s->is_script) {
                int old_rank = (s->bind == 2) ? 2 : 3;
                if (old_rank == 3 && rank == 3)
                    kld_die("multiple definition of '%s': first defined in '%s', also in '%s'",
                            name, s->in ? s->in->name : "?", in->name);
                if (old_rank >= rank) continue;
            }
            s->in = in;
            s->in_sym = si;
            s->bind = bind;
            s->type = type;
            s->other = raw.other;
            s->shndx = raw.shndx;
            s->value = raw.value;
            s->size = raw.size;
            s->is_defined = 1;
            s->is_script = 0;
        }
    }
    /* script-defined symbols */
    for (int t = 0; t < L->script.n_tops; t++) {
        KTop *top = &L->script.tops[t];
        if (top->kind == KT_ASSIGN || top->kind == KT_PROVIDE) {
            KLdSym *s = kld_insert_sym(L, top->sym);
            if (top->kind == KT_ASSIGN) {
                s->is_script = 1;
                s->expr = top->expr;
                s->has_abs_expr = (top->expr && top->expr->kind == KEX_FUNC &&
                                    top->expr->fn == KFN_ABSOLUTE);
                if (top->expr && top->expr->kind == KEX_SYM) {
                    KLdSym *r = kld_find_sym(L, top->expr->sym);
                    if (r && r->is_defined && !r->is_script) s->type = r->type;
                }
            } else {
                /* PROVIDE: only if referenced and not defined */
                if (s->referenced && !s->is_defined && !s->is_script) {
                    s->is_script = 1;
                    s->expr = top->expr;
                    s->has_abs_expr = (top->expr && top->expr->kind == KEX_FUNC &&
                                        top->expr->fn == KFN_ABSOLUTE);
                } else if (!s->is_defined && !s->is_script) {
                    s->provide_only = 1;
                }
            }
        }
        if (top->kind == KT_SECTION && top->sec && !top->sec->is_discard) {
            KOutSec *os = top->sec;
            for (int i = 0; i < os->n_items; i++) {
                KItem *it = &os->items[i];
                if (it->kind != KI_ASSIGN && it->kind != KI_PROVIDE) continue;
                KLdSym *s = kld_insert_sym(L, it->sym);
                if (it->kind == KI_ASSIGN) {
                    s->is_script = 1;
                    s->expr = it->expr;
                    s->has_abs_expr = (it->expr && it->expr->kind == KEX_FUNC &&
                                        it->expr->fn == KFN_ABSOLUTE);
                    if (it->expr && it->expr->kind == KEX_SYM) {
                        KLdSym *r = kld_find_sym(L, it->expr->sym);
                        if (r && r->is_defined && !r->is_script) s->type = r->type;
                    }
                } else if (s->referenced && !s->is_defined && !s->is_script) {
                    s->is_script = 1;
                    s->expr = it->expr;
                    s->has_abs_expr = (it->expr && it->expr->kind == KEX_FUNC &&
                                        it->expr->fn == KFN_ABSOLUTE);
                } else if (!s->is_defined && !s->is_script) {
                    s->provide_only = 1;
                }
            }
        }
    }
}

/* --- section matching --- */
static int kld_pattern_match(const char *pat, const char *name) {
    return kld_glob(pat, name);
}

static int kld_item_matches(KItem *it, const char *name) {
    for (int k = 0; k < it->inp.n_pats; k++) {
        const char *pat = it->inp.pats[k];
        if (!strcmp(pat, "COMMON")) continue;
        if (kld_pattern_match(pat, name)) return 1;
    }
    return 0;
}

static int kld_item_wants_common(KItem *it) {
    for (int k = 0; k < it->inp.n_pats; k++)
        if (!strcmp(it->inp.pats[k], "COMMON")) return 1;
    return 0;
}

static void kld_item_add_ps(KItem *it, KInSec *is) {
    if (it->n_ps == it->cap_ps) {
        it->cap_ps = it->cap_ps ? it->cap_ps * 2 : 16;
        it->ps = (KInSec **)realloc(it->ps, (size_t)it->cap_ps * sizeof(KInSec *));
        if (!it->ps) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    }
    it->ps[it->n_ps++] = is;
}

static void kld_sort_item_ps(KItem *it, int mode) {
    for (int i = 1; i < it->n_ps; i++) {
        KInSec *cur = it->ps[i];
        int j = i - 1;
        while (j >= 0) {
            KInSec *prev = it->ps[j];
            int cmp;
            if (mode == 1) {
                cmp = strcmp(prev->name, cur->name);
            } else {
                if (prev->align != cur->align) cmp = prev->align < cur->align ? 1 : -1;
                else cmp = strcmp(prev->name, cur->name);
            }
            if (cmp <= 0) break;
            it->ps[j + 1] = prev;
            j--;
        }
        it->ps[j + 1] = cur;
    }
}

static int kld_sec_is_special(KInSec *is) {
    if (is->type == 0 || is->type == 2 || is->type == 3 || is->type == 4 ||
        is->type == 5 || is->type == 6 || is->type == 9 || is->type == 17 ||
        is->type == 18)
        return 1;
    if (!strcmp(is->name, ".note.GNU-stack")) return 1;
    return 0;
}

static void kld_match_sections(KLd *L) {
    for (int t = 0; t < L->script.n_tops; t++) {
        KTop *top = &L->script.tops[t];
        if (top->kind != KT_SECTION || !top->sec) continue;
        KOutSec *os = top->sec;
        for (int i = 0; i < os->n_items; i++) {
            KItem *it = &os->items[i];
            if (it->kind != KI_INPUT) continue;
            for (int ii = 0; ii < L->n_ins; ii++) {
                KIn *in = &L->ins[ii];
                for (unsigned si = 1; si < in->nsecs; si++) {
                    KInSec *is = &in->secs[si];
                    if (is->matched || kld_sec_is_special(is)) continue;
                    if (!kld_item_matches(it, is->name)) continue;
                    is->matched = 1;
                    if (os->is_discard) {
                        is->discard = 1;
                        continue;
                    }
                    kld_item_add_ps(it, is);
                }
            }
            if (it->inp.sort == 1 || it->inp.sort == 2)
                kld_sort_item_ps(it, it->inp.sort);
        }
    }
    /* Unmatched sections: drop zero-sized ones; keep real orphans in an
     * appended section per name (GNU ld orphan placement). */
    for (int ii = 0; ii < L->n_ins; ii++) {
        KIn *in = &L->ins[ii];
        for (unsigned si = 1; si < in->nsecs; si++) {
            KInSec *is = &in->secs[si];
            if (is->matched || kld_sec_is_special(is)) continue;
            is->matched = 1;
            if (is->size == 0) { is->discard = 1; continue; }
            KOutSec *os = NULL;
            for (int k = 0; k < L->script.n_secs; k++) {
                KOutSec *c = L->script.secs[k];
                if (!c->is_discard && c->emitted == 2 && !strcmp(c->name, is->name)) { os = c; break; }
            }
            if (!os) {
                os = (KOutSec *)calloc(1, sizeof(*os));
                if (!os) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
                os->name = xstrdup(is->name);
                os->emitted = 2;  /* orphan marker */
                if (!(is->flags & 0x2)) {
                    /* Non-alloc orphan (debug info etc.): GNU ld gives it
                     * address 0 rather than continuing the location counter. */
                    os->has_addr = 1;
                    os->addr_expr = kld_new_expr(KEX_NUM);
                    os->addr_expr->num = 0;
                }
                kld_add_sec(&L->script, os);
                if (L->orphan_warn)
                    fprintf(stderr, "ld: warning: orphan section `%s' from `%s' being placed in section `%s'\n",
                            is->name, in->name, is->name);
            }
            /* add a synthetic item at the end of the section for bookkeeping */
            KItem it;
            memset(&it, 0, sizeof(it));
            it.kind = KI_INPUT;
            it.inp.pats = (char **)malloc(sizeof(char *));
            it.inp.pats[0] = xstrdup(is->name);
            it.inp.n_pats = 1;
            kld_sec_add_item(os, it);
            kld_item_add_ps(&os->items[os->n_items - 1], is);
        }
    }
}

/* --- relocation application --- */
static int kld_sym_addr(KLd *L, int in_idx, uint32_t sym_idx, uint64_t *out) {
    KIn *in = &L->ins[in_idx];
    if (sym_idx == 0) { *out = 0; return 1; }
    if (sym_idx >= in->nsyms) { *out = 0; return 0; }
    KSymRaw raw;
    kld_in_read_sym(in, sym_idx, &raw);
    uint8_t bind = raw.info >> 4;
    uint8_t type = raw.info & 0xf;
    if (bind == 0) {
        if (type == 3) {
            if (raw.shndx == 0) { *out = 0; return 1; }
            if (raw.shndx >= in->nsecs) { *out = raw.value; return 1; }
            KInSec *is = &in->secs[raw.shndx];
            if (!is->out || is->discard) return 0;
            *out = is->out->addr + is->out_off + raw.value;
            return 1;
        }
        if (raw.shndx == 0xfff1) { *out = raw.value; return 1; }
        if (raw.shndx == 0) return 0;
        if (raw.shndx == 0xfff2) return 0;
        if (raw.shndx < in->nsecs) {
            KInSec *is = &in->secs[raw.shndx];
            if (!is->out || is->discard) return 0;
            *out = is->out->addr + is->out_off + raw.value;
            return 1;
        }
        *out = raw.value;
        return 1;
    }
    const char *name = kld_in_sym_name(in, raw.name_off);
    KLdSym *s = kld_find_sym(L, name);
    if (!s) return 0;
    if (s->is_script) {
        if (!s->script_defined) return 0;
        *out = s->script_val;
        return 1;
    }
    if (s->is_defined) return kld_obj_sym_addr(s, out);
    if (s->is_common) { *out = s->common_addr; return 1; }
    if (bind == 2) { *out = 0; return 1; }
    return 0;
}

static void kld_put64(unsigned char *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> (8 * i));
}
static void kld_put32(unsigned char *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (unsigned char)(v >> (8 * i));
}
static void kld_put16(unsigned char *p, uint16_t v) {
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}

static void kld_apply_relocs(KLd *L) {
    for (int ii = 0; ii < L->n_ins; ii++) {
        KIn *in = &L->ins[ii];
        for (unsigned si = 1; si < in->nsecs; si++) {
            KInSec *rs = &in->secs[si];
            if (rs->type != 4 && rs->type != 9) continue;
            if (!rs->data || rs->size == 0) continue;
            uint32_t target = rs->info;
            if (target == 0 || target >= in->nsecs) continue;
            KInSec *ts = &in->secs[target];
            if (!ts->out || ts->discard || ts->out->is_discard) continue;
            KOutSec *os = ts->out;
            if (os->type == 8 || !os->data.data) continue;
            int stride = rs->type == 4 ? 24 : 8;
            for (uint64_t off = 0; off + (uint64_t)stride <= rs->size; off += (uint64_t)stride) {
                const unsigned char *e = rs->data + off;
                uint64_t r_offset;
                uint32_t r_type, r_sym;
                int64_t addend;
                if (in->is64) {
                    r_offset = elf_u64(e);
                    uint64_t r_info = elf_u64(e + 8);
                    addend = (int64_t)elf_u64(e + 16);
                    r_sym = (uint32_t)(r_info >> 32);
                    r_type = (uint32_t)(r_info & 0xffffffffu);
                } else {
                    r_offset = elf_u32(e);
                    uint32_t r_info = elf_u32(e + 4);
                    r_sym = r_info >> 8;
                    r_type = r_info & 0xff;
                    addend = 0;
                }
                if (r_offset + 1 > ts->size)
                    kld_die("relocation offset out of range in '%s'", in->name);
                uint64_t in_loc = ts->out_off + r_offset;
                if (in_loc + 8 > os->data.len && in_loc + 1 > os->data.len)
                    kld_die("relocation outside section '%s'", os->name);
                uint64_t P = os->addr + in_loc;
                uint64_t S = 0;
                if (r_sym != 0 && !kld_sym_addr(L, ii, r_sym, &S)) {
                    KSymRaw rw;
                    kld_in_read_sym(in, r_sym, &rw);
                    const char *nm = kld_in_sym_name(in, rw.name_off);
                    if ((rw.info >> 4) == 2) S = 0;
                    else kld_die("undefined reference to '%s'", nm ? nm : "?");
                }
                if (!in->is64) {
                    /* REL: addend lives in the input bytes */
                    const unsigned char *src = ts->data + r_offset;
                    if (r_type == 1 || r_type == 2 || r_type == 3 || r_type == 4 ||
                        r_type == 9 || r_type == 10) {
                        addend = (int32_t)elf_u32(src);
                    } else if (r_type == 20 || r_type == 21) {
                        addend = (int16_t)elf_u16(src);
                    } else if (r_type == 22 || r_type == 23) {
                        addend = (int8_t)src[0];
                    }
                }
                unsigned char *loc = os->data.data + in_loc;
                if (in->is64) {
                    switch (r_type) {
                    case 0: break;
                    case 1: { uint64_t v = S + (uint64_t)addend; kld_put64(loc, v); break; }
                    case 2: case 4: {
                        int64_t v = (int64_t)S + addend - (int64_t)P;
                        if (v < -2147483648LL || v > 2147483647LL)
                            kld_die("relocation truncated to fit in '%s'", in->name);
                        kld_put32(loc, (uint32_t)(int32_t)v);
                        break;
                    }
                    case 9: case 41: case 42: {
                        /* GOTPCREL: relax `mov r64, [rip+disp]` to `lea r64, [rip+disp]` */
                        if (in_loc >= 2 && loc[-2] == 0x8Bu && (loc[-1] & 0xC7u) == 0x05u) {
                            loc[-2] = 0x8Du;
                            kld_put32(loc, (uint32_t)(int32_t)((int64_t)S + addend - (int64_t)P));
                        } else {
                            kld_die("GOTPCREL relocation at non-relaxable instruction in '%s'", in->name);
                        }
                        break;
                    }
                    case 10: {
                        uint64_t v = S + (uint64_t)addend;
                        if (v > 0xffffffffULL) kld_die("relocation truncated to fit: R_X86_64_32 in '%s'", in->name);
                        kld_put32(loc, (uint32_t)v);
                        break;
                    }
                    case 11: {
                        int64_t v = (int64_t)S + addend;
                        if ((int64_t)(int32_t)v != v)
                            kld_die("relocation truncated to fit: R_X86_64_32S in '%s'", in->name);
                        kld_put32(loc, (uint32_t)(int32_t)v);
                        break;
                    }
                    case 12: { uint64_t v = S + (uint64_t)addend; kld_put16(loc, (uint16_t)v); break; }
                    case 13: { int64_t v = (int64_t)S + addend - (int64_t)P; kld_put16(loc, (uint16_t)(int16_t)v); break; }
                    case 14: { uint64_t v = S + (uint64_t)addend; loc[0] = (unsigned char)v; break; }
                    case 15: { int64_t v = (int64_t)S + addend - (int64_t)P; loc[0] = (unsigned char)(int8_t)v; break; }
                    case 24: { int64_t v = (int64_t)S + addend - (int64_t)P; kld_put64(loc, (uint64_t)v); break; }
                    default:
                        kld_die("unsupported x86-64 relocation type %u in '%s'", r_type, in->name);
                    }
                } else {
                    switch (r_type) {
                    case 0: break;
                    case 1: { uint64_t v = S + (uint64_t)addend; kld_put32(loc, (uint32_t)v); break; }
                    case 2: case 4: {
                        int64_t v = (int64_t)S + addend - (int64_t)P;
                        kld_put32(loc, (uint32_t)(int32_t)v);
                        break;
                    }
                    case 20: { uint64_t v = S + (uint64_t)addend; kld_put16(loc, (uint16_t)v); break; }
                    case 21: { int64_t v = (int64_t)S + addend - (int64_t)P; kld_put16(loc, (uint16_t)(int16_t)v); break; }
                    case 22: { uint64_t v = S + (uint64_t)addend; loc[0] = (unsigned char)v; break; }
                    case 23: { int64_t v = (int64_t)S + addend - (int64_t)P; loc[0] = (unsigned char)(int8_t)v; break; }
                    default:
                        kld_die("unsupported i386 relocation type %u in '%s'", r_type, in->name);
                    }
                }
            }
        }
    }
}

/* --- finalize output sections and script symbols --- */
static uint16_t kld_sec_for_addr(KLd *L, uint64_t v) {
    KOutSec *best = NULL;
    for (int i = 0; i < L->script.n_secs; i++) {
        KOutSec *os = L->script.secs[i];
        if (!os->emitted) continue;
        if (os->size > 0) {
            if (v >= os->addr && v < os->addr + os->size) return (uint16_t)os->index;
        }
    }
    for (int i = 0; i < L->script.n_secs; i++) {
        KOutSec *os = L->script.secs[i];
        if (!os->emitted) continue;
        if (os->addr <= v) best = os;
    }
    return best ? (uint16_t)best->index : 0xfff1;
}

static int kld_expr_has_ref(KExpr *e) {
    if (!e) return 0;
    if (e->kind == KEX_SYM || e->kind == KEX_DOT) return 1;
    if (e->kind == KEX_FUNC && e->fn != KFN_ABSOLUTE) return 1;
    return kld_expr_has_ref(e->a) || kld_expr_has_ref(e->b) || kld_expr_has_ref(e->c);
}

/* ------------------------------------------------------------------ */
/* output symbol table                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t name_off;
    uint8_t info, other;
    uint16_t shndx;
    uint64_t value, size;
} KOutSym;

typedef struct {
    KOutSym *v;
    int n, cap;
    Buf strtab;
    int first_global;
} KOutSymTab;

static uint32_t kld_strtab_add(Buf *b, const char *s) {
    if (!s || !s[0]) return 0;
    uint32_t off = (uint32_t)b->len;
    buf_puts(b, s);
    buf_put(b, "", 1);
    return off;
}

static int kld_osym_add(KOutSymTab *t, const char *name, uint8_t bind, uint8_t type,
                         uint8_t other, uint16_t shndx, uint64_t value, uint64_t size) {
    if (t->n == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 1024;
        t->v = (KOutSym *)realloc(t->v, (size_t)t->cap * sizeof(KOutSym));
        if (!t->v) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    }
    KOutSym *s = &t->v[t->n];
    s->name_off = kld_strtab_add(&t->strtab, name);
    s->info = (uint8_t)((bind << 4) | (type & 0xf));
    s->other = other;
    s->shndx = shndx;
    s->value = value;
    s->size = size;
    return t->n++;
}

typedef struct {
    char *name;
    uint32_t type;
    uint64_t flags;
    uint64_t addr;
    uint64_t size;
    uint32_t link, info;
    uint64_t align, entsize;
    unsigned char *data;
    uint64_t file_off;
    int is_nobits;
    int orig_sec;      /* index into L->script.secs, or -1 */
} KOutSh;

typedef struct {
    KOutSh *v;
    int n, cap;
} KOutShList;

static int kld_sh_add(KOutShList *l) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->v = (KOutSh *)realloc(l->v, (size_t)l->cap * sizeof(KOutSh));
        if (!l->v) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    }
    int idx = l->n++;
    memset(&l->v[idx], 0, sizeof(KOutSh));
    l->v[idx].orig_sec = -1;
    return idx;
}

static int kld_in_has_relocs(KIn *in, unsigned target_shndx) {
    for (unsigned s = 1; s < in->nsecs; s++) {
        KInSec *rs = &in->secs[s];
        if ((rs->type == 4 || rs->type == 9) && rs->info == target_shndx && rs->size > 0)
            return 1;
    }
    return 0;
}

static uint32_t kld_reloc_sym_out(KLd *L, KIn *in, uint32_t rsym) {
    if (rsym == 0 || rsym >= in->nsyms) return 0;
    KSymRaw raw;
    kld_in_read_sym(in, rsym, &raw);
    uint8_t bind = raw.info >> 4;
    uint8_t type = raw.info & 0xf;
    if (bind == 0) {
        if (type == 3) {
            if (raw.shndx < in->nsecs && in->secs[raw.shndx].out) {
                KOutSec *os = in->secs[raw.shndx].out;
                return (uint32_t)os->sym_idx;
            }
            return 0;
        }
        return in->sym_out ? in->sym_out[rsym] : 0;
    }
    const char *name = kld_in_sym_name(in, raw.name_off);
    KLdSym *s = kld_find_sym(L, name);
    return (s && (uint32_t)s->out_idx != 0xffffffffu) ? (uint32_t)s->out_idx : 0;
}

static void kld_append_relocs(KLd *L, KOutSec *os, Buf *out) {
    for (int j = 0; j < os->n_items; j++) {
        KItem *it = &os->items[j];
        if (it->kind != KI_INPUT) continue;
        for (int k = 0; k < it->n_ps; k++) {
            KInSec *ts = it->ps[k];
            KIn *in = ts->in;
            for (unsigned s = 1; s < in->nsecs; s++) {
                KInSec *rs = &in->secs[s];
                if (rs->type != 4 && rs->type != 9) continue;
                if (rs->info != ts->shndx || rs->size == 0 || !rs->data) continue;
                int stride = rs->type == 4 ? 24 : 8;
                for (uint64_t off = 0; off + (uint64_t)stride <= rs->size; off += (uint64_t)stride) {
                    const unsigned char *e = rs->data + off;
                    uint64_t r_offset;
                    uint32_t r_type, r_sym;
                    int64_t addend;
                    if (L->script.is64) {
                        r_offset = elf_u64(e);
                        uint64_t r_info = elf_u64(e + 8);
                        addend = (int64_t)elf_u64(e + 16);
                        r_sym = (uint32_t)(r_info >> 32);
                        r_type = (uint32_t)(r_info & 0xffffffffu);
                    } else {
                        r_offset = elf_u32(e);
                        uint32_t r_info = elf_u32(e + 4);
                        r_sym = r_info >> 8;
                        r_type = r_info & 0xff;
                        addend = 0;
                    }
                    uint64_t roff = os->addr + ts->out_off + r_offset;
                    uint32_t rsym_out = kld_reloc_sym_out(L, in, r_sym);
                    unsigned char ent[24];
                    memset(ent, 0, sizeof(ent));
                    if (L->script.is64) {
                        kld_put64(ent, roff);
                        kld_put64(ent + 8, ((uint64_t)rsym_out << 32) | r_type);
                        kld_put64(ent + 16, (uint64_t)addend);
                        buf_put(out, ent, 24);
                    } else {
                        kld_put32(ent, (uint32_t)roff);
                        kld_put32(ent + 4, (rsym_out << 8) | r_type);
                        buf_put(out, ent, 8);
                    }
                }
            }
        }
    }
}

/* GNU ld fills padding in executable output sections without an explicit
 * fill pattern with NOPs of the recommended lengths (i386 uses repeated
 * 2-byte NOPs, x86-64 uses the 10-byte NOP plus the 1..9-byte table). */
static void kld_fill_nops(unsigned char *buf, uint64_t off, uint64_t len, int is64) {
    static const unsigned char nop64[10][10] = {
        {0},
        {0x90},
        {0x66, 0x90},
        {0x0f, 0x1f, 0x00},
        {0x0f, 0x1f, 0x40, 0x00},
        {0x0f, 0x1f, 0x44, 0x00, 0x00},
        {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00},
        {0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00},
        {0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00},
        {0x66, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00},
    };
    static const unsigned char nop64_10[10] = {
        0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    if (!is64) {
        while (len >= 2) { memcpy(buf + off, "\x66\x90", 2); off += 2; len -= 2; }
        if (len) buf[off] = 0x90;
        return;
    }
    while (len >= 10) {
        memcpy(buf + off, nop64_10, 10);
        off += 10;
        len -= 10;
    }
    if (len) memcpy(buf + off, nop64[len], (size_t)len);
}

static void kld_fill_sec_data(KLd *L) {
    for (int i = 0; i < L->script.n_secs; i++) {
        KOutSec *os = L->script.secs[i];
        if (!os->emitted) continue;
        if (os->type == 8 || os->size == 0) continue;
        unsigned char *buf = (unsigned char *)malloc((size_t)os->size);
        if (!buf) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
        memset(buf, 0, (size_t)os->size);
        if (os->has_fill) {
            unsigned char fp[4];
            fp[0] = (unsigned char)(os->fill & 0xff);
            fp[1] = (unsigned char)((os->fill >> 8) & 0xff);
            fp[2] = (unsigned char)((os->fill >> 16) & 0xff);
            fp[3] = (unsigned char)((os->fill >> 24) & 0xff);
            for (uint64_t o = 0; o < os->size; o++) buf[o] = fp[o & 3];
        }
        int nop_fill = !os->has_fill && (os->flags & 0x4);
        uint64_t filled = 0;
        uint64_t cur = 0;
        for (int j = 0; j < os->n_items; j++) {
            KItem *it = &os->items[j];
            if (it->kind == KI_INPUT) {
                for (int k = 0; k < it->n_ps; k++) {
                    KInSec *is = it->ps[k];
                    uint64_t a = is->align ? is->align : 1;
                    cur = kld_align_up(os->addr + cur, a) - os->addr;
                    if (nop_fill && cur > filled)
                        kld_fill_nops(buf, filled, cur - filled, L->is64);
                    if (is->data && is->size && cur + is->size <= os->size)
                        memcpy(buf + cur, is->data, (size_t)is->size);
                    cur += is->size;
                    filled = cur;
                }
            } else if (it->kind == KI_DATA) {
                unsigned char v[8];
                memset(v, 0, sizeof(v));
                kld_put64(v, it->data_val);
                if (nop_fill && cur > filled)
                    kld_fill_nops(buf, filled, cur - filled, L->is64);
                if (cur + (uint64_t)it->data_size <= os->size)
                    memcpy(buf + cur, v, (size_t)it->data_size);
                cur += (uint64_t)it->data_size;
                filled = cur;
            } else if (it->kind == KI_DOT) {
                uint64_t nd = kld_eval(L, it->expr, os->addr + cur, NULL);
                nd = kld_apply_op(os->addr + cur, nd, it->op);
                if (nd >= os->addr) cur = nd - os->addr; else cur = 0;
            }
        }
        if (nop_fill && os->size > filled)
            kld_fill_nops(buf, filled, os->size - filled, L->is64);
        os->data.data = buf;
        os->data.len = (size_t)os->size;
        os->data.cap = (size_t)os->size;
    }
}

/* --- dynamic sections for -shared (vDSO) --- */
static uint32_t kld_elf_hash(const char *s) {
    uint32_t h = 0;
    for (; *s; s++) {
        h = (h << 4) + (unsigned char)*s;
        uint32_t g = h & 0xf0000000u;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

static uint32_t kld_gnu_hash(const char *s) {
    uint32_t h = 5381;
    for (; *s; s++) h = h * 33 + (unsigned char)*s;
    return h;
}

static KOutSec *kld_out_sec_by_name(KLd *L, const char *name) {
    for (int i = 0; i < L->script.n_secs; i++) {
        KOutSec *os = L->script.secs[i];
        if (!os->is_discard && !strcmp(os->name, name)) return os;
    }
    return NULL;
}

static int kld_dynsec_size_dynsym(KLd *L) { return L->n_dynsyms + 1; }
static int kld_dynsec_size_hash(KLd *L) { return 4 * (L->dyn_nbucket + kld_dynsec_size_dynsym(L)); }
static int kld_dynsec_size_gnuhash(KLd *L) {
    int n = kld_dynsec_size_dynsym(L);
    int chains = n > 1 ? n - 1 : 0;
    return 16 + 8 * L->dyn_bloom_size + 4 * L->dyn_gnu_nbucket + 4 * chains;
}
static int kld_dynsec_size_versym(KLd *L) { return 2 * kld_dynsec_size_dynsym(L); }
static int kld_dynsec_size_verdef(KLd *L) { return 28 * (1 + L->script.n_versions); }
static int kld_dynsec_size_dynamic(KLd *L) { return 16 * (L->dyn_ndyn + 1); }

static void kld_plan_dynamic(KLd *L) {
    if (!L->shared || !L->script.has_versions) return;
    L->dynsyms = NULL;
    L->n_dynsyms = 0;
    int cap = 64;
    L->dynsyms = (KDynSym *)calloc((size_t)cap, sizeof(KDynSym));
    if (!L->dynsyms) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    /* version indices: base = 1, first user version = 2 */
    for (int vi = 0; vi < L->script.n_versions; vi++) {
        KVersion *ver = &L->script.versions[vi];
        for (int pi = 0; pi < ver->n_globals; pi++) {
            const char *pat = ver->globals[pi];
            for (int si = 0; si < L->n_sym_list; si++) {
                KLdSym *s = L->sym_list[si];
                if (!s->is_script && !s->is_defined) continue;
                if (s->is_script && !s->script_defined) continue;
                if (!kld_glob(pat, s->name)) continue;
                int dup = 0;
                for (int k = 0; k < L->n_dynsyms; k++)
                    if (L->dynsyms[k].sym == s) { dup = 1; break; }
                if (dup) continue;
                if (L->n_dynsyms == cap) {
                    cap *= 2;
                    L->dynsyms = (KDynSym *)realloc(L->dynsyms, (size_t)cap * sizeof(KDynSym));
                    if (!L->dynsyms) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
                }
                KDynSym *ds = &L->dynsyms[L->n_dynsyms++];
                memset(ds, 0, sizeof(*ds));
                ds->name = s->name;
                ds->sym = s;
                ds->bind = s->bind ? s->bind : 1;
                ds->type = s->type;
                ds->ver_index = (uint16_t)(2 + vi);
            }
        }
        /* version symbol itself */
        if (L->n_dynsyms == cap) {
            cap *= 2;
            L->dynsyms = (KDynSym *)realloc(L->dynsyms, (size_t)cap * sizeof(KDynSym));
            if (!L->dynsyms) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
        }
        KDynSym *vs = &L->dynsyms[L->n_dynsyms++];
        memset(vs, 0, sizeof(*vs));
        vs->name = ver->name;
        vs->sym = NULL;
        vs->bind = 1;
        vs->type = 1;      /* OBJECT */
        vs->shndx = 0xfff1;
        vs->value = 0;
        vs->ver_index = (uint16_t)(2 + vi);
    }
    int n = kld_dynsec_size_dynsym(L);
    L->dyn_nbucket = n > 1 ? n : 1;
    L->dyn_gnu_nbucket = n > 1 ? (n < 3 ? n : 3) : 1;
    L->dyn_bloom_size = 2;
    L->dyn_bloom_shift = 6;
    L->dyn_ndyn = 0;
    /* count dynamic entries */
    int nent = 0;
    nent++;                                  /* DT_SONAME */
    if (L->symbolic) nent += 2;            /* DT_SYMBOLIC + DT_FLAGS */
    if (L->hash_style & 1) nent++;          /* DT_HASH */
    if (L->hash_style & 2) nent++;          /* DT_GNU_HASH */
    nent += 4;                              /* STRTAB, SYMTAB, STRSZ, SYMENT */
    nent += 2;                              /* VERDEF, VERDEFNUM */
    nent += 1;                              /* VERSYM */
    L->dyn_ndyn = nent;
    /* Set fixed sizes and metadata on dynamic sections */
    struct { const char *name; uint32_t type; uint64_t align; uint32_t entsize; int size; } defs[] = {
        {".hash", 5, 8, 4, kld_dynsec_size_hash(L)},
        {".gnu.hash", 0x6ffffff6, 8, 0, kld_dynsec_size_gnuhash(L)},
        {".dynsym", 11, 8, 24, kld_dynsec_size_dynsym(L) * 24},
        {".dynstr", 3, 1, 0, 0},
        {".gnu.version", 0x6fffffff, 2, 2, kld_dynsec_size_versym(L)},
        {".gnu.version_d", 0x6ffffffd, 8, 0, kld_dynsec_size_verdef(L)},
        {".dynamic", 6, 8, 16, kld_dynsec_size_dynamic(L)},
    };
    /* dynstr: build name offsets */
    buf_put(&L->dynstr, "", 1);
    if (L->soname) L->dyn_soname_off = kld_strtab_add(&L->dynstr, L->soname);
    for (int vi = 0; vi < L->script.n_versions; vi++) {
        L->script.versions[vi].str_off = kld_strtab_add(&L->dynstr, L->script.versions[vi].name);
    }
    for (int i = 0; i < L->n_dynsyms; i++) {
        L->dynsyms[i].name_off = kld_strtab_add(&L->dynstr, L->dynsyms[i].name);
    }
    defs[3].size = (int)L->dynstr.len;
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); i++) {
        KOutSec *os = kld_out_sec_by_name(L, defs[i].name);
        if (!os) {
            os = (KOutSec *)calloc(1, sizeof(*os));
            if (!os) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
            os->name = xstrdup(defs[i].name);
            kld_add_sec(&L->script, os);
        }
        os->is_dynsec = 1;
        os->type = defs[i].type;
        os->flags = (defs[i].type == 6) ? 3 : 2;   /* DYNAMIC is WA, rest A */
        os->align = defs[i].align;
        os->entsize = defs[i].entsize;
        os->size = (uint64_t)defs[i].size;
        os->has_fixed_size = 1;
    }
}

static int kld_build_symtab(KLd *L, KOutSymTab *st, int symtab_index) {
    kld_assign_symbol_sections(L);
    memset(st, 0, sizeof(*st));
    buf_put(&st->strtab, "", 1);
    /* null symbol */
    kld_osym_add(st, "", 0, 0, 0, 0, 0, 0);
    /* section symbols when output carries relocations or is shared */
    int want_sec_syms = L->emit_relocs || L->shared;
    if (want_sec_syms) {
        for (int i = 0; i < L->script.n_secs; i++) {
            KOutSec *os = L->script.secs[i];
            if (!os->emitted) continue;
            os->sym_idx = (uint32_t)kld_osym_add(st, "", 0, 3, 0, (uint16_t)os->index,
                                                  os->addr, 0);
        }
    }
    /* locals */
    for (int ii = 0; ii < L->n_ins; ii++) {
        KIn *in = &L->ins[ii];
        in->sym_out = (uint32_t *)malloc((in->nsyms ? in->nsyms : 1) * sizeof(uint32_t));
        if (!in->sym_out) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
        for (uint32_t si = 0; si < in->nsyms; si++) in->sym_out[si] = 0xffffffffu;
        for (uint32_t si = 1; si < in->nsyms; si++) {
            KSymRaw raw;
            kld_in_read_sym(in, si, &raw);
            uint8_t bind = raw.info >> 4;
            uint8_t type = raw.info & 0xf;
            if (bind != 0) continue;
            const char *name = kld_in_sym_name(in, raw.name_off);
            if (type == 3) {
                if (raw.shndx < in->nsecs && in->secs[raw.shndx].out) {
                    KOutSec *os = in->secs[raw.shndx].out;
                    in->sym_out[si] = os->sym_idx;
                }
                continue;
            }
            if (type == 4) {
                in->sym_out[si] = (uint32_t)kld_osym_add(st, name, 0, 4, 0, 0xfff1, 0, 0);
                continue;
            }
            if (raw.shndx == 0) continue;
            if (raw.shndx == 0xfff1) {
                in->sym_out[si] = (uint32_t)kld_osym_add(st, name, 0, type, raw.other,
                                                          0xfff1, raw.value, raw.size);
                continue;
            }
            if (raw.shndx == 0xfff2) continue;
            if (raw.shndx < in->nsecs) {
                KInSec *is = &in->secs[raw.shndx];
                if (!is->out || is->discard || !is->out->emitted) continue;
                uint64_t v = is->out->addr + is->out_off + raw.value;
                in->sym_out[si] = (uint32_t)kld_osym_add(st, name, 0, type, raw.other,
                                                          (uint16_t)is->out->index, v, raw.size);
            }
        }
    }
    st->first_global = st->n;
    /* globals */
    for (int si = 0; si < L->n_sym_list; si++) {
        KLdSym *s = L->sym_list[si];
        s->out_idx = 0xffffffffu;
        if (s->is_script) {
            if (!s->script_defined) continue;
            uint16_t shndx = s->out_shndx;
            s->out_idx = (uint32_t)kld_osym_add(st, s->name, 1, s->type ? s->type : 0,
                                                  s->other, shndx, s->addr, 0);
        } else if (s->is_defined) {
            uint16_t shndx;
            uint64_t value;
            if (s->shndx == 0xfff1) {
                shndx = 0xfff1;
                value = s->value;
            } else if (s->in && s->shndx < s->in->nsecs && s->in->secs[s->shndx].out &&
                       s->in->secs[s->shndx].out->emitted) {
                KInSec *is = &s->in->secs[s->shndx];
                shndx = (uint16_t)is->out->index;
                value = is->out->addr + is->out_off + s->value;
            } else {
                continue;
            }
            s->out_idx = (uint32_t)kld_osym_add(st, s->name, s->bind, s->type, s->other,
                                                  shndx, value, s->size);
        } else if (s->is_common) {
            uint16_t shndx = kld_sec_for_addr(L, s->common_addr);
            s->out_idx = (uint32_t)kld_osym_add(st, s->name, 1, 0, 0, shndx,
                                                  s->common_addr, s->common_size);
        } else if (s->provide_only) {
            s->out_idx = 0xffffffffu;
        } else if (s->bind == 2) {
            s->out_idx = (uint32_t)kld_osym_add(st, s->name, 2, s->type, s->other,
                                                  0, 0, 0);
        } else if (!L->shared) {
            kld_die("undefined reference to '%s'", s->name);
        }
    }
    (void)symtab_index;
    return 0;
}

static void kld_sort_dynsyms(KLd *L) {
    for (int i = 1; i < L->n_dynsyms; i++) {
        KDynSym cur = L->dynsyms[i];
        uint32_t cb = kld_gnu_hash(cur.name) % (uint32_t)L->dyn_gnu_nbucket;
        uint32_t ch = kld_gnu_hash(cur.name);
        int j = i - 1;
        while (j >= 0) {
            uint32_t pb = kld_gnu_hash(L->dynsyms[j].name) % (uint32_t)L->dyn_gnu_nbucket;
            uint32_t ph = kld_gnu_hash(L->dynsyms[j].name);
            if (pb < cb || (pb == cb && ph <= ch)) break;
            L->dynsyms[j + 1] = L->dynsyms[j];
            j--;
        }
        L->dynsyms[j + 1] = cur;
    }
}

static void kld_fill_dynamic(KLd *L) {
    if (!L->shared || !L->script.has_versions) return;
    kld_sort_dynsyms(L);
    KOutSec *s_hash = kld_out_sec_by_name(L, ".hash");
    KOutSec *s_gnu = kld_out_sec_by_name(L, ".gnu.hash");
    KOutSec *s_dynsym = kld_out_sec_by_name(L, ".dynsym");
    KOutSec *s_dynstr = kld_out_sec_by_name(L, ".dynstr");
    KOutSec *s_versym = kld_out_sec_by_name(L, ".gnu.version");
    KOutSec *s_verdef = kld_out_sec_by_name(L, ".gnu.version_d");
    KOutSec *s_dynamic = kld_out_sec_by_name(L, ".dynamic");
    if (!s_hash || !s_gnu || !s_dynsym || !s_dynstr || !s_versym || !s_verdef || !s_dynamic)
        kld_die("shared link is missing dynamic sections");
    int n = L->n_dynsyms + 1;
    /* dynstr data */
    memcpy(s_dynstr->data.data, L->dynstr.data, L->dynstr.len);
    s_dynstr->data.len = L->dynstr.len;
    /* dynsym */
    unsigned char *dbuf = s_dynsym->data.data;
    memset(dbuf, 0, (size_t)(n * 24));
    for (int i = 0; i < L->n_dynsyms; i++) {
        KDynSym *ds = &L->dynsyms[i];
        uint8_t bind = ds->bind, type = ds->type;
        uint16_t shndx = ds->shndx;
        uint64_t value = ds->value, size = 0;
        if (ds->sym) {
            KLdSym *s = ds->sym;
            bind = s->bind ? s->bind : 1;
            type = s->type;
            value = s->addr;
            size = s->size;
            if (s->is_script) shndx = s->out_shndx;
            else if (s->shndx == 0xfff1) shndx = 0xfff1;
            else if (s->in && s->shndx < s->in->nsecs && s->in->secs[s->shndx].out)
                shndx = (uint16_t)s->in->secs[s->shndx].out->index;
            else shndx = 0;
        }
        unsigned char *e = dbuf + (size_t)(i + 1) * 24;
        kld_put32(e, ds->name_off);
        e[4] = (unsigned char)((bind << 4) | (type & 0xf));
        e[5] = 0;
        kld_put16(e + 6, shndx);
        kld_put64(e + 8, value);
        kld_put64(e + 16, size);
        ds->shndx = shndx;
        ds->value = value;
    }
    /* SysV hash */
    {
        int nb = L->dyn_nbucket;
        unsigned char *hb = s_hash->data.data;
        uint32_t *buckets = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
        uint32_t *chains = (uint32_t *)calloc((size_t)n, sizeof(uint32_t));
        for (int i = 1; i < n; i++) {
            const char *nm = L->dynsyms[i - 1].name;
            uint32_t b = kld_elf_hash(nm) % (uint32_t)nb;
            chains[i] = buckets[b];
            buckets[b] = (uint32_t)i;
        }
        kld_put32(hb, (uint32_t)nb);
        kld_put32(hb + 4, (uint32_t)n);
        for (int i = 0; i < nb; i++) kld_put32(hb + 8 + 4 * i, buckets[i]);
        for (int i = 0; i < n; i++) kld_put32(hb + 8 + 4 * nb + 4 * i, chains[i]);
        free(buckets);
        free(chains);
    }
    /* GNU hash */
    {
        int nb = L->dyn_gnu_nbucket;
        int bs = L->dyn_bloom_size;
        int shift = L->dyn_bloom_shift;
        unsigned char *gb = s_gnu->data.data;
        uint64_t *bloom = (uint64_t *)calloc((size_t)bs, sizeof(uint64_t));
        uint32_t *buckets = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
        uint32_t *hashes = (uint32_t *)calloc((size_t)n, sizeof(uint32_t));
        for (int i = 1; i < n; i++) {
            uint32_t h = kld_gnu_hash(L->dynsyms[i - 1].name);
            hashes[i] = h;
            bloom[(h / 64) % (uint32_t)bs] |= (1ULL << (h % 64)) | (1ULL << ((h >> shift) % 64));
        }
        /* dynsyms are sorted by bucket; build runs */
        int i = 1;
        while (i < n) {
            uint32_t b = hashes[i] % (uint32_t)nb;
            uint32_t first = (uint32_t)i;
            buckets[b] = first;
            while (i < n && hashes[i] % (uint32_t)nb == b) i++;
            /* symbols [first, i) are in this bucket; mark last */
            for (int k = (int)first; k < i; k++) {
                uint32_t h = hashes[k];
                uint32_t chain = (h & ~1u) | (k == i - 1 ? 1u : 0u);
                kld_put32(gb + 16 + 8 * bs + 4 * nb + 4 * (k - 1), chain);
            }
        }
        kld_put32(gb, (uint32_t)nb);
        kld_put32(gb + 4, 1);             /* symoffset */
        kld_put32(gb + 8, (uint32_t)bs);
        kld_put32(gb + 12, (uint32_t)shift);
        for (int k = 0; k < bs; k++) kld_put64(gb + 16 + 8 * k, bloom[k]);
        for (int k = 0; k < nb; k++) kld_put32(gb + 16 + 8 * bs + 4 * k, buckets[k]);
        free(bloom);
        free(buckets);
        free(hashes);
    }
    /* versym */
    {
        unsigned char *vb = s_versym->data.data;
        for (int i = 0; i < n; i++) kld_put16(vb + 2 * i, i == 0 ? 0 : L->dynsyms[i - 1].ver_index);
    }
    /* verdef */
    {
        unsigned char *vd = s_verdef->data.data;
        size_t off = 0;
        int nver = L->script.n_versions;
        /* base entry: VER_FLG_BASE, soname */
        const char *base_name = L->soname ? L->soname : (nver ? L->script.versions[0].name : "");
        uint32_t base_off = L->soname ? L->dyn_soname_off : L->script.versions[0].str_off;
        kld_put16(vd + off, 1); kld_put16(vd + off + 2, 1);
        kld_put16(vd + off + 4, 1); kld_put16(vd + off + 6, 1);
        kld_put32(vd + off + 8, kld_elf_hash(base_name));
        kld_put32(vd + off + 12, 20);
        kld_put32(vd + off + 16, 28);
        kld_put32(vd + off + 20, base_off);
        kld_put32(vd + off + 24, 0);
        off += 28;
        for (int v = 0; v < nver; v++) {
            KVersion *ver = &L->script.versions[v];
            kld_put16(vd + off, 1); kld_put16(vd + off + 2, 0);
            kld_put16(vd + off + 4, (uint16_t)(2 + v)); kld_put16(vd + off + 6, 1);
            kld_put32(vd + off + 8, kld_elf_hash(ver->name));
            kld_put32(vd + off + 12, 20);
            kld_put32(vd + off + 16, (v + 1 == nver) ? 0 : 28);
            kld_put32(vd + off + 20, ver->str_off);
            kld_put32(vd + off + 24, 0);
            off += 28;
        }
    }
    /* dynamic */
    {
        unsigned char *dd = s_dynamic->data.data;
        int k = 0;
        #define KLD_DT(tag, val) do { \
            kld_put64(dd + 16 * k, (uint64_t)(tag)); \
            kld_put64(dd + 16 * k + 8, (uint64_t)(val)); k++; } while (0)
        KLD_DT(14, L->dyn_soname_off);          /* DT_SONAME */
        if (L->symbolic) KLD_DT(16, 0);         /* DT_SYMBOLIC */
        if (L->hash_style & 1) KLD_DT(4, s_hash->addr);       /* DT_HASH */
        if (L->hash_style & 2) KLD_DT(0x6ffffef5, s_gnu->addr); /* DT_GNU_HASH */
        KLD_DT(5, s_dynstr->addr);              /* DT_STRTAB */
        KLD_DT(6, s_dynsym->addr);              /* DT_SYMTAB */
        KLD_DT(10, L->dynstr.len);              /* DT_STRSZ */
        KLD_DT(11, 24);                          /* DT_SYMENT */
        KLD_DT(0x6ffffffc, s_verdef->addr);     /* DT_VERDEF */
        KLD_DT(0x6ffffffd, 1 + L->script.n_versions); /* DT_VERDEFNUM */
        if (L->symbolic) KLD_DT(30, 2);         /* DT_FLAGS = DF_SYMBOLIC */
        KLD_DT(0x6ffffff0, s_versym->addr);     /* DT_VERSYM */
        KLD_DT(0, 0);                            /* DT_NULL */
        #undef KLD_DT
        L->dyn_written = k;
    }
}

typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
    uint64_t vmin, vmax, lmin;
    int has_secs;
    int filehdr, phdrs_hdr;
} KOutPhdr;

static int kld_phdr_by_name(KScript *sc, const char *name) {
    for (int i = 0; i < sc->n_phdrs; i++)
        if (!strcmp(sc->phdrs[i].name, name)) return i;
    return -1;
}

static void kld_write_output(KLd *L) {
    KScript *sc = &L->script;
    int is64 = sc->is64;
    int header_size = is64 ? 64 : 52;
    int phdr_size = is64 ? 56 : 32;
    int shdr_size = is64 ? 64 : 40;

    /* 1. build section header list: null, regular sections with reloc
     * sections interleaved after their target */
    KOutShList osh = {0};
    kld_sh_add(&osh);
    int *reloc_sh = (int *)malloc((size_t)(sc->n_secs ? sc->n_secs : 1) * sizeof(int));
    if (!reloc_sh) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    for (int i = 0; i < sc->n_secs; i++) {
        KOutSec *os = sc->secs[i];
        reloc_sh[i] = -1;
        if (!os->emitted) continue;
        os->index = osh.n;
        int si = kld_sh_add(&osh);
        KOutSh *sh = &osh.v[si];
        sh->name = os->name;
        sh->type = os->type;
        sh->flags = os->flags;
        sh->addr = os->addr;
        sh->size = os->size;
        sh->align = os->align ? os->align : 1;
        sh->entsize = os->entsize;
        sh->is_nobits = (os->type == 8);
        sh->data = (os->type == 8) ? NULL : os->data.data;
        sh->orig_sec = i;
        if (L->emit_relocs) {
            int has = 0;
            for (int j = 0; j < os->n_items && !has; j++) {
                KItem *it = &os->items[j];
                if (it->kind != KI_INPUT) continue;
                for (int k = 0; k < it->n_ps; k++)
                    if (kld_in_has_relocs(it->ps[k]->in, it->ps[k]->shndx)) { has = 1; break; }
            }
            if (has) {
                int ri = kld_sh_add(&osh);
                KOutSh *rsh = &osh.v[ri];
                char nm[512];
                snprintf(nm, sizeof(nm), "%s%s", is64 ? ".rela" : ".rel", os->name);
                rsh->name = xstrdup(nm);
                rsh->type = is64 ? 4u : 9u;
                rsh->flags = 0x40;   /* SHF_INFO_LINK */
                rsh->info = (uint32_t)os->index;
                rsh->align = is64 ? 8 : 4;
                rsh->entsize = is64 ? 24 : 8;
                rsh->orig_sec = -1;
                reloc_sh[i] = ri;
            }
        }
    }
    int symtab_index = osh.n;
    int strtab_index = symtab_index + 1;
    int shstrtab_index = symtab_index + 2;

    /* 2. symbol table */
    KOutSymTab st;
    kld_build_symtab(L, &st, symtab_index);

    /* 3. relocation section contents */
    for (int i = 0; i < sc->n_secs; i++) {
        if (reloc_sh[i] < 0) continue;
        Buf rb = {0};
        kld_append_relocs(L, sc->secs[i], &rb);
        KOutSh *rsh = &osh.v[reloc_sh[i]];
        rsh->data = rb.data;
        rsh->size = rb.len;
        rsh->link = (uint32_t)symtab_index;
    }

    /* 4. dynamic sections (vDSO) */
    kld_fill_dynamic(L);
    if (L->shared && sc->has_versions) {
        KOutSec *s_hash = kld_out_sec_by_name(L, ".hash");
        KOutSec *s_gnu = kld_out_sec_by_name(L, ".gnu.hash");
        KOutSec *s_dynsym = kld_out_sec_by_name(L, ".dynsym");
        KOutSec *s_dynstr = kld_out_sec_by_name(L, ".dynstr");
        KOutSec *s_versym = kld_out_sec_by_name(L, ".gnu.version");
        KOutSec *s_verdef = kld_out_sec_by_name(L, ".gnu.version_d");
        KOutSec *s_dynamic = kld_out_sec_by_name(L, ".dynamic");
        if (s_hash && s_dynsym) osh.v[s_hash->index].link = (uint32_t)s_dynsym->index;
        if (s_gnu && s_dynsym) osh.v[s_gnu->index].link = (uint32_t)s_dynsym->index;
        if (s_dynsym && s_dynstr) {
            osh.v[s_dynsym->index].link = (uint32_t)s_dynstr->index;
            osh.v[s_dynsym->index].info = 1;
        }
        if (s_versym && s_dynsym) osh.v[s_versym->index].link = (uint32_t)s_dynsym->index;
        if (s_verdef && s_dynstr) {
            osh.v[s_verdef->index].link = (uint32_t)s_dynstr->index;
            osh.v[s_verdef->index].info = (uint32_t)(1 + sc->n_versions);
        }
        if (s_dynamic && s_dynstr) osh.v[s_dynamic->index].link = (uint32_t)s_dynstr->index;
    }

    /* 5. append symtab, strtab, shstrtab */
    {
        int si = kld_sh_add(&osh);
        KOutSh *sh = &osh.v[si];
        sh->name = xstrdup(".symtab");
        sh->type = 2;
        sh->link = (uint32_t)strtab_index;
        sh->info = (uint32_t)st.first_global;
        sh->align = is64 ? 8 : 4;
        sh->entsize = is64 ? 24 : 16;
        Buf sb = {0};
        for (int k = 0; k < st.n; k++) {
            KOutSym *sym = &st.v[k];
            unsigned char ent[24];
            memset(ent, 0, sizeof(ent));
            if (is64) {
                kld_put32(ent, sym->name_off);
                ent[4] = sym->info;
                ent[5] = sym->other;
                kld_put16(ent + 6, sym->shndx);
                kld_put64(ent + 8, sym->value);
                kld_put64(ent + 16, sym->size);
                buf_put(&sb, ent, 24);
            } else {
                kld_put32(ent, sym->name_off);
                kld_put32(ent + 4, (uint32_t)sym->value);
                kld_put32(ent + 8, (uint32_t)sym->size);
                ent[12] = sym->info;
                ent[13] = sym->other;
                kld_put16(ent + 14, sym->shndx);
                buf_put(&sb, ent, 16);
            }
        }
        sh->data = sb.data;
        sh->size = sb.len;
        sh->orig_sec = -1;

        si = kld_sh_add(&osh);
        sh = &osh.v[si];
        sh->name = xstrdup(".strtab");
        sh->type = 3;
        sh->align = 1;
        sh->data = st.strtab.data;
        sh->size = st.strtab.len;
        sh->orig_sec = -1;

        si = kld_sh_add(&osh);
        sh = &osh.v[si];
        sh->name = xstrdup(".shstrtab");
        sh->type = 3;
        sh->align = 1;
        sh->orig_sec = -1;
    }
    /* shstrtab */
    Buf shstr = {0};
    buf_put(&shstr, "", 1);
    uint32_t *sh_name_off = (uint32_t *)calloc((size_t)osh.n, sizeof(uint32_t));
    if (!sh_name_off) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    for (int i = 1; i < osh.n; i++) {
        if (osh.v[i].name && osh.v[i].name[0])
            sh_name_off[i] = kld_strtab_add(&shstr, osh.v[i].name);
    }
    osh.v[osh.n - 1].data = shstr.data;
    osh.v[osh.n - 1].size = shstr.len;

    /* 6. program headers */
    KOutPhdr ph[16];
    memset(ph, 0, sizeof(ph));
    int nph = 0;
    uint32_t *sh_phmask = (uint32_t *)calloc((size_t)osh.n, sizeof(uint32_t));
    if (!sh_phmask) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    if (sc->n_phdrs > 0) {
        if (sc->n_phdrs > 16) kld_die("too many program headers");
        for (int i = 0; i < sc->n_phdrs; i++) {
            KPhdr *sp = &sc->phdrs[i];
            ph[nph].type = sp->type;
            ph[nph].flags = sp->has_flags ? sp->flags : 0;
            ph[nph].align = sp->type == 1 ? (uint64_t)L->max_page_size
                            : sp->type == 2 ? 8 : sp->type == 4 ? 4 : 8;
            ph[nph].filehdr = sp->filehdr;
            ph[nph].phdrs_hdr = sp->phdrs;
            nph++;
        }
        for (int si = 1; si < osh.n; si++) {
            KOutSh *sh = &osh.v[si];
            if (sh->orig_sec < 0) continue;
            KOutSec *os = sc->secs[sh->orig_sec];
            for (int k = 0; k < os->n_phdr_names; k++) {
                int pi = kld_phdr_by_name(sc, os->phdr_names[k]);
                if (pi < 0) kld_die("unknown program header '%s'", os->phdr_names[k]);
                sh_phmask[si] |= (1u << pi);
            }
        }
        /* explicit ranges for PT_LOAD */
        for (int p = 0; p < nph; p++) {
            if (ph[p].type != 1) continue;
            ph[p].vmin = UINT64_MAX;
            for (int si = 1; si < osh.n; si++) {
                if (!(sh_phmask[si] & (1u << p))) continue;
                if (osh.v[si].orig_sec < 0 || osh.v[si].size == 0) continue;
                uint64_t a = osh.v[si].addr, b = a + osh.v[si].size;
                if (a < ph[p].vmin) ph[p].vmin = a;
                if (b > ph[p].vmax) ph[p].vmax = b;
                ph[p].has_secs = 1;
            }
        }
        int last_load = -1;
        for (int si = 1; si < osh.n; si++) {
            KOutSh *sh = &osh.v[si];
            if (sh->orig_sec < 0) continue;
            uint32_t load_bits = 0;
            for (int p = 0; p < nph; p++) if (ph[p].type == 1) load_bits |= (1u << p);
            if (sh_phmask[si] & load_bits) {
                for (int p = 0; p < nph; p++)
                    if (ph[p].type == 1 && (sh_phmask[si] & (1u << p))) { last_load = p; break; }
                continue;
            }
            if (!(sh->flags & 0x2) || sh->size == 0) continue;
            int chosen = -1;
            for (int p = 0; p < nph; p++) {
                if (ph[p].type != 1 || !ph[p].has_secs) continue;
                if (sh->addr >= ph[p].vmin && sh->addr < ph[p].vmax) { chosen = p; break; }
            }
            if (chosen < 0) chosen = last_load;
            if (chosen < 0) {
                for (int p = 0; p < nph; p++) if (ph[p].type == 1) { chosen = p; break; }
            }
            if (chosen >= 0) sh_phmask[si] |= (1u << chosen);
        }
    } else {
        /* synthesize PT_LOAD segments like GNU ld: separate code/data for
         * ELF64, one merged segment for ELF32 */
        int groups[2] = {-1, -1};
        for (int si = 1; si < osh.n; si++) {
            KOutSh *sh = &osh.v[si];
            if (sh->orig_sec < 0 || !(sh->flags & 0x2) || sh->size == 0) continue;
            int grp = (is64 && (sh->flags & 1)) ? 1 : 0;
            if (groups[grp] < 0) {
                if (nph >= 16) kld_die("too many synthesized program headers");
                memset(&ph[nph], 0, sizeof(ph[nph]));
                ph[nph].type = 1;
                ph[nph].flags = 4;   /* PF_R */
                ph[nph].align = (uint64_t)L->max_page_size;
                groups[grp] = nph++;
            }
            sh_phmask[si] |= (1u << groups[grp]);
            if (sh->flags & 4) ph[groups[grp]].flags |= 1;   /* PF_X */
            if (sh->flags & 1) ph[groups[grp]].flags |= 2;   /* PF_W */
        }
        if (nph < 16) {
            ph[nph].type = 0x6474e551;   /* PT_GNU_STACK */
            ph[nph].flags = L->noexecstack ? 6 : 7;
            ph[nph].align = 16;
            nph++;
        }
    }
    int header_end = header_size + nph * phdr_size;
    /* compute PT_LOAD vaddr/lma ranges and file offsets in vaddr order */
    {
        int order[16], nload = 0;
        for (int p = 0; p < nph; p++) {
            if (ph[p].type != 1) continue;
            uint64_t vmin = UINT64_MAX, vmax = 0, lmin = UINT64_MAX;
            int cnt = 0;
            for (int si = 1; si < osh.n; si++) {
                KOutSh *sh = &osh.v[si];
                if (!(sh_phmask[si] & (1u << p))) continue;
                if (sh->orig_sec < 0 || sh->size == 0) continue;
                KOutSec *os = sc->secs[sh->orig_sec];
                if (sh->addr < vmin) vmin = sh->addr;
                if (sh->addr + sh->size > vmax) vmax = sh->addr + sh->size;
                if (os->lma < lmin) lmin = os->lma;
                cnt++;
            }
            if (!cnt) continue;
            ph[p].vaddr = vmin;
            ph[p].paddr = lmin;
            ph[p].memsz = vmax - vmin;
            order[nload++] = p;
        }
        for (int a = 1; a < nload; a++) {
            int cur = order[a];
            int b = a - 1;
            while (b >= 0 && ph[order[b]].vaddr > ph[cur].vaddr) { order[b + 1] = order[b]; b--; }
            order[b + 1] = cur;
        }
        uint64_t prev_end = (uint64_t)header_end;
        for (int a = 0; a < nload; a++) {
            int p = order[a];
            uint64_t ps = ph[p].align ? ph[p].align : 1;
            uint64_t off;
            if (ph[p].filehdr || ph[p].phdrs_hdr) {
                /* FILEHDR/PHDRS: the ELF header and program headers are
                 * mapped at the start of the segment. */
                uint64_t old_vaddr = ph[p].vaddr;
                uint64_t new_vaddr = (old_vaddr / ps) * ps;
                ph[p].paddr = new_vaddr + (ph[p].paddr - old_vaddr);
                ph[p].vaddr = new_vaddr;
                ph[p].memsz += old_vaddr - new_vaddr;
                off = 0;
            } else {
                uint64_t want = ph[p].vaddr % ps;
                off = (prev_end / ps) * ps + want;
                if (off < prev_end) off += ps;
                if (off < (uint64_t)header_end)
                    off += ((uint64_t)header_end - off + ps - 1) / ps * ps;
            }
            ph[p].offset = off;
            uint64_t fend = 0;
            for (int si = 1; si < osh.n; si++) {
                KOutSh *sh = &osh.v[si];
                if (!(sh_phmask[si] & (1u << p))) continue;
                if (sh->orig_sec < 0) continue;
                if (sh->is_nobits) {
                    sh->file_off = 0;   /* filled below once filesz known */
                } else {
                    sh->file_off = off + (sh->addr - ph[p].vaddr);
                    if (sh->size && sh->addr + sh->size > ph[p].vaddr + fend)
                        fend = sh->addr + sh->size - ph[p].vaddr;
                }
            }
            ph[p].filesz = fend;
            for (int si = 1; si < osh.n; si++) {
                KOutSh *sh = &osh.v[si];
                if (!(sh_phmask[si] & (1u << p))) continue;
                if (sh->orig_sec < 0) continue;
                if (sh->is_nobits) sh->file_off = off + ph[p].filesz;
            }
            prev_end = off + ph[p].filesz;
        }
        /* non-LOAD phdrs */
        for (int p = 0; p < nph; p++) {
            if (ph[p].type == 1) continue;
            uint64_t vmin = UINT64_MAX, vmax = 0, fmin = UINT64_MAX;
            int cnt = 0;
            for (int si = 1; si < osh.n; si++) {
                KOutSh *sh = &osh.v[si];
                if (!(sh_phmask[si] & (1u << p))) continue;
                if (sh->orig_sec < 0 || sh->size == 0) continue;
                if (sh->addr < vmin) vmin = sh->addr;
                if (sh->addr + sh->size > vmax) vmax = sh->addr + sh->size;
                if (sh->file_off < fmin) fmin = sh->file_off;
                cnt++;
            }
            if (!cnt) {
                ph[p].offset = ph[p].vaddr = ph[p].paddr = ph[p].filesz = ph[p].memsz = 0;
            } else {
                ph[p].vaddr = ph[p].paddr = vmin;
                ph[p].offset = fmin;
                ph[p].filesz = ph[p].memsz = vmax - vmin;
            }
        }
        /* non-loadable sections (debug, symtab/strtab/shstrtab) after
         * loadable file data */
        for (int si = 1; si < osh.n; si++) {
            KOutSh *sh = &osh.v[si];
            if (sh_phmask[si] != 0) continue;
            if (sh->size == 0) { sh->file_off = prev_end; continue; }
            uint64_t a = sh->align ? sh->align : 1;
            prev_end = kld_align_up(prev_end, a);
            sh->file_off = prev_end;
            if (!sh->is_nobits) prev_end += sh->size;
        }
        L->file_end = prev_end;
    }
    /* 7. layout section headers */
    uint64_t shoff = kld_align_up(L->file_end, 8);
    uint64_t total = shoff + (uint64_t)osh.n * (uint64_t)shdr_size;
    unsigned char *out = (unsigned char *)calloc((size_t)total ? (size_t)total : 1, 1);
    if (!out) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
    /* ELF header */
    uint16_t etype = (uint16_t)((L->shared || L->pie) ? 3 : 2);
    out[0] = 0x7f; out[1] = 'E'; out[2] = 'L'; out[3] = 'F';
    out[4] = is64 ? 2 : 1;
    out[5] = 1;
    out[6] = 1;
    uint64_t entry = 0;
    if (sc->entry) {
        KLdSym *es = kld_find_sym(L, sc->entry);
        if (es) entry = es->addr;
    }
    if (is64) {
        elf_put_u16(out + 16, etype);
        elf_put_u16(out + 18, (uint16_t)L->machine);
        elf_put_u32(out + 20, 1);
        elf_put_u64(out + 24, entry);
        elf_put_u64(out + 32, 64);
        elf_put_u64(out + 40, shoff);
        elf_put_u32(out + 48, 0);
        elf_put_u16(out + 52, 64);
        elf_put_u16(out + 54, (uint16_t)phdr_size);
        elf_put_u16(out + 56, (uint16_t)nph);
        elf_put_u16(out + 58, (uint16_t)shdr_size);
        elf_put_u16(out + 60, (uint16_t)osh.n);
        elf_put_u16(out + 62, (uint16_t)shstrtab_index);
    } else {
        elf_put_u16(out + 16, etype);
        elf_put_u16(out + 18, (uint16_t)L->machine);
        elf_put_u32(out + 20, 1);
        elf_put_u32(out + 24, (uint32_t)entry);
        elf_put_u32(out + 28, 52);
        elf_put_u32(out + 32, (uint32_t)shoff);
        elf_put_u32(out + 36, 0);
        elf_put_u16(out + 40, 52);
        elf_put_u16(out + 42, (uint16_t)phdr_size);
        elf_put_u16(out + 44, (uint16_t)nph);
        elf_put_u16(out + 46, (uint16_t)shdr_size);
        elf_put_u16(out + 48, (uint16_t)osh.n);
        elf_put_u16(out + 50, (uint16_t)shstrtab_index);
    }
    /* program headers */
    for (int p = 0; p < nph; p++) {
        unsigned char *phb = out + (is64 ? 64 : 52) + (uint64_t)p * (uint64_t)phdr_size;
        if (is64) {
            elf_put_u32(phb + 0, ph[p].type);
            elf_put_u32(phb + 4, ph[p].flags);
            elf_put_u64(phb + 8, ph[p].offset);
            elf_put_u64(phb + 16, ph[p].vaddr);
            elf_put_u64(phb + 24, ph[p].paddr);
            elf_put_u64(phb + 32, ph[p].filesz);
            elf_put_u64(phb + 40, ph[p].memsz);
            elf_put_u64(phb + 48, ph[p].align);
        } else {
            elf_put_u32(phb + 0, ph[p].type);
            elf_put_u32(phb + 4, (uint32_t)ph[p].offset);
            elf_put_u32(phb + 8, (uint32_t)ph[p].vaddr);
            elf_put_u32(phb + 12, (uint32_t)ph[p].paddr);
            elf_put_u32(phb + 16, (uint32_t)ph[p].filesz);
            elf_put_u32(phb + 20, (uint32_t)ph[p].memsz);
            elf_put_u32(phb + 24, ph[p].flags);
            elf_put_u32(phb + 28, (uint32_t)ph[p].align);
        }
    }
    /* section contents */
    for (int i = 0; i < osh.n; i++) {
        KOutSh *sh = &osh.v[i];
        if (!sh->data || !sh->size || sh->is_nobits) continue;
        if (sh->file_off + sh->size > total) kld_die("section '%s' extends past end of output", sh->name ? sh->name : "?");
        memcpy(out + sh->file_off, sh->data, (size_t)sh->size);
    }
    /* section headers */
    for (int i = 0; i < osh.n; i++) {
        KOutSh *sh = &osh.v[i];
        unsigned char *h = out + shoff + (uint64_t)i * (uint64_t)shdr_size;
        if (is64) {
            elf_put_u32(h + 0, sh_name_off[i]);
            elf_put_u32(h + 4, sh->type);
            elf_put_u64(h + 8, sh->flags);
            elf_put_u64(h + 16, sh->addr);
            elf_put_u64(h + 24, sh->file_off);
            elf_put_u64(h + 32, sh->size);
            elf_put_u32(h + 40, sh->link);
            elf_put_u32(h + 44, sh->info);
            elf_put_u64(h + 48, sh->align);
            elf_put_u64(h + 56, sh->entsize);
        } else {
            elf_put_u32(h + 0, sh_name_off[i]);
            elf_put_u32(h + 4, sh->type);
            elf_put_u32(h + 8, (uint32_t)sh->flags);
            elf_put_u32(h + 12, (uint32_t)sh->addr);
            elf_put_u32(h + 16, (uint32_t)sh->file_off);
            elf_put_u32(h + 20, (uint32_t)sh->size);
            elf_put_u32(h + 24, sh->link);
            elf_put_u32(h + 28, sh->info);
            elf_put_u32(h + 32, (uint32_t)sh->align);
            elf_put_u32(h + 36, (uint32_t)sh->entsize);
        }
    }
    /* 8. build-id */
    if (L->build_id && L->build_id_isec) {
        KInSec *bi = L->build_id_isec;
        if (bi->out) {
            uint64_t pos = osh.v[bi->out->index].file_off + bi->out_off + 16;
            unsigned char digest[20];
            sha1_compute(out, (size_t)total, digest);
            memcpy(out + pos, digest, 20);
        }
    }
    {
        Elf chk;
        if (elf_open(&chk, out, (size_t)total) != 0)
            kld_die("internal error: produced output is not a valid ELF file (total=%llu shoff=%llu nsh=%d type=%u ent=%u)",
                    (unsigned long long)total, (unsigned long long)shoff, osh.n,
                    (unsigned)elf_u16(out + 16), (unsigned)elf_u16(out + 18));
    }
    int rc = write_whole(L->output_path, out, (size_t)total);
    free(out);
    if (rc != 0) kld_die("cannot write '%s'", L->output_path);
#ifndef _WIN32
    {
        mode_t um = umask(0);
        umask(um);
        (void)chmod(L->output_path, (mode_t)(0777 & ~um));
    }
#endif
}


/* --- layout passes --- */
static uint64_t kld_layout_section(KLd *L, KOutSec *os, uint64_t dot, int *changed) {
    if (os->is_discard) return dot;
    uint64_t align = os->align ? os->align : 1;
    for (int j = 0; j < os->n_items; j++) {
        KItem *it = &os->items[j];
        if (it->kind != KI_INPUT) continue;
        for (int k = 0; k < it->n_ps; k++)
            if (it->ps[k]->align > align) align = it->ps[k]->align;
    }
    if (os->align_expr) {
        uint64_t a = kld_eval(L, os->align_expr, dot, NULL);
        if (a > align) align = a;
    }
    if (align & (align - 1)) kld_die("section '%s' alignment %llu is not a power of two",
                                      os->name, (unsigned long long)align);
    uint64_t addr = dot;
    if (os->has_addr) addr = kld_eval(L, os->addr_expr, dot, NULL);
    if (align > 1) addr = kld_align_up(addr, align);
    if (os->addr != addr) *changed = 1;
    os->addr = addr;
    os->align = align;
    os->lma = os->at_expr ? kld_eval(L, os->at_expr, addr, NULL) : addr;
    uint64_t cur = 0;
    for (int j = 0; j < os->n_items; j++) {
        KItem *it = &os->items[j];
        if (it->kind == KI_INPUT) {
            if (kld_item_wants_common(it)) {
                for (int si = 0; si < L->n_sym_list; si++) {
                    KLdSym *sy = L->sym_list[si];
                    if (!sy->is_common || sy->is_defined || sy->is_script) continue;
                    uint64_t a = sy->common_align ? sy->common_align : 1;
                    cur = kld_align_up(addr + cur, a) - addr;
                    sy->common_off = cur;
                    sy->common_addr = addr + cur;
                    cur += sy->common_size;
                }
            }
            for (int k = 0; k < it->n_ps; k++) {
                KInSec *is = it->ps[k];
                uint64_t a = is->align ? is->align : 1;
                cur = kld_align_up(addr + cur, a) - addr;
                is->out = os;
                is->out_off = cur;
                is->placed = 1;
                cur += is->size;
            }
        } else if (it->kind == KI_DATA) {
            it->data_val = kld_eval(L, it->expr, addr + cur, NULL);
            cur += (uint64_t)it->data_size;
        } else if (it->kind == KI_DOT) {
            uint64_t v = kld_eval(L, it->expr, addr + cur, NULL);
            uint64_t nd = kld_apply_op(addr + cur, v, it->op);
            cur = nd >= addr ? nd - addr : 0;
        } else if (it->kind == KI_ASSIGN) {
            KLdSym *sy = kld_find_sym(L, it->sym);
            if (sy) {
                uint64_t v = kld_eval(L, it->expr, addr + cur, NULL);
                if (it->op) v = kld_apply_op(sy->script_defined ? sy->script_val : 0, v, it->op);
                if (!sy->script_defined || sy->script_val != v) *changed = 1;
                sy->script_val = v;
                sy->script_defined = 1;
            }
        } else if (it->kind == KI_PROVIDE) {
            KLdSym *sy = kld_find_sym(L, it->sym);
            if (sy && !sy->is_defined && !sy->script_defined && sy->referenced) {
                sy->script_val = kld_eval(L, it->expr, addr + cur, NULL);
                sy->script_defined = 1;
                *changed = 1;
            }
        }
    }
    if (os->has_fixed_size) cur = os->size;
    else os->size = cur;
    return addr + cur;
}

static void kld_layout(KLd *L) {
    for (int pass = 0; pass < 10; pass++) {
        L->cur_pass = pass;
        uint64_t dot = 0;
        int changed = (pass == 0);
        for (int t = 0; t < L->script.n_tops; t++) {
            KTop *top = &L->script.tops[t];
            if (top->kind == KT_DOT) {
                uint64_t v = kld_eval(L, top->expr, dot, NULL);
                dot = kld_apply_op(dot, v, top->op);
            } else if (top->kind == KT_ASSIGN) {
                KLdSym *sy = kld_find_sym(L, top->sym);
                if (!sy) continue;
                uint64_t v = kld_eval(L, top->expr, dot, NULL);
                if (top->op) v = kld_apply_op(sy->script_defined ? sy->script_val : 0, v, top->op);
                if (!sy->script_defined || sy->script_val != v) changed = 1;
                sy->script_val = v;
                sy->script_defined = 1;
            } else if (top->kind == KT_PROVIDE) {
                KLdSym *sy = kld_find_sym(L, top->sym);
                if (!sy || sy->is_defined || sy->script_defined || !sy->referenced) continue;
                sy->script_val = kld_eval(L, top->expr, dot, NULL);
                sy->script_defined = 1;
                changed = 1;
            } else if (top->kind == KT_SECTION) {
                dot = kld_layout_section(L, top->sec, dot, &changed);
            }
        }
        if (pass >= 1 && !changed) break;
    }
}

/* --- driver --- */
static int kld_check_asserts(KLd *L) {
    for (int t = 0; t < L->script.n_tops; t++) {
        KTop *top = &L->script.tops[t];
        if (top->kind == KT_ASSERT) {
            uint64_t v = kld_eval(L, top->expr, 0, NULL);
            if (!v) kld_die("assertion failed: %s", top->msg ? top->msg : "ASSERT");
        }
        if (top->kind == KT_SECTION && top->sec && !top->sec->is_discard) {
            KOutSec *os = top->sec;
            for (int i = 0; i < os->n_items; i++) {
                KItem *it = &os->items[i];
                if (it->kind != KI_ASSERT) continue;
                uint64_t v = kld_eval(L, it->expr, os->addr, NULL);
                if (!v) kld_die("assertion failed: %s", it->msg ? it->msg : "ASSERT");
            }
        }
    }
    return 0;
}

static void kld_finalize_flags(KLd *L) {
    for (int i = 0; i < L->script.n_secs; i++) {
        KOutSec *os = L->script.secs[i];
        if (os->is_discard) continue;
        if (os->is_dynsec || os->has_fixed_size) {
            os->use_count = 0;
            for (int j = 0; j < os->n_items; j++)
                if (os->items[j].kind == KI_INPUT) os->use_count += os->items[j].n_ps;
            continue;
        }
        uint64_t flags = 0;
        uint32_t first_type = 0;
        uint32_t entsize = 0;
        int any_data = 0, count = 0, count_progbits = 0, count_nobits = 0;
        for (int j = 0; j < os->n_items; j++) {
            KItem *it = &os->items[j];
            if (it->kind == KI_DATA) any_data = 1;
            if (it->kind != KI_INPUT) continue;
            for (int k = 0; k < it->n_ps; k++) {
                KInSec *is = it->ps[k];
                flags |= is->flags;
                if (is->type == 1) count_progbits++;
                else if (is->type == 8) count_nobits++;
                else if (is->type != 0 && !first_type) first_type = is->type;
                if (is->type != 8 && is->type != 0 && is->type != 1 && !first_type)
                    first_type = is->type;
                if (is->entsize && !entsize) entsize = is->entsize;
                count++;
            }
        }
        os->use_count = count;
        if (os->force_emit && count == 0) {
            os->flags = 2;   /* SHF_ALLOC */
            os->type = 1;
            os->entsize = 0;
            os->has_data = 0;
            continue;
        }
        /* Input SHF_MERGE|SHF_STRINGS sections are concatenated verbatim
         * (no string deduplication), so the merged output is an ordinary
         * PROGBITS section. */
        if (flags & 0x30) { flags &= ~0x30ULL; entsize = 0; }
        if (count == 0 && any_data) flags |= 3;   /* ALLOC|WRITE */
        os->flags = flags;
        if (first_type) os->type = first_type;
        else if (count_progbits > 0 && count_nobits > 0) os->type = 1;
        else if (count_progbits > 0) os->type = 1;
        else if (count_nobits > 0) os->type = 8;
        else os->type = 1;
        os->entsize = entsize;
        os->has_data = any_data;
        if (os->is_info && os->size > 0) os->flags |= 0x40;
    }
}

static void kld_decide_emitted(KLd *L) {
    for (int i = 0; i < L->script.n_secs; i++) {
        KOutSec *os = L->script.secs[i];
        os->emitted = 0;
        os->index = 0;
        if (os->is_discard) continue;
        if (os->is_info && os->size == 0) continue;
        if (os->is_dynsec) { os->emitted = 1; continue; }
        if (os->force_emit) { os->emitted = 1; continue; }
        if (os->use_count == 0 && !os->has_data && os->size == 0) continue;
        os->emitted = 1;
    }
}

static void kld_assign_symbol_sections(KLd *L) {
    for (int i = 0; i < L->n_sym_list; i++) {
        KLdSym *s = L->sym_list[i];
        if (s->is_script) {
            if (!s->script_defined) { s->addr = 0; s->out_shndx = 0; continue; }
            s->addr = s->script_val;
            if (s->has_abs_expr || !kld_expr_has_ref(s->expr)) s->out_shndx = 0xfff1;
            else s->out_shndx = kld_sec_for_addr(L, s->addr);
        } else if (s->is_defined) {
            (void)kld_obj_sym_addr(s, &s->addr);
        } else if (s->is_common) {
            s->addr = s->common_addr;
        }
    }
}

static int kernel_tool_ld_impl(int argc, char **argv, int first) {
    KLd L;
    memset(&L, 0, sizeof(L));
    L.max_page_size = 0x1000;
    L.hash_style = 3;
    L.noexecstack = 1;
    const char *script_path = NULL;
    const char *output = NULL;
    const char *soname = NULL;
    int machine = 0;
    int is64_flag = -1;
    int whole_archive = 0;
    const char **inputs = NULL;
    int *input_whole = NULL;
    int n_inputs = 0, cap_inputs = 0;

    for (int i = first; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-m") && i + 1 < argc) {
            i++;
            if (!strcmp(argv[i], "elf_x86_64")) { machine = 62; is64_flag = 1; }
            else if (!strcmp(argv[i], "elf_i386")) { machine = 3; is64_flag = 0; }
            else kld_die("unsupported emulation '%s'", argv[i]);
        } else if (!strcmp(a, "-z") && i + 1 < argc) {
            i++;
            if (!strcmp(argv[i], "noexecstack")) L.noexecstack = 1;
            else if (!strcmp(argv[i], "execstack")) L.noexecstack = 0;
            else if (!strncmp(argv[i], "max-page-size=", 14))
                L.max_page_size = (int)strtoul(argv[i] + 14, NULL, 0);
            else if (!strcmp(argv[i], "separate-code") || !strcmp(argv[i], "noseparate-code")) { }
            else kld_die("unsupported -z option '%s'", argv[i]);
        } else if (!strncmp(a, "-z", 2) && a[2]) {
            /* -zNoExecStack style not needed; reject */
            kld_die("unsupported option '%s'", a);
        } else if (!strcmp(a, "--build-id=sha1") || !strcmp(a, "--build-id")) {
            L.build_id = 1;
        } else if (!strncmp(a, "--build-id=", 11)) {
            if (!strcmp(a + 11, "none")) L.build_id = 0;
            else kld_die("unsupported build-id style '%s'", a);
        } else if (!strcmp(a, "--orphan-handling=warn") || !strcmp(a, "--orphan-handling=place")) {
            L.orphan_warn = 1;
        } else if (!strcmp(a, "--strip-debug")) {
            L.strip_debug = 1;
        } else if ((!strcmp(a, "-T") || !strcmp(a, "--script")) && i + 1 < argc) {
            script_path = argv[++i];
        } else if (!strncmp(a, "--script=", 9)) {
            script_path = a + 9;
        } else if (!strcmp(a, "-o") && i + 1 < argc) {
            output = argv[++i];
        } else if (!strcmp(a, "-soname") && i + 1 < argc) {
            soname = argv[++i];
        } else if (!strncmp(a, "-soname=", 8)) {
            soname = a + 8;
        } else if (!strcmp(a, "-shared") || !strcmp(a, "--shared")) {
            L.shared = 1;
        } else if (!strcmp(a, "-pie") || !strcmp(a, "--pie")) {
            L.pie = 1;
        } else if (!strcmp(a, "--emit-relocs")) {
            L.emit_relocs = 1;
        } else if (!strcmp(a, "--hash-style=both")) {
            L.hash_style = 3;
        } else if (!strcmp(a, "--hash-style=gnu")) {
            L.hash_style = 2;
        } else if (!strcmp(a, "--hash-style=sysv")) {
            L.hash_style = 1;
        } else if (!strcmp(a, "--eh-frame-hdr")) {
            L.eh_frame_hdr = 1;
        } else if (!strcmp(a, "-Bsymbolic") || !strcmp(a, "--Bsymbolic")) {
            L.symbolic = 1;
        } else if (!strcmp(a, "--no-undefined")) {
            L.no_undefined = 1;
        } else if (!strcmp(a, "--no-ld-generated-unwind-info") ||
                   !strcmp(a, "--no-dynamic-linker") ||
                   !strcmp(a, "--no-warn-rwx-segments") ||
                   !strcmp(a, "--no-as-needed") ||
                   !strcmp(a, "-nostdlib")) {
            /* accepted, no effect */
        } else if (!strcmp(a, "--whole-archive")) {
            whole_archive = 1;
        } else if (!strcmp(a, "--no-whole-archive")) {
            whole_archive = 0;
        } else if (a[0] == '-' && a[1]) {
            kld_die("unsupported option '%s'", a);
        } else {
            if (n_inputs == cap_inputs) {
                cap_inputs = cap_inputs ? cap_inputs * 2 : 32;
                inputs = (const char **)realloc(inputs, (size_t)cap_inputs * sizeof(char *));
                input_whole = (int *)realloc(input_whole, (size_t)cap_inputs * sizeof(int));
                if (!inputs || !input_whole) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
            }
            input_whole[n_inputs] = whole_archive;
            inputs[n_inputs++] = a;
        }
    }
    if (!output) kld_die("no output file specified (-o)");
    if (!script_path) kld_die("no linker script specified (-T)");
    L.output_path = xstrdup(output);
    L.soname = soname ? xstrdup(soname) : NULL;

    /* read and parse script */
    unsigned char *script_data = NULL;
    size_t script_len = 0;
    if (read_whole(script_path, &script_data, &script_len) != 0)
        kld_die("cannot read linker script '%s'", script_path);
    kld_parse_script((const char *)script_data, script_len, &L.script);
    if (is64_flag >= 0) L.script.is64 = is64_flag;
    if (machine) L.script.machine = machine;
    else L.script.machine = L.script.is64 ? 62 : 3;
    if (!L.script.is64 && !L.script.machine) L.script.machine = 3;
    L.machine = L.script.machine;
    L.is64 = L.script.is64;
    L.size_headers = (uint64_t)(L.is64 ? 64 : 52) +
                      (uint64_t)L.script.n_phdrs * (uint64_t)(L.is64 ? 56 : 32);

    /* build-id note pseudo input (prepended so it comes first in .notes) */
    if (L.build_id) {
        KInSec *bis = NULL;
        /* construct after inputs so array indices are stable; prepend via separate
         * mechanism: add as last input, matching order still yields a note in .notes */
        unsigned char *note = (unsigned char *)calloc(1, 36);
        if (!note) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
        elf_put_u32(note, 4);
        elf_put_u32(note + 4, 20);
        elf_put_u32(note + 8, 3);
        memcpy(note + 12, "GNU\0", 4);
        if (L.n_ins == L.cap_ins) {
            L.cap_ins = L.cap_ins ? L.cap_ins * 2 : 64;
            L.ins = (KIn *)realloc(L.ins, (size_t)L.cap_ins * sizeof(KIn));
            if (!L.ins) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
        }
        KIn *in = &L.ins[L.n_ins++];
        memset(in, 0, sizeof(*in));
        in->name = xstrdup("<build-id>");
        in->is64 = L.is64;
        in->machine = (uint16_t)L.machine;
        in->nsecs = 2;
        in->secs = (KInSec *)calloc(2, sizeof(KInSec));
        if (!in->secs) { fprintf(stderr, "cfpkg kernel: out of memory\n"); exit(1); }
        bis = &in->secs[1];
        bis->in = in;
        bis->shndx = 1;
        bis->name = xstrdup(".note.gnu.build-id");
        bis->type = 7;
        bis->flags = 2;
        bis->align = 4;
        bis->size = 36;
        bis->data = note;
        L.build_id_isec = bis;
    }

    for (int i = 0; i < n_inputs; i++) {
        const char *path = inputs[i];
        unsigned char *data = NULL;
        size_t len = 0;
        if (read_whole(path, &data, &len) != 0) kld_die("cannot read '%s'", path);
        if (len >= 8 && memcmp(data, "!<arch>\n", 8) == 0) {
            free(data);
            if (!input_whole[i])
                kld_die("archive '%s' requires --whole-archive", path);
            kld_load_archive(&L, path);
        } else {
            kld_load_object(&L, path, data, len, 1);
        }
    }
    if (L.n_ins == 0) kld_die("no input files");
    if (L.script.n_phdrs == 0 && L.script.n_secs == 0)
        kld_die("linker script defines no sections");

    kld_collect_symbols(&L);
    if (L.shared) kld_plan_dynamic(&L);
    kld_match_sections(&L);
    if (L.eh_frame_hdr) {
        /* GNU ld materializes an empty .eh_frame output section for
         * --eh-frame-hdr when the script names one but no input has one. */
        for (int i = 0; i < L.script.n_secs; i++) {
            KOutSec *os = L.script.secs[i];
            if (!os->is_discard && !strcmp(os->name, ".eh_frame")) {
                os->force_emit = 1;
                if (os->align < 8) os->align = 8;
            }
        }
    }
    kld_layout(&L);
    kld_check_asserts(&L);
    kld_finalize_flags(&L);
    kld_decide_emitted(&L);
    kld_fill_sec_data(&L);
    kld_apply_relocs(&L);
    kld_write_output(&L);
    free(inputs);
    free(input_whole);
    return 0;
}

static int kernel_tool_ld(int argc, char **argv, int first) {
    if (setjmp(kld_jmp)) {
        fprintf(stderr, "cfpkg kernel: ld: %s\n", kld_errmsg);
        return 1;
    }
    return kernel_tool_ld_impl(argc, argv, first);
}

/* Run the internal linker in dir (replacing the external ld invocation). */
static int run_ld_in_dir(const char *dir, char **argv, int argc, int first) {
    char saved[CFPKG_PATH_MAX];
    char *cwd = getcwd(saved, sizeof(saved));
    if (dir && chdir(dir) != 0) {
        fprintf(stderr, "cfpkg kernel: cannot enter '%s'\n", dir);
        return 1;
    }
    int rc = kernel_tool_ld(argc, argv, first);
    if (cwd && chdir(saved) != 0)
        fprintf(stderr, "cfpkg kernel: cannot restore directory '%s'\n", saved);
    return rc;
}

/* ------------------------------------------------------------------ */
/* relocs: internal reimplementation of arch/x86/tools/relocs          */
/*                                                                     */
/* Modes used by the kernel pipeline: --realmode on the ELF32          */
/* realmode image, and the default 64-bit vmlinux mode (only when      */
/* CONFIG_X86_NEED_RELOCS=y).  Output is the binary table the hostprog */
/* writes to stdout: u32 count+entries groups (16/32 for realmode;      */
/* 0,64s,0,32negs,0,32s for 64-bit).  Symbol whitelist regexes from    */
/* relocs.c are implemented as direct matchers.                         */

enum RelocSymKind { RELOC_S_ABS = 0, RELOC_S_REL = 1, RELOC_S_SEG = 2, RELOC_S_LIN = 3 };

typedef struct {
    uint32_t *v;
    size_t n, cap;
} RelocList;

static void reloc_list_add(RelocList *l, uint32_t v) {
    if (l->n >= l->cap) {
        l->cap = l->cap ? l->cap * 2 : 1024;
        l->v = (uint32_t *)realloc(l->v, l->cap * sizeof(uint32_t));
        if (!l->v) exit(1);
    }
    l->v[l->n++] = v;
}

typedef struct {
    Buf *out;
    unsigned char *data;
    size_t length;
    Elf elf;
    int is64;
    int realmode;
    RelocList r16, r32, r64, r32neg;
    int per_cpu_shndx;
    uint64_t per_cpu_load_addr;
    int fw_loader;
} RelocGen;

static int reloc_name_eq(const char *name, const char *lit) { return !strcmp(name, lit); }

static int reloc_name_prefix(const char *name, const char *pfx) {
    return !strncmp(name, pfx, strlen(pfx));
}

static int reloc_kernel_abs(const char *name) {
    return reloc_name_eq(name, "xen_irq_disable_direct_reloc") ||
           reloc_name_eq(name, "xen_save_fl_direct_reloc") || reloc_name_prefix(name, "VDSO") ||
           reloc_name_prefix(name, "__kcfi_typeid_") || reloc_name_prefix(name, "__crc_");
}

static int reloc_kernel_rel(RelocGen *g, const char *name) {
    static const char *const exact[] = {
        "__init_begin", "__init_end", "__x86_cpu_dev_start", "__x86_cpu_dev_end",
        "__alt_instructions", "__alt_instructions_end", "__end_rodata",
        "__end_rodata_aligned", "__initramfs_start", "jiffies", "jiffies_64",
        "__tracedata_start", "__tracedata_end", "__start_notes", "__stop_notes",
        "__vvar_page", "_end",
    };
    for (size_t i = 0; i < sizeof(exact) / sizeof(exact[0]); i++)
        if (!strcmp(name, exact[i])) return 1;
    static const char *const bases[] = {"__iommu_table", "__apicdrivers", "__smp_locks"};
    for (size_t i = 0; i < sizeof(bases) / sizeof(bases[0]); i++) {
        size_t bl = strlen(bases[i]);
        if (!strcmp(name, bases[i])) return 1;
        if (!strncmp(name, bases[i], bl) && !strcmp(name + bl, "_end")) return 1;
    }
    if (reloc_name_prefix(name, "__start_pci_") || reloc_name_prefix(name, "__end_pci_"))
        return 1;
    if (g->fw_loader &&
        (reloc_name_eq(name, "__start_builtin_fw") || reloc_name_eq(name, "__end_builtin_fw")))
        return 1;
    static const char *const tab_starts[] = {
        "__start___ksymtab", "__stop___ksymtab", "__start___ksymtab_gpl",
        "__stop___ksymtab_gpl", "__start___kcrctab", "__stop___kcrctab",
        "__start___kcrctab_gpl", "__stop___kcrctab_gpl", "__start___param",
        "__stop___param", "__start___modver", "__stop___modver", "__start___bug_table",
        "__stop___bug_table",
    };
    for (size_t i = 0; i < sizeof(tab_starts) / sizeof(tab_starts[0]); i++)
        if (!strcmp(name, tab_starts[i])) return 1;
    if (g->is64) {
        if (reloc_name_eq(name, "__per_cpu_load")) return 1;
        if (reloc_name_prefix(name, "init_per_cpu__")) return 1;
        if (reloc_name_eq(name, "__end_rodata_hpage_align")) return 1;
    }
    return 0;
}

static int reloc_is_reloc(RelocGen *g, int kind, const char *name) {
    if (g->realmode) {
        switch (kind) {
        case RELOC_S_REL: return reloc_name_prefix(name, "pa_");
        case RELOC_S_SEG: return reloc_name_eq(name, "real_mode_seg");
        case RELOC_S_LIN: return reloc_name_prefix(name, "pa_");
        default: return 0; /* no S_ABS regex in realmode mode */
        }
    }
    switch (kind) {
    case RELOC_S_ABS: return reloc_kernel_abs(name);
    case RELOC_S_REL: return reloc_kernel_rel(g, name);
    default: return 0;
    }
}

static int reloc_sec_index(RelocGen *g, unsigned symtab_idx, unsigned sym_idx,
                           unsigned shndx) {
    if (shndx != 0xffff /* SHN_XINDEX */) return (int)shndx;
    Elf *elf = &g->elf;
    for (unsigned s = 0; s < elf->shnum; s++) {
        uint32_t nm, tp, lk;
        uint64_t fl, ad, of, sz;
        if (elf_shdr(elf, s, &nm, &tp, &fl, &ad, &of, &sz, &lk) != 0) continue;
        uint32_t info = elf_u32(g->data + elf->shoff + (uint64_t)s * elf->shentsize +
                                (elf->is64 ? 44 : 32));
        if (tp == 18 /* SHT_SYMTAB_SHNDX */ && info == symtab_idx) {
            uint64_t at = of + (uint64_t)sym_idx * 4;
            if (at + 4 <= g->length) return (int)elf_u32(g->data + at);
        }
    }
    return 0;
}

static const char *reloc_sec_name(RelocGen *g, int idx) {
    if (idx < 0 || (unsigned)idx >= g->elf.shnum) return "";
    Elf *elf = &g->elf;
    uint64_t stroff = 0, strsize = 0;
    uint32_t nm, tp, lk;
    uint64_t fl, ad, of, sz;
    if (elf_shdr(elf, elf->shstrndx, &nm, &tp, &fl, &ad, &of, &sz, &lk) == 0) {
        stroff = of;
        strsize = sz;
    }
    uint32_t sn;
    if (elf_shdr(elf, (unsigned)idx, &sn, &tp, &fl, &ad, &of, &sz, &lk) != 0) return "";
    return elf_string(elf, stroff, strsize, sn);
}

static int reloc_die(RelocGen *g, const char *msg) {
    (void)g;
    fprintf(stderr, "cfpkg kernel: relocs: %s\n", msg);
    return -1;
}

static int reloc_do_reloc64(RelocGen *g, unsigned target_idx, uint32_t r_type,
                            uint32_t r_offset, unsigned sym_shndx, const char *symname) {
    int shn_abs = (sym_shndx == 0xfff1) && !reloc_is_reloc(g, RELOC_S_REL, symname);
    uint64_t offset = r_offset;
    if (sym_shndx == 0) return 0; /* SHN_UNDEF */
    {
        char nmbuf[256];
        int is_percpu = 0;
        /* percpu classification needs the resolved section index; caller
         * passes it via sym_shndx already resolved */
        (void)nmbuf;
        is_percpu = ((int)sym_shndx == g->per_cpu_shndx) &&
                    strcmp(symname, "__init_begin") && strcmp(symname, "__per_cpu_load") &&
                    strncmp(symname, "init_per_cpu_", 13);
        if ((int)target_idx == g->per_cpu_shndx) offset += g->per_cpu_load_addr;
        switch (r_type) {
        case 0: /* NONE */
            break;
        case 2: /* PC32 */
        case 4: /* PLT32 */
            if (is_percpu) reloc_list_add(&g->r32neg, (uint32_t)offset);
            break;
        case 24: /* PC64 */
            if (is_percpu) return reloc_die(g, "Invalid R_X86_64_PC64 relocation against per-CPU symbol");
            break;
        case 10: /* 32 */
        case 11: /* 32S */
        case 1:  /* 64 */
            if (is_percpu) break;
            if (shn_abs) {
                if (reloc_is_reloc(g, RELOC_S_ABS, symname)) break;
                return reloc_die(g, "Invalid absolute relocation");
            }
            if ((int32_t)(uint32_t)offset != (int64_t)offset)
                return reloc_die(g, "Relocation offset doesn't fit in 32 bits");
            if (r_type == 1)
                reloc_list_add(&g->r64, (uint32_t)offset);
            else
                reloc_list_add(&g->r32, (uint32_t)offset);
            break;
        default:
            return reloc_die(g, "Unsupported relocation type");
        }
    }
    return 0;
}

static int reloc_do_reloc32(RelocGen *g, uint32_t r_type, uint32_t r_offset,
                            unsigned sym_shndx, const char *symname) {
    int shn_abs = (sym_shndx == 0xfff1) && !reloc_is_reloc(g, RELOC_S_REL, symname);
    switch (r_type) {
    case 0: /* NONE */
    case 2: /* PC32 */
    case 4: /* PLT32 */
    case 23: /* PC8 */
    case 21: /* PC16 */
        break;
    case 1: /* 32 */
        if (shn_abs) {
            if (reloc_is_reloc(g, RELOC_S_ABS, symname)) break;
            return reloc_die(g, "Invalid absolute relocation");
        }
        reloc_list_add(&g->r32, r_offset);
        break;
    default:
        return reloc_die(g, "Unsupported relocation type");
    }
    return 0;
}

static int reloc_do_reloc_real(RelocGen *g, uint32_t r_type, uint32_t r_offset,
                               unsigned sym_shndx, const char *symname) {
    int shn_abs = (sym_shndx == 0xfff1) && !reloc_is_reloc(g, RELOC_S_REL, symname);
    switch (r_type) {
    case 0: /* NONE */
    case 2: /* PC32 */
    case 4: /* PLT32 */
    case 23: /* PC8 */
    case 21: /* PC16 */
        break;
    case 20: /* 16 */
        if (shn_abs) {
            if (reloc_is_reloc(g, RELOC_S_ABS, symname)) break;
            if (reloc_is_reloc(g, RELOC_S_SEG, symname)) {
                reloc_list_add(&g->r16, r_offset);
                break;
            }
        } else {
            if (!reloc_is_reloc(g, RELOC_S_LIN, symname)) break;
        }
        return reloc_die(g, "Invalid 16-bit relocation");
    case 1: /* 32 */
        if (shn_abs) {
            if (reloc_is_reloc(g, RELOC_S_ABS, symname)) break;
            if (reloc_is_reloc(g, RELOC_S_REL, symname)) {
                reloc_list_add(&g->r32, r_offset);
                break;
            }
        } else {
            if (reloc_is_reloc(g, RELOC_S_LIN, symname))
                reloc_list_add(&g->r32, r_offset);
            break;
        }
        return reloc_die(g, "Invalid 32-bit relocation");
    default:
        return reloc_die(g, "Unsupported relocation type");
    }
    return 0;
}

static int cmp_reloc_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x == y ? 0 : (x > y ? 1 : -1);
}

static void reloc_write_list_counted(Buf *out, RelocList *l) {
    unsigned char w[4];
    elf_put_u32(w, (uint32_t)l->n);
    buf_put(out, w, 4);
    for (size_t i = 0; i < l->n; i++) {
        elf_put_u32(w, l->v[i]);
        buf_put(out, w, 4);
    }
}

/* Non-realmode groups are zero-terminated entry lists with no count. */
static void reloc_write_list(Buf *out, RelocList *l) {
    unsigned char w[4];
    for (size_t i = 0; i < l->n; i++) {
        elf_put_u32(w, l->v[i]);
        buf_put(out, w, 4);
    }
}

static int elf_relocs_generate(const char *in_path, int realmode, Buf *out) {
    RelocGen g;
    memset(&g, 0, sizeof(g));
    g.out = out;
    g.realmode = realmode;
    g.per_cpu_shndx = -1;
    unsigned char *fw_data = NULL;
    size_t fw_len = 0;
    {
        /* CONFIG_FW_LOADER gates one S_REL alternative in relocs.c */
        char fwpath[CFPKG_PATH_MAX];
        /* srcdir is the in_path's tree root prefix up to arch/x86/tools;
         * derive it by trimming "/arch/x86/tools/..." from in_path when
         * present, else look next to the tree via autoconf in cwd-relative
         * layouts handled by callers passing tree paths.  Fallback: scan
         * the autoconf.h located by stripping the known suffix. */
        const char *suffix = strstr(in_path, "/arch/x86/");
        if (suffix) {
            size_t root_len = (size_t)(suffix - in_path);
            if (root_len + 64 < sizeof(fwpath)) {
                memcpy(fwpath, in_path, root_len);
                fwpath[root_len] = '\0';
                strcat(fwpath, "/include/generated/autoconf.h");
                if (read_whole(fwpath, &fw_data, &fw_len) == 0 &&
                    strstr((const char *)fw_data, "#define CONFIG_FW_LOADER"))
                    g.fw_loader = 1;
            }
        }
        free(fw_data);
    }
    if (read_whole(in_path, &g.data, &g.length) != 0) return -1;
    int rc = -1;
    if (elf_open(&g.elf, g.data, g.length) != 0) {
        fprintf(stderr, "cfpkg kernel: relocs: '%s' is not a little-endian ELF file\n", in_path);
        goto done;
    }
    g.is64 = g.elf.is64;
    if (g.is64 && realmode) {
        fprintf(stderr, "cfpkg kernel: relocs: --realmode not valid for a 64-bit ELF file\n");
        goto done;
    }
    {
        uint16_t etype = elf_u16(g.data + 16);
        if (etype != 2 && etype != 3) {
            fprintf(stderr, "cfpkg kernel: relocs: unsupported ELF header type\n");
            goto done;
        }
    }
    /* percpu init (64-bit only) */
    if (g.is64) {
        for (unsigned s = 0; s < g.elf.shnum; s++) {
            if (strcmp(reloc_sec_name(&g, (int)s), ".data..percpu")) continue;
            uint32_t nm, tp, lk;
            uint64_t fl, ad, of, sz;
            if (elf_shdr(&g.elf, s, &nm, &tp, &fl, &ad, &of, &sz, &lk) != 0) continue;
            if (ad != 0) break; /* non-SMP: no percpu treatment */
            /* find __per_cpu_load value */
            int found = 0;
            for (unsigned ss = 0; ss < g.elf.shnum && !found; ss++) {
                uint32_t nm2, tp2, lk2;
                uint64_t fl2, ad2, of2, sz2;
                if (elf_shdr(&g.elf, ss, &nm2, &tp2, &fl2, &ad2, &of2, &sz2, &lk2) != 0)
                    continue;
                if (tp2 != 2) continue;
                uint32_t sn, st2, sl;
                uint64_t sf, sa, soff, ssize;
                if (elf_shdr(&g.elf, lk2, &sn, &st2, &sf, &sa, &soff, &ssize, &sl) != 0)
                    continue;
                uint64_t count = sz2 / 24;
                for (uint64_t i = 0; i < count; i++) {
                    const unsigned char *sym = g.data + of2 + i * 24;
                    const char *symnm = elf_string(&g.elf, soff, ssize, elf_u32(sym));
                    if (!strcmp(symnm, "__per_cpu_load")) {
                        g.per_cpu_load_addr = elf_u64(sym + 8);
                        found = 1;
                        break;
                    }
                }
            }
            if (!found) {
                fprintf(stderr, "cfpkg kernel: relocs: can't find __per_cpu_load\n");
                goto done;
            }
            g.per_cpu_shndx = (int)s;
            break;
        }
    }
    /* walk relocation sections */
    {
        unsigned rel_type_section = g.is64 ? 4 /* RELA */ : 9 /* REL */;
        size_t rel_stride = g.is64 ? 24 : 8;
        size_t sym_stride = g.is64 ? 24 : 16;
        for (unsigned s = 0; s < g.elf.shnum; s++) {
            uint32_t nm, tp, lk;
            uint64_t fl, ad, of, sz;
            if (elf_shdr(&g.elf, s, &nm, &tp, &fl, &ad, &of, &sz, &lk) != 0) continue;
            if (tp != rel_type_section) continue;
            uint32_t info = elf_u32(g.data + g.elf.shoff + (uint64_t)s * g.elf.shentsize +
                                    (g.is64 ? 44 : 28));
            if (info >= g.elf.shnum) continue;
            uint32_t anm, atp, alk;
            uint64_t afl, aad, aof, asz;
            if (elf_shdr(&g.elf, info, &anm, &atp, &afl, &aad, &aof, &asz, &alk) != 0)
                continue;
            (void)anm;
            (void)aad;
            (void)aof;
            (void)asz;
            if (!(afl & 0x2 /* SHF_ALLOC */)) continue;
            if (atp == 7 /* SHT_NOTE */) continue;
            if (lk >= g.elf.shnum) continue;
            uint32_t snm, stp, slk;
            uint64_t sfl, sad, soff, ssz;
            if (elf_shdr(&g.elf, lk, &snm, &stp, &sfl, &sad, &soff, &ssz, &slk) != 0)
                continue;
            if (stp != 2) continue;
            uint32_t tnm, ttp, tlk;
            uint64_t tfl, tad, toff, tsz;
            if (elf_shdr(&g.elf, slk, &tnm, &ttp, &tfl, &tad, &toff, &tsz, &tlk) != 0)
                continue;
            uint64_t count = sz / rel_stride;
            for (uint64_t r = 0; r < count; r++) {
                const unsigned char *re = g.data + of + r * rel_stride;
                uint32_t r_offset = elf_u32(re);
                uint64_t r_info = g.is64 ? elf_u64(re + 8) : elf_u32(re + 4);
                unsigned rsym = g.is64 ? (unsigned)(r_info >> 32) : (unsigned)(r_info >> 8);
                unsigned rtype = g.is64 ? (unsigned)r_info : (unsigned)(r_info & 0xff);
                const unsigned char *sym = g.data + soff + (uint64_t)rsym * sym_stride;
                unsigned shndx_raw = g.is64 ? elf_u16(sym + 6) : elf_u16(sym + 14);
                int shndx = reloc_sec_index(&g, lk, rsym, shndx_raw);
                unsigned st_info = g.is64 ? sym[4] : sym[12];
                const char *symname;
                uint32_t st_name = elf_u32(sym);
                if (st_name)
                    symname = elf_string(&g.elf, toff, tsz, st_name);
                else
                    symname = reloc_sec_name(&g, shndx);
                int prc;
                if (g.is64)
                    prc = reloc_do_reloc64(&g, info, rtype, r_offset, (unsigned)shndx, symname);
                else if (realmode)
                    prc = reloc_do_reloc_real(&g, rtype, r_offset, (unsigned)shndx, symname);
                else
                    prc = reloc_do_reloc32(&g, rtype, r_offset, (unsigned)shndx, symname);
                (void)st_info;
                if (prc != 0) goto done;
            }
        }
    }
    if (g.r16.n && !realmode) {
        fprintf(stderr, "cfpkg kernel: relocs: segment relocations without --realmode\n");
        goto done;
    }
    qsort(g.r16.v, g.r16.n, sizeof(uint32_t), cmp_reloc_u32);
    qsort(g.r32.v, g.r32.n, sizeof(uint32_t), cmp_reloc_u32);
    qsort(g.r64.v, g.r64.n, sizeof(uint32_t), cmp_reloc_u32);
    qsort(g.r32neg.v, g.r32neg.n, sizeof(uint32_t), cmp_reloc_u32);
    if (realmode) {
        reloc_write_list_counted(out, &g.r16);
        reloc_write_list_counted(out, &g.r32);
    } else if (g.is64) {
        unsigned char w[4];
        memset(w, 0, 4);
        buf_put(out, w, 4);
        reloc_write_list(out, &g.r64);
        buf_put(out, w, 4);
        reloc_write_list(out, &g.r32neg);
        buf_put(out, w, 4);
        reloc_write_list(out, &g.r32);
    } else {
        unsigned char w[4];
        memset(w, 0, 4);
        buf_put(out, w, 4);
        reloc_write_list(out, &g.r32);
    }
    rc = 0;
done:
    free(g.r16.v);
    free(g.r32.v);
    free(g.r64.v);
    free(g.r32neg.v);
    free((void *)g.data);
    return rc;
}

static int kernel_tool_relocs(int argc, char **argv, int first) {
    int realmode = 0;
    int i = first;
    if (i < argc && !strcmp(argv[i], "--realmode")) {
        realmode = 1;
        i++;
    }
    if (argc - i != 2) {
        fprintf(stderr, "cfpkg kernel: usage: kernel tool relocs [--realmode] <in> <out>\n");
        return 2;
    }
    Buf out = {0};
    if (elf_relocs_generate(argv[i], realmode, &out) != 0) {
        free(out.data);
        return 1;
    }
    int rc = write_whole(argv[i + 1], out.data, out.len);
    free(out.data);
    return rc ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* kernel tool gzip: fixed-Huffman DEFLATE (stored fallback)           */

static uint32_t gzip_crc_update(uint32_t crc, const unsigned char *data, size_t len) {
    static uint32_t table[256];
    static int ready = 0;
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        ready = 1;
    }
    crc = ~crc;
    for (size_t i = 0; i < len; i++) crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8);
    return ~crc;
}

/* ------------------------------------------------------------------ */
/* DEFLATE (fixed Huffman, LZ77 hash chains) for kernel tool gzip      */

typedef struct {
    unsigned char *data;
    size_t len, cap;
    uint32_t bitbuf;
    int bitcnt;
} BitWriter;

static void bw_put_bits(BitWriter *w, uint32_t val, int nbits) {
    w->bitbuf |= val << w->bitcnt;
    w->bitcnt += nbits;
    while (w->bitcnt >= 8) {
        if (w->len == w->cap) {
            size_t nc = w->cap ? w->cap * 2 : 1 << 20;
            unsigned char *na = realloc(w->data, nc);
            if (!na) do { fprintf(stderr, "cfpkg kernel: out of memory in gzip tool\n"); exit(1); } while (0);
            w->data = na;
            w->cap = nc;
        }
        w->data[w->len++] = (unsigned char)w->bitbuf;
        w->bitbuf >>= 8;
        w->bitcnt -= 8;
    }
}
static void bw_flush(BitWriter *w) {
    if (w->bitcnt > 0) {
        if (w->len == w->cap) {
            size_t nc = w->cap ? w->cap * 2 : 1 << 20;
            unsigned char *na = realloc(w->data, nc);
            if (!na) do { fprintf(stderr, "cfpkg kernel: out of memory in gzip tool\n"); exit(1); } while (0);
            w->data = na;
            w->cap = nc;
        }
        w->data[w->len++] = (unsigned char)w->bitbuf;
        w->bitbuf = 0;
        w->bitcnt = 0;
    }
}
/* Fixed Huffman codes are written most-significant-bit first within a
 * multi-bit field; reverse the code bits accordingly. */
static uint32_t bw_reverse_bits(uint32_t code, int nbits) {
    uint32_t r = 0;
    for (int i = 0; i < nbits; i++) {
        r = (r << 1) | (code & 1);
        code >>= 1;
    }
    return r;
}
static void bw_put_code(BitWriter *w, uint32_t code, int nbits) {
    bw_put_bits(w, bw_reverse_bits(code, nbits), nbits);
}
static void bw_put_litlen(BitWriter *w, uint32_t sym) {
    if (sym < 144) bw_put_code(w, 0x30 + sym, 8);
    else if (sym < 256) bw_put_code(w, 0x190 + (sym - 144), 9);
    else if (sym < 280) bw_put_code(w, sym - 256, 7);
    else bw_put_code(w, 0xc0 + (sym - 280), 8);
}
static const uint16_t deflate_len_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
static const uint8_t deflate_len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
static const uint16_t deflate_dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193,
    12289, 16385, 24577
};
static const uint8_t deflate_dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};
static uint32_t deflate_hash3(const unsigned char *p) {
    uint32_t v = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
    return ((v * 2654435761u) >> 17) & 32767;
}
/* Compress src[0..n) into a fixed-Huffman DEFLATE stream (one block).
 * Returns malloc'd buffer (caller frees) and its length via out_len. */
static unsigned char *deflate_fixed(const unsigned char *src, size_t n, size_t *out_len) {
    BitWriter w = {0};
    /* BFINAL=1, BTYPE=01 (fixed Huffman), written LSB-first. */
    bw_put_bits(&w, 1, 1);
    bw_put_bits(&w, 1, 2);
    int32_t *head = malloc(32768 * sizeof(*head));
    int32_t *prev = malloc((n ? n : 1) * sizeof(*prev));
    if (!head || !prev) do { fprintf(stderr, "cfpkg kernel: out of memory in gzip tool\n"); exit(1); } while (0);
    for (int i = 0; i < 32768; i++) head[i] = -1;
    size_t pos = 0;
    while (pos < n) {
        uint32_t best_len = 0, best_dist = 0;
        if (pos + 3 <= n) {
            uint32_t h = deflate_hash3(src + pos);
            int32_t cand = head[h];
            int chain = 0;
            size_t window_start = pos > 32768 ? pos - 32768 : 0;
            while (cand >= 0 && (size_t)cand >= window_start && chain < 64) {
                const unsigned char *m = src + cand;
                size_t maxlen = n - pos;
                if (maxlen > 258) maxlen = 258;
                size_t l = 0;
                while (l < maxlen && m[l] == src[pos + l]) l++;
                if (l >= 3 && l > best_len) {
                    best_len = (uint32_t)l;
                    best_dist = (uint32_t)(pos - (size_t)cand);
                    if (l >= 258) break;
                }
                cand = prev[cand];
                chain++;
            }
        }
        if (best_len >= 3) {
            uint32_t sym = 28;
            while (sym > 0 && deflate_len_base[sym] > best_len) sym--;
            /* len 258 must use code 285, not 284+extra 31. */
            if (best_len == 258) sym = 28;
            bw_put_litlen(&w, 257 + sym);
            int eb = deflate_len_extra[sym];
            if (eb) bw_put_bits(&w, best_len - deflate_len_base[sym], eb);
            uint32_t dsym = 29;
            while (dsym > 0 && deflate_dist_base[dsym] > best_dist) dsym--;
            bw_put_code(&w, dsym, 5);
            int db = deflate_dist_extra[dsym];
            if (db) bw_put_bits(&w, best_dist - deflate_dist_base[dsym], db);
            for (uint32_t k = 0; k < best_len; k++) {
                if (pos + k + 3 <= n) {
                    uint32_t h = deflate_hash3(src + pos + k);
                    prev[pos + k] = head[h];
                    head[h] = (int32_t)(pos + k);
                }
            }
            pos += best_len;
        } else {
            bw_put_litlen(&w, src[pos]);
            if (pos + 3 <= n) {
                uint32_t h = deflate_hash3(src + pos);
                prev[pos] = head[h];
                head[h] = (int32_t)pos;
            }
            pos++;
        }
    }
    bw_put_litlen(&w, 256);
    bw_flush(&w);
    free(head);
    free(prev);
    *out_len = w.len;
    return w.data;
}


static int kernel_tool_gzip(int argc, char **argv, int first) {
    const char *in_path = argv[first];
    const char *out_path = argv[first + 1];
    (void)argc;
    FILE *in = fopen(in_path, "rb");
    if (!in) {
        fprintf(stderr, "cfpkg kernel: cannot open '%s': %s\n", in_path, strerror(errno));
        return 1;
    }
    unsigned char *data = NULL;
    size_t len = 0, cap = 0;
    for (;;) {
        if (len == cap) {
            size_t nc = cap ? cap * 2 : 1 << 20;
            unsigned char *na = realloc(data, nc);
            if (!na) { fclose(in); free(data); return 1; }
            data = na;
            cap = nc;
        }
        size_t got = fread(data + len, 1, cap - len, in);
        if (got == 0) break;
        len += got;
    }
    int read_err = ferror(in);
    fclose(in);
    if (read_err) { free(data); return 1; }
    FILE *out = fopen(out_path, "wb");
    if (!out) {
        fprintf(stderr, "cfpkg kernel: cannot create '%s': %s\n", out_path, strerror(errno));
        free(data);
        return 1;
    }
    static const unsigned char header[10] = {0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 3};
    size_t def_len = 0;
    unsigned char *def = deflate_fixed(data, len, &def_len);
    size_t stored_len = len + 5 * (len / 65535 + 1);
    int rc = 1;
    if (fwrite(header, 1, sizeof(header), out) != sizeof(header)) goto done;
    if (def_len <= stored_len) {
        if (fwrite(def, 1, def_len, out) != def_len) goto done;
    } else {
        /* Stored fallback (incompressible input). */
        size_t off = 0;
        do {
            size_t chunk = len - off > 65535 ? 65535 : len - off;
            int last = off + chunk >= len;
            unsigned char bh[5];
            bh[0] = last ? 1 : 0;
            bh[1] = (unsigned char)chunk;
            bh[2] = (unsigned char)(chunk >> 8);
            bh[3] = (unsigned char)~chunk;
            bh[4] = (unsigned char)(~(chunk >> 8));
            if (fwrite(bh, 1, 5, out) != 5) goto done;
            if (chunk && fwrite(data + off, 1, chunk, out) != chunk) goto done;
            off += chunk;
        } while (off < len);
    }
    {
        unsigned char trailer[8];
        uint32_t crc_out = gzip_crc_update(0, data, len);
        uint32_t size_out = (uint32_t)len;
        trailer[0] = (unsigned char)crc_out;
        trailer[1] = (unsigned char)(crc_out >> 8);
        trailer[2] = (unsigned char)(crc_out >> 16);
        trailer[3] = (unsigned char)(crc_out >> 24);
        trailer[4] = (unsigned char)size_out;
        trailer[5] = (unsigned char)(size_out >> 8);
        trailer[6] = (unsigned char)(size_out >> 16);
        trailer[7] = (unsigned char)(size_out >> 24);
        if (fwrite(trailer, 1, 8, out) != 8) goto done;
    }
    rc = 0;
done:
    free(def);
    free(data);
    if (fclose(out) != 0) rc = 1;
    if (rc != 0)
        fprintf(stderr, "cfpkg kernel: gzip failed for '%s'\n", in_path);
    return rc;
}

/* ------------------------------------------------------------------ */
/* kernel tool mkpiggy: assembly wrapper around the compressed image   */

static int kernel_tool_mkpiggy(int argc, char **argv, int first) {
    const char *in_path = argv[first];
    const char *out_path = argv[first + 1];
    (void)argc;
    FILE *in = fopen(in_path, "rb");
    if (!in) {
        fprintf(stderr, "cfpkg kernel: cannot open '%s': %s\n", in_path, strerror(errno));
        return 1;
    }
    if (fseek(in, 0, SEEK_END) != 0) {
        fclose(in);
        fprintf(stderr, "cfpkg kernel: cannot seek '%s'\n", in_path);
        return 1;
    }
    long ilen = ftell(in);
    if (ilen < 4 || fseek(in, -4L, SEEK_END) != 0) {
        fclose(in);
        fprintf(stderr, "cfpkg kernel: '%s' is too small for a gzip trailer\n", in_path);
        return 1;
    }
    unsigned char raw[4];
    if (fread(raw, 1, 4, in) != 4) {
        fclose(in);
        fprintf(stderr, "cfpkg kernel: cannot read trailer of '%s'\n", in_path);
        return 1;
    }
    fclose(in);
    uint32_t olen = elf_u32(raw);
    Buf text = {0};
    char line[CFPKG_PATH_MAX + 128];
    buf_puts(&text, ".section \".rodata..compressed\",\"a\",@progbits\n");
    buf_puts(&text, ".globl z_input_len\n");
    snprintf(line, sizeof(line), "z_input_len = %ld\n", ilen);
    buf_puts(&text, line);
    buf_puts(&text, ".globl z_output_len\n");
    snprintf(line, sizeof(line), "z_output_len = %lu\n", (unsigned long)olen);
    buf_puts(&text, line);
    buf_puts(&text, ".globl input_data, input_data_end\n");
    buf_puts(&text, "input_data:\n");
    snprintf(line, sizeof(line), ".incbin \"%s\"\n", in_path);
    buf_puts(&text, line);
    buf_puts(&text, "input_data_end:\n");
    buf_puts(&text, ".section \".rodata\",\"a\",@progbits\n");
    buf_puts(&text, ".globl input_len\n");
    snprintf(line, sizeof(line), "input_len:\n\t.long %ld\n", ilen);
    buf_puts(&text, line);
    buf_puts(&text, ".globl output_len\n");
    snprintf(line, sizeof(line), "output_len:\n\t.long %lu\n", (unsigned long)olen);
    buf_puts(&text, line);
    return write_whole(out_path, text.data, text.len);
}

/* ------------------------------------------------------------------ */
/* kernel linux build: Makefile enumeration + flag generation          *
 *                                                                     *
 * A deliberately small subset of GNU make evaluation, enough for      *
 * the Kbuild files on the obj-y path: variable assignments            *
 * (=, :=, +=, ?=) with recursive/simple flavors, $(...) expansion     *
 * with the common text functions, and ifeq/ifneq/ifdef/ifndef/else/   *
 * endif conditionals.  $(shell ...) and $(call ...) expand to empty   *
 * (toolchain probes do not change the object list for the configs     *
 * this targets; flag probes are handled by CFabric's own option       *
 * handling).  Directory descent follows the top-level Kbuild file     *
 * (obj-y directory entries), per-directory Kbuild-or-Makefile,        *
 * composite objects (-y/-m/-objs constituent lists), lib-y and        *
 * always-y.  Validated against the oracle allnoconfig tree: the       *
 * enumerated TU set and per-TU effective flag sets match kbuild's     *
 * .cmd records (674/675; the one diff is an oracle tree artifact).    */

typedef struct {
    char *name;
    char *value; /* owned */
    int simple;
} MVar;

static MVar *g_mvars;
static size_t g_mvar_count, g_mvar_cap;

static MVar *mv_find(const char *name) {
    for (size_t i = 0; i < g_mvar_count; i++)
        if (!strcmp(g_mvars[i].name, name)) return &g_mvars[i];
    return NULL;
}

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *copy = (char *)malloc(n);
    if (!copy) exit(1);
    memcpy(copy, s, n);
    return copy;
}

static char *xstrndup(const char *s, size_t n) {
    char *copy = (char *)malloc(n + 1);
    if (!copy) exit(1);
    memcpy(copy, s, n);
    copy[n] = '\0';
    return copy;
}

static void mv_set_raw(const char *name, const char *value, int simple) {
    MVar *var = mv_find(name);
    if (!var) {
        if (g_mvar_count >= g_mvar_cap) {
            g_mvar_cap = g_mvar_cap ? g_mvar_cap * 2 : 256;
            g_mvars = (MVar *)realloc(g_mvars, g_mvar_cap * sizeof(*g_mvars));
            if (!g_mvars) exit(1);
        }
        var = &g_mvars[g_mvar_count++];
        var->name = xstrdup(name);
        var->value = NULL;
    }
    free(var->value);
    var->value = xstrdup(value);
    var->simple = simple;
}

static char *mv_expand(const char *text, int depth);

static int cmp_strptr(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Split at commas not nested inside parentheses.  Returns a malloc'd
 * buffer whose commas are replaced by NULs, plus the parts. */
static int split_top_commas(const char *text, char **buffer_out, char ***parts_out) {
    char *buf = xstrdup(text);
    int count = 1, cap = 4, nest = 0;
    char **parts = (char **)malloc((size_t)cap * sizeof(char *));
    if (!parts) exit(1);
    parts[0] = buf;
    for (char *p = buf; *p; p++) {
        if (*p == '(') nest++;
        else if (*p == ')') nest--;
        else if (*p == ',' && nest == 0) {
            *p = '\0';
            if (count >= cap) {
                cap *= 2;
                parts = (char **)realloc(parts, (size_t)cap * sizeof(char *));
                if (!parts) exit(1);
            }
            parts[count++] = p + 1;
        }
    }
    *buffer_out = buf;
    *parts_out = parts;
    return count;
}

static char **split_words(const char *text, int *count_out) {
    int count = 0, cap = 16;
    char **words = (char **)malloc((size_t)cap * sizeof(char *));
    if (!words) exit(1);
    const char *p = text;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
        if (count >= cap) {
            cap *= 2;
            words = (char **)realloc(words, (size_t)cap * sizeof(char *));
            if (!words) exit(1);
        }
        words[count++] = xstrndup(start, (size_t)(p - start));
    }
    *count_out = count;
    return words;
}

static void free_words(char **words, int count) {
    for (int i = 0; i < count; i++) free(words[i]);
    free(words);
}

static int pattern_match(const char *pattern, const char *word, char *stem, size_t stem_size) {
    const char *pct = strchr(pattern, '%');
    if (!pct) return !strcmp(pattern, word);
    size_t pre = (size_t)(pct - pattern);
    size_t post = strlen(pct + 1);
    size_t wlen = strlen(word);
    if (wlen < pre + post || strncmp(word, pattern, pre) != 0 ||
        strcmp(word + wlen - post, pct + 1) != 0)
        return 0;
    if (stem) {
        size_t n = wlen - pre - post;
        if (n >= stem_size) n = stem_size - 1;
        memcpy(stem, word + pre, n);
        stem[n] = '\0';
    }
    return 1;
}

static char *mv_get(const char *name, int depth) {
    MVar *var = mv_find(name);
    if (!var) return xstrdup("");
    if (var->simple) return xstrdup(var->value);
    return mv_expand(var->value, depth + 1);
}

static char *eval_make_func(const char *inner, int depth) {
    /* $(VAR) */
    int simple_name = 1;
    for (const char *p = inner; *p; p++) {
        if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
              (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == '.'))
            simple_name = 0;
    }
    while (*inner == ' ' || *inner == '\t') inner++;
    if (simple_name && *inner) {
        char *copy = xstrdup(inner);
        size_t len = strlen(copy);
        while (len && (copy[len - 1] == ' ' || copy[len - 1] == '\t')) copy[--len] = '\0';
        char *result = mv_get(copy, depth);
        free(copy);
        return result;
    }
    const char *space = strchr(inner, ' ');
    if (!space) {
        char *copy = xstrdup(inner);
        char *result = mv_get(copy, depth);
        free(copy);
        return result;
    }
    size_t fname_len = (size_t)(space - inner);
    const char *rest = space + 1;
    while (*rest == ' ' || *rest == '\t') rest++;
    char *buffer = NULL;
    char **args = NULL;
    int nargs = split_top_commas(rest, &buffer, &args);
    Buf out = {0};
    char tmp[CFPKG_PATH_MAX + 64];
    if (!strncmp(inner, "addprefix", fname_len) && fname_len == 9 && nargs >= 2) {
        char *pre = mv_expand(args[0], depth + 1);
        char *list = mv_expand(args[1], depth + 1);
        int nw = 0;
        char **words = split_words(list, &nw);
        for (int i = 0; i < nw; i++) {
            if (i) buf_puts(&out, " ");
            buf_puts(&out, pre);
            buf_puts(&out, words[i]);
        }
        free_words(words, nw);
        free(pre);
        free(list);
    } else if (!strncmp(inner, "addsuffix", fname_len) && fname_len == 9 && nargs >= 2) {
        char *suf = mv_expand(args[0], depth + 1);
        char *list = mv_expand(args[1], depth + 1);
        int nw = 0;
        char **words = split_words(list, &nw);
        for (int i = 0; i < nw; i++) {
            if (i) buf_puts(&out, " ");
            buf_puts(&out, words[i]);
            buf_puts(&out, suf);
        }
        free_words(words, nw);
        free(suf);
        free(list);
    } else if (!strncmp(inner, "patsubst", fname_len) && fname_len == 8 && nargs >= 3) {
        char *pat = mv_expand(args[0], depth + 1);
        char *repl = mv_expand(args[1], depth + 1);
        char *list = mv_expand(args[2], depth + 1);
        int nw = 0;
        char **words = split_words(list, &nw);
        for (int i = 0; i < nw; i++) {
            char stem[CFPKG_PATH_MAX];
            if (i) buf_puts(&out, " ");
            if (pattern_match(pat, words[i], stem, sizeof(stem))) {
                for (const char *p = repl; *p; p++) {
                    if (*p == '%') buf_puts(&out, stem);
                    else buf_put(&out, p, 1);
                }
            } else {
                buf_puts(&out, words[i]);
            }
        }
        free_words(words, nw);
        free(pat);
        free(repl);
        free(list);
    } else if (((!strncmp(inner, "filter", fname_len) && fname_len == 6) ||
                (!strncmp(inner, "filter-out", fname_len) && fname_len == 10)) && nargs >= 2) {
        int invert = fname_len == 10;
        char *pats = mv_expand(args[0], depth + 1);
        char *list = mv_expand(args[1], depth + 1);
        int np = 0, nw = 0;
        char **pat_words = split_words(pats, &np);
        char **words = split_words(list, &nw);
        int first = 1;
        for (int i = 0; i < nw; i++) {
            int match = 0;
            for (int j = 0; j < np && !match; j++) match = pattern_match(pat_words[j], words[i], NULL, 0);
            if (match != invert) {
                if (!first) buf_puts(&out, " ");
                first = 0;
                buf_puts(&out, words[i]);
            }
        }
        free_words(pat_words, np);
        free_words(words, nw);
        free(pats);
        free(list);
    } else if (!strncmp(inner, "sort", fname_len) && fname_len == 4) {
        char *list = mv_expand(rest, depth + 1);
        int nw = 0;
        char **words = split_words(list, &nw);
        qsort(words, (size_t)nw, sizeof(char *), cmp_strptr);
        for (int i = 0; i < nw; i++) {
            if (i && strcmp(words[i], words[i - 1])) buf_puts(&out, " ");
            else if (i) continue;
            buf_puts(&out, words[i]);
        }
        free_words(words, nw);
        free(list);
    } else if (!strncmp(inner, "subst", fname_len) && fname_len == 5 && nargs >= 3) {
        char *from = mv_expand(args[0], depth + 1);
        char *to = mv_expand(args[1], depth + 1);
        char *text = mv_expand(args[2], depth + 1);
        if (*from) {
            const char *p = text;
            const char *hit;
            while ((hit = strstr(p, from)) != NULL) {
                buf_put(&out, p, (size_t)(hit - p));
                buf_puts(&out, to);
                p = hit + strlen(from);
            }
            buf_puts(&out, p);
        } else {
            buf_puts(&out, text);
        }
        free(from);
        free(to);
        free(text);
    } else if (!strncmp(inner, "if", fname_len) && fname_len == 2 && nargs >= 1) {
        char *cond = mv_expand(args[0], depth + 1);
        char *trimmed = cond;
        while (*trimmed == ' ' || *trimmed == '\t') trimmed++;
        size_t len = strlen(trimmed);
        while (len && (trimmed[len - 1] == ' ' || trimmed[len - 1] == '\t')) trimmed[--len] = '\0';
        const char *branch_text = NULL;
        if (*trimmed && nargs > 1) branch_text = args[1];
        else if (!*trimmed && nargs > 2) branch_text = args[2];
        if (branch_text) {
            char *branch = mv_expand(branch_text, depth + 1);
            buf_puts(&out, branch);
            free(branch);
        }
        free(cond);
    } else if (!strncmp(inner, "or", fname_len) && fname_len == 2) {
        for (int i = 0; i < nargs; i++) {
            char *value = mv_expand(args[i], depth + 1);
            if (value[0]) {
                buf_puts(&out, value);
                free(value);
                break;
            }
            free(value);
        }
    } else if (!strncmp(inner, "and", fname_len) && fname_len == 3) {
        char *last = NULL;
        int ok = 1;
        for (int i = 0; i < nargs; i++) {
            free(last);
            last = mv_expand(args[i], depth + 1);
            if (!last[0]) ok = 0;
        }
        if (ok && last) buf_puts(&out, last);
        free(last);
    } else if (!strncmp(inner, "firstword", fname_len) && fname_len == 9) {
        char *list = mv_expand(rest, depth + 1);
        int nw = 0;
        char **words = split_words(list, &nw);
        if (nw) buf_puts(&out, words[0]);
        free_words(words, nw);
        free(list);
    } else if (!strncmp(inner, "lastword", fname_len) && fname_len == 8) {
        char *list = mv_expand(rest, depth + 1);
        int nw = 0;
        char **words = split_words(list, &nw);
        if (nw) buf_puts(&out, words[nw - 1]);
        free_words(words, nw);
        free(list);
    } else if (!strncmp(inner, "words", fname_len) && fname_len == 5) {
        char *list = mv_expand(rest, depth + 1);
        int nw = 0;
        char **words = split_words(list, &nw);
        snprintf(tmp, sizeof(tmp), "%d", nw);
        buf_puts(&out, tmp);
        free_words(words, nw);
        free(list);
    } else if (!strncmp(inner, "word", fname_len) && fname_len == 4 && nargs >= 2) {
        char *num = mv_expand(args[0], depth + 1);
        char *list = mv_expand(args[1], depth + 1);
        int nw = 0;
        char **words = split_words(list, &nw);
        int index = atoi(num);
        if (index >= 1 && index <= nw) buf_puts(&out, words[index - 1]);
        free_words(words, nw);
        free(num);
        free(list);
    } else if (!strncmp(inner, "dir", fname_len) && fname_len == 3) {
        char *list = mv_expand(rest, depth + 1);
        int nw = 0;
        char **words = split_words(list, &nw);
        for (int i = 0; i < nw; i++) {
            char *slash = strrchr(words[i], '/');
            if (i) buf_puts(&out, " ");
            if (slash) buf_put(&out, words[i], (size_t)(slash - words[i] + 1));
            else buf_puts(&out, "./");
        }
        free_words(words, nw);
        free(list);
    } else if (!strncmp(inner, "notdir", fname_len) && fname_len == 6) {
        char *list = mv_expand(rest, depth + 1);
        int nw = 0;
        char **words = split_words(list, &nw);
        for (int i = 0; i < nw; i++) {
            char *slash = strrchr(words[i], '/');
            if (i) buf_puts(&out, " ");
            buf_puts(&out, slash ? slash + 1 : words[i]);
        }
        free_words(words, nw);
        free(list);
    } else if (!strncmp(inner, "basename", fname_len) && fname_len == 8) {
        char *list = mv_expand(rest, depth + 1);
        int nw = 0;
        char **words = split_words(list, &nw);
        for (int i = 0; i < nw; i++) {
            char *dot = strrchr(words[i], '.');
            char *slash = strrchr(words[i], '/');
            if (i) buf_puts(&out, " ");
            if (dot && (!slash || dot > slash)) buf_put(&out, words[i], (size_t)(dot - words[i]));
            else buf_puts(&out, words[i]);
        }
        free_words(words, nw);
        free(list);
    } else if (!strncmp(inner, "findstring", fname_len) && fname_len == 10 && nargs >= 2) {
        char *needle = mv_expand(args[0], depth + 1);
        char *haystack = mv_expand(args[1], depth + 1);
        if (strstr(haystack, needle)) buf_puts(&out, needle);
        free(needle);
        free(haystack);
    } else {
        /* $(VAR:pat=repl) substitution references and unsupported
         * functions ($(shell ...), $(call ...), ...) expand empty,
         * mirroring the enumeration prototype. */
        const char *colon = strchr(inner, ':');
        const char *eq = colon ? strchr(colon, '=') : NULL;
        if (colon && eq && colon != inner) {
            char *name = xstrndup(inner, (size_t)(colon - inner));
            char *pat = xstrndup(colon + 1, (size_t)(eq - colon - 1));
            char *base = mv_get(name, depth + 1);
            int nw = 0;
            char **words = split_words(base, &nw);
            for (int i = 0; i < nw; i++) {
                char stem[CFPKG_PATH_MAX];
                if (i) buf_puts(&out, " ");
                if (pattern_match(pat, words[i], stem, sizeof(stem))) {
                    const char *repl = eq + 1;
                    for (const char *p = repl; *p; p++) {
                        if (*p == '%') buf_puts(&out, stem);
                        else buf_put(&out, p, 1);
                    }
                } else {
                    buf_puts(&out, words[i]);
                }
            }
            free_words(words, nw);
            free(name);
            free(pat);
            free(base);
        }
    }
    free(buffer);
    free(args);
    buf_put(&out, "", 1);
    return (char *)out.data;
}

static char *mv_expand(const char *text, int depth) {
    if (depth > 40 || !strchr(text, '$')) return xstrdup(text);
    Buf out = {0};
    const char *p = text;
    while (*p) {
        if (p[0] == '$' && p[1] == '(') {
            int nest = 1;
            const char *q = p + 2;
            while (*q && nest) {
                if (*q == '(') nest++;
                else if (*q == ')') nest--;
                q++;
            }
            if (nest) break;
            char *inner = xstrndup(p + 2, (size_t)(q - p - 3));
            char *value = eval_make_func(inner, depth + 1);
            buf_puts(&out, value);
            free(inner);
            free(value);
            p = q;
        } else if (p[0] == '$' && p[1]) {
            char name[2] = {p[1], '\0'};
            char *value = mv_get(name, depth + 1);
            buf_puts(&out, value);
            free(value);
            p += 2;
        } else {
            buf_put(&out, p, 1);
            p++;
        }
    }
    buf_put(&out, "", 1);
    return (char *)out.data;
}

static void mv_assign(const char *name, int op, const char *value) {
    /* op: 0 '=', 1 ':=', 2 '+=', 3 '?=' */
    MVar *var = mv_find(name);
    if (op == 3 && var) return;
    if (op == 1) {
        char *expanded = mv_expand(value, 0);
        mv_set_raw(name, expanded, 1);
        free(expanded);
        return;
    }
    if (op == 2 && var) {
        Buf joined = {0};
        if (var->simple) {
            char *expanded = mv_expand(value, 0);
            if (var->value[0]) {
                buf_puts(&joined, var->value);
                buf_puts(&joined, " ");
            }
            buf_puts(&joined, expanded);
            free(expanded);
        } else {
            if (var->value[0]) {
                buf_puts(&joined, var->value);
                buf_puts(&joined, " ");
            }
            buf_puts(&joined, value);
        }
        buf_put(&joined, "", 1);
        mv_set_raw(name, (const char *)joined.data, var->simple);
        free(joined.data);
        return;
    }
    mv_set_raw(name, value, 0);
}

struct cond_frame {
    int parent_active;
    int cond;
};
static struct cond_frame g_cond_stack[128];
static int g_cond_sp;

static int cond_active(void) {
    for (int i = 0; i < g_cond_sp; i++)
        if (!g_cond_stack[i].cond) return 0;
    return 1;
}

static void strip_trailing(char *s) {
    size_t len = strlen(s);
    while (len && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r')) s[--len] = '\0';
}

static void process_make_lines(char *text) {
    /* join continuations in place: backslash-newline becomes space */
    for (char *p = text; *p; p++) {
        if (p[0] == '\\' && p[1] == '\n') {
            p[0] = ' ';
            p[1] = ' ';
        }
    }
    g_cond_sp = 0;
    char *cursor = text;
    while (*cursor) {
        char *line_end = strchr(cursor, '\n');
        size_t len = line_end ? (size_t)(line_end - cursor) : strlen(cursor);
        char *line = xstrndup(cursor, len);
        cursor = line_end ? line_end + 1 : cursor + len;
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        /* trim leading space */
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        strip_trailing(s);
        if (!*s) {
            free(line);
            continue;
        }
        int handled = 1;
        if (!strncmp(s, "ifeq", 4) && strchr(s, '(')) {
            const char *open = strchr(s, '(');
            const char *close_end = strrchr(s, ')');
            char *args_buf = NULL;
            char **args = NULL;
            int nargs = 0;
            char *left = xstrdup("");
            char *right = xstrdup("");
            if (close_end && close_end > open) {
                char *inner = xstrndup(open + 1, (size_t)(close_end - open - 1));
                nargs = split_top_commas(inner, &args_buf, &args);
                if (nargs >= 2) {
                    free(left);
                    free(right);
                    left = mv_expand(args[0], 0);
                    right = mv_expand(args[1], 0);
                }
                free(inner);
            }
            int cond = cond_active() && nargs >= 2 && !strcmp(left, right);
            free(left);
            free(right);
            free(args_buf);
            free(args);
            if (g_cond_sp < 128) {
                g_cond_stack[g_cond_sp].parent_active = cond_active();
                g_cond_stack[g_cond_sp].cond = cond;
                g_cond_sp++;
            }
        } else if (!strncmp(s, "ifneq", 5) && strchr(s, '(')) {
            const char *open = strchr(s, '(');
            const char *close_end = strrchr(s, ')');
            char *args_buf = NULL;
            char **args = NULL;
            int nargs = 0;
            char *left = xstrdup("");
            char *right = xstrdup("");
            if (close_end && close_end > open) {
                char *inner = xstrndup(open + 1, (size_t)(close_end - open - 1));
                nargs = split_top_commas(inner, &args_buf, &args);
                if (nargs >= 2) {
                    free(left);
                    free(right);
                    left = mv_expand(args[0], 0);
                    right = mv_expand(args[1], 0);
                }
                free(inner);
            }
            int cond = cond_active() && !(nargs >= 2 && !strcmp(left, right));
            free(left);
            free(right);
            free(args_buf);
            free(args);
            if (g_cond_sp < 128) {
                g_cond_stack[g_cond_sp].parent_active = cond_active();
                g_cond_stack[g_cond_sp].cond = cond;
                g_cond_sp++;
            }
        } else if (!strncmp(s, "ifdef", 5) && (s[5] == ' ' || s[5] == '\t')) {
            const char *name = s + 5;
            while (*name == ' ' || *name == '\t') name++;
            const char *end = name;
            while (*end && *end != ' ' && *end != '\t') end++;
            char *copy = xstrndup(name, (size_t)(end - name));
            char *value = mv_get(copy, 0);
            int cond = cond_active() && mv_find(copy) && value[0] != '\0';
            free(copy);
            free(value);
            if (g_cond_sp < 128) {
                g_cond_stack[g_cond_sp].parent_active = cond_active();
                g_cond_stack[g_cond_sp].cond = cond;
                g_cond_sp++;
            }
        } else if (!strncmp(s, "ifndef", 6) && (s[6] == ' ' || s[6] == '\t')) {
            const char *name = s + 6;
            while (*name == ' ' || *name == '\t') name++;
            const char *end = name;
            while (*end && *end != ' ' && *end != '\t') end++;
            char *copy = xstrndup(name, (size_t)(end - name));
            char *value = mv_get(copy, 0);
            int cond = cond_active() && !(mv_find(copy) && value[0] != '\0');
            free(copy);
            free(value);
            if (g_cond_sp < 128) {
                g_cond_stack[g_cond_sp].parent_active = cond_active();
                g_cond_stack[g_cond_sp].cond = cond;
                g_cond_sp++;
            }
        } else if (!strcmp(s, "else") || !strncmp(s, "else ", 5)) {
            if (g_cond_sp > 0) {
                struct cond_frame *frame = &g_cond_stack[g_cond_sp - 1];
                frame->cond = frame->parent_active && !frame->cond;
            }
        } else if (!strcmp(s, "endif")) {
            if (g_cond_sp > 0) g_cond_sp--;
        } else if (!cond_active()) {
            /* skipped */
        } else if (!strncmp(s, "include ", 8) || !strncmp(s, "-include ", 9)) {
            /* included fragments do not contribute obj lists here */
        } else {
            handled = 0;
        }
        if (!handled && cond_active()) {
            /* assignment?  find top-level '='; LHS must be a plain name */
            char *eq = strchr(s, '=');
            if (eq && eq != s) {
                char *lhs_end = eq;
                int op = 0;
                if (eq > s && eq[-1] == ':') { op = 1; lhs_end = eq - 1; }
                else if (eq > s && eq[-1] == '+') { op = 2; lhs_end = eq - 1; }
                else if (eq > s && eq[-1] == '?') { op = 3; lhs_end = eq - 1; }
                while (lhs_end > s && (lhs_end[-1] == ' ' || lhs_end[-1] == '\t')) lhs_end--;
                char *name = xstrndup(s, (size_t)(lhs_end - s));
                /* strip leading export/override */
                char *eff_name = name;
                if (!strncmp(eff_name, "export ", 7)) eff_name += 7;
                if (!strncmp(eff_name, "override ", 9)) eff_name += 9;
                int valid = *eff_name != '\0';
                for (const char *p = eff_name; *p && valid; p++) {
                    if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                          (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' ||
                          *p == '.' || *p == '$' || *p == '(' || *p == ')'))
                        valid = 0;
                }
                if (valid) {
                    const char *value = eq + 1;
                    while (*value == ' ' || *value == '\t') value++;
                    char *expanded_name = strchr(eff_name, '$')
                        ? mv_expand(eff_name, 0) : xstrdup(eff_name);
                    mv_assign(expanded_name, op, value);
                    free(expanded_name);
                }
                free(name);
            }
        }
        free(line);
    }
}

typedef struct {
    char *stem;      /* object basename without .o */
    char **parts;
    int nparts;
} Composite;

typedef struct {
    char *stem;      /* file stem for CFLAGS_<stem>.o / AFLAGS_<stem>.o */
    char **tokens;
    int ntokens;
    int is_asm;
} FileFlags;

typedef struct {
    char *dir;       /* relative dir, "" for root */
    char **obj_y, **obj_m, **lib_y, **always_y;
    int n_obj_y, n_obj_m, n_lib_y, n_always_y;
    char **ccflags_y, **subdir_ccflags_y, **kbuild_cflags, **extra_cflags;
    int n_ccflags, n_subdir_ccflags, n_kbuild_cflags, n_extra_cflags;
    char **asflags_y, **extra_aflags;
    int n_asflags, n_extra_aflags;
    Composite *composites;
    int n_composites;
    FileFlags *file_flags;
    int n_file_flags;
} DirInfo;

static DirInfo *g_dirs;
static size_t g_dir_count, g_dir_cap;
static const char *g_srcdir;
static const char *g_argv0;

static char *path_join2(const char *a, const char *b) {
    Buf out = {0};
    if (a && *a) {
        buf_puts(&out, a);
        if (a[strlen(a) - 1] != '/') buf_put(&out, "/", 1);
    }
    buf_puts(&out, b);
    buf_put(&out, "", 1);
    return (char *)out.data;
}

static int file_exists_under(const char *rel) {
    Buf path = {0};
    buf_puts(&path, g_srcdir);
    buf_puts(&path, "/");
    buf_puts(&path, rel);
    buf_put(&path, "", 1);
    int exists = cfpkg_is_regular_file((const char *)path.data);
    free(path.data);
    return exists;
}

static int var_is_kept_global(const char *name) {
    static const char *const keep[] = {
        "ARCH", "SRCARCH", "SUBARCH", "KERNELVERSION", "ARCH_CORE",
        "ARCH_LIB", "ARCH_DRIVERS", "BITS", "srctree",
    };
    if (!strncmp(name, "CONFIG_", 7)) return 1;
    for (size_t i = 0; i < sizeof(keep) / sizeof(keep[0]); i++)
        if (!strcmp(name, keep[i])) return 1;
    return 0;
}

static char **harvest_var(const char *name, int *count_out) {
    char *value = mv_get(name, 0);
    char **words = split_words(value, count_out);
    free(value);
    return words;
}

static int process_build_dir(const char *dir) {
    /* fresh per-dir variables, keeping globals */
    for (size_t i = 0; i < g_mvar_count;) {
        if (!var_is_kept_global(g_mvars[i].name)) {
            free(g_mvars[i].name);
            free(g_mvars[i].value);
            g_mvars[i] = g_mvars[g_mvar_count - 1];
            g_mvar_count--;
        } else {
            i++;
        }
    }
    mv_set_raw("obj", dir, 1);
    mv_set_raw("src", dir[0] ? dir : ".", 1);

    char relpath[CFPKG_PATH_MAX];
    snprintf(relpath, sizeof(relpath), "%s/Kbuild", dir[0] ? dir : ".");
    if (!file_exists_under(relpath))
        snprintf(relpath, sizeof(relpath), "%s/Makefile", dir[0] ? dir : ".");
    char *full = path_join2(g_srcdir, dir[0] ? relpath : "");
    /* root: relpath already has ./ prefix handling below */
    if (!dir[0]) {
        free(full);
        full = path_join2(g_srcdir, strchr(relpath, '/') ? relpath + 2 : relpath);
    }
    unsigned char *data = NULL;
    size_t length = 0;
    if (read_whole(full, &data, &length) != 0) {
        free(full);
        return -1;
    }
    free(full);
    process_make_lines((char *)data);
    free(data);

    if (g_dir_count >= g_dir_cap) {
        g_dir_cap = g_dir_cap ? g_dir_cap * 2 : 128;
        g_dirs = (DirInfo *)realloc(g_dirs, g_dir_cap * sizeof(*g_dirs));
        if (!g_dirs) exit(1);
    }
    DirInfo *info = &g_dirs[g_dir_count++];
    memset(info, 0, sizeof(*info));
    info->dir = xstrdup(dir);
    info->obj_y = harvest_var("obj-y", &info->n_obj_y);
    info->obj_m = harvest_var("obj-m", &info->n_obj_m);
    info->lib_y = harvest_var("lib-y", &info->n_lib_y);
    info->always_y = harvest_var("always-y", &info->n_always_y);
    info->ccflags_y = harvest_var("ccflags-y", &info->n_ccflags);
    info->subdir_ccflags_y = harvest_var("subdir-ccflags-y", &info->n_subdir_ccflags);
    info->kbuild_cflags = harvest_var("KBUILD_CFLAGS", &info->n_kbuild_cflags);
    info->extra_cflags = harvest_var("EXTRA_CFLAGS", &info->n_extra_cflags);
    info->asflags_y = harvest_var("asflags-y", &info->n_asflags);
    info->extra_aflags = harvest_var("EXTRA_AFLAGS", &info->n_extra_aflags);

    /* composites + per-file flags from the live variable table */
    char **lists[3] = {info->obj_y, info->lib_y, info->always_y};
    int counts[3] = {info->n_obj_y, info->n_lib_y, info->n_always_y};
    for (int li = 0; li < 3; li++) {
        for (int i = 0; i < counts[li]; i++) {
            const char *tok = lists[li][i];
            size_t tlen = strlen(tok);
            if (tlen < 3 || strcmp(tok + tlen - 2, ".o")) continue;
            char *base = xstrndup(tok, tlen - 2);
            int dup = 0;
            for (int c = 0; c < info->n_composites; c++)
                if (!strcmp(info->composites[c].stem, base)) dup = 1;
            if (dup) {
                free(base);
                continue;
            }
            const char *suffixes[3] = {"-y", "-m", "-objs"};
            for (int s = 0; s < 3; s++) {
                char cand[CFPKG_PATH_MAX];
                snprintf(cand, sizeof(cand), "%s%s", base, suffixes[s]);
                MVar *var = mv_find(cand);
                if (var) {
                    info->composites = (Composite *)realloc(
                        info->composites, (size_t)(info->n_composites + 1) * sizeof(Composite));
                    if (!info->composites) exit(1);
                    Composite *comp = &info->composites[info->n_composites++];
                    comp->stem = xstrdup(base);
                    char *expanded = mv_expand(var->value, 0);
                    comp->parts = split_words(expanded, &comp->nparts);
                    free(expanded);
                    break;
                }
            }
            free(base);
        }
    }
    for (size_t i = 0; i < g_mvar_count; i++) {
        const char *name = g_mvars[i].name;
        size_t nlen = strlen(name);
        if ((strncmp(name, "CFLAGS_", 7) == 0 || strncmp(name, "AFLAGS_", 7) == 0) &&
            nlen > 9 && !strcmp(name + nlen - 2, ".o")) {
            info->file_flags = (FileFlags *)realloc(
                info->file_flags, (size_t)(info->n_file_flags + 1) * sizeof(FileFlags));
            if (!info->file_flags) exit(1);
            FileFlags *ff = &info->file_flags[info->n_file_flags++];
            ff->is_asm = !strncmp(name, "AFLAGS_", 7);
            ff->stem = xstrndup(name + 7, nlen - 7 - 2);
            char *expanded = mv_expand(g_mvars[i].value, 0);
            ff->tokens = split_words(expanded, &ff->ntokens);
            free(expanded);
        }
    }
    return 0;
}

static const DirInfo *find_dir(const char *dir) {
    for (size_t i = 0; i < g_dir_count; i++)
        if (!strcmp(g_dirs[i].dir, dir)) return &g_dirs[i];
    return NULL;
}

static int dir_excluded(const char *dir) {
    static const char *const excluded[] = {
        "arch/x86/boot", "arch/x86/realmode/rm",
        "arch/x86/purgatory",
    };
    for (size_t i = 0; i < sizeof(excluded) / sizeof(excluded[0]); i++) {
        size_t len = strlen(excluded[i]);
        if (!strncmp(dir, excluded[i], len) && (dir[len] == '\0' || dir[len] == '/'))
            return 1;
    }
    return 0;
}

static char **g_seen_dirs;
static size_t g_seen_count;

static void walk_build_dir(const char *dir) {
    if (getenv("CFPKG_KERNEL_DEBUG"))
        fprintf(stderr, "[walk] %s\n", dir[0] ? dir : ".");
    if (dir_excluded(dir)) return;
    for (size_t i = 0; i < g_seen_count; i++)
        if (!strcmp(g_seen_dirs[i], dir)) return;
    g_seen_dirs = (char **)realloc(g_seen_dirs, (g_seen_count + 1) * sizeof(char *));
    if (!g_seen_dirs) exit(1);
    g_seen_dirs[g_seen_count++] = xstrdup(dir);
    if (process_build_dir(dir) != 0) return;
    const DirInfo *info = find_dir(dir);
    if (!info) return;
    /* Snapshot the token arrays: recursion appends to g_dirs and may
     * realloc it, invalidating `info` itself (the arrays are stable). */
    char **lists[2] = {info->obj_y, info->obj_m};
    int counts[2] = {info->n_obj_y, info->n_obj_m};
    for (int li = 0; li < 2; li++) {
        for (int i = 0; i < counts[li]; i++) {
            const char *tok = lists[li][i];
            size_t tlen = strlen(tok);
            if (tlen && tok[tlen - 1] == '/') {
                char child[CFPKG_PATH_MAX];
                char *base = xstrndup(tok, tlen - 1);
                if (dir[0]) snprintf(child, sizeof(child), "%s/%s", dir, base);
                else snprintf(child, sizeof(child), "%s", base);
                free(base);
                walk_build_dir(child);
            }
        }
    }
}

typedef struct {
    char *src;         /* C source, relative */
    char *obj;         /* object, relative */
    char *comp_obj;    /* composite parent object or NULL */
    char **flags;
    int nflags;
} TU;

static const char *const g_x86_base_flags[] = {
    "-nostdinc", "-I./arch/x86/include", "-I./arch/x86/include/generated",
    "-I./include", "-I./arch/x86/include/uapi",
    "-I./arch/x86/include/generated/uapi", "-I./include/uapi",
    "-I./include/generated/uapi",
    "-include", "./include/linux/compiler-version.h",
    "-include", "./include/linux/kconfig.h",
    "-include", "./include/linux/compiler_types.h",
    "-D__KERNEL__", "-std=gnu11", "-funsigned-char",
    "-mno-sse", "-mno-mmx", "-mno-sse2", "-mno-3dnow", "-mno-avx",
    "-mno-80387", "-mno-fp-ret-in-387", "-mno-red-zone", "-mcmodel=kernel",
};
#define X86_BASE_FLAGS_COUNT (sizeof(g_x86_base_flags) / sizeof(g_x86_base_flags[0]))

static void tu_add_flag(TU *tu, const char *flag) {
    tu->flags = (char **)realloc(tu->flags, (size_t)(tu->nflags + 1) * sizeof(char *));
    if (!tu->flags) exit(1);
    tu->flags[tu->nflags++] = xstrdup(flag);
}

static void tu_add_flags(TU *tu, char **tokens, int count) {
    for (int i = 0; i < count; i++) tu_add_flag(tu, tokens[i]);
}

static char *sanitize_stem(const char *stem) {
    char *copy = xstrdup(stem);
    for (char *p = copy; *p; p++)
        if (*p == '-') *p = '_';
    return copy;
}

static char *strip_suffix(const char *path, const char *suffix) {
    size_t len = strlen(path), slen = strlen(suffix);
    if (len >= slen && !strcmp(path + len - slen, suffix))
        return xstrndup(path, len - slen);
    return xstrdup(path);
}

static void collect_dir_subdir_ccflags(const char *dir, TU *tu) {
    /* accumulate subdir-ccflags-y from root down to dir (inclusive) */
    char current[CFPKG_PATH_MAX] = "";
    const char *p = dir;
    if (!*p || !strcmp(p, ".")) return;
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t seglen = slash ? (size_t)(slash - p) : strlen(p);
        if (current[0]) strncat(current, "/", sizeof(current) - strlen(current) - 1);
        strncat(current, p, seglen < sizeof(current) - strlen(current) - 1
                               ? seglen
                               : sizeof(current) - strlen(current) - 1);
        const DirInfo *info = find_dir(current);
        if (info) tu_add_flags(tu, info->subdir_ccflags_y, info->n_subdir_ccflags);
        if (!slash) break;
        p = slash + 1;
    }
}

static const char *const g_x86_asm_base_flags[] = {
    "-nostdinc", "-I./arch/x86/include", "-I./arch/x86/include/generated",
    "-I./include", "-I./arch/x86/include/uapi",
    "-I./arch/x86/include/generated/uapi", "-I./include/uapi",
    "-I./include/generated/uapi",
    "-include", "./include/linux/compiler-version.h",
    "-include", "./include/linux/kconfig.h",
    "-D__KERNEL__", "-D__ASSEMBLY__", "-fno-PIE", "-m64",
};
#define X86_ASM_BASE_FLAGS_COUNT (sizeof(g_x86_asm_base_flags) / sizeof(g_x86_asm_base_flags[0]))

static TU *g_tus;
static size_t g_tu_count, g_tu_cap;
static TU *g_asm_tus;
static size_t g_asm_count, g_asm_cap;

static void tu_push(TU **list, size_t *count, size_t *cap, TU *tu) {
    if (*count >= *cap) {
        *cap = *cap ? *cap * 2 : 256;
        *list = (TU *)realloc(*list, *cap * sizeof(TU));
        if (!*list) exit(1);
    }
    (*list)[(*count)++] = *tu;
}

static int tu_seen(const char *src) {
    for (size_t i = 0; i < g_tu_count; i++)
        if (!strcmp(g_tus[i].src, src)) return 1;
    return 0;
}

static void add_tu(const char *dir, const char *srcbase_o, const char *comp_base) {
    /* srcbase_o is "<stem>.o" */
    char rel_src[CFPKG_PATH_MAX];
    char rel_obj[CFPKG_PATH_MAX];
    snprintf(rel_obj, sizeof(rel_obj), "%s/%s", dir, srcbase_o);
    if (!dir[0]) snprintf(rel_obj, sizeof(rel_obj), "%s", srcbase_o);
    char *stem = strip_suffix(srcbase_o, ".o");
    snprintf(rel_src, sizeof(rel_src), "%s/%s.c", dir, stem);
    if (!dir[0]) snprintf(rel_src, sizeof(rel_src), "%s.c", stem);
    char rel_asm[CFPKG_PATH_MAX];
    snprintf(rel_asm, sizeof(rel_asm), "%s/%s.S", dir, stem);
    if (!dir[0]) snprintf(rel_asm, sizeof(rel_asm), "%s.S", stem);

    int have_c = file_exists_under(rel_src);
    int have_s = file_exists_under(rel_asm);
    if (!have_c && !have_s) {
        fprintf(stderr, "cfpkg kernel: warning: no source for %s (missing generated file?)\n", rel_obj);
        free(stem);
        return;
    }
    if (tu_seen(rel_src)) {
        free(stem);
        return;
    }
    const DirInfo *info = find_dir(dir);
    TU tu;
    memset(&tu, 0, sizeof(tu));
    tu.src = xstrdup(have_c ? rel_src : rel_asm);
    tu.obj = xstrdup(rel_obj);
    tu.comp_obj = NULL;
    if (comp_base) {
        tu.comp_obj = path_join2(dir, "");
        /* rebuild as dir/<comp_base>.o */
        free(tu.comp_obj);
        char joined[CFPKG_PATH_MAX];
        snprintf(joined, sizeof(joined), "%s/%s.o", dir, comp_base);
        if (!dir[0]) snprintf(joined, sizeof(joined), "%s.o", comp_base);
        tu.comp_obj = xstrdup(joined);
    }
    if (!have_c) {
        for (size_t i = 0; i < X86_ASM_BASE_FLAGS_COUNT; i++)
            tu_add_flag(&tu, g_x86_asm_base_flags[i]);
        if (info) {
            tu_add_flags(&tu, info->asflags_y, info->n_asflags);
            tu_add_flags(&tu, info->extra_aflags, info->n_extra_aflags);
            for (int i = 0; i < info->n_file_flags; i++) {
                if (info->file_flags[i].is_asm && !strcmp(info->file_flags[i].stem, stem))
                    tu_add_flags(&tu, info->file_flags[i].tokens, info->file_flags[i].ntokens);
            }
        }
        {
            char define_buf[CFPKG_PATH_MAX];
            char *modfile = strip_suffix(rel_asm, ".S");
            if (comp_base) {
                free(modfile);
                char joined[CFPKG_PATH_MAX];
                snprintf(joined, sizeof(joined), "%s/%s", dir, comp_base);
                if (!dir[0]) snprintf(joined, sizeof(joined), "%s", comp_base);
                modfile = xstrdup(joined);
            }
            const char *stem_base = strrchr(stem, '/');
            stem_base = stem_base ? stem_base + 1 : stem;
            char *base_san = sanitize_stem(stem_base);
            char *modname_raw = comp_base ? xstrdup(comp_base) : xstrdup(stem_base);
            char *modname_san = sanitize_stem(modname_raw);
            snprintf(define_buf, sizeof(define_buf), "-DKBUILD_MODFILE=\"%s\"", modfile);
            tu_add_flag(&tu, define_buf);
            snprintf(define_buf, sizeof(define_buf), "-DKBUILD_MODNAME=\"%s\"", modname_san);
            tu_add_flag(&tu, define_buf);
            snprintf(define_buf, sizeof(define_buf), "-D__KBUILD_MODNAME=kmod_%s", modname_san);
            tu_add_flag(&tu, define_buf);
            free(modfile);
            free(base_san);
            free(modname_raw);
            free(modname_san);
        }
        tu_push(&g_asm_tus, &g_asm_count, &g_asm_cap, &tu);
        free(stem);
        return;
    }
    for (size_t i = 0; i < X86_BASE_FLAGS_COUNT; i++)
        tu_add_flag(&tu, g_x86_base_flags[i]);
    tu_add_flag(&tu, mv_find("CONFIG_CC_OPTIMIZE_FOR_SIZE") ? "-Os" : "-O2");
    if (info) {
        tu_add_flags(&tu, info->ccflags_y, info->n_ccflags);
        tu_add_flags(&tu, info->kbuild_cflags, info->n_kbuild_cflags);
        tu_add_flags(&tu, info->extra_cflags, info->n_extra_cflags);
    }
    collect_dir_subdir_ccflags(dir, &tu);
    if (info) {
        for (int i = 0; i < info->n_file_flags; i++) {
            if (!info->file_flags[i].is_asm && !strcmp(info->file_flags[i].stem, stem))
                tu_add_flags(&tu, info->file_flags[i].tokens, info->file_flags[i].ntokens);
        }
    }
    /* basename defines, in kbuild order */
    char define_buf[CFPKG_PATH_MAX];
    const char *modfile_stem_src = rel_src;
    char *modfile = strip_suffix(modfile_stem_src, ".c");
    if (comp_base) {
        free(modfile);
        char joined[CFPKG_PATH_MAX];
        snprintf(joined, sizeof(joined), "%s/%s", dir, comp_base);
        if (!dir[0]) snprintf(joined, sizeof(joined), "%s", comp_base);
        modfile = xstrdup(joined);
    }
    const char *stem_base = strrchr(stem, '/');
    stem_base = stem_base ? stem_base + 1 : stem;
    char *base_san = sanitize_stem(stem_base);
    char *modname_raw = comp_base ? xstrdup(comp_base) : xstrdup(stem);
    char *modname_san = sanitize_stem(modname_raw);
    snprintf(define_buf, sizeof(define_buf), "-DKBUILD_MODFILE=\"%s\"", modfile);
    tu_add_flag(&tu, define_buf);
    snprintf(define_buf, sizeof(define_buf), "-DKBUILD_BASENAME=\"%s\"", base_san);
    tu_add_flag(&tu, define_buf);
    snprintf(define_buf, sizeof(define_buf), "-DKBUILD_MODNAME=\"%s\"", modname_san);
    tu_add_flag(&tu, define_buf);
    snprintf(define_buf, sizeof(define_buf), "-D__KBUILD_MODNAME=kmod_%s", modname_san);
    tu_add_flag(&tu, define_buf);
    free(modfile);
    free(base_san);
    free(modname_raw);
    free(modname_san);
    tu_push(&g_tus, &g_tu_count, &g_tu_cap, &tu);
    free(stem);
}

static void build_collect_tus(void) {
    for (size_t d = 0; d < g_dir_count; d++) {
        const DirInfo *info = &g_dirs[d];
        char **lists[3] = {info->obj_y, info->lib_y, info->always_y};
        int counts[3] = {info->n_obj_y, info->n_lib_y, info->n_always_y};
        for (int li = 0; li < 3; li++) {
            for (int i = 0; i < counts[li]; i++) {
                const char *tok = lists[li][i];
                size_t tlen = strlen(tok);
                if (tlen < 3 || tok[tlen - 1] == '/' || strcmp(tok + tlen - 2, ".o"))
                    continue;
                char *base = xstrndup(tok, tlen - 2);
                const Composite *comp = NULL;
                for (int c = 0; c < info->n_composites; c++) {
                    if (!strcmp(info->composites[c].stem, base)) {
                        comp = &info->composites[c];
                        break;
                    }
                }
                if (comp) {
                    for (int p = 0; p < comp->nparts; p++) {
                        const char *part = comp->parts[p];
                        size_t plen = strlen(part);
                        if (plen < 3 || strcmp(part + plen - 2, ".o")) continue;
                        add_tu(info->dir, part, base);
                    }
                } else {
                    add_tu(info->dir, tok, NULL);
                }
                free(base);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* generated headers                                                   */

static int run_in_dir(char *const argv[], const char *dir) {
#ifdef _WIN32
    {
        char saved_cwd[CFPKG_PATH_MAX];
        int have_saved = 0;
        if (dir) {
            have_saved = _getcwd(saved_cwd, (int)sizeof(saved_cwd)) != NULL;
            if (_chdir(dir) != 0) return 127;
        }
        intptr_t rc = _spawnvp(P_WAIT, argv[0], argv);
        if (have_saved) _chdir(saved_cwd);
        return rc < 0 ? 127 : (int)rc;
    }
#else
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (dir && chdir(dir) != 0) _exit(127);
        execvp(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
#endif
}

/* Linker-script preprocessing via cfabric --preprocess-only (replaces the
 * gcc -E -P steps).  cfabric_path may be NULL, in which case the cfabric
 * binary is located the same way compile.h generation finds it. */
static int kernel_gen_ld_script(const char *srcdir, const char *cfabric_path,
                                const char *in_rel, const char *out_rel,
                                const char *const *extra, int n_extra,
                                const char *arch, const char *target) {
    char error[512];
    char *resolved = NULL;
    if (!cfabric_path) {
        resolved = cfpkg_find_cfabric(NULL, g_argv0, error, sizeof(error));
        if (!resolved) {
            fprintf(stderr, "cfpkg kernel: locates cfabric failed: %s\n", error);
            return -1;
        }
        cfabric_path = resolved;
    }
    static const char *const common_flags[] = {
        "-nostdinc",     "-I./arch/x86/include", "-I./arch/x86/include/generated",
        "-I./include",  "-I./arch/x86/include/uapi",
        "-I./arch/x86/include/generated/uapi",   "-I./include/uapi",
        "-I./include/generated/uapi", "-include", "./include/linux/compiler-version.h",
        "-include", "./include/linux/kconfig.h", "-D__KERNEL__",
        "-Ux86_64",    "-D__ASSEMBLY__",          "-DLINKER_SCRIPT",
    };
    char *argv[64];
    int argc = 0;
    argv[argc++] = (char *)cfabric_path;
    argv[argc++] = (char *)arch;
    argv[argc++] = (char *)target;
    argv[argc++] = "--preprocess-only";
    argv[argc++] = "-P";
    for (size_t i = 0; i < sizeof(common_flags) / sizeof(common_flags[0]); i++)
        argv[argc++] = (char *)common_flags[i];
    for (int i = 0; i < n_extra; i++) argv[argc++] = (char *)extra[i];
    argv[argc++] = "-o";
    argv[argc++] = (char *)out_rel;
    argv[argc++] = (char *)in_rel;
    argv[argc] = NULL;
    int rc = run_in_dir(argv, srcdir);
    free(resolved);
    if (rc != 0) {
        fprintf(stderr, "cfpkg kernel: generating %s failed (cfabric rc=%d)\n", out_rel, rc);
        return -1;
    }
    return 0;
}

static uint64_t tc_gcd(uint64_t a, uint64_t b) {
    while (b) {
        uint64_t t = b;
        b = a % b;
        a = t;
    }
    return a;
}

/* (n << shift) / d without a 128-bit division libcall: CFabric's
 * Windows-hosted build has no __udivti3 in the Windows CRT, and every valid
 * timeconst value fits in 64 bits. */
static uint64_t tc_muldiv(unsigned shift, uint64_t n, uint64_t d, int round_up) {
    uint64_t rem = 0, quot = 0;
    int started = 0;
    for (int i = 63; i >= -(int)shift; i--) {
        unsigned bit = (i >= 0) ? (unsigned)((n >> i) & 1u) : 0u;
        rem = (rem << 1) | bit;
        unsigned qb = rem >= d;
        if (qb) rem -= d;
        if (started || qb) {
            quot = (quot << 1) | qb;
            started = 1;
        }
    }
    if (round_up && rem) quot++;
    return quot;
}

static uint64_t tc_fmul(unsigned shift, uint64_t n, uint64_t d) {
    return tc_muldiv(shift, n, d, 1);
}

static uint64_t tc_fadj(unsigned shift, uint64_t n, uint64_t d) {
    uint64_t reduced = d / tc_gcd(n, d);
    return tc_muldiv(shift, reduced - 1, reduced, 0);
}

static unsigned tc_fmuls(unsigned bits, uint64_t n, uint64_t d) {
    for (unsigned s = 0;; s++) {
        if (tc_fmul(s, n, d) >= ((uint64_t)1 << (bits - 1))) return s;
    }
}

static void gen_timeconst_text(uint64_t hz, Buf *out) {
    char line[512];
    unsigned s;
    uint64_t cd;
    buf_puts(out, "/* Automatically generated by kernel/time/timeconst.bc */\n");
    snprintf(line, sizeof(line), "/* Time conversion constants for HZ == %llu */\n\n",
             (unsigned long long)hz);
    buf_puts(out, line);
    buf_puts(out, "#ifndef KERNEL_TIMECONST_H\n#define KERNEL_TIMECONST_H\n\n");
    buf_puts(out, "#include <linux/param.h>\n#include <linux/types.h>\n\n");
    snprintf(line, sizeof(line), "#if HZ != %llu\n", (unsigned long long)hz);
    buf_puts(out, line);
    buf_puts(out, "#error \"include/generated/timeconst.h has the wrong HZ value!\"\n#endif\n\n");
    if (hz < 2) {
        buf_puts(out, "#error Totally bogus HZ value!\n");
        return;
    }
    s = tc_fmuls(32, 1000, hz);
    snprintf(line, sizeof(line), "#define HZ_TO_MSEC_MUL32\tU64_C(0x%llX)\n",
             (unsigned long long)tc_fmul(s, 1000, hz));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define HZ_TO_MSEC_ADJ32\tU64_C(0x%llX)\n",
             (unsigned long long)tc_fadj(s, 1000, hz));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define HZ_TO_MSEC_SHR32\t%u\n", s);
    buf_puts(out, line);
    s = tc_fmuls(32, hz, 1000);
    snprintf(line, sizeof(line), "#define MSEC_TO_HZ_MUL32\tU64_C(0x%llX)\n",
             (unsigned long long)tc_fmul(s, hz, 1000));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define MSEC_TO_HZ_ADJ32\tU64_C(0x%llX)\n",
             (unsigned long long)tc_fadj(s, hz, 1000));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define MSEC_TO_HZ_SHR32\t%u\n", s);
    buf_puts(out, line);
    cd = tc_gcd(hz, 1000);
    snprintf(line, sizeof(line), "#define HZ_TO_MSEC_NUM\t\t%llu\n", (unsigned long long)(1000 / cd));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define HZ_TO_MSEC_DEN\t\t%llu\n", (unsigned long long)(hz / cd));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define MSEC_TO_HZ_NUM\t\t%llu\n", (unsigned long long)(hz / cd));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define MSEC_TO_HZ_DEN\t\t%llu\n\n", (unsigned long long)(1000 / cd));
    buf_puts(out, line);
    s = tc_fmuls(32, 1000000, hz);
    snprintf(line, sizeof(line), "#define HZ_TO_USEC_MUL32\tU64_C(0x%llX)\n",
             (unsigned long long)tc_fmul(s, 1000000, hz));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define HZ_TO_USEC_ADJ32\tU64_C(0x%llX)\n",
             (unsigned long long)tc_fadj(s, 1000000, hz));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define HZ_TO_USEC_SHR32\t%u\n", s);
    buf_puts(out, line);
    s = tc_fmuls(32, hz, 1000000);
    snprintf(line, sizeof(line), "#define USEC_TO_HZ_MUL32\tU64_C(0x%llX)\n",
             (unsigned long long)tc_fmul(s, hz, 1000000));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define USEC_TO_HZ_ADJ32\tU64_C(0x%llX)\n",
             (unsigned long long)tc_fadj(s, hz, 1000000));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define USEC_TO_HZ_SHR32\t%u\n", s);
    buf_puts(out, line);
    cd = tc_gcd(hz, 1000000);
    snprintf(line, sizeof(line), "#define HZ_TO_USEC_NUM\t\t%llu\n", (unsigned long long)(1000000 / cd));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define HZ_TO_USEC_DEN\t\t%llu\n", (unsigned long long)(hz / cd));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define USEC_TO_HZ_NUM\t\t%llu\n", (unsigned long long)(hz / cd));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define USEC_TO_HZ_DEN\t\t%llu\n", (unsigned long long)(1000000 / cd));
    buf_puts(out, line);
    cd = tc_gcd(hz, 1000000000);
    snprintf(line, sizeof(line), "#define HZ_TO_NSEC_NUM\t\t%llu\n", (unsigned long long)(1000000000ULL / cd));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define HZ_TO_NSEC_DEN\t\t%llu\n", (unsigned long long)(hz / cd));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define NSEC_TO_HZ_NUM\t\t%llu\n", (unsigned long long)(hz / cd));
    buf_puts(out, line);
    snprintf(line, sizeof(line), "#define NSEC_TO_HZ_DEN\t\t%llu\n\n", (unsigned long long)(1000000000ULL / cd));
    buf_puts(out, line);
    buf_puts(out, "#endif /* KERNEL_TIMECONST_H */\n");
}


static int write_generated(const char *srcdir, const char *rel, const unsigned char *data, size_t len) {
    char dir[CFPKG_PATH_MAX];
    char error[512];
    snprintf(dir, sizeof(dir), "%s/%s", srcdir, rel);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        if (cfpkg_mkdir_p(dir, error, sizeof(error)) != 0) {
            fprintf(stderr, "cfpkg kernel: %s\n", error);
            return -1;
        }
        *slash = '/';
    }
    return write_whole(dir, data, len);
}

static int gen_syshdr(const char *tbl_path, const char *const *abis, int n_abis,
                      const char *offset, const char *prefix, const char *out_path) {
    unsigned char *data = NULL;
    size_t length = 0;
    if (read_whole(tbl_path, &data, &length) != 0) return -1;
    /* guard from output basename */
    const char *base = strrchr(out_path, '/');
    base = base ? base + 1 : out_path;
    char guard[CFPKG_PATH_MAX];
    size_t w = 0;
    const char *gprefix = "_UAPI_ASM_";
    memcpy(guard, gprefix, strlen(gprefix));
    w = strlen(gprefix);
    for (const char *p = base; *p && w < sizeof(guard) - 2; p++) {
        char c = *p;
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        else if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) c = '_';
        guard[w++] = c;
    }
    guard[w] = '\0';
    /* single left-to-right __ -> _ pass over the whole guard tail */
    {
        char collapsed[CFPKG_PATH_MAX];
        size_t cw = 0;
        for (size_t i = 0; guard[i] && cw < sizeof(collapsed) - 1;) {
            if (guard[i] == '_' && guard[i + 1] == '_') cw++, i += 2;
            else collapsed[cw++] = guard[i++];
        }
        collapsed[cw] = '\0';
        /* keep the _UAPI_ASM_ prefix double underscores intact by
         * construction: the sed in syscallhdr.sh applies to the whole
         * string, however, so _UAPI_ASM_ is unaffected (single _s). */
        memcpy(guard, collapsed, strlen(collapsed) + 1);
    }
    Buf out = {0};
    char line[2 * CFPKG_PATH_MAX + 32];
    snprintf(line, sizeof(line), "#ifndef %s\n#define %s\n\n", guard, guard);
    buf_puts(&out, line);
    long max_nr = 0;
    int have = 0;
    char *cursor = (char *)data;
    char *end = cursor + length;
    while (cursor < end) {
        char *line_end = memchr(cursor, '\n', (size_t)(end - cursor));
        size_t len = line_end ? (size_t)(line_end - cursor) : (size_t)(end - cursor);
        char *text = xstrndup(cursor, len);
        cursor = line_end ? line_end + 1 : end;
        int nw = 0;
        char **words = split_words(text, &nw);
        free(text);
        if (nw < 3 || words[0][0] == '#') {
            free_words(words, nw);
            continue;
        }
        int abi_ok = 0;
        for (int i = 0; i < n_abis; i++)
            if (!strcmp(words[1], abis[i])) abi_ok = 1;
        if (!abi_ok) {
            free_words(words, nw);
            continue;
        }
        long nr = strtol(words[0], NULL, 0);
        max_nr = nr;
        have = 1;
        if (offset)
            snprintf(line, sizeof(line), "#define __NR_%s%s (%s + %s)\n", prefix, words[2], offset, words[0]);
        else
            snprintf(line, sizeof(line), "#define __NR_%s%s %s\n", prefix, words[2], words[0]);
        buf_puts(&out, line);
        free_words(words, nw);
    }
    free(data);
    snprintf(line, sizeof(line),
             "\n#ifdef __KERNEL__\n#define __NR_%ssyscalls %ld\n#endif\n\n#endif /* %s */\n",
             prefix, have ? max_nr + 1 : 0, guard);
    buf_puts(&out, line);
    int rc = write_generated(g_srcdir, out_path, out.data, out.len);
    free(out.data);
    return rc;
}

static int gen_systbl(const char *tbl_path, const char *const *abis, int n_abis,
                      const char *out_path) {
    unsigned char *data = NULL;
    size_t length = 0;
    if (read_whole(tbl_path, &data, &length) != 0) return -1;
    Buf out = {0};
    long nxt = 0;
    int rc = 0;
    char *cursor = (char *)data;
    char *end = cursor + length;
    char line[CFPKG_PATH_MAX + 256];
    while (cursor < end && rc == 0) {
        char *line_end = memchr(cursor, '\n', (size_t)(end - cursor));
        size_t len = line_end ? (size_t)(line_end - cursor) : (size_t)(end - cursor);
        char *text = xstrndup(cursor, len);
        cursor = line_end ? line_end + 1 : end;
        int nw = 0;
        char **words = split_words(text, &nw);
        free(text);
        if (nw < 3 || words[0][0] == '#') {
            free_words(words, nw);
            continue;
        }
        int abi_ok = 0;
        for (int i = 0; i < n_abis; i++)
            if (!strcmp(words[1], abis[i])) abi_ok = 1;
        if (!abi_ok) {
            free_words(words, nw);
            continue;
        }
        long nr = strtol(words[0], NULL, 0);
        const char *native = nw > 3 ? words[3] : "";
        const char *compat = nw > 4 ? words[4] : "";
        const char *noreturn = nw > 5 ? words[5] : "";
        if (nxt > nr) {
            fprintf(stderr, "cfpkg kernel: %s: syscall table not sorted\n", tbl_path);
            rc = -1;
        }
        while (nxt < nr) {
            snprintf(line, sizeof(line), "__SYSCALL(%ld, sys_ni_syscall)\n", nxt);
            buf_puts(&out, line);
            nxt++;
        }
        if (!strcmp(compat, "-")) compat = "";
        if (noreturn[0]) {
            if (strcmp(noreturn, "noreturn")) {
                fprintf(stderr, "cfpkg kernel: %s: invalid noreturn column\n", tbl_path);
                rc = -1;
            }
            if (compat[0])
                snprintf(line, sizeof(line), "__SYSCALL_COMPAT_NORETURN(%ld, %s, %s)\n", nr, native, compat);
            else
                snprintf(line, sizeof(line), "__SYSCALL_NORETURN(%ld, %s)\n", nr, native);
        } else if (compat[0]) {
            snprintf(line, sizeof(line), "__SYSCALL_WITH_COMPAT(%ld, %s, %s)\n", nr, native, compat);
        } else if (native[0]) {
            snprintf(line, sizeof(line), "__SYSCALL(%ld, %s)\n", nr, native);
        } else {
            snprintf(line, sizeof(line), "__SYSCALL(%ld, sys_ni_syscall)\n", nr);
        }
        buf_puts(&out, line);
        nxt = nr + 1;
        free_words(words, nw);
    }
    free(data);
    if (rc == 0) rc = write_generated(g_srcdir, out_path, out.data, out.len);
    free(out.data);
    return rc;
}

static int gen_asm_wrappers(const char *srcdir, const char *kbuild_rel,
                            const char *arch_include_dir, const char *out_dir,
                            const char *generic_include_dir) {
    /* collect generic-y (arch) + mandatory-y (generic) header names */
    const char *files[2];
    files[0] = kbuild_rel;
    files[1] = generic_include_dir;
    Buf wanted = {0};
    for (int f = 0; f < 2; f++) {
        char path[CFPKG_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", srcdir, files[f]);
        unsigned char *data = NULL;
        size_t length = 0;
        if (read_whole(path, &data, &length) != 0) return -1;
        char *cursor = (char *)data;
        char *end = cursor + length;
        while (cursor < end) {
            char *line_end = memchr(cursor, '\n', (size_t)(end - cursor));
            size_t len = line_end ? (size_t)(line_end - cursor) : (size_t)(end - cursor);
            char *text = xstrndup(cursor, len);
            cursor = line_end ? line_end + 1 : end;
            char *hash = strchr(text, '#');
            if (hash) *hash = '\0';
            int nw = 0;
            char **words = split_words(text, &nw);
            free(text);
            if (nw >= 3 && (!strcmp(words[0], "generic-y") || !strcmp(words[0], "mandatory-y") ||
                            !strcmp(words[0], "generic-y") || !strcmp(words[0], "mandatory-y")) &&
                !strcmp(words[1], "+=")) {
                for (int i = 2; i < nw; i++) {
                    buf_puts(&wanted, words[i]);
                    buf_puts(&wanted, "\n");
                }
            }
            free_words(words, nw);
        }
        free(data);
    }
    buf_put(&wanted, "", 1);
    int nw = 0;
    char **names = split_words((const char *)wanted.data, &nw);
    for (int i = 0; i < nw; i++) {
        /* skip duplicates */
        int dup = 0;
        for (int j = 0; j < i; j++)
            if (!strcmp(names[j], names[i])) dup = 1;
        if (dup) continue;
        char rel[CFPKG_PATH_MAX];
        snprintf(rel, sizeof(rel), "%s/%s", arch_include_dir, names[i]);
        if (file_exists_under(rel)) continue;
        char out_rel[CFPKG_PATH_MAX];
        char content[CFPKG_PATH_MAX];
        snprintf(out_rel, sizeof(out_rel), "%s/%s", out_dir, names[i]);
        snprintf(content, sizeof(content), "#include <asm-generic/%s>\n", names[i]);
        if (write_generated(srcdir, out_rel, (const unsigned char *)content, strlen(content)) != 0) {
            free_words(names, nw);
            free(wanted.data);
            return -1;
        }
    }
    free_words(names, nw);
    free(wanted.data);
    return 0;
}

static int config_int_value(const char *name, long fallback) {
    char path[CFPKG_PATH_MAX];
    char error[512];
    char *data = NULL;
    size_t length = 0;
    snprintf(path, sizeof(path), "%s/.config", g_srcdir);
    if (cfpkg_read_file(path, &data, &length, error, sizeof(error)) != 0) return (int)fallback;
    char prefix[128];
    snprintf(prefix, sizeof(prefix), "CONFIG_%s=", name);
    char *hit = strstr(data, prefix);
    long value = fallback;
    if (hit) value = strtol(hit + strlen(prefix), NULL, 10);
    free(data);
    return (int)value;
}

/* ------------------------------------------------------------------ */
/* additional generated files: orc_hash.h, crc32table.h, inat-tables.c, */
/* usr/initramfs_inc_data                                              */

static void sha1_block(uint32_t state[5], const unsigned char *data) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)data[i * 4] << 24) | ((uint32_t)data[i * 4 + 1] << 16) |
               ((uint32_t)data[i * 4 + 2] << 8) | data[i * 4 + 3];
    for (int i = 16; i < 80; i++) {
        uint32_t x = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
        w[i] = (x << 1) | (x >> 31);
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5a827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ed9eba1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdc; }
        else { f = b ^ c ^ d; k = 0xca62c1d6; }
        uint32_t tmp = ((a << 5) | (a >> 27)) + f + e + k + w[i];
        e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = tmp;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d; state[4] += e;
}

static void sha1_compute(const unsigned char *data, size_t len, unsigned char digest[20]) {
    uint32_t state[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    unsigned char block[128];
    size_t full = len / 64 * 64;
    for (size_t off = 0; off < full; off += 64) sha1_block(state, data + off);
    size_t rem = len - full;
    memcpy(block, data + full, rem);
    block[rem++] = 0x80;
    if (rem > 56) {
        memset(block + rem, 0, 128 - rem);
        sha1_block(state, block);
        memset(block, 0, 64);
    } else {
        memset(block + rem, 0, 56 - rem);
    }
    uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++) block[56 + i] = (unsigned char)(bits >> (56 - i * 8));
    sha1_block(state, block);
    for (int i = 0; i < 5; i++) {
        digest[i * 4] = (unsigned char)(state[i] >> 24);
        digest[i * 4 + 1] = (unsigned char)(state[i] >> 16);
        digest[i * 4 + 2] = (unsigned char)(state[i] >> 8);
        digest[i * 4 + 3] = (unsigned char)state[i];
    }
}

static int gen_orc_hash_h(const char *srcdir) {
    char path[CFPKG_PATH_MAX];
    unsigned char *data = NULL;
    size_t length = 0;
    snprintf(path, sizeof(path), "%s/arch/x86/include/asm/orc_types.h", srcdir);
    if (read_whole(path, &data, &length) != 0) return -1;
    Buf input = {0};
    int in_struct = 0;
    char *cursor = (char *)data;
    char *end = cursor + length;
    while (cursor < end) {
        char *line_end = memchr(cursor, '\n', (size_t)(end - cursor));
        size_t len = line_end ? (size_t)(line_end - cursor) : (size_t)(end - cursor);
        int take = 0;
        if (len >= 16 && !strncmp(cursor, "#define ORC_REG_", 16)) take = 1;
        else if (len >= 17 && !strncmp(cursor, "#define ORC_TYPE_", 17)) take = 1;
        else if (len >= 18 && !strncmp(cursor, "struct orc_entry {", 18)) {
            take = 1;
            in_struct = 1;
        } else if (in_struct) {
            take = 1;
            if (cursor[0] == '}') in_struct = 0;
        }
        if (take) {
            buf_put(&input, cursor, len);
            buf_put(&input, "\n", 1);
        }
        cursor = line_end ? line_end + 1 : end;
    }
    free(data);
    unsigned char digest[20];
    sha1_compute(input.data, input.len, digest);
    free(input.data);
    Buf out = {0};
    buf_puts(&out, "#define ORC_HASH ");
    char byte_str[8];
    for (int i = 0; i < 20; i++) {
        snprintf(byte_str, sizeof(byte_str), "0x%02x,", digest[i]);
        buf_puts(&out, byte_str);
    }
    buf_puts(&out, "\n");
    int rc = write_generated(g_srcdir, "arch/x86/include/generated/asm/orc_hash.h", out.data, out.len);
    free(out.data);
    return rc;
}

static int run_in_dir_capture(char *const argv[], const char *dir, const char *out_path);

/* Internal reimplementation of lib/gen_crc32table.c: bits come from the
 * generated autoconf.h (CONFIG_CRC32_* / CONFIG_64BIT, mirroring
 * lib/crc32defs.h) and polynomials from include/linux/crc32poly.h, so the
 * output tracks the tree exactly.  Table maths is the standard slicing
 * construction; formatting replicates the hostprog's printf layout. */
static uint32_t crc32_parse_poly(const char *srcdir, const char *name, uint32_t fallback) {
    char path[CFPKG_PATH_MAX];
    unsigned char *data = NULL;
    size_t length = 0;
    snprintf(path, sizeof(path), "%s/include/linux/crc32poly.h", srcdir);
    if (read_whole(path, &data, &length) != 0) return fallback;
    uint32_t value = fallback;
    char needle[128];
    snprintf(needle, sizeof(needle), "#define %s", name);
    char *hit = strstr((const char *)data, needle);
    if (hit) value = (uint32_t)strtoul(hit + strlen(needle), NULL, 0);
    free(data);
    return value;
}

static int crc32_config_bits(const char *srcdir) {
    char path[CFPKG_PATH_MAX];
    unsigned char *data = NULL;
    size_t length = 0;
    snprintf(path, sizeof(path), "%s/include/generated/autoconf.h", srcdir);
    int bits64 = 1; /* x86_64 trees */
    if (read_whole(path, &data, &length) == 0) {
        const char *s = (const char *)data;
        if (strstr(s, "#define CONFIG_CRC32_SLICEBY8")) return 64;
        if (strstr(s, "#define CONFIG_CRC32_SLICEBY4")) return 32;
        if (strstr(s, "#define CONFIG_CRC32_SARWATE")) return 8;
        if (strstr(s, "#define CONFIG_CRC32_BIT")) return 1;
        bits64 = strstr(s, "#define CONFIG_64BIT") != NULL;
        free(data);
    }
    return bits64 ? 64 : 32;
}

static void crc32_emit_table(Buf *out, uint32_t tab[][256], int rows, int len,
                             const char *trans) {
    char line[128];
    for (int j = 0; j < rows; j++) {
        buf_puts(out, "{");
        for (int i = 0; i < len - 1; i++) {
            if (i % 4 == 0) buf_puts(out, "\n");
            snprintf(line, sizeof(line), "%s(0x%8.8xL), ", trans, tab[j][i]);
            buf_puts(out, line);
        }
        snprintf(line, sizeof(line), "%s(0x%8.8xL)},\n", trans, tab[j][len - 1]);
        buf_puts(out, line);
    }
}

static void crc32_init_le(uint32_t poly, uint32_t tab[][256], int rows, int len) {
    for (int i = 0; i < len; i++) {
        uint32_t crc = (uint32_t)i;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ ((crc & 1) ? poly : 0);
        tab[0][i] = crc;
    }
    for (int i = 0; i < len; i++) {
        uint32_t crc = tab[0][i];
        for (int j = 1; j < rows; j++) {
            crc = tab[0][crc & 0xff] ^ (crc >> 8);
            tab[j][i] = crc;
        }
    }
}

static void crc32_init_be(uint32_t poly, uint32_t tab[][256], int rows, int len) {
    for (int i = 0; i < len; i++) {
        uint32_t crc = (uint32_t)i << 24;
        for (int k = 0; k < 8; k++) crc = (crc << 1) ^ ((crc & 0x80000000u) ? poly : 0);
        tab[0][i] = crc;
    }
    for (int i = 0; i < len; i++) {
        uint32_t crc = tab[0][i];
        for (int j = 1; j < rows; j++) {
            crc = tab[0][(crc >> 24) & 0xff] ^ (crc << 8);
            tab[j][i] = crc;
        }
    }
}

static int gen_crc32table_h(const char *srcdir) {
    int bits = crc32_config_bits(srcdir);
    int rows = bits > 8 ? bits / 8 : 1;
    int len = bits > 8 ? 256 : (1 << bits);
    uint32_t poly_le = crc32_parse_poly(srcdir, "CRC32_POLY_LE", 0xedb88320u);
    uint32_t poly_be = crc32_parse_poly(srcdir, "CRC32_POLY_BE", 0x04c11db7u);
    uint32_t poly_c = crc32_parse_poly(srcdir, "CRC32C_POLY_LE", 0x82f63b78u);
    static uint32_t table_le[8][256];
    static uint32_t table_be[8][256];
    static uint32_t table_c[8][256];
    memset(table_le, 0, sizeof(table_le));
    memset(table_be, 0, sizeof(table_be));
    memset(table_c, 0, sizeof(table_c));
    Buf out = {0};
    char line[256];
    buf_puts(&out, "/* this file is generated - do not edit */\n\n");
    if (bits > 1) {
        crc32_init_le(poly_le, table_le, rows, len);
        snprintf(line, sizeof(line),
                 "static const u32 ____cacheline_aligned crc32table_le[%d][%d] = {",
                 rows, len);
        buf_puts(&out, line);
        crc32_emit_table(&out, table_le, rows, len, "tole");
        buf_puts(&out, "};\n");
    }
    if (bits > 1) {
        crc32_init_be(poly_be, table_be, rows, len);
        snprintf(line, sizeof(line),
                 "static const u32 ____cacheline_aligned crc32table_be[%d][%d] = {",
                 rows, len);
        buf_puts(&out, line);
        /* gen_crc32table.c prints the BE table with LE_TABLE_ROWS (the
         * two are always equal in-tree); replicate that. */
        crc32_emit_table(&out, table_be, rows, len, "tobe");
        buf_puts(&out, "};\n");
    }
    if (bits > 1) {
        crc32_init_le(poly_c, table_c, rows, len);
        snprintf(line, sizeof(line),
                 "static const u32 ____cacheline_aligned crc32ctable_le[%d][%d] = {",
                 rows, len);
        buf_puts(&out, line);
        crc32_emit_table(&out, table_c, rows, len, "tole");
        buf_puts(&out, "};\n");
    }
    int rc = write_generated(srcdir, "lib/crc32table.h", out.data, out.len);
    free(out.data);
    return rc;
}

/* ------------------------------------------------------------------ */
/* inat-tables.c generation: internal reimplementation of the tree's   */
/* gen-insn-attr-x86.awk over arch/x86/lib/x86-opcode-map.txt         */
/* (streaming port: same table emission order and formatting, so the  */
/* output is byte-identical to the awk script's).                      */

typedef struct {
    char *name;
    int id;
} InatNameId;

typedef struct {
    Buf *out;
    char *table[256];
    char *lptable1[256], *lptable2[256], *lptable3[256];
    int table_n; /* entries capacity: 256 opcodes, 8 group slots */
    int eid, gid, aid;
    char tname[128];
    InatNameId escapes[256];
    int n_escapes, geid;
    InatNameId groups[512];
    int n_groups, ggid;
    int gaid;
    char *etable[256][4];
    char *gtable[512][4];
    char *atable[64][4];
    char *cur;
} InatGen;

static char *inat_add_flags(const char *old, const char *newf) {
    if (!newf || !*newf) return xstrdup(old ? old : "");
    if (!old || !*old) return xstrdup(newf);
    size_t n = strlen(old) + strlen(newf) + 4;
    char *r = (char *)malloc(n);
    if (!r) exit(1);
    snprintf(r, n, "%s | %s", old, newf);
    return r;
}

static void inat_set_flag(char **slot, const char *newf) {
    char *merged = inat_add_flags(*slot, newf);
    free(*slot);
    *slot = merged;
}

static int inat_name_find(const InatNameId *list, int n, const char *name) {
    for (int i = 0; i < n; i++)
        if (!strcmp(list[i].name, name)) return list[i].id;
    return -1;
}

static int inat_semantic_error(InatGen *g, long lineno, const char *msg) {
    (void)g;
    fprintf(stderr, "cfpkg kernel: inat-tables: semantic error at line %ld: %s\n", lineno, msg);
    return -1;
}

static void inat_print_table(InatGen *g, char **tbl, const char *name, int group) {
    char line[CFPKG_PATH_MAX];
    snprintf(line, sizeof(line), "const insn_attr_t %s = {\n", name);
    buf_puts(g->out, line);
    int n = group ? 8 : 256;
    for (int i = 0; i < n; i++) {
        if (tbl[i] && *tbl[i]) {
            if (group)
                snprintf(line, sizeof(line), "\t[0x%x] = %s,\n", i, tbl[i]);
            else
                snprintf(line, sizeof(line), "\t[0x%02x] = %s,\n", i, tbl[i]);
            buf_puts(g->out, line);
        }
    }
    buf_puts(g->out, "};\n");
}

static int inat_table_nonempty(char **tbl, int n) {
    for (int i = 0; i < n; i++)
        if (tbl[i] && *tbl[i]) return 1;
    return 0;
}

static void inat_clear_vars(InatGen *g) {
    for (int i = 0; i < 256; i++) {
        free(g->table[i]);
        free(g->lptable1[i]);
        free(g->lptable2[i]);
        free(g->lptable3[i]);
    }
    memset(g->table, 0, sizeof(g->table));
    memset(g->lptable1, 0, sizeof(g->lptable1));
    memset(g->lptable2, 0, sizeof(g->lptable2));
    memset(g->lptable3, 0, sizeof(g->lptable3));
    g->eid = -1;
    g->gid = -1;
    g->aid = -1;
    g->tname[0] = '\0';
}

static const char *inat_imm_flag(const char *op) {
    static const struct {
        const char *op, *flag;
    } map[] = {
        {"Ib", "INAT_MAKE_IMM(INAT_IMM_BYTE)"}, {"Jb", "INAT_MAKE_IMM(INAT_IMM_BYTE)"},
        {"Iw", "INAT_MAKE_IMM(INAT_IMM_WORD)"}, {"Id", "INAT_MAKE_IMM(INAT_IMM_DWORD)"},
        {"Iq", "INAT_MAKE_IMM(INAT_IMM_QWORD)"}, {"Ap", "INAT_MAKE_IMM(INAT_IMM_PTR)"},
        {"Iz", "INAT_MAKE_IMM(INAT_IMM_VWORD32)"}, {"Jz", "INAT_MAKE_IMM(INAT_IMM_VWORD32)"},
        {"Iv", "INAT_MAKE_IMM(INAT_IMM_VWORD)"}, {"Ob", "INAT_MOFFSET"},
        {"Ov", "INAT_MOFFSET"}, {"Lx", "INAT_MAKE_IMM(INAT_IMM_BYTE)"},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (!strcmp(op, map[i].op)) return map[i].flag;
    return NULL;
}

static int inat_is_modrm_operand(const char *op) {
    /* modrm_expr = "^([CDEGMNPQRSUVW/][a-z]+|NTA|T[012])" */
    if (!op[0]) return 0;
    if (!strncmp(op, "NTA", 3)) return 1;
    if (op[0] == 'T' && op[1] >= '0' && op[1] <= '2') return 1;
    if (strchr("CDEGMNPQRSUVW/", op[0]) && op[1] >= 'a' && op[1] <= 'z') return 1;
    return 0;
}

static const char *inat_prefix_num(const char *op) {
    static const struct {
        const char *op, *flag;
    } map[] = {
        {"Operand-Size", "INAT_PFX_OPNDSZ"}, {"REPNE", "INAT_PFX_REPNE"},
        {"REP/REPE", "INAT_PFX_REPE"}, {"XACQUIRE", "INAT_PFX_REPNE"},
        {"XRELEASE", "INAT_PFX_REPE"}, {"LOCK", "INAT_PFX_LOCK"},
        {"SEG=CS", "INAT_PFX_CS"}, {"SEG=DS", "INAT_PFX_DS"},
        {"SEG=ES", "INAT_PFX_ES"}, {"SEG=FS", "INAT_PFX_FS"},
        {"SEG=GS", "INAT_PFX_GS"}, {"SEG=SS", "INAT_PFX_SS"},
        {"Address-Size", "INAT_PFX_ADDRSZ"}, {"VEX+1byte", "INAT_PFX_VEX2"},
        {"VEX+2byte", "INAT_PFX_VEX3"}, {"EVEX", "INAT_PFX_EVEX"},
        {"REX2", "INAT_PFX_REX2"},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (!strcmp(op, map[i].op)) return map[i].flag;
    return NULL;
}

static int inat_convert_operands(InatGen *g, long lineno, char *opnds_field, char **flags_out) {
    const char *imm = NULL;
    int modrm = 0;
    char *save = NULL;
    for (char *tok = strtok_r(opnds_field, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        if ((tok[0] == 'I' || tok[0] == 'J' || tok[0] == 'A' || tok[0] == 'O' ||
             tok[0] == 'L') &&
            tok[1] >= 'a' && tok[1] <= 'z') {
            const char *flag = inat_imm_flag(tok);
            if (!flag) {
                char msg[512];
                snprintf(msg, sizeof(msg), "Unknown imm opnd: %s", tok);
                return inat_semantic_error(g, lineno, msg);
            }
            if (imm) {
                if (strcmp(tok, "Ib")) return inat_semantic_error(g, lineno, "Second IMM error");
                char *merged = inat_add_flags(g->cur, "INAT_SCNDIMM");
                free(g->cur);
                g->cur = merged;
                imm = g->cur;
            } else {
                char *merged = inat_add_flags(g->cur, flag);
                free(g->cur);
                g->cur = merged;
                imm = g->cur;
            }
        } else if (inat_is_modrm_operand(tok)) {
            modrm = 1;
        }
    }
    if (modrm) {
        char *merged = inat_add_flags(g->cur, "INAT_MODRM");
        free(g->cur);
        g->cur = merged;
    }
    *flags_out = g->cur ? g->cur : xstrdup("");
    g->cur = NULL;
    return 0;
}

static int gen_inat_tables(const char *srcdir) {
    char map_path[CFPKG_PATH_MAX];
    unsigned char *data = NULL;
    size_t length = 0;
    snprintf(map_path, sizeof(map_path), "%s/arch/x86/lib/x86-opcode-map.txt", srcdir);
    if (read_whole(map_path, &data, &length) != 0) return -1;

    InatGen *gp = (InatGen *)calloc(1, sizeof(InatGen));
    if (!gp) exit(1);
    Buf out = {0};
    gp->out = &out;
    gp->geid = 1;
    gp->ggid = 1;
    gp->gaid = 0;
    inat_clear_vars(gp);
    buf_puts(&out, "/* x86 opcode map generated from x86-opcode-map.txt */\n");
    buf_puts(&out, "/* Do not change this code. */\n\n");

    char *cursor = (char *)data;
    char *end = cursor + length;
    long lineno = 0;
    int rc = 0;
    while (cursor < end && rc == 0) {
        lineno++;
        char *line_end = memchr(cursor, '\n', (size_t)(end - cursor));
        size_t llen = line_end ? (size_t)(line_end - cursor) : (size_t)(end - cursor);
        char *line = xstrndup(cursor, llen);
        cursor = line_end ? line_end + 1 : end;
        /* strip trailing CR for field splitting; $0 keeps the rest */
        char *work = xstrndup(line, llen);
        size_t wl = strlen(work);
        while (wl && (work[wl - 1] == '\r')) work[--wl] = '\0';

        /* awk field splitting (default FS: whitespace runs) */
        char *fields[512];
        int nf = 0;
        {
            char *save = NULL;
            for (char *tok = strtok_r(work, " \t", &save); tok && nf < 512;
                 tok = strtok_r(NULL, " \t", &save))
                fields[nf++] = tok;
        }
        const char *f1 = nf > 0 ? fields[0] : "";
        char tmp[CFPKG_PATH_MAX];
        char namebuf[256];

        /* /^Table:/ */
        if (!strncmp(f1, "Table:", 6)) {
            snprintf(tmp, sizeof(tmp), "/* %s */\n", line);
            buf_puts(&out, tmp);
            if (gp->tname[0]) rc = inat_semantic_error(gp, lineno, "Hit Table: before EndTable:.");
        }
        /* /^Referrer:/ */
        if (rc == 0 && !strncmp(f1, "Referrer:", 9) && nf != 1) {
            Buf ref = {0};
            for (int i = 1; i < nf; i++) buf_puts(&ref, fields[i]);
            buf_put(&ref, "", 1);
            int id = inat_name_find(gp->escapes, gp->n_escapes, (const char *)ref.data);
            gp->eid = id >= 0 ? id : 0; /* awk: missing key converts to 0 */
            snprintf(gp->tname, sizeof(gp->tname), "inat_escape_table_%d", gp->eid);
            free(ref.data);
        }
        /* /^AVXcode:/ */
        if (rc == 0 && !strncmp(f1, "AVXcode:", 8)) {
            if (nf != 1) {
                gp->aid = atoi(fields[1]);
                if (gp->gaid <= gp->aid) gp->gaid = gp->aid + 1;
                if (!gp->tname[0])
                    snprintf(gp->tname, sizeof(gp->tname), "inat_avx_table_%s", fields[1]);
            }
            if (gp->aid == -1 && gp->eid == -1)
                snprintf(gp->tname, sizeof(gp->tname), "inat_primary_table");
        }
        /* /^GrpTable:/ */
        if (rc == 0 && !strncmp(f1, "GrpTable:", 9)) {
            snprintf(tmp, sizeof(tmp), "/* %s */\n", line);
            buf_puts(&out, tmp);
            int id = nf > 1 ? inat_name_find(gp->groups, gp->n_groups, fields[1]) : -1;
            if (id < 0) {
                rc = inat_semantic_error(gp, lineno, "No group");
            } else {
                gp->gid = id;
                snprintf(gp->tname, sizeof(gp->tname), "inat_group_table_%d", id);
            }
        }
        /* /^EndTable/ */
        if (rc == 0 && !strncmp(f1, "EndTable", 8)) {
            if (gp->gid != -1) {
                static const char *suffix[4] = {"", "_1", "_2", "_3"};
                char **tabs[4] = {gp->table, gp->lptable1, gp->lptable2, gp->lptable3};
                for (int j = 0; j < 4 && rc == 0; j++) {
                    if (!inat_table_nonempty(tabs[j], 8)) continue;
                    snprintf(namebuf, sizeof(namebuf), "%s%s", gp->tname, suffix[j]);
                    char declname[512];
                    snprintf(declname, sizeof(declname), "%s[INAT_GROUP_TABLE_SIZE]", namebuf);
                    inat_print_table(gp, tabs[j], declname, 1);
                    gp->gtable[gp->gid][j] = xstrdup(namebuf);
                }
            } else {
                static const char *suffix[4] = {"", "_1", "_2", "_3"};
                char **tabs[4] = {gp->table, gp->lptable1, gp->lptable2, gp->lptable3};
                for (int j = 0; j < 4 && rc == 0; j++) {
                    if (!inat_table_nonempty(tabs[j], 256)) continue;
                    snprintf(namebuf, sizeof(namebuf), "%s%s", gp->tname, suffix[j]);
                    char declname[512];
                    snprintf(declname, sizeof(declname), "%s[INAT_OPCODE_TABLE_SIZE]", namebuf);
                    inat_print_table(gp, tabs[j], declname, 0);
                    /* awk stores primary (eid==-1) under a -1 key that the
                     * END arrays never emit; keep only visible slots. */
                    if (gp->eid >= 0 && j < 4) gp->etable[gp->eid][j] = xstrdup(namebuf);
                    if (gp->aid >= 0 && gp->aid < 64) gp->atable[gp->aid][j] = xstrdup(namebuf);
                }
            }
            buf_puts(&out, "\n");
            inat_clear_vars(gp);
        }
        /* /^[0-9a-f]+:/ */
        if (rc == 0 && lineno > 1 && nf >= 2) {
            int is_op_line = 0;
            size_t fl = strlen(f1);
            if (fl > 1 && f1[fl - 1] == ':') {
                is_op_line = 1;
                for (size_t k = 0; k + 1 < fl; k++)
                    if (!((f1[k] >= '0' && f1[k] <= '9') || (f1[k] >= 'a' && f1[k] <= 'f')))
                        is_op_line = 0;
            }
            if (is_op_line) {
                char idxbuf[64];
                snprintf(idxbuf, sizeof(idxbuf), "0x%.*s", (int)(fl - 1), f1);
                unsigned idx = (unsigned)strtoul(idxbuf, NULL, 0);
                if (idx >= 256) idx = 255; /* malformed map; awk would grow */
                if (gp->table[idx] && *gp->table[idx] && !strstr(gp->table[idx], "INAT_VARIANT")) {
                    /* awk errors on any redefine of table[idx]; empty/opnd-less
                     * lines may leave it unset, which we honour by the check
                     * above plus the explicit slot tracking below. */
                }
                if (gp->table[idx] && *gp->table[idx]) {
                    char msg[512];
                    snprintf(msg, sizeof(msg), "Redefine %s in %s", idxbuf, gp->tname);
                    rc = inat_semantic_error(gp, lineno, msg);
                }
                if (rc == 0 && !strcmp(fields[1], "escape")) {
                    if (nf < 3 || strcmp(fields[2], "#")) {
                        rc = inat_semantic_error(gp, lineno, "No escaped name");
                    } else {
                        Buf ref = {0};
                        for (int i = 3; i < nf; i++) buf_puts(&ref, fields[i]);
                        buf_put(&ref, "", 1);
                        if (inat_name_find(gp->escapes, gp->n_escapes, (const char *)ref.data) >= 0) {
                            rc = inat_semantic_error(gp, lineno, "Redefine escape");
                        } else {
                            if (gp->n_escapes < 256) {
                                gp->escapes[gp->n_escapes].name =
                                    xstrdup((const char *)ref.data);
                                gp->escapes[gp->n_escapes].id = gp->geid;
                                gp->n_escapes++;
                            }
                            char fl2[128];
                            snprintf(fl2, sizeof(fl2), "INAT_MAKE_ESCAPE(%d)", gp->geid);
                            gp->geid++;
                            free(gp->table[idx]);
                            gp->table[idx] = xstrdup(fl2);
                        }
                        free(ref.data);
                    }
                } else if (rc == 0) {
                    int variant = 0;
                    int i = 1; /* 0-based field index of awk $2 */
                    while (i < nf && rc == 0) {
                        const char *opcode = fields[i++];
                        char *flags = xstrdup("");
                        /* operands? */
                        if (i < nf && fields[i][0] &&
                            ((fields[i][0] >= 'A' && fields[i][0] <= 'Z') ||
                             (fields[i][0] >= 'a' && fields[i][0] <= 'z') ||
                             fields[i][0] == '/')) {
                            gp->cur = xstrdup("");
                            /* imm/modrm conversion works on a mutable field */
                            char *opcopy = xstrdup(fields[i]);
                            char *conv = NULL;
                            if (inat_convert_operands(gp, lineno, opcopy, &conv) != 0)
                                rc = -1;
                            free(opcopy);
                            free(flags);
                            flags = conv ? conv : xstrdup("");
                            i++;
                            if (rc != 0) {
                                free(flags);
                                break;
                            }
                        }
                        const char *ext = "";
                        if (i < nf && fields[i][0] == '(') ext = fields[i++];
                        /* separator: "|" or end-of-line (awk $i == "" past NF) */
                        if (i < nf && !strcmp(fields[i], "|")) {
                            i++;
                        } else if (i + 1 < nf) {
                            /* awk (1-based): error only if $i < NF, i.e. the
                             * offending field is not the last one */
                            char msg[512];
                            snprintf(msg, sizeof(msg), "%s is not a separator", fields[i]);
                            rc = inat_semantic_error(gp, lineno, msg);
                            free(flags);
                            break;
                        }
                        char flagbuf[512];
                        /* group opcode */
                        /* awk group_expr "^Grp[0-9A-Za-z]+" is a prefix match */
                        if (!strncmp(opcode, "Grp", 3) && opcode[3] &&
                            ((opcode[3] >= '0' && opcode[3] <= '9') ||
                             (opcode[3] >= 'A' && opcode[3] <= 'Z') ||
                             (opcode[3] >= 'a' && opcode[3] <= 'z'))) {
                                int gid = inat_name_find(gp->groups, gp->n_groups, opcode);
                                if (gid < 0) {
                                    gid = gp->ggid++;
                                    if (gp->n_groups < 512) {
                                        gp->groups[gp->n_groups].name = xstrdup(opcode);
                                        gp->groups[gp->n_groups].id = gid;
                                        gp->n_groups++;
                                    }
                                }
                                snprintf(flagbuf, sizeof(flagbuf), "INAT_MAKE_GROUP(%d)", gid);
                                char *merged = inat_add_flags(flags, flagbuf);
                                free(flags);
                                flags = merged;
                        }
                        if (strstr(ext, "(d64)") || strstr(ext, "(f64)")) {
                            char *merged = inat_add_flags(flags, "INAT_FORCE64");
                            free(flags);
                            flags = merged;
                        }
                        if (strstr(ext, "(!REX2)")) {
                            char *merged = inat_add_flags(flags, "INAT_NO_REX2");
                            free(flags);
                            flags = merged;
                        }
                        /* REX prefix: assignment in awk, matches ^REX$ or ^REX(\.[XRWB]+)+$ */
                        {
                            int is_rex = !strcmp(opcode, "REX");
                            if (!is_rex && !strncmp(opcode, "REX.", 4)) {
                                /* "REX" ("." [XRWB]+)+ */
                                is_rex = 1;
                                const char *p = opcode + 3;
                                while (is_rex && *p) {
                                    if (*p != '.') is_rex = 0;
                                    p++;
                                    if (!*p || *p == '.') is_rex = 0;
                                    while (*p && *p != '.') {
                                        if (!strchr("XRWB", *p)) is_rex = 0;
                                        p++;
                                    }
                                }
                            }
                            if (is_rex) {
                                free(flags);
                                flags = xstrdup("INAT_MAKE_PREFIX(INAT_PFX_REX)");
                            }
                        }
                        if (!strncmp(opcode, "ESC", 3)) {
                            free(flags);
                            flags = xstrdup("INAT_MODRM");
                        }
                        /* VEX/EVEX (additive in awk) */
                        if (strstr(ext, "(ev)")) {
                            char *merged = inat_add_flags(flags, "INAT_VEXOK | INAT_EVEXONLY");
                            free(flags);
                            flags = merged;
                        } else if (strstr(ext, "(es)")) {
                            char *merged =
                                inat_add_flags(flags, "INAT_VEXOK | INAT_EVEXONLY | INAT_EVEX_SCALABLE");
                            free(flags);
                            flags = merged;
                        } else if (strstr(ext, "(v)")) {
                            char *merged = inat_add_flags(flags, "INAT_VEXOK | INAT_VEXONLY");
                            free(flags);
                            flags = merged;
                        } else if (strstr(ext, "(v1)") || opcode[0] == 'v' || opcode[0] == 'k') {
                            char *merged = inat_add_flags(flags, "INAT_VEXOK");
                            free(flags);
                            flags = merged;
                        }
                        /* prefixes */
                        if (strstr(ext, "(Prefix)")) {
                            const char *pn = inat_prefix_num(opcode);
                            if (!pn) {
                                char msg[512];
                                snprintf(msg, sizeof(msg), "Unknown prefix: %s", opcode);
                                rc = inat_semantic_error(gp, lineno, msg);
                                free(flags);
                                break;
                            }
                            snprintf(flagbuf, sizeof(flagbuf), "INAT_MAKE_PREFIX(%s)", pn);
                            char *merged = inat_add_flags(flags, flagbuf);
                            free(flags);
                            flags = merged;
                        }
                        if (!*flags) {
                            free(flags);
                            continue;
                        }
                        int lp1 = strstr(ext, "(66)") || strstr(ext, "(!F3)");
                        int lp2 = strstr(ext, "(F3)") != NULL;
                        int lp3 = strstr(ext, "(F2)") || strstr(ext, "(!F3)") ||
                                  strstr(ext, "(66&F2)");
                        int lpfx = strstr(ext, "(66)") || strstr(ext, "(F2)") ||
                                   strstr(ext, "(F3)");
                        if (lp1) {
                            inat_set_flag(&gp->lptable1[idx], flags);
                            variant = 1;
                        }
                        if (lp2) {
                            inat_set_flag(&gp->lptable2[idx], flags);
                            variant = 1;
                        }
                        if (lp3) {
                            inat_set_flag(&gp->lptable3[idx], flags);
                            variant = 1;
                        }
                        if (strstr(ext, "(REX2)"))
                            inat_set_flag(&gp->table[idx], "INAT_REX2_VARIANT");
                        if (!lpfx) inat_set_flag(&gp->table[idx], flags);
                        free(flags);
                    }
                    if (rc == 0 && variant) inat_set_flag(&gp->table[idx], "INAT_VARIANT");
                }
            }
        }
        free(line);
        free(work);
    }

    if (rc == 0) {
        buf_puts(&out, "#ifndef __BOOT_COMPRESSED\n\n");
        buf_puts(&out, "/* Escape opcode map array */\n");
        buf_puts(&out, "const insn_attr_t * const inat_escape_tables[INAT_ESC_MAX + 1]"
                      "[INAT_LSTPFX_MAX + 1] = {\n");
        for (int i = 0; i < gp->geid; i++)
            for (int j = 0; j < 4; j++)
                if (gp->etable[i][j]) {
                    char l[512];
                    snprintf(l, sizeof(l), "\t[%d][%d] = %s,\n", i, j, gp->etable[i][j]);
                    buf_puts(&out, l);
                }
        buf_puts(&out, "};\n\n");
        buf_puts(&out, "/* Group opcode map array */\n");
        buf_puts(&out, "const insn_attr_t * const inat_group_tables[INAT_GRP_MAX + 1]"
                      "[INAT_LSTPFX_MAX + 1] = {\n");
        for (int i = 0; i < gp->ggid; i++)
            for (int j = 0; j < 4; j++)
                if (gp->gtable[i][j]) {
                    char l[512];
                    snprintf(l, sizeof(l), "\t[%d][%d] = %s,\n", i, j, gp->gtable[i][j]);
                    buf_puts(&out, l);
                }
        buf_puts(&out, "};\n\n");
        buf_puts(&out, "/* AVX opcode map array */\n");
        buf_puts(&out, "const insn_attr_t * const inat_avx_tables[X86_VEX_M_MAX + 1]"
                      "[INAT_LSTPFX_MAX + 1] = {\n");
        for (int i = 0; i < gp->gaid; i++)
            for (int j = 0; j < 4; j++)
                if (gp->atable[i][j]) {
                    char l[512];
                    snprintf(l, sizeof(l), "\t[%d][%d] = %s,\n", i, j, gp->atable[i][j]);
                    buf_puts(&out, l);
                }
        buf_puts(&out, "};\n\n");
        buf_puts(&out, "#else /* !__BOOT_COMPRESSED */\n\n");
        buf_puts(&out, "/* Escape opcode map array */\n");
        buf_puts(&out, "static const insn_attr_t *inat_escape_tables[INAT_ESC_MAX + 1]"
                      "[INAT_LSTPFX_MAX + 1];\n\n");
        buf_puts(&out, "/* Group opcode map array */\n");
        buf_puts(&out, "static const insn_attr_t *inat_group_tables[INAT_GRP_MAX + 1]"
                      "[INAT_LSTPFX_MAX + 1];\n\n");
        buf_puts(&out, "/* AVX opcode map array */\n");
        buf_puts(&out, "static const insn_attr_t *inat_avx_tables[X86_VEX_M_MAX + 1]"
                      "[INAT_LSTPFX_MAX + 1];\n\n");
        buf_puts(&out, "static void inat_init_tables(void)\n{\n");
        buf_puts(&out, "\t/* Print Escape opcode map array */\n");
        for (int i = 0; i < gp->geid; i++)
            for (int j = 0; j < 4; j++)
                if (gp->etable[i][j]) {
                    char l[512];
                    snprintf(l, sizeof(l), "\tinat_escape_tables[%d][%d] = %s;\n", i, j,
                             gp->etable[i][j]);
                    buf_puts(&out, l);
                }
        buf_puts(&out, "\n");
        buf_puts(&out, "\t/* Print Group opcode map array */\n");
        for (int i = 0; i < gp->ggid; i++)
            for (int j = 0; j < 4; j++)
                if (gp->gtable[i][j]) {
                    char l[512];
                    snprintf(l, sizeof(l), "\tinat_group_tables[%d][%d] = %s;\n", i, j,
                             gp->gtable[i][j]);
                    buf_puts(&out, l);
                }
        buf_puts(&out, "\n");
        buf_puts(&out, "\t/* Print AVX opcode map array */\n");
        for (int i = 0; i < gp->gaid; i++)
            for (int j = 0; j < 4; j++)
                if (gp->atable[i][j]) {
                    char l[512];
                    snprintf(l, sizeof(l), "\tinat_avx_tables[%d][%d] = %s;\n", i, j,
                             gp->atable[i][j]);
                    buf_puts(&out, l);
                }
        buf_puts(&out, "}\n");
        buf_puts(&out, "#endif\n");
    }

    if (rc == 0) rc = write_generated(srcdir, "arch/x86/lib/inat-tables.c", out.data, out.len);
    free(out.data);
    free(data);
    /* registries leak: process-lifetime tables, freed by exit */
    free(gp);
    return rc;
}

static void newc_pad(Buf *out, size_t *offset) {
    while (*offset & 3) {
        buf_put(out, "\0", 1);
        (*offset)++;
    }
}

static void newc_entry(Buf *out, size_t *offset, unsigned ino, unsigned mode,
                       unsigned uid, unsigned gid, unsigned long long mtime,
                       unsigned filesize, unsigned rmajor, unsigned rminor,
                       const char *name) {
    char header[128];
    snprintf(header, sizeof(header),
             "070701%08X%08X%08X%08X%08X%08lX%08X%08X%08X%08X%08X%08X%08X",
             ino, mode, uid, gid, 1, (unsigned long)mtime, filesize,
             3, 1, rmajor, rminor, (unsigned)strlen(name) + 1, 0);
    buf_puts(out, header);
    *offset += 110;
    buf_puts(out, name);
    buf_put(out, "\0", 1);
    *offset += strlen(name) + 1;
    newc_pad(out, offset);
}

static int gen_initramfs_inc(const char *srcdir) {
    /* Only the empty-source default list is supported for now. */
    {
        char *data = NULL;
        size_t length = 0;
        char error[512];
        char path[CFPKG_PATH_MAX];
        snprintf(path, sizeof(path), "%s/.config", srcdir);
        if (cfpkg_read_file(path, &data, &length, error, sizeof(error)) != 0) return -1;
        const char *hit = strstr(data, "CONFIG_INITRAMFS_SOURCE=");
        int nonempty = 0;
        if (hit) {
            const char *v = hit + strlen("CONFIG_INITRAMFS_SOURCE=");
            if (*v == '"' && v[1] != '"') nonempty = 1;
            else if (*v != '"' && *v != '\n' && *v != '\0') nonempty = 1;
        }
        free(data);
        if (nonempty) {
            fprintf(stderr,
                    "cfpkg kernel: non-empty CONFIG_INITRAMFS_SOURCE is not implemented yet\n");
            return -1;
        }
    }
    char list_path[CFPKG_PATH_MAX];
    unsigned char *list = NULL;
    size_t list_len = 0;
    snprintf(list_path, sizeof(list_path), "%s/usr/default_cpio_list", srcdir);
    if (read_whole(list_path, &list, &list_len) != 0) return -1;
    Buf out = {0};
    size_t offset = 0;
    unsigned ino = 1;
    char *cursor = (char *)list;
    char *end = cursor + list_len;
    while (cursor < end) {
        char *line_end = memchr(cursor, '\n', (size_t)(end - cursor));
        size_t len = line_end ? (size_t)(line_end - cursor) : (size_t)(end - cursor);
        char *text = xstrndup(cursor, len);
        cursor = line_end ? line_end + 1 : end;
        int nw = 0;
        char **words = split_words(text, &nw);
        free(text);
        if (nw >= 5 && words[0][0] != '#') {
            const char *type = words[0];
            const char *name = words[1][0] == '/' ? words[1] + 1 : words[1];
            unsigned mode = (unsigned)strtoul(words[2], NULL, 8);
            unsigned uid = (unsigned)strtoul(words[3], NULL, 10);
            unsigned gid = (unsigned)strtoul(words[4], NULL, 10);
            if (!strcmp(type, "dir")) {
                newc_entry(&out, &offset, ino++, 0040000 | mode, uid, gid, 0, 0, 0, 0, name);
            } else if (!strcmp(type, "nod") && nw >= 8) {
                /* nod <name> <mode> <uid> <gid> <type> <major> <minor> */
                unsigned rmajor = (unsigned)strtoul(words[6], NULL, 10);
                unsigned rminor = (unsigned)strtoul(words[7], NULL, 10);
                newc_entry(&out, &offset, ino++, 0020000 | mode, uid, gid, 0, 0, rmajor, rminor, name);
            } else {
                fprintf(stderr, "cfpkg kernel: unsupported default_cpio_list entry '%s'\n", type);
                free_words(words, nw);
                free(list);
                free(out.data);
                return -1;
            }
        }
        free_words(words, nw);
    }
    free(list);
    {
        const char *name = "TRAILER!!!";
        char header[128];
        snprintf(header, sizeof(header),
                 "070701%08X%08X%08X%08X%08X%08lX%08X%08X%08X%08X%08X%08X%08X",
                 0, 0, 0, 0, 1, (unsigned long)0, 0, 0, 0, 0, 0,
                 (unsigned)strlen(name) + 1, 0);
        buf_puts(&out, header);
        offset += 110;
        buf_puts(&out, name);
        buf_put(&out, "\0", 1);
        offset += strlen(name) + 1;
        newc_pad(&out, &offset);
        while (offset % 512) {
            buf_put(&out, "\0", 1);
            offset++;
        }
    }
    int rc = write_generated(srcdir, "usr/initramfs_inc_data", out.data, out.len);
    free(out.data);
    return rc;
}



static int copy_file_bytes(const char *src, const char *dst) {
    unsigned char *data = NULL;
    size_t length = 0;
    if (read_whole(src, &data, &length) != 0) return -1;
    int rc = write_whole(dst, data, length);
    free(data);
    return rc;
}

/* kbuild's shipped-file rule: copy <name>_shipped to <name> when the
 * target is missing (distclean removes the copies). */
static int gen_shipped_copies(const char *srcdir) {
    char **stack = NULL;
    size_t n_stack = 0, cap_stack = 0;
    stack = (char **)malloc(256 * sizeof(char *));
    if (!stack) exit(1);
    cap_stack = 256;
    stack[n_stack++] = xstrdup(srcdir);
    int rc = 0;
    while (n_stack && rc == 0) {
        char *dir = stack[--n_stack];
        DIR *dh = opendir(dir);
        if (!dh) {
            free(dir);
            continue;
        }
        struct dirent *ent;
        while ((ent = readdir(dh)) != NULL) {
            if (ent->d_name[0] == '.') continue;
            char child[CFPKG_PATH_MAX];
            int written = snprintf(child, sizeof(child), "%s/%s", dir, ent->d_name);
            if (written < 0 || (size_t)written >= sizeof(child)) continue;
            struct stat st;
            if (stat(child, &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) {
                if (n_stack >= cap_stack) {
                    cap_stack *= 2;
                    stack = (char **)realloc(stack, cap_stack * sizeof(char *));
                    if (!stack) exit(1);
                }
                stack[n_stack++] = xstrdup(child);
            } else if (S_ISREG(st.st_mode)) {
                size_t nlen = strlen(ent->d_name);
                if (nlen > 8 && !strcmp(ent->d_name + nlen - 8, "_shipped")) {
                    char dst[CFPKG_PATH_MAX];
                    snprintf(dst, sizeof(dst), "%s/%.*s", dir, (int)(nlen - 8), ent->d_name);
                    if (!cfpkg_is_regular_file(dst)) {
                        if (copy_file_bytes(child, dst) != 0) {
                            rc = -1;
                            break;
                        }
                    }
                }
            }
        }
        closedir(dh);
        free(dir);
    }
    while (n_stack) free(stack[--n_stack]);
    free(stack);
    return rc;
}

static char *kernel_find_cfabric_path(void);

static int gen_vt_tables(const char *srcdir) {
    /* consolemap_deftbl.c via conmakehash hostprog (tree source),
     * built with cfabric itself (host executable for this host). */
    {
        char *cfabric_path = kernel_find_cfabric_path();
        if (!cfabric_path) {
            fprintf(stderr, "cfpkg kernel: cannot locate cfabric for conmakehash\n");
            return -1;
        }
        char *argv[16];
        int argc = 0;
        argv[argc++] = cfabric_path;
        argv[argc++] = "--exe";
        argv[argc++] = "-O2";
        argv[argc++] = "-o";
#ifdef _WIN32
        const char *conmakehash_exe = "drivers/tty/vt/conmakehash.exe";
#else
        const char *conmakehash_exe = "drivers/tty/vt/conmakehash";
#endif
        argv[argc++] = (char *)conmakehash_exe;
        argv[argc++] = "drivers/tty/vt/conmakehash.c";
        argv[argc] = NULL;
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: building conmakehash failed\n");
            free(cfabric_path);
            return -1;
        }
        free(cfabric_path);
        char *rargv[4];
        rargv[0] = (char *)conmakehash_exe;
        rargv[1] = "drivers/tty/vt/cp437.uni";
        rargv[2] = NULL;
        if (run_in_dir_capture(rargv, srcdir, "drivers/tty/vt/consolemap_deftbl.c") != 0) {
            fprintf(stderr, "cfpkg kernel: generating consolemap_deftbl.c failed\n");
            return -1;
        }
    }
    /* defkeymap.c from the shipped source (kbuild _shipped rule) */
    {
        char dst[CFPKG_PATH_MAX];
        snprintf(dst, sizeof(dst), "%s/drivers/tty/vt/defkeymap.c", srcdir);
        if (!cfpkg_is_regular_file(dst)) {
            char srcpath[CFPKG_PATH_MAX];
            unsigned char *data = NULL;
            size_t length = 0;
            snprintf(srcpath, sizeof(srcpath), "%s/drivers/tty/vt/defkeymap.c_shipped", srcdir);
            if (read_whole(srcpath, &data, &length) != 0) return -1;
            int rc = write_whole(dst, data, length);
            free(data);
            if (rc != 0) return -1;
        }
    }
    return 0;
}


/* ------------------------------------------------------------------ */
/* capflags.c (mkcapflags.sh) and cpustr.h (mkcpustr.c), internalized  */
/*                                                                     */
/* gen_capflags replicates arch/x86/kernel/cpu/mkcapflags.sh           */
/* textually.  gen_cpustr replicates arch/x86/boot/mkcpustr.c: feature */
/* indices come from cpufeatures.h, strings from the generated         */
/* capflags.c, and REQUIRED_MASKn values are evaluated from            */
/* required-features.h under the generated autoconf.h config set with  */
/* a small expression evaluator.                                        */

typedef struct {
    char *name;
    int idx;
} FeatEnt;

typedef struct {
    FeatEnt *v;
    int n, cap;
} FeatMap;

static void featmap_put(FeatMap *m, const char *name, int idx) {
    for (int i = 0; i < m->n; i++)
        if (!strcmp(m->v[i].name, name)) {
            m->v[i].idx = idx;
            return;
        }
    if (m->n >= m->cap) {
        m->cap = m->cap ? m->cap * 2 : 256;
        m->v = (FeatEnt *)realloc(m->v, (size_t)m->cap * sizeof(FeatEnt));
        if (!m->v) exit(1);
    }
    m->v[m->n].name = xstrdup(name);
    m->v[m->n].idx = idx;
    m->n++;
}

static int featmap_get(const FeatMap *m, const char *name) {
    for (int i = 0; i < m->n; i++)
        if (!strcmp(m->v[i].name, name)) return m->v[i].idx;
    return -1;
}

static void featmap_free(FeatMap *m) {
    for (int i = 0; i < m->n; i++) free(m->v[i].name);
    free(m->v);
    m->v = NULL;
    m->n = m->cap = 0;
}

/* Parse "#define X86_FEATURE_NAME ( W*32+ B)" lines, plus NCAPINTS. */
static int featmap_parse_header(const char *path, FeatMap *m, int *ncapints) {
    unsigned char *data = NULL;
    size_t length = 0;
    if (read_whole(path, &data, &length) != 0) return -1;
    char *cursor = (char *)data;
    char *end = cursor + length;
    while (cursor < end) {
        char *line_end = memchr(cursor, '\n', (size_t)(end - cursor));
        size_t llen = line_end ? (size_t)(line_end - cursor) : (size_t)(end - cursor);
        char *line = xstrndup(cursor, llen);
        cursor = line_end ? line_end + 1 : end;
        const char *t = line;
        while (*t == ' ' || *t == '\t') t++;
        if (!strncmp(t, "#define", 7) && (t[7] == ' ' || t[7] == '\t')) {
            const char *p = t + 7;
            while (*p == ' ' || *p == '\t') p++;
            const char *name_end = p;
            while (*name_end && *name_end != ' ' && *name_end != '\t' && *name_end != '(')
                name_end++;
            char *name = xstrndup(p, (size_t)(name_end - p));
            if (ncapints && !strcmp(name, "NCAPINTS")) {
                *ncapints = (int)strtol(name_end, NULL, 10);
            } else if (!strncmp(name, "X86_FEATURE_", 12)) {
                const char *star = strstr(name_end, "*32");
                if (star) {
                    const char *plus = strchr(star, '+');
                    if (plus) {
                        /* word is the number right before '*' */
                        const char *w = star;
                        while (w > name_end && w[-1] >= '0' && w[-1] <= '9') w--;
                        int word = (int)strtol(w, NULL, 10);
                        int bit = (int)strtol(plus + 1, NULL, 10);
                        featmap_put(m, name, word * 32 + bit);
                    }
                }
            }
            free(name);
        }
        free(line);
    }
    free(data);
    return 0;
}

static void capflags_dump_array(Buf *out, const char *array, const char *size_str,
                                const char *pfx, const char *postfix,
                                const char *const *header_lines, int n_header_lines) {
    char line[CFPKG_PATH_MAX];
    snprintf(line, sizeof(line), "const char * const %s[%s] = {\n", array, size_str);
    buf_puts(out, line);
    size_t pfx_sz = strlen(pfx) + 1; /* echo | wc -c */
    int tabs_avail = postfix && *postfix ? 6 : 5;
    for (int li = 0; li < n_header_lines; li++) {
        /* sed 's/\t/ /g' then match ^ *# *define *PFX */
        char buf[CFPKG_PATH_MAX];
        const char *src = header_lines[li];
        size_t bl = 0;
        for (size_t k = 0; src[k] && bl + 1 < sizeof(buf); k++)
            buf[bl++] = src[k] == '\t' ? ' ' : src[k];
        buf[bl] = '\0';
        const char *p = buf;
        while (*p == ' ') p++;
        if (*p != '#') continue;
        p++;
        while (*p == ' ') p++;
        if (strncmp(p, "define", 6)) continue;
        p += 6;
        while (*p == ' ') p++;
        if (strncmp(p, pfx, strlen(pfx))) continue;
        p += strlen(pfx);
        const char *name_start = p;
        while (*p && *p != ' ') p++;
        size_t name_len = (size_t)(p - name_start);
        if (!name_len) continue;
        char *name = xstrndup(name_start, name_len);
        /* VALUE: quoted string right after the last comment opener */
        const char *comment = NULL;
        for (const char *q = name_start; *q; q++)
            if (q[0] == '/' && q[1] == '*') comment = q;
        const char *value = NULL;
        char *value_buf = NULL;
        if (comment) {
            const char *v = comment + 2;
            while (*v == ' ') v++;
            if (*v == '"') {
                const char *vend = strchr(v + 1, '"');
                if (vend) {
                    value_buf = xstrndup(v, (size_t)(vend - v) + 1);
                    /* tr A-Z a-z over the whole quoted string */
                    for (char *c = value_buf; *c; c++)
                        if (*c >= 'A' && *c <= 'Z') *c = (char)(*c - 'A' + 'a');
                    value = value_buf;
                }
            }
        }
        if (!value) {
            free(name);
            continue;
        }
        int tabcount;
        if (postfix && *postfix) {
            int tt = (int)pfx_sz + (int)(strlen(postfix) + 1) + 2;
            tabcount = (48 - (tt + 1) - (int)(strlen(name) + 1)) / 8;
            snprintf(line, sizeof(line), "\t[%s%s - %s]", pfx, name, postfix);
        } else {
            tabcount = (40 - ((int)pfx_sz + 1) - (int)(strlen(name) + 1)) / 8;
            snprintf(line, sizeof(line), "\t[%s%s]", pfx, name);
        }
        buf_puts(out, line);
        int ntabs = tabcount < 0 ? tabs_avail : tabcount;
        if (ntabs > tabs_avail) ntabs = tabs_avail;
        for (int k = 0; k < ntabs; k++) buf_put(out, "\t", 1);
        snprintf(line, sizeof(line), " = %s,\n", value);
        buf_puts(out, line);
        free(value_buf);
        free(name);
    }
    buf_puts(out, "};\n");
}

static int gen_capflags(const char *srcdir) {
    char cpu_path[CFPKG_PATH_MAX], vmx_path[CFPKG_PATH_MAX];
    unsigned char *cpu_data = NULL, *vmx_data = NULL;
    size_t cpu_len = 0, vmx_len = 0;
    snprintf(cpu_path, sizeof(cpu_path), "%s/arch/x86/include/asm/cpufeatures.h", srcdir);
    snprintf(vmx_path, sizeof(vmx_path), "%s/arch/x86/include/asm/vmxfeatures.h", srcdir);
    if (read_whole(cpu_path, &cpu_data, &cpu_len) != 0) return -1;
    if (read_whole(vmx_path, &vmx_data, &vmx_len) != 0) {
        free(cpu_data);
        return -1;
    }
    /* split both headers into line arrays */
    const char **cpu_lines = NULL, **vmx_lines = NULL;
    int n_cpu = 0, n_vmx = 0;
    {
        char *cursor = (char *)cpu_data;
        char *end = cursor + cpu_len;
        int cap = 0;
        while (cursor < end) {
            char *le = memchr(cursor, '\n', (size_t)(end - cursor));
            size_t ll = le ? (size_t)(le - cursor) : (size_t)(end - cursor);
            if (n_cpu >= cap) {
                cap = cap ? cap * 2 : 512;
                cpu_lines = (const char **)realloc(cpu_lines, (size_t)cap * sizeof(char *));
                if (!cpu_lines) exit(1);
            }
            cpu_lines[n_cpu++] = xstrndup(cursor, ll);
            cursor = le ? le + 1 : end;
        }
    }
    {
        char *cursor = (char *)vmx_data;
        char *end = cursor + vmx_len;
        int cap = 0;
        while (cursor < end) {
            char *le = memchr(cursor, '\n', (size_t)(end - cursor));
            size_t ll = le ? (size_t)(le - cursor) : (size_t)(end - cursor);
            if (n_vmx >= cap) {
                cap = cap ? cap * 2 : 512;
                vmx_lines = (const char **)realloc(vmx_lines, (size_t)cap * sizeof(char *));
                if (!vmx_lines) exit(1);
            }
            vmx_lines[n_vmx++] = xstrndup(cursor, ll);
            cursor = le ? le + 1 : end;
        }
    }
    Buf out = {0};
    buf_puts(&out, "#ifndef _ASM_X86_CPUFEATURES_H\n");
    buf_puts(&out, "#include <asm/cpufeatures.h>\n");
    buf_puts(&out, "#endif\n");
    buf_puts(&out, "\n");
    capflags_dump_array(&out, "x86_cap_flags", "NCAPINTS*32", "X86_FEATURE_", "", cpu_lines,
                        n_cpu);
    buf_puts(&out, "\n");
    capflags_dump_array(&out, "x86_bug_flags", "NBUGINTS*32", "X86_BUG_", "NCAPINTS*32",
                        cpu_lines, n_cpu);
    buf_puts(&out, "\n");
    buf_puts(&out, "#ifdef CONFIG_X86_VMX_FEATURE_NAMES\n");
    buf_puts(&out, "#ifndef _ASM_X86_VMXFEATURES_H\n");
    buf_puts(&out, "#include <asm/vmxfeatures.h>\n");
    buf_puts(&out, "#endif\n");
    capflags_dump_array(&out, "x86_vmx_flags", "NVMXINTS*32", "VMX_FEATURE_", "", vmx_lines,
                        n_vmx);
    buf_puts(&out, "#endif /* CONFIG_X86_VMX_FEATURE_NAMES */\n");
    int rc = write_generated(srcdir, "arch/x86/kernel/cpu/capflags.c", out.data, out.len);
    free(out.data);
    for (int i = 0; i < n_cpu; i++) free((void *)cpu_lines[i]);
    for (int i = 0; i < n_vmx; i++) free((void *)vmx_lines[i]);
    free(cpu_lines);
    free(vmx_lines);
    free(cpu_data);
    free(vmx_data);
    return rc;
}

/* --- tiny integer expression evaluator for required-features.h --- */

typedef struct {
    const char *s;
    const FeatMap *feats;
    const char *const *defs; /* macro-name -> body, parallel arrays */
    const char *const *def_bodies;
    int n_defs;
    const char *const *config_set;
    int n_config;
    int depth;
    int error;
} MaskEval;

static int64_t mask_eval_expr(MaskEval *e);

static int mask_config_defined(MaskEval *e, const char *name, size_t len) {
    for (int i = 0; i < e->n_config; i++)
        if (strlen(e->config_set[i]) == len && !strncmp(e->config_set[i], name, len))
            return 1;
    return 0;
}

static void mask_skip_ws(MaskEval *e) {
    while (*e->s == ' ' || *e->s == '\t') e->s++;
}

static int64_t mask_eval_primary(MaskEval *e) {
    mask_skip_ws(e);
    if (*e->s == '(') {
        e->s++;
        int64_t v = mask_eval_expr(e);
        mask_skip_ws(e);
        if (*e->s == ')') e->s++;
        else e->error = 1;
        return v;
    }
    if (*e->s == '~') {
        e->s++;
        return ~mask_eval_primary(e);
    }
    if (*e->s == '!') {
        e->s++;
        return !mask_eval_primary(e);
    }
    if (*e->s == '-') {
        e->s++;
        return -mask_eval_primary(e);
    }
    if (*e->s == '+') {
        e->s++;
        return mask_eval_primary(e);
    }
    if ((*e->s >= '0' && *e->s <= '9')) {
        char *endp = NULL;
        long long v = strtoll(e->s, &endp, 0);
        e->s = endp;
        /* skip integer suffixes */
        while (*e->s == 'u' || *e->s == 'U' || *e->s == 'l' || *e->s == 'L') e->s++;
        return (int64_t)v;
    }
    if ((*e->s >= 'a' && *e->s <= 'z') || (*e->s >= 'A' && *e->s <= 'Z') || *e->s == '_') {
        const char *start = e->s;
        while ((*e->s >= 'a' && *e->s <= 'z') || (*e->s >= 'A' && *e->s <= 'Z') ||
               (*e->s >= '0' && *e->s <= '9') || *e->s == '_')
            e->s++;
        size_t len = (size_t)(e->s - start);
        if (len == 7 && !strncmp(start, "defined", 7)) {
            mask_skip_ws(e);
            int paren = 0;
            if (*e->s == '(') {
                paren = 1;
                e->s++;
                mask_skip_ws(e);
            }
            const char *ns = e->s;
            while ((*e->s >= 'a' && *e->s <= 'z') || (*e->s >= 'A' && *e->s <= 'Z') ||
                   (*e->s >= '0' && *e->s <= '9') || *e->s == '_')
                e->s++;
            int found = mask_config_defined(e, ns, (size_t)(e->s - ns));
            /* also defined as a NEEd/mask define counts */
            if (!found)
                for (int i = 0; i < e->n_defs; i++)
                    if (strlen(e->defs[i]) == (size_t)(e->s - ns) &&
                        !strncmp(e->defs[i], ns, (size_t)(e->s - ns))) {
                        found = 1;
                        break;
                    }
            mask_skip_ws(e);
            if (paren && *e->s == ')') e->s++;
            return found;
        }
        /* macro body expansion */
        for (int i = 0; i < e->n_defs; i++) {
            if (strlen(e->defs[i]) == len && !strncmp(e->defs[i], start, len)) {
                if (e->depth > 16) {
                    e->error = 1;
                    return 0;
                }
                MaskEval sub = *e;
                sub.s = e->def_bodies[i];
                sub.depth = e->depth + 1;
                int64_t v = mask_eval_expr(&sub);
                if (sub.error) e->error = 1;
                return v;
            }
        }
        /* feature index */
        {
            char namebuf[128];
            if (len < sizeof(namebuf)) {
                memcpy(namebuf, start, len);
                namebuf[len] = '\0';
                int idx = featmap_get(e->feats, namebuf);
                if (idx >= 0) return idx;
                if (mask_config_defined(e, namebuf, len)) return 1;
            }
        }
        return 0; /* undefined identifier: 0, as in #if */
    }
    e->error = 1;
    if (*e->s) e->s++;
    return 0;
}

static int64_t mask_eval_shift(MaskEval *e) {
    int64_t v = mask_eval_primary(e);
    for (;;) {
        mask_skip_ws(e);
        if (e->s[0] == '<' && e->s[1] == '<') {
            e->s += 2;
            v <<= mask_eval_primary(e);
        } else if (e->s[0] == '>' && e->s[1] == '>') {
            e->s += 2;
            v >>= mask_eval_primary(e);
        } else
            break;
    }
    return v;
}

static int64_t mask_eval_and(MaskEval *e) {
    int64_t v = mask_eval_shift(e);
    for (;;) {
        mask_skip_ws(e);
        if (*e->s == '&' && e->s[1] != '&') {
            e->s++;
            v &= mask_eval_shift(e);
        } else
            break;
    }
    return v;
}

static int64_t mask_eval_xor(MaskEval *e) {
    int64_t v = mask_eval_and(e);
    for (;;) {
        mask_skip_ws(e);
        if (*e->s == '^') {
            e->s++;
            v ^= mask_eval_and(e);
        } else
            break;
    }
    return v;
}

static int64_t mask_eval_or(MaskEval *e) {
    int64_t v = mask_eval_xor(e);
    for (;;) {
        mask_skip_ws(e);
        if (*e->s == '|' && e->s[1] != '|') {
            e->s++;
            v |= mask_eval_xor(e);
        } else
            break;
    }
    return v;
}

static int64_t mask_eval_andand(MaskEval *e) {
    int64_t v = mask_eval_or(e);
    for (;;) {
        mask_skip_ws(e);
        if (e->s[0] == '&' && e->s[1] == '&') {
            e->s += 2;
            int64_t r = mask_eval_or(e);
            v = (v && r) ? 1 : 0;
        } else
            break;
    }
    return v;
}

static int64_t mask_eval_expr(MaskEval *e) {
    int64_t v = mask_eval_andand(e);
    for (;;) {
        mask_skip_ws(e);
        if (e->s[0] == '|' && e->s[1] == '|') {
            e->s += 2;
            int64_t r = mask_eval_andand(e);
            v = (v || r) ? 1 : 0;
        } else if (e->s[0] == '=' && e->s[1] == '=') {
            e->s += 2;
            v = (v == mask_eval_andand(e)) ? 1 : 0;
        } else if (e->s[0] == '!' && e->s[1] == '=') {
            e->s += 2;
            v = (v != mask_eval_andand(e)) ? 1 : 0;
        } else if (e->s[0] == '<' && e->s[1] == '=') {
            e->s += 2;
            v = (v <= mask_eval_andand(e)) ? 1 : 0;
        } else if (e->s[0] == '>' && e->s[1] == '=') {
            e->s += 2;
            v = (v >= mask_eval_andand(e)) ? 1 : 0;
        } else if (*e->s == '<' && e->s[1] != '<') {
            e->s++;
            v = (v < mask_eval_andand(e)) ? 1 : 0;
        } else if (*e->s == '>' && e->s[1] != '>') {
            e->s++;
            v = (v > mask_eval_andand(e)) ? 1 : 0;
        } else
            break;
    }
    return v;
}

typedef struct {
    char *name;
    char *body;
} MaskDef;

static int gen_cpustr(const char *srcdir) {
    char path[CFPKG_PATH_MAX];
    FeatMap feats;
    memset(&feats, 0, sizeof(feats));
    int ncapints = 0;
    snprintf(path, sizeof(path), "%s/arch/x86/include/asm/cpufeatures.h", srcdir);
    if (featmap_parse_header(path, &feats, &ncapints) != 0 || ncapints <= 0) {
        fprintf(stderr, "cfpkg kernel: cpustr: cannot parse cpufeatures.h\n");
        return -1;
    }
    /* config set from generated autoconf.h */
    const char **config = NULL;
    int n_config = 0, cap_config = 0;
    {
        unsigned char *data = NULL;
        size_t length = 0;
        snprintf(path, sizeof(path), "%s/include/generated/autoconf.h", srcdir);
        if (read_whole(path, &data, &length) != 0) {
            featmap_free(&feats);
            return -1;
        }
        char *cursor = (char *)data;
        char *end = cursor + length;
        while (cursor < end) {
            char *le = memchr(cursor, '\n', (size_t)(end - cursor));
            size_t ll = le ? (size_t)(le - cursor) : (size_t)(end - cursor);
            char *line = xstrndup(cursor, ll);
            cursor = le ? le + 1 : end;
            const char *t = line;
            while (*t == ' ' || *t == '\t') t++;
            if (!strncmp(t, "#define ", 8)) {
                const char *p = t + 8;
                while (*p == ' ' || *p == '\t') p++;
                const char *ne = p;
                while (*ne && *ne != ' ' && *ne != '\t') ne++;
                if (n_config >= cap_config) {
                    cap_config = cap_config ? cap_config * 2 : 256;
                    config = (const char **)realloc(config, (size_t)cap_config * sizeof(char *));
                    if (!config) exit(1);
                }
                config[n_config++] = xstrndup(p, (size_t)(ne - p));
            }
            free(line);
        }
        free(data);
    }
    /* feature strings from generated capflags.c */
    char **strs = (char **)calloc((size_t)ncapints * 32, sizeof(char *));
    if (!strs) exit(1);
    {
        unsigned char *data = NULL;
        size_t length = 0;
        snprintf(path, sizeof(path), "%s/arch/x86/kernel/cpu/capflags.c", srcdir);
        if (read_whole(path, &data, &length) != 0) {
            featmap_free(&feats);
            return -1;
        }
        char *cursor = (char *)data;
        char *end = cursor + length;
        while (cursor < end) {
            char *le = memchr(cursor, '\n', (size_t)(end - cursor));
            size_t ll = le ? (size_t)(le - cursor) : (size_t)(end - cursor);
            char *line = xstrndup(cursor, ll);
            cursor = le ? le + 1 : end;
            char *lb = strchr(line, '[');
            if (lb) {
                char *rb = strchr(lb, ']');
                if (rb) {
                    *rb = '\0';
                    char *eq = strchr(rb + 1, '"');
                    if (eq) {
                        char *qe = strchr(eq + 1, '"');
                        if (qe) {
                            *qe = '\0';
                            char *name = lb + 1;
                            while (*name == ' ' || *name == '\t') name++;
                            char *ne = name;
                            while (*ne && *ne != ' ' && *ne != '\t' && *ne != '-') ne++;
                            /* entries may be [X86_FEATURE_X - NCAPINTS*32] for
                             * bugs; cap flags have no postfix */
                            *ne = '\0';
                            int idx = featmap_get(&feats, name);
                            if (idx >= 0 && idx < ncapints * 32)
                                strs[idx] = xstrdup(eq + 1);
                        }
                    }
                }
            }
            free(line);
        }
        free(data);
    }
    /* REQUIRED_MASKn / NEED_* defines from required-features.h */
    MaskDef *defs = NULL;
    int n_defs = 0, cap_defs = 0;
    {
        unsigned char *data = NULL;
        size_t length = 0;
        snprintf(path, sizeof(path), "%s/arch/x86/include/asm/required-features.h", srcdir);
        if (read_whole(path, &data, &length) != 0) {
            featmap_free(&feats);
            return -1;
        }
        /* join backslash continuations first */
        Buf joined = {0};
        for (size_t i = 0; i < length; i++) {
            if (data[i] == '\\' && i + 1 < length && data[i + 1] == '\n') {
                buf_put(&joined, " ", 1);
                i++;
                continue;
            }
            buf_put(&joined, &data[i], 1);
        }
        buf_put(&joined, "", 1);
        free(data);
        struct {
            int parent_active, active, any_taken;
        } stack[32];
        int sp = 0;
        char *cursor = (char *)joined.data;
        char *end = cursor + joined.len;
        while (cursor < end) {
            char *le = memchr(cursor, '\n', (size_t)(end - cursor));
            size_t ll = le ? (size_t)(le - cursor) : (size_t)(end - cursor);
            char *line = xstrndup(cursor, ll);
            cursor = le ? le + 1 : end;
            const char *t = line;
            while (*t == ' ' || *t == '\t') t++;
            int active_now = sp == 0 ? 1 : stack[sp - 1].active;
            if (t[0] == '#') {
                const char *dt = t + 1;
                while (*dt == ' ' || *dt == '\t') dt++;
                if (!strncmp(dt, "if", 2) && (dt[2] == ' ' || dt[2] == '\t' || dt[2] == 'd' ||
                                              dt[2] == 'n' || dt[2] == '\0')) {
                    int cond = 1;
                    if (dt[2] == 'd' || dt[2] == 'n') {
                        /* #ifdef/#ifndef */
                        const char *p = dt + (dt[2] == 'd' ? 5 : 6);
                        while (*p == ' ' || *p == '\t') p++;
                        const char *ne = p;
                        while (*ne && *ne != ' ' && *ne != '\t') ne++;
                        cond = mask_config_defined(&(MaskEval){0}, p, 0) ? 0 : 0;
                        /* membership test inline (config set is in scope) */
                        cond = 0;
                        for (int i = 0; i < n_config; i++)
                            if (strlen(config[i]) == (size_t)(ne - p) &&
                                !strncmp(config[i], p, (size_t)(ne - p)))
                                cond = 1;
                        if (dt[2] == 'n') cond = !cond;
                    } else {
                        MaskEval ev;
                        memset(&ev, 0, sizeof(ev));
                        ev.s = dt + 2;
                        ev.feats = &feats;
                        ev.config_set = config;
                        ev.n_config = n_config;
                        /* defs collected so far are visible to #if */
                        const char **dn = (const char **)malloc(sizeof(char *) * (size_t)(n_defs > 0 ? n_defs : 1));
                        const char **db = (const char **)malloc(sizeof(char *) * (size_t)(n_defs > 0 ? n_defs : 1));
                        if (!dn || !db) exit(1);
                        for (int i = 0; i < n_defs; i++) {
                            dn[i] = defs[i].name;
                            db[i] = defs[i].body;
                        }
                        ev.defs = dn;
                        ev.def_bodies = db;
                        ev.n_defs = n_defs;
                        cond = mask_eval_expr(&ev) != 0;
                        if (ev.error) cond = 0;
                        free(dn);
                        free(db);
                    }
                    if (sp < 32) {
                        stack[sp].parent_active = active_now;
                        stack[sp].active = active_now && cond;
                        stack[sp].any_taken = active_now && cond;
                        sp++;
                    }
                } else if (!strncmp(dt, "else", 4)) {
                    if (sp > 0) {
                        stack[sp - 1].active =
                            stack[sp - 1].parent_active && !stack[sp - 1].any_taken;
                        stack[sp - 1].any_taken = 1;
                    }
                } else if (!strncmp(dt, "elif", 4) || !strncmp(dt, "else", 4)) {
                    /* handled above for else; elif not present in this header */
                } else if (!strncmp(dt, "endif", 5)) {
                    if (sp > 0) sp--;
                } else if (!strncmp(dt, "define", 6) && active_now) {
                    const char *p = dt + 6;
                    while (*p == ' ' || *p == '\t') p++;
                    const char *ne = p;
                    while (*ne && *ne != ' ' && *ne != '\t' && *ne != '(') ne++;
                    char *name = xstrndup(p, (size_t)(ne - p));
                    const char *body = ne;
                    while (*body == ' ' || *body == '\t') body++;
                    if (n_defs >= cap_defs) {
                        cap_defs = cap_defs ? cap_defs * 2 : 64;
                        defs = (MaskDef *)realloc(defs, (size_t)cap_defs * sizeof(MaskDef));
                        if (!defs) exit(1);
                    }
                    /* replace existing */
                    int replaced = 0;
                    for (int i = 0; i < n_defs; i++)
                        if (!strcmp(defs[i].name, name)) {
                            free(defs[i].body);
                            defs[i].body = xstrdup(body);
                            replaced = 1;
                            break;
                        }
                    if (!replaced) {
                        defs[n_defs].name = name;
                        defs[n_defs].body = xstrdup(body);
                        n_defs++;
                    } else
                        free(name);
                }
            }
            free(line);
        }
        free(joined.data);
    }
    /* emit cpustr.h */
    Buf out = {0};
    char line[CFPKG_PATH_MAX];
    buf_puts(&out, "static const char x86_cap_strs[] =\n");
    for (int i = 0; i < ncapints; i++) {
        char mask_name[64];
        snprintf(mask_name, sizeof(mask_name), "REQUIRED_MASK%d", i);
        int64_t mask = 0;
        for (int d = 0; d < n_defs; d++) {
            if (strcmp(defs[d].name, mask_name)) continue;
            const char **dn = (const char **)malloc(sizeof(char *) * (size_t)(n_defs > 0 ? n_defs : 1));
            const char **db = (const char **)malloc(sizeof(char *) * (size_t)(n_defs > 0 ? n_defs : 1));
            if (!dn || !db) exit(1);
            for (int k = 0; k < n_defs; k++) {
                dn[k] = defs[k].name;
                db[k] = defs[k].body;
            }
            MaskEval ev;
            memset(&ev, 0, sizeof(ev));
            ev.s = defs[d].body;
            ev.feats = &feats;
            ev.defs = dn;
            ev.def_bodies = db;
            ev.n_defs = n_defs;
            ev.config_set = config;
            ev.n_config = n_config;
            mask = mask_eval_expr(&ev);
            if (ev.error)
                fprintf(stderr, "cfpkg kernel: cpustr: cannot evaluate %s\n", mask_name);
            free(dn);
            free(db);
            break;
        }
        (void)mask; /* mkcpustr emits the mask name, not its value */
        for (int j = 0; j < 32; j++) {
            int idx = i * 32 + j;
            const char *str = strs[idx];
            if (i == ncapints - 1 && j == 31) {
                if (!str) str = "";
                snprintf(line, sizeof(line), "\t\"\\x%02x\\x%02x\"\"%s\"\n", i, j, str);
                buf_puts(&out, line);
            } else if (str) {
                snprintf(line, sizeof(line),
                         "#if REQUIRED_MASK%d & (1 << %d)\n"
                         "\t\"\\x%02x\\x%02x\"\"%s\\0\"\n"
                         "#endif\n",
                         i, j, i, j, str);
                buf_puts(&out, line);
            }
        }
    }
    buf_puts(&out, "\t;\n");
    int rc = write_generated(srcdir, "arch/x86/boot/cpustr.h", out.data, out.len);
    free(out.data);
    for (int i = 0; i < n_config; i++) free((void *)config[i]);
    free(config);
    for (int i = 0; i < ncapints * 32; i++) free(strs[i]);
    free(strs);
    for (int i = 0; i < n_defs; i++) {
        free(defs[i].name);
        free(defs[i].body);
    }
    free(defs);
    featmap_free(&feats);
    return rc;
}

static int gen_syscall_headers(const char *srcdir) {
    /* syscall headers */
    {
        const char *tbl32 = "arch/x86/entry/syscalls/syscall_32.tbl";
        const char *tbl64 = "arch/x86/entry/syscalls/syscall_64.tbl";
        const char *abis_i386[] = {"i386"};
        const char *abis_64[] = {"common", "64"};
        const char *abis_x32[] = {"common", "x32"};
        const char *abis_x32_only[] = {"x32"};
        char p32[CFPKG_PATH_MAX], p64[CFPKG_PATH_MAX];
        snprintf(p32, sizeof(p32), "%s/%s", srcdir, tbl32);
        snprintf(p64, sizeof(p64), "%s/%s", srcdir, tbl64);
        struct {
            const char *tbl;
            const char *const *abis;
            int nabis;
            const char *offset;
            const char *prefix;
            const char *out;
            int systbl;
        } jobs[] = {
            {p32, abis_i386, 1, NULL, "", "arch/x86/include/generated/uapi/asm/unistd_32.h", 0},
            {p64, abis_64, 2, NULL, "", "arch/x86/include/generated/uapi/asm/unistd_64.h", 0},
            {p64, abis_x32, 2, "__X32_SYSCALL_BIT", "", "arch/x86/include/generated/uapi/asm/unistd_x32.h", 0},
            {p64, abis_x32_only, 1, NULL, "x32_", "arch/x86/include/generated/asm/unistd_64_x32.h", 0},
            {p32, abis_i386, 1, NULL, "ia32_", "arch/x86/include/generated/asm/unistd_32_ia32.h", 0},
            {p32, abis_i386, 1, NULL, NULL, "arch/x86/include/generated/asm/syscalls_32.h", 1},
            {p64, abis_64, 2, NULL, NULL, "arch/x86/include/generated/asm/syscalls_64.h", 1},
        };
        for (size_t i = 0; i < sizeof(jobs) / sizeof(jobs[0]); i++) {
            int rc = jobs[i].systbl
                ? gen_systbl(jobs[i].tbl, jobs[i].abis, jobs[i].nabis, jobs[i].out)
                : gen_syshdr(jobs[i].tbl, jobs[i].abis, jobs[i].nabis,
                             jobs[i].offset, jobs[i].prefix ? jobs[i].prefix : "", jobs[i].out);
            if (rc != 0) return -1;
        }
        if (mv_find("CONFIG_X86_X32_ABI")) {
            if (gen_systbl(p64, abis_x32, 2, "arch/x86/include/generated/asm/syscalls_x32.h") != 0)
                return -1;
        }
        if (mv_find("CONFIG_XEN")) {
            fprintf(stderr, "cfpkg kernel: CONFIG_XEN hypercall header generation is not implemented yet\n");
            return -1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* bounds.h / asm-offsets.h via a cfabric-compiled probe object        */
/*                                                                     */
/* Replaces gcc -S + sed-offsets.  The generator source (bounds.c /    */
/* asm-offsets.c, with quoted includes inlined) is transformed        */
/* textually: top-level lines (includes, type definitions) are copied, */
/* preprocessor conditionals inside function bodies are carried into   */
/* the probe's initializer streams, and each DEFINE/OFFSET/BLANK/      */
/* COMMENT (plus local ENTRY()-style macro templates) becomes a        */
/* designated entry in cf_probe_values[]/cf_probe_present[].  The      */
/* probe is compiled with cfabric -c and the constant values are read  */
/* back from the object's symbol table -- no host execution, no gcc.   */

enum ProbeKind { PROBE_DEFINE = 0, PROBE_BLANK = 1, PROBE_COMMENT = 2 };

typedef struct {
    int kind;
    char *name;    /* define name */
    char *expr;    /* defining expression text (for the trailing comment) */
    char *comment; /* comment text */
} ProbeEntry;

typedef struct {
    char *name, *param, *prefix, *type;
} ProbeMacro;

typedef struct {
    Buf header, values, present;
    ProbeEntry *entries;
    int n_entries, cap_entries;
    ProbeMacro macros[16];
    int n_macros;
    int depth;
    Buf pending;    /* top-level declaration lines awaiting ';' or '{' */
    int in_decl;    /* inside a top-level struct/union/enum declaration */
    char *guards[32];
    int n_guards;
} ProbeCtx;

static char *probe_trim_dup(const char *s, size_t n) {
    while (n && (*s == ' ' || *s == '\t')) { s++; n--; }
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == ';')) n--;
    return xstrndup(s, n);
}

/* Split s[0..n) on top-level commas; returns count, fills starts/lengths. */
static int probe_split_args(const char *s, size_t n, const char **starts, size_t *lens,
                            int max_args) {
    int count = 0, depth = 0;
    size_t start = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || (s[i] == ',' && depth == 0)) {
            if (count < max_args) {
                starts[count] = s + start;
                lens[count] = i - start;
                count++;
            }
            start = i + 1;
            continue;
        }
        if (s[i] == '(') depth++;
        else if (s[i] == ')') depth--;
    }
    return count;
}

/* Inner text of the call starting at s (s points at or before '('). */
static int probe_call_inner(const char *s, const char **inner, size_t *inner_len) {
    const char *open = strchr(s, '(');
    if (!open) return -1;
    int depth = 0;
    for (const char *p = open; *p; p++) {
        if (*p == '(') depth++;
        else if (*p == ')' && --depth == 0) {
            *inner = open + 1;
            *inner_len = (size_t)(p - (open + 1));
            return 0;
        }
    }
    return -1;
}

static int probe_add_entry(ProbeCtx *ctx, int kind, const char *name, const char *expr,
                           const char *comment) {
    if (ctx->n_entries >= ctx->cap_entries) {
        ctx->cap_entries = ctx->cap_entries ? ctx->cap_entries * 2 : 64;
        ctx->entries = (ProbeEntry *)realloc(ctx->entries,
                                             (size_t)ctx->cap_entries * sizeof(ProbeEntry));
        if (!ctx->entries) exit(1);
    }
    int idx = ctx->n_entries++;
    ProbeEntry *e = &ctx->entries[idx];
    e->kind = kind;
    e->name = name ? xstrdup(name) : NULL;
    e->expr = expr ? xstrdup(expr) : NULL;
    e->comment = comment ? xstrdup(comment) : NULL;
    char line[CFPKG_PATH_MAX * 2];
    if (kind == PROBE_DEFINE) {
        snprintf(line, sizeof(line), "[%d] = (long)(%s),\n", idx, expr);
        buf_puts(&ctx->values, line);
    }
    snprintf(line, sizeof(line), "[%d] = 1,\n", idx);
    buf_puts(&ctx->present, line);
    return 0;
}

static void probe_emit_guards(ProbeCtx *ctx) {
    for (int i = 0; i < ctx->n_guards; i++) {
        buf_puts(&ctx->values, ctx->guards[i]);
        buf_puts(&ctx->present, ctx->guards[i]);
    }
}

static void probe_close_guards(ProbeCtx *ctx) {
    for (int i = 0; i < ctx->n_guards; i++) {
        buf_puts(&ctx->values, "#endif\n");
        buf_puts(&ctx->present, "#endif\n");
    }
}

static int probe_process_file(ProbeCtx *ctx, const char *path);

static int probe_process_included(ProbeCtx *ctx, const char *dir, const char *rel) {
    char path[CFPKG_PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/%s", dir, rel) >= (int)sizeof(path)) return -1;
    probe_emit_guards(ctx);
    int rc = probe_process_file(ctx, path);
    probe_close_guards(ctx);
    return rc;
}

static int probe_process_file(ProbeCtx *ctx, const char *path) {
    unsigned char *data = NULL;
    size_t length = 0;
    if (read_whole(path, &data, &length) != 0) return -1;
    const char *dir_end = strrchr(path, '/');
    char dir[CFPKG_PATH_MAX];
    if (dir_end) {
        size_t dn = (size_t)(dir_end - path);
        if (dn >= sizeof(dir)) dn = sizeof(dir) - 1;
        memcpy(dir, path, dn);
        dir[dn] = '\0';
    } else {
        snprintf(dir, sizeof(dir), ".");
    }
    char *cursor = (char *)data;
    char *end = cursor + length;
    int saved_depth = ctx->depth;
    ctx->depth = 0;
    while (cursor < end) {
        char *line_end = memchr(cursor, '\n', (size_t)(end - cursor));
        size_t llen = line_end ? (size_t)(line_end - cursor) : (size_t)(end - cursor);
        char *line = xstrndup(cursor, llen);
        cursor = line_end ? line_end + 1 : end;
        const char *t = line;
        while (*t == ' ' || *t == '\t') t++;
        size_t tl = strlen(t);
        while (tl && (t[tl - 1] == '\r')) tl--;
        int is_directive = t[0] == '#';
        const char *dt = t; /* directive text after '#', spaces skipped */
        if (is_directive) {
            dt = t + 1;
            while (*dt == ' ' || *dt == '\t') dt++;
        }
        int handled = 0;

        /* local macro template: #define NAME(param) OFFSET(pre_##param, TYPE, param) */
        if (is_directive && !strncmp(dt, "define", 6) &&
            (dt[6] == ' ' || dt[6] == '\t')) {
            const char *p = dt + 6;
            while (*p == ' ' || *p == '\t') p++;
            const char *open = strchr(p, '(');
            if (open && open > p) {
                const char *close = strchr(open, ')');
                if (close) {
                    char *mname = xstrndup(p, (size_t)(open - p));
                    char *param = probe_trim_dup(open + 1, (size_t)(close - (open + 1)));
                    const char *body = close + 1;
                    while (*body == ' ' || *body == '\t') body++;
                    if (!strncmp(body, "OFFSET(", 7) && ctx->n_macros < 16) {
                        const char *inner;
                        size_t ilen;
                        if (probe_call_inner(body, &inner, &ilen) == 0) {
                            const char *starts[8];
                            size_t lens[8];
                            int na = probe_split_args(inner, ilen, starts, lens, 8);
                            char *a0 = na > 0 ? probe_trim_dup(starts[0], lens[0]) : NULL;
                            char *a1 = na > 1 ? probe_trim_dup(starts[1], lens[1]) : NULL;
                            char *hash = a0 ? strstr(a0, "##") : NULL;
                            ProbeMacro *m = &ctx->macros[ctx->n_macros++];
                            m->name = mname;
                            m->param = param;
                            m->type = a1 ? a1 : xstrdup("");
                            if (hash) {
                                *hash = '\0';
                                m->prefix = probe_trim_dup(a0, strlen(a0));
                            } else {
                                m->prefix = xstrdup("");
                            }
                            free(a0);
                            handled = 1;
                        }
                    }
                    if (!handled) {
                        free(mname);
                        free(param);
                    }
                }
            }
        }
        /* #undef of a local template */
        if (!handled && is_directive && !strncmp(dt, "undef", 5) &&
            (dt[5] == ' ' || dt[5] == '\t')) {
            const char *p = dt + 5;
            while (*p == ' ' || *p == '\t') p++;
            for (int i = 0; i < ctx->n_macros; i++) {
                size_t nl = strlen(ctx->macros[i].name);
                if (!strncmp(p, ctx->macros[i].name, nl) &&
                    (p[nl] == '\0' || p[nl] == ' ' || p[nl] == '\t')) {
                    free(ctx->macros[i].name);
                    free(ctx->macros[i].param);
                    free(ctx->macros[i].prefix);
                    free(ctx->macros[i].type);
                    memmove(&ctx->macros[i], &ctx->macros[i + 1],
                            (size_t)(ctx->n_macros - i - 1) * sizeof(ProbeMacro));
                    ctx->n_macros--;
                    handled = 1;
                    break;
                }
            }
        }
        /* quoted include: inline recursively (with active guards) */
        if (!handled && is_directive && !strncmp(dt, "include", 7) &&
            (dt[7] == ' ' || dt[7] == '\t')) {
            const char *p = dt + 7;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '"') {
                const char *close = strchr(p + 1, '"');
                if (close) {
                    char *rel = xstrndup(p + 1, (size_t)(close - (p + 1)));
                    if (probe_process_included(ctx, dir, rel) != 0) {
                        free(rel);
                        free(line);
                        free(data);
                        return -1;
                    }
                    free(rel);
                    handled = 1;
                }
            } else if (*p == '<') {
                buf_puts(&ctx->header, line);
                buf_puts(&ctx->header, "\n");
                handled = 1;
            }
        }
        /* DEFINE/OFFSET/BLANK/COMMENT and local macro invocations */
        if (!handled && !is_directive && t[0]) {
            const char *word = NULL;
            if (!strncmp(t, "DEFINE(", 7)) word = "DEFINE";
            else if (!strncmp(t, "OFFSET(", 7)) word = "OFFSET";
            else if (!strncmp(t, "BLANK(", 6)) word = "BLANK";
            else if (!strncmp(t, "COMMENT(", 8)) word = "COMMENT";
            else {
                for (int i = 0; i < ctx->n_macros; i++) {
                    size_t nl = strlen(ctx->macros[i].name);
                    if (!strncmp(t, ctx->macros[i].name, nl) && t[nl] == '(') {
                        word = "ENTRY";
                        break;
                    }
                }
            }
            if (word) {
                const char *inner;
                size_t ilen;
                if (probe_call_inner(t, &inner, &ilen) == 0) {
                    const char *starts[16];
                    size_t lens[16];
                    int na = probe_split_args(inner, ilen, starts, lens, 16);
                    char *a0 = na > 0 ? probe_trim_dup(starts[0], lens[0]) : xstrdup("");
                    if (!strcmp(word, "DEFINE") && na >= 2) {
                        char *name = a0;
                        char *expr = probe_trim_dup(starts[1], lens[1]);
                        probe_add_entry(ctx, PROBE_DEFINE, name, expr, NULL);
                        free(name);
                        free(expr);
                    } else if (!strcmp(word, "OFFSET") && na >= 3) {
                        char *type = probe_trim_dup(starts[1], lens[1]);
                        char *member = probe_trim_dup(starts[2], lens[2]);
                        char expr[CFPKG_PATH_MAX];
                        if (!strncmp(type, "struct ", 7))
                            snprintf(expr, sizeof(expr), "offsetof(%s, %s)", type, member);
                        else
                            snprintf(expr, sizeof(expr), "offsetof(struct %s, %s)", type,
                                     member);
                        probe_add_entry(ctx, PROBE_DEFINE, a0, expr, NULL);
                        free(type);
                        free(member);
                        free(a0);
                    } else if (!strcmp(word, "BLANK")) {
                        probe_add_entry(ctx, PROBE_BLANK, NULL, NULL, NULL);
                        free(a0);
                    } else if (!strcmp(word, "COMMENT")) {
                        char *ctext = probe_trim_dup(inner, ilen);
                        probe_add_entry(ctx, PROBE_COMMENT, NULL, NULL, ctext);
                        free(ctext);
                        free(a0);
                    } else if (!strcmp(word, "ENTRY")) {
                        for (int i = 0; i < ctx->n_macros; i++) {
                            size_t nl = strlen(ctx->macros[i].name);
                            if (!strncmp(t, ctx->macros[i].name, nl) && t[nl] == '(') {
                                char *arg = a0;
                                char *name = (char *)malloc(strlen(ctx->macros[i].prefix) +
                                                            strlen(arg) + 1);
                                if (!name) exit(1);
                                sprintf(name, "%s%s", ctx->macros[i].prefix, arg);
                                char expr[CFPKG_PATH_MAX];
                                if (!strncmp(ctx->macros[i].type, "struct ", 7))
                                    snprintf(expr, sizeof(expr), "offsetof(%s, %s)",
                                             ctx->macros[i].type, arg);
                                else
                                    snprintf(expr, sizeof(expr), "offsetof(struct %s, %s)",
                                             ctx->macros[i].type, arg);
                                probe_add_entry(ctx, PROBE_DEFINE, name, expr, NULL);
                                free(name);
                                break;
                            }
                        }
                        free(a0);
                    } else {
                        free(a0);
                    }
                    handled = 1;
                }
            }
        }
        if (!handled && is_directive) {
            /* track the depth-0 guard stack for quoted-include inlining */
            if (ctx->depth == 0) {
                if (!strncmp(dt, "if", 2) &&
                    (dt[2] == ' ' || dt[2] == '\t' || dt[2] == 'd' || dt[2] == 'n' ||
                     dt[2] == '\0') &&
                    ctx->n_guards < 32) {
                    ctx->guards[ctx->n_guards] = (char *)malloc(tl + 2);
                    if (!ctx->guards[ctx->n_guards]) exit(1);
                    memcpy(ctx->guards[ctx->n_guards], t, tl);
                    ctx->guards[ctx->n_guards][tl] = '\n';
                    ctx->guards[ctx->n_guards][tl + 1] = '\0';
                    ctx->n_guards++;
                } else if (!strncmp(dt, "else", 4) && ctx->n_guards > 0) {
                    free(ctx->guards[ctx->n_guards - 1]);
                    ctx->guards[ctx->n_guards - 1] = (char *)malloc(tl + 2);
                    if (!ctx->guards[ctx->n_guards - 1]) exit(1);
                    memcpy(ctx->guards[ctx->n_guards - 1], t, tl);
                    ctx->guards[ctx->n_guards - 1][tl] = '\n';
                    ctx->guards[ctx->n_guards - 1][tl + 1] = '\0';
                } else if (!strncmp(dt, "endif", 5) && ctx->n_guards > 0) {
                    ctx->n_guards--;
                    free(ctx->guards[ctx->n_guards]);
                    ctx->guards[ctx->n_guards] = NULL;
                }
                buf_puts(&ctx->header, line);
                buf_puts(&ctx->header, "\n");
            } else {
                buf_puts(&ctx->values, line);
                buf_puts(&ctx->values, "\n");
                buf_puts(&ctx->present, line);
                buf_puts(&ctx->present, "\n");
            }
            handled = 1;
        }
        if (!handled && !is_directive) {
            /* Brace-delta (strings stripped) drives both the function-body
             * depth and the pending-declaration flush: top-level lines are
             * held until ';' (flush to header), discarded when a '{' opens
             * a function body, or kept whole for struct/enum declarations. */
            int delta = 0;
            int in_str = 0, in_chr = 0;
            for (size_t i = 0; i < tl; i++) {
                char c = t[i];
                if (in_str) {
                    if (c == '\\') i++;
                    else if (c == '"') in_str = 0;
                    continue;
                }
                if (in_chr) {
                    if (c == '\\') i++;
                    else if (c == '\'') in_chr = 0;
                    continue;
                }
                if (c == '"') in_str = 1;
                else if (c == '\'') in_chr = 1;
                else if (c == '{') delta++;
                else if (c == '}') delta--;
            }
            int d_after = ctx->depth + delta;
            if (d_after < 0) d_after = 0;
            if (ctx->depth == 0 || ctx->in_decl) {
                buf_puts(&ctx->pending, line);
                buf_puts(&ctx->pending, "\n");
                if (ctx->in_decl) {
                    if (d_after == 0 && tl && t[tl - 1] == ';') {
                        if (ctx->pending.data)
                            buf_put(&ctx->header, ctx->pending.data, ctx->pending.len);
                        ctx->pending.len = 0;
                        ctx->in_decl = 0;
                    }
                } else if (d_after > 0) {
                    char *ptext = ctx->pending.data ? (char *)ctx->pending.data : "";
                    if (strstr(ptext, "struct ") || strstr(ptext, "union ") ||
                        strstr(ptext, "enum ") || strstr(ptext, "typedef")) {
                        ctx->in_decl = 1;
                    } else {
                        ctx->pending.len = 0; /* function signature: drop */
                    }
                } else if (tl && t[tl - 1] == ';') {
                    if (ctx->pending.data)
                        buf_put(&ctx->header, ctx->pending.data, ctx->pending.len);
                    ctx->pending.len = 0;
                }
            }
            ctx->depth = d_after;
        }
        free(line);
    }
    ctx->depth = saved_depth;
    free(data);
    return 0;
}

static char *kernel_find_cfabric_path(void) {
    char error[512];
    return cfpkg_find_cfabric(NULL, g_argv0, error, sizeof(error));
}

/* Read a probe array (long[]) from a compiled ET_REL object by symbol name. */
static int probe_read_array(const char *obj_path, const char *sym_name, int64_t **out_values,
                            int *out_count) {
    unsigned char *data = NULL;
    size_t length = 0;
    if (read_whole(obj_path, &data, &length) != 0) return -1;
    Elf elf;
    int rc = -1;
    if (elf_open(&elf, data, length) != 0 || !elf.is64) goto done;
    for (unsigned s = 0; s < elf.shnum; s++) {
        uint32_t name, type, link;
        uint64_t flags, addr, offset, size;
        if (elf_shdr(&elf, s, &name, &type, &flags, &addr, &offset, &size, &link) != 0)
            continue;
        if (type != 2 /* SHT_SYMTAB */) continue;
        uint32_t sn, st2, sl;
        uint64_t sf, sa, soff, ssize;
        if (elf_shdr(&elf, link, &sn, &st2, &sf, &sa, &soff, &ssize, &sl) != 0) continue;
        uint64_t count = size / 24;
        for (uint64_t i = 0; i < count; i++) {
            const unsigned char *sym = data + offset + i * 24;
            uint32_t name_off = elf_u32(sym);
            const char *nm = elf_string(&elf, soff, ssize, name_off);
            if (strcmp(nm, sym_name)) continue;
            uint64_t value = elf_u64(sym + 8);
            uint64_t sz = elf_u64(sym + 16);
            unsigned shndx = elf_u16(sym + 6);
            if (shndx == 0 || shndx >= elf.shnum) continue;
            uint32_t tn, tt, tl2;
            uint64_t tf, ta, toff, tsize;
            if (elf_shdr(&elf, shndx, &tn, &tt, &tf, &ta, &toff, &tsize, &tl2) != 0) continue;
            int n = (int)(sz / 8);
            int64_t *vals = (int64_t *)malloc((size_t)(n > 0 ? n : 1) * sizeof(int64_t));
            if (!vals) exit(1);
            for (int k = 0; k < n; k++) {
                uint64_t at = toff + value + (uint64_t)k * 8;
                vals[k] = at + 8 <= length ? (int64_t)elf_u64(data + at) : 0;
            }
            *out_values = vals;
            *out_count = n;
            rc = 0;
            goto done;
        }
    }
done:
    free(data);
    return rc;
}

static int gen_offsets_via_probe(const char *srcdir, const char *src_rel, const char *guard,
                                 const char *out_rel) {
    char src_path[CFPKG_PATH_MAX];
    snprintf(src_path, sizeof(src_path), "%s/%s", srcdir, src_rel);
    ProbeCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    if (probe_process_file(&ctx, src_path) != 0) {
        fprintf(stderr, "cfpkg kernel: transforming %s for probe failed\n", src_rel);
        return -1;
    }
    Buf probe = {0};
    if (ctx.header.data) buf_put(&probe, ctx.header.data, ctx.header.len);
    buf_puts(&probe, "\nlong cf_probe_values[] = {\n");
    if (ctx.values.data) buf_put(&probe, ctx.values.data, ctx.values.len);
    buf_puts(&probe, "};\nlong cf_probe_present[] = {\n");
    if (ctx.present.data) buf_put(&probe, ctx.present.data, ctx.present.len);
    buf_puts(&probe, "};\n");

    char probe_src[CFPKG_PATH_MAX], probe_obj[CFPKG_PATH_MAX];
    snprintf(probe_src, sizeof(probe_src), "%s/.cfpkg-probe.c", srcdir);
    snprintf(probe_obj, sizeof(probe_obj), "%s/.cfpkg-probe.o", srcdir);
    if (write_whole(probe_src, probe.data, probe.len) != 0) {
        free(probe.data);
        return -1;
    }
    free(probe.data);
    char *cfabric_path = kernel_find_cfabric_path();
    if (!cfabric_path) {
        fprintf(stderr, "cfpkg kernel: cannot locate cfabric for %s probe\n", src_rel);
        remove(probe_src);
        return -1;
    }
    char *argv[96];
    int argc = 0;
    argv[argc++] = cfabric_path;
    argv[argc++] = "--arch=x64";
    argv[argc++] = "--target=x86_64-linux";
    argv[argc++] = "--grow-buffers";
    argv[argc++] = "-D__GNUC__=14";
    argv[argc++] = "-D__GNUC_MINOR__=2";
    argv[argc++] = "-D__GNUC_PATCHLEVEL__=0";
    for (size_t i = 0; i < X86_BASE_FLAGS_COUNT; i++) argv[argc++] = (char *)g_x86_base_flags[i];
    argv[argc++] = "-O2";
    argv[argc++] = "-c";
    argv[argc++] = ".cfpkg-probe.c";
    argv[argc++] = "-o";
    argv[argc++] = ".cfpkg-probe.o";
    argv[argc] = NULL;
    int crc = run_in_dir(argv, srcdir);
    free(cfabric_path);
    if (crc != 0) {
        fprintf(stderr, "cfpkg kernel: compiling %s probe failed (cfabric rc=%d)\n", src_rel,
                crc);
        /* keep .cfpkg-probe.c so the transformed source can be inspected */
        remove(probe_obj);
        return -1;
    }
    int64_t *values = NULL, *present = NULL;
    int n_values = 0, n_present = 0;
    int ok = probe_read_array(probe_obj, "cf_probe_values", &values, &n_values) == 0 &&
             probe_read_array(probe_obj, "cf_probe_present", &present, &n_present) == 0;
    remove(probe_src);
    remove(probe_obj);
    if (!ok) {
        fprintf(stderr, "cfpkg kernel: reading %s probe object failed\n", src_rel);
        free(values);
        free(present);
        return -1;
    }
    Buf out = {0};
    char line[CFPKG_PATH_MAX + 512];
    snprintf(line, sizeof(line),
             "#ifndef %s\n#define %s\n/*\n * DO NOT MODIFY.\n *\n * This file was generated by "
             "Kbuild\n */\n\n",
             guard, guard);
    buf_puts(&out, line);
    for (int i = 0; i < ctx.n_entries; i++) {
        if (i >= n_present || !present[i]) continue;
        ProbeEntry *e = &ctx.entries[i];
        if (e->kind == PROBE_BLANK) {
            buf_puts(&out, "\n");
        } else if (e->kind == PROBE_COMMENT) {
            snprintf(line, sizeof(line), "/* %s */\n", e->comment ? e->comment : "");
            buf_puts(&out, line);
        } else {
            int64_t v = i < n_values ? values[i] : 0;
            snprintf(line, sizeof(line), "#define %s %lld /* %s */\n", e->name,
                     (long long)v, e->expr ? e->expr : "");
            buf_puts(&out, line);
        }
    }
    buf_puts(&out, "\n#endif\n");
    free(values);
    free(present);
    int rc = write_generated(srcdir, out_rel, out.data, out.len);
    free(out.data);
    return rc;
}

static int gen_bounds_h(const char *srcdir) {
    /* bounds.h via cfabric probe object (no gcc -S / sed-offsets) */
    return gen_offsets_via_probe(srcdir, "kernel/bounds.c", "__LINUX_BOUNDS_H__",
                                 "include/generated/bounds.h");
}

static int gen_timeconst_h(const char *srcdir) {
    /* timeconst.h */
    {
        Buf out = {0};
        gen_timeconst_text((uint64_t)config_int_value("HZ", 250), &out);
        int rc = write_generated(srcdir, "include/generated/timeconst.h", out.data, out.len);
        free(out.data);
        if (rc != 0) return -1;
    }
    return 0;
}

static int gen_asm_wrappers_a(const char *srcdir) {
    return gen_asm_wrappers(srcdir, "arch/x86/include/asm/Kbuild", "arch/x86/include/asm",
                            "arch/x86/include/generated/asm", "include/asm-generic/Kbuild");
}
static int gen_asm_wrappers_b(const char *srcdir) {
    return gen_asm_wrappers(srcdir, "arch/x86/include/uapi/asm/Kbuild", "arch/x86/include/uapi/asm",
                            "arch/x86/include/generated/uapi/asm", "include/uapi/asm-generic/Kbuild");
}

typedef int (*GenTask)(const char *);
/* Run independent header-generation tasks with a fork pool of at most
 * `jobs` concurrent children (in-process sequential when jobs <= 1). */
static int run_gen_tasks(GenTask *tasks, const char **names, int n,
                         const char *srcdir, int jobs) {
#ifdef _WIN32
    (void)names;
    (void)jobs;
    for (int i = 0; i < n; i++)
        if (tasks[i](srcdir) != 0) return -1;
    return 0;
#else
    if (jobs <= 1 || n <= 1) {
        for (int i = 0; i < n; i++)
            if (tasks[i](srcdir) != 0) return -1;
        return 0;
    }
    pid_t pids[16];
    int launched = 0, running = 0, failed = 0;
    for (int i = 0; i < n; i++) pids[i] = -1;
    while (launched < n || running > 0) {
        while (launched < n && running < jobs) {
            pid_t pid = fork();
            if (pid == 0) {
                int rc = tasks[launched](srcdir);
                fflush(NULL);
                _exit(rc ? 1 : 0);
            }
            if (pid < 0) {
                fprintf(stderr, "cfpkg kernel: fork failed in headers phase\n");
                failed = 1;
                launched++;
                continue;
            }
            pids[launched] = pid;
            launched++;
            running++;
        }
        if (running > 0) {
            int status = 0;
            pid_t done;
            while ((done = waitpid(-1, &status, 0)) < 0 && errno == EINTR) {}
            if (done > 0) {
                running--;
                for (int i = 0; i < n; i++)
                    if (pids[i] == done) {
                        pids[i] = -1;
                        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                            fprintf(stderr, "cfpkg kernel: header generation failed: %s\n", names[i]);
                            failed = 1;
                        }
                        break;
                    }
            }
        }
    }
    return failed ? -1 : 0;
#endif /* !_WIN32 */
}

/* Reproducible-build stamps (standard kbuild env vars):
 *   KBUILD_BUILD_TIMESTAMP  verbatim UTS_VERSION date string
 *   SOURCE_DATE_EPOCH       seconds since the epoch, formatted in UTC
 *   KBUILD_BUILD_VERSION    numeric build counter (default 1, never incremented)
 *   KBUILD_BUILD_USER/HOST  compile.h identity (defaults "cfabric"/"reproducible")
 * With none of them set the kernel is pinned to the epoch, so repeated
 * builds from the same tree are byte-identical. */
static int repro_parse_epoch(unsigned long long *out) {
    const char *s = getenv("SOURCE_DATE_EPOCH");
    if (!s || !*s) return 0;
    unsigned long long v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        v = v * 10 + (unsigned long long)(*p - '0');
        if (v > 4102444800ULL) return 0; /* year 2100 bound */
    }
    *out = v;
    return 1;
}

static void repro_format_date(char *buf, size_t size) {
    static const char *const wday[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const char *ts = getenv("KBUILD_BUILD_TIMESTAMP");
    if (ts && *ts) {
        snprintf(buf, size, "%s", ts);
        return;
    }
    unsigned long long epoch = 0;
    (void)repro_parse_epoch(&epoch);
    time_t t = (time_t)epoch;
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
#ifdef _WIN32
    gmtime_s(&tmv, &t);
#else
    gmtime_r(&t, &tmv);
#endif
    snprintf(buf, size, "%s %s %2d %02d:%02d:%02d UTC %d",
             wday[tmv.tm_wday % 7], mon[tmv.tm_mon % 12], tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec, tmv.tm_year + 1900);
}

static long repro_build_version(void) {
    const char *bv = getenv("KBUILD_BUILD_VERSION");
    if (bv && *bv) {
        long v = strtol(bv, NULL, 10);
        if (v > 0) return v;
    }
    return 1;
}

static int gen_kernel_headers(const char *srcdir, int jobs) {
    char error[512];
    (void)error;
    /* Independent generation tasks (different output files), run with a
     * fork pool.  Ordering barriers: bounds.h needs the wrappers and
     * syscall headers; asm-offsets.h needs timeconst.h. */
    {
        GenTask stage1[] = {
            gen_syscall_headers, gen_asm_wrappers_a, gen_asm_wrappers_b,
            gen_orc_hash_h, gen_crc32table_h, gen_inat_tables,
            gen_initramfs_inc, gen_shipped_copies, gen_vt_tables, gen_capflags
        };
        const char *stage1_names[] = {
            "syscall headers", "asm wrappers", "uapi asm wrappers",
            "orc_hash.h", "crc32table.h", "inat-tables.c",
            "initramfs_inc_data", "*_shipped copies", "vt tables", "capflags.c"
        };
        if (run_gen_tasks(stage1, stage1_names, (int)(sizeof(stage1) / sizeof(*stage1)),
                          srcdir, jobs) != 0)
            return -1;
        GenTask stage2[] = {gen_bounds_h, gen_timeconst_h};
        const char *stage2_names[] = {"bounds.h", "timeconst.h"};
        if (run_gen_tasks(stage2, stage2_names, (int)(sizeof(stage2) / sizeof(*stage2)),
                          srcdir, jobs) != 0)
            return -1;
    }
    if (gen_offsets_via_probe(srcdir, "arch/x86/kernel/asm-offsets.c", "__ASM_OFFSETS_H__",
                              "include/generated/asm-offsets.h") != 0)
        return -1;
    /* version.h (uapi) from Makefile version numbers */
    {
        char major[16] = "", minor[16] = "", patch[16] = "";
        char mkpath[CFPKG_PATH_MAX];
        unsigned char *mk = NULL;
        size_t mklen = 0;
        snprintf(mkpath, sizeof(mkpath), "%s/Makefile", srcdir);
        if (read_whole(mkpath, &mk, &mklen) != 0) return -1;
        makefile_var((const char *)mk, "VERSION", major, sizeof(major));
        makefile_var((const char *)mk, "PATCHLEVEL", minor, sizeof(minor));
        makefile_var((const char *)mk, "SUBLEVEL", patch, sizeof(patch));
        free(mk);
        Buf out = {0};
        char line[512];
        long code = (strtol(major, NULL, 10) << 16) + (strtol(minor, NULL, 10) << 8) +
                    strtol(patch, NULL, 10);
        snprintf(line, sizeof(line), "#define LINUX_VERSION_CODE %ld\n", code);
        buf_puts(&out, line);
        buf_puts(&out, "#define KERNEL_VERSION(a,b,c) (((a) << 16) + ((b) << 8) + ((c) > 255 ? 255 : (c)))\n");
        snprintf(line, sizeof(line), "#define LINUX_VERSION_MAJOR %s\n", major);
        buf_puts(&out, line);
        snprintf(line, sizeof(line), "#define LINUX_VERSION_PATCHLEVEL %s\n", minor);
        buf_puts(&out, line);
        snprintf(line, sizeof(line), "#define LINUX_VERSION_SUBLEVEL %s\n", patch);
        buf_puts(&out, line);
        int rc = write_generated(srcdir, "include/generated/uapi/linux/version.h", out.data, out.len);
        free(out.data);
        if (rc != 0) return -1;
        /* utsrelease.h */
        char version[128];
        char extra[32] = "";
        snprintf(mkpath, sizeof(mkpath), "%s/Makefile", srcdir);
        if (read_whole(mkpath, &mk, &mklen) == 0) {
            makefile_var((const char *)mk, "EXTRAVERSION", extra, sizeof(extra));
            free(mk);
        }
        /* CONFIG_LOCALVERSION raw (unquoted) from .config */
        char localversion[256] = "";
        {
            char *cfg = NULL;
            size_t cfglen = 0;
            char cfgpath[CFPKG_PATH_MAX];
            snprintf(cfgpath, sizeof(cfgpath), "%s/.config", srcdir);
            if (cfpkg_read_file(cfgpath, &cfg, &cfglen, error, sizeof(error)) == 0) {
                const char *hit = strstr(cfg, "CONFIG_LOCALVERSION=");
                if (hit) {
                    const char *v = hit + strlen("CONFIG_LOCALVERSION=");
                    size_t n = 0;
                    if (*v == '"') {
                        v++;
                        while (v[n] && v[n] != '"' && v[n] != '\n' && n < sizeof(localversion) - 1) {
                            if (v[n] == '\\' && (v[n + 1] == '"' || v[n + 1] == '\\')) n++;
                            localversion[n] = v[n];
                            n++;
                        }
                    } else {
                        while (v[n] && v[n] != '\n' && n < sizeof(localversion) - 1) {
                            localversion[n] = v[n];
                            n++;
                        }
                    }
                    localversion[n] = '\0';
                }
                free(cfg);
            }
        }
        (void)patch;
        snprintf(version, sizeof(version), "%s.%s.%s%s%s", major, minor, patch, extra, localversion);
        Buf rel = {0};
        snprintf(line, sizeof(line), "#define UTS_RELEASE \"%s\"\n", version);
        buf_puts(&rel, line);
        rc = write_generated(srcdir, "include/generated/utsrelease.h", rel.data, rel.len);
        free(rel.data);
        if (rc != 0) return -1;
        {
            Buf krel = {0};
            buf_puts(&krel, version);
            buf_puts(&krel, "\n");
            if (write_generated(srcdir, "include/config/kernel.release", krel.data, krel.len) != 0) {
                free(krel.data);
                return -1;
            }
            free(krel.data);
        }
    }
    /* utsversion.h + placeholder utsversion-tmp.h (reproducible stamp) */
    {
        long build_number = repro_build_version();
        char numbuf[32];
        snprintf(numbuf, sizeof(numbuf), "%ld", build_number);
        if (write_generated(srcdir, ".version", (const unsigned char *)numbuf, strlen(numbuf)) != 0)
            return -1;
        char datebuf[128];
        repro_format_date(datebuf, sizeof(datebuf));
        Buf out = {0};
        char line[512];
        snprintf(line, sizeof(line), "#define UTS_VERSION \"#%ld %s\"\n", build_number, datebuf);
        buf_puts(&out, line);
        int rc = write_generated(srcdir, "include/generated/utsversion.h", out.data, out.len);
        if (rc == 0)
            rc = write_generated(srcdir, "init/utsversion-tmp.h",
                                 (const unsigned char *)"#define UTS_VERSION \"# \"\n", 24);
        free(out.data);
        if (rc != 0) return -1;
    }
    /* compile.h (identity pinned for reproducibility; see repro_build_version) */
    {
        const char *by = getenv("KBUILD_BUILD_USER");
        const char *host_env = getenv("KBUILD_BUILD_HOST");
        char host[256] = "";
        char line[CFPKG_PATH_MAX + 512];
        Buf out = {0};
        if (!by || !*by) by = "cfabric";
        if (!host_env || !*host_env) host_env = "reproducible";
        snprintf(host, sizeof(host), "%s", host_env);
        snprintf(line, sizeof(line), "#define UTS_MACHINE\t\t\"x86_64\"\n");
        buf_puts(&out, line);
        snprintf(line, sizeof(line), "#define LINUX_COMPILE_BY\t\"%s\"\n", by);
        buf_puts(&out, line);
        snprintf(line, sizeof(line), "#define LINUX_COMPILE_HOST\t\"%s\"\n", host);
        buf_puts(&out, line);
        {
            char compiler[512] = "gcc (CFabric)";
            char *cf_version = NULL;
            size_t cf_len = 0;
            char *cfabric_path = cfpkg_find_cfabric(NULL, g_argv0, error, sizeof(error));
            if (cfabric_path) {
                char *args[3] = {cfabric_path, "--version", NULL};
                if (cfpkg_run_capture(args, &cf_version, &cf_len) == 0 && cf_version) {
                    char *nl = strchr(cf_version, '\n');
                    if (nl) *nl = '\0';
                } else {
                    free(cf_version);
                    cf_version = NULL;
                }
                free(cfabric_path);
            }
            if (cf_version)
                snprintf(compiler, sizeof(compiler), "%s", cf_version);
            snprintf(line, sizeof(line), "#define LINUX_COMPILER\t\t\"%s\"\n", compiler);
            buf_puts(&out, line);
            free(cf_version);
        }
        int rc = write_generated(srcdir, "include/generated/compile.h", out.data, out.len);
        free(out.data);
        if (rc != 0) return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* kallsyms generation (identity tokens; format compatible with        *
 * scripts/kallsyms.c output consumed by kernel/kallsyms.c)            */

typedef struct {
    uint64_t addr;
    char type;
    const char *name;
    unsigned seq;
} KSym;

static int cmp_ksym_addr_name(const void *a, const void *b) {
    const KSym *sa = (const KSym *)a;
    const KSym *sb = (const KSym *)b;
    if (sa->addr != sb->addr) return sa->addr < sb->addr ? -1 : 1;
    return strcmp(sa->name, sb->name);
}

static int ksym_is_linker_provide(const char *name) {
    size_t len = strlen(name);
    if (len < 8) return 0;
    if (name[0] != '_' || name[1] != '_') return 0;
    if (!strncmp(name + 2, "start_", 6)) return 1;
    if (!strncmp(name + 2, "stop_", 5)) return 1;
    if (!strncmp(name + 2, "end_", 4)) return 1;
    if (!strcmp(name + len - 6, "_start")) return 1;
    if (!strcmp(name + len - 4, "_end")) return 1;
    return 0;
}

static int cmp_ksym_kallsyms_order(const void *a, const void *b) {
    const KSym *sa = *(KSym *const *)a;
    const KSym *sb = *(KSym *const *)b;
    if (sa->addr != sb->addr) return sa->addr < sb->addr ? -1 : 1;
    int wa = sa->type == 'w' || sa->type == 'W';
    int wb = sb->type == 'w' || sb->type == 'W';
    if (wa != wb) return wa - wb;
    wa = ksym_is_linker_provide(sa->name);
    wb = ksym_is_linker_provide(sb->name);
    if (wa != wb) return wa - wb;
    wa = 0;
    while (sa->name[wa] == '_') wa++;
    wb = 0;
    while (sb->name[wb] == '_') wb++;
    if (wa != wb) return wa - wb;
    return (int)sa->seq - (int)sb->seq;
}

static int cmp_ksym_name_order(const void *a, const void *b) {
    const KSym *sa = *(KSym *const *)a;
    const KSym *sb = *(KSym *const *)b;
    int ret = strcmp(sa->name, sb->name);
    if (!ret) {
        if (sa->addr != sb->addr) return sa->addr < sb->addr ? -1 : 1;
        return (int)sa->seq - (int)sb->seq;
    }
    return ret;
}

static char kallsyms_nm_type(const Elf *elf, unsigned bind, unsigned sym_type,
                             unsigned shndx) {
    char base;
    if (sym_type == 6) return bind == 2 ? 'w' : 'U'; /* STT_GNU_IFUNC-ish/UND */
    if (shndx == 0) return bind == 2 ? 'w' : 'U';
    if (shndx == 0xfff1) base = 'A';
    else if (shndx == 0xfff2) base = 'C';
    else {
        uint32_t name, type, link;
        uint64_t flags, addr, offset, size;
        if (elf_shdr(elf, shndx, &name, &type, &flags, &addr, &offset, &size, &link) != 0)
            return 'N';
        if (flags & 0x4) base = 'T';       /* SHF_EXECINSTR */
        else if (type == 8) base = 'B';    /* SHT_NOBITS */
        else if (flags & 0x1) base = 'D';  /* SHF_WRITE */
        else base = 'R';
    }
    if (bind == 2) /* STB_WEAK */
        return (base == 'T') ? 'W' : 'V';
    if (bind == 0) return (char)(base - 'A' + 'a');
    return base;
}

static int mksysmap_filtered(char type, const char *name) {
    /* type letters dropped by scripts/mksysmap */
    if (type == 'a' || type == 'N' || type == 'U' || type == 'w') return 1;
    size_t len = strlen(name);
    if (len && name[len - 1] == '$') return 1;
    if (strstr(name, ".L")) return 1;
    if (strstr(name, "__efistub_")) return 1;
    if (!strncmp(name, "__pi_", 5) && (name[5] == '$' || name[5] == '\0')) return 1;
    if (strstr(name, "__pi_.L")) return 1;
    if (!strncmp(name, "__kvm_nvhe_", 11) && (name[11] == '$' || name[11] == '\0')) return 1;
    if (strstr(name, "__kvm_nvhe_.L")) return 1;
    if (!strncmp(name, "__", 2) && strstr(name, "Thunk_")) return 1;
    if (strstr(name, "__kcfi_typeid_")) return 1;
    if (strstr(name, "__crc_")) return 1;
    if (strstr(name, "__kstrtab_")) return 1;
    if (strstr(name, "__kstrtabns_")) return 1;
    if (len >= 10 && !strcmp(name + len - 10, "_from_arm")) return 1;
    if (len >= 11 && !strcmp(name + len - 11, "_from_thumb")) return 1;
    if (len >= 7 && !strcmp(name + len - 7, "_veneer")) return 1;
    if (!strcmp(name, "L0") || !strcmp(name, "_SDA_BASE_") || !strcmp(name, "_SDA2_BASE_")) return 1;
    if (strstr(name, ".long_branch.")) return 1;
    if (strstr(name, ".plt_branch.")) return 1;
    return 0;
}

/* --- minimal ELF64 data-object writer (piggy / kernel_info) ---------
 * These two compressed objects are pure data (an incbin blob plus a
 * handful of symbols); emitting the ELF directly avoids assembling
 * their generated .S with an external assembler. */

static void buf_put_u16le(Buf *b, uint16_t v) {
    unsigned char t[2] = {(unsigned char)v, (unsigned char)(v >> 8)};
    buf_put(b, t, 2);
}

static void buf_put_u64le(Buf *b, uint64_t v) {
    buf_put_u32le(b, (uint32_t)v);
    buf_put_u32le(b, (uint32_t)(v >> 32));
}

static void buf_align(Buf *b, size_t a) {
    while (b->len % a) {
        unsigned char z = 0;
        buf_put(b, &z, 1);
    }
}

typedef struct {
    const char *name;
    const unsigned char *data;
    size_t len;
    uint64_t flags;
} ElfObjSec;

typedef struct {
    const char *name;   /* NULL for the null symbol */
    uint8_t bind;       /* 0 local, 1 global */
    uint8_t type;       /* 0 notype */
    uint16_t shndx;     /* 1-based section index, or 0xfff1 (SHN_ABS) */
    uint64_t value;
    uint64_t size;
} ElfObjSym;

/* One RELA entry against secs[0] (the .text section). */
typedef struct {
    uint32_t offset;    /* offset within secs[0] */
    uint16_t sym;       /* symbol index */
    uint8_t type;       /* R_X86_64_* */
    int64_t addend;
} ElfObjRela;

/* syms[0] must be the null symbol; locals precede globals. */
static int write_elf_data_object(const char *path, const ElfObjSec *secs, int nsecs,
                                 const ElfObjSym *syms, int nsyms,
                                 const ElfObjRela *relas, int nrelas) {
    if (nsecs > 60 || nsyms > 120) {
        fprintf(stderr, "cfpkg kernel: internal ELF object too large\n");
        return -1;
    }
    Buf img = {0}, strtab = {0}, shstr = {0};
    uint32_t sym_name_off[128] = {0};
    uint64_t secoff[64] = {0};
    buf_put(&strtab, "\0", 1);
    for (int i = 1; i < nsyms; i++) {
        if (!syms[i].name) continue;
        sym_name_off[i] = (uint32_t)strtab.len;
        buf_puts(&strtab, syms[i].name);
        buf_put(&strtab, "\0", 1);
    }
    buf_put(&shstr, "\0", 1);
    uint32_t sec_name_off[64] = {0};
    for (int i = 0; i < nsecs; i++) {
        sec_name_off[i] = (uint32_t)shstr.len;
        buf_puts(&shstr, secs[i].name);
        buf_put(&shstr, "\0", 1);
    }
    uint32_t symtab_name = (uint32_t)shstr.len;
    buf_puts(&shstr, ".symtab");
    buf_put(&shstr, "\0", 1);
    uint32_t strtab_name = (uint32_t)shstr.len;
    buf_puts(&shstr, ".strtab");
    buf_put(&shstr, "\0", 1);
    uint32_t shstr_name = (uint32_t)shstr.len;
    buf_puts(&shstr, ".shstrtab");
    buf_put(&shstr, "\0", 1);
    uint32_t rela_name = 0;
    if (nrelas > 0) {
        rela_name = (uint32_t)shstr.len;
        buf_puts(&shstr, ".rela");
        buf_puts(&shstr, secs[0].name);
        buf_put(&shstr, "\0", 1);
    }

    unsigned char hdr[64] = {0};
    buf_put(&img, hdr, sizeof(hdr));
    for (int i = 0; i < nsecs; i++) {
        secoff[i] = img.len;
        buf_put(&img, secs[i].data, secs[i].len);
    }
    buf_align(&img, 8);
    uint64_t symtab_off = img.len;
    uint32_t first_nonlocal = 0;
    while (first_nonlocal < (uint32_t)nsyms && syms[first_nonlocal].bind == 0)
        first_nonlocal++;
    for (int i = 0; i < nsyms; i++) {
        buf_put_u32le(&img, sym_name_off[i]);
        unsigned char info = (unsigned char)((syms[i].bind << 4) | syms[i].type);
        buf_put(&img, &info, 1);
        unsigned char zero = 0;
        buf_put(&img, &zero, 1);
        buf_put_u16le(&img, syms[i].shndx);
        buf_put_u64le(&img, syms[i].value);
        buf_put_u64le(&img, syms[i].size);
    }
    uint64_t strtab_off = img.len;
    buf_put(&img, strtab.data, strtab.len);
    uint64_t shstr_off = img.len;
    buf_put(&img, shstr.data, shstr.len);
    buf_align(&img, 8);
    uint64_t rela_off = 0;
    if (nrelas > 0) {
        rela_off = img.len;
        for (int i = 0; i < nrelas; i++) {
            buf_put_u64le(&img, relas[i].offset);
            buf_put_u64le(&img, ((uint64_t)relas[i].sym << 32) | relas[i].type);
            buf_put_u64le(&img, (uint64_t)relas[i].addend);
        }
        buf_align(&img, 8);
    }
    uint64_t shoff = img.len;
    int nall = nsecs + 4 + (nrelas > 0 ? 1 : 0);
    for (int s = 0; s < nall; s++) {
        uint32_t nm = 0, typ = 0, link = 0, info = 0, align = 1, entsize = 0;
        uint64_t flags = 0, addr = 0, off = 0, size = 0;
        if (s >= 1 && s <= nsecs) {
            nm = sec_name_off[s - 1];
            typ = 1; /* PROGBITS */
            flags = secs[s - 1].flags;
            off = secoff[s - 1];
            size = secs[s - 1].len;
        } else if (s == nsecs + 1) {
            nm = symtab_name; typ = 2; off = symtab_off;
            size = (uint64_t)nsyms * 24;
            link = (uint32_t)(nsecs + 2);
            info = first_nonlocal; align = 8; entsize = 24;
        } else if (s == nsecs + 2) {
            nm = strtab_name; typ = 3; off = strtab_off; size = strtab.len;
        } else if (s == nsecs + 3) {
            nm = shstr_name; typ = 3; off = shstr_off; size = shstr.len;
        } else if (s == nsecs + 4) {
            nm = rela_name; typ = 4; flags = 0x40 /* SHF_INFO_LINK */;
            off = rela_off; size = (uint64_t)nrelas * 24;
            link = (uint32_t)(nsecs + 1); info = 1; align = 8; entsize = 24;
        }
        buf_put_u32le(&img, nm);
        buf_put_u32le(&img, typ);
        buf_put_u64le(&img, flags);
        buf_put_u64le(&img, addr);
        buf_put_u64le(&img, off);
        buf_put_u64le(&img, size);
        buf_put_u32le(&img, link);
        buf_put_u32le(&img, info);
        buf_put_u64le(&img, align);
        buf_put_u64le(&img, entsize);
    }
    unsigned char *eh = img.data;
    eh[0] = 0x7f; eh[1] = 'E'; eh[2] = 'L'; eh[3] = 'F';
    eh[4] = 2; /* ELFCLASS64 */
    eh[5] = 1; /* little endian */
    eh[6] = 1; /* version */
    elf_put_u32(eh + 16, 1);          /* ET_REL */
    eh[18] = 62; eh[19] = 0;          /* EM_X86_64 */
    elf_put_u32(eh + 20, 1);          /* version */
    elf_put_u64(eh + 40, shoff);
    eh[52] = 64; eh[53] = 0;          /* e_ehsize */
    eh[58] = 64; eh[59] = 0;          /* e_shentsize */
    eh[60] = (unsigned char)nall; eh[61] = 0;
    eh[62] = (unsigned char)(nsecs + 3); eh[63] = 0;
    int rc = write_whole(path, img.data, img.len);
    free(img.data);
    free(strtab.data);
    free(shstr.data);
    return rc;
}


static int kallsyms_generate(const char *elf_path, const char *out_s_path) {
    KSym *syms = NULL;
    size_t n_syms = 0, cap_syms = 0;
    uint64_t text_start = 0, text_end = 0, init_start = 0, init_end = 0, text_sym = 0;
    int have_ranges = 0;
    if (elf_path) {
        unsigned char *data = NULL;
        size_t length = 0;
        if (read_whole(elf_path, &data, &length) != 0) return -1;
        Elf elf;
        if (elf_open(&elf, data, length) != 0 || !elf.is64) {
            fprintf(stderr, "cfpkg kernel: '%s' is not an ELF64 file (kallsyms)\n", elf_path);
            free(data);
            return -1;
        }
        for (unsigned s = 0; s < elf.shnum; s++) {
            uint32_t name, type, link;
            uint64_t flags, addr, offset, size;
            if (elf_shdr(&elf, s, &name, &type, &flags, &addr, &offset, &size, &link) != 0)
                continue;
            if (type != 2) continue;
            uint32_t str_name, str_type, str_link;
            uint64_t str_flags, str_addr, str_off, str_size;
            if (elf_shdr(&elf, link, &str_name, &str_type, &str_flags, &str_addr,
                         &str_off, &str_size, &str_link) != 0)
                continue;
            size_t stride = 24;
            uint64_t count = size / stride;
            for (uint64_t i = 0; i < count; i++) {
                const unsigned char *sym = data + offset + i * stride;
                uint32_t sym_name = elf_u32(sym);
                unsigned info = sym[4];
                unsigned bind = info >> 4;
                unsigned sym_type = info & 0xf;
                unsigned shndx = elf_u16(sym + 6);
                uint64_t value = elf_u64(sym + 8);
                const char *nm = elf_string(&elf, str_off, str_size, sym_name);
                if (!nm[0]) continue;
                if (!strcmp(nm, "_stext")) text_start = value;
                else if (!strcmp(nm, "_etext")) text_end = value;
                else if (!strcmp(nm, "_sinittext")) init_start = value;
                else if (!strcmp(nm, "_einittext")) init_end = value;
                else if (!strcmp(nm, "_text")) text_sym = value;
                if (sym_type == 3 || sym_type == 4) continue; /* SECTION/FILE */
                char letter = kallsyms_nm_type(&elf, bind, sym_type, shndx);
                if (letter == 'u' || letter == 'n') continue;
                if ((letter == 'A' || letter == 'a') && strcmp(nm, "__kernel_syscall_via_break") &&
                    strcmp(nm, "__kernel_syscall_via_epc") && strcmp(nm, "__kernel_sigtramp") &&
                    strcmp(nm, "__gp"))
                    continue;
                if (mksysmap_filtered(letter, nm)) continue;
                if (n_syms >= cap_syms) {
                    cap_syms = cap_syms ? cap_syms * 2 : 8192;
                    syms = (KSym *)realloc(syms, cap_syms * sizeof(*syms));
                    if (!syms) exit(1);
                }
                syms[n_syms].addr = value;
                syms[n_syms].type = letter;
                syms[n_syms].name = xstrdup(nm);
                syms[n_syms].seq = 0;
                n_syms++;
            }
        }
        free(data);
        have_ranges = text_start && text_end;
    }
    /* nm -n order: by address (name tiebreak), then assign seq */
    qsort(syms, n_syms, sizeof(*syms), cmp_ksym_addr_name);
    for (size_t i = 0; i < n_syms; i++) syms[i].seq = (unsigned)i;

    /* symbol_valid filtering (no --all-symbols) */
    size_t kept = 0;
    for (size_t i = 0; i < n_syms; i++) {
        KSym *sym = &syms[i];
        int valid;
        if (!strncmp(sym->name, "__start_", 8) || !strncmp(sym->name, "__stop_", 8)) {
            valid = 1;
        } else if (!have_ranges) {
            valid = 0;
        } else {
            int in_text = sym->addr >= text_start && sym->addr <= text_end;
            int in_init = sym->addr >= init_start && sym->addr <= init_end;
            valid = in_text || in_init;
            if (valid && sym->addr == text_end && strcmp(sym->name, "_etext")) valid = 0;
            if (valid && sym->addr == init_end && strcmp(sym->name, "_einittext")) valid = 0;
        }
        if (valid) {
            if (kept != i) syms[kept] = syms[i];
            kept++;
        } else {
            free((void *)sym->name);
        }
    }
    n_syms = kept;

    /* kallsyms sort order */
    KSym **order = (KSym **)malloc((n_syms ? n_syms : 1) * sizeof(KSym *));
    if (!order) exit(1);
    for (size_t i = 0; i < n_syms; i++) order[i] = &syms[i];
    qsort(order, n_syms, sizeof(KSym *), cmp_ksym_kallsyms_order);
    {
        /* copy to a fresh array (in-place permutation would corrupt) */
        KSym *sorted = (KSym *)malloc((n_syms ? n_syms : 1) * sizeof(KSym));
        if (!sorted) exit(1);
        for (size_t i = 0; i < n_syms; i++) sorted[i] = *order[i];
        free(syms);
        syms = sorted;
        for (size_t i = 0; i < n_syms; i++) order[i] = &syms[i];
    }
    /* syms are now in final order; seq fields were reassigned below */

    uint64_t relative_base = n_syms ? syms[0].addr : 0;
    /* Emit the data tables as one .rodata blob in an ELF object,
     * byte-identical to the former generated .S layout (8-byte
     * alignment before each label). */
    Buf data = {0};
    uint64_t lab_num = 0, lab_names = 0, lab_markers = 0, lab_ttable = 0;
    uint64_t lab_tindex = 0, lab_offsets = 0, lab_relbase = 0, lab_seqs = 0;
    #define KSYM_ALIGN() buf_align(&data, 8)
    KSYM_ALIGN();
    lab_num = data.len;
    buf_put_u32le(&data, (uint32_t)n_syms);
    KSYM_ALIGN();
    lab_names = data.len;
    size_t markers_cap = (n_syms + 255) / 256;
    uint32_t *markers = (uint32_t *)calloc(markers_cap ? markers_cap : 1, sizeof(uint32_t));
    if (!markers) exit(1);
    size_t off = 0;
    for (size_t i = 0; i < n_syms; i++) {
        syms[i].seq = (unsigned)i;
        if ((i & 0xff) == 0) markers[i >> 8] = (uint32_t)off;
        size_t slen = strlen(syms[i].name) + 1; /* + type char */
        if (slen <= 0x7f) {
            unsigned char b = (unsigned char)slen;
            buf_put(&data, &b, 1);
            off += slen + 1;
        } else {
            unsigned char b2[2] = {(unsigned char)((slen & 0x7f) | 0x80),
                                   (unsigned char)((slen >> 7) & 0x7f)};
            buf_put(&data, b2, 2);
            off += slen + 2;
        }
        unsigned char tc = (unsigned char)syms[i].type;
        buf_put(&data, &tc, 1);
        buf_put(&data, syms[i].name, strlen(syms[i].name));
    }
    KSYM_ALIGN();
    lab_markers = data.len;
    for (size_t i = 0; i < markers_cap; i++) buf_put_u32le(&data, markers[i]);
    free(markers);
    KSYM_ALIGN();
    lab_ttable = data.len;
    unsigned token_index[256];
    unsigned token_off = 0;
    for (int i = 0; i < 256; i++) {
        token_index[i] = token_off;
        unsigned char e[2] = {(unsigned char)i, 0};
        if (i == 0) {
            unsigned char z = 0;
            buf_put(&data, &z, 1);
            /* token_off intentionally not advanced (matches prior .S) */
        } else {
            buf_put(&data, e, 2);
            token_off += 2;
        }
    }
    KSYM_ALIGN();
    lab_tindex = data.len;
    for (int i = 0; i < 256; i++) buf_put_u16le(&data, (uint16_t)token_index[i]);
    KSYM_ALIGN();
    lab_offsets = data.len;
    for (size_t i = 0; i < n_syms; i++) {
        uint64_t offset = syms[i].addr - relative_base;
        if (syms[i].addr < relative_base || offset > 0xffffffffULL) {
            fprintf(stderr, "cfpkg kernel: kallsyms: %s out of relative range\n", syms[i].name);
            free(order);
            free(data.data);
            return -1;
        }
        buf_put_u32le(&data, (uint32_t)offset);
    }
    KSYM_ALIGN();
    lab_relbase = data.len;
    buf_put_u64le(&data, 0); /* _text +/- delta via reloc below */
    KSYM_ALIGN();
    lab_seqs = data.len;
    qsort(order, n_syms, sizeof(KSym *), cmp_ksym_name_order);
    for (size_t i = 0; i < n_syms; i++) {
        unsigned char b3[3] = {(unsigned char)(order[i]->seq >> 16),
                               (unsigned char)(order[i]->seq >> 8),
                               (unsigned char)order[i]->seq};
        buf_put(&data, b3, 3);
    }
    free(order);
    #undef KSYM_ALIGN
    const ElfObjSec secs[] = {{".rodata", data.data, data.len, 2}};
    ElfObjSym ksyms[12];
    memset(ksyms, 0, sizeof(ksyms));
    ksyms[1] = (ElfObjSym){"kallsyms_num_syms", 1, 0, 1, lab_num, 4};
    ksyms[2] = (ElfObjSym){"kallsyms_names", 1, 0, 1, lab_names, 0};
    ksyms[3] = (ElfObjSym){"kallsyms_markers", 1, 0, 1, lab_markers, 0};
    ksyms[4] = (ElfObjSym){"kallsyms_token_table", 1, 0, 1, lab_ttable, 0};
    ksyms[5] = (ElfObjSym){"kallsyms_token_index", 1, 0, 1, lab_tindex, 0};
    ksyms[6] = (ElfObjSym){"kallsyms_offsets", 1, 0, 1, lab_offsets, 0};
    ksyms[7] = (ElfObjSym){"kallsyms_relative_base", 1, 0, 1, lab_relbase, 8};
    ksyms[8] = (ElfObjSym){"kallsyms_seqs_of_names", 1, 0, 1, lab_seqs, 0};
    ksyms[9] = (ElfObjSym){"_text", 1, 0, 0, 0, 0};
    ElfObjRela rela = {(uint32_t)lab_relbase, 9, 1 /* R_X86_64_64 */,
                       text_sym <= relative_base ? (int64_t)(relative_base - text_sym)
                                                 : -(int64_t)(text_sym - relative_base)};
    int rc = write_elf_data_object(out_s_path, secs, 1, ksyms, 10, &rela, 1);
    free(data.data);
    for (size_t i = 0; i < n_syms; i++) free((void *)syms[i].name);
    free(syms);
    return rc;
}

static long file_size_of(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return (long)st.st_size;
}

static int kernel_gen_images(const char *srcdir);

static void kern_phase_begin(const char *name);
static void kern_phase_end(void);

static int kernel_linux_link(const char *srcdir, const char *cfabric_path) {
    (void)cfabric_path;
    char error[512];
    char path[CFPKG_PATH_MAX];
    kern_phase_begin("archive");
    /* built-in.a: composite objects once (in TU order), then leaves */
    {
        char **members = NULL;
        int n_members = 0, cap_members = 0;
        for (size_t i = 0; i < g_tu_count + g_asm_count; i++) {
            TU *tu = i < g_tu_count ? &g_tus[i] : &g_asm_tus[i - g_tu_count];
            const char *member = tu->comp_obj ? tu->comp_obj : tu->obj;
            int dup = 0;
            for (int j = 0; j < n_members; j++)
                if (!strcmp(members[j], member)) dup = 1;
            if (dup) continue;
            if (!strcmp(member, "init/version-timestamp.o")) continue;
            if (n_members >= cap_members) {
                cap_members = cap_members ? cap_members * 2 : 1024;
                members = (char **)realloc(members, (size_t)cap_members * sizeof(char *));
                if (!members) exit(1);
            }
            members[n_members++] = xstrdup(member);
        }
        char **abs_members = (char **)malloc((size_t)n_members * sizeof(char *));
        if (!abs_members) exit(1);
        for (int i = 0; i < n_members; i++) {
            Buf joined = {0};
            buf_puts(&joined, srcdir);
            buf_puts(&joined, "/");
            buf_puts(&joined, members[i]);
            buf_put(&joined, "", 1);
            abs_members[i] = (char *)joined.data;
        }
        snprintf(path, sizeof(path), "%s/built-in.a", srcdir);
        int rc = ar_write_files(path, abs_members, n_members);
        for (int i = 0; i < n_members; i++) {
            free(members[i]);
            free(abs_members[i]);
        }
        free(members);
        free(abs_members);
        if (rc != 0) return 1;
    }
    kern_phase_end();
    kern_phase_begin("vmlinux-lds");
    /* vmlinux.lds from vmlinux.lds.S */
    if (kernel_gen_ld_script(srcdir, cfabric_path, "arch/x86/kernel/vmlinux.lds.S",
                             "arch/x86/kernel/vmlinux.lds", NULL, 0,
                             "--arch=x64", "--target=x86_64-linux") != 0)
        return 1;
    /* kallsyms passes */
    char kallsyms_o[CFPKG_PATH_MAX];
    char dummy_o[CFPKG_PATH_MAX];
    snprintf(kallsyms_o, sizeof(kallsyms_o), "%s/.tmp_kallsyms.o", srcdir);
    snprintf(dummy_o, sizeof(dummy_o), "%s/.tmp_kallsyms0.o", srcdir);
    kern_phase_end();
    kern_phase_begin("kallsyms-passes");
    if (kallsyms_generate(NULL, dummy_o) != 0) return 1;
    const char *current_kallsyms = dummy_o;
    char current_kallsyms_buf[CFPKG_PATH_MAX];
    snprintf(current_kallsyms_buf, sizeof(current_kallsyms_buf), "%s", dummy_o);
    long prev_size = -1;
    for (int pass = 1; pass <= 3; pass++) {
        char out_elf[CFPKG_PATH_MAX];
        snprintf(out_elf, sizeof(out_elf), "%s/.tmp_vmlinux%d", srcdir, pass);
        char *argv[32];
        int argc = 0;
        argv[argc++] = "ld";
        argv[argc++] = "-m";
        argv[argc++] = "elf_x86_64";
        argv[argc++] = "-z";
        argv[argc++] = "noexecstack";
        argv[argc++] = "--no-warn-rwx-segments";
        argv[argc++] = "-z";
        argv[argc++] = "max-page-size=0x200000";
        argv[argc++] = "--build-id=sha1";
        argv[argc++] = "--orphan-handling=warn";
        argv[argc++] = "--strip-debug";
        argv[argc++] = "--script=arch/x86/kernel/vmlinux.lds";
        argv[argc++] = "-o";
        argv[argc++] = out_elf;
        argv[argc++] = "--whole-archive";
        argv[argc++] = "built-in.a";
        argv[argc++] = "init/version-timestamp.o";
        argv[argc++] = "--no-whole-archive";
        argv[argc++] = current_kallsyms_buf;
        argv[argc] = NULL;
        if (run_ld_in_dir(srcdir, argv, argc, 1) != 0) {
            fprintf(stderr, "cfpkg kernel: temporary vmlinux link (pass %d) failed\n", pass);
            return 1;
        }
        if (kallsyms_generate(out_elf, kallsyms_o) != 0) return 1;
        long size = file_size_of(kallsyms_o);
        snprintf(current_kallsyms_buf, sizeof(current_kallsyms_buf), "%s", kallsyms_o);
        current_kallsyms = current_kallsyms_buf;
        (void)current_kallsyms;
        if (prev_size >= 0 && size == prev_size) break;
        prev_size = size;
        if (pass == 3) break;
    }
    kern_phase_end();
    kern_phase_begin("final-link");
    /* final link */
    {
        char *argv[32];
        int argc = 0;
        argv[argc++] = "ld";
        argv[argc++] = "-m";
        argv[argc++] = "elf_x86_64";
        argv[argc++] = "-z";
        argv[argc++] = "noexecstack";
        argv[argc++] = "--no-warn-rwx-segments";
        argv[argc++] = "-z";
        argv[argc++] = "max-page-size=0x200000";
        argv[argc++] = "--build-id=sha1";
        argv[argc++] = "--orphan-handling=warn";
        argv[argc++] = "--script=arch/x86/kernel/vmlinux.lds";
        argv[argc++] = "-o";
        argv[argc++] = "vmlinux";
        argv[argc++] = "--whole-archive";
        argv[argc++] = "built-in.a";
        argv[argc++] = "init/version-timestamp.o";
        argv[argc++] = "--no-whole-archive";
        argv[argc++] = current_kallsyms_buf;
        argv[argc] = NULL;
        if (run_ld_in_dir(srcdir, argv, argc, 1) != 0) {
            fprintf(stderr, "cfpkg kernel: final vmlinux link failed\n");
            return 1;
        }
    }
    /* System.map from the final ELF */
    {
        unsigned char *data = NULL;
        size_t length = 0;
        char elf_path[CFPKG_PATH_MAX];
        snprintf(elf_path, sizeof(elf_path), "%s/vmlinux", srcdir);
        if (read_whole(elf_path, &data, &length) != 0) return 1;
        Elf elf;
        if (elf_open(&elf, data, length) != 0 || !elf.is64) {
            free(data);
            return 1;
        }
        KSym *syms = NULL;
        size_t n_syms = 0, cap_syms = 0;
        for (unsigned s = 0; s < elf.shnum; s++) {
            uint32_t name, type, link;
            uint64_t flags, addr, offset, size;
            if (elf_shdr(&elf, s, &name, &type, &flags, &addr, &offset, &size, &link) != 0)
                continue;
            if (type != 2) continue;
            uint32_t str_name, str_type, str_link;
            uint64_t str_flags, str_addr, str_off, str_size;
            if (elf_shdr(&elf, link, &str_name, &str_type, &str_flags, &str_addr,
                         &str_off, &str_size, &str_link) != 0)
                continue;
            uint64_t count = size / 24;
            for (uint64_t i = 0; i < count; i++) {
                const unsigned char *sym = data + offset + i * 24;
                uint32_t sym_name = elf_u32(sym);
                unsigned info = sym[4];
                unsigned bind = info >> 4;
                unsigned sym_type = info & 0xf;
                unsigned shndx = elf_u16(sym + 6);
                uint64_t value = elf_u64(sym + 8);
                const char *nm = elf_string(&elf, str_off, str_size, sym_name);
                if (!nm[0] || sym_type == 3 || sym_type == 4) continue;
                char letter = kallsyms_nm_type(&elf, bind, sym_type, shndx);
                if (mksysmap_filtered(letter, nm)) continue;
                if (n_syms >= cap_syms) {
                    cap_syms = cap_syms ? cap_syms * 2 : 8192;
                    syms = (KSym *)realloc(syms, cap_syms * sizeof(*syms));
                    if (!syms) exit(1);
                }
                syms[n_syms].addr = value;
                syms[n_syms].type = letter;
                syms[n_syms].name = xstrdup(nm);
                syms[n_syms].seq = 0;
                n_syms++;
            }
        }
        qsort(syms, n_syms, sizeof(*syms), cmp_ksym_addr_name);
        Buf map = {0};
        char line[CFPKG_PATH_MAX + 128];
        for (size_t i = 0; i < n_syms; i++) {
            snprintf(line, sizeof(line), "%016llx %c %s\n",
                     (unsigned long long)syms[i].addr, syms[i].type, syms[i].name);
            buf_puts(&map, line);
            free((void *)syms[i].name);
        }
        free(syms);
        free(data);
        snprintf(path, sizeof(path), "%s/System.map", srcdir);
        if (write_whole(path, map.data, map.len) != 0) {
            free(map.data);
            return 1;
        }
        free(map.data);
    }
    (void)error;
    kern_phase_end();
    kern_phase_begin("images");
    {
        int images_rc = kernel_gen_images(srcdir);
        kern_phase_end();
        if (images_rc != 0) return 1;
    }
    return 0;
}


/* ------------------------------------------------------------------ */
/* vDSO image generation (vdso.lds, vobjs, vdso64.so, vdso2c)         */

static int vdso2c64(const char *raw_path, const char *stripped_path, const char *out_path) {
    unsigned char *raw = NULL, *stripped = NULL;
    size_t raw_len = 0, stripped_len = 0;
    if (read_whole(raw_path, &raw, &raw_len) != 0) return -1;
    if (read_whole(stripped_path, &stripped, &stripped_len) != 0) {
        free(raw);
        return -1;
    }
    Elf elf;
    int rc = -1;
    const char *required[] = {
        "vvar_start", "vvar_page", "pvclock_page", "hvclock_page", "timens_page",
        "VDSO32_NOTE_MASK", "__kernel_vsyscall", "__kernel_sigreturn",
        "__kernel_rt_sigreturn", "int80_landing_pad", "vdso32_rt_sigreturn_landing_pad",
        "vdso32_sigreturn_landing_pad",
    };
    enum { NSYMS = 12, SYM_VVAR_START = 0, SYM_VVAR_PAGE = 1, SYM_PVCLOCK = 2, SYM_HVCLOCK = 3, SYM_TIMENS = 4 };
    int64_t syms[NSYMS];
    memset(syms, 0, sizeof(syms));
    uint64_t load_size = 0;
    int found_load = 0;
    uint64_t dyn_off = 0, dyn_size = 0;
    int have_dyn = 0;
    if (elf_open(&elf, raw, raw_len) != 0 || !elf.is64) {
        fprintf(stderr, "cfpkg kernel: vdso2c: '%s' is not ELF64\n", raw_path);
        goto done;
    }
    {
        uint32_t etype = elf_u16(raw + 16);
        if (etype != 3) { /* ET_DYN */
            fprintf(stderr, "cfpkg kernel: vdso2c: input is not a shared object\n");
            goto done;
        }
    }
    for (unsigned i = 0; i < elf.phnum; i++) {
        uint32_t type;
        uint64_t offset, paddr, filesz, memsz;
        uint64_t vaddr = 0;
        if (elf_phdr(&elf, i, &type, &offset, &paddr, &filesz, &memsz) != 0) continue;
        /* elf64 phdr: vaddr at +16 */
        {
            const unsigned char *ph = raw + elf.phoff + (uint64_t)i * elf.phentsize;
            vaddr = elf_u64(ph + 16);
        }
        if (type == 1) {
            if (found_load) {
                fprintf(stderr, "cfpkg kernel: vdso2c: multiple PT_LOAD\n");
                goto done;
            }
            if (offset != 0 || vaddr != 0) {
                fprintf(stderr, "cfpkg kernel: vdso2c: PT_LOAD in wrong place\n");
                goto done;
            }
            if (memsz != filesz) {
                fprintf(stderr, "cfpkg kernel: vdso2c: memsz != filesz\n");
                goto done;
            }
            load_size = memsz;
            found_load = 1;
        } else if (type == 2) {
            dyn_off = offset;
            dyn_size = memsz;
            have_dyn = 1;
        }
    }
    if (!found_load) {
        fprintf(stderr, "cfpkg kernel: vdso2c: no PT_LOAD\n");
        goto done;
    }
    if (stripped_len < load_size) {
        fprintf(stderr, "cfpkg kernel: vdso2c: stripped input too short\n");
        goto done;
    }
    if (!have_dyn) {
        fprintf(stderr, "cfpkg kernel: vdso2c: no PT_DYNAMIC\n");
        goto done;
    }
    for (uint64_t off = dyn_off; off + 16 <= dyn_off + dyn_size; off += 16) {
        int64_t tag = (int64_t)elf_u64(raw + off);
        if (tag == 0) break;
        if (tag == 17 || tag == 18 || tag == 7 || tag == 19 || tag == 22) {
            fprintf(stderr, "cfpkg kernel: vdso2c: dynamic relocations not supported\n");
            goto done;
        }
    }
    uint64_t alt_off = 0, alt_size = 0, extable_off = 0, extable_size = 0;
    int have_alt = 0, have_extable = 0;
    int have_symtab = 0;
    uint64_t symtab_off = 0, symtab_size = 0, symtab_link = 0;
    {
        uint32_t nm_, tp_, lk_;
        uint64_t fl_, ad_, of_, sz_;
        uint64_t str_off = 0, str_size = 0;
        if (elf_shdr(&elf, elf.shstrndx, &nm_, &tp_, &fl_, &ad_, &str_off, &sz_, &lk_) == 0)
            str_size = sz_;
        (void)nm_;
        (void)tp_;
        (void)fl_;
        (void)ad_;
        (void)of_;
        (void)lk_;
        for (unsigned i = 0; i < elf.shnum; i++) {
            uint32_t nm2, tp2, lk2;
            uint64_t fl2, ad2, of2, sz2;
            if (elf_shdr(&elf, i, &nm2, &tp2, &fl2, &ad2, &of2, &sz2, &lk2) != 0) continue;
            const char *secname = elf_string(&elf, str_off, str_size, nm2);
            if (tp2 == 2) {
                symtab_off = of2;
                symtab_size = sz2;
                symtab_link = lk2;
                have_symtab = 1;
            }
            if (!strcmp(secname, ".altinstructions")) {
                alt_off = of2;
                alt_size = sz2;
                have_alt = 1;
            }
            if (!strcmp(secname, "__ex_table")) {
                extable_off = of2;
                extable_size = sz2;
                have_extable = 1;
            }
        }
        if (!have_symtab) {
            fprintf(stderr, "cfpkg kernel: vdso2c: no symbol table\n");
            goto done;
        }
        uint32_t sn, st, sl;
        uint64_t sf, sa, so, ss;
        if (elf_shdr(&elf, (unsigned)symtab_link, &sn, &st, &sf, &sa, &so, &ss, &sl) != 0)
            goto done;
        uint64_t count = symtab_size / 24;
        for (uint64_t i = 0; i < count; i++) {
            const unsigned char *sym = raw + symtab_off + i * 24;
            uint32_t sym_name = elf_u32(sym);
            const char *name = elf_string(&elf, so, ss, sym_name);
            for (int k = 0; k < NSYMS; k++) {
                if (!strcmp(name, required[k])) {
                    if (syms[k]) {
                        fprintf(stderr, "cfpkg kernel: vdso2c: duplicate symbol %s\n", name);
                        goto done;
                    }
                    syms[k] = (int64_t)elf_u64(sym + 8);
                }
            }
        }
        (void)str_off;
        (void)str_size;
    }
    {
        static const int special_pages[] = {SYM_VVAR_PAGE, SYM_PVCLOCK, SYM_HVCLOCK, SYM_TIMENS};
        for (size_t i = 0; i < sizeof(special_pages) / sizeof(special_pages[0]); i++) {
            int64_t symval = syms[special_pages[i]];
            if (!symval) continue;
            if (symval % 4096) {
                fprintf(stderr, "cfpkg kernel: vdso2c: %s not page aligned\n", required[special_pages[i]]);
                goto done;
            }
            if (symval + 4096 < syms[SYM_VVAR_START]) {
                fprintf(stderr, "cfpkg kernel: vdso2c: %s underruns vvar_start\n", required[special_pages[i]]);
                goto done;
            }
            if (symval + 4096 > 0) {
                fprintf(stderr, "cfpkg kernel: vdso2c: %s on wrong side of vdso text\n", required[special_pages[i]]);
                goto done;
            }
        }
        if (syms[SYM_VVAR_START] % 4096) {
            fprintf(stderr, "cfpkg kernel: vdso2c: vvar_start not page aligned\n");
            goto done;
        }
    }
    {
        /* image name from output basename, '-' -> '_' */
        const char *base = strrchr(out_path, '/');
        base = base ? base + 1 : out_path;
        char image_name[256];
        size_t w = 0;
        for (const char *p = base; *p && *p != '.' && w < sizeof(image_name) - 1; p++)
            image_name[w++] = *p == '-' ? '_' : *p;
        image_name[w] = '\0';
        uint64_t mapping_size = (stripped_len + 4095) / 4096 * 4096;
        Buf out = {0};
        char line[512];
        buf_puts(&out, "/* AUTOMATICALLY GENERATED -- DO NOT EDIT */\n\n");
        buf_puts(&out, "#include <linux/linkage.h>\n");
        buf_puts(&out, "#include <linux/init.h>\n");
        buf_puts(&out, "#include <asm/page_types.h>\n");
        buf_puts(&out, "#include <asm/vdso.h>\n\n");
        snprintf(line, sizeof(line),
                 "static unsigned char raw_data[%llu] __ro_after_init __aligned(PAGE_SIZE) = {",
                 (unsigned long long)mapping_size);
        buf_puts(&out, line);
        for (size_t i = 0; i < stripped_len; i++) {
            if ((i % 10) == 0) buf_puts(&out, "\n\t");
            snprintf(line, sizeof(line), "0x%02X, ", stripped[i]);
            buf_puts(&out, line);
        }
        buf_puts(&out, "\n};\n\n");
        if (have_extable) {
            snprintf(line, sizeof(line), "static const unsigned char extable[%llu] = {",
                     (unsigned long long)extable_size);
            buf_puts(&out, line);
            for (uint64_t i = 0; i < extable_size; i++) {
                if ((i % 10) == 0) buf_puts(&out, "\n\t");
                snprintf(line, sizeof(line), "0x%02X, ", raw[extable_off + i]);
                buf_puts(&out, line);
            }
            buf_puts(&out, "\n};\n\n");
        }
        snprintf(line, sizeof(line), "const struct vdso_image %s = {\n", image_name);
        buf_puts(&out, line);
        buf_puts(&out, "\t.data = raw_data,\n");
        snprintf(line, sizeof(line), "\t.size = %llu,\n", (unsigned long long)mapping_size);
        buf_puts(&out, line);
        if (have_alt) {
            snprintf(line, sizeof(line), "\t.alt = %llu,\n", (unsigned long long)alt_off);
            buf_puts(&out, line);
            snprintf(line, sizeof(line), "\t.alt_len = %llu,\n", (unsigned long long)alt_size);
            buf_puts(&out, line);
        }
        if (have_extable) {
            snprintf(line, sizeof(line), "\t.extable_base = %llu,\n", (unsigned long long)extable_off);
            buf_puts(&out, line);
            snprintf(line, sizeof(line), "\t.extable_len = %llu,\n", (unsigned long long)extable_size);
            buf_puts(&out, line);
            buf_puts(&out, "\t.extable = extable,\n");
        }
        for (int i = 0; i < NSYMS; i++) {
            if (syms[i])
                snprintf(line, sizeof(line), "\t.sym_%s = %lld,\n", required[i], (long long)syms[i]);
            else
                continue;
            buf_puts(&out, line);
        }
        buf_puts(&out, "};\n\n");
        snprintf(line, sizeof(line), "static __init int init_%s(void) {\n", image_name);
        buf_puts(&out, line);
        snprintf(line, sizeof(line), "\treturn init_vdso_image(&%s);\n", image_name);
        buf_puts(&out, line);
        buf_puts(&out, "};\n");
        snprintf(line, sizeof(line), "subsys_initcall(init_%s);\n", image_name);
        buf_puts(&out, line);
        rc = write_whole(out_path, out.data, out.len);
        free(out.data);
    }
done:
    free(raw);
    free(stripped);
    return rc;
}

static int kernel_gen_vdso_image(const char *srcdir, const char *cfabric_path) {
    static const char dir[] = "arch/x86/entry/vdso";
    char pathbuf[CFPKG_PATH_MAX];
    /* vdso.lds from vdso.lds.S */
    if (kernel_gen_ld_script(srcdir, cfabric_path, "arch/x86/entry/vdso/vdso.lds.S",
                             "arch/x86/entry/vdso/vdso.lds", NULL, 0,
                             "--arch=x64", "--target=x86_64-linux") != 0)
        return -1;
    /* vDSO objects with CFL flags */
    static const char *const vobjs_c[] = {
        "vclock_gettime", "vgetcpu", "vgetrandom",
    };
    static const char *const vobjs_s[] = {
        "vdso-note", "vgetrandom-chacha",
    };
    static const char *const cfl[] = {
        "-mcmodel=small", "-fPIC", "-O2", "-fasynchronous-unwind-tables",
        "-m64", "-fno-stack-protector", "-fno-omit-frame-pointer",
        "-foptimize-sibling-calls", "-DDISABLE_BRANCH_PROFILING", "-DBUILD_VDSO",
    };
    for (size_t v = 0; v < sizeof(vobjs_c) / sizeof(vobjs_c[0]); v++) {
        char src[CFPKG_PATH_MAX], obj[CFPKG_PATH_MAX];
        char define[CFPKG_PATH_MAX];
        snprintf(src, sizeof(src), "%s/%s.c", dir, vobjs_c[v]);
        snprintf(obj, sizeof(obj), "%s/%s.o", dir, vobjs_c[v]);
        char *argv[96];
        int argc = 0;
        argv[argc++] = (char *)cfabric_path;
        argv[argc++] = "--arch=x64";
        argv[argc++] = "--target=x86_64-linux";
        argv[argc++] = "--grow-buffers";
        argv[argc++] = "-D__GNUC__=14";
        argv[argc++] = "-D__GNUC_MINOR__=2";
        argv[argc++] = "-D__GNUC_PATCHLEVEL__=0";
        for (size_t i = 0; i < X86_BASE_FLAGS_COUNT; i++)
            argv[argc++] = (char *)g_x86_base_flags[i];
        argv[argc++] = "-O2";
        for (size_t i = 0; i < sizeof(cfl) / sizeof(cfl[0]); i++)
            argv[argc++] = (char *)cfl[i];
        char *san = sanitize_stem(vobjs_c[v]);
        snprintf(define, sizeof(define), "-DKBUILD_MODFILE=\"%s/%s\"", dir, vobjs_c[v]);
        argv[argc++] = define;
        /* define buffer reused: copy each into argv-owned storage via TU-like dup */
        argv[argc - 1] = xstrdup(define);
        snprintf(define, sizeof(define), "-DKBUILD_BASENAME=\"%s\"", san);
        argv[argc++] = xstrdup(define);
        snprintf(define, sizeof(define), "-DKBUILD_MODNAME=\"%s\"", san);
        argv[argc++] = xstrdup(define);
        snprintf(define, sizeof(define), "-D__KBUILD_MODNAME=kmod_%s", san);
        argv[argc++] = xstrdup(define);
        free(san);
        argv[argc++] = "-c";
        argv[argc++] = src;
        argv[argc++] = "-o";
        argv[argc++] = obj;
        argv[argc] = NULL;
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: compiling %s failed\n", src);
            return -1;
        }
    }
    /* assembler vDSO objects: preprocess with cfabric -E, then assemble
     * the resulting .s with cfabric's standalone x86 assembler */
    for (size_t v = 0; v < sizeof(vobjs_s) / sizeof(vobjs_s[0]); v++) {
        char src[CFPKG_PATH_MAX], obj[CFPKG_PATH_MAX], tmps[CFPKG_PATH_MAX];
        char define[CFPKG_PATH_MAX];
        snprintf(src, sizeof(src), "%s/%s.S", dir, vobjs_s[v]);
        snprintf(obj, sizeof(obj), "%s/%s.o", dir, vobjs_s[v]);
        snprintf(tmps, sizeof(tmps), "%s/.cfpkg-%s.s", dir, vobjs_s[v]);
        char *argv[64];
        int argc = 0;
        argv[argc++] = (char *)cfabric_path;
        argv[argc++] = "--arch=x64";
        argv[argc++] = "--target=x86_64-linux";
        argv[argc++] = "--grow-buffers";
        argv[argc++] = "-E";
        argv[argc++] = "-P";
        argv[argc++] = "-D__GNUC__=14";
        argv[argc++] = "-D__GNUC_MINOR__=2";
        argv[argc++] = "-D__GNUC_PATCHLEVEL__=0";
        for (size_t i = 0; i < X86_ASM_BASE_FLAGS_COUNT; i++)
            argv[argc++] = (char *)g_x86_asm_base_flags[i];
        argv[argc++] = "-DBUILD_VDSO";
        char *san = sanitize_stem(vobjs_s[v]);
        snprintf(define, sizeof(define), "-DKBUILD_MODFILE=\"%s/%s\"", dir, vobjs_s[v]);
        argv[argc++] = xstrdup(define);
        snprintf(define, sizeof(define), "-DKBUILD_MODNAME=\"%s\"", san);
        argv[argc++] = xstrdup(define);
        snprintf(define, sizeof(define), "-D__KBUILD_MODNAME=kmod_%s", san);
        argv[argc++] = xstrdup(define);
        free(san);
        argv[argc++] = src;
        argv[argc] = NULL;
        if (run_in_dir_capture(argv, srcdir, tmps) != 0) {
            fprintf(stderr, "cfpkg kernel: preprocessing %s failed\n", src);
            return -1;
        }
        argc = 0;
        argv[argc++] = (char *)cfabric_path;
        argv[argc++] = "--arch=x64";
        argv[argc++] = "--target=x86_64-linux";
        argv[argc++] = "--grow-buffers";
        argv[argc++] = "-c";
        argv[argc++] = tmps;
        argv[argc++] = "-o";
        argv[argc++] = obj;
        argv[argc] = NULL;
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: assembling %s failed\n", src);
            return -1;
        }
        remove(tmps);
    }
    /* link vdso64.so.dbg */
    {
        char *argv[32];
        int argc = 0;
        argv[argc++] = "ld";
        argv[argc++] = "-o";
        argv[argc++] = "arch/x86/entry/vdso/vdso64.so.dbg";
        argv[argc++] = "-shared";
        argv[argc++] = "--hash-style=both";
        argv[argc++] = "--build-id=sha1";
        argv[argc++] = "--eh-frame-hdr";
        argv[argc++] = "-Bsymbolic";
        argv[argc++] = "-z";
        argv[argc++] = "noexecstack";
        argv[argc++] = "-m";
        argv[argc++] = "elf_x86_64";
        argv[argc++] = "-soname";
        argv[argc++] = "linux-vdso.so.1";
        argv[argc++] = "--no-undefined";
        argv[argc++] = "-z";
        argv[argc++] = "max-page-size=4096";
        argv[argc++] = "-T";
        argv[argc++] = "arch/x86/entry/vdso/vdso.lds";
        argv[argc++] = "arch/x86/entry/vdso/vdso-note.o";
        argv[argc++] = "arch/x86/entry/vdso/vclock_gettime.o";
        argv[argc++] = "arch/x86/entry/vdso/vgetcpu.o";
        argv[argc++] = "arch/x86/entry/vdso/vgetrandom.o";
        argv[argc++] = "arch/x86/entry/vdso/vgetrandom-chacha.o";
        argv[argc] = NULL;
        if (run_ld_in_dir(srcdir, argv, argc, 1) != 0) {
            fprintf(stderr, "cfpkg kernel: linking vdso64.so.dbg failed\n");
            return -1;
        }
    }
    /* strip to vdso64.so (internal objcopy-strip: ELF strip + section removal) */
    {
        static const char *const vdso_remove[] = {"__ex_table"};
        char strip_in[CFPKG_PATH_MAX], strip_out[CFPKG_PATH_MAX];
        snprintf(strip_in, sizeof(strip_in), "%s/arch/x86/entry/vdso/vdso64.so.dbg", srcdir);
        snprintf(strip_out, sizeof(strip_out), "%s/arch/x86/entry/vdso/vdso64.so", srcdir);
        if (elf_strip_file(strip_in, strip_out, 1, vdso_remove, 1) != 0) {
            fprintf(stderr, "cfpkg kernel: stripping vdso64.so failed\n");
            return -1;
        }
    }
    snprintf(pathbuf, sizeof(pathbuf), "%s/%s/vdso64.so.dbg", srcdir, dir);
    {
        char stripped[CFPKG_PATH_MAX];
        char out_c[CFPKG_PATH_MAX];
        snprintf(stripped, sizeof(stripped), "%s/%s/vdso64.so", srcdir, dir);
        snprintf(out_c, sizeof(out_c), "%s/%s/vdso-image-64.c", srcdir, dir);
        if (vdso2c64(pathbuf, stripped, out_c) != 0) {
            fprintf(stderr, "cfpkg kernel: vdso2c failed\n");
            return -1;
        }
    }
    return 0;
}


/* ------------------------------------------------------------------ */
/* realmode image generation (rm objects, pasyms, realmode.bin/relocs) */

static int run_in_dir_capture(char *const argv[], const char *dir, const char *out_path) {
#ifdef _WIN32
    {
        char saved_cwd[CFPKG_PATH_MAX];
        int have_saved = 0;
        if (dir) {
            have_saved = _getcwd(saved_cwd, (int)sizeof(saved_cwd)) != NULL;
            if (_chdir(dir) != 0) return 127;
        }
        int fd = _open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            if (have_saved) _chdir(saved_cwd);
            return 127;
        }
        int saved_out = _dup(STDOUT_FILENO);
        int rc = 127;
        if (saved_out >= 0 && _dup2(fd, STDOUT_FILENO) >= 0) {
            intptr_t child = _spawnvp(P_WAIT, argv[0], argv);
            rc = child < 0 ? 127 : (int)child;
            _dup2(saved_out, STDOUT_FILENO);
        }
        if (saved_out >= 0) _close(saved_out);
        _close(fd);
        if (have_saved) _chdir(saved_cwd);
        return rc;
    }
#else
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (dir && chdir(dir) != 0) _exit(127);
        int fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) _exit(127);
        if (dup2(fd, STDOUT_FILENO) < 0) _exit(127);
        close(fd);
        execvp(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
#endif
}

static int gen_pasyms_h(const char *srcdir, char **obj_paths, int n_objs, const char *out_rel) {
    char **lines = NULL;
    size_t n_lines = 0, cap_lines = 0;
    for (int oi = 0; oi < n_objs; oi++) {
        char full[CFPKG_PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", srcdir, obj_paths[oi]);
        unsigned char *data = NULL;
        size_t length = 0;
        if (read_whole(full, &data, &length) != 0) return -1;
        Elf elf;
        if (elf_open(&elf, data, length) != 0) {
            free(data);
            return -1;
        }
        int is64 = elf.is64;
        for (unsigned s = 0; s < elf.shnum; s++) {
            uint32_t name, type, link;
            uint64_t flags, addr, offset, size;
            if (elf_shdr(&elf, s, &name, &type, &flags, &addr, &offset, &size, &link) != 0)
                continue;
            if (type != 2) continue;
            uint32_t str_name, str_type, str_link;
            uint64_t str_flags, str_addr, str_off, str_size;
            if (elf_shdr(&elf, link, &str_name, &str_type, &str_flags, &str_addr,
                         &str_off, &str_size, &str_link) != 0)
                continue;
            size_t stride = is64 ? 24 : 16;
            uint64_t count = size / stride;
            for (uint64_t i = 0; i < count; i++) {
                const unsigned char *sym = data + offset + i * stride;
                uint32_t sym_name = elf_u32(sym);
                unsigned info = is64 ? sym[4] : sym[12];
                unsigned bind = info >> 4;
                unsigned sym_type = info & 0xf;
                unsigned shndx = is64 ? elf_u16(sym + 6) : elf_u16(sym + 14);
                const char *nm = elf_string(&elf, str_off, str_size, sym_name);
                if (!nm[0] || shndx == 0 || sym_type == 3 || sym_type == 4) continue;
                char letter = kallsyms_nm_type(&elf, bind, sym_type, shndx);
                if (!strchr("ABCDGRSTVW", letter)) continue;
                if (n_lines >= cap_lines) {
                    cap_lines = cap_lines ? cap_lines * 2 : 256;
                    lines = (char **)realloc(lines, cap_lines * sizeof(char *));
                    if (!lines) exit(1);
                }
                char buf[CFPKG_PATH_MAX];
                snprintf(buf, sizeof(buf), "pa_%s = %s;", nm, nm);
                lines[n_lines++] = xstrdup(buf);
            }
        }
        free(data);
    }
    qsort(lines, n_lines, sizeof(char *), cmp_strptr);
    Buf out = {0};
    for (size_t i = 0; i < n_lines; i++) {
        if (i && !strcmp(lines[i], lines[i - 1])) continue;
        buf_puts(&out, lines[i]);
        buf_puts(&out, "\n");
    }
    for (size_t i = 0; i < n_lines; i++) free(lines[i]);
    free(lines);
    int rc = write_generated(g_srcdir, out_rel, out.data, out.len);
    free(out.data);
    return rc;
}

static int kernel_gen_realmode_image(const char *srcdir) {
    static const char dir[] = "arch/x86/realmode/rm";
    static const char *const rm_objs[] = {"header", "trampoline_64", "stack", "reboot"};
    static const char *const rmflags[] = {
        "-nostdinc", "-I./arch/x86/include", "-I./arch/x86/include/generated",
        "-I./include", "-I./arch/x86/include/uapi",
        "-I./arch/x86/include/generated/uapi", "-I./include/uapi",
        "-I./include/generated/uapi",
        "-include", "./include/linux/compiler-version.h",
        "-include", "./include/linux/kconfig.h",
        "-D__KERNEL__", "-std=gnu11", "-m16", "-g", "-Os",
        "-DDISABLE_BRANCH_PROFILING", "-D__DISABLE_EXPORTS",
        "-march=i386", "-mregparm=3", "-fno-strict-aliasing",
        "-fomit-frame-pointer", "-fno-pic", "-mno-mmx", "-mno-sse",
        "-fcf-protection=none", "-ffreestanding", "-fno-stack-protector",
        "-mpreferred-stack-boundary=2",
        "-D_SETUP", "-D_WAKEUP", "-I./arch/x86/boot", "-D__ASSEMBLY__",
    };
    char obj_paths[16][CFPKG_PATH_MAX];
    int n_obj_paths = 0;
    char *cfabric_path = kernel_find_cfabric_path();
    if (!cfabric_path) {
        fprintf(stderr, "cfpkg kernel: cannot locate cfabric for realmode assembly\n");
        return -1;
    }
    for (size_t v = 0; v < sizeof(rm_objs) / sizeof(rm_objs[0]); v++) {
        char src[CFPKG_PATH_MAX], obj[CFPKG_PATH_MAX], tmps[CFPKG_PATH_MAX];
        char define[CFPKG_PATH_MAX];
        snprintf(src, sizeof(src), "%s/%s.S", dir, rm_objs[v]);
        snprintf(obj, sizeof(obj), "%s/%s.o", dir, rm_objs[v]);
        snprintf(tmps, sizeof(tmps), "%s/.cfpkg-%s.s", dir, rm_objs[v]);
        snprintf(obj_paths[n_obj_paths], CFPKG_PATH_MAX, "%s", obj);
        n_obj_paths++;
        char *argv[80];
        int argc = 0;
        argv[argc++] = cfabric_path;
        argv[argc++] = "--arch=i386";
        argv[argc++] = "--target=i386-linux";
        argv[argc++] = "--grow-buffers";
        argv[argc++] = "-E";
        argv[argc++] = "-P";
        argv[argc++] = "-D__GNUC__=14";
        argv[argc++] = "-D__GNUC_MINOR__=2";
        argv[argc++] = "-D__GNUC_PATCHLEVEL__=0";
        for (size_t i = 0; i < sizeof(rmflags) / sizeof(rmflags[0]); i++)
            argv[argc++] = (char *)rmflags[i];
        char *san = sanitize_stem(rm_objs[v]);
        snprintf(define, sizeof(define), "-DKBUILD_MODFILE=\"%s/%s\"", dir, rm_objs[v]);
        argv[argc++] = xstrdup(define);
        snprintf(define, sizeof(define), "-DKBUILD_MODNAME=\"%s\"", san);
        argv[argc++] = xstrdup(define);
        snprintf(define, sizeof(define), "-D__KBUILD_MODNAME=kmod_%s", san);
        argv[argc++] = xstrdup(define);
        free(san);
        argv[argc++] = src;
        argv[argc] = NULL;
        if (run_in_dir_capture(argv, srcdir, tmps) != 0) {
            fprintf(stderr, "cfpkg kernel: preprocessing %s failed\n", src);
            free(cfabric_path);
            return -1;
        }
        argc = 0;
        argv[argc++] = cfabric_path;
        argv[argc++] = "--arch=i386";
        argv[argc++] = "--target=i386-linux";
        argv[argc++] = "--grow-buffers";
        argv[argc++] = "-c";
        argv[argc++] = tmps;
        argv[argc++] = "-o";
        argv[argc++] = obj;
        argv[argc] = NULL;
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: assembling %s failed\n", src);
            free(cfabric_path);
            return -1;
        }
        remove(tmps);
    }
    free(cfabric_path);
    if (mv_find("CONFIG_ACPI_SLEEP")) {
        fprintf(stderr, "cfpkg kernel: CONFIG_ACPI_SLEEP realmode wakeup objects are not implemented yet\n");
        return -1;
    }
    /* pasyms.h */
    {
        char **paths = (char **)malloc((size_t)n_obj_paths * sizeof(char *));
        if (!paths) exit(1);
        for (int i = 0; i < n_obj_paths; i++) paths[i] = obj_paths[i];
        int rc = gen_pasyms_h(srcdir, paths, n_obj_paths, "arch/x86/realmode/rm/pasyms.h");
        free(paths);
        if (rc != 0) return -1;
    }
    /* realmode.lds */
    {
        static const char *const rm_extra[] = {"-I./arch/x86/realmode/rm"};
        if (kernel_gen_ld_script(srcdir, NULL, "arch/x86/realmode/rm/realmode.lds.S",
                                 "arch/x86/realmode/rm/realmode.lds", rm_extra, 1,
                                 "--arch=i386", "--target=i386-linux") != 0)
            return -1;
    }
    /* ld realmode.elf */
    {
        char *argv[32];
        int argc = 0;
        argv[argc++] = "ld";
        argv[argc++] = "-m";
        argv[argc++] = "elf_i386";
        argv[argc++] = "--emit-relocs";
        argv[argc++] = "-T";
        argv[argc++] = "arch/x86/realmode/rm/realmode.lds";
        for (int i = 0; i < n_obj_paths; i++) argv[argc++] = obj_paths[i];
        argv[argc++] = "-o";
        argv[argc++] = "arch/x86/realmode/rm/realmode.elf";
        argv[argc] = NULL;
        if (run_ld_in_dir(srcdir, argv, argc, 1) != 0) {
            fprintf(stderr, "cfpkg kernel: linking realmode.elf failed\n");
            return -1;
        }
    }
    /* objcopy -O binary via internal tool logic */
    {
        char *oargv[4];
        char in_path[CFPKG_PATH_MAX];
        char out_path[CFPKG_PATH_MAX];
        oargv[0] = "objcopy-binary";
        snprintf(in_path, sizeof(in_path), "%s/%s/realmode.elf", srcdir, dir);
        snprintf(out_path, sizeof(out_path), "%s/%s/realmode.bin", srcdir, dir);
        /* kernel_tool_objcopy_binary expects argv[first]=in, argv[first+1]=out;
         * build a synthetic argv with those slots at 4..5. */
        char *synthetic[8];
        synthetic[0] = oargv[0];
        synthetic[1] = oargv[0];
        synthetic[2] = oargv[0];
        synthetic[3] = oargv[0];
        synthetic[4] = in_path;
        synthetic[5] = out_path;
        synthetic[6] = NULL;
        if (kernel_tool_objcopy_binary(6, synthetic, 4) != 0) {
            fprintf(stderr, "cfpkg kernel: objcopy realmode.bin failed\n");
            return -1;
        }
    }
    /* relocs table for the realmode image (internal reimplementation) */
    {
        Buf relocs_out = {0};
        char relocs_in[CFPKG_PATH_MAX], relocs_out_path[CFPKG_PATH_MAX];
        snprintf(relocs_in, sizeof(relocs_in), "%s/arch/x86/realmode/rm/realmode.elf", srcdir);
        snprintf(relocs_out_path, sizeof(relocs_out_path),
                 "%s/arch/x86/realmode/rm/realmode.relocs", srcdir);
        if (elf_relocs_generate(relocs_in, 1, &relocs_out) != 0 ||
            write_whole(relocs_out_path, relocs_out.data, relocs_out.len) != 0) {
            fprintf(stderr, "cfpkg kernel: relocs --realmode failed\n");
            free(relocs_out.data);
            return -1;
        }
        free(relocs_out.data);
    }
    return 0;
}


/* ------------------------------------------------------------------ */
/* bzImage assembly: compressed kernel + setup + build tool logic      */

static int gen_zoffset(const char *elf_path, const char *out_rel, uint64_t *edata_out) {
    unsigned char *data = NULL;
    size_t length = 0;
    if (read_whole(elf_path, &data, &length) != 0) return -1;
    Elf elf;
    if (elf_open(&elf, data, length) != 0 || !elf.is64) {
        free(data);
        return -1;
    }
    KSym *syms = NULL;
    size_t n_syms = 0, cap_syms = 0;
    for (unsigned s = 0; s < elf.shnum; s++) {
        uint32_t name, type, link;
        uint64_t flags, addr, offset, size;
        if (elf_shdr(&elf, s, &name, &type, &flags, &addr, &offset, &size, &link) != 0)
            continue;
        if (type != 2) continue;
        uint32_t str_name, str_type, str_link;
        uint64_t str_flags, str_addr, str_off, str_size;
        if (elf_shdr(&elf, link, &str_name, &str_type, &str_flags, &str_addr,
                     &str_off, &str_size, &str_link) != 0)
            continue;
        uint64_t count = size / 24;
        for (uint64_t i = 0; i < count; i++) {
            const unsigned char *sym = data + offset + i * 24;
            uint32_t sym_name = elf_u32(sym);
            unsigned shndx = elf_u16(sym + 6);
            uint64_t value = elf_u64(sym + 8);
            const char *nm = elf_string(&elf, str_off, str_size, sym_name);
            if (!nm[0] || shndx == 0) continue;
            int match =
                !strcmp(nm, "startup_32") || !strcmp(nm, "input_data") ||
                !strcmp(nm, "kernel_info") || !strcmp(nm, "_end") ||
                !strcmp(nm, "_ehead") || !strcmp(nm, "_text") ||
                !strcmp(nm, "_data") || !strcmp(nm, "_edata") ||
                !strncmp(nm, "z_", 2) ||
                (strlen(nm) == 17 && !strncmp(nm, "efi", 3) && !strcmp(nm + 5, "_stub_entry")) ||
                !strcmp(nm, "efi_pe_entry") || !strcmp(nm, "efi32_pe_entry");
            if (!match) continue;
            if (n_syms >= cap_syms) {
                cap_syms = cap_syms ? cap_syms * 2 : 256;
                syms = (KSym *)realloc(syms, cap_syms * sizeof(*syms));
                if (!syms) exit(1);
            }
            syms[n_syms].addr = value;
            syms[n_syms].type = 'T';
            syms[n_syms].name = xstrdup(nm);
            syms[n_syms].seq = 0;
            if (!strcmp(nm, "_edata")) *edata_out = value;
            n_syms++;
        }
    }
    free(data);
    qsort(syms, n_syms, sizeof(*syms), cmp_ksym_addr_name);
    Buf out = {0};
    char line[512];
    for (size_t i = 0; i < n_syms; i++) {
        snprintf(line, sizeof(line), "#define ZO_%s 0x%016llx\n", syms[i].name,
                 (unsigned long long)syms[i].addr);
        buf_puts(&out, line);
        free((void *)syms[i].name);
    }
    free(syms);
    int rc = write_generated(g_srcdir, out_rel, out.data, out.len);
    free(out.data);
    return rc;
}

static int build_bzimage(const char *setup_path, const char *kernel_path,
                         uint64_t edata, const char *out_path) {
    unsigned char *setup = NULL, *kernel = NULL;
    size_t setup_len = 0, kernel_len = 0;
    if (read_whole(setup_path, &setup, &setup_len) != 0) return -1;
    if (read_whole(kernel_path, &kernel, &kernel_len) != 0) {
        free(setup);
        return -1;
    }
    if (setup_len < 1024 || elf_u16(setup + 510) != 0xaa55) {
        fprintf(stderr, "cfpkg kernel: setup.bin lacks boot flag\n");
        free(setup);
        free(kernel);
        return -1;
    }
    if (edata != kernel_len) {
        fprintf(stderr, "cfpkg kernel: compressed kernel size mismatch (%llu != %zu)\n",
                (unsigned long long)edata, kernel_len);
        free(setup);
        free(kernel);
        return -1;
    }
    size_t setup_sectors = (setup_len + 4095) / 4096 * 8;
    if (setup_sectors < 5) setup_sectors = 5;
    size_t padded = setup_sectors * 512;
    static uint32_t table[256];
    static int table_ready = 0;
    if (!table_ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        table_ready = 1;
    }
    uint32_t crc = 0xffffffffu;
    Buf out = {0};
    buf_put(&out, setup, setup_len);
    {
        static const unsigned char zeros[64] = {0};
        size_t remain = padded - setup_len;
        while (remain) {
            size_t chunk = remain < sizeof(zeros) ? remain : sizeof(zeros);
            buf_put(&out, zeros, chunk);
            remain -= chunk;
        }
    }
    size_t payload = kernel_len - 4;
    buf_put(&out, kernel, payload);
    for (size_t i = 0; i < padded; i++) {
        unsigned char byte = i < setup_len ? setup[i] : 0;
        crc = table[(crc ^ byte) & 0xff] ^ (crc >> 8);
    }
    for (size_t i = 0; i < payload; i++) {
        unsigned char byte = kernel[i];
        crc = table[(crc ^ byte) & 0xff] ^ (crc >> 8);
    }
    buf_put_u32le(&out, crc);
    int rc = write_whole(out_path, out.data, out.len);
    free(out.data);
    free(setup);
    free(kernel);
    return rc;
}

static int run_tool_objcopy_binary(const char *srcdir, const char *in_rel, const char *out_rel) {
    (void)srcdir;
    char *synthetic[8];
    char in_path[CFPKG_PATH_MAX];
    char out_path[CFPKG_PATH_MAX];
    snprintf(in_path, sizeof(in_path), "%s/%s", g_srcdir, in_rel);
    snprintf(out_path, sizeof(out_path), "%s/%s", g_srcdir, out_rel);
    synthetic[0] = synthetic[1] = synthetic[2] = synthetic[3] = "objcopy-binary";
    synthetic[4] = in_path;
    synthetic[5] = out_path;
    synthetic[6] = NULL;
    return kernel_tool_objcopy_binary(6, synthetic, 4);
}


static int g_kern_timing;
static struct timespec g_kern_phase_start;
static const char *g_kern_phase_name;

#ifdef _WIN32
/* Diagnostic phase timing only: clock()-based monotonic substitute. */
static void kern_clock_mono(struct timespec *ts) {
    long long ms = (long long)clock() * 1000LL / (long long)CLOCKS_PER_SEC;
    ts->tv_sec = (time_t)(ms / 1000);
    ts->tv_nsec = (long)((ms % 1000) * 1000000LL);
}
#define clock_gettime(clk, ts) kern_clock_mono(ts)
#define CLOCK_MONOTONIC 1
#endif

static void kern_phase_begin(const char *name) {
    if (!g_kern_timing) return;
    clock_gettime(CLOCK_MONOTONIC, &g_kern_phase_start);
    g_kern_phase_name = name;
}

static void kern_phase_end(void) {
    if (!g_kern_timing || !g_kern_phase_name) return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double elapsed = (double)(now.tv_sec - g_kern_phase_start.tv_sec) +
                     (double)(now.tv_nsec - g_kern_phase_start.tv_nsec) / 1e9;
    fprintf(stderr, "cfpkg kernel: [phase] %-16s %8.3fs\n", g_kern_phase_name, elapsed);
    g_kern_phase_name = NULL;
}

static int gen_voffset(void) {
    char elf_path[CFPKG_PATH_MAX];
    snprintf(elf_path, sizeof(elf_path), "%s/vmlinux", g_srcdir);
    unsigned char *data = NULL;
    size_t length = 0;
    if (read_whole(elf_path, &data, &length) != 0) return -1;
    Elf elf;
    if (elf_open(&elf, data, length) != 0 || !elf.is64) {
        free(data);
        return -1;
    }
    static const char *const wanted[] = {"__bss_start", "__start_rodata", "_end", "_text"};
    KSym found[4];
    int have[4] = {0};
    memset(found, 0, sizeof(found));
    for (unsigned s = 0; s < elf.shnum; s++) {
        uint32_t name, type, link;
        uint64_t flags, addr, offset, size;
        if (elf_shdr(&elf, s, &name, &type, &flags, &addr, &offset, &size, &link) != 0)
            continue;
        if (type != 2) continue;
        uint32_t str_name, str_type, str_link;
        uint64_t str_flags, str_addr, str_off, str_size;
        if (elf_shdr(&elf, link, &str_name, &str_type, &str_flags, &str_addr,
                     &str_off, &str_size, &str_link) != 0)
            continue;
        uint64_t count = size / 24;
        for (uint64_t i = 0; i < count; i++) {
            const unsigned char *sym = data + offset + i * 24;
            uint32_t sym_name = elf_u32(sym);
            unsigned info = sym[4];
            unsigned bind = info >> 4;
            unsigned sym_type = info & 0xf;
            unsigned shndx = elf_u16(sym + 6);
            uint64_t value = elf_u64(sym + 8);
            const char *nm = elf_string(&elf, str_off, str_size, sym_name);
            char letter = kallsyms_nm_type(&elf, bind, sym_type, shndx);
            if (!strchr("ABCDGRSTVW", letter)) continue;
            for (int w = 0; w < 4; w++) {
                if (!strcmp(nm, wanted[w])) {
                    found[w].addr = value;
                    found[w].type = letter;
                    found[w].name = wanted[w];
                    have[w] = 1;
                }
            }
        }
    }
    free(data);
    for (int w = 0; w < 4; w++) {
        if (!have[w]) {
            fprintf(stderr, "cfpkg kernel: voffset: missing symbol %s\n", wanted[w]);
            return -1;
        }
    }
    /* nm order: by address */
    KSym *order[4] = {&found[0], &found[1], &found[2], &found[3]};
    for (int i = 0; i < 4; i++)
        for (int j = i + 1; j < 4; j++)
            if (order[j]->addr < order[i]->addr) {
                KSym *swap = order[i];
                order[i] = order[j];
                order[j] = swap;
            }
    Buf out = {0};
    char line[256];
    for (int i = 0; i < 4; i++) {
        snprintf(line, sizeof(line), "#define VO_%s _AC(0x%016llx,UL)\n",
                 order[i]->name, (unsigned long long)order[i]->addr);
        buf_puts(&out, line);
    }
    int rc = write_generated(g_srcdir, "arch/x86/boot/voffset.h", out.data, out.len);
    free(out.data);
    return rc;
}

/* piggy.o: the gzip blob plus length symbols (formerly piggy.S). */
static int kernel_gen_piggy_object(const char *srcdir) {
    char gz_path[CFPKG_PATH_MAX], out_path[CFPKG_PATH_MAX];
    snprintf(gz_path, sizeof(gz_path), "%s/arch/x86/boot/compressed/vmlinux.bin.gz", srcdir);
    snprintf(out_path, sizeof(out_path), "%s/arch/x86/boot/compressed/piggy.o", srcdir);
    unsigned char *gz = NULL;
    size_t gz_len = 0;
    if (read_whole(gz_path, &gz, &gz_len) != 0 || gz_len < 4) {
        fprintf(stderr, "cfpkg kernel: cannot read piggy input '%s'\n", gz_path);
        free(gz);
        return -1;
    }
    uint32_t olen = elf_u32(gz + gz_len - 4);
    unsigned char ro[8];
    elf_put_u32(ro, (uint32_t)gz_len);
    elf_put_u32(ro + 4, olen);
    const ElfObjSec secs[] = {
        {".rodata..compressed", gz, gz_len, 2 /* SHF_ALLOC */},
        {".rodata", ro, sizeof(ro), 2},
    };
    const ElfObjSym syms[] = {
        {NULL, 0, 0, 0, 0, 0},
        {"z_input_len", 1, 0, 0xfff1, gz_len, 0},
        {"z_output_len", 1, 0, 0xfff1, olen, 0},
        {"input_data", 1, 0, 1, 0, 0},
        {"input_data_end", 1, 0, 1, gz_len, 0},
        {"input_len", 1, 0, 2, 0, 4},
        {"output_len", 1, 0, 2, 4, 4},
    };
    int rc = write_elf_data_object(out_path, secs, 2, syms, 7, NULL, 0);
    free(gz);
    return rc;
}

/* Resolve a simple `#define NAME <int-or-alias-or-(1<<N)>` chain from
 * setup_data.h and return SETUP_TYPE_MAX, or (uint64_t)-1 on failure. */
static uint64_t kernel_setup_type_max(const char *srcdir) {
    char path[CFPKG_PATH_MAX];
    snprintf(path, sizeof(path), "%s/arch/x86/include/uapi/asm/setup_data.h", srcdir);
    unsigned char *text = NULL;
    size_t len = 0;
    if (read_whole(path, &text, &len) != 0) return (uint64_t)-1;
    /* Collect integer defines (bounded table, setup_data.h is small). */
    char names[256][48];
    int64_t vals[256];
    char alias[256][48];
    int ndef = 0;
    char *save = NULL;
    char *line = strtok_r((char *)text, "\n", &save);
    while (line && ndef < 256) {
        char nm[48], val[48];
        if (sscanf(line, "#define %47s %47s", nm, val) == 2) {
            char *end = NULL;
            long v = strtol(val, &end, 0);
            int known_int = end && *end == '\0';
            int shift_form = val[0] == '(' && val[1] == '1';
            if (known_int || shift_form) {
                snprintf(names[ndef], sizeof(names[ndef]), "%s", nm);
                vals[ndef] = known_int ? v : 0;
                snprintf(alias[ndef], sizeof(alias[ndef]), "%s", shift_form ? val : "");
                ndef++;
            } else {
                /* alias to another macro name */
                snprintf(names[ndef], sizeof(names[ndef]), "%s", nm);
                vals[ndef] = 0;
                snprintf(alias[ndef], sizeof(alias[ndef]), "%s", val);
                ndef++;
            }
        }
        line = strtok_r(NULL, "\n", &save);
    }
    free(text);
    /* resolve(name): follow aliases and (1<<N) forms a few hops */
    int64_t resolved[2] = {0, 0};
    const char *wants[2] = {"SETUP_ENUM_MAX", "SETUP_INDIRECT"};
    for (int w = 0; w < 2; w++) {
        const char *cur = wants[w];
        for (int hop = 0; hop < 8; hop++) {
            int found = -1;
            for (int i = 0; i < ndef; i++)
                if (!strcmp(names[i], cur)) { found = i; break; }
            if (found < 0) return (uint64_t)-1;
            if (alias[found][0] == '(') {
                int sh = 0;
                if (sscanf(alias[found], "(1<<%d)", &sh) != 1 || sh < 0 || sh > 62)
                    return (uint64_t)-1;
                resolved[w] = (int64_t)1 << sh;
                break;
            }
            if (alias[found][0] == '\0') { resolved[w] = vals[found]; break; }
            cur = alias[found];
            if (hop == 7) return (uint64_t)-1;
        }
    }
    return (uint64_t)(resolved[0] | resolved[1]);
}

/* kernel_info.o: fixed header blob (formerly kernel_info.S). */
static int kernel_gen_kernel_info_object(const char *srcdir) {
    uint64_t type_max = kernel_setup_type_max(srcdir);
    if (type_max == (uint64_t)-1) {
        fprintf(stderr, "cfpkg kernel: cannot resolve SETUP_TYPE_MAX\n");
        return -1;
    }
    unsigned char data[16];
    memcpy(data, "LToP", 4);
    elf_put_u32(data + 4, 16);
    elf_put_u32(data + 8, 16);
    elf_put_u32(data + 12, (uint32_t)type_max);
    char out_path[CFPKG_PATH_MAX];
    snprintf(out_path, sizeof(out_path), "%s/arch/x86/boot/compressed/kernel_info.o", srcdir);
    const ElfObjSec secs[] = {{".rodata.kernel_info", data, sizeof(data), 2}};
    const ElfObjSym syms[] = {
        {NULL, 0, 0, 0, 0, 0},
        {"kernel_info_var_len_data", 0, 0, 1, 16, 0},
        {"kernel_info_end", 0, 0, 1, 16, 0},
        {"kernel_info", 1, 0, 1, 0, 0},
    };
    return write_elf_data_object(out_path, secs, 1, syms, 4, NULL, 0);
}

/* Offset of orig_ax in the 64-bit struct pt_regs: count the preceding
 * 8-byte fields in the last (64-bit) definition in asm/ptrace.h. */
static int kernel_ptregs_orig_ax_offset(const char *srcdir) {
    char path[CFPKG_PATH_MAX];
    snprintf(path, sizeof(path), "%s/arch/x86/include/asm/ptrace.h", srcdir);
    unsigned char *text = NULL;
    size_t len = 0;
    if (read_whole(path, &text, &len) != 0) return -1;
    char *base = NULL;
    for (char *p = (char *)text; (p = strstr(p, "struct pt_regs {")) != NULL; p++)
        base = p;
    if (!base) { free(text); return -1; }
    int count = 0;
    char *save = NULL;
    char *line = strtok_r(base, "\n", &save);
    int result = -1;
    while (line) {
        if (strstr(line, "orig_ax")) { result = count * 8; break; }
        if (strstr(line, "unsigned long") && strchr(line, ';') &&
            !strstr(line, "extern") && !strstr(line, "("))
            count++;
        line = strtok_r(NULL, "\n", &save);
    }
    free(text);
    return result;
}

/* idt_handlers_64.o: fixed push/call/pop templates per handler
 * (formerly idt_handlers_64.S, a GAS .macro with two instantiations). */
static int kernel_gen_idt_handlers_object(const char *srcdir) {
    int orig_ax = kernel_ptregs_orig_ax_offset(srcdir);
    if (orig_ax < 0 || orig_ax > 100000) {
        fprintf(stderr, "cfpkg kernel: cannot resolve ORIG_RAX offset\n");
        return -1;
    }
    int amd = 0;
    {
        char cfgpath[CFPKG_PATH_MAX];
        snprintf(cfgpath, sizeof(cfgpath), "%s/include/generated/autoconf.h", srcdir);
        unsigned char *cfg = NULL;
        size_t cfglen = 0;
        if (read_whole(cfgpath, &cfg, &cfglen) == 0) {
            amd = cfg && strstr((const char *)cfg, "#define CONFIG_AMD_MEM_ENCRYPT 1") != NULL;
            free(cfg);
        }
    }
    static const struct { const char *name, *target; int error_code; } handlers_all[] = {
        {"boot_page_fault", "do_boot_page_fault", 1},
        {"boot_nmi_trap", "do_boot_nmi_trap", 0},
        {"boot_stage1_vc", "do_vc_no_ghcb", 1},
        {"boot_stage2_vc", "do_boot_stage2_vc", 1},
    };
    int nh = amd ? 4 : 2;
    static const unsigned char push_seq[] = {
        0x57, 0x56, 0x52, 0x51, 0x50,
        0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53,
        0x53, 0x55,
        0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    };
    static const unsigned char pop_seq[] = {
        0x41, 0x5f, 0x41, 0x5e, 0x41, 0x5d, 0x41, 0x5c,
        0x5d, 0x5b,
        0x41, 0x5b, 0x41, 0x5a, 0x41, 0x59, 0x41, 0x58,
        0x58, 0x59, 0x5a, 0x5e, 0x5f,
    };
    Buf text = {0};
    ElfObjSym syms[16];
    ElfObjRela relas[8];
    memset(syms, 0, sizeof(syms));
    int nsyms = 1, nrelas = 0;
    for (int h = 0; h < nh; h++) {
        while (text.len % 16) {
            unsigned char nop = 0x90;
            buf_put(&text, &nop, 1);
        }
        uint64_t start = text.len;
        unsigned char endbr[4] = {0xf3, 0x0f, 0x1e, 0xfa};
        buf_put(&text, endbr, sizeof(endbr));
        if (!handlers_all[h].error_code) {
            unsigned char p0[2] = {0x6a, 0x00};
            buf_put(&text, p0, sizeof(p0));
        }
        buf_put(&text, push_seq, sizeof(push_seq));
        unsigned char movrdi[3] = {0x48, 0x89, 0xe7};
        buf_put(&text, movrdi, sizeof(movrdi));
        if (orig_ax < 128) {
            unsigned char m[5] = {0x48, 0x8b, 0x74, 0x24, (unsigned char)orig_ax};
            buf_put(&text, m, sizeof(m));
        } else {
            unsigned char m[4] = {0x48, 0x8b, 0xb4, 0x24};
            buf_put(&text, m, sizeof(m));
            buf_put_u32le(&text, (uint32_t)orig_ax);
        }
        unsigned char callop = 0xe8;
        buf_put(&text, &callop, 1);
        int target_sym = nsyms + 1;
        relas[nrelas].offset = (uint32_t)text.len;
        relas[nrelas].sym = (uint16_t)target_sym;
        relas[nrelas].type = 4; /* R_X86_64_PLT32 */
        relas[nrelas].addend = -4;
        nrelas++;
        unsigned char zeros[4] = {0, 0, 0, 0};
        buf_put(&text, zeros, sizeof(zeros));
        buf_put(&text, pop_seq, sizeof(pop_seq));
        unsigned char addsp[4] = {0x48, 0x83, 0xc4, 0x08};
        buf_put(&text, addsp, sizeof(addsp));
        unsigned char iret[2] = {0x48, 0xcf};
        buf_put(&text, iret, sizeof(iret));
        syms[nsyms].name = handlers_all[h].name;
        syms[nsyms].bind = 1;
        syms[nsyms].type = 2; /* STT_FUNC */
        syms[nsyms].shndx = 1;
        syms[nsyms].value = start;
        syms[nsyms].size = text.len - start;
        nsyms++;
        syms[nsyms].name = handlers_all[h].target;
        syms[nsyms].bind = 1;
        syms[nsyms].type = 0;
        syms[nsyms].shndx = 0;
        nsyms++;
    }
    char out_path[CFPKG_PATH_MAX];
    snprintf(out_path, sizeof(out_path), "%s/arch/x86/boot/compressed/idt_handlers_64.o", srcdir);
    const ElfObjSec secs[] = {{".text", text.data, text.len, 6 /* ALLOC|EXEC */}};
    int rc = write_elf_data_object(out_path, secs, 1, syms, nsyms, relas, nrelas);
    free(text.data);
    return rc;
}

static int kernel_gen_images(const char *srcdir) {
    static const char cdir[] = "arch/x86/boot/compressed";
    static const char bdir[] = "arch/x86/boot";
    char pathbuf[CFPKG_PATH_MAX];
    if (gen_voffset() != 0) {
        fprintf(stderr, "cfpkg kernel: generating voffset.h failed\n");
        return -1;
    }
    /* 1. inner vmlinux.bin: stripped ELF (the decompressor's
     * parse_elf expects an ELF image, unlike the outer bzImage
     * binary layout), plus the relocs table appended when
     * CONFIG_X86_NEED_RELOCS=y.  Stripping uses the internal
     * objcopy-strip ELF rewriter. */
    {
        static const char *const vmlinux_remove[] = {".comment"};
        char strip_in[CFPKG_PATH_MAX], strip_out[CFPKG_PATH_MAX];
        snprintf(strip_in, sizeof(strip_in), "%s/vmlinux", srcdir);
        snprintf(strip_out, sizeof(strip_out),
                 "%s/arch/x86/boot/compressed/vmlinux.bin", srcdir);
        if (elf_strip_file(strip_in, strip_out, 1, vmlinux_remove, 1) != 0) {
            fprintf(stderr, "cfpkg kernel: objcopy vmlinux.bin failed\n");
            return -1;
        }
        if (mv_find("CONFIG_X86_NEED_RELOCS")) {
            /* relocs table appended to the stripped ELF */
            Buf relocs_out = {0};
            char relocs_in[CFPKG_PATH_MAX], relocs_out_path[CFPKG_PATH_MAX];
            snprintf(relocs_in, sizeof(relocs_in), "%s/vmlinux", srcdir);
            snprintf(relocs_out_path, sizeof(relocs_out_path),
                     "%s/arch/x86/boot/compressed/vmlinux.relocs", srcdir);
            if (elf_relocs_generate(relocs_in, 0, &relocs_out) != 0 ||
                write_whole(relocs_out_path, relocs_out.data, relocs_out.len) != 0) {
                fprintf(stderr, "cfpkg kernel: relocs failed\n");
                free(relocs_out.data);
                return -1;
            }
            free(relocs_out.data);
            unsigned char *bin = NULL, *rel = NULL;
            size_t bin_len = 0, rel_len = 0;
            char bin_path[CFPKG_PATH_MAX], rel_path[CFPKG_PATH_MAX];
            snprintf(bin_path, sizeof(bin_path), "%s/arch/x86/boot/compressed/vmlinux.bin", srcdir);
            snprintf(rel_path, sizeof(rel_path), "%s/arch/x86/boot/compressed/vmlinux.relocs", srcdir);
            if (read_whole(bin_path, &bin, &bin_len) != 0) return -1;
            if (read_whole(rel_path, &rel, &rel_len) != 0) {
                free(bin);
                return -1;
            }
            Buf joined = {0};
            buf_put(&joined, bin, bin_len);
            buf_put(&joined, rel, rel_len);
            int wrc = write_whole(bin_path, joined.data, joined.len);
            free(joined.data);
            free(bin);
            free(rel);
            if (wrc != 0) return -1;
        }
    }
    /* 2. gzip it (fixed-Huffman DEFLATE) */
    {
        char in_path[CFPKG_PATH_MAX], out_path[CFPKG_PATH_MAX];
        char *synthetic[8];
        snprintf(in_path, sizeof(in_path), "%s/%s/vmlinux.bin", srcdir, cdir);
        snprintf(out_path, sizeof(out_path), "%s/%s/vmlinux.bin.gz", srcdir, cdir);
        synthetic[0] = synthetic[1] = synthetic[2] = synthetic[3] = "gzip";
        synthetic[4] = in_path;
        synthetic[5] = out_path;
        synthetic[6] = NULL;
        if (kernel_tool_gzip(6, synthetic, 4) != 0) {
            fprintf(stderr, "cfpkg kernel: gzip vmlinux.bin failed\n");
            return -1;
        }
    }
    /* 3. piggy.o: direct ELF emission (formerly piggy.S via mkpiggy) */
    if (kernel_gen_piggy_object(srcdir) != 0) {
        fprintf(stderr, "cfpkg kernel: generating piggy.o failed\n");
        return -1;
    }
    /* 4. compressed objects: C and .S via cfabric.  The earlier blocker
     * (absolute R_X86_64_64 against __sl_ static locals, rejected by the
     * -pie link) is fixed by not folding &sym+/-const to absolute
     * materializations under -fPIE (CLI_PIC). */
    {
        static const char *const comp_cflags[] = {
            "-nostdinc", "-I./arch/x86/include", "-I./arch/x86/include/generated",
            "-I./include", "-I./arch/x86/include/uapi",
            "-I./arch/x86/include/generated/uapi", "-I./include/uapi",
            "-I./include/generated/uapi",
            "-include", "./include/linux/compiler-version.h",
            "-include", "./include/linux/kconfig.h",
            "-include", "./include/linux/compiler_types.h",
            "-D__KERNEL__", "-m64", "-O2", "-fno-strict-aliasing", "-fPIE",
            "-Wundef", "-DDISABLE_BRANCH_PROFILING", "-mcmodel=small",
            "-mno-red-zone", "-mno-mmx", "-mno-sse", "-ffreestanding",
            "-fshort-wchar", "-fno-stack-protector",
            "-Wno-address-of-packed-member", "-Wno-pointer-sign",
            "-fno-asynchronous-unwind-tables", "-D__DISABLE_EXPORTS",
            "-Wa,-mrelax-relocations=no",
            "-include", "./include/linux/hidden.h",
        };
        static const char *const comp_objs_c[] = {
            "misc", "string", "cmdline", "error", "cpuflags",
            "early_serial_console", "ident_map_64", "idt_64", "pgtable_64",
        };
        static const char *const comp_objs_s[] = {"head_64"};
        char *argv[96];
        char *cfabric_path = kernel_find_cfabric_path();
        if (!cfabric_path) {
            fprintf(stderr, "cfpkg kernel: cannot locate cfabric for compressed objects\n");
            return -1;
        }
        for (size_t v = 0; v < sizeof(comp_objs_c) / sizeof(comp_objs_c[0]); v++) {
            char src[CFPKG_PATH_MAX], obj[CFPKG_PATH_MAX];
            char define[CFPKG_PATH_MAX];
            snprintf(src, sizeof(src), "%s/%s.c", cdir, comp_objs_c[v]);
            snprintf(obj, sizeof(obj), "%s/%s.o", cdir, comp_objs_c[v]);
            int argc = 0;
            argv[argc++] = cfabric_path;
            argv[argc++] = "--arch=x64";
            argv[argc++] = "--target=x86_64-linux";
            argv[argc++] = "--grow-buffers";
            argv[argc++] = "-D__GNUC__=14";
            argv[argc++] = "-D__GNUC_MINOR__=2";
            argv[argc++] = "-D__GNUC_PATCHLEVEL__=0";
            for (size_t i = 0; i < sizeof(comp_cflags) / sizeof(comp_cflags[0]); i++)
                argv[argc++] = (char *)comp_cflags[i];
            char *san = sanitize_stem(comp_objs_c[v]);
            snprintf(define, sizeof(define), "-DKBUILD_MODFILE=\"%s/%s\"", cdir, comp_objs_c[v]);
            argv[argc++] = xstrdup(define);
            snprintf(define, sizeof(define), "-DKBUILD_BASENAME=\"%s\"", san);
            argv[argc++] = xstrdup(define);
            snprintf(define, sizeof(define), "-DKBUILD_MODNAME=\"%s\"", san);
            argv[argc++] = xstrdup(define);
            snprintf(define, sizeof(define), "-D__KBUILD_MODNAME=kmod_%s", san);
            argv[argc++] = xstrdup(define);
            free(san);
            argv[argc++] = "-c";
            argv[argc++] = src;
            argv[argc++] = "-o";
            argv[argc++] = obj;
            argv[argc] = NULL;
            if (run_in_dir(argv, srcdir) != 0) {
                fprintf(stderr, "cfpkg kernel: compiling %s failed\n", src);
                free(cfabric_path);
                return -1;
            }
        }
        free(cfabric_path);
        /* kernel_info.o and idt_handlers_64.o are generated directly. */
        if (kernel_gen_kernel_info_object(srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: generating kernel_info.o failed\n");
            return -1;
        }
        if (kernel_gen_idt_handlers_object(srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: generating idt_handlers_64.o failed\n");
            return -1;
        }
        for (size_t v = 0; v < sizeof(comp_objs_s) / sizeof(comp_objs_s[0]); v++) {
            char src[CFPKG_PATH_MAX], obj[CFPKG_PATH_MAX], tmps[CFPKG_PATH_MAX];
            char define[CFPKG_PATH_MAX];
            char *cfp = kernel_find_cfabric_path();
            if (!cfp) {
                fprintf(stderr, "cfpkg kernel: cannot locate cfabric for compressed assembly\n");
                return -1;
            }
            snprintf(src, sizeof(src), "%s/%s.S", cdir, comp_objs_s[v]);
            snprintf(obj, sizeof(obj), "%s/%s.o", cdir, comp_objs_s[v]);
            snprintf(tmps, sizeof(tmps), "%s/.cfpkg-%s.s", cdir, comp_objs_s[v]);
            int argc = 0;
            argv[argc++] = cfp;
            argv[argc++] = "--arch=x64";
            argv[argc++] = "--target=x86_64-linux";
            argv[argc++] = "--grow-buffers";
            argv[argc++] = "-E";
            argv[argc++] = "-P";
            argv[argc++] = "-D__GNUC__=14";
            argv[argc++] = "-D__GNUC_MINOR__=2";
            argv[argc++] = "-D__GNUC_PATCHLEVEL__=0";
            for (size_t i = 0; i < X86_ASM_BASE_FLAGS_COUNT; i++)
                argv[argc++] = (char *)g_x86_asm_base_flags[i];
            argv[argc++] = "-m64";
            argv[argc++] = "-O2";
            argv[argc++] = "-fno-strict-aliasing";
            argv[argc++] = "-fPIE";
            argv[argc++] = "-mcmodel=small";
            argv[argc++] = "-mno-red-zone";
            argv[argc++] = "-mno-mmx";
            argv[argc++] = "-mno-sse";
            argv[argc++] = "-include";
            argv[argc++] = "./include/linux/hidden.h";
            argv[argc++] = "-D__ASSEMBLY__";
            char *san = sanitize_stem(comp_objs_s[v]);
            snprintf(define, sizeof(define), "-DKBUILD_MODFILE=\"%s/%s\"", cdir, comp_objs_s[v]);
            argv[argc++] = xstrdup(define);
            snprintf(define, sizeof(define), "-DKBUILD_MODNAME=\"%s\"", san);
            argv[argc++] = xstrdup(define);
            snprintf(define, sizeof(define), "-D__KBUILD_MODNAME=kmod_%s", san);
            argv[argc++] = xstrdup(define);
            free(san);
            argv[argc++] = src;
            argv[argc] = NULL;
            if (run_in_dir_capture(argv, srcdir, tmps) != 0) {
                fprintf(stderr, "cfpkg kernel: preprocessing %s failed\n", src);
                free(cfp);
                return -1;
            }
            argc = 0;
            argv[argc++] = cfp;
            argv[argc++] = "--arch=x64";
            argv[argc++] = "--target=x86_64-linux";
            argv[argc++] = "--grow-buffers";
            argv[argc++] = "-c";
            argv[argc++] = tmps;
            argv[argc++] = "-o";
            argv[argc++] = obj;
            argv[argc] = NULL;
            if (run_in_dir(argv, srcdir) != 0) {
                fprintf(stderr, "cfpkg kernel: assembling %s failed\n", src);
                free(cfp);
                return -1;
            }
            free(cfp);
            remove(tmps);
        }
    }
    /* 5. compressed vmlinux.lds + link */
    {
        if (kernel_gen_ld_script(srcdir, NULL, "arch/x86/boot/compressed/vmlinux.lds.S",
                                 "arch/x86/boot/compressed/vmlinux.lds", NULL, 0,
                                 "--arch=x64", "--target=x86_64-linux") != 0)
            return -1;
        static const char *const link_objs[] = {
            "kernel_info", "head_64", "misc", "string", "cmdline", "error",
            "piggy", "cpuflags", "early_serial_console", "ident_map_64",
            "idt_64", "idt_handlers_64", "pgtable_64",
        };
        char *largv[48];
        int largc = 0;
        largv[largc++] = "ld";
        largv[largc++] = "-m";
        largv[largc++] = "elf_x86_64";
        largv[largc++] = "--no-ld-generated-unwind-info";
        largv[largc++] = "-pie";
        largv[largc++] = "--no-dynamic-linker";
        largv[largc++] = "--orphan-handling=warn";
        largv[largc++] = "-z";
        largv[largc++] = "noexecstack";
        largv[largc++] = "--no-warn-rwx-segments";
        largv[largc++] = "-T";
        largv[largc++] = "arch/x86/boot/compressed/vmlinux.lds";
        char objbuf[32][CFPKG_PATH_MAX];
        for (size_t i = 0; i < sizeof(link_objs) / sizeof(link_objs[0]); i++) {
            snprintf(objbuf[i], CFPKG_PATH_MAX, "%s/%s.o", cdir, link_objs[i]);
            largv[largc++] = objbuf[i];
        }
        largv[largc++] = "-o";
        largv[largc++] = "arch/x86/boot/compressed/vmlinux";
        largv[largc] = NULL;
        if (run_ld_in_dir(srcdir, largv, largc, 1) != 0) {
            fprintf(stderr, "cfpkg kernel: linking compressed vmlinux failed\n");
            return -1;
        }
    }
    /* 6. compressed vmlinux.bin + zoffset.h */
    if (run_tool_objcopy_binary(srcdir, "arch/x86/boot/compressed/vmlinux",
                                "arch/x86/boot/compressed/vmlinux.bin") != 0) {
        fprintf(stderr, "cfpkg kernel: objcopy compressed vmlinux.bin failed\n");
        return -1;
    }
    uint64_t edata = 0;
    snprintf(pathbuf, sizeof(pathbuf), "%s/%s/vmlinux", srcdir, cdir);
    if (gen_zoffset(pathbuf, "arch/x86/boot/zoffset.h", &edata) != 0) {
        fprintf(stderr, "cfpkg kernel: generating zoffset.h failed\n");
        return -1;
    }
    /* 7. setup objects */
    {
        static const char *const setup_objs[] = {
            "a20", "bioscall", "cmdline", "copy", "cpu", "cpuflags", "cpucheck",
            "early_serial_console", "edd", "header", "main", "memory", "pm",
            "pmjump", "printf", "regs", "string", "tty", "video", "video-mode",
            "version", "video-vga", "video-vesa", "video-bios",
        };
        static const char *const setup_cflags[] = {
            "-nostdinc", "-I./arch/x86/include", "-I./arch/x86/include/generated",
            "-I./include", "-I./arch/x86/include/uapi",
            "-I./arch/x86/include/generated/uapi", "-I./include/uapi",
            "-I./include/generated/uapi",
            "-include", "./include/linux/compiler-version.h",
            "-include", "./include/linux/kconfig.h",
            "-include", "./include/linux/compiler_types.h",
            "-D__KERNEL__", "-std=gnu11", "-m16", "-g", "-Os",
            "-DDISABLE_BRANCH_PROFILING", "-D__DISABLE_EXPORTS",
            "-march=i386", "-mregparm=3", "-fno-strict-aliasing",
            "-fomit-frame-pointer", "-fno-pic", "-mno-mmx", "-mno-sse",
            "-fcf-protection=none", "-ffreestanding", "-fno-stack-protector",
            "-mpreferred-stack-boundary=2", "-D_SETUP",
            "-fno-asynchronous-unwind-tables", "-Wimplicit-fallthrough=5",
        };
        /* cpustr.h via internal mkcpustr reimplementation */
        if (gen_cpustr(srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: generating cpustr.h failed\n");
            return -1;
        }
        char *argv[96];
        for (size_t v = 0; v < sizeof(setup_objs) / sizeof(setup_objs[0]); v++) {
            char src_c[CFPKG_PATH_MAX], src_s[CFPKG_PATH_MAX], obj[CFPKG_PATH_MAX];
            char define[CFPKG_PATH_MAX];
            snprintf(src_c, sizeof(src_c), "%s/%s.c", bdir, setup_objs[v]);
            snprintf(src_s, sizeof(src_s), "%s/%s.S", bdir, setup_objs[v]);
            snprintf(obj, sizeof(obj), "%s/%s.o", bdir, setup_objs[v]);
            int is_asm = !file_exists_under(src_c);
            char *src = is_asm ? src_s : src_c;
            int argc = 0;
            if (is_asm) {
                /* setup .S via cfabric -E + standalone assembler */
                char tmps[CFPKG_PATH_MAX];
                char *cfabric_path = kernel_find_cfabric_path();
                if (!cfabric_path) {
                    fprintf(stderr, "cfpkg kernel: cannot locate cfabric for setup assembly\n");
                    return -1;
                }
                snprintf(tmps, sizeof(tmps), "%s/.cfpkg-%s.s", bdir, setup_objs[v]);
                argv[argc++] = cfabric_path;
                argv[argc++] = "--arch=i386";
                argv[argc++] = "--target=i386-linux";
                argv[argc++] = "--grow-buffers";
                argv[argc++] = "-E";
                argv[argc++] = "-P";
                argv[argc++] = "-D__GNUC__=14";
                argv[argc++] = "-D__GNUC_MINOR__=2";
                argv[argc++] = "-D__GNUC_PATCHLEVEL__=0";
                for (size_t i = 0; i < X86_ASM_BASE_FLAGS_COUNT; i++)
                    argv[argc++] = (char *)g_x86_asm_base_flags[i];
                argv[argc++] = "-std=gnu11";
                argv[argc++] = "-m16";
                argv[argc++] = "-g";
                argv[argc++] = "-Os";
                argv[argc++] = "-DDISABLE_BRANCH_PROFILING";
                argv[argc++] = "-D__DISABLE_EXPORTS";
                argv[argc++] = "-march=i386";
                argv[argc++] = "-mregparm=3";
                argv[argc++] = "-fno-pic";
                argv[argc++] = "-mno-mmx";
                argv[argc++] = "-mno-sse";
                argv[argc++] = "-D_SETUP";
                argv[argc++] = "-D__ASSEMBLY__";
                argv[argc++] = src;
                argv[argc] = NULL;
                if (run_in_dir_capture(argv, srcdir, tmps) != 0) {
                    fprintf(stderr, "cfpkg kernel: preprocessing %s failed\n", src);
                    free(cfabric_path);
                    return -1;
                }
                argc = 0;
                argv[argc++] = cfabric_path;
                argv[argc++] = "--arch=i386";
                argv[argc++] = "--target=i386-linux";
                argv[argc++] = "--grow-buffers";
                argv[argc++] = "-c";
                argv[argc++] = tmps;
                argv[argc++] = "-o";
                argv[argc++] = obj;
                argv[argc] = NULL;
                if (run_in_dir(argv, srcdir) != 0) {
                    fprintf(stderr, "cfpkg kernel: assembling %s failed\n", src);
                    free(cfabric_path);
                    return -1;
                }
                free(cfabric_path);
                remove(tmps);
                continue;
            }
            /* Setup C objects are 16-bit code16gcc code, compiled with the
             * IA-32 -m16 backend (see docs/linux-kernel-boot.md). */
            char *cfabric_path = kernel_find_cfabric_path();
            if (!cfabric_path) {
                fprintf(stderr, "cfpkg kernel: cannot locate cfabric for setup compile\n");
                return -1;
            }
            argv[argc++] = cfabric_path;
            argv[argc++] = "--arch=i386";
            argv[argc++] = "--target=i386-linux";
            argv[argc++] = "--grow-buffers";
            for (size_t i = 0; i < sizeof(setup_cflags) / sizeof(setup_cflags[0]); i++)
                argv[argc++] = (char *)setup_cflags[i];
            char *san = sanitize_stem(setup_objs[v]);
            snprintf(define, sizeof(define), "-DKBUILD_MODFILE=\"%s/%s\"", bdir, setup_objs[v]);
            argv[argc++] = xstrdup(define);
            if (!is_asm) {
                snprintf(define, sizeof(define), "-DKBUILD_BASENAME=\"%s\"", san);
                argv[argc++] = xstrdup(define);
            }
            snprintf(define, sizeof(define), "-DKBUILD_MODNAME=\"%s\"", san);
            argv[argc++] = xstrdup(define);
            snprintf(define, sizeof(define), "-D__KBUILD_MODNAME=kmod_%s", san);
            argv[argc++] = xstrdup(define);
            free(san);
            argv[argc++] = "-c";
            argv[argc++] = src;
            argv[argc++] = "-o";
            argv[argc++] = obj;
            argv[argc] = NULL;
            if (run_in_dir(argv, srcdir) != 0) {
                fprintf(stderr, "cfpkg kernel: compiling %s failed\n", src);
                free(cfabric_path);
                return -1;
            }
            free(cfabric_path);
        }
        /* setup.elf link */
        {
            static const char *const setup_link_objs[] = {
                "a20", "bioscall", "cmdline", "copy", "cpu", "cpuflags", "cpucheck",
                "early_serial_console", "edd", "header", "main", "memory", "pm",
                "pmjump", "printf", "regs", "string", "tty", "video", "video-mode",
                "version", "video-vga", "video-vesa", "video-bios",
            };
            char *largv[64];
            int largc = 0;
            largv[largc++] = "ld";
            largv[largc++] = "-m";
            largv[largc++] = "elf_x86_64";
            largv[largc++] = "-z";
            largv[largc++] = "noexecstack";
            largv[largc++] = "--no-warn-rwx-segments";
            largv[largc++] = "-m";
            largv[largc++] = "elf_i386";
            largv[largc++] = "-z";
            largv[largc++] = "noexecstack";
            largv[largc++] = "-T";
            largv[largc++] = "arch/x86/boot/setup.ld";
            static char sbuf[32][CFPKG_PATH_MAX];
            for (size_t i = 0; i < sizeof(setup_link_objs) / sizeof(setup_link_objs[0]); i++) {
                snprintf(sbuf[i], CFPKG_PATH_MAX, "%s/%s.o", bdir, setup_link_objs[i]);
                largv[largc++] = sbuf[i];
            }
            largv[largc++] = "-o";
            largv[largc++] = "arch/x86/boot/setup.elf";
            largv[largc] = NULL;
            if (run_ld_in_dir(srcdir, largv, largc, 1) != 0) {
                fprintf(stderr, "cfpkg kernel: linking setup.elf failed\n");
                return -1;
            }
        }
    }
    if (run_tool_objcopy_binary(srcdir, "arch/x86/boot/setup.elf",
                                "arch/x86/boot/setup.bin") != 0) {
        fprintf(stderr, "cfpkg kernel: objcopy setup.bin failed\n");
        return -1;
    }
    /* 8. bzImage via build.c logic */
    {
        char setup_path[CFPKG_PATH_MAX], kernel_path[CFPKG_PATH_MAX], out_path[CFPKG_PATH_MAX];
        snprintf(setup_path, sizeof(setup_path), "%s/%s/setup.bin", srcdir, bdir);
        snprintf(kernel_path, sizeof(kernel_path), "%s/%s/vmlinux.bin", srcdir, cdir);
        snprintf(out_path, sizeof(out_path), "%s/%s/bzImage", srcdir, bdir);
        if (build_bzimage(setup_path, kernel_path, edata, out_path) != 0) {
            fprintf(stderr, "cfpkg kernel: building bzImage failed\n");
            return -1;
        }
    }
    return 0;
}

/* ---- template-batch TU compilation ----------------------------------
 * Groups stale C TUs by flag signature (all flags except -D defines),
 * then runs one cfabric --batch-template worker per group: the worker
 * lexes+synths (Pass A) the forced-include prefix plus, for stage 2c
 * groups, their shared leading-include header once, then forks per TU.
 * Groups run concurrently up to `jobs`; any TU whose output is missing
 * afterwards falls back to the regular per-TU pool (which skips fresh
 * outputs).  Disabled with CFPKG_BATCH_TEMPLATE=0. */
typedef struct {
    TU **tus;
    size_t n, cap;
    const char *prefix; /* shared leading-include header (stage 2c), borrowed */
} TGroup;

static int tu_same_signature(TU *a, TU *b) {
    int ia = 0, ib = 0;
    for (;;) {
        while (ia < a->nflags && !strncmp(a->flags[ia], "-D", 2)) ia++;
        while (ib < b->nflags && !strncmp(b->flags[ib], "-D", 2)) ib++;
        if (ia >= a->nflags || ib >= b->nflags) return ia >= a->nflags && ib >= b->nflags;
        if (strcmp(a->flags[ia], b->flags[ib])) return 0;
        ia++;
        ib++;
    }
}
static int tu_is_fresh(const char *srcdir, TU *tu, time_t autoconf_mtime) {
    char obj_path[CFPKG_PATH_MAX], src_path[CFPKG_PATH_MAX];
    struct stat obj_st, src_st;
    snprintf(obj_path, sizeof(obj_path), "%s/%s", srcdir, tu->obj);
    snprintf(src_path, sizeof(src_path), "%s/%s", srcdir, tu->src);
    return stat(obj_path, &obj_st) == 0 && stat(src_path, &src_st) == 0 &&
           obj_st.st_mtime >= src_st.st_mtime &&
           obj_st.st_mtime >= autoconf_mtime;
}
/* ---- stage 2c: common leading-include prefix ---------------------------
 * TUs whose first statement is a #include of the same guarded header
 * (nothing before it but blank lines/comments) share that header's
 * whole expansion as a template prefix: the batch worker receives it
 * via --batch-template-include, and the child's own expansion of the
 * include collapses to nothing via the include guard.  Anything less
 * than certain (preceding defines, unguarded/shadowed header, header
 * not found through the TU's -I dirs) yields no prefix. */
static char *headjoin(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    int slash = la > 0 && a[la - 1] != '/';
    char *r = (char *)malloc(la + (size_t)slash + lb + 1);
    if (!r) exit(1);
    memcpy(r, a, la);
    if (slash) r[la++] = '/';
    memcpy(r + la, b, lb + 1);
    return r;
}
static char *read_head(const char *path, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *buf = (char *)malloc(cap + 1);
    if (!buf) exit(1);
    size_t n = fread(buf, 1, cap, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}
/* Replace comment text with spaces (newlines kept).  String literals
 * are not tracked: we only inspect leading lines, where a string can
 * only appear on a line that disqualifies the TU/header anyway. */
static void strip_comments(char *text) {
    size_t i = 0;
    while (text[i]) {
        if (text[i] == '/' && text[i + 1] == '*') {
            text[i] = text[i + 1] = ' ';
            i += 2;
            while (text[i] && !(text[i] == '*' && text[i + 1] == '/')) {
                if (text[i] != '\n') text[i] = ' ';
                i++;
            }
            if (text[i]) { text[i] = text[i + 1] = ' '; i += 2; }
        } else if (text[i] == '/' && text[i + 1] == '/') {
            while (text[i] && text[i] != '\n') text[i++] = ' ';
        } else {
            i++;
        }
    }
}
static const char *skip_blank(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r') p++;
    return p;
}
static int parse_ident(const char **pp, char *out, size_t outsz) {
    const char *p = *pp;
    if (!(*p == '_' || (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z'))) return 0;
    size_t n = 0;
    while (*p == '_' || (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
           (*p >= '0' && *p <= '9')) {
        if (n + 1 < outsz) out[n++] = *p;
        p++;
    }
    out[n] = '\0';
    *pp = p;
    return 1;
}
/* First non-blank line of comment-stripped text, trimmed; NULL if none. */
static const char *first_line(const char *text) {
    const char *p = text;
    while (*p) {
        const char *q = skip_blank(p);
        if (*q != '\n' && *q != '\0') return q;
        p = strchr(p, '\n');
        if (!p) return NULL;
        p++;
    }
    return NULL;
}
static int header_is_guarded(const char *fs_path) {
    char *text = read_head(fs_path, 65536);
    if (!text) return 0;
    strip_comments(text);
    int guarded = 0;
    const char *line = first_line(text);
    if (line) {
        char guard[128];
        guard[0] = '\0';
        const char *p = line;
        if (!strncmp(p, "#pragma", 7)) {
            const char *q = skip_blank(p + 7);
            guarded = !strncmp(q, "once", 4);
        } else if (!strncmp(p, "#ifndef", 7)) {
            p = skip_blank(p + 7);
            if (parse_ident(&p, guard, sizeof(guard))) {
                const char *nl = strchr(line, '\n');
                const char *q = nl ? nl + 1 : line + strlen(line);
                for (int i = 0; i < 10 && *q; i++) {
                    const char *r = skip_blank(q);
                    const char *eol = strchr(q, '\n');
                    if (*r == '\n' || !*r) { /* blank */ }
                    else if (!strncmp(r, "#define", 7)) {
                        r = skip_blank(r + 7);
                        char idbuf[128];
                        guarded = parse_ident(&r, idbuf, sizeof(idbuf)) &&
                                  !strcmp(idbuf, guard);
                        break;
                    } else break;
                    if (!eol) break;
                    q = eol + 1;
                }
            }
        } else if (!strncmp(p, "#if", 3) && (p[3] == ' ' || p[3] == '\t' || p[3] == '!')) {
            p = skip_blank(p + 3);
            if (*p == '!') {
                p = skip_blank(p + 1);
                if (!strncmp(p, "defined", 7)) {
                    p += 7;
                    int paren = *p == '(';
                    if (paren) p++;
                    p = skip_blank(p);
                    if (parse_ident(&p, guard, sizeof(guard))) {
                        const char *nl = strchr(line, '\n');
                        const char *q = nl ? nl + 1 : line + strlen(line);
                        for (int i = 0; i < 10 && *q; i++) {
                            const char *r = skip_blank(q);
                            const char *eol = strchr(q, '\n');
                            if (*r == '\n' || !*r) { /* blank */ }
                            else if (!strncmp(r, "#define", 7)) {
                                r = skip_blank(r + 7);
                                char idbuf[128];
                                guarded = parse_ident(&r, idbuf, sizeof(idbuf)) &&
                                          !strcmp(idbuf, guard);
                                break;
                            } else break;
                            if (!eol) break;
                            q = eol + 1;
                        }
                    }
                }
            }
        }
    }
    free(text);
    return guarded;
}
/* The TU's leading include header (srcdir-relative path) when the TU
 * starts with #include (only blanks/comments before it) and the header
 * resolves through the TU's own search path to a guarded file. */
static char *tu_leading_include(const char *srcdir, TU *tu) {
    char *srcpath = headjoin(srcdir, tu->src);
    char *text = read_head(srcpath, 16384);
    free(srcpath);
    if (!text) return NULL;
    strip_comments(text);
    const char *line = first_line(text);
    if (!line || line[0] != '#') { free(text); return NULL; }
    const char *p = skip_blank(line + 1);
    if (strncmp(p, "include", 7)) { free(text); return NULL; }
    p = skip_blank(p + 7);
    int quoted = 0;
    char hdr[512];
    size_t hn = 0;
    if (*p == '<') { p++; }
    else if (*p == '"') { quoted = 1; p++; }
    else { free(text); return NULL; }
    char close = quoted ? '"' : '>';
    while (*p && *p != close && *p != '\n') {
        if (hn + 1 < sizeof(hdr)) hdr[hn++] = *p;
        p++;
    }
    hdr[hn] = '\0';
    /* Only trailing blanks may follow on the line. */
    p = skip_blank(p + (*p == close));
    if (*p != '\n' && *p != '\0') { free(text); return NULL; }
    free(text);
    char *result = NULL;
    int decided = 0;
    for (int pass = 0; pass < 2 && !decided; pass++) {
        /* pass 0: TU directory (quoted only); pass 1: -I dirs in order */
        if (pass == 0 && !quoted) continue;
        char **dirs = NULL;
        size_t ndirs = 0, dcap = 0;
        if (pass == 0) {
            const char *slash = strrchr(tu->src, '/');
            dirs = (char **)malloc(sizeof(char *));
            if (!dirs) exit(1);
            if (slash)
                dirs[0] = (char *)malloc((size_t)(slash - tu->src) + 1);
            else
                dirs[0] = (char *)malloc(2);
            if (!dirs[0]) exit(1);
            if (slash) { memcpy(dirs[0], tu->src, (size_t)(slash - tu->src)); dirs[0][slash - tu->src] = '\0'; }
            else dirs[0][0] = '\0';
            ndirs = 1;
        } else {
            for (int f = 0; f < tu->nflags; f++) {
                const char *fl = tu->flags[f];
                const char *d = NULL;
                if (!strncmp(fl, "-I", 2) && fl[2]) d = fl + 2;
                else if (!strcmp(fl, "-I") && f + 1 < tu->nflags) d = tu->flags[++f];
                if (!d) continue;
                if (ndirs == dcap) {
                    dcap = dcap ? dcap * 2 : 8;
                    dirs = (char **)realloc(dirs, dcap * sizeof(char *));
                    if (!dirs) exit(1);
                }
                dirs[ndirs++] = (char *)d;
            }
        }
        for (size_t di = 0; di < ndirs && !decided; di++) {
            char *cand = dirs[di][0] ? headjoin(dirs[di], hdr) : xstrdup(hdr);
            char *fs = cand[0] == '/' ? xstrdup(cand) : headjoin(srcdir, cand);
            struct stat st;
            if (stat(fs, &st) == 0 && S_ISREG(st.st_mode)) {
                decided = 1;
                if (header_is_guarded(fs)) {
                    const char *rel = cand;
                    size_t sl = strlen(srcdir);
                    if (cand[0] == '/' && !strncmp(cand, srcdir, sl) && cand[sl] == '/')
                        rel = cand + sl + 1;
                    else if (!strncmp(rel, "./", 2))
                        rel += 2;
                    result = xstrdup(rel);
                }
            }
            free(cand);
            free(fs);
        }
        if (pass == 0) free(dirs[0]);
        free(dirs);
    }
    return result;
}
static int prefix_eq(const char *a, const char *b) {
    if (!a || !b) return a == b;
    return !strcmp(a, b);
}

/* Returns number of TUs compiled by template workers (outputs present). */
static size_t run_template_groups(const char *srcdir, const char *cfabric_path,
                                  int jobs, time_t autoconf_mtime) {
#ifdef _WIN32
    /* Batch-template workers need fork+exec with stdin job files; the
     * per-TU pool below handles every TU sequentially on Windows. */
    (void)srcdir;
    (void)cfabric_path;
    (void)jobs;
    (void)autoconf_mtime;
    return 0;
#else
    /* Default on since stage 2c (common leading-include prefix
     * sharing): measured -j1 compile-tus 49.4s -> 44.1s and -j32 wall
     * 9.12s -> 8.84s with objects byte-identical to per-TU compiles.
     * Set CFPKG_BATCH_TEMPLATE=0 to force the regular per-TU pool. */
    const char *gate = getenv("CFPKG_BATCH_TEMPLATE");
    if (gate && !strcmp(gate, "0")) return 0;
    TU **stale = NULL;
    char **prefixes = NULL;
    size_t nstale = 0, stale_cap = 0;
    for (size_t i = 0; i < g_tu_count; i++) {
        if (tu_is_fresh(srcdir, &g_tus[i], autoconf_mtime)) continue;
        if (nstale == stale_cap) {
            stale_cap = stale_cap ? stale_cap * 2 : 256;
            stale = (TU **)realloc(stale, stale_cap * sizeof(*stale));
            if (!stale) exit(1);
        }
        stale[nstale++] = &g_tus[i];
    }
    if (nstale < 3) { free(stale); return 0; }
    prefixes = (char **)calloc(nstale, sizeof(char *));
    if (!prefixes) exit(1);
    for (size_t i = 0; i < nstale; i++)
        prefixes[i] = tu_leading_include(srcdir, stale[i]);
    TGroup *groups = NULL;
    size_t ngroups = 0, groups_cap = 0;
    for (size_t i = 0; i < nstale; i++) {
        size_t g;
        for (g = 0; g < ngroups; g++)
            if (groups[g].n && prefix_eq(groups[g].prefix, prefixes[i]) &&
                tu_same_signature(groups[g].tus[0], stale[i])) break;
        if (g == ngroups) {
            if (ngroups == groups_cap) {
                groups_cap = groups_cap ? groups_cap * 2 : 16;
                groups = (TGroup *)realloc(groups, groups_cap * sizeof(*groups));
                if (!groups) exit(1);
            }
            memset(&groups[g], 0, sizeof(groups[g]));
            groups[g].prefix = prefixes[i];
            ngroups++;
        }
        TGroup *gr = &groups[g];
        if (gr->n == gr->cap) {
            gr->cap = gr->cap ? gr->cap * 2 : 16;
            gr->tus = (TU **)realloc(gr->tus, gr->cap * sizeof(*gr->tus));
            if (!gr->tus) exit(1);
        }
        gr->tus[gr->n++] = stale[i];
    }
    /* Prefix groups too small to amortize a template build merge into
     * the signature-only group (if any) for plain template sharing. */
    for (size_t g = 0; g < ngroups; g++) {
        if (!groups[g].prefix || groups[g].n >= 3) continue;
        size_t h;
        for (h = 0; h < ngroups; h++)
            if (h != g && groups[h].n && !groups[h].prefix &&
                tu_same_signature(groups[h].tus[0], groups[g].tus[0])) break;
        if (h == ngroups) {
            if (ngroups == groups_cap) {
                groups_cap = groups_cap ? groups_cap * 2 : 16;
                groups = (TGroup *)realloc(groups, groups_cap * sizeof(*groups));
                if (!groups) exit(1);
            }
            memset(&groups[h], 0, sizeof(groups[h]));
            ngroups++;
        }
        for (size_t k = 0; k < groups[g].n; k++) {
            if (groups[h].n == groups[h].cap) {
                groups[h].cap = groups[h].cap ? groups[h].cap * 2 : 16;
                groups[h].tus = (TU **)realloc(groups[h].tus, groups[h].cap * sizeof(TU *));
                if (!groups[h].tus) exit(1);
            }
            groups[h].tus[groups[h].n++] = groups[g].tus[k];
        }
        groups[g].n = 0;
    }
    free(stale);
    if (getenv("CFPKG_KERNEL_DEBUG")) {
        size_t with_prefix = 0, prefix_groups = 0;
        for (size_t g = 0; g < ngroups; g++)
            if (groups[g].prefix) { prefix_groups++; with_prefix += groups[g].n; }
        fprintf(stderr, "cfpkg kernel: template groups %zu, prefix groups %zu covering %zu TUs\n",
                ngroups, prefix_groups, with_prefix);
    }
    char dotdir[CFPKG_PATH_MAX];
    if ((size_t)snprintf(dotdir, sizeof(dotdir), "%s/.cfbatch", srcdir) >= sizeof(dotdir)) goto out;
    mkdir(dotdir, 0777);
    char dummy_c[sizeof(dotdir) + sizeof("/empty.c")], dummy_o[sizeof(dotdir) + sizeof("/dummy.o")];
    snprintf(dummy_c, sizeof(dummy_c), "%s/empty.c", dotdir);
    snprintf(dummy_o, sizeof(dummy_o), "%s/dummy.o", dotdir);
    {
        FILE *f = fopen(dummy_c, "w");
        if (!f) goto out;
        fclose(f);
    }
    /* Split large groups into chunks so template workers parallelize
     * (one worker per chunk; ~2 chunks per job slot). */
    {
        TGroup *chunks = NULL;
        size_t nchunks = 0, chunks_cap = 0;
        /* At -j1 one chunk per group: each extra chunk pays a full
         * template build for no parallelism gain. */
        int target = jobs > 1 ? jobs * 2 : 1;
        for (size_t g = 0; g < ngroups; g++) {
            TGroup *gr = &groups[g];
            if (gr->n < 3) continue;
            size_t csz = (gr->n + (size_t)target - 1) / (size_t)target;
            if (csz < 4) csz = 4;
            for (size_t off = 0; off < gr->n; off += csz) {
                if (nchunks == chunks_cap) {
                    chunks_cap = chunks_cap ? chunks_cap * 2 : 32;
                    chunks = (TGroup *)realloc(chunks, chunks_cap * sizeof(*chunks));
                    if (!chunks) exit(1);
                }
                size_t cn = gr->n - off > csz ? csz : gr->n - off;
                chunks[nchunks].tus = (TU **)malloc(cn * sizeof(TU *));
                if (!chunks[nchunks].tus) exit(1);
                memcpy(chunks[nchunks].tus, gr->tus + off, cn * sizeof(TU *));
                chunks[nchunks].n = cn;
                chunks[nchunks].cap = cn;
                chunks[nchunks].prefix = gr->prefix;
                nchunks++;
            }
        }
        /* Replace group list with chunk list for the scheduler below. */
        for (size_t g = 0; g < ngroups; g++) free(groups[g].tus);
        free(groups);
        groups = chunks;
        ngroups = nchunks;
    }
    {
        typedef struct { pid_t pid; size_t group; } WRun;
        WRun *running = (WRun *)calloc((size_t)jobs, sizeof(WRun));
        if (!running) exit(1);
        int n_running = 0;
        size_t done_tus = 0;
        size_t next_group = 0;
        while (next_group < ngroups || n_running > 0) {
            while (next_group < ngroups && n_running < jobs) {
                TGroup *gr = &groups[next_group];
                if (gr->n < 3) { next_group++; continue; }
                char jobs_path[sizeof(dotdir) + sizeof("/group_.tsv") + 3 * sizeof(size_t)];
                snprintf(jobs_path, sizeof(jobs_path), "%s/group_%zu.tsv", dotdir, next_group);
                FILE *jf = fopen(jobs_path, "w");
                if (!jf) { next_group++; continue; }
                for (size_t i = 0; i < gr->n; i++) {
                    TU *tu = gr->tus[i];
                    fprintf(jf, "%s\t%s", tu->src, tu->obj);
                    for (int f = 0; f < tu->nflags; f++)
                        if (!strncmp(tu->flags[f], "-D", 2) && strcmp(tu->flags[f], "-D__KERNEL__"))
                            fprintf(jf, "\t%s", tu->flags[f] + 2);
                    fprintf(jf, "\n");
                }
                fclose(jf);
                char **targv = (char **)malloc((size_t)(gr->tus[0]->nflags + 32) * sizeof(char *));
                if (!targv) exit(1);
                int ta = 0;
                targv[ta++] = (char *)cfabric_path;
                targv[ta++] = "--arch=x64";
                targv[ta++] = "--target=x86_64-linux";
                targv[ta++] = "--grow-buffers";
                targv[ta++] = "-D__GNUC__=14";
                targv[ta++] = "-D__GNUC_MINOR__=2";
                targv[ta++] = "-D__GNUC_PATCHLEVEL__=0";
                targv[ta++] = "--batch-template";
                int has_kernel_define = 0;
                for (int f = 0; f < gr->tus[0]->nflags; f++) {
                    if (!strcmp(gr->tus[0]->flags[f], "-D__KERNEL__")) has_kernel_define = 1;
                    if (strncmp(gr->tus[0]->flags[f], "-D", 2))
                        targv[ta++] = gr->tus[0]->flags[f];
                }
                if (has_kernel_define) targv[ta++] = "-D__KERNEL__";
                if (gr->prefix) {
                    targv[ta++] = "--batch-template-include";
                    targv[ta++] = (char *)gr->prefix;
                }
                targv[ta++] = "-c";
                targv[ta++] = "-o";
                targv[ta++] = dummy_o;
                targv[ta++] = dummy_c;
                targv[ta] = NULL;
                pid_t pid = fork();
                if (pid == 0) {
                    if (chdir(srcdir) != 0) _exit(127);
                    int fd = open(jobs_path, O_RDONLY);
                    if (fd < 0) _exit(127);
                    dup2(fd, 0);
                    execv(cfabric_path, targv);
                    _exit(127);
                }
                free(targv);
                if (pid < 0) { next_group++; continue; }
                running[n_running].pid = pid;
                running[n_running].group = next_group;
                n_running++;
                next_group++;
            }
            if (n_running > 0) {
                int status = 0;
                pid_t done_pid;
                while ((done_pid = waitpid(-1, &status, 0)) < 0 && errno == EINTR) {}
                if (done_pid > 0) {
                    for (int j = 0; j < n_running; j++) {
                        if (running[j].pid == done_pid) {
                            TGroup *gr = &groups[running[j].group];
                            int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
                            for (size_t i = 0; i < gr->n; i++) {
                                char obj_path[CFPKG_PATH_MAX];
                                struct stat st;
                                snprintf(obj_path, sizeof(obj_path), "%s/%s", srcdir, gr->tus[i]->obj);
                                if (ok && stat(obj_path, &st) == 0) {
                                    done_tus++;
                                } else {
                                    unlink(obj_path);
                                }
                            }
                            running[j] = running[n_running - 1];
                            n_running--;
                            break;
                        }
                    }
                }
            }
        }
        free(running);
        for (size_t g = 0; g < ngroups; g++) free(groups[g].tus);
        free(groups);
        for (size_t i = 0; i < nstale; i++) free(prefixes[i]);
        free(prefixes);
        if (done_tus)
            fprintf(stderr, "cfpkg kernel: template batch compiled %zu TUs\n", done_tus);
        return done_tus;
    }
out:
    for (size_t g = 0; g < ngroups; g++) free(groups[g].tus);
    free(groups);
    if (prefixes) {
        for (size_t i = 0; i < nstale; i++) free(prefixes[i]);
        free(prefixes);
    }
    return 0;
#endif /* !_WIN32 */
}


static int kernel_linux_build(int argc, char **argv, int first) {
    const char *srcdir = NULL;
    int dry_run = 0;
    int jobs = 1;
    for (int i = first; i < argc; i++) {
        if (!strcmp(argv[i], "--dry-run")) {
            dry_run = 1;
        } else if (!strncmp(argv[i], "-j", 2) && argv[i][2]) {
            jobs = atoi(argv[i] + 2);
        } else if (!strcmp(argv[i], "-j") && i + 1 < argc) {
            jobs = atoi(argv[++i]);
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "cfpkg kernel: unknown build option '%s'\n", argv[i]);
            return 2;
        } else if (!srcdir) {
            srcdir = argv[i];
        } else {
            fprintf(stderr, "cfpkg kernel: unexpected argument '%s'\n", argv[i]);
            return 2;
        }
    }
    if (!srcdir || jobs < 1) {
        fprintf(stderr,
                "usage: cfpkg kernel linux build [--dry-run] [-jN] <srcdir>\n");
        return 2;
    }
    g_srcdir = srcdir;
    g_argv0 = argv[0];
    g_kern_timing = getenv("CFPKG_KERNEL_TIMING") != NULL;
#ifdef _WIN32
    if (!getenv("CFABRIC_GCC_VERSION")) _putenv_s("CFABRIC_GCC_VERSION", "14.2.0");
#else
    setenv("CFABRIC_GCC_VERSION", "14.2.0", 0);
#endif

    /* config vars from .config (y/m only, as make sees them via auto.conf) */
    {
        char path[CFPKG_PATH_MAX];
        char error[512];
        char *data = NULL;
        size_t length = 0;
        snprintf(path, sizeof(path), "%s/.config", srcdir);
        if (cfpkg_read_file(path, &data, &length, error, sizeof(error)) != 0) {
            fprintf(stderr, "cfpkg kernel: %s\n", error);
            return 1;
        }
        char *cursor = data;
        char *end = data + length;
        while (cursor < end) {
            char *line_end = memchr(cursor, '\n', (size_t)(end - cursor));
            size_t len = line_end ? (size_t)(line_end - cursor) : (size_t)(end - cursor);
            char *line = xstrndup(cursor, len);
            cursor = line_end ? line_end + 1 : end;
            if (!strncmp(line, "CONFIG_", 7)) {
                char *eq = strchr(line, '=');
                if (eq && (!strcmp(eq + 1, "y") || !strcmp(eq + 1, "m"))) {
                    *eq = '\0';
                    mv_set_raw(line, eq + 1, 1);
                }
            }
            free(line);
        }
        free(data);
    }
    mv_set_raw("ARCH", "x86_64", 1);
    mv_set_raw("SRCARCH", "x86", 1);
    mv_set_raw("SUBARCH", "x86", 1);
    mv_set_raw("srctree", ".", 1);
    {
        char *config_text = NULL;
        size_t config_len = 0;
        char path[CFPKG_PATH_MAX];
        char error[512];
        snprintf(path, sizeof(path), "%s/Makefile", srcdir);
        char version[64] = "";
        if (cfpkg_read_file(path, &config_text, &config_len, error, sizeof(error)) == 0) {
            char major[16] = "", minor[16] = "", patch[16] = "", extra[32] = "";
            makefile_var(config_text, "VERSION", major, sizeof(major));
            makefile_var(config_text, "PATCHLEVEL", minor, sizeof(minor));
            makefile_var(config_text, "SUBLEVEL", patch, sizeof(patch));
            makefile_var(config_text, "EXTRAVERSION", extra, sizeof(extra));
            snprintf(version, sizeof(version), "%s.%s.%s%s", major, minor, patch, extra);
            free(config_text);
        }
        mv_set_raw("KERNELVERSION", version, 1);
    }
    if (!mv_find("CONFIG_X86_64")) {
        fprintf(stderr, "cfpkg kernel: only x86_64 kernel builds are supported so far\n");
        return 1;
    }
    /* arch/x86/Makefile assignments (libs-y, drivers-y/m, core-y, BITS) */
    {
        char path[CFPKG_PATH_MAX];
        char error[512];
        char *data = NULL;
        size_t length = 0;
        snprintf(path, sizeof(path), "%s/arch/x86/Makefile", srcdir);
        if (cfpkg_read_file(path, &data, &length, error, sizeof(error)) != 0) {
            fprintf(stderr, "cfpkg kernel: %s\n", error);
            return 1;
        }
        process_make_lines(data);
        free(data);
        Buf arch_lib = {0};
        char *libs = mv_get("libs-y", 0);
        int nw = 0;
        char **words = split_words(libs, &nw);
        buf_puts(&arch_lib, "lib/ ");
        for (int i = 0; i < nw; i++) {
            size_t len = strlen(words[i]);
            if (len && words[i][len - 1] == '/') {
                buf_puts(&arch_lib, words[i]);
                buf_puts(&arch_lib, " ");
            }
        }
        free_words(words, nw);
        free(libs);
        buf_put(&arch_lib, "", 1);
        mv_set_raw("ARCH_LIB", (const char *)arch_lib.data, 1);
        free(arch_lib.data);
        char *drivers = mv_get("drivers-y", 0);
        char *drivers_m = mv_get("drivers-m", 0);
        Buf arch_drivers = {0};
        buf_puts(&arch_drivers, drivers);
        buf_puts(&arch_drivers, " ");
        buf_puts(&arch_drivers, drivers_m);
        buf_put(&arch_drivers, "", 1);
        mv_set_raw("ARCH_DRIVERS", (const char *)arch_drivers.data, 1);
        free(arch_drivers.data);
        free(drivers);
        free(drivers_m);
        char *core = mv_get("core-y", 0);
        mv_set_raw("ARCH_CORE", core, 1);
        free(core);
        if (!mv_find("BITS")) mv_set_raw("BITS", "64", 1);
        /* drop arch-Makefile-local vars except the kept globals */
        for (size_t i = 0; i < g_mvar_count;) {
            if (!var_is_kept_global(g_mvars[i].name)) {
                free(g_mvars[i].name);
                free(g_mvars[i].value);
                g_mvars[i] = g_mvars[g_mvar_count - 1];
                g_mvar_count--;
            } else {
                i++;
            }
        }
    }

    kern_phase_begin("enumerate");
    walk_build_dir("");
    kern_phase_end();
    char *cfabric_path = NULL;
    if (!dry_run) {
        kern_phase_begin("config");
        int config_rc = kernel_linux_config(srcdir);
        kern_phase_end();
        if (config_rc != 0) return 1;
        kern_phase_begin("headers");
        int headers_rc = gen_kernel_headers(srcdir, jobs);
        kern_phase_end();
        if (headers_rc != 0) return 1;
        {
            char error[512];
            cfabric_path = cfpkg_find_cfabric(NULL, argv[0], error, sizeof(error));
            if (!cfabric_path) {
                fprintf(stderr, "cfpkg kernel: %s\n", error);
                return 1;
            }
            char resolved[CFPKG_PATH_MAX];
#ifdef _WIN32
            {
                extern unsigned long GetFullPathNameA(const char *, unsigned long, char *,
                                                      char **);
                if (GetFullPathNameA(cfabric_path, sizeof(resolved), resolved, NULL) > 0) {
                    free(cfabric_path);
                    cfabric_path = xstrdup(resolved);
                }
            }
#else
            if (realpath(cfabric_path, resolved)) {
                free(cfabric_path);
                cfabric_path = xstrdup(resolved);
            }
#endif
        }
        kern_phase_begin("vdso-image");
        {
            int vdso_rc = kernel_gen_vdso_image(srcdir, cfabric_path);
            kern_phase_end();
            if (vdso_rc != 0) {
                free(cfabric_path);
                return 1;
            }
        }
        kern_phase_begin("realmode");
        {
            int rm_rc = kernel_gen_realmode_image(srcdir);
            kern_phase_end();
            if (rm_rc != 0) {
                free(cfabric_path);
                return 1;
            }
        }
    }
    kern_phase_begin("collect-tus");
    build_collect_tus();
    kern_phase_end();

    if (dry_run) {
        for (size_t i = 0; i < g_tu_count; i++) {
            printf("CF %s -> %s", g_tus[i].src, g_tus[i].obj);
            for (int f = 0; f < g_tus[i].nflags; f++) printf(" %s", g_tus[i].flags[f]);
            printf("\n");
        }
        for (size_t i = 0; i < g_asm_count; i++)
            printf("AS %s -> %s\n", g_asm_tus[i].src, g_asm_tus[i].obj);
        fprintf(stderr, "cfpkg kernel: %zu C TUs, %zu asm TUs, %zu dirs\n",
                g_tu_count, g_asm_count, g_dir_count);
        return 0;
    }
    /* ---- execution: compile every TU, then ld -r composites ---- */
    {
        /* init/version-timestamp.o: built by an explicit rule at link
         * time (not in obj-y), with the final utsversion.h forced in. */
        {
            TU extra;
            memset(&extra, 0, sizeof(extra));
            extra.src = xstrdup("init/version-timestamp.c");
            extra.obj = xstrdup("init/version-timestamp.o");
            for (size_t i = 0; i < X86_BASE_FLAGS_COUNT; i++)
                tu_add_flag(&extra, g_x86_base_flags[i]);
            tu_add_flag(&extra, "-O2");
            tu_add_flag(&extra, "-include");
            tu_add_flag(&extra, "include/generated/utsversion.h");
            tu_add_flag(&extra, "-DKBUILD_MODFILE=\"init/version-timestamp\"");
            tu_add_flag(&extra, "-DKBUILD_BASENAME=\"version_timestamp\"");
            tu_add_flag(&extra, "-DKBUILD_MODNAME=\"version_timestamp\"");
            tu_add_flag(&extra, "-D__KBUILD_MODNAME=kmod_version_timestamp");
            tu_push(&g_tus, &g_tu_count, &g_tu_cap, &extra);
        }
        kern_phase_begin("compile-tus");
        struct stat autoconf_st;
        time_t autoconf_mtime = 0;
        {
            char path[CFPKG_PATH_MAX];
            snprintf(path, sizeof(path), "%s/include/generated/autoconf.h", srcdir);
            if (stat(path, &autoconf_st) == 0) autoconf_mtime = autoconf_st.st_mtime;
        }
        size_t template_done = run_template_groups(srcdir, cfabric_path, jobs, autoconf_mtime);
        typedef struct {
            pid_t pid;
            const char *src;
        } Job;
        Job *running = (Job *)calloc((size_t)jobs, sizeof(Job));
        if (!running) exit(1);
        int n_running = 0;
        int failures = 0;
        size_t built = template_done, skipped = 0;
        size_t total = g_tu_count + g_asm_count;
        for (size_t idx = 0; idx < total; idx++) {
            int is_asm = idx >= g_tu_count;
            TU *tu = is_asm ? &g_asm_tus[idx - g_tu_count] : &g_tus[idx];
            /* freshness: skip when obj is at least as new as src+autoconf */
            {
                char obj_path[CFPKG_PATH_MAX];
                char src_path[CFPKG_PATH_MAX];
                struct stat obj_st, src_st;
                snprintf(obj_path, sizeof(obj_path), "%s/%s", srcdir, tu->obj);
                snprintf(src_path, sizeof(src_path), "%s/%s", srcdir, tu->src);
                if (stat(obj_path, &obj_st) == 0 && stat(src_path, &src_st) == 0 &&
                    obj_st.st_mtime >= src_st.st_mtime &&
                    obj_st.st_mtime >= autoconf_mtime) {
                    skipped++;
                    continue;
                }
            }
            if (is_asm) {
                /* standalone .S via cfabric -E + assembler (serial; the
                 * fork pool below only handles C TUs) */
                char tmps[CFPKG_PATH_MAX];
                {
                    const char *slash = strrchr(tu->src, '/');
                    const char *base = slash ? slash + 1 : tu->src;
                    char stem[CFPKG_PATH_MAX];
                    snprintf(stem, sizeof(stem), "%s", base);
                    size_t sl = strlen(stem);
                    if (sl > 2 && !strcmp(stem + sl - 2, ".S")) stem[sl - 2] = '\0';
                    if (slash)
                        snprintf(tmps, sizeof(tmps), "%.*s/.cfpkg-%s.s", (int)(slash - tu->src), tu->src, stem);
                    else
                        snprintf(tmps, sizeof(tmps), ".cfpkg-%s.s", stem);
                }
                char *argv[96];
                int argc = 0;
                argv[argc++] = cfabric_path;
                argv[argc++] = "--arch=x64";
                argv[argc++] = "--target=x86_64-linux";
                argv[argc++] = "--grow-buffers";
                argv[argc++] = "-E";
                argv[argc++] = "-P";
                argv[argc++] = "-D__GNUC__=14";
                argv[argc++] = "-D__GNUC_MINOR__=2";
                argv[argc++] = "-D__GNUC_PATCHLEVEL__=0";
                for (int f = 0; f < tu->nflags; f++) {
                    if (!strncmp(tu->flags[f], "-Wa,", 4)) continue;
                    if (argc < 90) argv[argc++] = tu->flags[f];
                }
                argv[argc++] = tu->src;
                argv[argc] = NULL;
                if (run_in_dir_capture(argv, srcdir, tmps) != 0) {
                    fprintf(stderr, "cfpkg kernel: FAILED %s\n", tu->src);
                    failures++;
                    built++;
                    continue;
                }
                argc = 0;
                argv[argc++] = cfabric_path;
                argv[argc++] = "--arch=x64";
                argv[argc++] = "--target=x86_64-linux";
                argv[argc++] = "--grow-buffers";
                argv[argc++] = "-c";
                argv[argc++] = tmps;
                argv[argc++] = "-o";
                argv[argc++] = tu->obj;
                argv[argc] = NULL;
                if (run_in_dir(argv, srcdir) != 0) {
                    fprintf(stderr, "cfpkg kernel: FAILED %s\n", tu->src);
                    failures++;
                }
                remove(tmps);
                built++;
                continue;
            }
#ifndef _WIN32
            while (n_running >= jobs) {
                int status = 0;
                pid_t done = waitpid(-1, &status, 0);
                if (done < 0) break;
                for (int j = 0; j < n_running; j++) {
                    if (running[j].pid == done) {
                        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                            fprintf(stderr, "cfpkg kernel: FAILED %s\n", running[j].src);
                            failures++;
                        }
                        running[j] = running[n_running - 1];
                        n_running--;
                        break;
                    }
                }
            }
#endif /* !_WIN32 */
            char **cargv = (char **)malloc((size_t)(tu->nflags + 16) * sizeof(char *));
            if (!cargv) exit(1);
            int cargc = 0;
            cargv[cargc++] = cfabric_path;
            cargv[cargc++] = "--arch=x64";
            cargv[cargc++] = "--target=x86_64-linux";
            cargv[cargc++] = "--grow-buffers";
            cargv[cargc++] = "-D__GNUC__=14";
            cargv[cargc++] = "-D__GNUC_MINOR__=2";
            cargv[cargc++] = "-D__GNUC_PATCHLEVEL__=0";
            for (int f = 0; f < tu->nflags; f++) cargv[cargc++] = tu->flags[f];
            cargv[cargc++] = "-c";
            cargv[cargc++] = tu->src;
            cargv[cargc++] = "-o";
            cargv[cargc++] = tu->obj;
            cargv[cargc] = NULL;
#ifdef _WIN32
            /* Sequential spawn fallback (no fork pool on Windows). */
            {
                char saved_cwd[CFPKG_PATH_MAX];
                int have_saved = _getcwd(saved_cwd, (int)sizeof(saved_cwd)) != NULL;
                int crc = 127;
                if (_chdir(srcdir) == 0) {
                    intptr_t src_rc = _spawnvp(P_WAIT, cargv[0], cargv);
                    crc = src_rc < 0 ? 127 : (int)src_rc;
                }
                if (have_saved) _chdir(saved_cwd);
                if (crc != 0) {
                    fprintf(stderr, "cfpkg kernel: FAILED %s\n", tu->src);
                    failures++;
                }
                free(cargv);
                built++;
                continue;
            }
#else
            pid_t pid = fork();
            if (pid < 0) {
                fprintf(stderr, "cfpkg kernel: fork failed: %s\n", strerror(errno));
                failures++;
                free(cargv);
                continue;
            }
            if (pid == 0) {
                if (chdir(srcdir) != 0) _exit(127);
                execv(cfabric_path, cargv);
                _exit(127);
            }
            free(cargv);
            running[n_running].pid = pid;
            running[n_running].src = tu->src;
            n_running++;
            built++;
#endif /* !_WIN32 */
        }
#ifndef _WIN32
        while (n_running > 0) {
            int status = 0;
            pid_t done = waitpid(-1, &status, 0);
            if (done < 0) break;
            for (int j = 0; j < n_running; j++) {
                if (running[j].pid == done) {
                    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                        fprintf(stderr, "cfpkg kernel: FAILED %s\n", running[j].src);
                        failures++;
                    }
                    running[j] = running[n_running - 1];
                    n_running--;
                    break;
                }
            }
        }
#endif /* !_WIN32 */
        free(running);
        kern_phase_end();
        fprintf(stderr, "cfpkg kernel: compiled %zu TUs (%zu skipped up-to-date, %d failed)\n",
                built, skipped, failures);
        if (failures) {
            free(cfabric_path);
            return 1;
        }
        kern_phase_begin("composites");
        /* composites: partial-link constituents into the composite object
         * (internal ld-r; no external GNU ld) */
        for (size_t i = 0; i < g_tu_count; i++) {
            if (!g_tus[i].comp_obj) continue;
            int first = 1;
            for (size_t j = 0; j < i; j++)
                if (g_tus[j].comp_obj && !strcmp(g_tus[j].comp_obj, g_tus[i].comp_obj)) first = 0;
            if (!first) continue;
            const char **lin = (const char **)malloc((g_tu_count + 4) * sizeof(char *));
            char **labs = (char **)malloc((g_tu_count + 4) * sizeof(char *));
            if (!lin || !labs) exit(1);
            int lcount = 0;
            char out_path[CFPKG_PATH_MAX];
            snprintf(out_path, sizeof(out_path), "%s/%s", srcdir, g_tus[i].comp_obj);
            for (size_t j = 0; j < g_tu_count; j++) {
                if (g_tus[j].comp_obj && !strcmp(g_tus[j].comp_obj, g_tus[i].comp_obj)) {
                    Buf joined = {0};
                    buf_puts(&joined, srcdir);
                    buf_puts(&joined, "/");
                    buf_puts(&joined, g_tus[j].obj);
                    buf_put(&joined, "", 1);
                    labs[lcount] = (char *)joined.data;
                    lin[lcount] = labs[lcount];
                    lcount++;
                }
            }
            for (size_t j = 0; j < g_asm_count; j++) {
                if (g_asm_tus[j].comp_obj && !strcmp(g_asm_tus[j].comp_obj, g_tus[i].comp_obj)) {
                    Buf joined = {0};
                    buf_puts(&joined, srcdir);
                    buf_puts(&joined, "/");
                    buf_puts(&joined, g_asm_tus[j].obj);
                    buf_put(&joined, "", 1);
                    labs[lcount] = (char *)joined.data;
                    lin[lcount] = labs[lcount];
                    lcount++;
                }
            }
            int rc = elf_partial_link(lin, lcount, out_path);
            for (int k = 0; k < lcount; k++) free(labs[k]);
            free(labs);
            free(lin);
            if (rc != 0) {
                fprintf(stderr, "cfpkg kernel: ld -r failed for %s\n", g_tus[i].comp_obj);
                free(cfabric_path);
                return 1;
            }
        }
        kern_phase_end();
        kern_phase_begin("link");
        int link_rc = kernel_linux_link(srcdir, cfabric_path);
        kern_phase_end();
        if (link_rc != 0) {
            free(cfabric_path);
            return 1;
        }
        free(cfabric_path);
        fprintf(stderr,
                "cfpkg kernel: bzImage built\n");
        return 0;
    }
}

/* ------------------------------------------------------------------ */

static void kernel_usage(void) {
    fprintf(stderr,
            "usage: cfpkg kernel linux config <srcdir>\n"
            "       cfpkg kernel linux build [--dry-run] [-jN] <srcdir>\n"
            "       cfpkg kernel microkernel list [srcdir]\n"
            "       cfpkg kernel microkernel build [--arch=NAME ...] [--release] [--dry-run] [-jN] [--cfabric PATH] [srcdir]\n"
            "       cfpkg kernel microkernel test [--arch=NAME ...] [--release] [--dry-run] [-jN] [--timeout=S] [--require-all] [--cfabric PATH] [srcdir]\n"
            "       cfpkg kernel microkernel run <arch> [--release] [--cfabric PATH] [srcdir]\n"
            "       cfpkg kernel tool ar <out.a> <obj>...\n"
            "       cfpkg kernel tool objcopy-binary <in> <out> [section ...]\n"
            "       cfpkg kernel tool objcopy-strip <in> <out> [-S] [-R <section>]...\n"
            "       cfpkg kernel tool inat-tables <srcdir>\n"
            "       cfpkg kernel tool crc32table <srcdir>\n"
            "       cfpkg kernel tool offsets-probe <srcdir> <src> <guard> <out>\n"
            "       cfpkg kernel tool ld-r <out> <in>...\n"
            "       cfpkg kernel tool capflags <srcdir>\n"
            "       cfpkg kernel tool cpustr <srcdir>\n"
            "       cfpkg kernel tool relocs [--realmode] <in> <out>\n"
            "       cfpkg kernel tool gzip <in> <out>\n"
            "       cfpkg kernel tool mkpiggy <piggy.gz> <out.S>\n");
}

int cfpkg_cmd_kernel(int argc, char **argv) {
    g_argv0 = argv[0];
    if (argc < 4) {
        kernel_usage();
        return 2;
    }
    if (!strcmp(argv[2], "linux")) {
        if (!strcmp(argv[3], "config") && argc == 5) return kernel_linux_config(argv[4]);
        if (!strcmp(argv[3], "build") && argc >= 5) return kernel_linux_build(argc, argv, 4);
        kernel_usage();
        return 2;
    }
    if (!strcmp(argv[2], "microkernel"))
        return cfpkg_cmd_kernel_microkernel(argc, argv);
    if (!strcmp(argv[2], "tool")) {
        if (argc < 5) {
            kernel_usage();
            return 2;
        }
        if (!strcmp(argv[3], "ar") && argc >= 6) return kernel_tool_ar(argc, argv, 4);
        if (!strcmp(argv[3], "objcopy-binary") && argc >= 6)
            return kernel_tool_objcopy_binary(argc, argv, 4);
        if (!strcmp(argv[3], "objcopy-strip") && argc >= 6)
            return kernel_tool_objcopy_strip(argc, argv, 4);
        if (!strcmp(argv[3], "inat-tables") && argc == 5)
            return gen_inat_tables(argv[4]) == 0 ? 0 : 1;
        if (!strcmp(argv[3], "crc32table") && argc == 5)
            return gen_crc32table_h(argv[4]) == 0 ? 0 : 1;
        if (!strcmp(argv[3], "offsets-probe") && argc == 8)
            return gen_offsets_via_probe(argv[4], argv[5], argv[6], argv[7]) == 0 ? 0 : 1;
        if (!strcmp(argv[3], "ld-r") && argc >= 6)
            return kernel_tool_ld_r(argc, argv, 4);
        if (!strcmp(argv[3], "ld") && argc >= 5)
            return kernel_tool_ld(argc, argv, 4);
        if (!strcmp(argv[3], "capflags") && argc == 5)
            return gen_capflags(argv[4]) == 0 ? 0 : 1;
        if (!strcmp(argv[3], "cpustr") && argc == 5)
            return gen_cpustr(argv[4]) == 0 ? 0 : 1;
        if (!strcmp(argv[3], "relocs") && (argc == 6 || argc == 7))
            return kernel_tool_relocs(argc, argv, 4);
        if (!strcmp(argv[3], "gzip") && argc == 6) return kernel_tool_gzip(argc, argv, 4);
        if (!strcmp(argv[3], "mkpiggy") && argc == 6) return kernel_tool_mkpiggy(argc, argv, 4);
        kernel_usage();
        return 2;
    }
    kernel_usage();
    return 2;
}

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
 *   kernel tool gzip <in> <out>           fixed-Huffman gzip stream
 *   kernel tool mkpiggy <piggy.gz> <out.S>
 *
 * The ar/objcopy/gzip/mkpiggy tools replace the external binutils
 * helpers the kernel image pipeline shells out to (built-in.a
 * archives, vmlinux.bin extraction, boot payload compression), so
 * the only external tools a cfpkg kernel build needs are the
 * compiler and the final ld link. */
#include "kernel.h"
#include "util.h"

#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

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
}

static uint64_t tc_gcd(uint64_t a, uint64_t b) {
    while (b) {
        uint64_t t = b;
        b = a % b;
        a = t;
    }
    return a;
}

static uint64_t tc_fmul(unsigned shift, uint64_t n, uint64_t d) {
    return (uint64_t)((((unsigned __int128)1 << shift) * n + d - 1) / d);
}

static uint64_t tc_fadj(unsigned shift, uint64_t n, uint64_t d) {
    uint64_t reduced = d / tc_gcd(n, d);
    return (uint64_t)(((unsigned __int128)1 << shift) * (reduced - 1) / reduced);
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

/* sed-offsets extraction from a .s file into a bounds/offsets header. */
static int gen_offsets_from_asm(const char *asm_path, const char *guard, Buf *out) {
    unsigned char *data = NULL;
    size_t length = 0;
    if (read_whole(asm_path, &data, &length) != 0) return -1;
    char line[256];
    snprintf(line, sizeof(line), "#ifndef %s\n#define %s\n/*\n * DO NOT MODIFY.\n *\n * This file was generated by Kbuild\n */\n\n", guard, guard);
    buf_puts(out, line);
    char *cursor = (char *)data;
    char *end = cursor + length;
    while (cursor < end) {
        char *line_end = memchr(cursor, '\n', (size_t)(end - cursor));
        size_t len = line_end ? (size_t)(line_end - cursor) : (size_t)(end - cursor);
        char *text = xstrndup(cursor, len);
        cursor = line_end ? line_end + 1 : end;
        char *p = text;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, ".ascii", 6)) {
            free(text);
            continue;
        }
        p += 6;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '"') {
            free(text);
            continue;
        }
        p++;
        char *close = strrchr(p, '"');
        if (!close) {
            free(text);
            continue;
        }
        *close = '\0';
        /* only -> entries are emitted */
        if (strncmp(p, "->", 2)) {
            free(text);
            continue;
        }
        if (p[2] == '#') {
            buf_puts(out, "/* ");
            buf_puts(out, p + 3);
            buf_puts(out, " */\n");
        } else {
            char *rest = p + 2;
            char *name_end = rest;
            while (*name_end && *name_end != ' ') name_end++;
            char *value_start = name_end;
            while (*value_start == ' ' || *value_start == '$' || *value_start == '#')
                value_start++;
            char *value_end = value_start;
            while (*value_end && *value_end != ' ') value_end++;
            if (*name_end == ' ' && *value_end == ' ' && *value_start && value_end != value_start) {
                char *name = xstrndup(rest, (size_t)(name_end - rest));
                char *value = xstrndup(value_start, (size_t)(value_end - value_start));
                snprintf(line, sizeof(line), "#define %s %s /* %s */\n", name, value, value_end + 1);
                buf_puts(out, line);
                free(name);
                free(value);
            } else {
                buf_puts(out, rest);
                buf_puts(out, "\n");
            }
        }
        free(text);
    }
    free(data);
    buf_puts(out, "\n#endif\n");
    return 0;
}

static int compile_asm_to(const char *srcdir, const char *src, const char *out_s) {
    char *argv[64];
    int argc = 0;
    argv[argc++] = "gcc";
    for (size_t i = 0; i < X86_BASE_FLAGS_COUNT; i++)
        argv[argc++] = (char *)g_x86_base_flags[i];
    argv[argc++] = "-O2";
    argv[argc++] = "-fno-PIE";
    argv[argc++] = "-S";
    argv[argc++] = (char *)src;
    argv[argc++] = "-o";
    argv[argc++] = (char *)out_s;
    argv[argc] = NULL;
    int rc = run_in_dir(argv, srcdir);
    if (rc != 0)
        fprintf(stderr, "cfpkg kernel: generating %s failed (gcc rc=%d)\n", out_s, rc);
    return rc == 0 ? 0 : -1;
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

static int gen_crc32table_h(const char *srcdir) {
    char *argv[16];
    int argc = 0;
    argv[argc++] = "gcc";
    argv[argc++] = "-O2";
    argv[argc++] = "-Ilib";
    argv[argc++] = "-o";
    argv[argc++] = "lib/gen_crc32table";
    argv[argc++] = "lib/gen_crc32table.c";
    argv[argc] = NULL;
    if (run_in_dir(argv, srcdir) != 0) {
        fprintf(stderr, "cfpkg kernel: building lib/gen_crc32table failed\n");
        return -1;
    }
    char *run_argv[2] = {"lib/gen_crc32table", NULL};
    return run_in_dir_capture(run_argv, srcdir, "lib/crc32table.h");
}

static int gen_inat_tables(const char *srcdir) {
    char *argv[8];
    int argc = 0;
    argv[argc++] = "awk";
    argv[argc++] = "-f";
    argv[argc++] = "arch/x86/tools/gen-insn-attr-x86.awk";
    argv[argc++] = "arch/x86/lib/x86-opcode-map.txt";
    argv[argc] = NULL;
    return run_in_dir_capture(argv, srcdir, "arch/x86/lib/inat-tables.c");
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

static int gen_vt_tables(const char *srcdir) {
    /* consolemap_deftbl.c via conmakehash hostprog (tree source) */
    {
        char *argv[16];
        int argc = 0;
        argv[argc++] = "gcc";
        argv[argc++] = "-O2";
        argv[argc++] = "-o";
        argv[argc++] = "drivers/tty/vt/conmakehash";
        argv[argc++] = "drivers/tty/vt/conmakehash.c";
        argv[argc] = NULL;
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: building conmakehash failed\n");
            return -1;
        }
        char *rargv[4];
        rargv[0] = "drivers/tty/vt/conmakehash";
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


static int gen_capflags(const char *srcdir) {
    char *argv[8];
    int argc = 0;
    argv[argc++] = "sh";
    argv[argc++] = "arch/x86/kernel/cpu/mkcapflags.sh";
    argv[argc++] = "arch/x86/kernel/cpu/capflags.c";
    argv[argc++] = "arch/x86/include/asm/cpufeatures.h";
    argv[argc++] = "arch/x86/include/asm/vmxfeatures.h";
    argv[argc] = NULL;
    if (run_in_dir(argv, srcdir) != 0) {
        fprintf(stderr, "cfpkg kernel: generating capflags.c failed\n");
        return -1;
    }
    return 0;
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

static int gen_bounds_h(const char *srcdir) {
    /* bounds.h / asm-offsets.h via gcc -S + sed-offsets extraction */
    if (compile_asm_to(srcdir, "kernel/bounds.c", "kernel/bounds.s") != 0) return -1;
    {
        Buf out = {0};
        char asm_path[CFPKG_PATH_MAX];
        snprintf(asm_path, sizeof(asm_path), "%s/kernel/bounds.s", srcdir);
        if (gen_offsets_from_asm(asm_path, "__LINUX_BOUNDS_H__", &out) != 0) {
            free(out.data);
            return -1;
        }
        int rc = write_generated(srcdir, "include/generated/bounds.h", out.data, out.len);
        free(out.data);
        if (rc != 0) return -1;
    }
    return 0;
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
    if (compile_asm_to(srcdir, "arch/x86/kernel/asm-offsets.c",
                       "arch/x86/kernel/asm-offsets.s") != 0)
        return -1;
    {
        Buf out = {0};
        char asm_path[CFPKG_PATH_MAX];
        snprintf(asm_path, sizeof(asm_path), "%s/arch/x86/kernel/asm-offsets.s", srcdir);
        if (gen_offsets_from_asm(asm_path, "__ASM_OFFSETS_H__", &out) != 0) {
            free(out.data);
            return -1;
        }
        int rc = write_generated(srcdir, "include/generated/asm-offsets.h", out.data, out.len);
        free(out.data);
        if (rc != 0) return -1;
    }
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
    /* utsversion.h + placeholder utsversion-tmp.h */
    {
        long build_number = 0;
        char vpath[CFPKG_PATH_MAX];
        char *vdata = NULL;
        size_t vlen = 0;
        snprintf(vpath, sizeof(vpath), "%s/.version", srcdir);
        if (cfpkg_read_file(vpath, &vdata, &vlen, error, sizeof(error)) == 0) {
            build_number = strtol(vdata, NULL, 10);
            free(vdata);
        }
        build_number++;
        char numbuf[32];
        snprintf(numbuf, sizeof(numbuf), "%ld", build_number);
        if (write_generated(srcdir, ".version", (const unsigned char *)numbuf, strlen(numbuf)) != 0)
            return -1;
        time_t now = time(NULL);
        struct tm local_time;
        char datebuf[64];
        localtime_r(&now, &local_time);
        strftime(datebuf, sizeof(datebuf), "%a %b %e %H:%M:%S %Z %Y", &local_time);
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
    /* compile.h */
    {
        const char *by = getenv("USER");
        char host[256] = "";
        char line[CFPKG_PATH_MAX + 512];
        Buf out = {0};
        if (!by || !*by) by = "unknown";
        if (gethostname(host, sizeof(host)) != 0) snprintf(host, sizeof(host), "unknown");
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
            char *ld_version = NULL;
            size_t ld_len = 0;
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
            {
                char *ld_args[3] = {"ld", "--version", NULL};
                if (cfpkg_run_capture(ld_args, &ld_version, &ld_len) == 0 && ld_version) {
                    char *nl = strchr(ld_version, '\n');
                    if (nl) *nl = '\0';
                } else {
                    free(ld_version);
                    ld_version = NULL;
                }
            }
            if (cf_version && ld_version)
                snprintf(compiler, sizeof(compiler), "%s, %s", cf_version, ld_version);
            else if (cf_version)
                snprintf(compiler, sizeof(compiler), "%s", cf_version);
            snprintf(line, sizeof(line), "#define LINUX_COMPILER\t\t\"%s\"\n", compiler);
            buf_puts(&out, line);
            free(cf_version);
            free(ld_version);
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
    Buf out = {0};
    char line[CFPKG_PATH_MAX + 512];
    buf_puts(&out, "#include <asm/bitsperlong.h>\n");
    buf_puts(&out, "#if BITS_PER_LONG == 64\n");
    buf_puts(&out, "#define PTR .quad\n");
    buf_puts(&out, "#define ALGN .balign 8\n");
    buf_puts(&out, "#else\n");
    buf_puts(&out, "#define PTR .long\n");
    buf_puts(&out, "#define ALGN .balign 4\n");
    buf_puts(&out, "#endif\n");
    buf_puts(&out, "\t.section .rodata, \"a\"\n");
    buf_puts(&out, ".globl kallsyms_num_syms\n");
    buf_puts(&out, "\tALGN\n");
    buf_puts(&out, "kallsyms_num_syms:\n");
    snprintf(line, sizeof(line), "\t.long\t%zu\n\n", n_syms);
    buf_puts(&out, line);

    /* names with identity tokens: each byte is its own token */
    buf_puts(&out, ".globl kallsyms_names\n");
    buf_puts(&out, "\tALGN\n");
    buf_puts(&out, "kallsyms_names:\n");
    size_t markers_cap = (n_syms + 255) / 256;
    uint32_t *markers = (uint32_t *)calloc(markers_cap ? markers_cap : 1, sizeof(uint32_t));
    if (!markers) exit(1);
    size_t off = 0;
    for (size_t i = 0; i < n_syms; i++) {
        syms[i].seq = (unsigned)i;
        if ((i & 0xff) == 0) markers[i >> 8] = (uint32_t)off;
        size_t slen = strlen(syms[i].name) + 1; /* + type char */
        if (slen <= 0x7f) {
            snprintf(line, sizeof(line), "\t.byte 0x%02zx", slen);
            buf_puts(&out, line);
            off += slen + 1;
        } else {
            snprintf(line, sizeof(line), "\t.byte 0x%02zx, 0x%02zx",
                     (slen & 0x7f) | 0x80, (slen >> 7) & 0x7f);
            buf_puts(&out, line);
            off += slen + 2;
        }
        char first[2] = {syms[i].type, '\0'};
        snprintf(line, sizeof(line), ", 0x%02x", (unsigned char)first[0]);
        buf_puts(&out, line);
        for (const char *p = syms[i].name; *p; p++) {
            snprintf(line, sizeof(line), ", 0x%02x", (unsigned char)*p);
            buf_puts(&out, line);
        }
        snprintf(line, sizeof(line), "\t/* %c%s */\n", syms[i].type, syms[i].name);
        buf_puts(&out, line);
    }
    buf_puts(&out, "\n.globl kallsyms_markers\n");
    buf_puts(&out, "\tALGN\n");
    buf_puts(&out, "kallsyms_markers:\n");
    for (size_t i = 0; i < markers_cap; i++) {
        snprintf(line, sizeof(line), "\t.long\t%u\n", markers[i]);
        buf_puts(&out, line);
    }
    free(markers);
    buf_puts(&out, "\n.globl kallsyms_token_table\n");
    buf_puts(&out, "\tALGN\n");
    buf_puts(&out, "kallsyms_token_table:\n");
    unsigned token_index[256];
    unsigned token_off = 0;
    for (int i = 0; i < 256; i++) {
        token_index[i] = token_off;
        if (i == 0) {
            buf_puts(&out, "\t.asciz \"\"\n");
        } else if (i == '"') {
            buf_puts(&out, "\t.asciz \"\\\"\"\n");
            token_off += 2;
        } else if (i == '\\') {
            buf_puts(&out, "\t.asciz \"\\\\\"\n");
            token_off += 2;
        } else if (i >= 32 && i < 127) {
            char entry[16];
            snprintf(entry, sizeof(entry), "\t.asciz \"%c\"\n", i);
            buf_puts(&out, entry);
            token_off += 2;
        } else {
            snprintf(line, sizeof(line), "\t.asciz \"\\%03o\"\n", i);
            buf_puts(&out, line);
            token_off += 2;
        }
    }
    buf_puts(&out, "\n.globl kallsyms_token_index\n");
    buf_puts(&out, "\tALGN\n");
    buf_puts(&out, "kallsyms_token_index:\n");
    for (int i = 0; i < 256; i++) {
        snprintf(line, sizeof(line), "\t.short\t%u\n", token_index[i]);
        buf_puts(&out, line);
    }
    buf_puts(&out, "\n.globl kallsyms_offsets\n");
    buf_puts(&out, "\tALGN\n");
    buf_puts(&out, "kallsyms_offsets:\n");
    for (size_t i = 0; i < n_syms; i++) {
        uint64_t offset = syms[i].addr - relative_base;
        if (syms[i].addr < relative_base || offset > 0xffffffffULL) {
            fprintf(stderr, "cfpkg kernel: kallsyms: %s out of relative range\n", syms[i].name);
            free(order);
            free(out.data);
            return -1;
        }
        if (offset == 0)
            snprintf(line, sizeof(line), "\t.long\t0\t/* %c%s */\n", syms[i].type, syms[i].name);
        else
            snprintf(line, sizeof(line), "\t.long\t0x%llx\t/* %c%s */\n",
                     (unsigned long long)offset, syms[i].type, syms[i].name);
        buf_puts(&out, line);
    }
    buf_puts(&out, "\n.globl kallsyms_relative_base\n");
    buf_puts(&out, "\tALGN\n");
    buf_puts(&out, "kallsyms_relative_base:\n");
    if (text_sym <= relative_base)
        snprintf(line, sizeof(line), "\tPTR\t_text + 0x%llx\n", (unsigned long long)(relative_base - text_sym));
    else
        snprintf(line, sizeof(line), "\tPTR\t_text - 0x%llx\n", (unsigned long long)(text_sym - relative_base));
    buf_puts(&out, line);
    buf_puts(&out, "\n.globl kallsyms_seqs_of_names\n");
    buf_puts(&out, "\tALGN\n");
    buf_puts(&out, "kallsyms_seqs_of_names:\n");
    qsort(order, n_syms, sizeof(KSym *), cmp_ksym_name_order);
    for (size_t i = 0; i < n_syms; i++) {
        snprintf(line, sizeof(line), "\t.byte 0x%02x, 0x%02x, 0x%02x\t/* %c%s */\n",
                 (unsigned char)(order[i]->seq >> 16), (unsigned char)(order[i]->seq >> 8),
                 (unsigned char)order[i]->seq, order[i]->type, order[i]->name);
        buf_puts(&out, line);
    }
    buf_puts(&out, "\n");
    free(order);
    int rc = write_whole(out_s_path, out.data, out.len);
    free(out.data);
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
    {
        char *argv[48];
        int argc = 0;
        argv[argc++] = "gcc";
        argv[argc++] = "-E";
        argv[argc++] = "-nostdinc";
        argv[argc++] = "-I./arch/x86/include";
        argv[argc++] = "-I./arch/x86/include/generated";
        argv[argc++] = "-I./include";
        argv[argc++] = "-I./arch/x86/include/uapi";
        argv[argc++] = "-I./arch/x86/include/generated/uapi";
        argv[argc++] = "-I./include/uapi";
        argv[argc++] = "-I./include/generated/uapi";
        argv[argc++] = "-include";
        argv[argc++] = "./include/linux/compiler-version.h";
        argv[argc++] = "-include";
        argv[argc++] = "./include/linux/kconfig.h";
        argv[argc++] = "-D__KERNEL__";
        argv[argc++] = "-Ux86_64";
        argv[argc++] = "-P";
        argv[argc++] = "-D__ASSEMBLY__";
        argv[argc++] = "-DLINKER_SCRIPT";
        argv[argc++] = "-o";
        argv[argc++] = "arch/x86/kernel/vmlinux.lds";
        argv[argc++] = "arch/x86/kernel/vmlinux.lds.S";
        argv[argc] = NULL;
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: generating vmlinux.lds failed\n");
            return 1;
        }
    }
    /* kallsyms passes */
    char kallsyms_s[CFPKG_PATH_MAX];
    char kallsyms_o[CFPKG_PATH_MAX];
    char dummy_s[CFPKG_PATH_MAX];
    char dummy_o[CFPKG_PATH_MAX];
    snprintf(kallsyms_s, sizeof(kallsyms_s), "%s/.tmp_kallsyms.S", srcdir);
    snprintf(kallsyms_o, sizeof(kallsyms_o), "%s/.tmp_kallsyms.o", srcdir);
    snprintf(dummy_s, sizeof(dummy_s), "%s/.tmp_kallsyms0.S", srcdir);
    snprintf(dummy_o, sizeof(dummy_o), "%s/.tmp_kallsyms0.o", srcdir);
    kern_phase_end();
    kern_phase_begin("kallsyms-passes");
    if (kallsyms_generate(NULL, dummy_s) != 0) return 1;
    {
        char *argv[32];
        int argc = 0;
        argv[argc++] = "gcc";
        for (size_t i = 0; i < X86_ASM_BASE_FLAGS_COUNT; i++)
            argv[argc++] = (char *)g_x86_asm_base_flags[i];
        argv[argc++] = "-c";
        argv[argc++] = dummy_s;
        argv[argc++] = "-o";
        argv[argc++] = dummy_o;
        argv[argc] = NULL;
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: assembling dummy kallsyms failed\n");
            return 1;
        }
    }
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
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: temporary vmlinux link (pass %d) failed\n", pass);
            return 1;
        }
        if (kallsyms_generate(out_elf, kallsyms_s) != 0) return 1;
        {
            char *as_argv[32];
            int as_argc = 0;
            as_argv[as_argc++] = "gcc";
            for (size_t i = 0; i < X86_ASM_BASE_FLAGS_COUNT; i++)
                as_argv[as_argc++] = (char *)g_x86_asm_base_flags[i];
            as_argv[as_argc++] = "-c";
            as_argv[as_argc++] = kallsyms_s;
            as_argv[as_argc++] = "-o";
            as_argv[as_argc++] = kallsyms_o;
            as_argv[as_argc] = NULL;
            if (run_in_dir(as_argv, srcdir) != 0) {
                fprintf(stderr, "cfpkg kernel: assembling kallsyms failed\n");
                return 1;
            }
        }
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
        if (run_in_dir(argv, srcdir) != 0) {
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
    {
        char *argv[48];
        int argc = 0;
        argv[argc++] = "gcc";
        argv[argc++] = "-E";
        argv[argc++] = "-nostdinc";
        argv[argc++] = "-I./arch/x86/include";
        argv[argc++] = "-I./arch/x86/include/generated";
        argv[argc++] = "-I./include";
        argv[argc++] = "-I./arch/x86/include/uapi";
        argv[argc++] = "-I./arch/x86/include/generated/uapi";
        argv[argc++] = "-I./include/uapi";
        argv[argc++] = "-I./include/generated/uapi";
        argv[argc++] = "-include";
        argv[argc++] = "./include/linux/compiler-version.h";
        argv[argc++] = "-include";
        argv[argc++] = "./include/linux/kconfig.h";
        argv[argc++] = "-D__KERNEL__";
        argv[argc++] = "-P";
        argv[argc++] = "-C";
        argv[argc++] = "-P";
        argv[argc++] = "-Ux86_64";
        argv[argc++] = "-D__ASSEMBLY__";
        argv[argc++] = "-DLINKER_SCRIPT";
        argv[argc++] = "-o";
        argv[argc++] = "arch/x86/entry/vdso/vdso.lds";
        argv[argc++] = "arch/x86/entry/vdso/vdso.lds.S";
        argv[argc] = NULL;
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: generating vdso.lds failed\n");
            return -1;
        }
    }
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
    /* assembler vDSO objects */
    for (size_t v = 0; v < sizeof(vobjs_s) / sizeof(vobjs_s[0]); v++) {
        char src[CFPKG_PATH_MAX], obj[CFPKG_PATH_MAX];
        char define[CFPKG_PATH_MAX];
        snprintf(src, sizeof(src), "%s/%s.S", dir, vobjs_s[v]);
        snprintf(obj, sizeof(obj), "%s/%s.o", dir, vobjs_s[v]);
        char *argv[48];
        int argc = 0;
        argv[argc++] = "gcc";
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
        argv[argc++] = "-c";
        argv[argc++] = src;
        argv[argc++] = "-o";
        argv[argc++] = obj;
        argv[argc] = NULL;
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: assembling %s failed\n", src);
            return -1;
        }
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
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: linking vdso64.so.dbg failed\n");
            return -1;
        }
    }
    /* strip to vdso64.so (external objcopy for now: ELF strip + section removal) */
    {
        char *argv[16];
        int argc = 0;
        argv[argc++] = "objcopy";
        argv[argc++] = "-S";
        argv[argc++] = "--remove-section";
        argv[argc++] = "__ex_table";
        argv[argc++] = "arch/x86/entry/vdso/vdso64.so.dbg";
        argv[argc++] = "arch/x86/entry/vdso/vdso64.so";
        argv[argc] = NULL;
        if (run_in_dir(argv, srcdir) != 0) {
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
    for (size_t v = 0; v < sizeof(rm_objs) / sizeof(rm_objs[0]); v++) {
        char src[CFPKG_PATH_MAX], obj[CFPKG_PATH_MAX];
        char define[CFPKG_PATH_MAX];
        snprintf(src, sizeof(src), "%s/%s.S", dir, rm_objs[v]);
        snprintf(obj, sizeof(obj), "%s/%s.o", dir, rm_objs[v]);
        snprintf(obj_paths[n_obj_paths], CFPKG_PATH_MAX, "%s", obj);
        n_obj_paths++;
        char *argv[80];
        int argc = 0;
        argv[argc++] = "gcc";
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
        argv[argc++] = "-c";
        argv[argc++] = src;
        argv[argc++] = "-o";
        argv[argc++] = obj;
        argv[argc] = NULL;
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: assembling %s failed\n", src);
            return -1;
        }
    }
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
        char *argv[48];
        int argc = 0;
        argv[argc++] = "gcc";
        argv[argc++] = "-E";
        argv[argc++] = "-nostdinc";
        argv[argc++] = "-I./arch/x86/include";
        argv[argc++] = "-I./arch/x86/include/generated";
        argv[argc++] = "-I./include";
        argv[argc++] = "-I./arch/x86/include/uapi";
        argv[argc++] = "-I./arch/x86/include/generated/uapi";
        argv[argc++] = "-I./include/uapi";
        argv[argc++] = "-I./include/generated/uapi";
        argv[argc++] = "-include";
        argv[argc++] = "./include/linux/compiler-version.h";
        argv[argc++] = "-include";
        argv[argc++] = "./include/linux/kconfig.h";
        argv[argc++] = "-D__KERNEL__";
        argv[argc++] = "-P";
        argv[argc++] = "-C";
        argv[argc++] = "-I./arch/x86/realmode/rm";
        argv[argc++] = "-P";
        argv[argc++] = "-Ux86_64";
        argv[argc++] = "-D__ASSEMBLY__";
        argv[argc++] = "-DLINKER_SCRIPT";
        argv[argc++] = "-o";
        argv[argc++] = "arch/x86/realmode/rm/realmode.lds";
        argv[argc++] = "arch/x86/realmode/rm/realmode.lds.S";
        argv[argc] = NULL;
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: generating realmode.lds failed\n");
            return -1;
        }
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
        if (run_in_dir(argv, srcdir) != 0) {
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
    /* relocs host tool (built from the kernel tree's own sources) */
    {
        static const char *const relocs_parts[] = {"relocs_32", "relocs_64", "relocs_common"};
        char *argv[24];
        for (size_t pi = 0; pi < sizeof(relocs_parts) / sizeof(relocs_parts[0]); pi++) {
            char src[CFPKG_PATH_MAX], obj[CFPKG_PATH_MAX];
            snprintf(src, sizeof(src), "arch/x86/tools/%s.c", relocs_parts[pi]);
            snprintf(obj, sizeof(obj), "arch/x86/tools/%s.o", relocs_parts[pi]);
            int argc = 0;
            argv[argc++] = "gcc";
            argv[argc++] = "-O2";
            argv[argc++] = "-I./scripts/include";
            argv[argc++] = "-I./tools/include";
            argv[argc++] = "-Iscripts/include";
            argv[argc++] = "-c";
            argv[argc++] = "-o";
            argv[argc++] = obj;
            argv[argc++] = src;
            argv[argc] = NULL;
            if (run_in_dir(argv, srcdir) != 0) {
                fprintf(stderr, "cfpkg kernel: building arch/x86/tools/relocs failed\n");
                return -1;
            }
        }
        int argc = 0;
        argv[argc++] = "gcc";
        argv[argc++] = "-o";
        argv[argc++] = "arch/x86/tools/relocs";
        argv[argc++] = "arch/x86/tools/relocs_32.o";
        argv[argc++] = "arch/x86/tools/relocs_64.o";
        argv[argc++] = "arch/x86/tools/relocs_common.o";
        argv[argc] = NULL;
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: building arch/x86/tools/relocs failed\n");
            return -1;
        }
        char *rargv[8];
        int rargc = 0;
        rargv[rargc++] = "arch/x86/tools/relocs";
        rargv[rargc++] = "--realmode";
        rargv[rargc++] = "arch/x86/realmode/rm/realmode.elf";
        rargv[rargc] = NULL;
        if (run_in_dir_capture(rargv, srcdir, "arch/x86/realmode/rm/realmode.relocs") != 0) {
            fprintf(stderr, "cfpkg kernel: relocs --realmode failed\n");
            return -1;
        }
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
     * CONFIG_X86_NEED_RELOCS=y.  Stripping uses GNU objcopy for
     * now (documented hybrid-phase exception, like .S assembly). */
    {
        char *argv[16];
        int argc = 0;
        argv[argc++] = "objcopy";
        argv[argc++] = "-R";
        argv[argc++] = ".comment";
        argv[argc++] = "-S";
        argv[argc++] = "vmlinux";
        argv[argc++] = "arch/x86/boot/compressed/vmlinux.bin";
        argv[argc] = NULL;
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: objcopy vmlinux.bin failed\n");
            return -1;
        }
        if (mv_find("CONFIG_X86_NEED_RELOCS")) {
            /* relocs table appended to the stripped ELF */
            char *rargv[8];
            int rargc = 0;
            rargv[rargc++] = "arch/x86/tools/relocs";
            rargv[rargc++] = "vmlinux";
            rargv[rargc] = NULL;
            if (run_in_dir_capture(rargv, srcdir,
                                   "arch/x86/boot/compressed/vmlinux.relocs") != 0) {
                fprintf(stderr, "cfpkg kernel: relocs failed\n");
                return -1;
            }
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
    /* 3. piggy.S via mkpiggy logic (internal tool, absolute incbin path) */
    {
        char gz_path[CFPKG_PATH_MAX], piggy_path[CFPKG_PATH_MAX];
        char *synthetic[8];
        snprintf(gz_path, sizeof(gz_path), "%s/%s/%s", srcdir, cdir, "vmlinux.bin.gz");
        snprintf(piggy_path, sizeof(piggy_path), "%s/%s/%s", srcdir, cdir, "piggy.S");
        synthetic[0] = synthetic[1] = synthetic[2] = synthetic[3] = "mkpiggy";
        synthetic[4] = gz_path;
        synthetic[5] = piggy_path;
        synthetic[6] = NULL;
        if (kernel_tool_mkpiggy(6, synthetic, 4) != 0) {
            fprintf(stderr, "cfpkg kernel: mkpiggy failed\n");
            return -1;
        }
    }
    /* 4. compressed objects with gcc */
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
        static const char *const comp_objs_s[] = {"head_64", "piggy", "idt_handlers_64", "kernel_info"};
        char *argv[96];
        for (size_t v = 0; v < sizeof(comp_objs_c) / sizeof(comp_objs_c[0]); v++) {
            char src[CFPKG_PATH_MAX], obj[CFPKG_PATH_MAX];
            char define[CFPKG_PATH_MAX];
            snprintf(src, sizeof(src), "%s/%s.c", cdir, comp_objs_c[v]);
            snprintf(obj, sizeof(obj), "%s/%s.o", cdir, comp_objs_c[v]);
            int argc = 0;
            argv[argc++] = "gcc";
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
                return -1;
            }
        }
        for (size_t v = 0; v < sizeof(comp_objs_s) / sizeof(comp_objs_s[0]); v++) {
            char src[CFPKG_PATH_MAX], obj[CFPKG_PATH_MAX];
            char define[CFPKG_PATH_MAX];
            snprintf(src, sizeof(src), "%s/%s.S", cdir, comp_objs_s[v]);
            snprintf(obj, sizeof(obj), "%s/%s.o", cdir, comp_objs_s[v]);
            int argc = 0;
            argv[argc++] = "gcc";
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
            argv[argc++] = "-Wa,-mrelax-relocations=no";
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
            argv[argc++] = "-c";
            argv[argc++] = src;
            argv[argc++] = "-o";
            argv[argc++] = obj;
            argv[argc] = NULL;
            if (run_in_dir(argv, srcdir) != 0) {
                fprintf(stderr, "cfpkg kernel: assembling %s failed\n", src);
                return -1;
            }
        }
    }
    /* 5. compressed vmlinux.lds + link */
    {
        char *argv[48];
        int argc = 0;
        argv[argc++] = "gcc";
        argv[argc++] = "-E";
        argv[argc++] = "-nostdinc";
        argv[argc++] = "-I./arch/x86/include";
        argv[argc++] = "-I./arch/x86/include/generated";
        argv[argc++] = "-I./include";
        argv[argc++] = "-I./arch/x86/include/uapi";
        argv[argc++] = "-I./arch/x86/include/generated/uapi";
        argv[argc++] = "-I./include/uapi";
        argv[argc++] = "-I./include/generated/uapi";
        argv[argc++] = "-include";
        argv[argc++] = "./include/linux/compiler-version.h";
        argv[argc++] = "-include";
        argv[argc++] = "./include/linux/kconfig.h";
        argv[argc++] = "-D__KERNEL__";
        argv[argc++] = "-P";
        argv[argc++] = "-Ux86_64";
        argv[argc++] = "-D__ASSEMBLY__";
        argv[argc++] = "-DLINKER_SCRIPT";
        argv[argc++] = "-o";
        argv[argc++] = "arch/x86/boot/compressed/vmlinux.lds";
        argv[argc++] = "arch/x86/boot/compressed/vmlinux.lds.S";
        argv[argc] = NULL;
        if (run_in_dir(argv, srcdir) != 0) {
            fprintf(stderr, "cfpkg kernel: generating compressed vmlinux.lds failed\n");
            return -1;
        }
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
        if (run_in_dir(largv, srcdir) != 0) {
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
        /* cpustr.h via mkcpustr host tool */
        {
            char *argv[16];
            int argc = 0;
            argv[argc++] = "gcc";
            argv[argc++] = "-O2";
            argv[argc++] = "-Itools/include";
            argv[argc++] = "-o";
            argv[argc++] = "arch/x86/boot/mkcpustr";
            argv[argc++] = "arch/x86/boot/mkcpustr.c";
            argv[argc] = NULL;
            if (run_in_dir(argv, srcdir) != 0) {
                fprintf(stderr, "cfpkg kernel: building mkcpustr failed\n");
                return -1;
            }
            char *rargv[4];
            rargv[0] = "arch/x86/boot/mkcpustr";
            rargv[1] = NULL;
            if (run_in_dir_capture(rargv, srcdir, "arch/x86/boot/cpustr.h") != 0) {
                fprintf(stderr, "cfpkg kernel: generating cpustr.h failed\n");
                return -1;
            }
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
            argv[argc++] = "gcc";
            if (is_asm) {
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
            } else {
                for (size_t i = 0; i < sizeof(setup_cflags) / sizeof(setup_cflags[0]); i++)
                    argv[argc++] = (char *)setup_cflags[i];
            }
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
                return -1;
            }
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
            if (run_in_dir(largv, srcdir) != 0) {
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
    setenv("CFABRIC_GCC_VERSION", "14.2.0", 0);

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
            if (realpath(cfabric_path, resolved)) {
                free(cfabric_path);
                cfabric_path = xstrdup(resolved);
            }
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
            char **cargv = (char **)malloc((size_t)(tu->nflags + 16) * sizeof(char *));
            if (!cargv) exit(1);
            int cargc = 0;
            if (is_asm) {
                cargv[cargc++] = "gcc";
            } else {
                cargv[cargc++] = cfabric_path;
                cargv[cargc++] = "--arch=x64";
                cargv[cargc++] = "--target=x86_64-linux";
                cargv[cargc++] = "--grow-buffers";
                cargv[cargc++] = "-D__GNUC__=14";
                cargv[cargc++] = "-D__GNUC_MINOR__=2";
                cargv[cargc++] = "-D__GNUC_PATCHLEVEL__=0";
            }
            for (int f = 0; f < tu->nflags; f++) cargv[cargc++] = tu->flags[f];
            cargv[cargc++] = "-c";
            cargv[cargc++] = tu->src;
            cargv[cargc++] = "-o";
            cargv[cargc++] = tu->obj;
            cargv[cargc] = NULL;
            pid_t pid = fork();
            if (pid < 0) {
                fprintf(stderr, "cfpkg kernel: fork failed: %s\n", strerror(errno));
                failures++;
                free(cargv);
                continue;
            }
            if (pid == 0) {
                if (chdir(srcdir) != 0) _exit(127);
                if (is_asm) execvp("gcc", cargv);
                else execv(cfabric_path, cargv);
                _exit(127);
            }
            free(cargv);
            running[n_running].pid = pid;
            running[n_running].src = tu->src;
            n_running++;
            built++;
        }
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
        free(running);
        kern_phase_end();
        fprintf(stderr, "cfpkg kernel: compiled %zu TUs (%zu skipped up-to-date, %d failed)\n",
                built, skipped, failures);
        if (failures) {
            free(cfabric_path);
            return 1;
        }
        kern_phase_begin("composites");
        /* composites: ld -r constituents into the composite object */
        for (size_t i = 0; i < g_tu_count; i++) {
            if (!g_tus[i].comp_obj) continue;
            int first = 1;
            for (size_t j = 0; j < i; j++)
                if (g_tus[j].comp_obj && !strcmp(g_tus[j].comp_obj, g_tus[i].comp_obj)) first = 0;
            if (!first) continue;
            char **largv = (char **)malloc((g_tu_count + 4) * sizeof(char *));
            if (!largv) exit(1);
            int largc = 0;
            largv[largc++] = "ld";
            largv[largc++] = "-r";
            largv[largc++] = "-o";
            largv[largc++] = g_tus[i].comp_obj;
            for (size_t j = 0; j < g_tu_count; j++) {
                if (g_tus[j].comp_obj && !strcmp(g_tus[j].comp_obj, g_tus[i].comp_obj))
                    largv[largc++] = g_tus[j].obj;
            }
            for (size_t j = 0; j < g_asm_count; j++) {
                if (g_asm_tus[j].comp_obj && !strcmp(g_asm_tus[j].comp_obj, g_tus[i].comp_obj))
                    largv[largc++] = g_asm_tus[j].obj;
            }
            largv[largc] = NULL;
            int rc = run_in_dir(largv, srcdir);
            free(largv);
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
            "       cfpkg kernel tool ar <out.a> <obj>...\n"
            "       cfpkg kernel tool objcopy-binary <in> <out> [section ...]\n"
            "       cfpkg kernel tool gzip <in> <out>\n"
            "       cfpkg kernel tool mkpiggy <piggy.gz> <out.S>\n");
}

int cfpkg_cmd_kernel(int argc, char **argv) {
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
    if (!strcmp(argv[2], "tool")) {
        if (argc < 5) {
            kernel_usage();
            return 2;
        }
        if (!strcmp(argv[3], "ar") && argc >= 6) return kernel_tool_ar(argc, argv, 4);
        if (!strcmp(argv[3], "objcopy-binary") && argc >= 6)
            return kernel_tool_objcopy_binary(argc, argv, 4);
        if (!strcmp(argv[3], "gzip") && argc == 6) return kernel_tool_gzip(argc, argv, 4);
        if (!strcmp(argv[3], "mkpiggy") && argc == 6) return kernel_tool_mkpiggy(argc, argv, 4);
        kernel_usage();
        return 2;
    }
    kernel_usage();
    return 2;
}

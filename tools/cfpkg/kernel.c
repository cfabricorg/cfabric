#define _POSIX_C_SOURCE 200809L

/* Linux kernel build support for cfpkg: `cfpkg kernel` drives OS
 * kernel builds (Linux today; the tool and config subcommands are
 * shared infrastructure other kernels use too).
 *
 * Subcommands:
 *   kernel linux config <srcdir>   .config -> autoconf.h + auto.conf
 *   kernel tool ar <out.a> <obj>...       deterministic GNU ar archive
 *   kernel tool objcopy-binary <in> <out> [section ...]
 *   kernel tool gzip <in> <out>           stored-block gzip stream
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
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static int kernel_tool_ar(int argc, char **argv, int first) {
    const char *out_path = argv[first];
    int n_members = argc - first - 1;
    if (n_members < 1) {
        fprintf(stderr, "cfpkg kernel: usage: kernel tool ar <out.a> <obj>...\n");
        return 2;
    }
    unsigned char **bodies = (unsigned char **)calloc((size_t)n_members, sizeof(*bodies));
    size_t *sizes = (size_t *)calloc((size_t)n_members, sizeof(*sizes));
    struct ar_symbol *symbols = NULL;
    size_t n_symbols = 0, cap_symbols = 0;
    if (!bodies || !sizes) exit(1);
    for (int i = 0; i < n_members; i++) {
        if (read_whole(argv[first + 1 + i], &bodies[i], &sizes[i]) != 0) return 1;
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
        const char *base = strrchr(argv[first + 1 + i], '/');
        base = base ? base + 1 : argv[first + 1 + i];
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
/* kernel tool gzip: stored (uncompressed) DEFLATE blocks              */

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

static int kernel_tool_gzip(int argc, char **argv, int first) {
    const char *in_path = argv[first];
    const char *out_path = argv[first + 1];
    (void)argc;
    FILE *in = fopen(in_path, "rb");
    if (!in) {
        fprintf(stderr, "cfpkg kernel: cannot open '%s': %s\n", in_path, strerror(errno));
        return 1;
    }
    FILE *out = fopen(out_path, "wb");
    if (!out) {
        fprintf(stderr, "cfpkg kernel: cannot create '%s': %s\n", out_path, strerror(errno));
        fclose(in);
        return 1;
    }
    static const unsigned char header[10] = {0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 3};
    uint32_t crc = 0;
    uint64_t total = 0;
    int rc = 1;
    unsigned char chunk[65535];
    if (fwrite(header, 1, sizeof(header), out) != sizeof(header)) goto done;
    for (;;) {
        size_t got = fread(chunk, 1, sizeof(chunk), in);
        if (got == 0 && ferror(in)) goto done;
        int peek = fgetc(in);
        int last = peek == EOF;
        if (!last) ungetc(peek, in);
        unsigned char block_head[5];
        block_head[0] = last ? 1 : 0;
        block_head[1] = (unsigned char)got;
        block_head[2] = (unsigned char)(got >> 8);
        block_head[3] = (unsigned char)~got;
        block_head[4] = (unsigned char)(~(got >> 8));
        if (fwrite(block_head, 1, sizeof(block_head), out) != sizeof(block_head)) goto done;
        if (got && fwrite(chunk, 1, got, out) != got) goto done;
        crc = gzip_crc_update(crc, chunk, got);
        total += got;
        if (last) break;
    }
    {
        unsigned char trailer[8];
        uint32_t crc_out = crc;
        uint32_t size_out = (uint32_t)total;
        memcpy(trailer, &crc_out, 4); /* host is little-endian for our targets */
        trailer[0] = (unsigned char)crc_out;
        trailer[1] = (unsigned char)(crc_out >> 8);
        trailer[2] = (unsigned char)(crc_out >> 16);
        trailer[3] = (unsigned char)(crc_out >> 24);
        trailer[4] = (unsigned char)size_out;
        trailer[5] = (unsigned char)(size_out >> 8);
        trailer[6] = (unsigned char)(size_out >> 16);
        trailer[7] = (unsigned char)(size_out >> 24);
        if (fwrite(trailer, 1, sizeof(trailer), out) != sizeof(trailer)) goto done;
    }
    rc = 0;
done:
    if (fclose(in) != 0) rc = 1;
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

static void kernel_usage(void) {
    fprintf(stderr,
            "usage: cfpkg kernel linux config <srcdir>\n"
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

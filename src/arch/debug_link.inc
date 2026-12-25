/* Invoked only for a final system link, while all temporary objects (and
 * hence the Darwin debug map) are still available. */
#ifdef __APPLE__
#ifdef __CFABRIC__
#include "cf_macho.h"
#else
#include <mach-o/loader.h>
#endif

enum { DEBUG_HEADER_PAD = 2048, DEBUG_MAX_SECTIONS = 20 };
typedef struct {
    struct section_64 text, sections[DEBUG_MAX_SECTIONS];
    unsigned count;
} DebugLayout;

static bool debug_layout(FILE *file, DebugLayout *layout) {
    struct mach_header_64 header;
    if (fread(&header, sizeof(header), 1, file) != 1 || header.magic != MH_MAGIC_64) return false;
    long next = sizeof(header);
    for (unsigned i = 0; i < header.ncmds; i++) {
        struct load_command cmd;
        if (fseek(file, next, SEEK_SET) || fread(&cmd, sizeof(cmd), 1, file) != 1 ||
            cmd.cmdsize < sizeof(cmd)) return false;
        long pos = next;
        next += cmd.cmdsize;
        if (cmd.cmd != LC_SEGMENT_64) continue;
        struct segment_command_64 seg;
        if (fseek(file, pos, SEEK_SET) || fread(&seg, sizeof(seg), 1, file) != 1) return false;
        for (unsigned j = 0; j < seg.nsects; j++) {
            struct section_64 s;
            if (fread(&s, sizeof(s), 1, file) != 1) return false;
            if (!strncmp(s.segname, "__TEXT", 16) && !strncmp(s.sectname, "__text", 16))
                layout->text = s;
            if (!strncmp(s.segname, "__DWARF", 16) && s.size) {
                if (layout->count == DEBUG_MAX_SECTIONS) return false;
                layout->sections[layout->count++] = s;
            }
        }
    }
    return true;
}

/* ld consumes object DWARF instead of copying it. Have dsymutil relocate
 * it, then use ld's section inputs so ld also signs the final image. Reserve
 * the space for the new load commands up front to keep code addresses fixed. */
static int link_macho_debug(char *const args[], const char *action, const char *binary,
                            const char *dir, const char *symbols) {
    size_t n = 0;
    while (args[n]) n++;
    char **link = calloc(n + 8 * DEBUG_MAX_SECTIONS + 4, sizeof(*link));
    if (!link) cf_die(0, "cannot allocate debug linker arguments");
    memcpy(link, args, n * sizeof(*link));
    char pad[48];
    if (!debug_path) {
        snprintf(pad, sizeof(pad), "-Wl,-headerpad,0x%x", DEBUG_HEADER_PAD);
        link[n++] = pad;
    }
    int rc = run_cc(link, action);
    if (!rc) {
        char *dsym[] = {"dsymutil", "--flat", "--accelerator=None", (char *)binary,
                        "-o", (char *)symbols, NULL};
        rc = run_cc(dsym, "relocate Mach-O debug information");
    }
    if (rc) { free(link); return rc; }
    DebugLayout original = {0}, final = {0};
    char paths[DEBUG_MAX_SECTIONS][PATH_MAX + 32], names[DEBUG_MAX_SECTIONS][17];
    unsigned written = 0;
    FILE *f = fopen(symbols, "rb");
    if (!f || !debug_layout(f, &original) || !original.count) {
        fprintf(stderr, "cfabric: no linked Mach-O debug information\n");
        rc = 1;
    } else if (!debug_path) {
        unsigned extra = sizeof(struct segment_command_64) + original.count * sizeof(struct section_64);
        snprintf(pad, sizeof(pad), "-Wl,-headerpad,0x%x", DEBUG_HEADER_PAD - extra);
        link[n++] = "-Wl,-S"; /* omit the debug map to temporary objects */
        for (unsigned i = 0; i < original.count; i++) {
            struct section_64 *s = &original.sections[i];
            snprintf(paths[i], sizeof(paths[i]), "%s/dwarf-%u", dir, i);
            snprintf(names[i], sizeof(names[i]), "%.16s", s->sectname);
            void *data = malloc(s->size);
            written++;
            if (!data || fseek(f, s->offset, SEEK_SET) || fread(data, s->size, 1, f) != 1 ||
                !cf_write_file(paths[i], data, s->size)) {
                fprintf(stderr, "cfabric: cannot stage Mach-O section %s\n", names[i]);
                free(data);
                rc = 1;
                break;
            }
            free(data);
            link[n++] = "-Xlinker"; link[n++] = "-sectcreate";
            link[n++] = "-Xlinker"; link[n++] = "__DWARF";
            link[n++] = "-Xlinker"; link[n++] = names[i];
            link[n++] = "-Xlinker"; link[n++] = paths[i];
        }
        if (!rc) rc = run_cc(link, action);
        if (!rc) {
            FILE *image = fopen(binary, "rb");
            if (!image || !debug_layout(image, &final) || final.count != original.count ||
                original.text.addr != final.text.addr || original.text.size != final.text.size) {
                fprintf(stderr, "cfabric: linker changed debug layout, use --debug-file=PATH\n");
                rc = 1;
            }
            if (image) fclose(image);
        }
    }
    if (f) fclose(f);
    for (unsigned i = 0; i < written; i++) unlink(paths[i]);
    free(link);
    return rc;
}
#endif

static int link_program(char *const args[], const char *action, const char *dir) {
    if (!(g_cf.cli_flags & CLI_DEBUG)) return run_cc(args, action);
    const char *binary = NULL;
    for (size_t i = 1; args[i]; i++)
        if (!strcmp(args[i], "-o")) { binary = args[i + 1]; break; }
    if (!binary) cf_die(0, "missing debug link output");
    char stage[PATH_MAX], symbols[PATH_MAX + 32];
    if (debug_path) {
        stage_output(debug_path, stage);
        const char *name = strrchr(debug_path, '/');
        if (snprintf(symbols, sizeof(symbols), "%s/%s", stage, name ? name + 1 : debug_path) >=
            (int)sizeof(symbols)) cf_die(0, "debug output path is too long");
    } else snprintf(symbols, sizeof(symbols), "%s/program.debug", dir);
#ifdef __APPLE__
    int rc = link_macho_debug(args, action, binary, dir, symbols);
#else
    int rc = run_cc(args, action);
    if (!rc && debug_path) {
        char option[sizeof(symbols) + 32];
        snprintf(option, sizeof(option), "--add-gnu-debuglink=%s", symbols);
        char *keep[] = {"objcopy", "--only-keep-debug", (char *)binary, symbols, NULL};
        char *strip[] = {"objcopy", "--strip-debug", option, (char *)binary, NULL};
        rc = run_cc(keep, "extract ELF debug information") ||
             run_cc(strip, "attach ELF debug link");
    }
#endif
    if (debug_path) rc = publish_output(rc, symbols, debug_path);
    unlink(symbols);
    if (debug_path) rmdir(stage);
    return rc;
}

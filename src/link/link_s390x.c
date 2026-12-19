/* Startup for the static s390x linker.  The Linux stub and syscall bodies
 * are shared with the single-file emitter.  CFabric z/OS objects already
 * contain their entry wrapper, its stack relocation and its return path. */
#include "link_private.h"
#include "s390x_enc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool has_symbol(const CfLinkModule *mods, uint32_t count, const char *name, bool defined) {
    for (uint32_t m = 0; m < count; m++)
        for (uint32_t i = 0; i < mods[m].symbol_count; i++) {
            const CfLinkSymbol *s = &mods[m].symbols[i];
            if (s->bind != CF_LINK_LOCAL && (s->shndx != CF_LINK_SHN_UNDEF) == defined &&
                !strcmp(s->name, name)) return true;
        }
    return false;
}

/* A synthesized Linux _start references main after archive selection. */
const char *cf_link_s390x_archive_root(const CfLinkModule *mods, uint32_t count,
                                       const char *entry, bool nostdlib) {
    if (mods[0].osabi == CF_LINK_OSABI_STANDALONE) return entry ? entry : "main";
    if (entry && strcmp(entry, "_start")) return entry;
    return nostdlib || has_symbol(mods, count, "_start", true) ? "_start" : "main";
}

bool cf_link_s390x(CfLinkModule *mods, uint32_t count, CfLinkOptions *opts,
                   bool zos, bool nostdlib, const char *path, char *err, size_t errcap) {
    for (uint32_t i = 0; i < count; i++) {
        if (mods[i].machine != CF_LINK_EM_S390 ||
            (mods[i].osabi == CF_LINK_OSABI_STANDALONE) != zos) {
            snprintf(err, errcap, "link: %s: expected an s390x-%s object",
                     mods[i].name, zos ? "zos" : "linux");
            return false;
        }
    }
    if (!opts->entry_name) opts->entry_name = zos ? "main" : "_start";
    if (zos || nostdlib)
        return cf_link_run(mods, count, opts, path, err, errcap);

    /* A synthetic input lets the regular relocation and section GC passes
     * account for the call to main, including when main is in a later TU. */
    static char *const services[] = {
        "putchar", "getchar", "read", "write", "exit", "_exit", "abort"
    };
    enum { NSERVICES = sizeof(services) / sizeof(*services) };
    uint8_t text[50 + NSERVICES * (CF_S390X_SYSCALL_MAX + 2)];
    CfLinkSymbol symbols[3 + NSERVICES] = {{ .name = "" }};
    CfLinkReloc call = { .sect = 1, .type = 20, .sym = 2, .addend = 2 }; /* R_390_PLT32DBL */
    uint32_t len = 0, nsym = 1;
    bool startup = !strcmp(opts->entry_name, "_start") && !has_symbol(mods, count, "_start", true);
    if (startup) {
        uint32_t off;
        len = cf_s390x_linux_stub(text, 0, 0, false, &off);
        call.offset = off;
        symbols[nsym++] = (CfLinkSymbol){ .name = "_start", .bind = CF_LINK_GLOBAL,
            .type = CF_LINK_FUNC, .shndx = 1, .size = len };
        symbols[nsym++] = (CfLinkSymbol){ .name = "main", .bind = CF_LINK_GLOBAL, .type = CF_LINK_FUNC };
    }
    for (unsigned i = 0; i < NSERVICES; i++) {
        char *name = services[i];
        if (!has_symbol(mods, count, name, false) || has_symbol(mods, count, name, true)) continue;
        uint32_t start = len;
        len += cf_s390x_linux_syscall(text + len, name);
        len += cf_s390x_enc_rr(text + len, 0x07, 15, 14); /* br r14 */
        symbols[nsym++] = (CfLinkSymbol){ .name = name, .bind = CF_LINK_GLOBAL,
            .type = CF_LINK_FUNC, .shndx = 1, .value = start, .size = len - start };
    }
    if (!len) return cf_link_run(mods, count, opts, path, err, errcap);
    CfLinkSection sections[] = {
        { .name = "", .discarded = true },
        { .name = ".text.startup", .flags = CF_LINK_ALLOC | CF_LINK_EXEC,
          .align = 2, .size = len, .data = text },
    };
    CfLinkModule *all = calloc((size_t)count + 1, sizeof(*all));
    if (!all) { snprintf(err, errcap, "link: out of memory"); return false; }
    all[0] = (CfLinkModule){
        .name = "<s390x-linux>", .machine = CF_LINK_EM_S390, .is64 = true,
        .big_endian = true, .osabi = mods[0].osabi,
        .sections = sections, .section_count = 2, .symbols = symbols, .symbol_count = nsym,
        .relocs = &call, .reloc_count = startup ? 1 : 0
    };
    memcpy(all + 1, mods, count * sizeof(*mods));
    bool ok = cf_link_run(all, count + 1, opts, path, err, errcap);
    free(all);
    return ok;
}

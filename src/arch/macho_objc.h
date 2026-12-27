#ifndef CF_MACHO_OBJC_H
#define CF_MACHO_OBJC_H

/* All paths are dyld install names. No SDK files are opened by the writer.
 * libSystem is ordinal 1, libobjc is 2. Framework classes use runtime lookup. */
static const char *const mx_objc_paths[] = {
    "/usr/lib/libobjc.A.dylib",
    "/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation",
    "/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit",
    "/System/Library/Frameworks/WebKit.framework/Versions/A/WebKit"
};

static unsigned mx_objc_count(void) {
    return !g_cf.objc_mode ? 0 : g_cf.objc_webkit ? 4 : g_cf.objc_appkit ? 3 : 2;
}

static unsigned mx_objc_command(unsigned i) {
    return 24 + ((strlen(mx_objc_paths[i]) + 8) & ~7u);
}

static unsigned mx_objc_size(void) {
    unsigned size = 0;
    for (unsigned i = 0; i < mx_objc_count(); i++) size += mx_objc_command(i);
    return size;
}

static unsigned mx_ordinal(const char *sym) {
    if (!g_cf.objc_mode) return 1;
    const char *prefixes[] = {"_objc_", "_class_", "_sel_", "_protocol_", "_ivar_", "_object_", "_method_"};
    for (unsigned i = 0; i < sizeof(prefixes)/sizeof(*prefixes); i++)
        if (!strncmp(sym, prefixes[i], strlen(prefixes[i]))) return 2;
    return 1;
}
#endif

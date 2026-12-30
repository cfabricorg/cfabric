#include "provider.h"

#include <stdio.h>
#include <string.h>

static const struct {
    const char *name, *ext, *aliases[4];
} languages[] = {
#define CFPKG_LANG(name, ext, a, b, c, d, bin, lib) {name, ext, {a,b,c,d}},
#include "languages.def"
#undef CFPKG_LANG
};

const char *cfpkg_language_name(const char *language) {
    if (!language) return NULL;
    for (size_t i = 0; i < sizeof(languages)/sizeof(*languages); i++) {
        if (!strcmp(language, languages[i].name)) return languages[i].name;
        for (size_t j = 0; j < 4; j++)
            if (languages[i].aliases[j] && !strcmp(language, languages[i].aliases[j]))
                return languages[i].name;
    }
    return NULL;
}

const char *cfpkg_language_ext(const char *language) {
    const char *name = cfpkg_language_name(language);
    if (name) for (size_t i = 0; i < sizeof(languages)/sizeof(*languages); i++)
        if (!strcmp(name, languages[i].name)) return languages[i].ext;
    return NULL;
}

static const CfPkgProvider *registry[CFPKG_PROVIDER_MAX];
static size_t registry_count;

void cfpkg_provider_registry_reset(void) {
    memset(registry, 0, sizeof(registry));
    registry_count = 0;
}

static int valid_language_id(const char *language) {
    if (!language || !language[0]) return 0;
    size_t length = 0;
    for (const unsigned char *p = (const unsigned char *)language; *p; p++) {
        if (++length > 31) return 0;
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
              *p == '_' || *p == '-'))
            return 0;
    }
    return 1;
}

int cfpkg_provider_register(const CfPkgProvider *provider) {
    if (!provider || !valid_language_id(provider->language) ||
        !provider->description || !provider->description[0])
        return -1;
    if (registry_count >= CFPKG_PROVIDER_MAX) return -1;
    for (size_t i = 0; i < registry_count; i++) {
        if (!strcmp(registry[i]->language, provider->language)) return -1;
    }
    registry[registry_count++] = provider;
    return 0;
}

const CfPkgProvider *cfpkg_provider_find(const char *language) {
    if (!language) return NULL;
    const char *canonical = cfpkg_language_name(language);
    if (canonical) language = canonical;
    for (size_t i = 0; i < registry_count; i++) {
        if (!strcmp(registry[i]->language, language)) return registry[i];
    }
    return NULL;
}

size_t cfpkg_provider_count(void) {
    return registry_count;
}

const CfPkgProvider *cfpkg_provider_at(size_t index) {
    return index < registry_count ? registry[index] : NULL;
}

size_t cfpkg_append_check_flags(char **argv, size_t argc,
                                const CfPkgBuildRequest *request,
                                char *max_errors_buf,
                                size_t max_errors_buf_size) {
    if (!request || !argv) return argc;
    if (request->check_stop_after && request->check_stop_after[0]) {
        argv[argc++] = (char *)"--stop-after";
        argv[argc++] = (char *)request->check_stop_after;
    }
    if (request->diag_format && request->diag_format[0]) {
        argv[argc++] = (char *)"--diag-format";
        argv[argc++] = (char *)request->diag_format;
    }
    if (request->filter_file && request->filter_file[0]) {
        argv[argc++] = (char *)"--filter-file";
        argv[argc++] = (char *)request->filter_file;
    }
    if (request->filter_unit && request->filter_unit[0]) {
        argv[argc++] = (char *)"--filter-unit";
        argv[argc++] = (char *)request->filter_unit;
    }
    if (request->filter_symbol && request->filter_symbol[0]) {
        argv[argc++] = (char *)"--filter-symbol";
        argv[argc++] = (char *)request->filter_symbol;
    }
    if (request->max_errors > 0 && max_errors_buf && max_errors_buf_size) {
        snprintf(max_errors_buf, max_errors_buf_size, "%d", request->max_errors);
        argv[argc++] = (char *)"--max-errors";
        argv[argc++] = max_errors_buf;
    }
    if (request->recover_check) argv[argc++] = (char *)"--recover-check";
    if (request->trace_unit && request->trace_unit[0]) {
        argv[argc++] = (char *)"--trace-unit";
        argv[argc++] = (char *)request->trace_unit;
    }
    if (request->probe_unit && request->probe_unit[0]) {
        argv[argc++] = (char *)"--probe-unit";
        argv[argc++] = (char *)request->probe_unit;
    }
    if (request->probe_file && request->probe_file[0]) {
        argv[argc++] = (char *)"--probe-file";
        argv[argc++] = (char *)request->probe_file;
    }
    if (request->trace_resolution)
        argv[argc++] = (char *)"--trace-resolution";
    return argc;
}

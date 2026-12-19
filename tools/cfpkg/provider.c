#include "provider.h"

#include <string.h>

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

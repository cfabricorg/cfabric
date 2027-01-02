#ifndef CFPKG_PROVIDER_RUST_H
#define CFPKG_PROVIDER_RUST_H

#include "provider.h"

extern const CfPkgProvider cfpkg_provider_rust;

int cfpkg_rust_write_crate_graph(const CfPkgPackageGraph *graph,
                                 const CfPkgBuildRequest *request,
                                 const char *lower_crate, const char *path,
                                 char *error, size_t error_size);

#endif

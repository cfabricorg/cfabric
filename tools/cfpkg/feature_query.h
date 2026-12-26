#ifndef CFPKG_FEATURE_QUERY_H
#define CFPKG_FEATURE_QUERY_H
#include "graph.h"

typedef struct {
    char *name, *description, *category;
    Words enables, requires, conflicts, defines, sources, packages;
} FeatureInfo;

typedef struct {
    char *package;
    FeatureInfo *items;
    size_t count;
    Words requested, disabled, active, defaults;
    int use_defaults, all;
} FeatureQuery;

int feature_option(FeatureQuery *q, int argc, char **argv, int *index);
void native_feature_query(FeatureQuery *q);
void package_feature_query(FeatureQuery *q);
int cfpkg_cmd_features(int argc, char **argv, int native);
#endif

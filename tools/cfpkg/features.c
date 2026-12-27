#define _POSIX_C_SOURCE 200809L
#include "feature_query.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define strtok_r strtok_s
extern char *strtok_s(char *, const char *, char **);
#endif

static void feature_args(Words *names, char *arg) {
    char *save, *name = strtok_r(fmt("%s", arg), ", \t", &save);
    if (!name) die("expected a feature name");
    for (; name; name = strtok_r(NULL, ", \t", &save))
        if (!contains(*names, name)) push(names, name);
}

int feature_option(FeatureQuery *q, int argc, char **argv, int *index) {
    int i = *index;
    char *s = argv[i];
    if (!strcmp(s, "--no-default-features") || !strcmp(s, "-n"))
        q->use_defaults = 0;
    else if (!strcmp(s, "--all-features"))
        q->all = 1;
    else if (!strcmp(s, "--features") || !strcmp(s, "--no-features") ||
         !strcmp(s, "-f") || !strcmp(s, "-nf")) {
        if (!strcmp(s, "-nf")) q->use_defaults = 0;
        if (++i == argc || *argv[i] == '-') die("%s requires a value", s);
        feature_args(!strcmp(s, "--no-features") ? &q->disabled : &q->requested, argv[i]);
    } else if (!strncmp(s, "--features=", 11))
        feature_args(&q->requested, s + 11);
    else if (!strncmp(s, "--no-features=", 14))
        feature_args(&q->disabled, s + 14);
    else return 0;
    *index = i;
    return 1;
}

static void help(void) {
    puts("Usage: cfpkg features [options] [NAME]\n"
         "  -a, --all                  Show enabled and disabled features\n"
         "  -e, --enabled              Show only enabled features\n"
         "  -d, --disabled             Show only disabled features\n"
         "  -q, --quiet                Print one name per line\n"
         "  -j, --json                 Print feature metadata as JSON\n"
         "      --tree                 Show feature dependencies\n"
         "      --reverse              Show dependents instead\n"
         "      --has NAME             Exit 0 if enabled, 1 otherwise\n"
         "  -f, --features LIST        Enable comma-separated features\n"
         "  -n, --no-default-features  Skip defaults (-nf LIST combines both)\n"
         "      --no-features LIST     Disable selected features (cc)\n"
         "      --all-features         Activate all features");
}

static char *join(Words words) {
    if (!words.n) return "-";
    char *s = words.v[0];
    for (size_t i = 1; i < words.n; i++) s = fmt("%s, %s", s, words.v[i]);
    return s;
}

static char *reason(FeatureQuery *q, char *name) {
    if (contains(q->requested, name)) return "explicit";
    if (q->all) return "all features";
    if (q->use_defaults && contains(q->defaults, name) && !q->disabled.n) return "default";
    for (size_t i = 0; i < q->count; i++) {
        FeatureInfo *f = &q->items[i];
        if (!contains(q->active, f->name)) continue;
        if (contains(f->requires, name)) return fmt("required by %s", f->name);
        if (contains(f->enables, name)) return fmt("enabled by %s", f->name);
    }
    return "implicit";
}

static void detail(FeatureInfo *f, int active, int by_default) {
    printf("Name: %s\nStatus: %s\nDefault: %s\n", f->name,
           active ? "enabled" : "disabled", by_default ? "yes" : "no");
    if (*f->description) printf("Description: %s\n", f->description);
    if (*f->category) printf("Category: %s\n", f->category);
    if (f->requires.n) printf("Requires: %s\n", join(f->requires));
    if (f->enables.n) printf("Enables: %s\n", join(f->enables));
    if (f->conflicts.n) printf("Conflicts: %s\n", join(f->conflicts));
    if (f->defines.n) printf("Defines when enabled: %s\n", join(f->defines));
    if (f->sources.n) printf("Sources: %s\n", join(f->sources));
    if (f->packages.n) printf("pkg-config: %s\n", join(f->packages));
}

static FeatureInfo *lookup_feature(FeatureQuery *q, char *name) {
    for (size_t i = 0; i < q->count; i++)
        if (!strcmp(q->items[i].name, name)) return &q->items[i];
    return NULL;
}

static Words edges(FeatureQuery *q, FeatureInfo *f, int reverse) {
    Words result = {0};
    if (!reverse) {
        extend(&result, f->requires);
        extend(&result, f->enables);
    } else {
        for (size_t i = 0; i < q->count; i++) {
            FeatureInfo *other = &q->items[i];
            if (strcmp(other->name, "default") &&
                (contains(other->requires, f->name) || contains(other->enables, f->name)))
                push(&result, other->name);
        }
    }
    return result;
}

static void tree(FeatureQuery *q, char *name, int reverse, int depth, Words *seen) {
    int repeated = contains(*seen, name);
    printf("%*s%s%s%s\n", depth * 2, "", depth ? "- " : "", name, repeated ? " (*)" : "");
    FeatureInfo *f = lookup_feature(q, name);
    if (!f || repeated) return; /* dependency specs are leaves */
    push(seen, name);
    Words children = edges(q, f, reverse);
    for (size_t i = 0; i < children.n; i++)
        tree(q, children.v[i], reverse, depth + 1, seen);
    free(children.v);
}

static void json_list(const char *key, Words words) {
    printf(",\"%s\":[", key);
    for (size_t i = 0; i < words.n; i++) {
        if (i) putchar(',');
        write_json_string(stdout, words.v[i]);
    }
    putchar(']');
}

static void json_feature(FeatureQuery *q, FeatureInfo *f, int active) {
    printf("{\"name\":");
    write_json_string(stdout, f->name);
    printf(",\"enabled\":%s,\"default\":%s,\"reason\":", active ? "true" : "false",
           contains(q->defaults, f->name) ? "true" : "false");
    write_json_string(stdout, active ? reason(q, f->name) : "disabled");
    printf(",\"description\":");
    write_json_string(stdout, f->description);
    printf(",\"category\":");
    write_json_string(stdout, f->category);
    json_list("requires", f->requires);
    json_list("enables", f->enables);
    json_list("conflicts", f->conflicts);
    json_list("defines", f->defines);
    json_list("sources", f->sources);
    json_list("pkg_config", f->packages);
    Words dependents = edges(q, f, 1);
    json_list("dependents", dependents);
    free(dependents.v);
    putchar('}');
}

int cfpkg_cmd_features(int argc, char **argv, int native) {
    FeatureQuery q = {.use_defaults = 1};
    char *name = NULL, *has = NULL;
    int filter = 0, quiet = 0, json = 0, show_tree = 0, reverse = 0;
    for (int i = 2; i < argc; i++) {
        char *s = argv[i];
        if (!strcmp(s, "-h") || !strcmp(s, "--help")) {
            help();
            return 0;
        }
        if (!strcmp(s, "-a") || !strcmp(s, "--all")) filter = 'a';
        else if (!strcmp(s, "-e") || !strcmp(s, "--enabled")) filter = 'e';
        else if (!strcmp(s, "-d") || !strcmp(s, "--disabled")) filter = 'd';
        else if (!strcmp(s, "-j") || !strcmp(s, "--json")) json = 1;
        else if (!strcmp(s, "--tree")) show_tree = 1;
        else if (!strcmp(s, "--reverse")) show_tree = reverse = 1;
        else if (!strcmp(s, "-q") || !strcmp(s, "--quiet")) quiet = 1;
        else if (feature_option(&q, argc, argv, &i)) continue;
        else if (!strcmp(s, "--has")) {
            if (++i == argc || *argv[i] == '-' || has) die("--has requires one name");
            has = argv[i];
        } else if (*s == '-' || name) die("unexpected argument '%s'", s);
        else name = s;
    }
    if (has && name) die("unexpected argument '%s'", name);
    if (native) native_feature_query(&q);
    else package_feature_query(&q);
    if (has) return !contains(q.active, has);

    int simulate = !filter && (!q.use_defaults || q.requested.n || q.disabled.n || q.all);
    Words seen = {0};
    if (show_tree + quiet + json > 1) die("choose one of --tree, --quiet or --json");
    if (name && !lookup_feature(&q, name)) die("unknown feature '%s'", name);
    if (json) {
        printf("{\"package\":");
        write_json_string(stdout, q.package);
        printf(",\"features\":[");
    } else if (!show_tree && !quiet && !name && !simulate)
        printf("%-18s %-10s %-16s %s\n", "NAME", "STATUS", "REQUIRES", "DESCRIPTION");
    size_t total = 0, enabled = 0;
    int emitted = 0;
    for (size_t i = 0; i < q.count; i++) {
        FeatureInfo *f = &q.items[i];
        if (name ? strcmp(name, f->name) : !strcmp(f->name, "default")) continue;
        int active = contains(q.active, f->name);
        total++;
        enabled += active;
        if ((filter == 'e' && !active) || (filter == 'd' && active)) continue;
        if (!name && simulate && !active) continue;
        if (json) {
            if (emitted++) putchar(',');
            json_feature(&q, f, active);
        } else if (show_tree) {
            if (!contains(seen, f->name)) tree(&q, f->name, reverse, 0, &seen);
        } else if (quiet) puts(f->name);
        else if (name) detail(f, active, contains(q.defaults, f->name));
        else if (simulate) printf("+ %s (%s)\n", f->name, reason(&q, f->name));
        else printf("%-18s %-10s %-16s %s\n", f->name, active ? "enabled" : "disabled",
                    join(f->requires), f->description);
    }
    if (json) printf("],\"enabled_count\":%zu,\"total\":%zu}\n", enabled, total);
    else if (!show_tree && !quiet && !name) printf("%zu/%zu features enabled\n", enabled, total);
    return 0;
}

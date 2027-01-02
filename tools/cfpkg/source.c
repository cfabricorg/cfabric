#define _POSIX_C_SOURCE 200809L

#include "source.h"

#include "archive.h"
#include "sha256.h"
#include "toml.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#include <process.h>
#define getcwd(buf, size) _getcwd(buf, (int)(size))
#define getpid _getpid
#define access(path, mode) _access(path, mode)
#define unlink _unlink
#define read(fd, buf, n) _read((fd), (buf), (unsigned int)(n))
#else
#include <unistd.h>
#endif

static void src_error(char *error, size_t error_size, const char *fmt, ...) {
    if (!error || !error_size) return;
    va_list args;
    va_start(args, fmt);
    vsnprintf(error, error_size, fmt, args);
    va_end(args);
}

static char *src_dup(const char *s, size_t n) {
    char *copy = (char *)malloc(n + 1);
    if (!copy) return NULL;
    if (n) memcpy(copy, s, n);
    copy[n] = '\0';
    return copy;
}

static char *src_dup_str(const char *s) {
    return src_dup(s ? s : "", s ? strlen(s) : 0);
}

static char *src_join(const char *a, const char *b) {
    size_t al = strlen(a), bl = strlen(b);
    while (al > 1 && a[al - 1] == '/') al--;
    char *out = (char *)malloc(al + 1 + bl + 1);
    if (!out) return NULL;
    memcpy(out, a, al);
    out[al] = '/';
    memcpy(out + al + 1, b, bl + 1);
    return out;
}

static char *src_normalize(const char *raw) {
    char cwd[4096];
    char *full = NULL;
    if (raw[0] == '/') {
        full = src_dup_str(raw);
    } else {
        if (!getcwd(cwd, sizeof(cwd))) return NULL;
        char *joined = src_join(cwd, raw);
        if (!joined) return NULL;
        full = joined;
    }
    if (!full) return NULL;
    size_t len = strlen(full);
    char **parts = (char **)malloc((len / 2 + 3) * sizeof(char *));
    if (!parts) {
        free(full);
        return NULL;
    }
    size_t count = 0;
    char *cur = full;
    while (*cur) {
        while (*cur == '/') cur++;
        if (!*cur) break;
        char *start = cur;
        while (*cur && *cur != '/') cur++;
        if (*cur) *cur++ = '\0';
        if (!strcmp(start, ".")) continue;
        if (!strcmp(start, "..")) {
            if (count) count--;
            continue;
        }
        parts[count++] = start;
    }
    size_t out_len = 1;
    for (size_t i = 0; i < count; i++) out_len += strlen(parts[i]) + 1;
    char *result = (char *)malloc(out_len + 1);
    if (!result) {
        free(parts);
        free(full);
        return NULL;
    }
    char *out = result;
    *out++ = '/';
    for (size_t i = 0; i < count; i++) {
        size_t plen = strlen(parts[i]);
        memcpy(out, parts[i], plen);
        out += plen;
        if (i + 1 < count) *out++ = '/';
    }
    *out = '\0';
    free(parts);
    free(full);
    return result;
}

static char *src_resolve(const char *base, const char *path) {
    if (!base || !path) return NULL;
    if (path[0] == '/') return src_normalize(path);
    char *joined = src_join(base, path);
    if (!joined) return NULL;
    char *normalized = src_normalize(joined);
    free(joined);
    return normalized;
}

static int src_is_dir_nolink(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode);
}

/* ------------------------------------------------------------------ */
/* Semver requirements                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
    long major, minor, patch;
    const char *pre;
    size_t pre_len;
    int has_minor, has_patch;
} SrcVer;

static int parse_num(const char **p, long *out) {
    if (**p < '0' || **p > '9') return 0;
    long v = 0;
    while (**p >= '0' && **p <= '9') {
        if (v > (LONG_MAX - 9) / 10) return 0;
        v = v * 10 + (**p - '0');
        (*p)++;
    }
    *out = v;
    return 1;
}

static int parse_src_ver(const char *text, size_t len, SrcVer *out) {
    memset(out, 0, sizeof(*out));
    const char *p = text;
    const char *end = text + len;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (!parse_num(&p, &out->major)) return 0;
    if (p < end && *p == '.') {
        p++;
        if (!parse_num(&p, &out->minor)) return 0;
        out->has_minor = 1;
    }
    if (p < end && *p == '.') {
        p++;
        if (!parse_num(&p, &out->patch)) return 0;
        out->has_patch = 1;
    }
    if (p < end && *p == '-') {
        p++;
        out->pre = p;
        while (p < end && *p != '+' && *p != ' ') p++;
        out->pre_len = (size_t)(p - out->pre);
    }
    if (p < end && *p == '+') {
        p++;
        while (p < end && *p != ' ') p++;
    }
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    return p == end && (out->pre_len > 0 || !out->pre || out->pre_len == 0);
}

static int cmp_pre(const SrcVer *a, const SrcVer *b) {
    if (!a->pre_len && !b->pre_len) return 0;
    if (!a->pre_len) return 1;
    if (!b->pre_len) return -1;
    size_t n = a->pre_len < b->pre_len ? a->pre_len : b->pre_len;
    int c = memcmp(a->pre, b->pre, n);
    if (c) return c < 0 ? -1 : 1;
    if (a->pre_len == b->pre_len) return 0;
    return a->pre_len < b->pre_len ? -1 : 1;
}

static int cmp_ver(const SrcVer *a, const SrcVer *b) {
    if (a->major != b->major) return a->major < b->major ? -1 : 1;
    if (a->minor != b->minor) return a->minor < b->minor ? -1 : 1;
    if (a->patch != b->patch) return a->patch < b->patch ? -1 : 1;
    return cmp_pre(a, b);
}

static int parse_req_ver(const char *text, size_t len, SrcVer *out,
                         int *wildcard_minor, int *wildcard_patch) {
    memset(out, 0, sizeof(*out));
    *wildcard_minor = 0;
    *wildcard_patch = 0;
    const char *p = text;
    const char *end = text + len;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p < end && (*p == '*' || *p == 'x' || *p == 'X')) {
        while (p < end) p++;
        return p == end;
    }
    if (!parse_num(&p, &out->major)) return 0;
    if (p < end && *p == '.') {
        p++;
        if (p < end && (*p == '*' || *p == 'x' || *p == 'X')) {
            *wildcard_minor = 1;
            p++;
        } else if (!parse_num(&p, &out->minor)) {
            return 0;
        } else {
            out->has_minor = 1;
        }
    }
    if (p < end && *p == '.') {
        p++;
        if (p < end && (*p == '*' || *p == 'x' || *p == 'X')) {
            *wildcard_patch = 1;
            p++;
        } else if (!parse_num(&p, &out->patch)) {
            return 0;
        } else {
            out->has_patch = 1;
        }
    }
    if (p < end && *p == '-') {
        p++;
        out->pre = p;
        while (p < end && *p != '+' && *p != ' ' && *p != '\t') p++;
        out->pre_len = (size_t)(p - out->pre);
    }
    if (p < end && *p == '+') {
        p++;
        while (p < end && *p != ' ' && *p != '\t') p++;
    }
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    return p == end;
}

static int comparator_match(const char *clause, size_t len, const SrcVer *v) {
    const char *p = clause;
    const char *end = clause + len;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    while (end > p && (end[-1] == ' ' || end[-1] == '\t')) end--;
    if (p == end) return 1;
    enum { OP_CARET, OP_TILDE, OP_EXACT, OP_GE, OP_GT, OP_LE, OP_LT, OP_ANY } op = OP_CARET;
    if (*p == '^') { op = OP_CARET; p++; }
    else if (*p == '~') { op = OP_TILDE; p++; }
    else if (*p == '=') { op = OP_EXACT; p++; }
    else if (p + 1 < end && p[0] == '>' && p[1] == '=') { op = OP_GE; p += 2; }
    else if (p + 1 < end && p[0] == '<' && p[1] == '=') { op = OP_LE; p += 2; }
    else if (*p == '>') { op = OP_GT; p++; }
    else if (*p == '<') { op = OP_LT; p++; }
    if (p < end && (*p == '*' || *p == 'x' || *p == 'X')) return 1;
    SrcVer r;
    int wm = 0, wp = 0;
    if (!parse_req_ver(p, (size_t)(end - p), &r, &wm, &wp)) return 0;
    /* Cargo semver: prerelease versions only match a comparator that names
     * a prerelease with the same major.minor.patch triple. Without this a
     * requirement like ^1.6.1 incorrectly accepts 2.0.0-rc.2 (which sorts
     * below the 2.0.0 upper bound). */
    if (v->pre_len &&
        (!r.pre_len || v->major != r.major || v->minor != r.minor ||
         v->patch != r.patch))
        return 0;
    if (wm || wp) {
        if (v->major != r.major) return 0;
        if (!wm && v->minor != r.minor) return 0;
        return 1;
    }
    SrcVer lo = r;
    SrcVer hi = r;
    int has_hi = 0;
    if (op == OP_CARET) {
        if (r.major > 0) {
            hi.major = r.major + 1; hi.minor = 0; hi.patch = 0; hi.pre = NULL; hi.pre_len = 0;
            has_hi = 1;
        } else if (r.minor > 0) {
            hi.major = 0; hi.minor = r.minor + 1; hi.patch = 0; hi.pre = NULL; hi.pre_len = 0;
            has_hi = 1;
        } else if (r.has_minor) {
            hi.major = 0; hi.minor = 0; hi.patch = r.patch + 1; hi.pre = NULL; hi.pre_len = 0;
            has_hi = 1;
        }
    } else if (op == OP_TILDE) {
        if (r.has_minor) {
            hi.major = r.major; hi.minor = r.minor + 1; hi.patch = 0; hi.pre = NULL; hi.pre_len = 0;
            has_hi = 1;
        } else {
            hi.major = r.major + 1; hi.minor = 0; hi.patch = 0; hi.pre = NULL; hi.pre_len = 0;
            has_hi = 1;
        }
    }
    switch (op) {
    case OP_EXACT:
        return v->major == r.major &&
               (!r.has_minor || v->minor == r.minor) &&
               (!r.has_patch || v->patch == r.patch) &&
               (!r.pre_len ? 1 : cmp_pre(v, &r) == 0);
    case OP_GE: return cmp_ver(v, &r) >= 0;
    case OP_GT: return cmp_ver(v, &r) > 0;
    case OP_LE: return cmp_ver(v, &r) <= 0;
    case OP_LT: return cmp_ver(v, &r) < 0;
    case OP_ANY: return 1;
    case OP_CARET:
    case OP_TILDE:
        if (cmp_ver(v, &lo) < 0) return 0;
        if (has_hi && cmp_ver(v, &hi) >= 0) return 0;
        return 1;
    }
    return 0;
}

int cfpkg_version_matches_req(const char *version, const char *req) {
    SrcVer v;
    if (!version || !req || !parse_src_ver(version, strlen(version), &v))
        return 0;
    const char *p = req;
    size_t n = strlen(req);
    if (!n) return 1;
    const char *end = req + n;
    while (p < end) {
        const char *comma = memchr(p, ',', (size_t)(end - p));
        const char *clause_end = comma ? comma : end;
        if (!comparator_match(p, (size_t)(clause_end - p), &v)) return 0;
        if (!comma) break;
        p = comma + 1;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Package identity and tree safety                                    */
/* ------------------------------------------------------------------ */

static int toml_string_copy(const CfPkgTomlValue *v, char **out) {
    if (!v || v->kind != CFPKG_TOML_STRING) return -1;
    char *s = src_dup(v->as.string.data, v->as.string.length);
    if (!s) return -1;
    *out = s;
    return 0;
}

static int read_identity_from_toml(const char *root, const char *filename,
                                   char **out_name, char **out_version,
                                   char *error, size_t error_size) {
    char *path = src_join(root, filename);
    if (!path) {
        src_error(error, error_size, "out of memory");
        return -1;
    }
    char *source = NULL;
    size_t length = 0;
    if (cfpkg_read_file(path, &source, &length, error, error_size) != 0) {
        free(path);
        return -1;
    }
    CfPkgTomlValue *doc = NULL;
    CfPkgTomlError terr;
    if (cfpkg_toml_parse(source, length, &doc, &terr) != 0) {
        src_error(error, error_size, "%s:%d:%d: %s", path, terr.line,
                  terr.column, terr.message);
        free(source);
        free(path);
        return -1;
    }
    free(source);
    const CfPkgTomlValue *pkg = cfpkg_toml_table_get(doc, "package");
    if (!pkg || pkg->kind != CFPKG_TOML_TABLE ||
        toml_string_copy(cfpkg_toml_table_get(pkg, "name"), out_name) != 0 ||
        toml_string_copy(cfpkg_toml_table_get(pkg, "version"), out_version) != 0) {
        src_error(error, error_size, "%s: package name/version missing", path);
        cfpkg_toml_free(doc);
        free(path);
        return -1;
    }
    cfpkg_toml_free(doc);
    free(path);
    return 0;
}

static int read_package_identity(const char *root, char **out_name,
                                 char **out_version, char *error,
                                 size_t error_size) {
    char *cargo = src_join(root, "Cargo.toml");
    char *cfabric = src_join(root, cfpkg_manifest_name(root));
    if (!cargo || !cfabric) {
        free(cargo);
        free(cfabric);
        src_error(error, error_size, "out of memory");
        return -1;
    }
    int rc;
    if (cfpkg_is_regular_file(cargo))
        rc = read_identity_from_toml(root, "Cargo.toml", out_name,
                                     out_version, error, error_size);
    else if (cfpkg_is_regular_file(cfabric))
        rc = read_identity_from_toml(root, cfpkg_manifest_name(root), out_name,
                                     out_version, error, error_size);
    else {
        src_error(error, error_size,
                  "crate '%s' has no Cargo.toml, cfpkg.toml or cfabric.toml", root);
        rc = -1;
    }
    free(cargo);
    free(cfabric);
    return rc;
}

static int check_tree_no_symlinks(const char *root, char *error,
                                  size_t error_size) {
    DIR *dir = opendir(root);
    if (!dir) {
        src_error(error, error_size, "cannot open '%s': %s", root,
                  strerror(errno));
        return -1;
    }
    int rc = 0;
    struct dirent *ent;
    while (!rc && (ent = readdir(dir)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..") ||
            !strcmp(ent->d_name, ".git"))
            continue;
        char *child = src_join(root, ent->d_name);
        if (!child) {
            src_error(error, error_size, "out of memory");
            rc = -1;
            break;
        }
        struct stat st;
        if (lstat(child, &st) != 0) {
            src_error(error, error_size, "cannot inspect '%s': %s", child,
                      strerror(errno));
            rc = -1;
        } else if (S_ISLNK(st.st_mode)) {
            src_error(error, error_size,
                      "external dependency contains symlink '%s'", child);
            rc = -1;
        } else if (S_ISDIR(st.st_mode)) {
            rc = check_tree_no_symlinks(child, error, error_size);
        }
        free(child);
    }
    closedir(dir);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Minimal .cargo-checksum.json verification                           */
/* ------------------------------------------------------------------ */

typedef struct {
    char *path;
    char *hash;
} ChecksumItem;

static void checksum_items_free(ChecksumItem *items, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(items[i].path);
        free(items[i].hash);
    }
    free(items);
}

static const char *json_skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static char *json_parse_string(const char **pp) {
    const char *p = *pp;
    if (*p != '"') return NULL;
    p++;
    size_t cap = 64, len = 0;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    while (*p && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\') {
            if (!*p) { free(out); return NULL; }
            char e = *p++;
            switch (e) {
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case '"': c = '"'; break;
            case '\\': c = '\\'; break;
            case '/': c = '/'; break;
            case 'u': {
                if (!p[0] || !p[1] || !p[2] || !p[3]) { free(out); return NULL; }
                unsigned cp = 0;
                for (int i = 0; i < 4; i++) {
                    char h = p[i];
                    cp <<= 4;
                    if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                    else { free(out); return NULL; }
                }
                p += 4;
                c = (unsigned char)(cp < 0x80 ? cp : '?');
                break;
            }
            default: c = (unsigned char)e; break;
            }
        }
        if (len + 2 > cap) {
            cap *= 2;
            char *grown = (char *)realloc(out, cap);
            if (!grown) { free(out); return NULL; }
            out = grown;
        }
        out[len++] = (char)c;
    }
    if (*p != '"') { free(out); return NULL; }
    out[len] = '\0';
    *pp = p + 1;
    return out;
}

static int verify_cargo_checksum(const char *root, char *error,
                                 size_t error_size) {
    char *meta_path = src_join(root, ".cargo-checksum.json");
    if (!meta_path) {
        src_error(error, error_size, "out of memory");
        return -1;
    }
    if (!cfpkg_is_regular_file(meta_path)) {
        free(meta_path);
        return 0;
    }
    char *source = NULL;
    size_t length = 0;
    if (cfpkg_read_file(meta_path, &source, &length, error, error_size) != 0) {
        free(meta_path);
        return -1;
    }
    const char *p = source;
    const char *files = strstr(p, "\"files\"");
    if (!files) {
        free(source);
        free(meta_path);
        return 0;
    }
    p = json_skip_ws(files + 7);
    if (*p != ':') { free(source); free(meta_path); return 0; }
    p = json_skip_ws(p + 1);
    if (*p != '{') { free(source); free(meta_path); return 0; }
    p++;
    ChecksumItem *items = NULL;
    size_t count = 0, cap = 0;
    int rc = 0;
    for (;;) {
        p = json_skip_ws(p);
        if (*p == '}') { p++; break; }
        if (*p == ',') { p++; continue; }
        char *rel = json_parse_string(&p);
        if (!rel) { src_error(error, error_size, "invalid .cargo-checksum.json"); rc = -1; break; }
        p = json_skip_ws(p);
        if (*p != ':') { free(rel); src_error(error, error_size, "invalid .cargo-checksum.json"); rc = -1; break; }
        p = json_skip_ws(p + 1);
        char *hash = json_parse_string(&p);
        if (!hash) { free(rel); src_error(error, error_size, "invalid .cargo-checksum.json"); rc = -1; break; }
        if (count == cap) {
            cap = cap ? cap * 2 : 16;
            ChecksumItem *grown = (ChecksumItem *)realloc(items, cap * sizeof(*grown));
            if (!grown) { free(rel); free(hash); src_error(error, error_size, "out of memory"); rc = -1; break; }
            items = grown;
        }
        items[count++] = (ChecksumItem){rel, hash};
    }
    for (size_t i = 0; rc == 0 && i < count; i++) {
        if (items[i].path[0] == '/' || strstr(items[i].path, "..")) {
            src_error(error, error_size, "unsafe path in .cargo-checksum.json: %s", items[i].path);
            rc = -1;
            break;
        }
        char *file_path = src_join(root, items[i].path);
        if (!file_path) { src_error(error, error_size, "out of memory"); rc = -1; break; }
        char *data = NULL;
        size_t data_len = 0;
        if (cfpkg_read_file(file_path, &data, &data_len, error, error_size) != 0) {
            free(file_path);
            rc = -1;
            break;
        }
        CfPkgSha256 sha;
        cfpkg_sha256_init(&sha);
        cfpkg_sha256_update(&sha, data, data_len);
        unsigned char digest[32];
        cfpkg_sha256_final(&sha, digest);
        char hex[65];
        cfpkg_sha256_hex(digest, hex);
        free(data);
        free(file_path);
        if (strcmp(hex, items[i].hash) != 0) {
            src_error(error, error_size,
                      "checksum mismatch for '%s' in '%s'", items[i].path, root);
            rc = -1;
            break;
        }
    }
    checksum_items_free(items, count);
    free(source);
    free(meta_path);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Registry/cache lookup                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    char *root;
    char *version;
    int require_cargo_ok;
} BestCandidate;

static void consider_candidate(BestCandidate *best, const char *root,
                               const char *pkg_name, const char *req,
                               int require_cargo_ok, char *error,
                               size_t error_size) {
    if (!src_is_dir_nolink(root)) return;
    if (require_cargo_ok) {
        char *ok = src_join(root, ".cargo-ok");
        if (!ok) return;
        int exists = cfpkg_is_regular_file(ok);
        free(ok);
        if (!exists) return;
    }
    char *name = NULL, *version = NULL;
    char local_error[256];
    if (read_package_identity(root, &name, &version, local_error,
                              sizeof(local_error)) != 0)
        return;
    if (strcmp(name, pkg_name) != 0 ||
        !cfpkg_version_matches_req(version, req)) {
        free(name);
        free(version);
        return;
    }
    SrcVer v, bv;
    if (!best->root || (parse_src_ver(version, strlen(version), &v) &&
                        parse_src_ver(best->version, strlen(best->version), &bv) &&
                        cmp_ver(&v, &bv) > 0)) {
        free(best->root);
        free(best->version);
        best->root = src_dup_str(root);
        best->version = src_dup_str(version);
    }
    free(name);
    free(version);
    (void)error;
    (void)error_size;
}

static void scan_candidates(const char *root, int depth, BestCandidate *best,
                            const char *pkg_name, const char *req,
                            int require_cargo_ok) {
    if (depth < 0 || !src_is_dir_nolink(root)) return;
    DIR *dir = opendir(root);
    if (!dir) return;
    /* Cargo extracts registry archives as <index>/<name>-<version>.
     * Avoid opening every unrelated Cargo.toml for each graph edge.
     * Vendor trees and git checkouts may use arbitrary directory names. */
    size_t name_len = strlen(pkg_name);
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
            continue;
        if (require_cargo_ok && depth == 1 &&
            (strncmp(ent->d_name, pkg_name, name_len) ||
             ent->d_name[name_len] != '-'))
            continue;
        char *child = src_join(root, ent->d_name);
        if (!child) continue;
        if (src_is_dir_nolink(child)) {
            consider_candidate(best, child, pkg_name, req, require_cargo_ok,
                               NULL, 0);
            if (depth > 1)
                scan_candidates(child, depth - 1, best, pkg_name, req,
                                require_cargo_ok);
        }
        free(child);
    }
    closedir(dir);
}

static char *env_or_null(const char *name) {
    const char *v = getenv(name);
    return v && v[0] ? src_dup_str(v) : NULL;
}

typedef struct {
    char *path;
    char *version;
} ArchiveCandidate;

static void consider_archive_candidate(ArchiveCandidate *best,
                                       const char *path, const char *pkg_name,
                                       const char *req) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t base_len = strlen(base);
    if (base_len <= 6 || strcmp(base + base_len - 6, ".crate") != 0) return;
    size_t stem_len = base_len - 6;
    size_t pkg_len = strlen(pkg_name);
    if (stem_len <= pkg_len + 1) return;
    if (memcmp(base, pkg_name, pkg_len) != 0 || base[pkg_len] != '-')
        return;
    const char *version = base + pkg_len + 1;
    size_t version_len = stem_len - (pkg_len + 1);
    char *version_copy = src_dup(version, version_len);
    if (!version_copy) return;
    if (!cfpkg_version_matches_req(version_copy, req)) {
        free(version_copy);
        return;
    }
    SrcVer v, bv;
    if (!best->path ||
        (parse_src_ver(version_copy, strlen(version_copy), &v) &&
         parse_src_ver(best->version, strlen(best->version), &bv) &&
         cmp_ver(&v, &bv) > 0)) {
        free(best->path);
        free(best->version);
        best->path = src_dup_str(path);
        best->version = version_copy;
    } else {
        free(version_copy);
    }
}

static void scan_archive_candidates(const char *root, int depth,
                                    ArchiveCandidate *best,
                                    const char *pkg_name, const char *req) {
    if (depth < 0 || !src_is_dir_nolink(root)) return;
    DIR *dir = opendir(root);
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        char *child = src_join(root, entry->d_name);
        if (!child) continue;
        struct stat st;
        if (lstat(child, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                if (depth > 1)
                    scan_archive_candidates(child, depth - 1, best, pkg_name,
                                            req);
            } else if (S_ISREG(st.st_mode)) {
                consider_archive_candidate(best, child, pkg_name, req);
            }
        }
        free(child);
    }
    closedir(dir);
}

static char *cfpkg_home_dir(void) {
    char *home = env_or_null("CFPKG_HOME");
    if (home) return home;
    char *user_home = env_or_null("HOME");
    if (!user_home) return NULL;
    home = src_join(user_home, ".cache/cfpkg");
    free(user_home);
    return home;
}

static int extract_archive_candidate(const ArchiveCandidate *candidate,
                                     const char *pkg_name, char **out_root,
                                     char *error, size_t error_size) {
    char *home = cfpkg_home_dir();
    if (!home) {
        src_error(error, error_size, "out of memory");
        return -1;
    }
    char *cache = src_join(home, "registry/src/cfabric-archives");
    free(home);
    if (!cache) {
        src_error(error, error_size, "out of memory");
        return -1;
    }
    if (cfpkg_mkdir_p(cache, error, error_size) != 0) {
        free(cache);
        return -1;
    }
    size_t top_len = strlen(pkg_name) + 1 + strlen(candidate->version) + 1;
    char *top = (char *)malloc(top_len);
    if (!top) {
        free(cache);
        src_error(error, error_size, "out of memory");
        return -1;
    }
    snprintf(top, top_len, "%s-%s", pkg_name, candidate->version);
    char *dest = src_join(cache, top);
    char tmp_name[CFPKG_PATH_MAX];
    int tn = snprintf(tmp_name, sizeof(tmp_name), ".tmp-%s-%ld", top,
                      (long)getpid());
    char *tmp = NULL;
    int result = -1;
    if (tn <= 0 || (size_t)tn >= sizeof(tmp_name) || !dest) {
        src_error(error, error_size, "archive extraction path is too long");
        goto done;
    }
    tmp = src_join(cache, tmp_name);
    if (!tmp || strlen(tmp) >= CFPKG_PATH_MAX) {
        src_error(error, error_size, "archive extraction path is too long");
        goto done;
    }
    char cleanup_error[128];
    if (cfpkg_remove_tree(tmp, cleanup_error, sizeof(cleanup_error)) != 0) {
        src_error(error, error_size, "%s", cleanup_error);
        goto done;
    }
    if (cfpkg_extract_crate_archive(candidate->path, top, tmp, error,
                                    error_size) != 0) {
        char ignored[128];
        (void)cfpkg_remove_tree(tmp, ignored, sizeof(ignored));
        goto done;
    }
    char *actual_name = NULL, *actual_version = NULL;
    char identity_error[192];
    if (read_package_identity(tmp, &actual_name, &actual_version,
                              identity_error, sizeof(identity_error)) != 0) {
        src_error(error, error_size, "invalid crate archive '%s': %s",
                  candidate->path, identity_error);
        free(actual_name);
        free(actual_version);
        char ignored[128];
        (void)cfpkg_remove_tree(tmp, ignored, sizeof(ignored));
        goto done;
    }
    if (strcmp(actual_name, pkg_name) != 0 ||
        strcmp(actual_version, candidate->version) != 0) {
        src_error(error, error_size,
                  "crate archive '%s' contains %s v%s, expected %s v%s",
                  candidate->path, actual_name, actual_version, pkg_name,
                  candidate->version);
        free(actual_name);
        free(actual_version);
        char ignored[128];
        (void)cfpkg_remove_tree(tmp, ignored, sizeof(ignored));
        goto done;
    }
    free(actual_name);
    free(actual_version);
    if (cfpkg_remove_tree(dest, cleanup_error, sizeof(cleanup_error)) != 0) {
        src_error(error, error_size, "%s", cleanup_error);
        goto done;
    }
    if (rename(tmp, dest) != 0) {
        src_error(error, error_size, "cannot finalize extracted crate '%s': %s",
                  top, strerror(errno));
        char ignored[128];
        (void)cfpkg_remove_tree(tmp, ignored, sizeof(ignored));
        goto done;
    }
    *out_root = src_dup_str(dest);
    if (!*out_root) {
        src_error(error, error_size, "out of memory");
        goto done;
    }
    result = 0;
done:
    free(tmp);
    free(dest);
    free(top);
    free(cache);
    return result;
}

/* ------------------------------------------------------------------ */
/* Online sparse-index registry support                                */
/* ------------------------------------------------------------------ */

static int online_enabled(void) {
    const char *offline = getenv("CFPKG_OFFLINE");
    return !(offline && offline[0] && strcmp(offline, "0") != 0);
}

static const char *online_env_or(const char *name, const char *fallback) {
    const char *value = getenv(name);
    return value && value[0] ? value : fallback;
}

static void registry_env_name(const char *registry, const char *suffix,
                              char *out, size_t out_size) {
    size_t pos = 0;
    int n = snprintf(out, out_size, "CFPKG_REGISTRY_");
    if (n < 0) { out[0] = '\0'; return; }
    pos = (size_t)n;
    if (registry) {
        for (const char *p = registry; *p && pos + 2 < out_size; p++) {
            char c = *p;
            if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
            else if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
                c = '_';
            out[pos++] = c;
        }
    }
    snprintf(out + pos, out_size - pos, "_%s", suffix);
}

static const char *registry_setting(const char *registry, const char *suffix,
                                    const char *global_env,
                                    const char *fallback) {
    if (registry && registry[0] && strcmp(registry, "crates-io") != 0 &&
        strcmp(registry, "crates.io") != 0) {
        char name[160];
        registry_env_name(registry, suffix, name, sizeof(name));
        const char *value = getenv(name);
        if (value && value[0]) return value;
    }
    return online_env_or(global_env, fallback);
}

static const char *registry_token(const char *registry) {
    if (!registry || !registry[0]) return NULL;
    char name[160];
    registry_env_name(registry, "TOKEN", name, sizeof(name));
    const char *token = getenv(name);
    if ((!token || !token[0]) &&
        (!strcmp(registry, "crates-io") || !strcmp(registry, "crates.io"))) {
        token = getenv("CFPKG_REGISTRY_TOKEN");
    }
    return token && token[0] ? token : NULL;
}

static char *online_join_url(const char *base, const char *relative) {
    size_t bl = strlen(base), rl = strlen(relative);
    char *out = (char *)malloc(bl + rl + 2);
    if (!out) return NULL;
    memcpy(out, base, bl);
    size_t pos = bl;
    while (pos > 0 && out[pos - 1] == '/') pos--;
    out[pos++] = '/';
    memcpy(out + pos, relative, rl + 1);
    return out;
}

static void online_sparse_index_path(const char *name, char *out,
                                     size_t out_size) {
    size_t n = strlen(name);
    if (n == 1)
        snprintf(out, out_size, "1/%s", name);
    else if (n == 2)
        snprintf(out, out_size, "2/%s", name);
    else if (n == 3)
        snprintf(out, out_size, "3/%c/%s", name[0], name);
    else
        snprintf(out, out_size, "%c%c/%c%c/%s", name[0], name[1], name[2],
                 name[3], name);
}

static int online_fetch_url_text(const char *url, const char *registry,
                                 char **out, size_t *length,
                                 char *error, size_t error_size) {
    if (!strncmp(url, "file://", 7)) {
        char *path = src_dup_str(url + 7);
        if (!path) {
            src_error(error, error_size, "out of memory");
            return -1;
        }
        int rc = cfpkg_read_file(path, out, length, error, error_size);
        free(path);
        return rc;
    }
    const char *curl = online_env_or("CFPKG_CURL", "curl");
    const char *token = registry_token(registry);
    char header[1024];
    if (token)
        snprintf(header, sizeof(header), "Authorization: Bearer %s", token);
    char *argv[12];
    size_t ai = 0;
    argv[ai++] = (char *)curl;
    argv[ai++] = (char *)"-fsSL";
    argv[ai++] = (char *)"--connect-timeout";
    argv[ai++] = (char *)"20";
    argv[ai++] = (char *)"--max-time";
    argv[ai++] = (char *)"120";
    if (token) { argv[ai++] = (char *)"-H"; argv[ai++] = header; }
    argv[ai++] = (char *)url;
    argv[ai] = NULL;
    int status = cfpkg_run_capture(argv, out, length);
    if (status != 0) {
        free(*out);
        *out = NULL;
        src_error(error, error_size,
                  "failed to fetch '%s' with %s (exit code %d)", url, curl,
                  status);
        return -1;
    }
    return 0;
}

static int online_fetch_url_file(const char *url, const char *registry,
                                 const char *dest,
                                 char *error, size_t error_size) {
    if (!strncmp(url, "file://", 7)) {
        char *path = src_dup_str(url + 7);
        if (!path) {
            src_error(error, error_size, "out of memory");
            return -1;
        }
        char *data = NULL;
        size_t length = 0;
        int rc = cfpkg_read_file(path, &data, &length, error, error_size);
        free(path);
        if (rc != 0) return -1;
        rc = cfpkg_write_file(dest, data, length, error, error_size);
        free(data);
        return rc;
    }
    const char *curl = online_env_or("CFPKG_CURL", "curl");
    const char *token = registry_token(registry);
    char header[1024];
    if (token)
        snprintf(header, sizeof(header), "Authorization: Bearer %s", token);
    (void)unlink(dest);
    char *argv[14];
    size_t ai = 0;
    argv[ai++] = (char *)curl;
    argv[ai++] = (char *)"-fsSL";
    argv[ai++] = (char *)"--connect-timeout";
    argv[ai++] = (char *)"20";
    argv[ai++] = (char *)"--max-time";
    argv[ai++] = (char *)"300";
    if (token) { argv[ai++] = (char *)"-H"; argv[ai++] = header; }
    argv[ai++] = (char *)"-o";
    argv[ai++] = (char *)dest;
    argv[ai++] = (char *)url;
    argv[ai] = NULL;
    int status = cfpkg_run_process(argv);
    if (status != 0) {
        (void)unlink(dest);
        src_error(error, error_size,
                  "failed to fetch '%s' with %s (exit code %d)", url, curl,
                  status);
        return -1;
    }
    return 0;
}

static int online_file_sha256(const char *path, char out_hex[65],
                              char *error, size_t error_size) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        src_error(error, error_size, "cannot open '%s': %s", path,
                  strerror(errno));
        return -1;
    }
    CfPkgSha256 sha;
    cfpkg_sha256_init(&sha);
    unsigned char buffer[8192];
    for (;;) {
        size_t got = fread(buffer, 1, sizeof(buffer), file);
        if (got) cfpkg_sha256_update(&sha, buffer, got);
        if (got < sizeof(buffer)) {
            if (ferror(file)) {
                fclose(file);
                src_error(error, error_size, "cannot read '%s'", path);
                return -1;
            }
            break;
        }
    }
    fclose(file);
    unsigned char digest[32];
    cfpkg_sha256_final(&sha, digest);
    cfpkg_sha256_hex(digest, out_hex);
    return 0;
}

static const char *online_json_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
        p++;
    return p;
}

static const char *online_json_string(const char *p, const char *end,
                                      char *out, size_t out_size) {
    if (p >= end || *p != '"') return NULL;
    p++;
    size_t used = 0;
    while (p < end) {
        char c = *p++;
        if (c == '"') {
            if (out && out_size) out[used < out_size ? used : out_size - 1] = '\0';
            return p;
        }
        if (c == '\\' && p < end) {
            char esc = *p++;
            switch (esc) {
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'u':
                if (p + 4 <= end) p += 4;
                c = '?';
                break;
            default: c = esc; break;
            }
        }
        if (out && used + 1 < out_size) out[used] = c;
        used++;
    }
    return NULL;
}

static const char *online_json_skip(const char *p, const char *end) {
    p = online_json_ws(p, end);
    if (p >= end) return NULL;
    if (*p == '"') return online_json_string(p, end, NULL, 0);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (p < end) {
            if (*p == '"') {
                p = online_json_string(p, end, NULL, 0);
                if (!p) return NULL;
                continue;
            }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') {
                depth--;
                if (depth == 0) return p + 1;
            }
            p++;
        }
        return NULL;
    }
    while (p < end && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
        p++;
    return p;
}

static int online_parse_index_line(const char *line, size_t length,
                                   char *version, size_t version_size,
                                   char *cksum, size_t cksum_size,
                                   int *yanked) {
    const char *p = line, *end = line + length;
    p = online_json_ws(p, end);
    if (p >= end || *p != '{') return -1;
    p++;
    version[0] = '\0';
    cksum[0] = '\0';
    *yanked = 0;
    while (p < end) {
        p = online_json_ws(p, end);
        if (p >= end || *p == '}') break;
        if (*p == ',') { p++; continue; }
        if (*p != '"') return -1;
        char key[64];
        p = online_json_string(p, end, key, sizeof(key));
        if (!p) return -1;
        p = online_json_ws(p, end);
        if (p >= end || *p != ':') return -1;
        p = online_json_ws(p + 1, end);
        if (!strcmp(key, "vers")) {
            p = online_json_string(p, end, version, version_size);
        } else if (!strcmp(key, "cksum")) {
            p = online_json_string(p, end, cksum, cksum_size);
        } else if (!strcmp(key, "yanked")) {
            if (end - p >= 4 && !memcmp(p, "true", 4)) {
                *yanked = 1;
                p += 4;
            } else if (end - p >= 5 && !memcmp(p, "false", 5)) {
                p += 5;
            } else {
                p = online_json_skip(p, end);
            }
        } else {
            p = online_json_skip(p, end);
        }
        if (!p) return -1;
    }
    return version[0] && cksum[0] ? 0 : -1;
}

static int online_valid_cksum(const char *cksum) {
    if (strlen(cksum) != 64) return 0;
    for (size_t i = 0; i < 64; i++) {
        char c = cksum[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
              (c >= 'A' && c <= 'F')))
            return 0;
    }
    return 1;
}

static int online_hash_equals(const char *actual, const char *expected) {
    for (size_t i = 0; i < 64; i++) {
        char a = actual[i], b = expected[i];
        if (a >= 'A' && a <= 'F') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'F') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return actual[64] == '\0' && expected[64] == '\0';
}

static int online_registry_metadata(const char *pkg_name, const char *req,
                                    const char *registry,
                                    char **out_version, char **out_cksum,
                                    char *error, size_t error_size) {
    const char *index_base = registry_setting(
        registry, "INDEX_URL", "CFPKG_INDEX_URL", "https://index.crates.io");
    char sparse[512];
    online_sparse_index_path(pkg_name, sparse, sizeof(sparse));
    char *url = online_join_url(index_base, sparse);
    if (!url) {
        src_error(error, error_size, "out of memory");
        return -1;
    }
    char *home = cfpkg_home_dir();
    if (!home) {
        free(url);
        src_error(error, error_size, "out of memory");
        return -1;
    }
    CfPkgSha256 isha;
    cfpkg_sha256_init(&isha);
    cfpkg_sha256_update(&isha, index_base, strlen(index_base));
    unsigned char idigest[32];
    cfpkg_sha256_final(&isha, idigest);
    char ihex[65];
    cfpkg_sha256_hex(idigest, ihex);
    ihex[16] = '\0';
    char cache_rel[128];
    snprintf(cache_rel, sizeof(cache_rel), "registry/index/cfabric-online/%s", ihex);
    char *cache_dir = src_join(home, cache_rel);
    free(home);
    if (!cache_dir) {
        free(url);
        src_error(error, error_size, "out of memory");
        return -1;
    }
    char *cache_file = src_join(cache_dir, pkg_name);
    if (!cache_file) {
        free(cache_dir);
        free(url);
        src_error(error, error_size, "out of memory");
        return -1;
    }
    char *text = NULL;
    size_t text_len = 0;
    const char *refresh_env = getenv("CFPKG_IGNORE_LOCK");
    int refresh = refresh_env && refresh_env[0] && strcmp(refresh_env, "0") != 0;
    if (cfpkg_is_regular_file(cache_file) && !refresh) {
        if (cfpkg_read_file(cache_file, &text, &text_len, error, error_size) != 0) {
            free(cache_file);
            free(cache_dir);
            free(url);
            return -1;
        }
    } else {
        if (online_fetch_url_text(url, registry, &text, &text_len, error, error_size) != 0) {
            free(cache_file);
            free(cache_dir);
            free(url);
            return -1;
        }
        if (cfpkg_mkdir_p(cache_dir, error, error_size) == 0)
            (void)cfpkg_write_file(cache_file, text, text_len, error, error_size);
    }
    free(cache_file);
    free(cache_dir);
    free(url);

    char best_version[128] = "";
    char best_cksum[128] = "";
    const char *p = text, *end = text + text_len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *line_end = nl ? nl : end;
        char version[128], cksum[128];
        int yanked = 0;
        if (online_parse_index_line(p, (size_t)(line_end - p), version,
                                    sizeof(version), cksum, sizeof(cksum),
                                    &yanked) == 0 &&
            !yanked && cfpkg_version_matches_req(version, req)) {
            SrcVer v, bv;
            if (!best_version[0] ||
                (parse_src_ver(version, strlen(version), &v) &&
                 parse_src_ver(best_version, strlen(best_version), &bv) &&
                 cmp_ver(&v, &bv) > 0)) {
                snprintf(best_version, sizeof(best_version), "%s", version);
                snprintf(best_cksum, sizeof(best_cksum), "%s", cksum);
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(text);
    if (!best_version[0] || !online_valid_cksum(best_cksum)) {
        src_error(error, error_size,
                  "no version of '%s' matching '%s' was found in the online registry",
                  pkg_name, req);
        return -1;
    }
    *out_version = src_dup_str(best_version);
    *out_cksum = src_dup_str(best_cksum);
    if (!*out_version || !*out_cksum) {
        free(*out_version);
        free(*out_cksum);
        *out_version = NULL;
        *out_cksum = NULL;
        src_error(error, error_size, "out of memory");
        return -1;
    }
    return 0;
}

static int online_registry_archive(const char *pkg_name, const char *version,
                                   const char *registry, const char *cksum,
                                   char **out_path,
                                   char *error, size_t error_size) {
    char *home = cfpkg_home_dir();
    if (!home) {
        src_error(error, error_size, "out of memory");
        return -1;
    }
    char *cache_dir = src_join(home, "registry/cache/cfabric-online");
    free(home);
    if (!cache_dir) {
        src_error(error, error_size, "out of memory");
        return -1;
    }
    if (cfpkg_mkdir_p(cache_dir, error, error_size) != 0) {
        free(cache_dir);
        return -1;
    }
    char filename[512];
    (void)snprintf(filename, sizeof(filename), "%s-%s.crate", pkg_name,
                   version);
    char *dest = src_join(cache_dir, filename);
    if (!dest) {
        free(cache_dir);
        src_error(error, error_size, "out of memory");
        return -1;
    }
    if (cfpkg_is_regular_file(dest)) {
        char actual[65];
        if (online_file_sha256(dest, actual, error, error_size) == 0 &&
            online_hash_equals(actual, cksum)) {
            free(cache_dir);
            *out_path = dest;
            return 0;
        }
        (void)unlink(dest);
    }
    char tmp_name[512];
    int tn = snprintf(tmp_name, sizeof(tmp_name), ".tmp-%s-%ld", filename,
                      (long)getpid());
    char *tmp = tn > 0 && (size_t)tn < sizeof(tmp_name)
                    ? src_join(cache_dir, tmp_name) : NULL;
    free(cache_dir);
    if (!tmp) {
        free(dest);
        src_error(error, error_size, "out of memory");
        return -1;
    }
    char relative[512];
    int rn = snprintf(relative, sizeof(relative), "%s/%s-%s.crate", pkg_name,
                      pkg_name, version);
    const char *crates_base = registry_setting(
        registry, "CRATES_URL", "CFPKG_CRATES_URL",
        "https://static.crates.io/crates");
    char *url = rn > 0 && (size_t)rn < sizeof(relative)
                    ? online_join_url(crates_base, relative) : NULL;
    if (!url) {
        free(tmp);
        free(dest);
        src_error(error, error_size, "out of memory");
        return -1;
    }
    if (online_fetch_url_file(url, registry, tmp, error, error_size) != 0) {
        free(url);
        free(tmp);
        free(dest);
        return -1;
    }
    free(url);
    char actual[65];
    if (online_file_sha256(tmp, actual, error, error_size) != 0) {
        free(tmp);
        free(dest);
        return -1;
    }
    if (!online_hash_equals(actual, cksum)) {
        src_error(error, error_size,
                  "checksum mismatch for downloaded crate '%s-%s' "
                  "(expected %s, got %s)",
                  pkg_name, version, cksum, actual);
        (void)unlink(tmp);
        free(tmp);
        free(dest);
        return -1;
    }
    (void)unlink(dest);
    if (rename(tmp, dest) != 0) {
        src_error(error, error_size, "cannot store downloaded crate '%s': %s",
                  dest, strerror(errno));
        (void)unlink(tmp);
        free(tmp);
        free(dest);
        return -1;
    }
    free(tmp);
    *out_path = dest;
    return 0;
}

typedef struct {
    char *version;
    char *path;
} LockedCandidate;

static char *lock_parse_quoted(const char *line, const char *key) {
    size_t kl = strlen(key);
    while (*line == ' ' || *line == '\t') line++;
    if (strncmp(line, key, kl) != 0) return NULL;
    line += kl;
    while (*line == ' ' || *line == '\t') line++;
    if (*line != '=') return NULL;
    line++;
    while (*line == ' ' || *line == '\t') line++;
    if (*line != '"') return NULL;
    line++;
    const char *end = strchr(line, '"');
    if (!end) return NULL;
    return src_dup(line, (size_t)(end - line));
}

static void lock_lookup_candidate(const char *workspace_base,
                                  const char *pkg_name, const char *req,
                                  LockedCandidate *out) {
    out->version = NULL;
    out->path = NULL;
    const char *ignore = getenv("CFPKG_IGNORE_LOCK");
    if (ignore && ignore[0] && strcmp(ignore, "0") != 0) return;
    if (!workspace_base || !pkg_name) return;
    char *lock_path = src_join(workspace_base, "cfpkg.lock");
    if (!lock_path) return;
    FILE *file = fopen(lock_path, "rb");
    free(lock_path);
    if (!file) return;
    char line[4096];
    char *name = NULL, *version = NULL, *path = NULL;
    int has_source = 0;
    int have_best = 0;
    SrcVer best_ver;
    memset(&best_ver, 0, sizeof(best_ver));
    while (fgets(line, sizeof(line), file)) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        char *trimmed = line;
        while (*trimmed == ' ' || *trimmed == '\t') trimmed++;
        if (!strncmp(trimmed, "[[package]]", 11) ||
            !strncmp(trimmed, "[[", 2)) {
            if (name && version && path && has_source && !strcmp(name, pkg_name) &&
                cfpkg_version_matches_req(version, req)) {
                SrcVer v;
                if (!have_best ||
                    (parse_src_ver(version, strlen(version), &v) &&
                     cmp_ver(&v, &best_ver) > 0)) {
                    free(out->version);
                    free(out->path);
                    out->version = src_dup_str(version);
                    out->path = src_dup_str(path);
                    have_best = 1;
                    if (parse_src_ver(version, strlen(version), &best_ver))
                        ; /* keep parsed best version */
                    else
                        memset(&best_ver, 0, sizeof(best_ver));
                }
            }
            free(name); free(version); free(path);
            name = version = path = NULL;
            has_source = 0;
            continue;
        }
        if (!name) name = lock_parse_quoted(trimmed, "name");
        else if (!version) version = lock_parse_quoted(trimmed, "version");
        else if (!path) path = lock_parse_quoted(trimmed, "path");
        else if (strncmp(trimmed, "source", 6) == 0 &&
                 strchr(trimmed, '=') != NULL)
            has_source = 1;
    }
    if (name && version && path && has_source && !strcmp(name, pkg_name) &&
        cfpkg_version_matches_req(version, req)) {
        SrcVer v;
        if (!have_best ||
            (parse_src_ver(version, strlen(version), &v) &&
             cmp_ver(&v, &best_ver) > 0)) {
            free(out->version);
            free(out->path);
            out->version = src_dup_str(version);
            out->path = src_dup_str(path);
        }
    }
    free(name); free(version); free(path);
    fclose(file);
}

static int resolve_registry(const char *workspace_base,
                            const CfPkgDependency *dep, char **out_root,
                            char *error, size_t error_size) {
    const char *pkg_name = dep->package ? dep->package : dep->name;
    const char *req = dep->version ? dep->version : "*";
    LockedCandidate locked;
    lock_lookup_candidate(workspace_base, pkg_name, req, &locked);
    if (locked.version && locked.path) {
        char *root = src_resolve(workspace_base, locked.path);
        if (root && src_is_dir_nolink(root)) {
            /* A locked path is not trusted blindly: revalidate it the
             * same way a freshly resolved candidate is validated. */
            int cargo_ok_required = 0;
            {
                char *cargo_home = env_or_null("CARGO_HOME");
                if (!cargo_home) {
                    char *uhome = env_or_null("HOME");
                    if (uhome) cargo_home = src_join(uhome, ".cargo");
                    free(uhome);
                }
                if (cargo_home) {
                    char *prefix = src_join(cargo_home, "registry/src");
                    if (prefix && !strncmp(root, prefix, strlen(prefix)) &&
                        (root[strlen(prefix)] == '/' || root[strlen(prefix)] == '\0'))
                        cargo_ok_required = 1;
                    free(prefix);
                    free(cargo_home);
                }
            }
            int usable = 1;
            if (cargo_ok_required) {
                char *ok = src_join(root, ".cargo-ok");
                if (!ok || access(ok, F_OK) != 0) usable = 0;
                free(ok);
            }
            if (usable) {
                if (check_tree_no_symlinks(root, error, error_size) != 0 ||
                    verify_cargo_checksum(root, error, error_size) != 0) {
                    free(locked.version);
                    free(locked.path);
                    free(root);
                    return -1;
                }
                free(locked.version);
                free(locked.path);
                *out_root = root;
                return 0;
            }
        }
        free(root);
    }
    const char *ignore_lock = getenv("CFPKG_IGNORE_LOCK");
    if (ignore_lock && ignore_lock[0] && strcmp(ignore_lock, "0") != 0 &&
        online_enabled()) {
        char *fv = NULL, *fc = NULL, *fp = NULL, *fr = NULL;
        char ferr[384];
        ferr[0] = '\0';
        if (online_registry_metadata(pkg_name, req, dep->registry, &fv, &fc,
                                     ferr, sizeof(ferr)) == 0 &&
            online_registry_archive(pkg_name, fv, dep->registry, fc, &fp,
                                    ferr, sizeof(ferr)) == 0) {
            ArchiveCandidate ac;
            memset(&ac, 0, sizeof(ac));
            ac.path = fp;
            ac.version = fv;
            if (extract_archive_candidate(&ac, pkg_name, &fr, ferr,
                                          sizeof(ferr)) == 0) {
                if (check_tree_no_symlinks(fr, error, error_size) == 0 &&
                    verify_cargo_checksum(fr, error, error_size) == 0) {
                    free(fv); free(fc); free(fp);
                    free(locked.version); free(locked.path);
                    *out_root = fr;
                    return 0;
                }
                char ignored[128];
                (void)cfpkg_remove_tree(fr, ignored, sizeof(ignored));
            }
        }
        free(fv); free(fc); free(fp);
    }
    char exact_req[256];
    const char *effective_req = req;
    if (locked.version) {
        int n = snprintf(exact_req, sizeof(exact_req), "=%s", locked.version);
        if (n > 0 && (size_t)n < sizeof(exact_req)) effective_req = exact_req;
    }
    BestCandidate best;
    memset(&best, 0, sizeof(best));
    char *vendor = src_join(workspace_base, "vendor");
    if (vendor) {
        scan_candidates(vendor, 1, &best, pkg_name, effective_req, 0);
        free(vendor);
    }
    char *home = env_or_null("CFPKG_HOME");
    if (!home) {
        char *uhome = env_or_null("HOME");
        if (uhome) home = src_join(uhome, ".cache/cfpkg");
        free(uhome);
    }
    if (home) {
        char *src_dir = src_join(home, "registry/src");
        if (src_dir) {
            scan_candidates(src_dir, 2, &best, pkg_name, effective_req, 0);
            free(src_dir);
        }
        char *registry = src_join(home, "registry");
        if (registry) {
            scan_candidates(registry, 2, &best, pkg_name, effective_req, 0);
            free(registry);
        }
        free(home);
    }
    const char *optin = getenv("CFPKG_USE_CARGO_CACHE");
    if (optin && optin[0] && strcmp(optin, "0") != 0) {
        char *cargo_home = env_or_null("CARGO_HOME");
        if (!cargo_home) {
            char *uhome = env_or_null("HOME");
            if (uhome) cargo_home = src_join(uhome, ".cargo");
            free(uhome);
        }
        if (cargo_home) {
            char *src_dir = src_join(cargo_home, "registry/src");
            if (src_dir) {
                scan_candidates(src_dir, 2, &best, pkg_name, effective_req, 1);
                free(src_dir);
            }
            free(cargo_home);
        }
    }
    ArchiveCandidate archive;
    memset(&archive, 0, sizeof(archive));
    char *archive_vendor = src_join(workspace_base, "vendor");
    if (archive_vendor) {
        scan_archive_candidates(archive_vendor, 1, &archive, pkg_name, effective_req);
        free(archive_vendor);
    }
    char *archive_home = cfpkg_home_dir();
    if (archive_home) {
        char *cache_dir = src_join(archive_home, "registry/cache");
        if (cache_dir) {
            scan_archive_candidates(cache_dir, 2, &archive, pkg_name, effective_req);
            free(cache_dir);
        }
        cache_dir = src_join(archive_home, "cache");
        if (cache_dir) {
            scan_archive_candidates(cache_dir, 2, &archive, pkg_name, effective_req);
            free(cache_dir);
        }
        free(archive_home);
    }
    const char *archive_optin = getenv("CFPKG_USE_CARGO_CACHE");
    if (archive_optin && archive_optin[0] &&
        strcmp(archive_optin, "0") != 0) {
        char *archive_cargo_home = env_or_null("CARGO_HOME");
        if (!archive_cargo_home) {
            char *user_home = env_or_null("HOME");
            if (user_home)
                archive_cargo_home = src_join(user_home, ".cargo");
            free(user_home);
        }
        if (archive_cargo_home) {
            char *cache_dir = src_join(archive_cargo_home, "registry/cache");
            if (cache_dir) {
                scan_archive_candidates(cache_dir, 2, &archive, pkg_name, effective_req);
                free(cache_dir);
            }
            free(archive_cargo_home);
        }
    }
    int use_archive = archive.path != NULL;
    if (use_archive && best.root) {
        SrcVer av, bv;
        if (!(parse_src_ver(archive.version, strlen(archive.version), &av) &&
              parse_src_ver(best.version, strlen(best.version), &bv) &&
              cmp_ver(&av, &bv) > 0))
            use_archive = 0;
    }
    if (use_archive) {
        char *extracted_root = NULL;
        if (extract_archive_candidate(&archive, pkg_name, &extracted_root,
                                      error, error_size) != 0) {
            free(archive.path);
            free(archive.version);
            free(best.root);
            free(best.version);
            free(locked.version);
            free(locked.path);
            return -1;
        }
        free(best.root);
        free(best.version);
        best.root = extracted_root;
        best.version = archive.version;
        archive.version = NULL;
    }
    free(archive.path);
    archive.path = NULL;
    free(archive.version);
    archive.version = NULL;
    if (!best.root && online_enabled()) {
        char *fetched_version = NULL;
        char *fetched_cksum = NULL;
        char fetch_error[384];
        fetch_error[0] = '\0';
        if (online_registry_metadata(pkg_name, effective_req, dep->registry,
                                     &fetched_version,
                                     &fetched_cksum, fetch_error,
                                     sizeof(fetch_error)) == 0) {
            char *fetched_path = NULL;
            if (online_registry_archive(pkg_name, fetched_version,
                                        dep->registry, fetched_cksum,
                                        &fetched_path,
                                        fetch_error, sizeof(fetch_error)) == 0) {
                ArchiveCandidate online_archive;
                memset(&online_archive, 0, sizeof(online_archive));
                online_archive.path = fetched_path;
                online_archive.version = fetched_version;
                char *extracted_root = NULL;
                if (extract_archive_candidate(&online_archive, pkg_name,
                                              &extracted_root, fetch_error,
                                              sizeof(fetch_error)) == 0) {
                    free(best.root);
                    free(best.version);
                    best.root = extracted_root;
                    best.version = src_dup_str(fetched_version);
                }
                fetched_version = NULL;
                free(fetched_path);
            }
        }
        free(fetched_version);
        free(fetched_cksum);
        if (best.root) {
            free(archive.path);
            free(archive.version);
            goto registry_ready;
        }
        if (fetch_error[0]) {
            src_error(error, error_size,
                      "registry dependency '%s' (%s) is not available offline "
                      "and online fetch failed: %s",
                      pkg_name, effective_req, fetch_error);
            free(best.version);
            free(archive.path);
            free(archive.version);
            free(locked.version);
            free(locked.path);
            return -1;
        }
    }
    if (!best.root) {
        src_error(error, error_size,
                  "registry dependency '%s' (%s) is not available offline; "
                  "vendor it in vendor/, prime CFPKG_HOME/registry/cache, or "
                  "extract it into CFPKG_HOME/registry/src",
                  pkg_name, effective_req);
        free(best.version);
        free(archive.path);
        free(archive.version);
        free(locked.version);
        free(locked.path);
        return -1;
    }
registry_ready:
    if (check_tree_no_symlinks(best.root, error, error_size) != 0 ||
        verify_cargo_checksum(best.root, error, error_size) != 0) {
        free(best.root);
        free(best.version);
        free(locked.version);
        free(locked.path);
        return -1;
    }
    *out_root = best.root;
    free(best.version);
    free(locked.version);
    free(locked.path);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Git dependencies                                                    */
/* ------------------------------------------------------------------ */

static int git_rev_parse(const char *repo, const char *spec, char **out_rev,
                         char *error, size_t error_size) {
    char full_spec[512];
    if (snprintf(full_spec, sizeof(full_spec), "%s^{commit}", spec) >=
        (int)sizeof(full_spec)) {
        src_error(error, error_size, "git ref is too long");
        return -1;
    }
    char *argv[] = {(char *)"git", (char *)"-c",
                    (char *)"core.hooksPath=/dev/null",
                    (char *)"-c", (char *)"core.fsmonitor=false",
                    (char *)"--no-pager", (char *)"-C", (char *)repo,
                    (char *)"rev-parse", (char *)"--verify", full_spec, NULL};
    char *output = NULL;
    size_t olen = 0;
    int status = cfpkg_run_capture(argv, &output, &olen);
    if (status != 0 || !output) {
        free(output);
        src_error(error, error_size, "cannot resolve git ref '%s' in '%s'",
                  spec, repo);
        return -1;
    }
    while (olen && (output[olen - 1] == '\n' || output[olen - 1] == '\r'))
        output[--olen] = '\0';
    if (olen < 7 || olen > 64) {
        free(output);
        src_error(error, error_size, "invalid git revision for '%s'", spec);
        return -1;
    }
    for (size_t i = 0; i < olen; i++) {
        char c = output[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
              (c >= 'A' && c <= 'F'))) {
            free(output);
            src_error(error, error_size, "invalid git revision for '%s'", spec);
            return -1;
        }
    }
    *out_rev = src_dup(output, olen);
    free(output);
    return *out_rev ? 0 : -1;
}

static int resolve_git(const char *workspace_base, const char *manifest_dir,
                       const CfPkgDependency *dep, char **out_root,
                       char **out_git, char **out_rev, char *error,
                       size_t error_size) {
    (void)workspace_base;
    const char *git = dep->git;
    char *local_path = NULL;
    if (!strncmp(git, "file://", 7)) {
        const char *p = git + 7;
        if (!strncmp(p, "localhost/", 10)) p += 9;
        local_path = src_normalize(p);
    } else if (git[0] == '/' || git[0] == '.' ||
               !strstr(git, "://")) {
        local_path = src_resolve(manifest_dir, git);
    }
    char *pkg_name = src_dup_str(dep->package ? dep->package : dep->name);
    if (!pkg_name) {
        free(local_path);
        src_error(error, error_size, "out of memory");
        return -1;
    }
    if (local_path) {
        if (!cfpkg_is_directory(local_path)) {
            src_error(error, error_size, "git dependency '%s': '%s' is not a directory",
                      dep->name, local_path);
            free(local_path);
            free(pkg_name);
            return -1;
        }
        const char *spec = dep->git_rev ? dep->git_rev :
                           (dep->git_tag ? dep->git_tag :
                            (dep->git_branch ? dep->git_branch : NULL));
        char *head = NULL;
        if (git_rev_parse(local_path, "HEAD", &head, error, error_size) != 0) {
            free(local_path);
            free(pkg_name);
            return -1;
        }
        char *wanted = NULL;
        if (spec) {
            if (git_rev_parse(local_path, spec, &wanted, error,
                              error_size) != 0) {
                free(head);
                free(local_path);
                free(pkg_name);
                return -1;
            }
            if (strcmp(head, wanted) != 0) {
                src_error(error, error_size,
                          "git dependency '%s': local checkout is at %s, "
                          "requested ref '%s' is %s; check it out explicitly",
                          dep->name, head, spec, wanted);
                free(head);
                free(wanted);
                free(local_path);
                free(pkg_name);
                return -1;
            }
            free(wanted);
        }
        if (check_tree_no_symlinks(local_path, error, error_size) != 0 ||
            verify_cargo_checksum(local_path, error, error_size) != 0) {
            free(head);
            free(local_path);
            free(pkg_name);
            return -1;
        }
        *out_root = local_path;
        *out_git = src_dup_str(dep->git);
        *out_rev = head;
        free(pkg_name);
        return 0;
    }
    /* Remote git URL: only local caches/vendored checkouts are supported. */
    BestCandidate best;
    memset(&best, 0, sizeof(best));
    const char *req = dep->version ? dep->version : "*";
    char *home = env_or_null("CFPKG_HOME");
    if (!home) {
        char *uhome = env_or_null("HOME");
        if (uhome) home = src_join(uhome, ".cache/cfpkg");
        free(uhome);
    }
    if (home) {
        char *checkouts = src_join(home, "git/checkouts");
        if (checkouts) {
            scan_candidates(checkouts, 3, &best, pkg_name, req, 0);
            free(checkouts);
        }
        free(home);
    }
    const char *optin = getenv("CFPKG_USE_CARGO_CACHE");
    if (optin && optin[0] && strcmp(optin, "0") != 0) {
        char *cargo_home = env_or_null("CARGO_HOME");
        if (!cargo_home) {
            char *uhome = env_or_null("HOME");
            if (uhome) cargo_home = src_join(uhome, ".cargo");
            free(uhome);
        }
        if (cargo_home) {
            char *checkouts = src_join(cargo_home, "git/checkouts");
            if (checkouts) {
                scan_candidates(checkouts, 3, &best, pkg_name, req, 0);
                free(checkouts);
            }
            free(cargo_home);
        }
    }
    const char *spec = dep->git_rev ? dep->git_rev :
                       (dep->git_tag ? dep->git_tag :
                        (dep->git_branch ? dep->git_branch : NULL));
    if (!best.root && online_enabled()) {
        char *home = cfpkg_home_dir();
        if (home) {
            CfPkgSha256 sha;
            cfpkg_sha256_init(&sha);
            cfpkg_sha256_update(&sha, dep->git, strlen(dep->git));
            if (spec) cfpkg_sha256_update(&sha, spec, strlen(spec));
            unsigned char digest[32];
            cfpkg_sha256_final(&sha, digest);
            char hex[65];
            cfpkg_sha256_hex(digest, hex);
            hex[16] = '\0';
            char *checkouts = src_join(home, "git/checkouts");
            char *dest = checkouts ? src_join(checkouts, hex) : NULL;
            int reusable = 0;
            if (dest && cfpkg_is_directory(dest)) {
                char *head_existing = NULL;
                if (git_rev_parse(dest, "HEAD", &head_existing, error,
                                  error_size) == 0) {
                    if (!spec) {
                        reusable = 1;
                    } else {
                        char *wanted_existing = NULL;
                        if (git_rev_parse(dest, spec, &wanted_existing, error,
                                          error_size) == 0 &&
                            !strcmp(head_existing, wanted_existing))
                            reusable = 1;
                        free(wanted_existing);
                    }
                }
                free(head_existing);
            }
            if (!reusable && checkouts && dest) {
                char rm_error[128];
                (void)cfpkg_remove_tree(dest, rm_error, sizeof(rm_error));
                size_t tmplen = strlen(dest) + 40;
                char *tmp = (char *)malloc(tmplen);
                if (tmp) snprintf(tmp, tmplen, "%s.tmp.%ld", dest,
                                  (long)getpid());
                if (tmp) {
                    char ignored[128];
                    (void)cfpkg_remove_tree(tmp, ignored, sizeof(ignored));
                    if (cfpkg_mkdir_p(checkouts, error, error_size) == 0) {
                        char *clone_args[] = {
                            (char *)"git", (char *)"-c",
                            (char *)"core.hooksPath=/dev/null",
                            (char *)"-c", (char *)"core.fsmonitor=false",
                            (char *)"clone", (char *)"--quiet",
                            (char *)dep->git, tmp, NULL};
                        int st = cfpkg_run_process(clone_args);
                        if (st == 0 && spec) {
                            char *co_args[] = {
                                (char *)"git", (char *)"-C", tmp,
                                (char *)"checkout", (char *)"--quiet",
                                (char *)"--detach", (char *)spec, NULL};
                            st = cfpkg_run_process(co_args);
                        }
                        if (st == 0 && rename(tmp, dest) == 0) {
                            reusable = 1;
                        } else if (st != 0) {
                            src_error(error, error_size,
                                      "failed to fetch git dependency '%s' from '%s'",
                                      dep->name, dep->git);
                        }
                    }
                    free(tmp);
                }
            }
            if (reusable)
                best.root = src_dup_str(dest);
            free(dest);
            free(checkouts);
            free(home);
        }
    }
    if (!best.root) {
        src_error(error, error_size,
                  "git dependency '%s' is not available offline; "
                  "use a local git checkout/cache or allow network fetch",
                  dep->name);
        free(best.version);
        free(pkg_name);
        return -1;
    }
    char *head = NULL;
    if (git_rev_parse(best.root, "HEAD", &head, error, error_size) != 0) {
        free(best.root);
        free(best.version);
        free(pkg_name);
        return -1;
    }
    if (spec) {
        char *wanted = NULL;
        if (git_rev_parse(best.root, spec, &wanted, error, error_size) != 0 ||
            strcmp(head, wanted) != 0) {
            src_error(error, error_size,
                      "git dependency '%s': cached checkout does not match ref '%s'",
                      dep->name, spec);
            free(wanted);
            free(head);
            free(best.root);
            free(best.version);
            free(pkg_name);
            return -1;
        }
        free(wanted);
    }
    if (check_tree_no_symlinks(best.root, error, error_size) != 0 ||
        verify_cargo_checksum(best.root, error, error_size) != 0) {
        free(head);
        free(best.root);
        free(best.version);
        free(pkg_name);
        return -1;
    }
    *out_root = best.root;
    *out_git = src_dup_str(dep->git);
    *out_rev = head;
    free(best.version);
    free(pkg_name);
    return 0;
}

int cfpkg_resolve_dependency(const char *workspace_base,
                             const char *manifest_dir,
                             const CfPkgDependency *dep,
                             char **out_root, char **out_source_kind,
                             char **out_git_url, char **out_git_rev,
                             char *error, size_t error_size) {
    *out_root = NULL;
    *out_source_kind = NULL;
    *out_git_url = NULL;
    *out_git_rev = NULL;
    if (dep->source == CFPKG_DEP_PATH) {
        char *root = src_resolve(manifest_dir, dep->path ? dep->path : "");
        if (!root) {
            src_error(error, error_size, "out of memory");
            return -1;
        }
        if (!cfpkg_is_directory(root)) {
            src_error(error, error_size,
                      "dependency '%s' path '%s' is not a directory",
                      dep->name, dep->path ? dep->path : "");
            free(root);
            return -1;
        }
        *out_root = root;
        *out_source_kind = src_dup_str("path");
        return *out_source_kind ? 0 : -1;
    }
    if (dep->source == CFPKG_DEP_REGISTRY) {
        if (resolve_registry(workspace_base, dep, out_root, error,
                             error_size) != 0)
            return -1;
        *out_source_kind = src_dup_str("registry");
        return *out_source_kind ? 0 : -1;
    }
    if (dep->source == CFPKG_DEP_GIT) {
        if (resolve_git(workspace_base, manifest_dir, dep, out_root,
                        out_git_url, out_git_rev, error, error_size) != 0)
            return -1;
        *out_source_kind = src_dup_str("git");
        return *out_source_kind ? 0 : -1;
    }
    src_error(error, error_size, "dependency '%s' has an unknown source",
              dep->name);
    return -1;
}

/* ------------------------------------------------------------------ */
/* Cargo.toml -> CfPkgManifest                                         */
/* ------------------------------------------------------------------ */

static char *dep_field_string(const CfPkgTomlValue *table, const char *key) {
    const CfPkgTomlValue *v = cfpkg_toml_table_get(table, key);
    if (!v || v->kind != CFPKG_TOML_STRING) return NULL;
    return src_dup(v->as.string.data, v->as.string.length);
}

static int parse_cargo_dependency(const char *dep_name,
                                  const CfPkgTomlValue *value,
                                  CfPkgDependency *out, char *error,
                                  size_t error_size) {
    memset(out, 0, sizeof(*out));
    out->name = src_dup_str(dep_name);
    if (!out->name) goto oom;
    out->default_features = 1;
    if (value->kind == CFPKG_TOML_STRING) {
        out->source = CFPKG_DEP_REGISTRY;
        out->version = src_dup(value->as.string.data, value->as.string.length);
        if (!out->version) goto oom;
        return 0;
    }
    if (value->kind != CFPKG_TOML_TABLE) {
        src_error(error, error_size, "dependency '%s' must be a string or table",
                  dep_name);
        return -1;
    }
    out->package = dep_field_string(value, "package");
    out->path = dep_field_string(value, "path");
    out->version = dep_field_string(value, "version");
    out->git = dep_field_string(value, "git");
    out->git_branch = dep_field_string(value, "branch");
    out->git_tag = dep_field_string(value, "tag");
    out->git_rev = dep_field_string(value, "rev");
    out->registry = dep_field_string(value, "registry");
    const CfPkgTomlValue *opt = cfpkg_toml_table_get(value, "optional");
    if (opt && opt->kind == CFPKG_TOML_BOOL) out->optional = opt->as.boolean;
    const CfPkgTomlValue *df = cfpkg_toml_table_get(value, "default-features");
    if (df && df->kind == CFPKG_TOML_BOOL) out->default_features = df->as.boolean;
    const CfPkgTomlValue *feats = cfpkg_toml_table_get(value, "features");
    if (feats && feats->kind == CFPKG_TOML_ARRAY) {
        out->features = feats->as.array.count
                            ? (char **)calloc(feats->as.array.count, sizeof(char *))
                            : NULL;
        if (feats->as.array.count && !out->features) goto oom;
        for (size_t i = 0; i < feats->as.array.count; i++) {
            const CfPkgTomlValue *f = feats->as.array.items[i];
            if (f->kind != CFPKG_TOML_STRING) continue;
            out->features[out->feature_count++] =
                src_dup(f->as.string.data, f->as.string.length);
            if (!out->features[out->feature_count - 1]) goto oom;
        }
    }
    if (out->git) {
        out->source = CFPKG_DEP_GIT;
        if (out->path) {
            src_error(error, error_size,
                      "dependency '%s': path and git are mutually exclusive",
                      dep_name);
            return -1;
        }
    } else if (out->path) {
        out->source = CFPKG_DEP_PATH;
    } else if (out->version) {
        out->source = CFPKG_DEP_REGISTRY;
    } else {
        src_error(error, error_size,
                  "dependency '%s' has no path, version or git source", dep_name);
        return -1;
    }
    return 0;
oom:
    src_error(error, error_size, "out of memory");
    return -1;
}

static void free_cargo_dep(CfPkgDependency *d) {
    free(d->name);
    free(d->path);
    free(d->package);
    free(d->version);
    free(d->git);
    free(d->git_branch);
    free(d->git_tag);
    free(d->git_rev);
    free(d->registry);
    for (size_t i = 0; i < d->feature_count; i++) free(d->features[i]);
    free(d->features);
    memset(d, 0, sizeof(*d));
}

static int append_cargo_dep_table(CfPkgManifest *m,
                                  const CfPkgTomlValue *deps,
                                  int skip_duplicates, char *error,
                                  size_t error_size) {
    if (!deps || deps->kind != CFPKG_TOML_TABLE || !deps->as.table.count)
        return 0;
    for (size_t i = 0; i < deps->as.table.count; i++) {
        CfPkgTomlEntry *e = &deps->as.table.entries[i];
        char *dn = src_dup(e->key, e->key_len);
        if (!dn) goto oom;
        const CfPkgTomlValue *dw = cfpkg_toml_table_get(e->value, "workspace");
        if (dw && dw->kind == CFPKG_TOML_BOOL && dw->as.boolean) {
            free(dn);
            continue; /* external vendored crates do not need workspace inheritance */
        }
        int duplicate = 0;
        if (skip_duplicates) {
            for (size_t j = 0; j < m->dependency_count; j++) {
                if (!strcmp(m->dependencies[j].name, dn)) {
                    duplicate = 1;
                    break;
                }
            }
        }
        if (duplicate) {
            free(dn);
            continue;
        }
        CfPkgDependency *grown = (CfPkgDependency *)realloc(
            m->dependencies, (m->dependency_count + 1) * sizeof(*grown));
        if (!grown) {
            free(dn);
            goto oom;
        }
        m->dependencies = grown;
        CfPkgDependency *dep = &m->dependencies[m->dependency_count];
        memset(dep, 0, sizeof(*dep));
        if (parse_cargo_dependency(dn, e->value, dep, error, error_size) != 0) {
            free_cargo_dep(dep);
            free(dn);
            return -1;
        }
        free(dn);
        m->dependency_count++;
    }
    return 0;
oom:
    src_error(error, error_size, "out of memory");
    return -1;
}

typedef struct {
    const char *p;
    const char *end;
} CargoCfgParser;

static void cfg_skip_ws(CargoCfgParser *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' ||
                             *c->p == '\r' || *c->p == '\n'))
        c->p++;
}

static int cfg_ident(CargoCfgParser *c, char *out, size_t out_size) {
    cfg_skip_ws(c);
    const char *start = c->p;
    while (c->p < c->end &&
           ((*c->p >= 'a' && *c->p <= 'z') || (*c->p >= 'A' && *c->p <= 'Z') ||
            (*c->p >= '0' && *c->p <= '9') || *c->p == '_' || *c->p == '-'))
        c->p++;
    size_t len = (size_t)(c->p - start);
    if (!len || len >= out_size) return 0;
    memcpy(out, start, len);
    out[len] = '\0';
    return 1;
}

static int cfg_string(CargoCfgParser *c, char *out, size_t out_size) {
    cfg_skip_ws(c);
    if (c->p >= c->end || (*c->p != '"' && *c->p != '\'')) return 0;
    char quote = *c->p++;
    size_t used = 0;
    while (c->p < c->end && *c->p != quote) {
        char ch = *c->p++;
        if (ch == '\\' && c->p < c->end && quote == '"') ch = *c->p++;
        if (used + 1 < out_size) out[used] = ch;
        used++;
    }
    if (c->p >= c->end || *c->p != quote) return 0;
    c->p++;
    if (used >= out_size) return 0;
    out[used] = '\0';
    return 1;
}

static int cfg_host_atom(const char *name, const char *value) {
#if defined(_WIN32)
    const char *host_os = "windows";
    const char *host_family = "windows";
#elif defined(__APPLE__)
    const char *host_os = "macos";
    const char *host_family = "unix";
#elif defined(__linux__)
    const char *host_os = "linux";
    const char *host_family = "unix";
#elif defined(__FreeBSD__)
    const char *host_os = "freebsd";
    const char *host_family = "unix";
#else
    const char *host_os = "unknown";
    const char *host_family = "unix";
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    const char *host_arch = "aarch64";
#elif defined(__x86_64__) || defined(_M_X64)
    const char *host_arch = "x86_64";
#elif defined(__i386__) || defined(_M_IX86)
    const char *host_arch = "x86";
#elif defined(__arm__) || defined(_M_ARM)
    const char *host_arch = "arm";
#elif defined(__riscv) && __riscv_xlen == 64
    const char *host_arch = "riscv64";
#else
    const char *host_arch = "unknown";
#endif
    if (!value) {
        if (!strcmp(name, "unix")) return strcmp(host_family, "unix") == 0;
        if (!strcmp(name, "windows")) return strcmp(host_family, "windows") == 0;
        if (!strcmp(name, "wasm")) return strcmp(host_family, "wasm") == 0;
        if (!strcmp(name, "debug_assertions")) return 0;
        return 0;
    }
    if (!strcmp(name, "target_os")) return !strcmp(value, host_os);
    if (!strcmp(name, "target_family")) return !strcmp(value, host_family);
    if (!strcmp(name, "target_arch")) return !strcmp(value, host_arch);
    if (!strcmp(name, "target_pointer_width"))
        return !strcmp(value, sizeof(void *) == 8 ? "64" : "32");
    if (!strcmp(name, "target_endian")) {
        const unsigned x = 1;
        return !strcmp(value, *(const unsigned char *)&x ? "little" : "big");
    }
    if (!strcmp(name, "target_env")) {
#if defined(_WIN32)
        return !strcmp(value, "msvc");
#else
        return !strcmp(value, "gnu");
#endif
    }
    if (!strcmp(name, "target_vendor")) {
#if defined(__APPLE__)
        return !strcmp(value, "apple");
#elif defined(_WIN32)
        return !strcmp(value, "pc");
#else
        return !strcmp(value, "unknown");
#endif
    }
    return 0;
}

static int cfg_parse_expr(CargoCfgParser *c);

static int cfg_parse_list(CargoCfgParser *c, const char *kind) {
    cfg_skip_ws(c);
    if (c->p >= c->end || *c->p != '(') return 0;
    c->p++;
    int result = !strcmp(kind, "all");
    if (!strcmp(kind, "not")) {
        int value = cfg_parse_expr(c);
        cfg_skip_ws(c);
        if (c->p >= c->end || *c->p != ')') return 0;
        c->p++;
        return !value;
    }
    for (;;) {
        cfg_skip_ws(c);
        if (c->p < c->end && *c->p == ')') {
            c->p++;
            return result;
        }
        int value = cfg_parse_expr(c);
        if (!strcmp(kind, "any")) result = result || value;
        else result = result && value;
        cfg_skip_ws(c);
        if (c->p < c->end && *c->p == ',') {
            c->p++;
            continue;
        }
        if (c->p < c->end && *c->p == ')') {
            c->p++;
            return result;
        }
        return 0;
    }
}

static int cfg_parse_expr(CargoCfgParser *c) {
    cfg_skip_ws(c);
    char name[64];
    if (!cfg_ident(c, name, sizeof(name))) return 0;
    if (!strcmp(name, "any") || !strcmp(name, "all") || !strcmp(name, "not"))
        return cfg_parse_list(c, name);
    cfg_skip_ws(c);
    if (c->p < c->end && *c->p == '=') {
        c->p++;
        char value[128];
        if (!cfg_string(c, value, sizeof(value))) return 0;
        return cfg_host_atom(name, value);
    }
    return cfg_host_atom(name, NULL);
}

int cfpkg_cargo_target_matches_host(const char *raw_key, size_t raw_len) {
    char key[512];
    size_t len = raw_len;
    if (len + 1 >= sizeof(key)) return 0;
    memcpy(key, raw_key, len);
    key[len] = '\0';
    if (len >= 2 && (key[0] == '\'' || key[0] == '"') && key[len - 1] == key[0]) {
        memmove(key, key + 1, len - 2);
        len -= 2;
        key[len] = '\0';
    }
    if (len >= 4 && !strncmp(key, "cfg(", 4)) {
        CargoCfgParser c;
        c.p = key + 4;
        c.end = key + len;
        cfg_skip_ws(&c);
        int value = cfg_parse_expr(&c);
        cfg_skip_ws(&c);
        return value && c.p < c.end && *c.p == ')';
    }
#if defined(__APPLE__) && defined(__aarch64__)
    const char *triple = "aarch64-apple-darwin";
#elif defined(__APPLE__) && defined(__x86_64__)
    const char *triple = "x86_64-apple-darwin";
#elif defined(__linux__) && defined(__x86_64__)
    const char *triple = "x86_64-unknown-linux-gnu";
#elif defined(__linux__) && defined(__aarch64__)
    const char *triple = "aarch64-unknown-linux-gnu";
#else
    const char *triple = "";
#endif
    return triple[0] && !strcmp(key, triple);
}

static int parse_cargo_manifest_source(const char *root, const char *source,
                                       size_t length, CfPkgManifest **out,
                                       char *error, size_t error_size) {
    (void)root;
    CfPkgTomlValue *doc = NULL;
    CfPkgTomlError terr;
    if (cfpkg_toml_parse(source, length, &doc, &terr) != 0) {
        src_error(error, error_size, "Cargo.toml:%d:%d: %s", terr.line,
                  terr.column, terr.message);
        return -1;
    }
    const CfPkgTomlValue *pkg = cfpkg_toml_table_get(doc, "package");
    if (!pkg || pkg->kind != CFPKG_TOML_TABLE) {
        src_error(error, error_size, "Cargo.toml: missing [package] table");
        cfpkg_toml_free(doc);
        return -1;
    }
    CfPkgManifest *m = (CfPkgManifest *)calloc(1, sizeof(*m));
    if (!m) {
        cfpkg_toml_free(doc);
        src_error(error, error_size, "out of memory");
        return -1;
    }
    m->name = dep_field_string(pkg, "name");
    m->version = dep_field_string(pkg, "version");
    if (!m->name || !m->version) {
        src_error(error, error_size, "Cargo.toml: package name/version missing");
        goto fail;
    }
    if (!cfpkg_valid_package_name(m->name) ||
        !cfpkg_valid_semver(m->version)) {
        src_error(error, error_size, "Cargo.toml: invalid package name/version");
        goto fail;
    }
    m->language = src_dup_str("rust");
    m->kind = src_dup_str("lib");
    m->lax_features = 1;
    m->build_disabled = 0;
    {
        const CfPkgTomlValue *build = cfpkg_toml_table_get(pkg, "build");
        if (build && build->kind == CFPKG_TOML_BOOL && !build->as.boolean) {
            m->build_disabled = 1;
        } else if (build && build->kind == CFPKG_TOML_STRING) {
            m->build_script_path = dep_field_string(pkg, "build");
        } else if (!build) {
            char *candidate = src_join(root, "build.rs");
            if (candidate && cfpkg_is_regular_file(candidate))
                m->build_script_path = src_dup_str("build.rs");
            free(candidate);
        } else if (build) {
            src_error(error, error_size, "Cargo.toml: invalid package.build");
            goto fail;
        }
    }
    m->has_package = 1;
    m->has_lib = 1;
    const CfPkgTomlValue *lib = cfpkg_toml_table_get(doc, "lib");
    if (lib && lib->kind == CFPKG_TOML_TABLE) {
        const CfPkgTomlValue *pm = cfpkg_toml_table_get(lib, "proc-macro");
        if (pm && pm->kind == CFPKG_TOML_BOOL && pm->as.boolean)
            m->is_proc_macro = 1;
        m->lib_name = dep_field_string(lib, "name");
        m->lib_path = dep_field_string(lib, "path");
    }
    if (!m->lib_path) m->lib_path = src_dup_str("src/lib.rs");
    if (!m->lib_name && m->name) {
        char *ln = src_dup_str(m->name);
        if (ln) {
            for (char *p = ln; *p; p++)
                if (*p == '-') *p = '_';
            m->lib_name = ln;
        }
    }
    /* Keep host tools out of the target dependency graph. */
    const CfPkgTomlValue *build_deps = cfpkg_toml_table_get(doc, "build-dependencies");
    if (append_cargo_dep_table(m, build_deps, 0, error, error_size) != 0)
        goto fail;
    m->build_dependencies = m->dependencies;
    m->build_dependency_count = m->dependency_count;
    m->dependencies = NULL;
    m->dependency_count = 0;
    const CfPkgTomlValue *deps = cfpkg_toml_table_get(doc, "dependencies");
    if (append_cargo_dep_table(m, deps, 0, error, error_size) != 0)
        goto fail;
    const CfPkgTomlValue *targets = cfpkg_toml_table_get(doc, "target");
    if (targets && targets->kind == CFPKG_TOML_TABLE) {
        for (size_t ti = 0; ti < targets->as.table.count; ti++) {
            CfPkgTomlEntry *te = &targets->as.table.entries[ti];
            if (!te->value || te->value->kind != CFPKG_TOML_TABLE) continue;
            if (!cfpkg_cargo_target_matches_host(te->key, te->key_len)) continue;
            const CfPkgTomlValue *tdeps =
                cfpkg_toml_table_get(te->value, "dependencies");
            if (append_cargo_dep_table(m, tdeps, 1, error, error_size) != 0)
                goto fail;
        }
    }
    const CfPkgTomlValue *feats = cfpkg_toml_table_get(doc, "features");
    if (feats && feats->kind == CFPKG_TOML_TABLE && feats->as.table.count) {
        m->features = (CfPkgFeature *)calloc(feats->as.table.count,
                                             sizeof(*m->features));
        if (!m->features) goto oom;
        for (size_t i = 0; i < feats->as.table.count; i++) {
            CfPkgTomlEntry *e = &feats->as.table.entries[i];
            if (!e->value || e->value->kind != CFPKG_TOML_ARRAY) continue;
            CfPkgFeature *f = &m->features[m->feature_count];
            f->name = src_dup(e->key, e->key_len);
            if (!f->name) goto oom;
            f->members = e->value->as.array.count
                             ? (char **)calloc(e->value->as.array.count,
                                               sizeof(char *))
                             : NULL;
            if (e->value->as.array.count && !f->members) goto oom;
            for (size_t j = 0; j < e->value->as.array.count; j++) {
                const CfPkgTomlValue *v = e->value->as.array.items[j];
                if (v->kind != CFPKG_TOML_STRING) continue;
                f->members[f->member_count++] =
                    src_dup(v->as.string.data, v->as.string.length);
                if (!f->members[f->member_count - 1]) goto oom;
            }
            m->feature_count++;
        }
    }
    cfpkg_toml_free(doc);
    *out = m;
    return 0;
oom:
    src_error(error, error_size, "out of memory");
fail:
    cfpkg_manifest_free(m);
    cfpkg_toml_free(doc);
    return -1;
}

int cfpkg_load_crate_manifest(const char *root, CfPkgManifest **out,
                              char *error, size_t error_size) {
    char *cfabric = src_join(root, cfpkg_manifest_name(root));
    if (!cfabric) {
        src_error(error, error_size, "out of memory");
        return -1;
    }
    if (cfpkg_is_regular_file(cfabric)) {
        char *source = NULL;
        size_t length = 0;
        if (cfpkg_read_file(cfabric, &source, &length, error,
                            error_size) != 0) {
            free(cfabric);
            return -1;
        }
        CfPkgManifestError merr;
        int rc = cfpkg_manifest_parse(source, length, out, &merr);
        if (rc != 0) {
            src_error(error, error_size, "%s:%d:%d: %s", cfabric, merr.line,
                      merr.column, merr.message);
            free(source);
            free(cfabric);
            return -1;
        }
        free(source);
        free(cfabric);
        return 0;
    }
    free(cfabric);
    char *cargo = src_join(root, "Cargo.toml");
    if (!cargo) {
        src_error(error, error_size, "out of memory");
        return -1;
    }
    char *source = NULL;
    size_t length = 0;
    if (cfpkg_read_file(cargo, &source, &length, error, error_size) != 0) {
        free(cargo);
        return -1;
    }
    int rc = parse_cargo_manifest_source(root, source, length, out, error,
                                         error_size);
    free(source);
    free(cargo);
    return rc;
}

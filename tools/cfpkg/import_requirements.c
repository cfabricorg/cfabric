#define _POSIX_C_SOURCE 200809L

#include "import_requirements.h"

#include "sha256.h"
#include "util.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *xstrdup_n(const char *s, size_t n) {
    char *p = (char *)malloc(n + 1);
    if (!p) return NULL;
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static char *normalize_mod_name(const char *name) {
    size_t len = strlen(name);
    char *out = (char *)malloc(len + 1);
    if (!out) return NULL;
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        if (c == '-' || c == '.') out[i] = '_';
        else out[i] = (char)tolower((unsigned char)c);
    }
    out[len] = '\0';
    return out;
}

void cfpkg_reqs_free(CfPkgReq *reqs, size_t count) {
    if (!reqs) return;
    for (size_t i = 0; i < count; i++) {
        free(reqs[i].name);
        free(reqs[i].mod_name);
        free(reqs[i].version);
    }
    free(reqs);
}

int cfpkg_parse_requirements(const char *text, CfPkgReq **out, size_t *out_count,
                             char *error, size_t error_size) {
    *out = NULL;
    *out_count = 0;
    if (!text) return 0;

    CfPkgReq *list = NULL;
    size_t count = 0, cap = 0;
    const char *p = text;
    while (*p) {
        const char *line = p;
        while (*p && *p != '\n' && *p != '\r') p++;
        size_t len = (size_t)(p - line);
        if (*p == '\r') p++;
        if (*p == '\n') p++;

        /* Strip inline comment '#' */
        for (size_t i = 0; i < len; i++) {
            if (line[i] == '#') {
                len = i;
                break;
            }
        }
        /* Trim leading/trailing whitespace */
        size_t s = 0;
        while (s < len && isspace((unsigned char)line[s])) s++;
        while (len > s && isspace((unsigned char)line[len - 1])) len--;
        if (s == len) continue;
        if (line[s] == '-') continue; /* skip pip flags like -r / --index-url */

        /* Strip environment marker '; ...' */
        for (size_t i = s; i < len; i++) {
            if (line[i] == ';') {
                len = i;
                while (len > s && isspace((unsigned char)line[len - 1])) len--;
                break;
            }
        }

        /* Read package name */
        size_t nstart = s;
        size_t nend = nstart;
        while (nend < len && (isalnum((unsigned char)line[nend]) ||
                              line[nend] == '-' || line[nend] == '_' || line[nend] == '.'))
            nend++;
        if (nend == nstart) {
            if (error && error_size)
                snprintf(error, error_size, "invalid requirement line: '%.*s'",
                         (int)(len - s), line + s);
            cfpkg_reqs_free(list, count);
            return -1;
        }
        char *name = xstrdup_n(line + nstart, nend - nstart);
        char *mod = name ? normalize_mod_name(name) : NULL;
        if (!name || !mod) {
            free(name);
            free(mod);
            if (error && error_size) snprintf(error, error_size, "out of memory");
            cfpkg_reqs_free(list, count);
            return -1;
        }

        /* Skip optional extras [...] */
        size_t pos = nend;
        if (pos < len && line[pos] == '[') {
            while (pos < len && line[pos] != ']') pos++;
            if (pos < len) pos++;
        }
        while (pos < len && isspace((unsigned char)line[pos])) pos++;

        /* Extract exact pin '==ver' (for >= / ~= leave version NULL -> latest) */
        char *version = NULL;
        if (pos + 2 <= len && line[pos] == '=' && line[pos + 1] == '=') {
            pos += 2;
            while (pos < len && isspace((unsigned char)line[pos])) pos++;
            size_t vstart = pos;
            while (pos < len && !isspace((unsigned char)line[pos]) && line[pos] != ',') pos++;
            if (pos > vstart)
                version = xstrdup_n(line + vstart, pos - vstart);
        }

        if (count == cap) {
            size_t ncap = cap ? cap * 2 : 8;
            CfPkgReq *grown = (CfPkgReq *)realloc(list, ncap * sizeof(*grown));
            if (!grown) {
                free(name);
                free(mod);
                free(version);
                if (error && error_size) snprintf(error, error_size, "out of memory");
                cfpkg_reqs_free(list, count);
                return -1;
            }
            list = grown;
            cap = ncap;
        }
        list[count++] = (CfPkgReq){.name = name, .mod_name = mod, .version = version};
    }

    *out = list;
    *out_count = count;
    return 0;
}

/* Minimal JSON string field finder inside a slice [start, end). */
static int json_find_str(const char *start, const char *end, const char *key,
                         char *out, size_t out_size) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    size_t plen = strlen(pat);
    const char *p = start;
    while (p + plen < end) {
        const char *hit = strstr(p, pat);
        if (!hit || hit >= end) return 0;
        const char *q = hit + plen;
        while (q < end && isspace((unsigned char)*q)) q++;
        if (q >= end || *q != ':') {
            p = hit + 1;
            continue;
        }
        q++;
        while (q < end && isspace((unsigned char)*q)) q++;
        if (q >= end || *q != '"') {
            p = hit + 1;
            continue;
        }
        q++;
        size_t i = 0;
        while (q < end && *q != '"' && i + 1 < out_size) {
            if (*q == '\\' && q + 1 < end) q++;
            out[i++] = *q++;
        }
        out[i] = '\0';
        return 1;
    }
    return 0;
}

/* Select a pure-Python wheel (.whl ending in none-any.whl) or .tar.gz sdist
 * from PyPI's /json response. */
static int pypi_select_artifact(const char *json, char *out_version, size_t vsz,
                                char *out_file, size_t fsz, char *out_url, size_t usz,
                                char *out_sha, size_t ssz) {
    out_version[0] = out_file[0] = out_url[0] = out_sha[0] = '\0';
    const char *info = strstr(json, "\"info\"");
    const char *urls = strstr(json, "\"urls\"");
    if (!urls) return -1;
    if (info && info < urls)
        json_find_str(info, urls, "version", out_version, vsz);

    int best_rank = 0; /* 2 = none-any.whl, 1 = .tar.gz sdist */
    const char *p = strchr(urls, '[');
    if (!p) return -1;
    p++;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == ']') break;
        if (*p != '{') { p++; continue; }
        const char *obj_start = p;
        int depth = 0;
        while (*p) {
            if (*p == '{') depth++;
            else if (*p == '}') {
                depth--;
                if (depth == 0) { p++; break; }
            } else if (*p == '"') {
                p++;
                while (*p && *p != '"') {
                    if (*p == '\\' && p[1]) p++;
                    p++;
                }
            }
            if (*p) p++;
        }
        const char *obj_end = p;
        char fname[256] = {0}, url[1024] = {0}, sha[128] = {0};
        if (!json_find_str(obj_start, obj_end, "filename", fname, sizeof(fname))) continue;
        if (!json_find_str(obj_start, obj_end, "url", url, sizeof(url))) continue;
        const char *digests = strstr(obj_start, "\"digests\"");
        if (!digests || digests >= obj_end) continue;
        if (!json_find_str(digests, obj_end, "sha256", sha, sizeof(sha))) continue;
        size_t fl = strlen(fname);
        int rank = 0;
        if (fl > 12 && !strcmp(fname + fl - 12, "none-any.whl")) rank = 2;
        else if (fl > 7 && !strcmp(fname + fl - 7, ".tar.gz")) rank = 1;
        if (rank > best_rank) {
            best_rank = rank;
            snprintf(out_file, fsz, "%s", fname);
            snprintf(out_url, usz, "%s", url);
            snprintf(out_sha, ssz, "%s", sha);
        }
    }
    return best_rank > 0 ? 0 : -1;
}

static int file_sha256_hex(const char *path, char out[65], char *error, size_t error_size) {
    char *data = NULL;
    size_t len = 0;
    if (cfpkg_read_file(path, &data, &len, error, error_size) != 0) return -1;
    CfPkgSha256 ctx;
    unsigned char digest[32];
    cfpkg_sha256_init(&ctx);
    cfpkg_sha256_update(&ctx, data, len);
    cfpkg_sha256_final(&ctx, digest);
    cfpkg_sha256_hex(digest, out);
    free(data);
    return 0;
}

static void normalize_semver(const char *ver, char *out, size_t out_size) {
    if (!ver || !ver[0]) {
        snprintf(out, out_size, "0.0.0");
        return;
    }
    int parts[3] = {0, 0, 0};
    int idx = 0;
    const char *p = ver;
    while (*p && idx < 3) {
        if (!isdigit((unsigned char)*p)) break;
        int val = 0;
        while (isdigit((unsigned char)*p)) {
            val = val * 10 + (*p - '0');
            p++;
        }
        parts[idx++] = val;
        if (*p == '.') p++;
        else break;
    }
    snprintf(out, out_size, "%d.%d.%d", parts[0], parts[1], parts[2]);
}

static int path_fmt(char *buf, size_t cap, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return (n >= 0 && (size_t)n < cap) ? 0 : -1;
}

static int find_python_entry(const char *pkg_dir, const char *mod_name,
                             char *out_rel, size_t out_size) {
    char cand[CFPKG_PATH_MAX];
    if (path_fmt(cand, sizeof(cand), "%s/%s.py", pkg_dir, mod_name) == 0 &&
        cfpkg_is_regular_file(cand)) {
        path_fmt(out_rel, out_size, "%s.py", mod_name);
        return 0;
    }
    if (path_fmt(cand, sizeof(cand), "%s/%s/__init__.py", pkg_dir, mod_name) == 0 &&
        cfpkg_is_regular_file(cand)) {
        path_fmt(out_rel, out_size, "%s/__init__.py", mod_name);
        return 0;
    }
    if (path_fmt(cand, sizeof(cand), "%s/src/%s.py", pkg_dir, mod_name) == 0 &&
        cfpkg_is_regular_file(cand)) {
        path_fmt(out_rel, out_size, "src/%s.py", mod_name);
        return 0;
    }
    if (path_fmt(cand, sizeof(cand), "%s/src/%s/__init__.py", pkg_dir, mod_name) == 0 &&
        cfpkg_is_regular_file(cand)) {
        path_fmt(out_rel, out_size, "src/%s/__init__.py", mod_name);
        return 0;
    }
    return -1;
}

static int ensure_dep_in_manifest(const char *manifest_path, const char *mod_name,
                                  const char *rel_vendor_path,
                                  char *error, size_t error_size) {
    char *text = NULL;
    size_t len = 0;
    if (cfpkg_read_file(manifest_path, &text, &len, error, error_size) != 0) return -1;

    char key_eq[128];
    snprintf(key_eq, sizeof(key_eq), "%s =", mod_name);
    if (strstr(text, key_eq)) {
        free(text);
        return 0;
    }

    char entry[CFPKG_PATH_MAX];
    const char *deps_hdr = strstr(text, "[dependencies]");
    int elen;
    if (deps_hdr) {
        elen = snprintf(entry, sizeof(entry), "%s = { path = \"%s\" }\n",
                        mod_name, rel_vendor_path);
    } else {
        elen = snprintf(entry, sizeof(entry),
                        "\n[dependencies]\n%s = { path = \"%s\" }\n",
                        mod_name, rel_vendor_path);
    }
    char *merged = (char *)malloc(len + (size_t)elen + 2);
    if (!merged) {
        free(text);
        if (error && error_size) snprintf(error, error_size, "out of memory");
        return -1;
    }
    if (deps_hdr) {
        const char *eol = strchr(deps_hdr, '\n');
        size_t pos = eol ? (size_t)(eol - text + 1) : len;
        memcpy(merged, text, pos);
        if (!eol) merged[pos++] = '\n';
        memcpy(merged + pos, entry, (size_t)elen);
        memcpy(merged + pos + (size_t)elen, text + (eol ? (size_t)(eol - text + 1) : len),
               len - (eol ? (size_t)(eol - text + 1) : len));
        len = pos + (size_t)elen + (len - (eol ? (size_t)(eol - text + 1) : len));
    } else {
        memcpy(merged, text, len);
        if (len > 0 && text[len - 1] != '\n') merged[len++] = '\n';
        memcpy(merged + len, entry, (size_t)elen);
        len += (size_t)elen;
    }
    merged[len] = '\0';
    free(text);
    int rc = cfpkg_write_file(manifest_path, merged, len, error, error_size);
    free(merged);
    return rc;
}

static void print_help(FILE *out) {
    fputs("Usage: cfpkg import requirements [requirements.txt] [options]\n"
          "\n"
          "Parse requirements.txt, download pure-Python wheels/sdists from PyPI,\n"
          "verify SHA-256, unpack into vendor/<pkg>/, and add path deps to the package manifest.\n"
          "\n"
          "Options:\n"
          "  --vendor-dir <dir>  Output vendor directory (default: vendor)\n"
          "  --offline           Skip network if already vendored\n"
          "  -h, --help          Show this help\n",
          out);
}

int cfpkg_cmd_import_requirements(int argc, char **argv) {
    const char *req_path = "requirements.txt";
    const char *vendor_dir = "vendor";
    int offline = 0;

    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            print_help(stdout);
            return 0;
        }
        if (!strcmp(argv[i], "--offline")) {
            offline = 1;
            continue;
        }
        if (!strcmp(argv[i], "--vendor-dir")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "cfpkg: error: --vendor-dir requires a path\n");
                return 2;
            }
            vendor_dir = argv[++i];
            continue;
        }
        if (argv[i][0] == '-') {
            fprintf(stderr, "cfpkg: error: unknown option '%s'\n", argv[i]);
            return 2;
        }
        req_path = argv[i];
    }

    char err[512];
    char *req_text = NULL;
    size_t req_len = 0;
    if (cfpkg_read_file(req_path, &req_text, &req_len, err, sizeof(err)) != 0) {
        fprintf(stderr, "cfpkg: error: %s\n", err);
        return 1;
    }

    CfPkgReq *reqs = NULL;
    size_t req_count = 0;
    if (cfpkg_parse_requirements(req_text, &reqs, &req_count, err, sizeof(err)) != 0) {
        free(req_text);
        fprintf(stderr, "cfpkg: error: %s\n", err);
        return 1;
    }
    free(req_text);

    if (req_count == 0) {
        fprintf(stderr, "cfpkg: no requirements found in %s\n", req_path);
        return 0;
    }

    char cache_dir[CFPKG_PATH_MAX];
    snprintf(cache_dir, sizeof(cache_dir), "%s/.cache", vendor_dir);
    if (cfpkg_mkdir_p(cache_dir, err, sizeof(err)) != 0) {
        cfpkg_reqs_free(reqs, req_count);
        fprintf(stderr, "cfpkg: error: %s\n", err);
        return 1;
    }

    const char *project_manifest = cfpkg_manifest_name(".");
    for (size_t i = 0; i < req_count; i++) {
        const CfPkgReq *r = &reqs[i];
        char pkg_dir[CFPKG_PATH_MAX];
        char stamp_path[CFPKG_PATH_MAX];
        char manifest_out[CFPKG_PATH_MAX];
        char rel_vendor[CFPKG_PATH_MAX];
        path_fmt(pkg_dir, sizeof(pkg_dir), "%s/%s", vendor_dir, r->mod_name);
        path_fmt(stamp_path, sizeof(stamp_path), "%s/.cfpkg-sha256", pkg_dir);
        path_fmt(manifest_out, sizeof(manifest_out), "%s/%s", pkg_dir, cfpkg_manifest_name(pkg_dir));
        path_fmt(rel_vendor, sizeof(rel_vendor), "%s/%s", vendor_dir, r->mod_name);

        if (offline && cfpkg_is_regular_file(manifest_out)) {
            printf("cfpkg: using vendored %s (offline)\n", r->mod_name);
            if (cfpkg_is_regular_file(project_manifest))
                ensure_dep_in_manifest(project_manifest, r->mod_name, rel_vendor, err, sizeof(err));
            continue;
        }

        char meta_url[512];
        if (r->version && r->version[0])
            snprintf(meta_url, sizeof(meta_url), "https://pypi.org/pypi/%s/%s/json", r->name, r->version);
        else
            snprintf(meta_url, sizeof(meta_url), "https://pypi.org/pypi/%s/json", r->name);

        char *curl_meta[] = {"/usr/bin/curl", "-fsSL", meta_url, NULL};
        char *json = NULL;
        size_t json_len = 0;
        if (cfpkg_run_capture(curl_meta, &json, &json_len) != 0 || !json) {
            free(json);
            cfpkg_reqs_free(reqs, req_count);
            fprintf(stderr, "cfpkg: error: failed to fetch metadata for %s\n", r->name);
            return 1;
        }

        char ver[64], fname[256], dl_url[1024], expected_sha[128];
        if (pypi_select_artifact(json, ver, sizeof(ver), fname, sizeof(fname),
                                 dl_url, sizeof(dl_url), expected_sha, sizeof(expected_sha)) != 0) {
            free(json);
            cfpkg_reqs_free(reqs, req_count);
            fprintf(stderr, "cfpkg: error: no pure-Python wheel or sdist found for %s\n", r->name);
            return 1;
        }
        free(json);
        if (!ver[0] && r->version) snprintf(ver, sizeof(ver), "%s", r->version);

        /* Skip download & unpack when already vendored with identical SHA-256 */
        char *old_sha = NULL;
        size_t old_len = 0;
        if (cfpkg_is_regular_file(stamp_path) && cfpkg_is_regular_file(manifest_out) &&
            cfpkg_read_file(stamp_path, &old_sha, &old_len, err, sizeof(err)) == 0) {
            while (old_len > 0 && isspace((unsigned char)old_sha[old_len - 1])) old_sha[--old_len] = '\0';
            if (!strcmp(old_sha, expected_sha)) {
                free(old_sha);
                printf("cfpkg: %s==%s already vendored (sha256 ok)\n", r->name, ver);
                if (cfpkg_is_regular_file(project_manifest))
                    ensure_dep_in_manifest(project_manifest, r->mod_name, rel_vendor, err, sizeof(err));
                continue;
            }
            free(old_sha);
        }

        char archive_path[CFPKG_PATH_MAX];
        if (path_fmt(archive_path, sizeof(archive_path), "%s/%s", cache_dir, fname) != 0) {
            cfpkg_reqs_free(reqs, req_count);
            fprintf(stderr, "cfpkg: error: archive path too long for %s\n", fname);
            return 1;
        }
        char *curl_dl[] = {"/usr/bin/curl", "-fsSL", "-o", archive_path, dl_url, NULL};
        if (cfpkg_run_process(curl_dl) != 0) {
            cfpkg_reqs_free(reqs, req_count);
            fprintf(stderr, "cfpkg: error: failed to download %s\n", dl_url);
            return 1;
        }

        char actual_sha[65];
        if (file_sha256_hex(archive_path, actual_sha, err, sizeof(err)) != 0 ||
            strcmp(actual_sha, expected_sha) != 0) {
            cfpkg_reqs_free(reqs, req_count);
            fprintf(stderr, "cfpkg: error: sha256 mismatch for %s (got %s, expected %s)\n",
                    fname, actual_sha, expected_sha);
            return 1;
        }

        cfpkg_remove_tree(pkg_dir, err, sizeof(err));
        if (cfpkg_mkdir_p(pkg_dir, err, sizeof(err)) != 0) {
            cfpkg_reqs_free(reqs, req_count);
            fprintf(stderr, "cfpkg: error: %s\n", err);
            return 1;
        }

        size_t fl = strlen(fname);
        if (fl > 4 && !strcmp(fname + fl - 4, ".whl")) {
            char *unzip_argv[] = {"/usr/bin/unzip", "-q", "-o", archive_path, "-d", pkg_dir, NULL};
            if (cfpkg_run_process(unzip_argv) != 0) {
                cfpkg_reqs_free(reqs, req_count);
                fprintf(stderr, "cfpkg: error: failed to unpack wheel %s\n", archive_path);
                return 1;
            }
        } else {
            char *tar_argv[] = {"/usr/bin/tar", "-xzf", archive_path, "-C", pkg_dir, "--strip-components=1", NULL};
            if (cfpkg_run_process(tar_argv) != 0) {
                cfpkg_reqs_free(reqs, req_count);
                fprintf(stderr, "cfpkg: error: failed to unpack sdist %s\n", archive_path);
                return 1;
            }
        }

        char entry_rel[CFPKG_PATH_MAX];
        if (find_python_entry(pkg_dir, r->mod_name, entry_rel, sizeof(entry_rel)) != 0) {
            cfpkg_reqs_free(reqs, req_count);
            fprintf(stderr, "cfpkg: error: could not locate Python entry module for %s in %s\n",
                    r->mod_name, pkg_dir);
            return 1;
        }

        char semver[64];
        normalize_semver(ver, semver, sizeof(semver));
        char toml[1024];
        int tlen = snprintf(toml, sizeof(toml),
                            "[package]\n"
                            "name = \"%s\"\n"
                            "version = \"%s\"\n"
                            "language = \"python\"\n"
                            "\n"
                            "[lib]\n"
                            "path = \"%s\"\n",
                            r->mod_name, semver, entry_rel);
        if (cfpkg_write_file(manifest_out, toml, (size_t)tlen, err, sizeof(err)) != 0 ||
            cfpkg_write_file(stamp_path, actual_sha, strlen(actual_sha), err, sizeof(err)) != 0) {
            cfpkg_reqs_free(reqs, req_count);
            fprintf(stderr, "cfpkg: error: %s\n", err);
            return 1;
        }
        if (cfpkg_is_regular_file(project_manifest)) {
            if (ensure_dep_in_manifest(project_manifest, r->mod_name, rel_vendor, err, sizeof(err)) != 0) {
                cfpkg_reqs_free(reqs, req_count);
                fprintf(stderr, "cfpkg: error: %s\n", err);
                return 1;
            }
        }
        printf("cfpkg: vendored %s==%s -> %s (sha256 verified)\n",
               r->name, ver, pkg_dir);
    }

    cfpkg_reqs_free(reqs, req_count);
    return 0;
}

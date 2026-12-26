#include "import_requirements.h"
#include "manifest.h"
#include "provider.h"
#include "sha256.h"
#include "toml.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks_run;
static int checks_failed;

static void record_check(int ok, int line, const char *expression) {
    checks_run++;
    if (!ok) {
        checks_failed++;
        fprintf(stderr, "FAIL selftest.c:%d: %s\n", line, expression);
    }
}

#define CHECK(cond) record_check((cond) ? 1 : 0, __LINE__, #cond)

static void check_string(const char *label, const char *actual, size_t length,
                         const char *expected, int line) {
    checks_run++;
    size_t expected_length = strlen(expected);
    int ok = actual && length == expected_length &&
             !memcmp(actual, expected, expected_length);
    if (!ok) {
        checks_failed++;
        fprintf(stderr, "FAIL selftest.c:%d: %s expected \"%s\"\n", line, label,
                expected);
    }
}

#define CHECK_STRING(actual, length, expected) \
    check_string(#actual, (actual), (length), (expected), __LINE__)

static CfPkgTomlValue *parse_ok(const char *source, int line) {
    CfPkgTomlValue *root = NULL;
    CfPkgTomlError error;
    int rc = cfpkg_toml_parse(source, strlen(source), &root, &error);
    checks_run++;
    if (rc != 0) {
        checks_failed++;
        fprintf(stderr, "FAIL selftest.c:%d: expected parse success, got %s at %d:%d\n",
                line, error.message, error.line, error.column);
        return NULL;
    }
    return root;
}

#define PARSE_OK(source) parse_ok((source), __LINE__)

static void parse_fail(const char *source, const char *needle, int line) {
    CfPkgTomlValue *root = NULL;
    CfPkgTomlError error;
    int rc = cfpkg_toml_parse(source, strlen(source), &root, &error);
    checks_run++;
    if (rc == 0 || !strstr(error.message, needle) || error.line < 1 ||
        error.column < 1) {
        checks_failed++;
        fprintf(stderr,
                "FAIL selftest.c:%d: expected error containing \"%s\", got \"%s\" (%d:%d), rc=%d\n",
                line, needle, error.message, error.line, error.column, rc);
    }
    cfpkg_toml_free(root);
}

#define PARSE_FAIL(source, needle) parse_fail((source), (needle), __LINE__)

static const char *string_value(const CfPkgTomlValue *table, const char *key,
                                size_t *length) {
    return cfpkg_toml_table_get_string(table, key, length);
}

static void check_table_string(CfPkgTomlValue *table, const char *key,
                               const char *expected, int line) {
    size_t length = 0;
    const char *actual = table ? string_value(table, key, &length) : NULL;
    check_string(key, actual, length, expected, line);
}

#define CHECK_TABLE_STRING(table, key, expected) \
    check_table_string((table), (key), (expected), __LINE__)

static void check_int(const CfPkgTomlValue *value, int64_t expected, int line) {
    checks_run++;
    if (!value || value->kind != CFPKG_TOML_INTEGER ||
        value->as.integer != expected) {
        checks_failed++;
        fprintf(stderr, "FAIL selftest.c:%d: integer check expected %lld\n", line,
                (long long)expected);
    }
}

#define CHECK_INT(value, expected) check_int((value), (expected), __LINE__)

static void check_bool(const CfPkgTomlValue *value, int expected, int line) {
    checks_run++;
    if (!value || value->kind != CFPKG_TOML_BOOL ||
        value->as.boolean != (expected ? 1 : 0)) {
        checks_failed++;
        fprintf(stderr, "FAIL selftest.c:%d: bool check expected %s\n", line,
                expected ? "true" : "false");
    }
}

#define CHECK_BOOL(value, expected) check_bool((value), (expected), __LINE__)

static int write_ok(const CfPkgTomlValue *root, CfPkgTomlWriter *writer,
                    const char *label, int line) {
    cfpkg_toml_writer_init(writer);
    int rc = cfpkg_toml_write(root, writer);
    checks_run++;
    if (rc != 0) {
        checks_failed++;
        fprintf(stderr, "FAIL selftest.c:%d: write failed for %s\n", line, label);
        return 0;
    }
    return 1;
}

static void test_toml_document(void) {
    static const char document[] =
        "# cfpkg fixture\n"
        "[package]\n"
        "name = \"demo-app\"\n"
        "version = '0.1.0'\n"
        "language = \"rust\"\n"
        "enabled = true\n"
        "count = 42\n"
        "negative = -17\n"
        "plus = +8\n"
        "hex = 0x2a\n"
        "oct = 0o52\n"
        "bin = 0b101010\n"
        "big = 9_223_372_036_854_775_807\n"
        "negbig = -9_223_372_036_854_775_808\n"
        "\n"
        "[dependencies]\n"
        "util = { path = \"../util\", optional = true }\n"
        "\"quoted.key\" = { path = \"vendor/quoted\" }\n"
        "inline_nested = { a.b = 1, a.c = [1, 2, 3,] }\n"
        "\n"
        "[[bin]]\n"
        "name = \"demo\"\n"
        "path = \"src/main.rs\"\n"
        "\n"
        "[[bin]]\n"
        "name = \"demo-helper\"\n"
        "\n"
        "[features]\n"
        "default = [\"ffi\", 'extra']\n"
        "ffi = []\n"
        "dotted.feature = true\n"
        "\n"
        "[profile.dev]\n"
        "debug = true\n"
        "flags = [\"-g\", \"-O0\"] # trailing comment\n"
        "\n"
        "[target.'cfg(unix)']\n"
        "note = 'literal \\n stays'\n"
        "description = \"\"\"multi\n"
        "line \"quoted\" and \\\"escaped\\\" and \\u263A\"\"\"\n"
        "literal = '''\n"
        "raw\ntext\n"
        "'''\n"
        "\n"
        "[escapes]\n"
        "tab = \"a\\tb\"\n"
        "quote = \"say \\\"hi\\\"\"\n"
        "backslash = \"c:\\\\dir\\\\file\"\n"
        "unicode = \"\\u0041\\U0001F600\"\n"
        "dotted.key = \"value\"\n"
        "continued = \"\"\"a\\\n"
        "   b\"\"\"\n"
        "array = [\n"
        "  1, # one\n"
        "  2,\n"
        "  3,\n"
        "]\n";

    CfPkgTomlValue *root = PARSE_OK(document);
    if (!root) return;
    CHECK(root->kind == CFPKG_TOML_TABLE);

    CfPkgTomlValue *package = cfpkg_toml_table_get(root, "package");
    CHECK(package && package->kind == CFPKG_TOML_TABLE);
    CHECK_TABLE_STRING(package, "name", "demo-app");
    CHECK_TABLE_STRING(package, "version", "0.1.0");
    CHECK_TABLE_STRING(package, "language", "rust");
    CHECK_BOOL(cfpkg_toml_table_get(package, "enabled"), 1);
    CHECK_INT(cfpkg_toml_table_get(package, "count"), 42);
    CHECK_INT(cfpkg_toml_table_get(package, "negative"), -17);
    CHECK_INT(cfpkg_toml_table_get(package, "plus"), 8);
    CHECK_INT(cfpkg_toml_table_get(package, "hex"), 42);
    CHECK_INT(cfpkg_toml_table_get(package, "oct"), 42);
    CHECK_INT(cfpkg_toml_table_get(package, "bin"), 42);
    CHECK_INT(cfpkg_toml_table_get(package, "big"), INT64_MAX);
    CHECK_INT(cfpkg_toml_table_get(package, "negbig"), INT64_MIN);

    CfPkgTomlValue *dependencies = cfpkg_toml_table_get(root, "dependencies");
    CfPkgTomlValue *util = cfpkg_toml_table_get(dependencies, "util");
    CHECK(util && util->kind == CFPKG_TOML_TABLE);
    CHECK_TABLE_STRING(util, "path", "../util");
    CHECK_BOOL(cfpkg_toml_table_get(util, "optional"), 1);
    CfPkgTomlValue *quoted = cfpkg_toml_table_get(dependencies, "quoted.key");
    CHECK_TABLE_STRING(quoted, "path", "vendor/quoted");
    CfPkgTomlValue *nested = cfpkg_toml_table_get(dependencies, "inline_nested");
    CfPkgTomlValue *nested_a = cfpkg_toml_table_get(nested, "a");
    CHECK_INT(cfpkg_toml_table_get(nested_a, "b"), 1);
    CfPkgTomlValue *nested_c = cfpkg_toml_table_get(nested_a, "c");
    CHECK(nested_c && nested_c->kind == CFPKG_TOML_ARRAY &&
          nested_c->as.array.count == 3);

    CfPkgTomlValue *bins = cfpkg_toml_table_get(root, "bin");
    CHECK(bins && bins->kind == CFPKG_TOML_ARRAY &&
          (bins->flags & CFPKG_TOML_FLAG_AOT) && bins->as.array.count == 2);
    if (bins && bins->as.array.count == 2) {
        CHECK_TABLE_STRING(bins->as.array.items[0], "name", "demo");
        CHECK_TABLE_STRING(bins->as.array.items[0], "path", "src/main.rs");
        CHECK_TABLE_STRING(bins->as.array.items[1], "name", "demo-helper");
        CHECK(!cfpkg_toml_table_get(bins->as.array.items[1], "path"));
    }

    CfPkgTomlValue *features = cfpkg_toml_table_get(root, "features");
    CfPkgTomlValue *default_features = cfpkg_toml_table_get(features, "default");
    CHECK(default_features && default_features->kind == CFPKG_TOML_ARRAY &&
          default_features->as.array.count == 2);
    if (default_features && default_features->as.array.count == 2) {
        CfPkgTomlValue *item = default_features->as.array.items[1];
        check_string("default[1]", item->as.string.data, item->as.string.length,
                     "extra", __LINE__);
    }
    CfPkgTomlValue *dotted_feature = cfpkg_toml_table_get(features, "dotted");
    CHECK_BOOL(cfpkg_toml_table_get(dotted_feature, "feature"), 1);

    CfPkgTomlValue *profile = cfpkg_toml_table_get(root, "profile");
    CfPkgTomlValue *dev = cfpkg_toml_table_get(profile, "dev");
    CHECK_BOOL(cfpkg_toml_table_get(dev, "debug"), 1);
    CfPkgTomlValue *flags = cfpkg_toml_table_get(dev, "flags");
    CHECK(flags && flags->kind == CFPKG_TOML_ARRAY &&
          flags->as.array.count == 2);

    CfPkgTomlValue *target = cfpkg_toml_table_get(root, "target");
    CfPkgTomlValue *cfg_unix = cfpkg_toml_table_get(target, "cfg(unix)");
    CHECK(cfg_unix && cfg_unix->kind == CFPKG_TOML_TABLE);
    CHECK_TABLE_STRING(cfg_unix, "note", "literal \\n stays");
    CHECK_TABLE_STRING(cfg_unix, "description",
                       "multi\nline \"quoted\" and \"escaped\" and \xE2\x98\xBA");
    CHECK_TABLE_STRING(cfg_unix, "literal", "raw\ntext\n");

    CfPkgTomlValue *escapes = cfpkg_toml_table_get(root, "escapes");
    CHECK_TABLE_STRING(escapes, "tab", "a\tb");
    CHECK_TABLE_STRING(escapes, "quote", "say \"hi\"");
    CHECK_TABLE_STRING(escapes, "backslash", "c:\\dir\\file");
    CHECK_TABLE_STRING(escapes, "unicode", "A" "\xF0\x9F\x98\x80");
    CHECK_TABLE_STRING(escapes, "continued", "ab");
    CfPkgTomlValue *escapes_dotted = cfpkg_toml_table_get(escapes, "dotted");
    CHECK_TABLE_STRING(escapes_dotted, "key", "value");
    CfPkgTomlValue *array = cfpkg_toml_table_get(escapes, "array");
    CHECK(array && array->kind == CFPKG_TOML_ARRAY &&
          array->as.array.count == 3);
    if (array && array->as.array.count == 3) {
        CHECK_INT(array->as.array.items[0], 1);
        CHECK_INT(array->as.array.items[1], 2);
        CHECK_INT(array->as.array.items[2], 3);
    }

    CfPkgTomlWriter first;
    if (write_ok(root, &first, "parsed fixture", __LINE__)) {
        CfPkgTomlValue *reparsed = PARSE_OK(first.data);
        CHECK(reparsed != NULL);
        if (reparsed) {
            CfPkgTomlWriter second;
            if (write_ok(reparsed, &second, "reparsed fixture", __LINE__)) {
                checks_run++;
                if (first.length != second.length ||
                    memcmp(first.data, second.data, first.length) != 0) {
                    checks_failed++;
                    fprintf(stderr, "FAIL canonical writer round-trip mismatch\n--- first ---\n%s\n--- second ---\n%s\n",
                            first.data, second.data);
                }
                cfpkg_toml_writer_free(&second);
            }
            cfpkg_toml_free(reparsed);
        }
        cfpkg_toml_writer_free(&first);
    }
    cfpkg_toml_free(root);
}

static void test_toml_empty_and_crlf(void) {
    CfPkgTomlValue *empty = PARSE_OK("");
    CHECK(empty && empty->kind == CFPKG_TOML_TABLE &&
          empty->as.table.count == 0);
    cfpkg_toml_free(empty);

    CfPkgTomlValue *crlf = PARSE_OK("a = 1\r\n[b]\r\nc = 2\r\n");
    if (crlf) {
        CHECK_INT(cfpkg_toml_table_get(crlf, "a"), 1);
        CfPkgTomlValue *b = cfpkg_toml_table_get(crlf, "b");
        CHECK_INT(cfpkg_toml_table_get(b, "c"), 2);
    }
    cfpkg_toml_free(crlf);
}

static void test_toml_errors(void) {
    PARSE_FAIL("a = 1\na = 2\n", "duplicate key");
    PARSE_FAIL("[a]\n[a]\n", "duplicate table");
    PARSE_FAIL("a.b = 1\n[a]\n", "dotted key");
    PARSE_FAIL("a = 1\n[a]\n", "duplicate key");
    PARSE_FAIL("[[a]]\n[a]\n", "duplicate key");
    PARSE_FAIL("a = []\n[[a]]\n", "cannot redefine");
    PARSE_FAIL("x = \"\\q\"\n", "invalid escape");
    PARSE_FAIL("x = \"abc", "unterminated string");
    PARSE_FAIL("x = \"a\nb\"\n", "newline");
    PARSE_FAIL("x = 1 y = 2\n", "expected newline");
    PARSE_FAIL("x 1\n", "expected '='");
    PARSE_FAIL("x = [1 2]\n", "expected ',' or ']'");
    PARSE_FAIL("x = [1, 2", "unterminated array");
    PARSE_FAIL("x = { a = 1", "unterminated inline table");
    PARSE_FAIL("x = { a = 1,\n b = 2 }\n", "newlines are not allowed");
    PARSE_FAIL("x = { a = 1, }\n", "trailing comma");
    PARSE_FAIL("x = 01\n", "leading zeros");
    PARSE_FAIL("x = 1__2\n", "invalid integer");
    PARSE_FAIL("x = -0x10\n", "prefixed integers cannot have a sign");
    PARSE_FAIL("x = 9223372036854775808\n", "out of range");
    PARSE_FAIL("x = -9223372036854775809\n", "out of range");
    PARSE_FAIL("x = 1.5\n", "floating-point");
    PARSE_FAIL("x = 1979-05-27\n", "date/time");
    PARSE_FAIL("x = maybe\n", "unknown value");
    PARSE_FAIL("[a\n", "expected ']'");
    PARSE_FAIL("[[a]\n", "expected ']]'");
    PARSE_FAIL("x = \"\\uD800\"\n", "not a scalar");
    PARSE_FAIL("x = \"\"\"a\"\"\"\"\"\"\"\n", "too many consecutive quotes");
    PARSE_FAIL("[a.'b", "unterminated string");
    PARSE_FAIL("x = 'a\nb'\n", "newline");
    PARSE_FAIL("x = { a = 1 } = 2\n", "expected newline");
}

static void test_toml_builder(void) {
    CfPkgTomlValue *root = cfpkg_toml_new_table();
    CHECK(root != NULL);

    CfPkgTomlValue *name = cfpkg_toml_new_string("hello \"world\"\n", 14);
    CHECK(cfpkg_toml_table_set(root, "name", name) == 0);
    CHECK(cfpkg_toml_table_set(root, "version", cfpkg_toml_new_string("0.1.0", 5)) == 0);
    CHECK(cfpkg_toml_table_set(root, "enabled", cfpkg_toml_new_bool(1)) == 0);
    CHECK(cfpkg_toml_table_set(root, "count", cfpkg_toml_new_integer(-9)) == 0);

    /* Duplicate set refuses without taking ownership. */
    CfPkgTomlValue *duplicate = cfpkg_toml_new_string("other", 5);
    CHECK(cfpkg_toml_table_set(root, "name", duplicate) == -1);
    cfpkg_toml_free(duplicate);

    CfPkgTomlValue *profile = cfpkg_toml_new_table();
    CHECK(cfpkg_toml_table_set(profile, "debug", cfpkg_toml_new_bool(1)) == 0);
    CHECK(cfpkg_toml_table_set(root, "profile", profile) == 0);

    CfPkgTomlValue *bins = cfpkg_toml_new_aot();
    for (int i = 0; i < 2; i++) {
        CfPkgTomlValue *bin = cfpkg_toml_new_table();
        char name_buf[16];
        snprintf(name_buf, sizeof(name_buf), "bin-%d", i);
        CHECK(cfpkg_toml_table_set(bin, "name",
                                   cfpkg_toml_new_string(name_buf, strlen(name_buf))) == 0);
        CHECK(cfpkg_toml_table_set(bin, "path",
                                   cfpkg_toml_new_string(i ? "src/b.rs" : "src/main.rs",
                                                         i ? 8 : 11)) == 0);
        CHECK(cfpkg_toml_array_append(bins, bin) == 0);
    }
    CHECK(cfpkg_toml_table_set(root, "bin", bins) == 0);

    CfPkgTomlValue *list = cfpkg_toml_new_array();
    CHECK(cfpkg_toml_array_append(list, cfpkg_toml_new_integer(1)) == 0);
    CHECK(cfpkg_toml_array_append(list, cfpkg_toml_new_string("two", 3)) == 0);
    CHECK(cfpkg_toml_table_set(root, "list", list) == 0);

    CfPkgTomlWriter writer;
    if (write_ok(root, &writer, "constructed document", __LINE__)) {
        CfPkgTomlValue *parsed = PARSE_OK(writer.data);
        CHECK(parsed != NULL);
        if (parsed) {
            CHECK_TABLE_STRING(parsed, "name", "hello \"world\"\n");
            CHECK_TABLE_STRING(parsed, "version", "0.1.0");
            CHECK_BOOL(cfpkg_toml_table_get(parsed, "enabled"), 1);
            CHECK_INT(cfpkg_toml_table_get(parsed, "count"), -9);
            CfPkgTomlValue *bins_back = cfpkg_toml_table_get(parsed, "bin");
            CHECK(bins_back && bins_back->kind == CFPKG_TOML_ARRAY &&
                  (bins_back->flags & CFPKG_TOML_FLAG_AOT) &&
                  bins_back->as.array.count == 2);
            if (bins_back && bins_back->as.array.count == 2)
                CHECK_TABLE_STRING(bins_back->as.array.items[1], "path", "src/b.rs");
            CfPkgTomlValue *profile_back = cfpkg_toml_table_get(parsed, "profile");
            CHECK_BOOL(cfpkg_toml_table_get(profile_back, "debug"), 1);
            CfPkgTomlValue *list_back = cfpkg_toml_table_get(parsed, "list");
            CHECK(list_back && list_back->as.array.count == 2);
        }
        cfpkg_toml_free(parsed);
        cfpkg_toml_writer_free(&writer);
    }
    cfpkg_toml_free(root);

    /* Inline tables stay inline through the writer. */
    CfPkgTomlValue *inline_array = cfpkg_toml_new_array();
    CfPkgTomlValue *inline_table = cfpkg_toml_new_table();
    CHECK(cfpkg_toml_table_set(inline_table, "a",
                               cfpkg_toml_new_integer(1)) == 0);
    CHECK(cfpkg_toml_array_append(inline_array, inline_table) == 0);
    CfPkgTomlValue *doc = cfpkg_toml_new_table();
    CHECK(cfpkg_toml_table_set(doc, "items", inline_array) == 0);
    CfPkgTomlWriter inline_writer;
    if (write_ok(doc, &inline_writer, "inline table array", __LINE__)) {
        CHECK(strstr(inline_writer.data, "items = [{a = 1}]") != NULL);
        CfPkgTomlValue *back = PARSE_OK(inline_writer.data);
        if (back) {
            CfPkgTomlValue *items = cfpkg_toml_table_get(back, "items");
            CHECK(items && items->kind == CFPKG_TOML_ARRAY &&
                  items->as.array.count == 1);
        }
        cfpkg_toml_free(back);
        cfpkg_toml_writer_free(&inline_writer);
    }
    cfpkg_toml_free(doc);
}

static void test_provider_registry(void) {
    static const CfPkgProvider fake = {.language = "fake",
                                       .description = "fake provider for core tests"};
    static const CfPkgProvider fake_duplicate = {.language = "fake",
                                                 .description = "duplicate"};
    static const CfPkgProvider second = {.language = "second",
                                         .description = "second provider"};

    cfpkg_provider_registry_reset();
    CHECK(cfpkg_provider_count() == 0);
    CHECK(cfpkg_provider_find("fake") == NULL);
    CHECK(cfpkg_provider_at(0) == NULL);

    CHECK(cfpkg_provider_register(&fake) == 0);
    CHECK(cfpkg_provider_count() == 1);
    CHECK(cfpkg_provider_find("fake") == &fake);
    CHECK(cfpkg_provider_at(0) == &fake);
    CHECK(cfpkg_provider_at(1) == NULL);
    CHECK(cfpkg_provider_register(&fake_duplicate) != 0);
    CHECK(cfpkg_provider_count() == 1);
    CHECK(cfpkg_provider_register(&second) == 0);
    CHECK(cfpkg_provider_find("second") == &second);
    CHECK(cfpkg_provider_count() == 2);

    static const CfPkgProvider bad_language = {.language = "Bad",
                                               .description = "description"};
    static const CfPkgProvider empty_language = {.language = "",
                                                 .description = "description"};
    static const CfPkgProvider bad_key = {.language = "has space",
                                          .description = "description"};
    static const CfPkgProvider no_description = {.language = "valid",
                                                 .description = ""};
    CHECK(cfpkg_provider_register(NULL) != 0);
    CHECK(cfpkg_provider_register(&bad_language) != 0);
    CHECK(cfpkg_provider_register(&empty_language) != 0);
    CHECK(cfpkg_provider_register(&bad_key) != 0);
    CHECK(cfpkg_provider_register(&no_description) != 0);
    CHECK(cfpkg_provider_count() == 2);

    cfpkg_provider_registry_reset();
    CHECK(cfpkg_provider_count() == 0);

    static char names[CFPKG_PROVIDER_MAX + 1][8];
    static CfPkgProvider many[CFPKG_PROVIDER_MAX + 1];
    for (size_t i = 0; i <= CFPKG_PROVIDER_MAX; i++) {
        snprintf(names[i], sizeof(names[i]), "p%zu", i);
        many[i].language = names[i];
        many[i].description = "provider";
    }
    for (size_t i = 0; i < CFPKG_PROVIDER_MAX; i++)
        CHECK(cfpkg_provider_register(&many[i]) == 0);
    CHECK(cfpkg_provider_count() == CFPKG_PROVIDER_MAX);
    CHECK(cfpkg_provider_register(&many[CFPKG_PROVIDER_MAX]) != 0);
    CHECK(cfpkg_provider_find("p0") == &many[0]);
    CHECK(cfpkg_provider_find("missing") == NULL);
    cfpkg_provider_registry_reset();
}

static CfPkgManifest *manifest_parse_ok(const char *source, int line) {
    CfPkgManifest *manifest = NULL;
    CfPkgManifestError error;
    int rc = cfpkg_manifest_parse(source, strlen(source), &manifest, &error);
    checks_run++;
    if (rc != 0) {
        checks_failed++;
        fprintf(stderr, "FAIL selftest.c:%d: manifest parse failed at %d:%d: %s\n",
                line, error.line, error.column, error.message);
        return NULL;
    }
    return manifest;
}

#define MANIFEST_OK(source) manifest_parse_ok((source), __LINE__)

static void manifest_fail_at(const char *source, const char *needle,
                             int expected_line, int line) {
    CfPkgManifest *manifest = NULL;
    CfPkgManifestError error;
    int rc = cfpkg_manifest_parse(source, strlen(source), &manifest, &error);
    checks_run++;
    if (rc == 0 || !strstr(error.message, needle) || error.line != expected_line ||
        error.column < 1) {
        checks_failed++;
        fprintf(stderr,
                "FAIL selftest.c:%d: expected manifest error \"%s\" at line %d, got \"%s\" at %d:%d rc=%d\n",
                line, needle, expected_line, error.message, error.line,
                error.column, rc);
    }
    cfpkg_manifest_free(manifest);
}

#define MANIFEST_FAIL(source, needle, line) \
    manifest_fail_at((source), (needle), (line), __LINE__)

static void sha_hex_string(const char *text, char out[65]) {
    CfPkgSha256 ctx;
    cfpkg_sha256_init(&ctx);
    cfpkg_sha256_update(&ctx, text, strlen(text));
    unsigned char digest[32];
    cfpkg_sha256_final(&ctx, digest);
    cfpkg_sha256_hex(digest, out);
}

static void test_sha256(void) {
    char hex[65];
    sha_hex_string("abc", hex);
    CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
    sha_hex_string("", hex);
    CHECK(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);
    CfPkgSha256 ctx;
    cfpkg_sha256_init(&ctx);
    cfpkg_sha256_update(&ctx, "a", 1);
    cfpkg_sha256_update(&ctx, "b", 1);
    cfpkg_sha256_update(&ctx, "c", 1);
    unsigned char digest[32];
    cfpkg_sha256_final(&ctx, digest);
    cfpkg_sha256_hex(digest, hex);
    CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
}

static void test_manifest(void) {
    CHECK(cfpkg_valid_package_name("demo"));
    CHECK(cfpkg_valid_package_name("demo-app_2"));
    CHECK(!cfpkg_valid_package_name(""));
    CHECK(!cfpkg_valid_package_name("-demo"));
    CHECK(!cfpkg_valid_package_name("bad name"));
    CHECK(cfpkg_valid_semver("0.1.0"));
    CHECK(cfpkg_valid_semver("1.2.3-beta.1+build.5"));
    CHECK(!cfpkg_valid_semver("1.2"));
    CHECK(!cfpkg_valid_semver("01.2.3"));
    CHECK(!cfpkg_valid_semver("v1.0.0"));
    CHECK(!cfpkg_valid_semver("1.2.3-"));

    CfPkgManifest *manifest = MANIFEST_OK(
        "[package]\n"
        "name = \"demo-app\"\n"
        "version = \"0.1.0\"\n"
        "language = \"rust\"\n");
    if (manifest) {
        CHECK_STRING(manifest->name, strlen(manifest->name), "demo-app");
        CHECK_STRING(manifest->version, strlen(manifest->version), "0.1.0");
        CHECK_STRING(manifest->language, strlen(manifest->language), "rust");
        CHECK_STRING(manifest->kind, strlen(manifest->kind), "bin");
        CHECK_STRING(manifest->bin_name, strlen(manifest->bin_name), "demo-app");
        CHECK_STRING(manifest->bin_path, strlen(manifest->bin_path),
                     "src/main.rs");
        CHECK(manifest->profile_count == 0);
        CHECK(cfpkg_manifest_find_profile(manifest, "dev") == NULL);
    }
    cfpkg_manifest_free(manifest);

    manifest = MANIFEST_OK(
        "[package]\n"
        "name = \"demo\"\n"
        "version = \"1.2.3-beta.1+build\"\n"
        "language = \"rust\"\n"
        "kind = \"bin\"\n"
        "[[bin]]\n"
        "name = \"tool-name\"\n"
        "path = \"src/tool.rs\"\n"
        "[dependencies]\n"
        "util = { path = \"../util\" }\n"
        "[features]\n"
        "[profile.dev]\n"
        "debug = false\n"
        "flags = [\"-g\", \"-O0\"]\n"
        "[profile.ci]\n"
        "flags = [\"-Dfoo\"]\n"
        "[profile.release]\n"
        "debug = true\n");
    if (manifest) {
        CHECK_STRING(manifest->bin_name, strlen(manifest->bin_name),
                     "tool-name");
        CHECK_STRING(manifest->bin_path, strlen(manifest->bin_path),
                     "src/tool.rs");
        CHECK(manifest->dependency_count == 1);
        if (manifest->dependency_count == 1) {
            CHECK_STRING(manifest->dependencies[0].name,
                         strlen(manifest->dependencies[0].name), "util");
            CHECK_STRING(manifest->dependencies[0].path,
                         strlen(manifest->dependencies[0].path), "../util");
        }
        CHECK(manifest->profile_count == 3);
        const CfPkgProfile *dev = cfpkg_manifest_find_profile(manifest, "dev");
        CHECK(dev && dev->debug_set && dev->debug == 0 && dev->flag_count == 2);
        if (dev && dev->flag_count == 2) {
            CHECK_STRING(dev->flags[0], strlen(dev->flags[0]), "-g");
            CHECK_STRING(dev->flags[1], strlen(dev->flags[1]), "-O0");
        }
        const CfPkgProfile *ci = cfpkg_manifest_find_profile(manifest, "ci");
        CHECK(ci && !ci->debug_set && ci->flag_count == 1);
        const CfPkgProfile *release =
            cfpkg_manifest_find_profile(manifest, "release");
        CHECK(release && release->debug_set && release->debug == 1);
        CHECK(cfpkg_manifest_find_profile(manifest, "missing") == NULL);
    }
    cfpkg_manifest_free(manifest);

    manifest = MANIFEST_OK(
        "[package]\n"
        "name = \"single\"\n"
        "version = \"0.1.0\"\n"
        "language = \"rust\"\n"
        "[bin]\n"
        "name = \"other\"\n"
        "path = \"bin/main.rs\"\n");
    if (manifest) {
        CHECK_STRING(manifest->bin_name, strlen(manifest->bin_name), "other");
        CHECK_STRING(manifest->bin_path, strlen(manifest->bin_path),
                     "bin/main.rs");
    }
    cfpkg_manifest_free(manifest);

    manifest = MANIFEST_OK(
        "[package]\n"
        "name = \"multi\"\n"
        "version = \"0.1.0\"\n"
        "language = \"rust\"\n"
        "[[bin]]\n"
        "name = \"one\"\n"
        "path = \"src/one.rs\"\n"
        "[[bin]]\n"
        "name = \"two\"\n"
        "path = \"src/two.rs\"\n"
        "[lib]\n"
        "name = \"multilib\"\n"
        "path = \"src/lib.rs\"\n");
    if (manifest) {
        CHECK(manifest->bin_count == 2);
        CHECK(manifest->has_lib == 1);
        CHECK_STRING(manifest->bin_name, 3, "one");
        CHECK_STRING(manifest->bin_path, 10, "src/one.rs");
        CHECK_STRING(manifest->lib_name, 8, "multilib");
        CHECK_STRING(manifest->lib_path, 10, "src/lib.rs");
        if (manifest->bin_count == 2) {
            CHECK_STRING(manifest->bins[0].name, 3, "one");
            CHECK_STRING(manifest->bins[1].name, 3, "two");
            CHECK_STRING(manifest->bins[1].path, 10, "src/two.rs");
        }
    }
    cfpkg_manifest_free(manifest);

    manifest = MANIFEST_OK(
        "[package]\n"
        "name = \"libwithbin\"\n"
        "version = \"0.1.0\"\n"
        "language = \"rust\"\n"
        "kind = \"lib\"\n"
        "[[bin]]\n"
        "name = \"tool\"\n");
    if (manifest) {
        CHECK(manifest->has_lib == 1);
        CHECK(manifest->bin_count == 1);
        CHECK_STRING(manifest->lib_name, 10, "libwithbin");
        CHECK_STRING(manifest->bin_name, 4, "tool");
        CHECK_STRING(manifest->bin_path, 15, "src/bin/tool.rs");
    }
    cfpkg_manifest_free(manifest);

    manifest = MANIFEST_OK(
        "[package]\n"
        "name = \"mylib\"\n"
        "version = \"0.2.0\"\n"
        "language = \"rust\"\n"
        "kind = \"lib\"\n"
        "[lib]\n"
        "name = \"mylib\"\n"
        "path = \"lib/lib.rs\"\n");
    if (manifest) {
        CHECK_STRING(manifest->kind, strlen(manifest->kind), "lib");
        CHECK_STRING(manifest->lib_name, strlen(manifest->lib_name), "mylib");
        CHECK_STRING(manifest->lib_path, strlen(manifest->lib_path),
                     "lib/lib.rs");
        CHECK(manifest->bin_name == NULL);
    }
    cfpkg_manifest_free(manifest);

    MANIFEST_OK(
        "[package]\n"
        "name = \"defaultlib\"\n"
        "version = \"0.1.0\"\n"
        "language = \"rust\"\n"
        "kind = \"lib\"\n");

    manifest = MANIFEST_OK(
        "[package]\n"
        "name = \"featured\"\n"
        "version = \"0.1.0\"\n"
        "language = \"rust\"\n"
        "[features]\n"
        "default = [\"ffi\"]\n"
        "ffi = []\n"
        "extra = [\"ffi\"]\n"
        "[target.wasm]\n"
        "backend = \"wasm\"\n"
        "runner = [\"node\", \"runner.js\", \"{artifact}\"]\n"
        "[target.fpga]\n"
        "backend = \"verilog\"\n"
        "flags = [\"--verilog-comb-div\"]\n"
        "[target.host]\n"
        "flags = [\"-g0\"]\n");
    if (manifest) {
        CHECK(manifest->feature_count == 3);
        const CfPkgFeature *def =
            cfpkg_manifest_find_feature(manifest, "default");
        CHECK(def && def->member_count == 1);
        if (def && def->member_count == 1)
            CHECK_STRING(def->members[0], strlen(def->members[0]), "ffi");
        const CfPkgTarget *wasm =
            cfpkg_manifest_find_target(manifest, "wasm");
        CHECK(wasm && wasm->backend && !strcmp(wasm->backend, "wasm"));
        CHECK(wasm && wasm->runner_count == 3);
        const CfPkgTarget *fpga =
            cfpkg_manifest_find_target(manifest, "fpga");
        CHECK(fpga && fpga->flag_count == 1);
        const CfPkgTarget *host =
            cfpkg_manifest_find_target(manifest, "host");
        CHECK(host && host->backend && !strcmp(host->backend, "native"));
        CHECK(cfpkg_manifest_find_target(manifest, "missing") == NULL);
    }
    cfpkg_manifest_free(manifest);

    MANIFEST_FAIL("", "missing required [package]", 1);
    MANIFEST_FAIL("[package]\nversion = \"0.1.0\"\nlanguage = \"rust\"\n",
                  "missing required key 'package.name'", 1);
    MANIFEST_FAIL("[package]\nname = \"bad name\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n",
                  "invalid package name", 2);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"1.2\"\n"
                  "language = \"rust\"\n",
                  "invalid package version", 3);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"cobol\"\n",
                  "unsupported language", 4);
    CfPkgManifest *py_bin = MANIFEST_OK(
        "[package]\nname = \"pydemo\"\nversion = \"0.1.0\"\n"
        "language = \"python\"\n");
    CHECK(strcmp(py_bin->language, "python") == 0);
    CHECK(strcmp(py_bin->bin_path, "src/main.py") == 0);
    cfpkg_manifest_free(py_bin);
    CfPkgManifest *py_lib = MANIFEST_OK(
        "[package]\nname = \"pylib\"\nversion = \"0.1.0\"\n"
        "language = \"python\"\nkind = \"lib\"\n");
    CHECK(strcmp(py_lib->language, "python") == 0);
    CHECK(strcmp(py_lib->lib_path, "src/lib.py") == 0);
    cfpkg_manifest_free(py_lib);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\nkind = \"dylib\"\n",
                  "invalid package kind", 5);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\nedition = \"2021\"\n",
                  "unknown key 'package.edition'", 5);
    CfPkgManifest *build_manifest = MANIFEST_OK(
        "[package]\n"
        "name = \"builder\"\n"
        "version = \"0.1.0\"\n"
        "language = \"rust\"\n"
        "build = \"tools/gen.rs\"\n");
    if (build_manifest) {
        CHECK(build_manifest->build_disabled == 0);
        CHECK(build_manifest->build_script_path != NULL);
        if (build_manifest->build_script_path)
            CHECK_STRING(build_manifest->build_script_path, 12,
                         "tools/gen.rs");
    }
    cfpkg_manifest_free(build_manifest);
    build_manifest = MANIFEST_OK(
        "[package]\n"
        "name = \"builder\"\n"
        "version = \"0.1.0\"\n"
        "language = \"rust\"\n"
        "build = false\n");
    if (build_manifest) {
        CHECK(build_manifest->build_disabled == 1);
        CHECK(build_manifest->build_script_path == NULL);
    }
    cfpkg_manifest_free(build_manifest);
    MANIFEST_FAIL("[package]\n"
                  "name = \"builder\"\n"
                  "version = \"0.1.0\"\n"
                  "language = \"rust\"\n"
                  "build = \"../outside.rs\"\n",
                  "invalid build script path", 5);
    MANIFEST_FAIL("[package]\n"
                  "name = \"builder\"\n"
                  "version = \"0.1.0\"\n"
                  "language = \"rust\"\n"
                  "build = 1\n",
                  "must be a relative path string or false", 5);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[unknown]\n",
                  "unknown top-level key 'unknown'", 5);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[dependencies]\n"
                  "util = { path = \"../util\", bogus = \"1\" }\n",
                  "unknown key 'dependencies.util.bogus'", 6);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[dependencies]\n"
                  "util = \"../util\"\n",
                  "must be a table with path, version or git", 6);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[dependencies]\n"
                  "util = { }\n",
                  "is missing a source (path, version or git)", 6);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[features]\nffi = [\"missing\"]\n",
                  "unknown feature 'missing'", 6);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[features]\nffi = [\"dep:other\"]\n",
                  "references unknown dependency 'other'", 6);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[features]\nffi = \"yes\"\n",
                  "must be an array of strings", 6);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[target.wasm]\nbackend = \"jvm\"\n",
                  "invalid target.wasm.backend", 6);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[target.fpga]\n",
                  "missing required key 'backend'", 5);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[target.wasm]\nbackend = \"wasm\"\nopt = 1\n",
                  "unknown key 'target.wasm.opt'", 7);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[profile.dev]\nopt = 1\n",
                  "unknown key 'profile.dev.opt'", 6);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[profile.dev]\ndebug = \"yes\"\n",
                  "must be a boolean", 6);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[profile.dev]\nflags = \"-g\"\n",
                  "must be an array", 6);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[profile.dev]\nflags = [1]\n",
                  "only strings", 6);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[[bin]]\npath = \"../main.rs\"\n",
                  "invalid binary path", 6);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[[bin]]\npath = \"/abs/main.rs\"\n",
                  "invalid binary path", 6);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[[bin]]\nname = \"a\"\n[[bin]]\nname = \"a\"\n",
                  "duplicate binary name 'a'", 8);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[[bin]]\nname = \"a\"\npath = \"src/x.rs\"\n"
                  "[[bin]]\nname = \"b\"\npath = \"src/x.rs\"\n",
                  "duplicate binary path 'src/x.rs'", 9);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[[bin]]\nname = \"a\"\nunknown = 1\n",
                  "unknown key 'bin.unknown'", 7);
    MANIFEST_FAIL("[package]\nname = \"demo\"\nversion = \n",
                  "expected a value", 3);

    CfPkgManifest *devdeps = MANIFEST_OK(
        "[package]\n"
        "name = \"devdeps\"\n"
        "version = \"0.1.0\"\n"
        "language = \"rust\"\n"
        "[dependencies]\n"
        "liba = { path = \"../liba\" }\n"
        "[dev-dependencies]\n"
        "libb = { path = \"../libb\" }\n");
    if (devdeps) {
        CHECK(devdeps->dependency_count == 1);
        CHECK(devdeps->dev_dependency_count == 1);
        if (devdeps->dependency_count == 1)
            CHECK_STRING(devdeps->dependencies[0].name, 4, "liba");
        if (devdeps->dev_dependency_count == 1) {
            CHECK_STRING(devdeps->dev_dependencies[0].name, 4, "libb");
            CHECK_STRING(devdeps->dev_dependencies[0].path, 7, "../libb");
        }
    }
    cfpkg_manifest_free(devdeps);
    MANIFEST_FAIL("[package]\n"
                  "name = \"devdeps\"\n"
                  "version = \"0.1.0\"\n"
                  "language = \"rust\"\n"
                  "[dev-dependencies]\n"
                  "libb = { path = \"../libb\", bogus = \"1\" }\n",
                  "unknown key 'dev-dependencies.libb.bogus'", 6);
    CfPkgManifest *depopts = MANIFEST_OK(
        "[package]\n"
        "name = \"demo\"\n"
        "version = \"0.1.0\"\n"
        "language = \"rust\"\n"
        "[dependencies]\n"
        "alias = { path = \"../real\", package = \"real\", optional = true, "
        "default-features = false, features = [\"a\", \"b\"] }\n"
        "[features]\n"
        "default = [\"alias\", \"alias/b\"]\n");
    if (depopts) {
        CHECK(depopts->dependency_count == 1);
        if (depopts->dependency_count == 1) {
            const CfPkgDependency *d = &depopts->dependencies[0];
            CHECK_STRING(d->name, 5, "alias");
            CHECK_STRING(d->path, 7, "../real");
            CHECK(d->package != NULL);
            if (d->package) CHECK_STRING(d->package, 4, "real");
            CHECK(d->optional == 1);
            CHECK(d->default_features == 0);
            CHECK(d->feature_count == 2);
            if (d->feature_count == 2) {
                CHECK_STRING(d->features[0], 1, "a");
                CHECK_STRING(d->features[1], 1, "b");
            }
        }
    }
    cfpkg_manifest_free(depopts);
    MANIFEST_FAIL("[package]\n"
                  "name = \"demo\"\n"
                  "version = \"0.1.0\"\n"
                  "language = \"rust\"\n"
                  "[dependencies]\n"
                  "alias = { path = \"../real\", optional = \"yes\" }\n",
                  "optional must be a boolean", 6);
    MANIFEST_FAIL("[package]\n"
                  "name = \"demo\"\n"
                  "version = \"0.1.0\"\n"
                  "language = \"rust\"\n"
                  "[dependencies]\n"
                  "alias = { path = \"../real\", default-features = 1 }\n",
                  "default-features must be a boolean", 6);
    MANIFEST_FAIL("[package]\n"
                  "name = \"demo\"\n"
                  "version = \"0.1.0\"\n"
                  "language = \"rust\"\n"
                  "[dependencies]\n"
                  "real = { path = \"../real\" }\n"
                  "[features]\n"
                  "bad = [\"dep:real\"]\n",
                  "references non-optional dependency 'real'", 8);



    CfPkgManifest *weak = MANIFEST_OK(
        "[package]\n"
        "name = \"weak\"\n"
        "version = \"0.1.0\"\n"
        "language = \"rust\"\n"
        "[dependencies]\n"
        "lib = { path = \"../lib\", optional = true }\n"
        "[features]\n"
        "default = [\"lib?/magic\"]\n");
    if (weak) {
        CHECK(weak->feature_count == 1);
        if (weak->feature_count == 1 &&
            weak->features[0].member_count == 1)
            CHECK_STRING(weak->features[0].members[0], strlen(weak->features[0].members[0]),
                         "lib?/magic");
    }
    cfpkg_manifest_free(weak);
    MANIFEST_FAIL("[package]\nname = \"weak\"\nversion = \"0.1.0\"\n"
                  "language = \"rust\"\n[features]\n"
                  "default = [\"missing?/magic\"]\n",
                  "references unknown dependency 'missing'", 6);
    CfPkgManifest *ws_defaults = MANIFEST_OK(
        "[workspace]\n"
        "members = [\"crates/*\"]\n"
        "default-members = [\"crates/app\", \"tools/*\"]\n");
    if (ws_defaults) {
        CHECK(ws_defaults->workspace.default_member_count == 2);
        if (ws_defaults->workspace.default_member_count == 2) {
            CHECK_STRING(ws_defaults->workspace.default_members[0], 10,
                         "crates/app");
            CHECK_STRING(ws_defaults->workspace.default_members[1], 7,
                         "tools/*");
        }
    }
    cfpkg_manifest_free(ws_defaults);
    MANIFEST_FAIL("[workspace]\nmembers = [\"crates/*\"]\n"
                  "default-members = [\"../outside\"]\n",
                  "must stay inside the workspace", 3);
    MANIFEST_FAIL("[workspace]\nmembers = [\"crates/*\"]\n"
                  "default-members = []\n",
                  "must not be empty", 3);

    CfPkgManifest *ws = MANIFEST_OK(
        "[workspace]\n"
        "members = [\"crates/*\", \"tools/app\"]\n"
        "exclude = [\"crates/old\"]\n");
    if (ws) {
        CHECK(ws->has_workspace && !ws->has_package);
        CHECK(ws->workspace.member_count == 2);
        CHECK(ws->workspace.exclude_count == 1);
        if (ws->workspace.member_count == 2)
            CHECK_STRING(ws->workspace.members[0],
                         strlen(ws->workspace.members[0]), "crates/*");
    }
    cfpkg_manifest_free(ws);

    ws = MANIFEST_OK(
        "[package]\n"
        "name = \"rootpkg\"\n"
        "version = \"0.1.0\"\n"
        "language = \"rust\"\n"
        "[workspace]\n"
        "members = [\"crates/*\"]\n");
    if (ws) {
        CHECK(ws->has_workspace && ws->has_package);
        CHECK_STRING(ws->name, strlen(ws->name), "rootpkg");
        CHECK(ws->workspace.member_count == 1);
    }
    cfpkg_manifest_free(ws);

    MANIFEST_FAIL("[workspace]\n", "missing required key 'workspace.members'", 1);
    MANIFEST_FAIL("[workspace]\nmembers = []\n",
                  "workspace.members must not be empty", 2);
    MANIFEST_FAIL("[workspace]\nmembers = [\"/abs\"]\n",
                  "must be relative", 2);
    MANIFEST_FAIL("[workspace]\nmembers = [\"../up\"]\n",
                  "must stay inside the workspace", 2);
    MANIFEST_FAIL("[workspace]\nmembers = [\"crates/*\"]\nfoo = 1\n",
                  "unknown key 'workspace.foo'", 3);
    MANIFEST_FAIL("[workspace]\nmembers = [\"crates/*\"]\n[features]\nffi = []\n",
                  "virtual workspace manifests only support [workspace]", 3);
}

static void test_requirements_parser(void) {
    const char *txt =
        "# comment line\n"
        "\n"
        "roman==4.2 # inline comment\n"
        "My-Pkg[extra]>=1.0; python_version >= '3.8'\n"
        "-r other.txt\n"
        "wcwidth\n";
    CfPkgReq *reqs = NULL;
    size_t count = 0;
    char err[256] = {0};
    CHECK(cfpkg_parse_requirements(txt, &reqs, &count, err, sizeof(err)) == 0);
    CHECK(count == 3);
    if (count == 3) {
        CHECK_STRING(reqs[0].name, strlen(reqs[0].name), "roman");
        CHECK_STRING(reqs[0].mod_name, strlen(reqs[0].mod_name), "roman");
        CHECK(reqs[0].version != NULL);
        if (reqs[0].version) CHECK_STRING(reqs[0].version, strlen(reqs[0].version), "4.2");

        CHECK_STRING(reqs[1].name, strlen(reqs[1].name), "My-Pkg");
        CHECK_STRING(reqs[1].mod_name, strlen(reqs[1].mod_name), "my_pkg");
        CHECK(reqs[1].version == NULL);

        CHECK_STRING(reqs[2].name, strlen(reqs[2].name), "wcwidth");
        CHECK_STRING(reqs[2].mod_name, strlen(reqs[2].mod_name), "wcwidth");
        CHECK(reqs[2].version == NULL);
    }
    cfpkg_reqs_free(reqs, count);
}

int main(void) {
    test_toml_document();
    test_toml_empty_and_crlf();
    test_toml_errors();
    test_toml_builder();
    test_provider_registry();
    test_sha256();
    test_manifest();
    test_requirements_parser();
    if (checks_failed) {
        fprintf(stderr, "cfpkg selftest: %d of %d checks failed\n", checks_failed,
                checks_run);
        return 1;
    }
    printf("cfpkg selftest: %d checks passed\n", checks_run);
    return 0;
}

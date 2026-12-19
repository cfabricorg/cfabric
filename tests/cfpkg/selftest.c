#include "provider.h"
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
    static const CfPkgProvider fake = {"fake", "fake provider for core tests"};
    static const CfPkgProvider fake_duplicate = {"fake", "duplicate"};
    static const CfPkgProvider second = {"second", "second provider"};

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

    static const CfPkgProvider bad_language = {"Bad", "description"};
    static const CfPkgProvider empty_language = {"", "description"};
    static const CfPkgProvider bad_key = {"has space", "description"};
    static const CfPkgProvider no_description = {"valid", ""};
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

int main(void) {
    test_toml_document();
    test_toml_empty_and_crlf();
    test_toml_errors();
    test_toml_builder();
    test_provider_registry();
    if (checks_failed) {
        fprintf(stderr, "cfpkg selftest: %d of %d checks failed\n", checks_failed,
                checks_run);
        return 1;
    }
    printf("cfpkg selftest: %d checks passed\n", checks_run);
    return 0;
}

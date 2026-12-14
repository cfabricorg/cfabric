#!/usr/bin/env python3
"""Generate the TypeScript runtime CORE prelude: src/ir/ts_core_prelude.inc.

A CORE unit is compiled without headers, so every type it shares with the
linked runtime has to be text in the unit. Hand-copying that text drifts
silently: one field added to `CfTsAny` shifts every offset the unit uses, and
nothing fails to compile. So the layouts are derived from the headers
themselves, and the result is committed:

  - the build needs no generated step beyond what it already has, so every
    build system (Makefile, meson, build_x64) sees the same bytes;
  - `tests/rt/test_rt_caps.py` regenerates this file and fails with instructions
    when the headers have moved on without it.

The glue below the layouts is not from a header -- it is the part of the runtime
the unit needs and the archive hides in `.c`: the allocator prototype, the two
immortal singletons, the typed-boundary helper, and the aggregate allocation
that keeps a boxed collection and its header together.

Usage: python3 tools/gen_ts_core_prelude.py > src/ir/ts_core_prelude.inc
"""
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
HEADERS = [
    ROOT / "src/frontend/ts/ts_runtime.h",
    ROOT / "src/frontend/ts/ts_value.h",
]

TYPEDEFS = """\
typedef unsigned long size_t;
typedef _Bool bool;
typedef unsigned int uint32_t;
typedef unsigned short uint16_t;
typedef unsigned long long uint64_t;
"""

GLUE = """\
void *malloc(unsigned long bytes);
void free(void *pointer);
void *realloc(void *pointer, unsigned long bytes);
void *calloc(unsigned long count, unsigned long size);
int fprintf(void *stream, const char *format, ...);
int snprintf(char *text, unsigned long size, const char *format, ...);
double strtod(const char *text, char **end);
void exit(int status);
void abort(void);
extern void *stderr;

static CfTsAny cf_ts_core_empty[2];
static CfTsAny cf_ts_core_boolean[2];

/* The helpers call each other, and any one of them may still be provided by the
 * linked runtime instead of the unit, so the unit declares them all up front. */
CfTsAny *__cf_ts_any_retain(CfTsAny *value);
void __cf_ts_any_release(CfTsAny *value);
CfTsString *cf_ts_new_string(size_t length);
size_t cf_ts_format_number(double number, char *text);
CfTsAny *cf_ts_box_owned_string(CfTsString *string);
CfTsAny *__cf_ts_any_empty(bool is_null);
CfTsAny *__cf_ts_any_from_number(double number);
CfTsString *__cf_ts_string_retain(CfTsString *string);
void __cf_ts_string_release(CfTsString *string);
bool __cf_ts_string_equal(const CfTsString *left, const CfTsString *right);

static void cf_ts_core_expect_tag(const CfTsAny *value, int tag, const char *name) {
    if (value->tag == tag) return;
    fprintf(stderr, "cfabric: TypeScript: expected %s at typed value boundary\\n", name);
    exit(1);
}

/* A boxed collection and its header share one allocation, exactly as the linked
 * runtime does, so one free() releases both. */
typedef struct {
    CfTsAny value;
    CfTsCollection collection;
} TsAggregate;

/* The property lookup both object_set and any_get use: open addressing over a
 * table twice the capacity, FNV-1a on the UTF-16 code units. */
static size_t *cf_ts_core_find_property(const CfTsCollection *collection, const CfTsString *key) {
    uint64_t hash = 0xCBF29CE484222325ULL;
    size_t i, mask, slot, entry;
    for (i = 0; i < key->length; i++)
        hash = (hash ^ key->text[i]) * 0x100000001B3ULL;
    mask = collection->capacity * 2 - 1;
    slot = (size_t)hash & mask;
    while (collection->lookup[slot]) {
        entry = collection->lookup[slot] - 1;
        if (__cf_ts_string_equal(collection->entries[entry].key, key)) break;
        slot = (slot + 1) & mask;
    }
    return &collection->lookup[slot];
}

/* An array index is a canonical decimal string: no leading zero, at most ten
 * digits, and it must fit a uint32. */
static uint32_t cf_ts_core_array_index(const CfTsString *key) {
    uint64_t n = 0;
    size_t i;
    if (!key->length || key->length > 10) return 0xffffffffu;
    if (key->length > 1 && key->text[0] == '0') return 0xffffffffu;
    for (i = 0; i < key->length; i++) {
        uint16_t c = key->text[i];
        if (c < '0' || c > '9') return 0xffffffffu;
        n = 10 * n + (c - '0');
    }
    return n < 0xffffffffu ? (uint32_t)n : 0xffffffffu;
}

static void *cf_ts_core_grow(void *data, size_t *capacity, size_t unit_size) {
    size_t next = *capacity ? *capacity * 2 : 8;
    if (next < *capacity || next > (size_t)-1 / unit_size) abort();
    void *result = realloc(data, next * unit_size);
    if (!result) abort();
    *capacity = next;
    return result;
}
"""


def layout_text():
    """The header bodies, minus preprocessor lines and function prototypes."""
    out = []
    for header in HEADERS:
        for line in header.read_text().splitlines():
            if line.startswith("#"):
                continue
            stripped = line.strip()
            # A prototype is the one kind of declaration the unit does not need:
            # the unit provides the bodies, or the runtime does.
            if "(" in stripped and stripped.endswith(";"):
                continue
            out.append(line.rstrip())

    # Collapse the blank lines the dropped declarations leave behind.
    collapsed, blank = [], False
    for line in out:
        if not line:
            if blank:
                continue
            blank = True
        else:
            blank = False
        collapsed.append(line)
    return "\n".join(collapsed).strip("\n")


def c_string(text):
    return "".join('"%s\\n"\n' % line.replace("\\", "\\\\").replace('"', '\\"')
                   for line in text.splitlines())


def main():
    body = TYPEDEFS + "\n" + layout_text() + "\n\n" + GLUE
    sys.stdout.write(
        "/* Generated by tools/gen_ts_core_prelude.py from ts_runtime.h and\n"
        " * ts_value.h -- do not edit. Regenerate with that script; make test-rt\n"
        " * fails while this file is stale. */\n")
    sys.stdout.write(c_string(body))


if __name__ == "__main__":
    main()

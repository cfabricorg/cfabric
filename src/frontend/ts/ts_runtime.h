#ifndef CF_TS_RUNTIME_H
#define CF_TS_RUNTIME_H

/* The runtime's types and the ABI the frontend emits calls against. The
 * implementation is catalog text now (src/ir/rt_caps.c): this header is what
 * tools/gen_ts_core_prelude.py reads for the layouts, and what ts.c includes
 * for its own values. Nothing here is linked. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A reference count of zero marks an immortal literal. Length counts UTF-16
 * code units, including any embedded zeroes or unpaired surrogates. */
typedef struct CfTsString {
    uint64_t refs, length;
    uint16_t text[];
} CfTsString;

/* Text is stored in whole 64-bit words of four code units.  The units after the
 * last one are zero, and at least one further word follows, so comparing two
 * strings never needs a tail loop, every string has 16 readable bytes, and a
 * word read at any unit up to `length` stays inside the allocation.  Both
 * allocators, literals.inc and the unit's prelude, define cf_ts_string_bytes. */
enum { CF_TS_WORD_UNITS = 4 };

enum { CF_TS_NUMBER_TEXT = 32 };

CfTsString *__cf_ts_string_retain(CfTsString *string);
CfTsString *cf_ts_new_string(size_t length);
void cf_ts_free_string(CfTsString *string);
void __cf_ts_string_release(CfTsString *string);
bool __cf_ts_string_equal(const CfTsString *left, const CfTsString *right);
void __cf_ts_string_log(const CfTsString *string);

typedef struct CfTsAny CfTsAny;

enum CfTsPartKind { CF_TS_PART_STRING, CF_TS_PART_NUMBER, CF_TS_PART_BOOLEAN, CF_TS_PART_ANY,
                    CF_TS_PART_OWNED_STRING };
typedef struct {
    uint64_t kind;
    union {
        const CfTsString *string;
        double number;
        uint64_t boolean;
        const CfTsAny *any;
    } value;
    size_t length;
    char ascii[CF_TS_NUMBER_TEXT];
} CfTsStringPart;
CfTsString *__cf_ts_join_parts(CfTsStringPart *parts, size_t count);
void __cf_ts_log_parts(CfTsStringPart *parts, size_t count);

CfTsAny *__cf_ts_any_retain(CfTsAny *value);
void __cf_ts_any_release(CfTsAny *value);
CfTsAny *__cf_ts_any_empty(bool is_null);
CfTsAny *__cf_ts_any_from_number(double number);
CfTsAny *__cf_ts_bigint(CfTsAny *value);
CfTsAny *__cf_ts_bigint_from_u64(uint64_t value);
CfTsAny *__cf_ts_arithmetic(const CfTsAny *left, const CfTsAny *right, long long op);
double __cf_ts_numeric_compare(const CfTsAny *left, const CfTsAny *right);
double __cf_ts_bitwise(double left, double right, long long op);
CfTsAny *__cf_ts_bigint_width(double width, const CfTsAny *value, bool is_signed);
void __cf_ts_expect_bigint(const CfTsAny *value);
double __cf_ts_number(const CfTsAny *value);
bool __cf_ts_is_integer(const CfTsAny *value, bool safe);
void __cf_ts_freeze(CfTsAny *value);
bool __cf_ts_is_frozen(const CfTsAny *value);
CfTsString *__cf_ts_bigint_text(const CfTsAny *value, double radix);
CfTsAny *__cf_ts_any_from_bool(bool boolean);
CfTsAny *__cf_ts_any_from_string(CfTsString *string);
double __cf_ts_any_expect_number(const CfTsAny *value);
bool __cf_ts_any_expect_bool(const CfTsAny *value);
CfTsString *__cf_ts_any_expect_string(const CfTsAny *value);
CfTsAny *__cf_ts_any_add(const CfTsAny *left, const CfTsAny *right);
bool __cf_ts_any_equal(const CfTsAny *left, const CfTsAny *right);
bool __cf_ts_any_truthy(const CfTsAny *value);
CfTsAny *__cf_ts_any_array(void);
CfTsAny *__cf_ts_any_object(void);
double __cf_ts_array_push(CfTsAny *array, CfTsAny *value);
void __cf_ts_array_push_fill_bool(CfTsAny *array, double count, bool boolean);
CfTsAny *__cf_ts_array_filter_boolean(const CfTsAny *array);
bool __cf_ts_string_includes(const CfTsString *text, const CfTsString *needle);
double __cf_ts_string_index_of(const CfTsString *text, const CfTsString *needle, double from);
CfTsString *__cf_ts_string_slice(const CfTsString *text, double start, double end);
CfTsString *__cf_ts_string_trim(const CfTsString *text);
double __cf_ts_math_extreme(double a, double b, bool maximum);
CfTsString *__cf_ts_typeof(const CfTsAny *value);
bool __cf_ts_nullish(const CfTsAny *value);
CfTsString *__cf_ts_array_join(const CfTsAny *array, const CfTsString *separator);
void __cf_ts_throw_error(const CfTsString *message);
void __cf_ts_object_set(CfTsAny *object, CfTsString *key, CfTsAny *value);
void __cf_ts_set_index(CfTsAny *object, double index, CfTsAny *value);
void __cf_ts_set_bool_index(CfTsAny *object, double index, bool boolean);
void __cf_ts_set_number(CfTsAny *object, double index, double number);
double __cf_ts_remainder(double x, double y);
CfTsAny *__cf_ts_any_get(const CfTsAny *value, const CfTsAny *key);
CfTsAny *__cf_ts_get_name(const CfTsAny *value, const CfTsString *key);
CfTsAny *__cf_ts_get_index(const CfTsAny *value, double index);
double __cf_ts_get_number(const CfTsAny *value, double index);
bool __cf_ts_get_bool(const CfTsAny *value, double index);
double __cf_ts_get_length_number(const CfTsAny *value, const CfTsString *key);
CfTsAny *__cf_ts_json_parse(const CfTsString *text);
CfTsAny *__cf_ts_json_stringify(const CfTsAny *value);
CfTsString *__cf_ts_json_stringify_text(const CfTsAny *value);


#endif

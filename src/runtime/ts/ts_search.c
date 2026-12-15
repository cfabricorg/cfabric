/* Strings report UTF-16 code unit offsets. An array's negative starting
 * index is relative to the end, while a string clamps it to zero. */
static double cf_ts_find_string(const CfTsString *text, const CfTsString *needle, double from) {
    size_t i = 0;
    if (from >= (double)text->length) i = text->length;
    else if (from > 0) i = (size_t)from;
    if (!needle->length) return (double)i;
    if (needle->length > text->length) return -1.0;
    for (; i <= text->length - needle->length; i++) {
        if (!memcmp(text->text + i, needle->text, needle->length * sizeof(uint16_t))) return (double)i;
    }
    return -1.0;
}

bool __cf_ts_string_includes(const CfTsString *text, const CfTsString *needle) {
    return cf_ts_find_string(text, needle, 0) >= 0;
}

double __cf_ts_index_of(const CfTsAny *source, const CfTsAny *item, double from) {
    size_t i = 0, length;
    if (source->tag == CF_TS_STRING) {
        cf_ts_core_expect_tag(item, CF_TS_STRING, "string");
        return cf_ts_find_string(source->as.string, item->as.string, from);
    }
    cf_ts_core_expect_tag(source, CF_TS_ARRAY, "array or string");
    length = source->as.collection->length;
    if (from >= (double)length) return -1.0;
    if (from > 0) i = (size_t)from;
    else if (from <= -1 && from > -(double)length) i = length - (size_t)(-from);
    for (; i < length; i++) {
        if (__cf_ts_any_equal(source->as.collection->entries[i].value, item)) return (double)i;
    }
    return -1.0;
}

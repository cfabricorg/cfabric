/* Strings report UTF-16 code unit offsets. An array's negative starting
 * index is relative to the end, while a string clamps it to zero. */
static double cf_ts_find_string(const CfTsString *text, const CfTsString *needle, double from) {
    size_t i = 0;
    if (from >= (double)text->length) i = text->length;
    else if (from > 0) i = (size_t)from;
    if (!needle->length) return (double)i;
    if (needle->length > text->length) return -1.0;
    const uint16_t *units = text->text, *search = needle->text;
    size_t count = needle->length;
    /* Look for the first unit four at a time.  The lowest flagged lane is always
     * exact; the subtraction can only borrow into the lanes above it. */
    uint64_t first = search[0] * 0x0001000100010001ULL;
    uint64_t head = *(const uint64_t *)search;
    uint64_t mask = count < 4 ? (1ULL << (count * 16)) - 1 : ~0ULL;
    size_t last = text->length - count;
    while (i <= last) {
        uint64_t word = *(const uint64_t *)(units + i), other = word ^ first;
        uint64_t hit = (other - 0x0001000100010001ULL) & ~other & 0x8000800080008000ULL;
        if (!hit) { i += 4; continue; }
        i += (size_t)__builtin_ctzll(hit) >> 4;
        if (i > last) break;
        if (!((*(const uint64_t *)(units + i) ^ head) & mask) &&
            (count <= 4 || !memcmp(units + i, search, count * sizeof(uint16_t)))) return (double)i;
        i++;
    }
    return -1.0;
}

bool __cf_ts_string_includes(const CfTsString *text, const CfTsString *needle) {
    return cf_ts_find_string(text, needle, 0) >= 0;
}

double __cf_ts_string_index_of(const CfTsString *text, const CfTsString *needle, double from) {
    return cf_ts_find_string(text, needle, from);
}

double __cf_ts_index_of(const CfTsAny *source, const CfTsAny *item, double from) {
    size_t i = 0, length;
    if (source->tag == CF_TS_STRING) {
        cf_ts_core_expect_tag(item, CF_TS_STRING, "string");
        return cf_ts_find_string(source->as.string, item->as.string, from);
    }
    cf_ts_core_expect_tag(source, CF_TS_ARRAY, "array or string");
    if (source->as.collection->dense_kind) cf_ts_collection_materialize(source->as.collection);
    length = source->as.collection->length;
    if (from >= (double)length) return -1.0;
    if (from > 0) i = (size_t)from;
    else if (from <= -1 && from > -(double)length) i = length - (size_t)(-from);
    for (; i < length; i++) {
        if (__cf_ts_any_equal(cf_ts_slot_box(source->as.collection, &source->as.collection->entries[i]), item)) return (double)i;
    }
    return -1.0;
}

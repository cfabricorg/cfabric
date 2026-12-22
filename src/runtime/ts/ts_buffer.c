/* Buffers own the bytes immediately following their reference-counted box.
 * Helpers borrow their arguments and return an owned result. */
CfTsString *__cf_ts_buffer_text(const CfTsAny *data) {
    if (data->tag == CF_TS_STRING) return __cf_ts_string_retain(data->as.string);
    cf_ts_core_expect_tag(data, CF_TS_BUFFER, "Buffer");
    return cf_ts_decode_utf8((const unsigned char *)(data + 1), data->as.byte_length);
}

bool __cf_ts_buffer_is(const CfTsAny *data) {
    return data->tag == CF_TS_BUFFER;
}

static CfTsAny *cf_ts_buffer_new(size_t length) {
    CfTsAny *out;
    if (length > (size_t)-1 - sizeof(CfTsAny)) cf_ts_core_error("Buffer length overflow");
    out = malloc(sizeof(CfTsAny) + length);
    if (!out) cf_ts_core_error("cannot allocate Buffer");
    out->lifetime.refs = 1;
    out->tag = CF_TS_BUFFER;
    out->as.byte_length = length;
    return out;
}

/* Above 2^60 every representable double is already a multiple of 256. */
static unsigned char cf_ts_buffer_byte(double n) {
    if (!(n > -1152921504606846976.0 && n < 1152921504606846976.0)) return 0;
    return (unsigned char)(long long)n;
}

CfTsAny *__cf_ts_buffer_alloc(double size, double fill) {
    CfTsAny *out;
    unsigned char byte = cf_ts_buffer_byte(fill);
    size_t i;
    if (!(size >= 0 && size <= 9007199254740991.0)) cf_ts_core_error("invalid Buffer size");
    out = cf_ts_buffer_new((size_t)size);
    for (i = 0; i < out->as.byte_length; i++) ((unsigned char *)(out + 1))[i] = byte;
    return out;
}

CfTsAny *__cf_ts_buffer_from(const CfTsAny *source) {
    CfTsAny *out;
    size_t i, length;
    if (source->tag == CF_TS_ARRAY) {
        if (source->as.collection->dense_kind) cf_ts_collection_materialize(source->as.collection);
        length = source->as.collection->length;
        out = cf_ts_buffer_new(length);
        for (i = 0; i < length; i++) {
            CfTsAny *item = cf_ts_slot_box(source->as.collection, &source->as.collection->entries[i]);
            cf_ts_core_expect_tag(item, CF_TS_NUMBER, "number");
            ((unsigned char *)(out + 1))[i] = cf_ts_buffer_byte(item->as.number);
        }
    } else if (source->tag == CF_TS_STRING) {
        char *bytes = cf_ts_encode_utf8(source->as.string, &length);
        out = cf_ts_buffer_new(length);
        memcpy(out + 1, bytes, length);
        free(bytes);
    } else {
        cf_ts_core_expect_tag(source, CF_TS_BUFFER, "Buffer, string or number array");
        out = cf_ts_buffer_new(source->as.byte_length);
        memcpy(out + 1, source + 1, source->as.byte_length);
    }
    return out;
}

CfTsAny *__cf_ts_buffer_concat(const CfTsAny *list) {
    size_t i, length = 0, offset = 0;
    CfTsAny *out;
    cf_ts_core_expect_tag(list, CF_TS_ARRAY, "Buffer array");
    if (list->as.collection->dense_kind) cf_ts_collection_materialize(list->as.collection);
    for (i = 0; i < list->as.collection->length; i++) {
        const CfTsAny *part = cf_ts_slot_box(list->as.collection, &list->as.collection->entries[i]);
        cf_ts_core_expect_tag(part, CF_TS_BUFFER, "Buffer");
        if (part->as.byte_length > (size_t)-1 - length) cf_ts_core_error("Buffer length overflow");
        length += part->as.byte_length;
    }
    out = cf_ts_buffer_new(length);
    for (i = 0; i < list->as.collection->length; i++) {
        const CfTsAny *part = cf_ts_slot_box(list->as.collection, &list->as.collection->entries[i]);
        memcpy((unsigned char *)(out + 1) + offset, part + 1, part->as.byte_length);
        offset += part->as.byte_length;
    }
    return out;
}

double __cf_ts_buffer_compare(const CfTsAny *left, const CfTsAny *right) {
    const unsigned char *a = (const unsigned char *)(left + 1);
    const unsigned char *b = (const unsigned char *)(right + 1);
    size_t i;
    cf_ts_core_expect_tag(left, CF_TS_BUFFER, "Buffer");
    cf_ts_core_expect_tag(right, CF_TS_BUFFER, "Buffer");
    for (i = 0; i < left->as.byte_length && i < right->as.byte_length; i++) {
        if (a[i] != b[i]) return a[i] < b[i] ? -1.0 : 1.0;
    }
    if (left->as.byte_length == right->as.byte_length) return 0.0;
    return left->as.byte_length < right->as.byte_length ? -1.0 : 1.0;
}

CfTsAny *__cf_ts_buffer_subarray(const CfTsAny *source, double start, double end) {
    size_t first, last;
    CfTsAny *out;
    cf_ts_core_expect_tag(source, CF_TS_BUFFER, "Buffer");
    first = cf_ts_slice_index(start, source->as.byte_length);
    last = cf_ts_slice_index(end, source->as.byte_length);
    out = cf_ts_buffer_new(last > first ? last - first : 0);
    memcpy(out + 1, (const unsigned char *)(source + 1) + first, out->as.byte_length);
    return out;
}

CfTsAny *__cf_ts_any_slice(const CfTsAny *source, double start, double end) {
    if (source->tag == CF_TS_STRING)
        return cf_ts_box_owned_string(__cf_ts_string_slice(source->as.string, start, end));
    if (source->tag == CF_TS_ARRAY) {
        CfTsCollection *items = source->as.collection;
        if (items->dense_kind) cf_ts_collection_materialize(items);
        size_t first = cf_ts_slice_index(start, items->length);
        size_t last = cf_ts_slice_index(end, items->length);
        CfTsAny *out = __cf_ts_any_array();
        for (size_t i = first; i < last; i++) cf_ts_push_slot(out, &items->entries[i]);
        return out;
    }
    return __cf_ts_buffer_subarray(source, start, end);
}

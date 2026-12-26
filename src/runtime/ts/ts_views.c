/* Native byte buffers and DataViews use the same backing store. */

static CfTsAny *cf_ts_wrap_buffer(CfTsAny *bytes) {
    if (!cf_ts_array_buffer_proto) cf_ts_array_buffer_proto = __cf_ts_any_object();
    CfTsAny *box = __cf_ts_object_create(cf_ts_array_buffer_proto);
    cf_ts_hidden_field(box, "bytes", __cf_ts_any_retain(bytes));
    cf_ts_hidden_field(box, "byteLength", __cf_ts_any_from_number(bytes->as.byte_length));
    return box;
}

static size_t cf_ts_offset(CfTsAny *arg, size_t fallback) {
    if (arg->tag == CF_TS_UNDEFINED) return fallback;
    double x = __cf_ts_number(arg);
    if (x != x) return 0;
    return x >= 0 && x <= 9007199254740991.0 ? (size_t)x : (size_t)-1;
}

static CfTsAny *cf_ts_view_io(CfTsAny *method, CfTsAny *self, CfTsAny *args) {
    const CfTsString *op = method->as.string;
    bool write = op->text[0] == 's', fp = op->text[3] == 'F', sign = op->text[3] == 'I';
    unsigned last = op->text[op->length-1];
    size_t width = last == '8' ? 1 : last == '6' ? 2 : last == '2' ? 4 : 8;
    if (self->tag != CF_TS_OBJECT || ((TsAggregate *)self)->prototype != cf_ts_view_proto)
        return cf_ts_type_error("invalid DataView receiver");
    CfTsAny *buffer = cf_ts_node_get(self, "buffer");
    CfTsAny *data = cf_ts_node_get(buffer, "bytes");
    size_t base = cf_ts_offset(cf_ts_node_get(self, "byteOffset"), 0);
    size_t length = cf_ts_offset(cf_ts_node_get(self, "byteLength"), 0);
    size_t pos = cf_ts_offset(cf_ts_argument(args, 0), 0);
    if (!data || data->tag != CF_TS_BUFFER || base > data->as.byte_length ||
        length > data->as.byte_length-base || pos > length || width > length-pos)
        return cf_ts_type_error("DataView offset out of range");
    unsigned char *p = (unsigned char *)(data + 1) + base + pos;
    bool little = __cf_ts_any_truthy(cf_ts_argument(args, write ? 2 : 1));
    uint64_t word = 0;
    if (write) {
        double n = __cf_ts_number(cf_ts_argument(args, 1));
        if (fp && width == 8) memcpy(&word, &n, 8);
        else if (fp) {
            float f = (float)n;
            memcpy(&word, &f, 4);
        } else if (n > -9.22e18 && n < 9.22e18) word = (uint64_t)(long long)n;
        for (size_t i = 0; i < width; i++) p[little ? i : width-1-i] = (unsigned char)(word >> (8*i));
        return __cf_ts_any_empty(false);
    }
    for (size_t i = 0; i < width; i++) word = (word << 8) | p[little ? width-1-i : i];
    double n = (double)(long long)word;
    if (fp && width == 8) memcpy(&n, &word, 8);
    else if (fp) {
        float f;
        memcpy(&f, &word, 4);
        n = f;
    } else if (sign && (word & (1ULL << (width*8-1)))) n -= (double)(1ULL << (width*8));
    return __cf_ts_any_from_number(n);
}

static CfTsAny *cf_ts_dataview_prototype(void) {
    if (!cf_ts_view_proto) {
        const char *names[] = {
            "getUint8","getUint16","getUint32","getInt8","getInt16","getInt32","getFloat32","getFloat64",
            "setUint8","setUint16","setUint32","setInt8","setInt16","setInt32","setFloat32","setFloat64",0
        };
        cf_ts_view_proto = __cf_ts_any_object();
        for (unsigned i = 0; names[i]; i++) cf_ts_builtin_method(cf_ts_view_proto, names[i], cf_ts_view_io);
    }
    return __cf_ts_any_retain(cf_ts_view_proto);
}

static CfTsAny *cf_ts_new_view(const CfTsString *op, CfTsAny *args) {
    CfTsAny *arg = cf_ts_argument(args, 0);
    bool raw = cf_ts_node_equal(op, "ArrayBuffer");
    bool view = cf_ts_node_equal(op, "DataView");
    if (!view && (raw || arg->tag == CF_TS_NUMBER || arg->tag == CF_TS_UNDEFINED)) {
        CfTsAny *bytes = __cf_ts_buffer_alloc(cf_ts_offset(arg, 0), 0);
        if (!raw) return bytes;
        CfTsAny *result = cf_ts_wrap_buffer(bytes);
        __cf_ts_any_release(bytes);
        return result;
    }
    if (!view && (arg->tag == CF_TS_BUFFER || arg->tag == CF_TS_ARRAY)) return __cf_ts_buffer_from(arg);
    CfTsAny *bytes = arg->tag == CF_TS_OBJECT ? cf_ts_node_get(arg, "bytes") : 0;
    if (!bytes || bytes->tag != CF_TS_BUFFER) return cf_ts_type_error("expected ArrayBuffer");
    size_t base = cf_ts_offset(cf_ts_argument(args, 1), 0);
    size_t length = cf_ts_offset(cf_ts_argument(args, 2), bytes->as.byte_length-base);
    if (base > bytes->as.byte_length || length > bytes->as.byte_length-base)
        return cf_ts_type_error("invalid byte view bounds");
    if (!view) {
        if (!base && length == bytes->as.byte_length) return __cf_ts_any_retain(bytes);
        return __cf_ts_buffer_subarray(bytes, base, base+length);
    }
    CfTsAny *proto = cf_ts_dataview_prototype();
    CfTsAny *out = __cf_ts_object_create(proto);
    __cf_ts_any_release(proto);
    cf_ts_hidden_field(out, "buffer", __cf_ts_any_retain(arg));
    cf_ts_hidden_field(out, "byteOffset", __cf_ts_any_from_number(base));
    cf_ts_hidden_field(out, "byteLength", __cf_ts_any_from_number(length));
    return out;
}

void *memmove(void *dst, const void *src, size_t length);

/* Only expose recognized spellings. The suffix selects the byte order,
 * and a zero width identifies the readIntLE(offset, byteLength) family. */
static bool cf_ts_buffer_reader(const CfTsString *key) {
    const char *names[] = {
        "readInt8", "readUInt8", "readUint8",
        "readInt16LE", "readUInt16LE", "readUint16LE", "readInt16BE", "readUInt16BE", "readUint16BE",
        "readInt32LE", "readUInt32LE", "readUint32LE", "readInt32BE", "readUInt32BE", "readUint32BE",
        "readIntLE", "readUIntLE", "readUintLE", "readIntBE", "readUIntBE", "readUintBE",
        "readBigInt64LE", "readBigUInt64LE", "readBigUint64LE",
        "readBigInt64BE", "readBigUInt64BE", "readBigUint64BE", 0
    };
    for (size_t i = 0; names[i]; i++) if (cf_ts_node_equal(key, names[i])) return true;
    return false;
}

static CfTsAny *cf_ts_byte_method(CfTsAny *method, CfTsAny *self, CfTsAny *args) {
    const CfTsString *op = method->as.string;
    CfTsAny *arg = cf_ts_argument(args, 0);
    if (self->tag != CF_TS_BUFFER) return cf_ts_type_error("expected Buffer");
    size_t length = self->as.byte_length;
    unsigned char *bytes = (unsigned char *)(self + 1);
    if (cf_ts_node_equal(op, "copy")) {
        if (arg->tag != CF_TS_BUFFER) return cf_ts_type_error("expected Buffer target");
        size_t dest = cf_ts_offset(cf_ts_argument(args, 1), 0);
        size_t start = cf_ts_offset(cf_ts_argument(args, 2), 0);
        size_t end = cf_ts_offset(cf_ts_argument(args, 3), length);
        if (end > length) end = length;
        if (start >= end || dest >= arg->as.byte_length) return __cf_ts_any_from_number(0);
        size_t count = end-start;
        if (count > arg->as.byte_length-dest) count = arg->as.byte_length-dest;
        memmove((unsigned char *)(arg+1) + dest, bytes + start, count);
        return __cf_ts_any_from_number(count);
    }
    bool big = op->text[4] == 'B';
    bool sign = op->text[big ? 7 : 4] == 'I';
    bool little = op->text[op->length-2] == 'L';
    unsigned last = op->text[op->length-1];
    unsigned digit = last == '8' ? last : op->text[op->length-3];
    size_t size = big ? 8 : digit == '8' ? 1 : digit == '6' ? 2 : digit == '2' ? 4 : 0;
    if (!size) {
        CfTsAny *width = cf_ts_argument(args, 1);
        if (width->tag != CF_TS_NUMBER || !(width->as.number >= 1 && width->as.number <= 6) ||
            width->as.number != (int)width->as.number) return cf_ts_type_error("invalid Buffer read width");
        size = (size_t)width->as.number;
    }
    size_t start = 0;
    if (arg->tag != CF_TS_UNDEFINED) {
        if (arg->tag != CF_TS_NUMBER || !(arg->as.number >= 0 && arg->as.number <= length) ||
            arg->as.number != (size_t)arg->as.number) return cf_ts_type_error("invalid Buffer offset");
        start = (size_t)arg->as.number;
    }
    if (size > length-start) return cf_ts_type_error("Buffer read out of range");
    uint64_t word = 0;
    for (size_t i = 0; i < size; i++) word = (word << 8) | bytes[start + (little ? size-1-i : i)];
    bool negative = sign && (word & (1ULL << (size*8-1)));
    if (big) {
        CfTsBigInt *b = calloc(1, sizeof(CfTsBigInt) + 8);
        if (!b) abort();
        b->box.lifetime.refs = 1;
        b->box.tag = CF_TS_BIGINT;
        b->negative = negative;
        if (negative) word = 0ULL - word;
        b->words[0] = (uint32_t)word;
        b->words[1] = (uint32_t)(word >> 32);
        b->length = b->words[1] ? 2 : word ? 1 : 0;
        return &b->box;
    }
    if (negative) word -= 1ULL << (size*8);
    return __cf_ts_any_from_number((double)(long long)word);
}

static CfTsAny *cf_ts_byte_field(const CfTsAny *bytes, const CfTsString *key) {
    if (cf_ts_node_equal(key, "byteLength")) return __cf_ts_any_from_number(bytes->as.byte_length);
    if (cf_ts_node_equal(key, "byteOffset")) return __cf_ts_any_from_number(0);
    if (cf_ts_node_equal(key, "buffer")) return cf_ts_wrap_buffer((CfTsAny *)bytes);
    if (cf_ts_buffer_reader(key) || cf_ts_node_equal(key, "copy")) {
        CfTsAny *op = __cf_ts_any_from_string((CfTsString *)key);
        CfTsAny *fn = __cf_ts_closure(cf_ts_byte_method, op);
        __cf_ts_any_release(op);
        return fn;
    }
    return __cf_ts_any_empty(false);
}

/* Shared Node module helpers for boxed properties and text slices. */
static bool cf_ts_node_equal(const CfTsString *s, const char *name) {
    size_t i = 0;
    while (name[i]) {
        if (i == s->length || s->text[i] != name[i]) return false;
        i++;
    }
    return i == s->length;
}

/* Borrow an own property for the lifetime of the input object. */
static CfTsAny *cf_ts_node_get(const CfTsAny *object, const char *name) {
    size_t i;
    cf_ts_core_expect_tag(object, CF_TS_OBJECT, "object");
    CfTsCollection *fields = object->as.collection;
    for (i = 0; i < fields->length; i++)
        if (cf_ts_node_equal(fields->entries[i].key, name)) return fields->entries[i].value;
    return 0;
}

/* Transfer the owned value into the returned object. */
static void cf_ts_node_field(CfTsAny *object, const char *name, CfTsAny *value) {
    CfTsString *key = cf_ts_node_text(name);
    __cf_ts_object_set(object, key, value);
    __cf_ts_string_release(key);
    __cf_ts_any_release(value);
}

static CfTsString *cf_ts_node_slice(const CfTsString *s, size_t start, size_t end) {
    CfTsString *result = cf_ts_new_string(end - start);
    size_t i;
    for (i = start; i < end; i++) result->text[i - start] = s->text[i];
    return result;
}

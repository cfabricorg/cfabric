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
        if (cf_ts_node_equal(fields->entries[i].key, name)) return cf_ts_slot_box((CfTsCollection *)fields, &fields->entries[i]);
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

/* Error identity is internal. Plain objects with name and message properties
 * still have the ordinary Object string representation. */
CfTsAny *__cf_ts_error_constructor(CfTsString *name);

CfTsAny *__cf_ts_error_object(CfTsString *name) {
    CfTsAny *ctor = __cf_ts_error_constructor(name);
    CfTsAny *error = __cf_ts_object_create(cf_ts_node_get(ctor, "prototype"));
    __cf_ts_any_release(ctor);
    ((TsAggregate *)error)->collection.error = true;
    return error;
}

static CfTsAny *cf_ts_named_error(const char *name) {
    CfTsString *kind = cf_ts_node_text(name);
    CfTsAny *error = __cf_ts_error_object(kind);
    cf_ts_node_field(error, "name", cf_ts_box_owned_string(kind));
    return error;
}

static CfTsAny *cf_ts_native_error(const char *name, const char *message) {
    CfTsAny *error = cf_ts_named_error(name);
    cf_ts_node_field(error, "message", cf_ts_box_owned_string(cf_ts_node_text(message)));
    return error;
}

static CfTsString *cf_ts_diagnostic(const CfTsString *label, const CfTsString *detail) {
    if (!label->length) return __cf_ts_string_retain((CfTsString *)detail);
    if (!detail->length) return __cf_ts_string_retain((CfTsString *)label);
    CfTsString *out = cf_ts_new_string(label->length + 2 + detail->length);
    size_t i;
    for (i = 0; i < label->length; i++) out->text[i] = label->text[i];
    out->text[i++] = ':';
    out->text[i++] = ' ';
    for (size_t j = 0; j < detail->length; j++) out->text[i+j] = detail->text[j];
    return out;
}

static CfTsString *cf_ts_error_text(const CfTsAny *error) {
    CfTsAny *name = cf_ts_node_get(error, "name");
    CfTsAny *message = cf_ts_node_get(error, "message");
    if (!message || message->tag != CF_TS_STRING)
        return name && name->tag == CF_TS_STRING ? __cf_ts_string_retain(name->as.string) : cf_ts_node_text("Error");
    if (!name || name->tag != CF_TS_STRING) return __cf_ts_string_retain(message->as.string);
    return cf_ts_diagnostic(name->as.string, message->as.string);
}

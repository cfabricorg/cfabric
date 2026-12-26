/* Strict parseArgs with an explicit argument array and string/boolean options.
 * All lookup helpers borrow from a live options or values object. */
static bool cf_ts_option_flag(const CfTsAny *object, const char *name) {
    CfTsAny *flag = cf_ts_node_get(object, name);
    if (!flag) return false;
    cf_ts_core_expect_tag(flag, CF_TS_BOOLEAN, "boolean option");
    return flag->as.boolean;
}

static CfTsProperty *cf_ts_option(const CfTsAny *options, const CfTsString *word, size_t pos, size_t end) {
    size_t i;
    CfTsCollection *fields = options->as.collection;
    for (i = 0; i < fields->length; i++) {
        CfTsProperty *item = &fields->entries[i];
        if (end) {
            CfTsString *name = item->key;
            size_t k = 0;
            if (name->length != end - pos) continue;
            while (k < name->length && name->text[k] == word->text[pos+k]) k++;
            if (k == name->length) return item;
        } else {
            CfTsAny *alias = cf_ts_node_get(cf_ts_slot_box(fields, item), "short");
            if (!alias) continue;
            cf_ts_core_expect_tag(alias, CF_TS_STRING, "option short name");
            if (alias->as.string->length != 1) cf_ts_core_error("parseArgs invalid short name");
            if (alias->as.string->text[0] == word->text[pos]) return item;
        }
    }
    return 0;
}

static CfTsAny *cf_ts_util_value(CfTsAny *values, const CfTsString *name) {
    CfTsCollection *items = values->as.collection;
    CfTsProperty *field = cf_ts_find_field(items, name);
    return field ? cf_ts_slot_box(items, field) : 0;
}

static void cf_ts_option_store(CfTsAny *values, CfTsAny *options, CfTsProperty *option, CfTsAny *value) {
    if (cf_ts_option_flag(cf_ts_slot_box(options->as.collection, option), "multiple")) {
        CfTsAny *group = cf_ts_util_value(values, option->key);
        if (!group) {
            group = __cf_ts_any_array();
            __cf_ts_object_set(values, option->key, group);
            __cf_ts_any_release(group);
        }
        __cf_ts_array_push(group, value);
    } else __cf_ts_object_set(values, option->key, value);
    __cf_ts_any_release(value);
}

/* Bad user input must reach the caller's catch handler. */
static CfTsAny *cf_ts_option_error(CfTsAny *values, CfTsAny *positionals, const CfTsString *word,
                                    const char *code, const char *message) {
    CfTsAny *error = cf_ts_named_error("TypeError");
    CfTsString *label = cf_ts_node_text(message);
    cf_ts_node_field(error, "message", cf_ts_box_owned_string(cf_ts_diagnostic(label, word)));
    cf_ts_node_field(error, "code", cf_ts_box_owned_string(cf_ts_node_text(code)));
    __cf_ts_string_release(label);
    __cf_ts_any_release(values);
    __cf_ts_any_release(positionals);
    __cf_ts_raise(error, false);
    return 0;
}

CfTsAny *__cf_ts_parse_args(const CfTsAny *config) {
    CfTsAny *args = cf_ts_node_get(config, "args");
    CfTsAny *options = cf_ts_node_get(config, "options");
    CfTsAny *strict = cf_ts_node_get(config, "strict");
    bool allow = cf_ts_option_flag(config, "allowPositionals");
    bool stop = false;
    size_t i;
    if (!args) cf_ts_core_error("parseArgs requires an explicit args array");
    cf_ts_core_expect_tag(args, CF_TS_ARRAY, "parseArgs args array");
    if (options) cf_ts_core_expect_tag(options, CF_TS_OBJECT, "parseArgs options object");
    if ((strict && !cf_ts_option_flag(config, "strict")) || cf_ts_option_flag(config, "tokens") ||
        cf_ts_option_flag(config, "allowNegative"))
        cf_ts_core_error("parseArgs unsupported configuration");
    CfTsAny *values = __cf_ts_any_object();
    CfTsAny *positionals = __cf_ts_any_array();
    CfTsCollection *items = args->as.collection;
    for (i = 0; i < items->length; i++) {
        CfTsAny *arg = cf_ts_slot_box(items, &items->entries[i]);
        cf_ts_core_expect_tag(arg, CF_TS_STRING, "command line argument");
        CfTsString *word = arg->as.string;
        size_t length = word->length;
        if (stop || length < 2 || word->text[0] != '-') {
            if (!allow) return cf_ts_option_error(values, positionals, word,
                "ERR_PARSE_ARGS_UNEXPECTED_POSITIONAL", "unexpected positional argument");
            __cf_ts_array_push(positionals, arg);
            continue;
        }
        bool long_name = word->text[1] == '-';
        size_t pos = long_name ? 2 : 1;
        if (pos == length) {
            stop = true;
            continue;
        }
        while (pos < length) {
            size_t end = 0;
            if (long_name) {
                end = pos;
                while (end < length && word->text[end] != '=') end++;
            }
            CfTsProperty *option = options ? cf_ts_option(options, word, pos, end) : 0;
            if (!option) return cf_ts_option_error(values, positionals, word,
                "ERR_PARSE_ARGS_UNKNOWN_OPTION", "unknown option");
            CfTsAny *type = cf_ts_node_get(cf_ts_slot_box(options->as.collection, option), "type");
            if (!type) cf_ts_core_error("parseArgs missing option type");
            cf_ts_core_expect_tag(type, CF_TS_STRING, "option type");
            pos = long_name ? end : pos + 1;
            CfTsAny *value;
            if (cf_ts_node_equal(type->as.string, "boolean")) {
                if (long_name && end != length) return cf_ts_option_error(values, positionals, word,
                    "ERR_PARSE_ARGS_INVALID_OPTION_VALUE", "boolean option takes no value");
                value = __cf_ts_any_from_bool(true);
            } else if (cf_ts_node_equal(type->as.string, "string")) {
                if (pos < length) {
                    if (long_name) pos++;
                    value = cf_ts_box_owned_string(cf_ts_node_slice(word, pos, length));
                    pos = length;
                } else {
                    if (++i == items->length) return cf_ts_option_error(values, positionals, word,
                        "ERR_PARSE_ARGS_INVALID_OPTION_VALUE", "missing option value");
                    value = cf_ts_slot_box(items, &items->entries[i]);
                    cf_ts_core_expect_tag(value, CF_TS_STRING, "option value");
                    if (value->as.string->length > 1 && value->as.string->text[0] == '-')
                        return cf_ts_option_error(values, positionals, word,
                            "ERR_PARSE_ARGS_INVALID_OPTION_VALUE", "ambiguous option value");
                    __cf_ts_any_retain(value);
                }
            } else cf_ts_core_error("parseArgs unknown option type");
            cf_ts_option_store(values, options, option, value);
        }
    }
    if (options) {
        for (i = 0; i < options->as.collection->length; i++) {
            CfTsProperty *option = &options->as.collection->entries[i];
            CfTsAny *fallback = cf_ts_node_get(cf_ts_slot_box(options->as.collection, option), "default");
            if (fallback && !cf_ts_util_value(values, option->key))
                __cf_ts_object_set(values, option->key, fallback);
        }
    }
    CfTsAny *result = __cf_ts_any_object();
    cf_ts_node_field(result, "values", values);
    cf_ts_node_field(result, "positionals", positionals);
    return result;
}

int isatty(int fd);

CfTsString *__cf_ts_style_text(CfTsString *style, CfTsString *text) {
    const char *force = getenv("FORCE_COLOR");
    bool color = force ? !(force[0] == '0' && !force[1]) :
        isatty(1) && !getenv("NO_COLOR") && !getenv("NODE_DISABLE_COLORS");
    unsigned code;
    if (cf_ts_node_equal(style, "black")) code = 30;
    else if (cf_ts_node_equal(style, "red")) code = 31;
    else if (cf_ts_node_equal(style, "green")) code = 32;
    else if (cf_ts_node_equal(style, "yellow")) code = 33;
    else if (cf_ts_node_equal(style, "blue")) code = 34;
    else if (cf_ts_node_equal(style, "magenta")) code = 35;
    else if (cf_ts_node_equal(style, "cyan")) code = 36;
    else if (cf_ts_node_equal(style, "white")) code = 37;
    else cf_ts_core_error("styleText unsupported color");
    if (!color) return __cf_ts_string_retain(text);
    size_t n = text->length, i;
    CfTsString *out = cf_ts_new_string(n + 10);
    for (i = 0; i < n; i++) out->text[i+5] = text->text[i];
    out->text[0] = out->text[n+5] = 27;
    out->text[1] = out->text[n+6] = '[';
    out->text[2] = out->text[n+7] = '3';
    out->text[3] = '0' + code - 30;
    out->text[n+8] = '9';
    out->text[4] = out->text[n+9] = 'm';
    return out;
}

/* UTF-8 conversion replaces isolated surrogates and preserves embedded NUL. */
CfTsString *__cf_ts_usv_string(CfTsAny *value) {
    CfTsString *text = __cf_ts_value_text(value);
    if (!text) return 0;
    size_t n;
    char *bytes = cf_ts_encode_utf8(text, &n);
    __cf_ts_string_release(text);
    CfTsString *out = cf_ts_decode_utf8((unsigned char *)bytes, n);
    free(bytes);
    return out;
}

#include "vala.h"

#include <stdlib.h>

enum BindingKind { B_OTHER, B_NAMESPACE, B_CLASS, B_INTERFACE, B_ENUM, B_ERROR,
                   B_METHOD, B_DELEGATE, B_CONSTANT, B_STRUCT, B_PROPERTY, B_FIELD };

typedef struct {
    uint32_t first, signature, end, parameters;
    int parent;
    CfStr name, generic_parent;
    enum BindingKind kind;
    bool usable, selected, required, iterator_bases, posix, compact;
    bool native_layout, inherited_members, generic_root;
} BindingDeclaration;

typedef struct {
    BindingDeclaration *items;
    size_t count, capacity;
    VUnit *unit;
    bool posix;
} BindingIndex;

enum { DEMAND_SOURCE = 1, DEMAND_TYPE = 2, DEMAND_IMPLEMENT = 4, DEMAND_ITERATOR = 8,
       DEMAND_MEMBER = 16, DEMAND_INHERITED_MEMBER = 32 };
typedef struct {
    CfStr name;
    uint8_t flags;
} DemandName;

typedef struct {
    DemandName *entries;
    size_t capacity, count;
} Demand;

static size_t demand_slot(DemandName *entries, size_t capacity, CfStr name) {
    size_t slot = cf_str_hash(name) & (capacity - 1);
    while (entries[slot].name.len && !cf_str_eq(entries[slot].name, name))
        slot = (slot + 1) & (capacity - 1);
    return slot;
}

static void demand_add(Demand *demand, CfStr name, uint8_t flags) {
    if (!name.len) return;
    if (demand->count * 2 >= demand->capacity) {
        size_t capacity = demand->capacity ? demand->capacity * 2 : 128;
        DemandName *entries = calloc(capacity, sizeof(*entries));
        if (!entries) cf_die(0, "Vala: cannot allocate a binding index");
        for (size_t i = 0; i < demand->capacity; i++) {
            DemandName entry = demand->entries[i];
            if (entry.name.len) entries[demand_slot(entries, capacity, entry.name)] = entry;
        }
        free(demand->entries);
        demand->entries = entries;
        demand->capacity = capacity;
    }
    DemandName *entry = &demand->entries[demand_slot(demand->entries, demand->capacity, name)];
    if (!entry->name.len) {
        entry->name = name;
        demand->count++;
    }
    entry->flags |= flags;
}

static bool demanded(const Demand *demand, CfStr name, uint8_t flags) {
    return demand->capacity && name.len &&
           (demand->entries[demand_slot(demand->entries, demand->capacity, name)].flags & flags);
}

static uint32_t close_group(const VToken *tokens, uint32_t pos, int close) {
    int open = tokens[pos++].kind;
    unsigned depth = 1;
    while (tokens[pos].kind != V_EOF) {
        int kind = tokens[pos++].kind;
        if (kind == open) depth++;
        if (kind == close && !--depth) return pos;
    }
    cf_die(tokens[pos].line, "Vala: unterminated group in binding");
}

static bool posix_stat(const BindingDeclaration *decl) {
    return decl->posix && decl->kind == B_STRUCT && cf_str_eq(decl->name, CF_STR_LIT("Stat"));
}

static bool native_list_result(const VToken *tokens, uint32_t start, uint32_t angle) {
    if (angle < start + 3 || !vala_word(tokens[angle - 3], CF_STR_LIT("GLib")) ||
        tokens[angle - 2].kind != '.') return false;
    return vala_word(tokens[angle - 1], CF_STR_LIT("List")) ||
           vala_word(tokens[angle - 1], CF_STR_LIT("SList"));
}

static void index_generic_parent(BindingDeclaration *decl, const VToken *tokens, uint32_t parameters) {
    uint32_t pos = parameters + 1;
    while (tokens[pos].kind == V_ID || tokens[pos].kind == ',') pos++;
    if (tokens[pos].kind != '>' || tokens[pos + 1].kind != ':') return;
    pos += 2;
    uint32_t first = pos;
    while (tokens[pos].kind == V_ID && tokens[pos + 1].kind == '.') pos += 2;
    if (tokens[pos].kind != V_ID) return;
    if (tokens[pos + 1].kind == '{' && vala_word(tokens[pos], CF_STR_LIT("Object")) &&
        (pos == first || (pos == first + 2 && vala_word(tokens[first], CF_STR_LIT("GLib"))))) {
        decl->generic_root = decl->usable = true;
    } else if (tokens[pos + 1].kind == '<') {
        int depth = 1;
        uint32_t end = pos + 2;
        while (depth > 0) {
            int kind = tokens[end++].kind;
            if (kind == '<') depth++;
            else if (kind == '>') depth--;
            else if (kind == V_SHR) depth -= 2;
            else if (kind == '{' || kind == ';' || kind == V_EOF) return;
        }
        if (!depth && tokens[end].kind == '{') decl->generic_parent = tokens[pos].text;
    }
}

static void index_scope(BindingIndex *index, uint32_t first, uint32_t last, int parent) {
    const VToken *tokens = index->unit->tokens;
    for (uint32_t pos = first; pos < last;) {
        if (tokens[pos].kind == ';') {
            pos++;
            continue;
        }
        BindingDeclaration decl = {.first = pos, .parent = parent, .usable = true, .posix = index->posix};
        while (tokens[pos].kind == '[') {
            decl.compact |= vala_word(tokens[pos + 1], CF_STR_LIT("Compact"));
            pos = close_group(tokens, pos, ']');
        }
        bool async = false, static_member = false;
        for (uint16_t modifier; (modifier = vala_modifier(tokens[pos])); pos++) {
            async |= (modifier & MOD_ASYNC) != 0;
            static_member |= (modifier & MOD_STATIC) != 0;
            decl.required |= (modifier & MOD_ABSTRACT) != 0;
        }
        if (vala_word(tokens[pos], CF_STR_LIT("namespace"))) decl.kind = B_NAMESPACE;
        else if (vala_word(tokens[pos], CF_STR_LIT("class"))) decl.kind = B_CLASS;
        else if (vala_word(tokens[pos], CF_STR_LIT("interface"))) decl.kind = B_INTERFACE;
        else if (vala_word(tokens[pos], CF_STR_LIT("enum"))) decl.kind = B_ENUM;
        else if (vala_word(tokens[pos], CF_STR_LIT("errordomain"))) decl.kind = B_ERROR;
        else if (vala_word(tokens[pos], CF_STR_LIT("delegate"))) decl.kind = B_DELEGATE;
        else if (vala_word(tokens[pos], CF_STR_LIT("struct"))) {
            decl.kind = B_STRUCT;
            decl.name = tokens[pos + 1].text;
            decl.usable = !index->posix && parent >= 0 &&
                cf_str_eq(index->items[parent].name, CF_STR_LIT("GLib")) &&
                (cf_str_eq(decl.name, CF_STR_LIT("Value")) ||
                 cf_str_eq(decl.name, CF_STR_LIT("WeakRef")));
            decl.native_layout = parent >= 0 && vala_native_struct_name(index->items[parent].name, decl.name);
            decl.usable |= posix_stat(&decl) || decl.native_layout;
        }
        else if (parent >= 0 && index->items[parent].kind == B_NAMESPACE &&
                 vala_word(tokens[pos], CF_STR_LIT("const")))
            decl.kind = B_CONSTANT;
        if (decl.kind >= B_NAMESPACE && decl.kind <= B_ERROR) {
            decl.name = tokens[++pos].text;
            if (tokens[pos + 1].kind == '<') {
                decl.usable = false;
                if (!index->posix && decl.kind == B_CLASS && !decl.compact)
                    index_generic_parent(&decl, tokens, pos + 1);
            }
            if (decl.kind == B_CLASS && parent >= 0 &&
                cf_str_eq(index->items[parent].name, CF_STR_LIT("GLib")) &&
                cf_str_eq(decl.name, CF_STR_LIT("Error")))
                decl.usable = false;
        }
        bool signal = vala_word(tokens[pos], CF_STR_LIT("signal"));
        decl.signature = pos;
        bool arguments = false;
        bool initializer = false;
        bool unsupported = false;
        uint32_t body = 0;
        while (pos < last && tokens[pos].kind != ';') {
            VToken token = tokens[pos];
            if (token.kind == '(') {
                if (!arguments && !initializer && pos > decl.signature && tokens[pos - 1].kind == V_ID) {
                    decl.name = tokens[pos - 1].text;
                    decl.parameters = pos;
                }
                uint32_t close = close_group(tokens, pos, ')');
                if (tokens[pos + 1].kind == V_DOTS) {
                    const BindingDeclaration *owner = parent >= 0 ? &index->items[parent] : NULL;
                    bool instance = owner && (owner->kind == B_CLASS || owner->kind == B_INTERFACE) &&
                                    !static_member && !cf_str_eq(decl.name, owner->name);
                    if (instance && pos > decl.signature + 2 && tokens[pos - 2].kind == '.' &&
                        vala_word(tokens[pos - 3], owner->name)) instance = false;
                    if (!instance) unsupported = true;
                }
                if (signal) {
                    for (uint32_t i = decl.signature + 1; i < pos; i++) {
                        if (tokens[i].kind == '[' || vala_word(tokens[i], CF_STR_LIT("unowned")))
                            unsupported = true;
                        if (tokens[i].kind == '?' && tokens[i - 1].kind == V_ID) {
                            uint16_t base = vala_builtin_type(tokens[i - 1].text, (CfStr){0});
                            if (base != UINT16_MAX && base != V_STRING) unsupported = true;
                        }
                    }
                    for (uint32_t i = pos + 1; i < close; i++) {
                        if (tokens[i].kind == '[' && !vala_array_rank(tokens + i)) {
                            uint32_t end = close_group(tokens, i, ']');
                            for (uint32_t attribute = i + 2; attribute + 1 < end; attribute++) {
                                if (tokens[attribute + 1].kind != '=') continue;
                                if (!vala_word(tokens[attribute], CF_STR_LIT("array_length_cname")) &&
                                    !vala_word(tokens[attribute], CF_STR_LIT("array_length_pos"))) unsupported = true;
                            }
                            i = end - 1;
                            continue;
                        }
                        if (vala_word(tokens[i], CF_STR_LIT("ref")) || vala_word(tokens[i], CF_STR_LIT("out")))
                            unsupported = true;
                    }
                }
                for (uint32_t i = pos + 1; i < close; i++) {
                    if (tokens[i].kind == '<' &&
                        (index->posix || !vala_word(tokens[i - 1], CF_STR_LIT("Func"))))
                        unsupported = true;
                    if (async && vala_word(tokens[i], CF_STR_LIT("ref"))) unsupported = true;
                    if (async && vala_word(tokens[i], CF_STR_LIT("out"))) {
                        for (uint32_t j = i + 1; j < close && tokens[j].kind != ','; j++)
                            if (vala_array_rank(tokens + j)) unsupported = true;
                    }
                    if (i + 2 < close && vala_word(tokens[i], CF_STR_LIT("array_length_type")) &&
                        tokens[i + 1].kind == '=') {
                        uint8_t length = vala_native_array_length_base(tokens[i + 2].text);
                        uint32_t attribute = i;
                        while (attribute > pos && tokens[attribute].kind != '[') attribute--;
                        uint32_t after = attribute > pos ? close_group(tokens, attribute, ']') : i + 3;
                        while (after < close && tokens[after].kind == '[') after = close_group(tokens, after, ']');
                        bool reference = vala_word(tokens[after], CF_STR_LIT("ref")) ||
                                         vala_word(tokens[after], CF_STR_LIT("out"));
                        if (length == TY_VOID || (length != TY_I32 && reference)) unsupported = true;
                    }
                }
                arguments = true;
                pos = close;
            } else if (token.kind == '{') {
                body = pos;
                pos = close_group(tokens, pos, '}');
                if (!initializer) break;
            } else if (token.kind == '[') {
                if (async && vala_array_rank(tokens + pos)) unsupported = true;
                pos = close_group(tokens, pos, ']');
            } else {
                if (token.kind == '=') initializer = true;
                if (token.kind == '<' && (arguments || initializer || index->posix ||
                    !native_list_result(tokens, decl.signature, pos))) unsupported = true;
                pos++;
            }
        }
        if (decl.kind == B_CONSTANT) {
            uint16_t base = vala_builtin_type(tokens[decl.signature + 1].text, CF_STR_LIT("Posix"));
            decl.name = tokens[decl.signature + 2].text;
            decl.usable &= tokens[decl.signature + 2].kind == V_ID;
            if (index->posix) {
                int64_t value;
                decl.usable &= base >= TY_BOOL && base <= TY_U64 && !vala_posix_constant(decl.name, &value);
            } else {
                bool header = false, symbol = false;
                for (uint32_t i = decl.first; i + 2 < decl.signature; i++) {
                    if (tokens[i + 1].kind != '=' || tokens[i + 2].kind != V_TEXT) continue;
                    header |= vala_word(tokens[i], CF_STR_LIT("cheader_filename"));
                    symbol |= vala_word(tokens[i], CF_STR_LIT("cname"));
                }
                bool integer = base >= TY_BOOL && base <= TY_U64;
                decl.usable &= (base == V_STRING || (integer && header && symbol)) &&
                               tokens[decl.signature + 3].kind == ';';
            }
        }
        if (pos == decl.first) cf_die(tokens[pos].line, "Vala: expected a binding declaration");
        if (tokens[pos].kind == ';') pos++;
        if (decl.kind == B_OTHER && arguments && !initializer) decl.kind = B_METHOD;
        if (decl.kind == B_OTHER && !arguments && !initializer && !body && parent >= 0 &&
            (posix_stat(&index->items[parent]) || index->items[parent].native_layout)) {
            uint32_t type_end = decl.signature;
            while (type_end + 2 < pos && tokens[type_end + 1].kind == '.') type_end += 2;
            if (pos == type_end + 3 && tokens[type_end + 1].kind == V_ID) {
                decl.kind = B_FIELD;
                decl.name = tokens[type_end + 1].text;
                CfStr type_name = tokens[type_end].text;
                uint16_t type = vala_builtin_type(type_name, (CfStr){0});
                decl.usable &= (type >= TY_I8 && type <= TY_U64) || type == TY_F32 || type == TY_F64 ||
                    (type_end > decl.signature && vala_native_struct_name(tokens[type_end - 2].text, type_name));
            }
        }
        if (decl.kind == B_OTHER && body && !arguments && !initializer && parent >= 0 &&
            index->items[parent].parent >= 0 &&
            (index->items[parent].kind == B_CLASS || index->items[parent].kind == B_INTERFACE) &&
            tokens[body - 1].kind == V_ID) {
            decl.kind = B_PROPERTY;
            decl.name = tokens[body - 1].text;
            for (uint32_t i = decl.signature; i < body; i++)
                if (tokens[i].kind == '[' || tokens[i].kind == '<') unsupported = true;
            for (uint32_t i = body + 1; i < pos - 1; i++) {
                if (tokens[i].kind == '[') {
                    i = close_group(tokens, i, ']') - 1;
                    continue;
                }
                if (tokens[i].kind == '{' || vala_word(tokens[i], CF_STR_LIT("default"))) unsupported = true;
            }
        }
        if (decl.kind == B_PROPERTY) decl.usable &= !unsupported && !index->posix;
        if (decl.kind == B_METHOD || decl.kind == B_DELEGATE) decl.usable &= !unsupported && !body;
        if (decl.kind == B_METHOD && parent >= 0 && index->items[parent].kind == B_STRUCT &&
            cf_str_eq(index->items[parent].name, CF_STR_LIT("Value"))) {
            /* Project accessor methods; initialization and storage use the GValue ABI. */
            decl.usable &= decl.name.len > 4 &&
                (!memcmp(decl.name.ptr, "get_", 4) || !memcmp(decl.name.ptr, "set_", 4) ||
                 !memcmp(decl.name.ptr, "dup_", 4));
        }
        if (decl.kind == B_METHOD && parent >= 0 && index->items[parent].kind == B_STRUCT &&
            cf_str_eq(index->items[parent].name, CF_STR_LIT("WeakRef")) &&
            cf_str_eq(decl.name, CF_STR_LIT("WeakRef"))) decl.usable = false;
        if (decl.kind == B_METHOD && parent >= 0 && index->items[parent].kind == B_NAMESPACE) {
            CfStr owner = index->items[parent].name;
            bool glib = cf_str_eq(owner, CF_STR_LIT("GLib"));
            bool posix = cf_str_eq(owner, CF_STR_LIT("Posix"));
            if ((glib && cf_str_eq(decl.name, CF_STR_LIT("assert_not_reached"))) ||
                ((glib || posix) && cf_str_eq(decl.name, CF_STR_LIT("assert"))))
                decl.usable = false;
            if (index->posix && posix) {
                char path[CF_IDENT_SIZE];
                int length = snprintf(path, sizeof(path), "Posix.%.*s", CF_STR_FMT(decl.name));
                if (length >= 0 && length < (int)sizeof(path) && vala_binding(cf_str(path, length), false))
                    decl.usable = false;
                /* The caller can supply realpath's result buffer. Its
                 * ownership depends on that argument, which the VAPI omits. */
                if (cf_str_eq(decl.name, CF_STR_LIT("realpath"))) decl.usable = false;
            }
        }
        /* The POSIX VAPI also describes primitive types and global print,
         * which the frontend already provides. */
        if (index->posix && parent < 0 && decl.kind != B_NAMESPACE) decl.usable = false;
        if (index->posix && decl.kind == B_CLASS && !decl.compact) decl.usable = false;
        if (async) decl.required = false;
        decl.end = pos;
        if (body && decl.kind >= B_NAMESPACE && decl.kind <= B_INTERFACE) decl.signature = body;
        int id = (int)index->count;
        index->items = vala_grow(index->items, &index->capacity, sizeof(*index->items), index->count + 1);
        index->items[index->count++] = decl;
        if (body && ((decl.kind >= B_NAMESPACE && decl.kind <= B_INTERFACE) ||
                     (decl.kind == B_STRUCT && decl.usable &&
                      (posix_stat(&decl) || decl.native_layout || cf_str_eq(decl.name, CF_STR_LIT("WeakRef")) ||
                       cf_str_eq(decl.name, CF_STR_LIT("Value"))))))
            index_scope(index, body + 1, close_group(tokens, body, '}') - 1, id);
    }
}

static void demand_types(Demand *demand, const VToken *tokens, uint32_t first, uint32_t end) {
    for (uint32_t i = first; i < end; i++)
        if (tokens[i].kind == V_ID) demand_add(demand, tokens[i].text, DEMAND_TYPE);
}

static bool supported_signature(const BindingDeclaration *decl, const VToken *tokens,
                                const Demand *references, const Demand *structures, const Demand *native_layouts) {
    for (uint32_t i = decl->signature; i < decl->end; i++) {
        if (tokens[i].kind == V_ID && demanded(structures, tokens[i].text, DEMAND_TYPE) &&
            !demanded(references, tokens[i].text, DEMAND_TYPE)) {
            bool nullable = tokens[i + 1].kind == '?';
            bool borrowed_result = decl->kind == B_METHOD && decl->parameters && i < decl->parameters &&
                nullable && i >= decl->signature + 3 && vala_word(tokens[i - 3], CF_STR_LIT("unowned"));
            bool gvalue = (i > decl->parameters || borrowed_result) && i >= decl->signature + 2 &&
                vala_word(tokens[i], CF_STR_LIT("Value")) && tokens[i - 1].kind == '.' &&
                vala_word(tokens[i - 2], CF_STR_LIT("GLib")) &&
                !vala_array_rank(tokens + i + 1 + nullable);
            bool stat = decl->posix && i > decl->parameters && vala_word(tokens[i], CF_STR_LIT("Stat"));
            bool native_record = decl->kind != B_DELEGATE && (i > decl->parameters || borrowed_result) &&
                !vala_array_rank(tokens + i + 1 + nullable) &&
                demanded(native_layouts, tokens[i].text, DEMAND_TYPE);
            if (!gvalue && !stat && !native_record) return false;
        }
        if (decl->kind == B_PROPERTY || !vala_word(tokens[i], CF_STR_LIT("owned"))) continue;
        uint32_t type = i + 1;
        while (type + 2 < decl->end && tokens[type + 1].kind == '.') type += 2;
        uint32_t suffix = type + 1;
        while (suffix < decl->end && (tokens[suffix].kind == '*' || tokens[suffix].kind == '?')) suffix++;
        bool array = suffix < decl->end && vala_array_rank(tokens + suffix);
        bool generic_func = suffix < decl->end && tokens[suffix].kind == '<' && vala_word(tokens[type], CF_STR_LIT("Func"));
        if (!array && !generic_func && !demanded(references, tokens[type].text, DEMAND_TYPE)) return false;
        i = type;
    }
    return true;
}

static bool supported_posix_type(const VToken *tokens, const Demand *handles) {
    while (vala_word(*tokens, CF_STR_LIT("unowned")) || vala_word(*tokens, CF_STR_LIT("owned")) ||
           vala_word(*tokens, CF_STR_LIT("ref")) || vala_word(*tokens, CF_STR_LIT("out")))
        tokens++;
    if (vala_word(*tokens, CF_STR_LIT("Posix")) && tokens[1].kind == '.') tokens += 2;
    return tokens->kind == V_ID &&
           (vala_builtin_type(tokens->text, CF_STR_LIT("Posix")) != UINT16_MAX ||
            demanded(handles, tokens->text, DEMAND_TYPE));
}

static bool supported_posix_method(const BindingDeclaration *decl, const VToken *tokens, const Demand *handles) {
    if (!decl->parameters) return false;
    uint32_t type = decl->signature;
    if (decl->kind == B_DELEGATE) type++;
    if (!supported_posix_type(tokens + type, handles)) return false;
    for (uint32_t pos = decl->parameters + 1; tokens[pos].kind != ')';) {
        while (tokens[pos].kind == '[') pos = close_group(tokens, pos, ']');
        if (tokens[pos].kind == V_DOTS) return true;
        if (!supported_posix_type(tokens + pos, handles)) return false;
        while (tokens[pos].kind != ',' && tokens[pos].kind != ')') {
            int kind = tokens[pos].kind;
            if (kind == '(' || kind == '[' || kind == '{')
                pos = close_group(tokens, pos, kind == '(' ? ')' : kind == '[' ? ']' : '}');
            else
                pos++;
        }
        if (tokens[pos].kind == ',') pos++;
    }
    return true;
}

static bool iterator_method(CfStr name) {
    return cf_str_eq(name, CF_STR_LIT("next")) || cf_str_eq(name, CF_STR_LIT("get")) ||
           cf_str_eq(name, CF_STR_LIT("next_value"));
}

static void demand_bases(Demand *demand, const VToken *tokens, const BindingDeclaration *decl, uint8_t flags) {
    uint32_t pos = decl->first;
    while (tokens[pos].kind == '[') pos = close_group(tokens, pos, ']');
    while (pos < decl->signature && tokens[pos].kind != ':') pos++;
    for (pos++; pos < decl->signature; pos++)
        if (tokens[pos].kind == V_ID) demand_add(demand, tokens[pos].text, flags);
}

static void resolve_generic_bindings(BindingIndex *index) {
    Demand supported = {0};
    for (size_t i = 0; i < index->count; i++) {
        const BindingDeclaration *decl = &index->items[i];
        if (decl->generic_root) demand_add(&supported, decl->name, DEMAND_TYPE);
    }
    bool changed;
    do {
        changed = false;
        for (size_t i = 0; i < index->count; i++) {
            BindingDeclaration *decl = &index->items[i];
            if (decl->usable || !demanded(&supported, decl->generic_parent, DEMAND_TYPE)) continue;
            decl->usable = changed = true;
            demand_add(&supported, decl->name, DEMAND_TYPE);
        }
    } while (changed);
    free(supported.entries);
}

void vala_project_bindings(VUnit *unit, uint32_t source_end) {
    unit->binding_skip = vala_grow(unit->binding_skip, &unit->binding_skip_capacity,
                                   sizeof(*unit->binding_skip), unit->token_count);
    memset(unit->binding_skip, 0, unit->token_count * sizeof(*unit->binding_skip));
    BindingIndex index = {.unit = unit};
    for (size_t i = 0; i < unit->source_count; i++) {
        const VBindingSource *source = &unit->sources[i];
        if (!source->project) continue;
        index.posix = source->posix;
        uint32_t end = source->first;
        while (unit->tokens[end].kind != V_EOF) end++;
        index_scope(&index, source->first, end, -1);
    }
    if (!index.count) return;
    resolve_generic_bindings(&index);
    Demand demand = {0};
    Demand references = {0}, posix_handles = {0}, structures = {0}, native_layouts = {0};
    for (size_t i = 0; i < index.count; i++) {
        const BindingDeclaration *decl = &index.items[i];
        if (decl->native_layout) demand_add(&native_layouts, decl->name, DEMAND_TYPE);
        if (decl->kind == B_DELEGATE || decl->kind == B_CLASS || decl->kind == B_INTERFACE)
            demand_add(&references, decl->name, DEMAND_TYPE);
        else if (decl->kind == B_STRUCT &&
                 vala_builtin_type(decl->name, decl->posix ? CF_STR_LIT("Posix") : CF_STR_LIT("GLib")) == UINT16_MAX)
            demand_add(&structures, decl->name, DEMAND_TYPE);
    }
    for (size_t i = 0; i < index.count; i++) {
        const BindingDeclaration *decl = &index.items[i];
        if (decl->posix && decl->usable && (decl->kind == B_CLASS || posix_stat(decl)))
            demand_add(&posix_handles, decl->name, DEMAND_TYPE);
    }
    for (size_t i = 0; i < index.count; i++) {
        BindingDeclaration *decl = &index.items[i];
        if (!decl->usable || (decl->kind != B_METHOD && decl->kind != B_DELEGATE && decl->kind != B_PROPERTY)) continue;
        if (decl->posix) decl->usable = supported_posix_method(decl, unit->tokens, &posix_handles);
        if (decl->usable)
            decl->usable = supported_signature(decl, unit->tokens, &references, &structures, &native_layouts);
    }
    /* A declaration cannot use a delegate whose own ABI was filtered out. */
    Demand usable_delegates = {0}, unsupported_delegates = {0};
    for (size_t i = 0; i < index.count; i++) {
        const BindingDeclaration *decl = &index.items[i];
        if (decl->kind == B_DELEGATE)
            demand_add(decl->usable ? &usable_delegates : &unsupported_delegates, decl->name, DEMAND_TYPE);
    }
    for (size_t i = 0; i < index.count; i++) {
        BindingDeclaration *decl = &index.items[i];
        if (!decl->usable || (decl->kind != B_METHOD && decl->kind != B_PROPERTY)) continue;
        for (uint32_t j = decl->signature; j < decl->end; j++) {
            const VToken *token = unit->tokens + j;
            if (token->kind == V_ID && demanded(&unsupported_delegates, token->text, DEMAND_TYPE) &&
                !demanded(&usable_delegates, token->text, DEMAND_TYPE)) {
                decl->usable = false;
                break;
            }
        }
    }
    free(usable_delegates.entries);
    free(unsupported_delegates.entries);
    free(posix_handles.entries);
    free(references.entries);
    free(structures.entries);
    free(native_layouts.entries);
    demand_add(&demand, CF_STR_LIT("Object"), DEMAND_TYPE);
    demand_add(&demand, CF_STR_LIT("GLib"), DEMAND_TYPE);
    if (vala_posix_profile()) demand_add(&demand, CF_STR_LIT("Posix"), DEMAND_TYPE);
    Demand qualified_posix = {0};
    bool using_posix = vala_posix_profile();
    bool foreach = false;
    for (uint32_t i = 0; i < source_end; i++) {
        const VToken *token = unit->tokens + i;
        if (token->kind == V_ID) {
            bool member = i && (token[-1].kind == '.' || token[-1].kind == V_NULL_MEMBER);
            demand_add(&demand, token->text, DEMAND_SOURCE | DEMAND_TYPE |
                       (member ? DEMAND_MEMBER : 0));
        }
        if (i + 2 < source_end && vala_word(*token, CF_STR_LIT("Posix")) &&
            token[1].kind == '.' && token[2].kind == V_ID)
            demand_add(&qualified_posix, token[2].text, DEMAND_SOURCE | DEMAND_TYPE);
        if (i + 1 < source_end && vala_word(*token, CF_STR_LIT("using")) &&
            vala_word(token[1], CF_STR_LIT("Posix"))) using_posix = true;
        if (token->kind == V_REGEX) demand_add(&demand, CF_STR_LIT("Regex"), DEMAND_TYPE);
        foreach |= vala_word(*token, CF_STR_LIT("foreach"));
        if (!vala_word(*token, CF_STR_LIT("class")) || i + 2 >= source_end ||
            token[1].kind != V_ID || token[2].kind != ':') continue;
        for (uint32_t base = i + 3; base < source_end; base++) {
            int kind = unit->tokens[base].kind;
            if (kind == V_ID)
                demand_add(&demand, unit->tokens[base].text, DEMAND_IMPLEMENT | DEMAND_INHERITED_MEMBER);
            else if (kind != '.' && kind != ',') break;
        }
    }

    if (demanded(&demand, CF_STR_LIT("flags"), DEMAND_MEMBER))
        demand_add(&demand, CF_STR_LIT("ParamFlags"), DEMAND_TYPE);

    bool progress;
    do {
        progress = false;
        for (size_t i = 0; i < index.count; i++) {
            BindingDeclaration *decl = &index.items[i];
            if (decl->selected && (decl->kind == B_CLASS || decl->kind == B_INTERFACE)) {
                if (!decl->iterator_bases && demanded(&demand, decl->name, DEMAND_ITERATOR)) {
                    demand_bases(&demand, unit->tokens, decl, DEMAND_ITERATOR);
                    decl->iterator_bases = true;
                    progress = true;
                }
                if (!decl->inherited_members && demanded(&demand, decl->name, DEMAND_INHERITED_MEMBER)) {
                    demand_bases(&demand, unit->tokens, decl, DEMAND_INHERITED_MEMBER);
                    decl->inherited_members = true;
                    progress = true;
                }
            }
            if (decl->selected || !decl->usable) continue;
            if (decl->parent >= 0 && !index.items[decl->parent].selected) continue;
            if (decl->kind == B_NAMESPACE) {
                if (demanded(&demand, decl->name, DEMAND_TYPE)) {
                    decl->selected = true;
                    progress = true;
                }
                continue;
            }
            if (decl->kind == B_OTHER) continue;
            unsigned flags = decl->kind == B_METHOD ? DEMAND_SOURCE :
                             (decl->kind == B_PROPERTY || decl->kind == B_FIELD) ? DEMAND_MEMBER : DEMAND_TYPE;
            bool required = decl->required && decl->kind == B_METHOD && decl->parent >= 0 &&
                index.items[decl->parent].kind == B_INTERFACE &&
                demanded(&demand, index.items[decl->parent].name, DEMAND_IMPLEMENT);
            const BindingDeclaration *owner = decl->parent >= 0 ? &index.items[decl->parent] : NULL;
            if (owner && (decl->kind == B_PROPERTY || decl->kind == B_FIELD) &&
                demanded(&demand, owner->name, DEMAND_INHERITED_MEMBER))
                flags |= DEMAND_SOURCE;
            bool member = decl->kind == B_METHOD && owner && (owner->kind == B_CLASS || owner->kind == B_INTERFACE);
            bool factory = foreach && member && cf_str_eq(decl->name, CF_STR_LIT("iterator"));
            bool step = member && iterator_method(decl->name) && demanded(&demand, owner->name, DEMAND_ITERATOR);
            /* Names from another namespace, including instance method names,
             * cannot refer to POSIX declarations without an import or qualifier. */
            const Demand *names = decl->posix && owner && owner->kind == B_NAMESPACE && !using_posix ?
                                  &qualified_posix : &demand;
            if (!required && !factory && !step && !demanded(names, decl->name, flags)) continue;
            decl->selected = true;
            progress = true;
            if (factory && decl->parameters > decl->signature + 1) {
                const VToken *result = &unit->tokens[decl->parameters - 2];
                if (result->kind == '?') result--;
                if (result->kind == V_ID) demand_add(&demand, result->text, DEMAND_ITERATOR);
            }
            if (decl->kind != B_ENUM && decl->kind != B_ERROR)
                demand_types(&demand, unit->tokens, decl->first,
                    decl->kind == B_CLASS || decl->kind == B_INTERFACE ? decl->signature : decl->end);
        }
    } while (progress);
    for (size_t i = 0; i < index.count; i++) {
        const BindingDeclaration *decl = &index.items[i];
        if (!decl->selected) unit->binding_skip[decl->first] = decl->end;
    }
    free(qualified_posix.entries);
    free(demand.entries);
    free(index.items);
}

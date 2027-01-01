/* Materialize each accessor as an ordinary typed IMP. Runtime offsets keep
 * synthesized storage independent of the superclass's instance layout. */
static unsigned oc_property(ObjClass *cls, unsigned i) {
    bool readonly = false, assign = false;
    char ownership = 0;
    if (oc_kind(i) == TOK_LPAREN) {
        unsigned end = oc_close(i, TOK_LPAREN, TOK_RPAREN);
        while (++i < end) {
            if (oc_is(i, "readonly")) readonly = true;
            else if (oc_is(i, "copy")) ownership = 'c';
            else if (oc_is(i, "strong") || oc_is(i, "retain")) ownership = 'r';
            else if (oc_is(i, "weak")) ownership = 'w';
            else if (oc_is(i,"assign") || oc_is(i,"unsafe_unretained")) assign = true;
            else if (!oc_is(i, "nonatomic") &&
                     !oc_is(i, "readwrite") && oc_kind(i) != TOK_COMMA)
                cf_die(oc_line, "unsupported Objective-C property attribute");
        }
        i++;
    }
    unsigned a = i;
    while (i < oc_end && oc_kind(i) != TOK_SEMI) i++;
    if (i == oc_end || i <= a + 1) cf_die(oc_line, "expected property declaration");
    char name[63], backing[64], setter[72];
    oc_name(i-1, name, sizeof(name));
    snprintf(backing, sizeof(backing), "_%s", name);
    snprintf(setter, sizeof(setter), "set%c%s", toupper((unsigned char)name[0]), name+1);
    unsigned k = 0;
    while (k < cls->nfield && strcmp(cls->fields[k].name,backing)) k++;
    if (k == cls->nfield) oc_field(cls, a, i-1, backing);
    else if (*cls->fields[k].property || cls->fields[k].encoding != oc_encoding(a,i-1))
        cf_die(oc_line, "duplicate or incompatible property '%s'", name);
    if (ownership && cls->fields[k].encoding != '@') cf_die(oc_line, "expected object property");
    if (assign && ownership) cf_die(oc_line,"conflicting property ownership");
    if (!assign && !ownership && oc_arc_object(a,i-1)) ownership = 'r';
    cls->fields[k].ownership = ownership;
    strcpy(cls->fields[k].property, name);
    cls->fields[k].readonly = readonly;
    oc_emit("- ("); oc_copy(a, i-1); oc_emit(")%s;", name);
    if (!readonly) {
        oc_emit("- (void)%s:(", setter); oc_copy(a, i-1); oc_emit(")value;");
    }
    return i + 1;
}

static unsigned oc_property_directive(ObjClass *cls, unsigned i) {
    bool dynamic = oc_at(i, "dynamic");
    i += 2;
    do {
        unsigned k = 0;
        while (k < cls->nfield && !oc_is(i,cls->fields[k].property)) k++;
        if (k == cls->nfield) cf_die(oc_line, "unknown Objective-C property");
        unsigned field = i++;
        if (!dynamic && oc_kind(i) == TOK_ASSIGN) { field = i+1; i += 2; }
        if (dynamic) {
            cls->fields[k].dynamic = true;
            cls->fields[k].ownership = 0;
        } else {
            unsigned existing = 0;
            while (existing < cls->nfield && !oc_is(field, cls->fields[existing].name)) existing++;
            if (existing < cls->nfield && existing != k) {
                if (*cls->fields[existing].property ||
                    cls->fields[existing].encoding != cls->fields[k].encoding)
                    cf_die(oc_line,"incompatible backing ivar");
                cls->fields[existing] = cls->fields[k];
                cls->fields[k] = cls->fields[--cls->nfield];
                k = existing;
            }
            oc_name(field,cls->fields[k].name,sizeof(cls->fields[k].name));
        }
        if (oc_kind(i) != TOK_COMMA) break;
        i++;
    } while (true);
    if (oc_kind(i) != TOK_SEMI) cf_die(oc_line,"expected ';' after property directive");
    return i+1;
}

static bool oc_has_method(unsigned first, const char *sel) {
    for (unsigned j = first; j < oc_nmethod; j++)
        if (!oc_methods[j].meta && !strcmp(oc_methods[j].selector, sel)) return true;
    return false;
}

static void oc_accessor(ObjClass *cls, unsigned first, unsigned k, bool setter) {
    const char *name = cls->fields[k].property;
    char sel[72];
    if (setter) snprintf(sel, sizeof(sel), "set%c%s:", toupper((unsigned char)*name), name+1);
    else strcpy(sel, name);
    if (oc_has_method(first, sel)) return;
    if (oc_nmethod == 512) cf_die(oc_line, "too many Objective-C accessors");
    unsigned index = oc_nmethod++;
    ObjImp *m = &oc_methods[index];
    *m = (ObjImp){0};
    strcpy(m->selector, sel);
    snprintf(m->encoding, sizeof(m->encoding), setter ? "v@:%c" : "%c@:", cls->fields[k].encoding);
    char own = cls->fields[k].ownership;
    oc_emit("static");
    if (setter) oc_emit("void");
    else oc_copy(cls->fields[k].type, cls->fields[k].end);
    oc_emit("__cf_imp_%u(id self, SEL _cmd", index);
    if (setter) {
        oc_emit(",");
        oc_copy(cls->fields[k].type, cls->fields[k].end);
        oc_emit("value) {");
        if (own == 'r' || own == 'c') {
            oc_emit("id next = [value %s]; id old =", own == 'r' ? "retain" : "copy");
            oc_access(cls, k); oc_emit(";");
            oc_access(cls, k); oc_emit("= next; [old release];");
        } else if (own == 'w') {
            oc_emit("objc_storeWeak(&"); oc_access(cls,k); oc_emit(",value);");
        } else {
            oc_access(cls, k); oc_emit("= value;");
        }
    } else {
        oc_emit(") { return");
        if (own == 'w') oc_emit("objc_loadWeak(&");
        oc_access(cls,k);
        if (own == 'w') oc_emit(")");
        oc_emit(";");
    }
    oc_emit("}");
}

static void oc_synthesize(ObjClass *cls, unsigned first) {
    bool cleanup = false;
    for (unsigned k = 0; k < cls->nfield; k++) {
        cleanup |= cls->fields[k].ownership != 0;
        if (!*cls->fields[k].property || cls->fields[k].dynamic) continue;
        oc_accessor(cls, first, k, false);
        if (!cls->fields[k].readonly) oc_accessor(cls, first, k, true);
    }
    bool arc = find_macro(CF_STR_LIT("__CF_OBJC_ARC__")) >= 0;
    if (!cleanup || (arc && oc_has_method(first,"dealloc"))) return;
    if (oc_nmethod == 512) cf_die(oc_line, "too many Objective-C methods");
    unsigned index = oc_nmethod++;
    /* AUDIT[RED] OBJC-09 (source): MRC .cxx_destruct never runs on runtime class; ARC skips early return */
    oc_methods[index] = (ObjImp){.selector = ".cxx_destruct", .encoding = "v@:"};
    oc_emit("static void __cf_imp_%u(id self, SEL _cmd) {", index);
    if (arc) {
        strcpy(oc_methods[index].selector,"dealloc");
        oc_dealloc(cls);
        oc_emit("}");
        return;
    }
    for (unsigned k = 0; k < cls->nfield; k++) {
        char own = cls->fields[k].ownership;
        if (!own) continue;
        oc_emit(own == 'w' ? "objc_destroyWeak(&" : "[");
        oc_access(cls, k);
        oc_emit(own == 'w' ? ");" : "release];");
    }
    oc_emit("}");
}

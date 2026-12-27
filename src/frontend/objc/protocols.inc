static char oc_protocols[128][64];
static unsigned oc_nproto;

static unsigned oc_adoption(ObjClass *c, unsigned i) {
    if (oc_kind(i) != TOK_LT) return i;
    do {
        if (c->nproto == 16) cf_die(oc_line, "too many adopted protocols");
        oc_name(++i, c->protocols[c->nproto++], 64);
        i++;
    } while (oc_kind(i) == TOK_COMMA);
    if (oc_kind(i) != TOK_GT) cf_die(oc_line, "expected '>' after protocols");
    return i + 1;
}

static unsigned oc_protocol(unsigned i) {
    if (oc_nproto == 128) cf_die(oc_line, "too many Objective-C protocols");
    char *name = oc_protocols[oc_nproto];
    oc_name(i++, name, 64);
    if (oc_kind(i) == TOK_SEMI) return i + 1;
    oc_nproto++;
    ObjClass proto = {0};
    i = oc_adoption(&proto, i);
    /* Feed signatures through the same declaration parser as class methods. */
    oc_emit("@interface __cf_protocol_%s", name);
    unsigned start = i;
    for (; i < oc_end && !oc_at(i, "end"); i++) {
        if (oc_at(i, "optional") || oc_at(i, "required")) { i++; continue; }
        oc_copy(i, i+1);
    }
    if (i == oc_end) cf_die(oc_line, "unterminated Objective-C protocol");
    oc_emit("@end static void __cf_protocol_init_%s(void) {"
            "id p = objc_allocateProtocol(\"%s\"); if (!p) return;", name, name);
    for (unsigned j = 0; j < proto.nproto; j++)
        oc_emit("{ id parent = objc_getProtocol(\"%s\"); if (!parent) __cf_registration_error(\"missing inherited protocol\"); protocol_addProtocol(p,parent); }",
                proto.protocols[j]);
    bool required = true;
    for (unsigned j = start; j < i;) {
        if (oc_at(j, "optional") || oc_at(j, "required")) {
            required = oc_at(j, "required");
            j += 2;
            continue;
        }
        bool instance = oc_kind(j) == TOK_MINUS;
        if (!instance && oc_kind(j) != TOK_PLUS) cf_die(oc_line, "expected protocol method");
        unsigned e = oc_close(++j, TOK_LPAREN, TOK_RPAREN);
        char encoding[128] = {oc_encoding(j+1,e), '@', ':', 0}, sel[128] = "";
        unsigned n = 3;
        j = e + 1;
        while (oc_kind(j) == TOK_IDENT) {
            unsigned used = strlen(sel);
            oc_name(j++, sel+used, sizeof(sel)-used);
            if (oc_kind(j) != TOK_COLON) break;
            if (strlen(sel)+1 >= sizeof(sel) || n+1 >= sizeof(encoding))
                cf_die(oc_line, "protocol signature too long");
            strcat(sel, ":");
            e = oc_close(++j, TOK_LPAREN, TOK_RPAREN);
            encoding[n++] = oc_encoding(j+1, e);
            j = e + 2;
        }
        if (oc_kind(j++) != TOK_SEMI) cf_die(oc_line, "expected ';' after protocol method");
        oc_emit("protocol_addMethodDescription(p,sel_registerName(\"%s\"),\"%s\",%d,%d);",
                sel, encoding, required, instance);
    }
    oc_emit("objc_registerProtocol(p); }");
    return i + 2;
}

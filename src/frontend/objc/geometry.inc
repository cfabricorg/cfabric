/* Foundation's invocation bridge handles the different aggregate register
 * conventions of x86-64 and arm64. Keep ordinary scalar sends on msgSend. */
static bool objc_geometry(const CfObjcMethod *m) {
    return strchr("PRSG", m->result) || strpbrk(m->arguments, "PRSG");
}

static CType objc_value_type(char code) {
    const char *name = code == 'P' ? "NSPoint" : code == 'S' ? "NSSize" :
                       code == 'R' ? "NSRect" : code == 'G' ? "NSRange" : NULL;
    return name ? cf_objc_named_type(name) : cf_objc_type(code);
}

static ExprVal objc_simple_send(ExprVal receiver, const char *sel, char result, const char *types,
                                ExprVal first, ExprVal second) {
    ExprVal args[] = {receiver, objc_lookup("sel_registerName", sel), first, second};
    CfObjcMethod method = {sel, NULL, result, types, false};
    return objc_call(cf_objc_dispatch(&method), args);
}

static ExprVal objc_invoke(const CfObjcMethod *method, ExprVal *args) {
    ExprVal none = {0};
    CType result = objc_value_type(method->result);
    uint16_t addr = WIRE_NONE;
    if (method->result != 'v') {
        addr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                         reserve_local_storage(result, 0));
        if (ty_is_struct(result)) {
            for (unsigned i = 0; i < cf_type_size(result); i += 8)
                emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), addr, WIRE_NONE, emit_const_int(0), i);
        } else emit_mem_store((LVal){LV_MEM, 0, addr, WIRE_NONE, 0, 0, result}, emit_const_int(0));
    }
    uint32_t done = alloc_label();
    emit_node(OP_BRZ, 0, 0, args[0].wire, WIRE_NONE, WIRE_NONE, done);
    ExprVal sig = objc_simple_send(args[0], "methodSignatureForSelector:", '@', "@", args[1], none);
    if (method->result != 'v') {
        ExprVal bytes = objc_simple_send(sig, "methodReturnLength", 'Q', "", none, none);
        uint16_t fits = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, bytes.wire,
                                  emit_const_int(cf_type_size(result)), WIRE_NONE, 0);
        emit_node(OP_BRZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, done);
    }
    ExprVal target = objc_lookup("objc_getClass", "NSInvocation");
    ExprVal inv = objc_simple_send(target, "invocationWithMethodSignature:", '@', "@", sig, none);
    objc_simple_send(inv, "setSelector:", 'v', "@", args[1], none);
    for (unsigned i = 0; method->arguments[i]; i++) {
        CType t = objc_value_type(method->arguments[i]);
        ExprVal value = args[i+2];
        uint16_t address = value.wire;
        if (ty_is_struct(t)) {
            if (!ty_is_struct(value.type) || cf_type_size(t) != cf_type_size(value.type))
                cf_die(cur_line(), "incompatible Objective-C structure argument");
        } else {
            address = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                reserve_local_storage(t, 0));
            LVal slot = {LV_MEM, 0, address, WIRE_NONE, 0, 0, t};
            emit_mem_store(slot, coerce_wire(value.wire, value.type, t));
        }
        ExprVal ptr = {address, cf_objc_type('@')}, index = {emit_const_int(i+2), cf_objc_type('Q')};
        objc_simple_send(inv, "setArgument:atIndex:", 'v', "@Q", ptr, index);
    }
    objc_simple_send(inv, "invokeWithTarget:", 'v', "@", args[0], none);
    if (method->result == 'v') { emit_label(done); return none; }
    ExprVal ptr = {addr, cf_objc_type('@')};
    objc_simple_send(inv, "getReturnValue:", 'v', "@", ptr, none);
    emit_label(done);
    return lval_to_rval((LVal){LV_MEM, 0, addr, WIRE_NONE, 0, 0, result});
}

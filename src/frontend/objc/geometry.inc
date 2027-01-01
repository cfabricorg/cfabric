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

/* AUDIT[RED] OBJC-11 (source): struct sends use NSInvocation bridge; [super initWithFrame:] fails */
static ExprVal objc_invoke(const CfObjcMethod *method, ExprVal *args) {
    /* Darwin arm64 passes small homogeneous aggregates in successive FP
     * registers. Initializers must be called directly on the allocated
     * receiver, before other instance messages can safely be sent. */
    if (g_cf.target_arch == ARCH_ARM64 && !strchr("PRSG",method->result)) {
        ExprVal flat[MAX_CALL_ARGS] = {args[0],args[1]};
        char signature[MAX_CALL_ARGS+1] = "@@";
        unsigned n = 2;
        for (unsigned i = 0; method->arguments[i]; i++) {
            char code = method->arguments[i];
            CType type = objc_value_type(code);
            ExprVal arg = args[i+2];
            if (n + 4 > MAX_CALL_ARGS) cf_die(cur_line(), "too many aggregate arguments");
            if (!ty_is_struct(type)) {
                signature[n] = code;
                flat[n++] = arg;
                continue;
            }
            if (type.base != arg.type.base || !ty_is_struct(arg.type))
                cf_die(cur_line(), "incompatible Objective-C structure argument");
            for (unsigned j = 0; j < cf_type_size(type); j += 8) {
                signature[n] = code == 'G' ? 'Q' : 'd';
                CType part = cf_objc_type(signature[n]);
                LVal field = {LV_MEM, 0, arg.wire, WIRE_NONE, (int32_t)j, 0, part};
                flat[n++] = lval_to_rval(field);
            }
        }
        return objc_call(cf_objc_extern("objc_msgSend", method->result, signature), flat);
    }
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
    /* Read the installed IMP's encoding directly. Querying the receiver for
     * a signature can trigger forwarding or walk protocol lists on a newly
     * registered subclass before its first framework callback completes. */
    ExprVal cls = objc_call(cf_objc_extern("object_getClass", '@', "@"), args);
    ExprVal lookup[] = {cls, args[1]};
    ExprVal imp = objc_call(cf_objc_extern("class_getInstanceMethod", '@', "@@"), lookup);
    emit_node(OP_BRZ, 0, 0, imp.wire, WIRE_NONE, WIRE_NONE, done);
    ExprVal types = objc_call(cf_objc_extern("method_getTypeEncoding", '*', "@"), &imp);
    ExprVal signature = objc_lookup("objc_getClass", "NSMethodSignature");
    ExprVal sig = objc_simple_send(signature, "signatureWithObjCTypes:", '@', "*", types, none);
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

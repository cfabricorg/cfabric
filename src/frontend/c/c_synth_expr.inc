/* ============================================================================
 * Expression & LValue Synthesis
 * ============================================================================ */
/* x86-64-v3 includes F16C. Avoid assuming it from AVX alone, including
 * when emitting JIT code for a native CPU with unknown half support. */
static bool x64_target_f16c(void) {
    if (g_cf.target_arch != ARCH_X64 || !(g_cf.cli_flags & (CLI_HOSTED_OBJ | CLI_HOSTED_EXE)))
        return false;
    const char *cpu = cf_safe_getenv("CF_X64_CPU");
    return cpu && (!strcmp(cpu, "v3") || !strcmp(cpu, "v4")) && !cf_safe_getenv("CF_X64_NO_AVX");
}

static ExprVal synth_expr(void);
static ExprVal synth_assign(void);
static ExprVal synth_unary(LVal *assignment);
static void    synth_stmt(void);
static void    synth_stmt_value(ExprVal *value);
static void    synth_block(ExprVal *value);
/* The function body shares its scope with the parameters; nested blocks do
 * not. */
static void    synth_block_in_scope(ExprVal *value, bool same_scope);
static bool    fn_signature_matches(CType old_ret, uint8_t old_np, uint32_t old_off,
                                    bool old_va, CType new_ret, uint8_t new_np,
                                    uint32_t new_off, bool new_va);
static uint32_t reserve_local_storage(CType type, uint8_t requested);
static uint32_t parse_label_address(void);
static uint16_t lval_address(LVal lv);
static void emit_object_copy(uint16_t dst, uint16_t src, uint32_t bytes, uint8_t dst_aux, uint8_t src_aux);
static void emit_struct_copy(uint16_t dst_addr, uint16_t src_addr, uint32_t bytes);
static int alloc_temp_int_slot(void);
static uint16_t complex_negate(CType elem, uint16_t value);
static ExprVal complex_increment(LVal lv, bool subtract, bool updated);

/* Set by unary `*` when its operand was a function pointer designator
 * rather than an array/pointer-to-function-pointer object.  sizeof/typeof use
 * this to report the unevaluated function type without mis-typing `*array`. */
static bool s_deref_fn_designator;

static uint8_t volatile_mem_aux(CType type) {
    return cf_volatile_qualified(type) ? MEM_AUX_VOLATILE : 0;
}

static bool is_va_list(CType type) {
    if (uses_sysv_va_record())
        return type.base == TY_ARM_VA_LIST && !type.ptr_to_arr &&
               (type.is_array ? type.ptr_depth == 0 && !type.inner_shape : type.ptr_depth == 1);
    CType builtin = builtin_va_list_type();
    return type.base == builtin.base && type.ptr_depth == builtin.ptr_depth &&
           !type.is_array;
}

static uint64_t bit_mask(unsigned bits) {
    return UINT64_MAX >> (64 - bits);
}

static uint16_t mask_wire(uint16_t wire, uint64_t mask) {
    if (mask == UINT64_MAX) return wire;
    return emit_node(OP_AND, FLAG_PURE, 0, wire, emit_const_int((int64_t)mask), WIRE_NONE, 0);
}

static uint16_t narrow_bitfield(LVal lv, uint16_t wire) {
    unsigned width = (unsigned)lv.slot >> 3;
    if (ty_is_unsigned(lv.type)) return mask_wire(wire, bit_mask(width));
    if (width == 64) return wire;
    wire = emit_node(OP_SHL_IMM, FLAG_PURE, 64 - width, wire, WIRE_NONE, WIRE_NONE, 0);
    return emit_node(OP_ASR_IMM, FLAG_PURE, 64 - width, wire, WIRE_NONE, WIRE_NONE, 0);
}

/* Access only the bytes the field occupies, even at the end of a packed type. */
static uint16_t access_bitfield(LVal lv, uint16_t value) {
    unsigned width = (unsigned)lv.slot >> 3;
    unsigned shift = (unsigned)lv.slot & 7;
    uint16_t result = WIRE_NONE;
    uint8_t vaux = volatile_mem_aux(lv.type);
    for (unsigned done = 0; done < width; shift = 0) {
        unsigned bytes = (width - done + shift + 7) / 8;
        unsigned size = bytes >= 8 ? 8 : bytes >= 4 ? 4 : bytes >= 2 ? 2 : 1;
        /* Bit numbering is LSB-first in the value, which multi-byte memory
         * accesses only match on a little-endian target: a field spanning
         * bytes would be assembled in the wrong order.  Byte accesses are
         * endian-neutral, so use them on big-endian targets. */
        if (cf_target_big_endian()) size = 1;
        unsigned count = size * 8 - shift;
        if (count > width - done) count = width - done;
        uint8_t mk = size == 8 ? MEM_I64 : size == 4 ? MEM_U32 : size == 2 ? MEM_U16 : MEM_U8;
        uint64_t mask = bit_mask(count);
        bool store = value != WIRE_NONE;
        uint16_t old = WIRE_NONE;
        if (!store || count != size * 8)
            old = emit_node(OP_MEM_LD, vaux ? 0 : FLAG_PURE, MEM_AUX(mk, lv.scale) | vaux,
                            lv.addr_wire, lv.idx_wire, WIRE_NONE, lv.offset);
        if (store) {
            uint16_t piece = value;
            if (done) piece = emit_node(OP_LSR_IMM, FLAG_PURE, done, piece, WIRE_NONE, WIRE_NONE, 0);
            if (old != WIRE_NONE) {
                piece = mask_wire(piece, mask);
                if (shift) piece = emit_node(OP_SHL_IMM, FLAG_PURE, shift, piece, WIRE_NONE, WIRE_NONE, 0);
                old = mask_wire(old, ~(mask << shift));
                piece = emit_node(OP_OR, FLAG_PURE, 0, old, piece, WIRE_NONE, 0);
            }
            emit_node(OP_MEM_ST, 0, MEM_AUX(mk, lv.scale) | vaux, lv.addr_wire, lv.idx_wire, piece, lv.offset);
        } else {
            if (shift) old = emit_node(OP_LSR_IMM, FLAG_PURE, shift, old, WIRE_NONE, WIRE_NONE, 0);
            if (count + shift < size * 8) old = mask_wire(old, mask);
            if (done) {
                old = emit_node(OP_SHL_IMM, FLAG_PURE, done, old, WIRE_NONE, WIRE_NONE, 0);
                result = emit_node(OP_OR, FLAG_PURE, 0, result, old, WIRE_NONE, 0);
            } else {
                result = old;
            }
        }
        lv.offset += size;
        done += count;
    }
    return value != WIRE_NONE || ty_is_unsigned(lv.type) ? result : narrow_bitfield(lv, result);
}

static uint16_t emit_atomic(uint8_t op, CType type, uint16_t addr, uint16_t value, int order) {
    uint8_t mk = type_to_mem_kind(type);
    uint16_t wire = emit_node(op, 0, mk, addr, value, WIRE_NONE, order);
    /* The atomic result is one machine word: U64 on LP64, U32 on ILP32.
     * Coercing from TY_U64 on IA-32 treats the 32-bit result as the low half
     * of an 8-byte pair and materialises the bogus high half from the stack. */
    if (op != OP_ATOMIC_ST && !ty_is_unsigned(type))
        wire = coerce_wire(wire, word_int_type(true), type);
    return wire;
}

static uint16_t atomic_addend(CType type, ExprVal delta, bool subtract) {
    uint16_t step = coerce_wire(delta.wire, delta.type, type.ptr_depth
                                    ? word_int_type(true)
                                    : type);
    if (type.ptr_depth) {
        uint32_t stride = cf_type_size(cf_deref_type(type));
        if (stride != 1)
            step = emit_node(OP_MUL, FLAG_PURE, 0, step, emit_const_int(stride), WIRE_NONE, 0);
    }
    return subtract ? emit_node(OP_NEG, FLAG_PURE, 0, step, WIRE_NONE, WIRE_NONE, 0) : step;
}

static ExprVal atomic_update(LVal lv, ExprVal delta, bool subtract, bool return_new) {
    CType type = lv.type;
    type.atomic_level = 0;
    if (!type.ptr_depth && type.base == TY_BOOL)
        cf_die((int)cur_line(), "atomic arithmetic requires an integer other than _Bool or a pointer");
    uint16_t step = atomic_addend(type, delta, subtract);
    uint16_t value = emit_atomic(OP_ATOMIC_ADD, type, lval_address(lv), step, ATOMIC_SEQ_CST);
    if (return_new) {
        value = emit_node(OP_ADD, FLAG_PURE, 0, value, step, WIRE_NONE, 0);
        value = coerce_wire(value, word_int_type(false), type);
    }
    return (ExprVal){value, type};
}

static uint16_t atomic_new_value(enum AtomicRmw rmw, CType type, uint16_t old, uint16_t value);

/* &=, |= and ^= on an atomic object. */
static ExprVal atomic_bitwise_update(LVal lv, ExprVal operand, uint16_t aop) {
    CType type = lv.type;
    type.atomic_level = 0;
    if (type.ptr_depth || type.base == TY_BOOL)
        cf_die((int)cur_line(), "atomic bitwise assignment requires an integer other than _Bool");
    enum AtomicRmw rmw = aop == TOK_AMPEQ ? ATOMIC_RMW_AND : aop == TOK_PIPEEQ ? ATOMIC_RMW_OR : ATOMIC_RMW_XOR;
    uint16_t value = coerce_wire(operand.wire, operand.type, type);
    uint16_t old = emit_atomic(OP_ATOMIC_RMW, type, lval_address(lv), value,
                               ATOMIC_SEQ_CST | (int)rmw << ATOMIC_ORDER_BITS);
    return (ExprVal){atomic_new_value(rmw, type, old, value), type};
}

static uint16_t emit_mem_load(LVal lv) {
    if (ty_is_quad(lv.type) || ty_is_wide_int(lv.type) || ty_is_128int(lv.type)) return lval_address(lv);
    if (lv.kind == LV_BITFIELD) return access_bitfield(lv, WIRE_NONE);
    if (atomic_object(lv.type))
        return emit_atomic(OP_ATOMIC_LD, lv.type, lval_address(lv), WIRE_NONE, ATOMIC_SEQ_CST);
    uint8_t mk = type_to_mem_kind(lv.type);
    uint8_t vaux = volatile_mem_aux(lv.type);
    uint8_t fl = type_wire_flags(lv.type) | (vaux ? 0 : FLAG_PURE);
    if (mk == MEM_U8 || mk == MEM_U16 || mk == MEM_U32) fl |= FLAG_NONNEG;
    return emit_node(OP_MEM_LD, fl, MEM_AUX(mk, lv.scale) | vaux,
                     lv.addr_wire, lv.idx_wire, WIRE_NONE, lv.offset);
}

static uint16_t lval_address(LVal lv);
static void emit_object_copy(uint16_t dst_addr, uint16_t src_addr, uint32_t bytes,
                             uint8_t dst_aux, uint8_t src_aux);

static void emit_mem_store(LVal lv, uint16_t val_wire) {
    if (lv.kind == LV_REGASM) {
        emit_node(OP_REG_WRITE, 0, 0, val_wire, WIRE_NONE, WIRE_NONE, lv.slot);
        return;
    }
    if (cf_type_is_complex(lv.type)) {
        /* The value is the address of a two-field record. */
        emit_object_copy(lval_address(lv), val_wire, cf_type_size(lv.type),
                         volatile_mem_aux(lv.type), 0);
        return;
    }
    if (ty_is_quad(lv.type) || ty_is_wide_int(lv.type) || ty_is_128int(lv.type)) {
        /* Wide integers are one logical object split into two words, so the
         * copy must not be forwarded half-by-half. */
        uint8_t aux = ty_is_wide_int(lv.type) ? MEM_AUX_VOLATILE : volatile_mem_aux(lv.type);
        emit_object_copy(lval_address(lv), val_wire,
                         cf_type_size(lv.type), aux, 0);
        return;
    }
    if (lv.kind == LV_BITFIELD) {
        if (s_check_overflow && lv.type.base != TY_BOOL && !ty_is_unsigned(lv.type))
            check_signed_range(val_wire, (unsigned)lv.slot >> 3, false);
        access_bitfield(lv, val_wire);
        return;
    }
    if (atomic_object(lv.type)) {
        emit_atomic(OP_ATOMIC_ST, lv.type, lval_address(lv), val_wire, ATOMIC_SEQ_CST);
        return;
    }
    uint8_t mk = type_to_mem_kind(lv.type);
    uint8_t fl = type_wire_flags(lv.type);
    emit_node(OP_MEM_ST, fl, MEM_AUX(mk, lv.scale) | volatile_mem_aux(lv.type),
              lv.addr_wire, lv.idx_wire, val_wire, lv.offset);
}

static uint16_t lval_address(LVal lv) {
    if (lv.kind == LV_BITFIELD) cf_die((int)cur_line(), "cannot take the address of a bit-field");
    if (lv.kind != LV_MEM) {
        cf_die((int)cur_line(), "cannot take address of non-memory expression");
    }
    uint16_t addr = lv.addr_wire;
    if (lv.idx_wire != WIRE_NONE) {
        uint16_t scaled = lv.idx_wire;
        if (lv.scale > 0) {
            scaled = emit_node(OP_SHL_IMM, FLAG_PURE, lv.scale, lv.idx_wire, WIRE_NONE, WIRE_NONE, 0);
        }
        addr = emit_node(OP_ADD, FLAG_PURE, 0, addr, scaled, WIRE_NONE, 0);
    }
    if (lv.offset != 0) {
        uint16_t c = emit_const_int(lv.offset);
        addr = emit_node(OP_ADD, FLAG_PURE, 0, addr, c, WIRE_NONE, 0);
    }
    return addr;
}

static LVal member_lval(const StructField *field, uint16_t base) {
    LVal lv = {LV_MEM, 0, base, WIRE_NONE, (int32_t)field->offset, 0, field->type};
    if (field->bit_size) {
        lv.kind = LV_BITFIELD;
        lv.slot = ((field->bit_size - 1) << 3) | field->bit_shift;
    }
    return lv;
}

static void emit_object_copy(uint16_t dst_addr, uint16_t src_addr, uint32_t bytes,
                             uint8_t dst_aux, uint8_t src_aux) {
    cf_ir_copy_bytes(dst_addr, src_addr, bytes, cf_ptr_size(), 65, dst_aux, src_aux);
}

static void emit_struct_copy(uint16_t dst_addr, uint16_t src_addr, uint32_t bytes) {
    emit_object_copy(dst_addr, src_addr, bytes, 0, 0);
}

static ExprVal lval_to_rval(LVal lv) {
    ExprVal ev;
    ev.type = lv.type;
    if (lv.kind == LV_REGASM) {
        ev.wire = emit_node(OP_REG_READ, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, lv.slot);
        return ev;
    }
    if (lv.kind == LV_FLOP) {
        ev.wire = read_flop((uint16_t)lv.slot);
        return ev;
    }
    if (lv.type.is_array && !lv.type.ptr_to_arr) {
        /* Array objects decay to address (cf_ptr_to keeps the row shape for 2-D
         * arrays: T[M][N] decays to T(*)[N], so a second subscript chains
         * through it); structs pass around by address internally. A pointer to
         * array (ptr_to_arr) is an ordinary 8-byte pointer value, loaded. */
        ev.wire = lval_address(lv);
        ev.type = cf_ptr_to(lv.type);
        return ev;
    }
    if (ty_is_struct(lv.type) || ty_is_quad(lv.type) || ty_is_wide_int(lv.type) || ty_is_128int(lv.type)) {
        ev.wire = lval_address(lv);
        if (cf_volatile_qualified(lv.type)) {
            uint32_t off = reserve_local_storage(lv.type, 0);
            uint16_t copy = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
            emit_object_copy(copy, ev.wire, cf_type_size(lv.type), 0, MEM_AUX_VOLATILE);
            ev.wire = copy;
            cf_unqualify_volatile(&ev.type);
        }
        return ev;
    }
    ev.wire = emit_mem_load(lv);
    if (atomic_object(ev.type)) ev.type.atomic_level = 0;
    cf_unqualify_volatile(&ev.type);
    if (lv.kind == LV_BITFIELD && (lv.slot >> 3) < 32 && cf_type_size(lv.type) <= 4)
        ev.type = cf_int_type(false);
    return ev;
}

static CF_NOINLINE ExprVal synth_call_by_name(CfStr name, uint32_t line, uint32_t bucket);
static CF_NOINLINE ExprVal finish_call_by_name(CfStr name, uint32_t line, uint32_t bucket, const ExprVal *args,
                                               uint8_t nargs, uint32_t token);
static CF_NOINLINE ExprVal emit_extern_call(CfStr name, uint32_t line, int eid, const ExprVal *args,
                                            uint8_t nargs);

/* Parse postfix / primary returning either LVal (if out_lv != NULL and lvalue) or ExprVal */
static CType fn_ptr_type_for_core(int cid) {
    const IPCore *c = &g_cf.cores[cid];
    FnSig sig = {.ret_type = c->ret_type, .param_offset = c->param_offset,
                 .num_params = c->num_params, .is_variadic = c->is_variadic,
                 .no_prototype = c->no_prototype};
    return (CType){.base = TY_VOID, .ptr_depth = 1, .fn_sig = cf_register_fn_sig(sig)};
}

static CType fn_ptr_type_for_extern(int eid) {
    const ExternFn *ef = &g_cf.externs[eid];
    FnSig sig = {.ret_type = ef->ret_type, .param_offset = ef->param_offset,
                 .num_params = ef->num_params, .is_variadic = ef->is_variadic,
                 .no_prototype = ef->no_prototype};
    return (CType){.base = TY_VOID, .ptr_depth = 1, .fn_sig = cf_register_fn_sig(sig)};
}

/* C99 requires an argument count that exactly matches the prototype.  A
 * mismatch used to pass silently: the missing register kept whatever the caller
 * last left there, so `f(1)` for `int f(int, int)` read a garbage second
 * argument, and an extra argument was simply dropped.
 *
 * `num_params == 0` is deliberately left alone: `int f()` is an *unspecified*
 * parameter list in C99 (not a zero-argument one) and calling it with arguments
 * is legal, so we cannot tell a prototype from an old-style declaration.
 * Variadic callees only get the lower-bound check. */
static void check_call_arity(int line, CfStr name, unsigned nargs,
                             uint8_t num_params, bool variadic, bool no_prototype) {
    if (no_prototype) return;
    if (variadic) {
        if (nargs < (unsigned)num_params)
            cf_die(line, "'%.*s' expects at least %u argument(s), got %u",
                   CF_STR_FMT(name), (unsigned)num_params, nargs);
        return;
    }
    if (nargs != (unsigned)num_params)
        cf_die(line, "'%.*s' expects %u argument(s), got %u",
               CF_STR_FMT(name), (unsigned)num_params, nargs);
}

/* An extern or indirect call's result is only defined in the low bits of x0 for
 * types narrower than 64 bits -- the AAPCS64/SysV upper bits are unspecified,
 * and real callees genuinely differ: Darwin's strcmp returns -1 as a full
 * 64-bit -1 while ASan's interceptor zero-extends it, so `strcmp("abc","abd")
 * < 0` used to answer differently depending only on which strcmp got bound.
 * CFabric compared the raw wire, so normalise it to the declared width.
 * 64-bit integers, pointers, floats, void and struct returns are left alone. */
/* Integers narrower than 64 bits arrive from other code with their upper
 * bits unspecified: AAPCS64 and SysV x86-64 leave them so for arguments and
 * results alike. */
static uint16_t normalize_incoming(uint16_t w, CType t) {
    if (t.base == TY_VOID && t.ptr_depth == 0) return w;
    if (ty_is_float(t) || ty_is_struct(t)) return w;
    if (t.ptr_depth > 0 || t.is_array) return w;
    uint32_t size = cf_type_size(t);
    if (size >= 8) return w;
    bool uns = ty_is_unsigned(t);
    uint16_t op = size == 1 ? (uns ? OP_UXTB : OP_SXTB) : size == 2 ? (uns ? OP_UXTH : OP_SXTH)
                                                                    : (uns ? OP_UXTW : OP_SXTW);
    return emit_node(op, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
}

static CType promote_vararg(CType type) {
    if (ty_is_f32(type)) return make_type(TY_F64);
    if (!ty_is_ptr_or_arr(type) && !ty_is_struct(type) &&
        cf_type_size(type) < cf_type_size(cf_int_type(false)))
        return cf_int_type(false);
    return type;
}

static CType variadic_arg_type(CType type) {
    reject_unsupported_long_double(type, "variadic argument");
    return promote_vararg(type);
}

/* Transparent unions accept a member at a call boundary. An actual union
 * expression carries its address, so load the first member for the ABI. */
static uint16_t call_arg_value(ExprVal arg, CType type) {
    if (type_is_transparent_union(type)) {
        const StructDef *sd = type_record(type);
        if (sd->num_fields && cf_type_compatible(arg.type, type)) {
            LVal first = { LV_MEM, 0, arg.wire, WIRE_NONE, 0, 0, sd->fields[0].type };
            return lval_to_rval(first).wire;
        }
        for (uint16_t i = 0; i < sd->num_fields; i++)
            if (cf_type_compatible(arg.type, sd->fields[i].type))
                return arg.wire;
    }
    return convert_value(arg.wire, arg.type, type);
}

static uint16_t external_arg(ExprVal arg, CType type) {
    uint16_t wire = call_arg_value(arg, type);
    if (uses_arm_va_record() && is_va_list(type)) {
        uint16_t copy = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                  (int32_t)reserve_local_storage(type, 0));
        emit_struct_copy(copy, wire, (uint32_t)sizeof(ArmVaList));
        return copy;
    }
    return wire;
}

/* Windows arm64 passes every argument of a variadic function, floating point
 * included, in x0-x7 and then in 8-byte stack slots. */
static bool variadic_args_in_gprs(bool variadic) {
    return variadic && g_cf.target_arch == ARCH_ARM64 && cf_target_windows();
}

static uint16_t emit_typed_arg(CType type, uint16_t wire, uint8_t *gp, uint8_t *fp) {
    bool quad = ty_is_quad(type);
    uint8_t flags = type_wire_flags(type);
    /* SysV x86-64 passes x87 `long double` in memory: it consumes neither a
     * GPR nor an XMM slot (and must not shift later arguments' indices). */
    uint8_t index;
    if (quad && cf_uses_x87_quad()) index = 0;
    else if (quad || (flags & FLAG_FLOAT)) index = (*fp)++;
    else index = (*gp)++;
    uint32_t size = 0;
    if ((g_cf.target_arch == ARCH_LLVM || g_cf.target_arch == ARCH_CUDA ||
         (g_cf.target_arch == ARCH_S390X && g_cf.target_os == CF_OS_ZOS) ||
         (cf_target_darwin() && g_cf.target_arch == ARCH_ARM64)) &&
        !ty_is_struct(type))
        size = ty_is_ptr_or_arr(type) ? 8u : cf_type_size(type);
    /* IA-32 cdecl passes structs by value on the stack: tell the backend how
     * many bytes to push so a GCC/libgcc callee sees the real ABI layout.
     * The size is encoded as a negative imm so it can never be confused with
     * the wide-integer marker (imm == 8). aux stays a plain register index. */
    bool struct_arg = ty_is_struct(type) && g_cf.target_arch == ARCH_X86;
    if (struct_arg) size = cf_type_size(type);
    /* Wide integers are addressed objects: the backend pushes both limbs
     * when imm is the wide-integer marker. */
    if (ty_is_wide_int(type)) size = cf_wide_bytes();
    return emit_node(OP_ARG, flags, index | (quad ? ARG_QUAD : 0),
                     wire, WIRE_NONE, WIRE_NONE,
                     struct_arg ? -(int32_t)size : (int32_t)size);
}

#ifdef CF_EMBED
#include "embed/c_abi.inc"
#endif

static uint16_t quad_result_slot(CType type) {
    if (!ty_is_quad(type) && !ty_is_128int(type)) return WIRE_NONE;
    return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)reserve_local_storage(type, 0));
}

/* LLVM must copy a returned record while the callee's frame is still alive.
 * On x86-64 the caller passes the address of this slot in r10 and the
 * callee's OP_RET copies the record there: returning the address of the
 * callee's own frame object instead would dangle the moment the callee
 * returns (an interrupt or signal landing between `ret` and the caller's
 * copy overwrites the dead frame, pt_regs included). */
static uint16_t call_result_slot(CType type) {
#ifdef CF_EMBED
    if (g_cf.target_arch == ARCH_LLVM && ty_is_struct(type))
#else
    if ((g_cf.target_arch == ARCH_LLVM || g_cf.target_arch == ARCH_X64) && ty_is_struct(type))
#endif
        return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                         (int32_t)reserve_local_storage(type, 0));
    return quad_result_slot(type);
}

/* x86-64: x87 extended-precision operations.  `long double` values are the
 * addresses of 16-byte objects, so arithmetic consumes two addresses and
 * writes the result slot passed as in2. */
static uint16_t x87_node(uint8_t sub, uint8_t flags, uint16_t in0, uint16_t in1,
                         uint16_t in2) {
    return emit_node(OP_X87, flags, sub, in0, in1, in2, 0);
}

static uint16_t typed_libcall(const char *symbol, CType result, const ExprVal *args, uint8_t count) {
    CfStr name = cf_str_cstr(symbol);
    int id = cf_synth_find_symbol(SYM_EXTERN, name);
    if (id < 0) {
        if (g_cf.extern_count >= MAX_EXTERNS) cf_die((int)cur_line(), "too many externs");
        id = (int)g_cf.extern_count++;
        ExternFn *fn = &g_cf.externs[id];
        memset(fn, 0, sizeof(*fn));
        sym_index_add(SYM_EXTERN, id, cf_str_terminate(fn->name, name));
        fn->ret_type = result;
        fn->num_params = count;
        fn->param_offset = cf_reserve_param_types(count);
        for (uint8_t i = 0; i < count; i++) g_cf.param_types[fn->param_offset + i] = args[i].type;
    }
    uint16_t quad = quad_result_slot(result);
    uint8_t gp = 0, fp = 0;
    for (uint8_t i = 0; i < count; i++) {
        uint16_t arg = emit_typed_arg(args[i].type, args[i].wire, &gp, &fp);
        g_cf.nodes[arg].next = UINT16_MAX;
    }
    uint16_t call = emit_node(OP_EXTERN_CALL, type_wire_flags(result), count,
                              WIRE_NONE, WIRE_NONE, quad, id);
    g_cf.nodes[call].next = 0;
    return quad != WIRE_NONE ? quad : normalize_incoming(call, result);
}

static uint16_t quad_half(uint16_t address, int32_t offset) {
    return emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_I64, 0), address, WIRE_NONE, WIRE_NONE, offset);
}

static uint16_t quad_magnitude_high(uint16_t address) {
    return emit_node(OP_AND, FLAG_PURE, 0, quad_half(address, 8), emit_const_int(INT64_MAX), WIRE_NONE, 0);
}

static uint16_t quad_truth(uint16_t address) {
    if (cf_uses_x87_quad())
        return x87_node(X87_TRUTH, FLAG_PURE | FLAG_BOOL, address, WIRE_NONE, WIRE_NONE);
    uint16_t bits = emit_node(OP_OR, FLAG_PURE, 0, quad_half(address, 0),
                              quad_magnitude_high(address), WIRE_NONE, 0);
    return emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, bits, WIRE_NONE, WIRE_NONE, 0);
}

static uint16_t wide_slot(void);

static uint16_t convert_quad(uint16_t wire, CType from, CType to) {
    if (ty_is_quad(from) && ty_is_quad(to)) return wire;
    if (ty_is_ptr_or_arr(from) || ty_is_ptr_or_arr(to) || ty_is_struct(from) || ty_is_struct(to))
        cf_die((int)cur_line(), "invalid long double conversion");
    if (cf_uses_x87_quad()) {
        if (ty_is_quad(to)) {
            uint16_t slot = quad_result_slot(to);
            if (ty_is_float(from)) {
                bool f32 = ty_is_f32(from);
                /* The node's result is the result slot's address, an integer:
                 * FLAG_FLOAT here would make PnR hand it an XMM register. */
                return x87_node(f32 ? X87_FROM_F32 : X87_FROM_F64,
                                0, wire, WIRE_NONE, slot);
            }
            CType integer = make_type(ty_is_unsigned(from) ? TY_U64 : TY_I64);
            wire = coerce_wire(wire, from, integer);
            return x87_node(ty_is_unsigned(integer) ? X87_FROM_U64 : X87_FROM_I64,
                            0, wire, WIRE_NONE, slot);
        }
        if (to.base == TY_BOOL) return quad_truth(wire);
        if (ty_is_float(to)) {
            bool f32 = ty_is_f32(to);
            return x87_node(f32 ? X87_TO_F32 : X87_TO_F64,
                            FLAG_PURE | (f32 ? FLAG_FLOAT | FLAG_F32 : FLAG_FLOAT),
                            wire, WIRE_NONE, WIRE_NONE);
        }
        CType integer = make_type(ty_is_unsigned(to) ? TY_U64 : TY_I64);
        uint16_t dst = ty_is_wide_int(integer) ? wide_slot() : WIRE_NONE;
        uint16_t r = x87_node(ty_is_unsigned(to) ? X87_TO_U64 : X87_TO_I64,
                              FLAG_PURE, wire, WIRE_NONE, dst);
        return coerce_wire(r, integer, to);
    }
    const char *symbol;
    CType result = to;
    if (ty_is_quad(to)) {
        if (ty_is_float(from)) {
            symbol = ty_is_f32(from) ? "__extendsftf2" : "__extenddftf2";
        } else {
            CType integer = make_type(ty_is_unsigned(from) ? TY_U64 : TY_I64);
            symbol = ty_is_unsigned(from) ? "__floatunditf" : "__floatditf";
            wire = coerce_wire(wire, from, integer);
            from = integer;
        }
    } else if (to.base == TY_BOOL) {
        return quad_truth(wire);
    } else if (ty_is_float(to)) {
        symbol = ty_is_f32(to) ? "__trunctfsf2" : "__trunctfdf2";
    } else {
        result = make_type(ty_is_unsigned(to) ? TY_U64 : TY_I64);
        symbol = ty_is_unsigned(to) ? "__fixunstfdi" : "__fixtfdi";
    }
    ExprVal arg = {wire, from};
    wire = typed_libcall(symbol, result, &arg, 1);
    return result.base == to.base ? wire : coerce_wire(wire, result, to);
}

/* --- Integers wider than the target word ----------------------------------
 * On 32-bit targets these are 64-bit integers; on the 16-bit 8086 target a
 * 32-bit `long`.  Values are addresses of an object holding the low and high
 * limbs as native words.  Every access materialises a fresh stack address so
 * that a wire can never be spilled, recycled, and then read back as if it
 * still held the object's base.
 */
static uint16_t wide_slot(void) {
    return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)reserve_local_storage(cf_wide_int_type(true), 0));
}
static uint16_t wide_addr(uint16_t handle) {
    const Node *h = &g_cf.nodes[handle];
    /* A stack slot is materialised fresh so a recycled wire can never be read
     * back as a stale base.  Anything else is already an ordinary address
     * value (e.g. &member for a wide lvalue): use it as-is - its `imm` field
     * belongs to whatever node it is, not to a stack offset. */
    if (h->op != OP_STACK_ADDR) return handle;
    return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, h->imm);
}
/* The two halves are separate 4-byte accesses to one logical 8-byte object.
 * Marking them volatile keeps the word-granular optimizer from forwarding or
 * eliminating one half based on the other. */
/* Limb offset of the low/high half inside the wide object.  Big-endian
 * targets store the high limb first so the object aliases a native scalar
 * (e.g. a double in a union). */
static int32_t wide_word_off(int32_t off) {
    int32_t limb = (int32_t)cf_wide_limb_bytes();
    if (!cf_target_big_endian()) return off;
    return off == 0 ? limb : (off == limb ? 0 : off);
}
static uint8_t wide_limb_kind(void) {
    return cf_wide_limb_bytes() == 2 ? MEM_U16 : MEM_U32;
}
static uint16_t wide_ld(uint16_t handle, int32_t off) {
    return emit_node(OP_MEM_LD, 0, MEM_AUX(wide_limb_kind(), 0) | MEM_AUX_VOLATILE,
                     wide_addr(handle), WIRE_NONE, WIRE_NONE, wide_word_off(off));
}
static void wide_st(uint16_t handle, int32_t off, uint16_t value) {
    emit_node(OP_MEM_ST, 0, MEM_AUX(wide_limb_kind(), 0) | MEM_AUX_VOLATILE,
              wide_addr(handle), WIRE_NONE, value, wide_word_off(off));
}
static uint16_t wide_make(uint16_t lo, uint16_t hi) {
    uint16_t a = wide_slot();
    wide_st(a, 0, lo);
    wide_st(a, (int32_t)cf_wide_limb_bytes(), hi);
    return a;
}
/* A count register kept in its own stack slot: the shift loop reads and
 * decrements it, so it must not live in a register across the loop. */
static uint16_t wide_addr_cnt(uint32_t off) {
    return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
}
static uint16_t wide_from_const(uint64_t bits) {
    uint32_t lb = cf_wide_limb_bits();
    uint64_t mask = lb == 32 ? 0xFFFFFFFFULL : 0xFFFFULL;
    return wide_make(emit_const_int((int64_t)(bits & mask)),
                     emit_const_int((int64_t)((bits >> lb) & mask)));
}
static uint16_t wide_truth(uint16_t handle) {
    uint16_t bits = emit_node(OP_OR, FLAG_PURE, 0, wide_ld(handle, 0),
                              wide_ld(handle, (int32_t)cf_wide_limb_bytes()), WIRE_NONE, 0);
    return emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, bits, WIRE_NONE, WIRE_NONE, 0);
}
static uint16_t wide_result_slot(CType type) {
    if (!ty_is_wide_int(type)) return WIRE_NONE;
    return wide_slot();
}

/* AAPCS32 passes every argument of a variadic call in the core bank, floating
 * point included: the callee saves r0-r3 and the va_list walks that save area
 * plus the stack, so a value left in s0-s15 would be invisible to va_arg.
 * A double becomes the two words of its bit pattern as a 64-bit integer, a
 * float a single word.  The caller's stack arguments are then 8-byte aligned
 * like the callee expects. */
/* Whether argument i of a variadic call is coerced to integer words.  PPC32
 * has no 64-bit GPR-to-FPR move, so a named floating-point argument keeps its
 * FP register there and va_start skips it; the `...` arguments are always
 * coerced. */
static bool variadic_core_arg_wanted(uint8_t i, uint8_t num_params) {
    return g_cf.target_arch != ARCH_PPC32 || i >= num_params;
}

static void arm32_variadic_core_arg(CType *type, uint16_t *wire) {
    if (g_cf.target_arch != ARCH_ARM32 && g_cf.target_arch != ARCH_MIPS32 &&
        g_cf.target_arch != ARCH_RV32 && g_cf.target_arch != ARCH_PPC32 &&
        g_cf.target_arch != ARCH_OR1K) return;
    if (ty_is_f32(*type)) {
        uint16_t slot = wide_slot();
        emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_F32, 0), wide_addr(slot), WIRE_NONE, *wire, 0);
        *wire = emit_node(OP_MEM_LD, 0, MEM_AUX(MEM_U32, 0) | MEM_AUX_VOLATILE,
                          wide_addr(slot), WIRE_NONE, WIRE_NONE, wide_word_off(0));
        *type = make_type(TY_U32);
    } else if (ty_is_float(*type) && !ty_is_quad(*type)) {
        uint16_t slot = wide_slot();
        emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_F64, 0), wide_addr(slot), WIRE_NONE, *wire, 0);
        *wire = wide_make(
            emit_node(OP_MEM_LD, 0, MEM_AUX(MEM_U32, 0) | MEM_AUX_VOLATILE,
                      wide_addr(slot), WIRE_NONE, WIRE_NONE, wide_word_off(0)),
            emit_node(OP_MEM_LD, 0, MEM_AUX(MEM_U32, 0) | MEM_AUX_VOLATILE,
                      wide_addr(slot), WIRE_NONE, WIRE_NONE, wide_word_off(4)));
        *type = make_type(TY_U64);
    }
}

static uint16_t convert_wide(uint16_t w, CType from, CType to) {
    if (ty_is_wide_int(from) && ty_is_wide_int(to)) return w;
    uint32_t lb = cf_wide_limb_bits();
    int32_t hi_off = (int32_t)cf_wide_limb_bytes();
    if (ty_is_wide_int(to)) {
        if (ty_is_float(from)) {
            bool signed_wide = !ty_is_unsigned(to);
            if (signed_wide && !cf_target_int16() && g_cf.target_arch != ARCH_X86 &&
                g_cf.target_arch != ARCH_RV32)
                cf_die((int)cur_line(), "signed wide integer from floating point is not implemented yet");
            /* hi = trunc(d / 2^lb); lo = trunc(d - hi*2^lb).  Both halves are
             * in the word's unsigned range, which FTOU handles.  For a signed
             * result convert the magnitude, then two's-complement it. */
            uint16_t d = coerce_wire(w, from, make_type(TY_F64));
            uint16_t neg_wire = 0;
            if (signed_wide) {
                uint16_t zf = emit_const_f64(0);
                neg_wire = emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_LT, d, zf, WIRE_NONE, 0);
                uint16_t negd = emit_node(OP_FNEG, FLAG_PURE | FLAG_FLOAT, 0, d, WIRE_NONE, WIRE_NONE, 0);
                d = emit_node(OP_MUX, FLAG_PURE | FLAG_FLOAT, 0, negd, d, neg_wire, 0);
            }
            double scale_val = lb == 32 ? 4294967296.0 : 65536.0;
            uint64_t scale_bits;
            memcpy(&scale_bits, &scale_val, 8);
            uint16_t scale = emit_const_f64((int64_t)scale_bits);
            uint16_t dhi = emit_node(OP_FDIV, FLAG_PURE | FLAG_FLOAT, 0, d, scale, WIRE_NONE, 0);
            uint16_t hi = emit_node(OP_FTOU, FLAG_PURE, 0, dhi, WIRE_NONE, WIRE_NONE, 0);
            uint16_t hid = emit_node(OP_UTOF, FLAG_PURE | FLAG_FLOAT, 0, hi, WIRE_NONE, WIRE_NONE, 0);
            uint16_t his = emit_node(OP_FMUL, FLAG_PURE | FLAG_FLOAT, 0, hid, scale, WIRE_NONE, 0);
            uint16_t rem = emit_node(OP_FSUB, FLAG_PURE | FLAG_FLOAT, 0, d, his, WIRE_NONE, 0);
            uint16_t lo = emit_node(OP_FTOU, FLAG_PURE, 0, rem, WIRE_NONE, WIRE_NONE, 0);
            uint16_t res = wide_make(lo, hi);
            if (signed_wide) {
                uint16_t zero = emit_const_int(0);
                uint16_t nlo = emit_node(OP_SUB, FLAG_PURE, 0, zero, lo, WIRE_NONE, 0);
                uint16_t nz = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, lo, zero, WIRE_NONE, 0);
                uint16_t nhi = emit_node(OP_SUB, FLAG_PURE, 0,
                                         emit_node(OP_SUB, FLAG_PURE, 0, zero, hi, WIRE_NONE, 0),
                                         nz, WIRE_NONE, 0);
                uint32_t done = alloc_label();
                emit_node(OP_BRZ, 0, 0, neg_wire, WIRE_NONE, WIRE_NONE, (int32_t)done);
                wide_st(res, 0, nlo);
                wide_st(res, (int32_t)cf_wide_limb_bytes(), nhi);
                emit_label(done);
            }
            return res;
        }
        if (ty_is_quad(from))
            cf_die((int)cur_line(), "conversion between wide integers and floating point is not implemented yet");
        bool extend = !ty_is_unsigned(from) && !ty_is_ptr_or_arr(from) && from.base != TY_BOOL;
        w = coerce_wire(w, from, cf_int_type(!extend));
        uint16_t hi = extend ? emit_node(OP_ASR_IMM, FLAG_PURE, lb - 1, w, WIRE_NONE, WIRE_NONE, 0)
                             : emit_const_int(0);
        return wide_make(w, hi);
    }
    if (ty_is_wide_int(from)) {
        if (to.base == TY_BOOL) return wide_truth(w);
        if (ty_is_float(to)) {
            if (cf_target_int16()) {
                /* 32-bit long on the 8086: signed/unsigned high limb * 2^16
                 * plus the unsigned low limb is exact as a double. */
                uint16_t lo = wide_ld(w, 0), hi = wide_ld(w, hi_off);
                uint16_t dhi = emit_node(ty_is_unsigned(from) ? OP_UTOF : OP_ITOF,
                                         FLAG_PURE | FLAG_FLOAT, 0, hi, WIRE_NONE, WIRE_NONE, 0);
                uint16_t dlo = emit_node(OP_UTOF, FLAG_PURE | FLAG_FLOAT, 0, lo,
                                         WIRE_NONE, WIRE_NONE, 0);
                uint16_t scale = emit_const_f64(0x40F0000000000000LL); /* 2^16 */
                uint16_t his = emit_node(OP_FMUL, FLAG_PURE | FLAG_FLOAT, 0, dhi, scale, WIRE_NONE, 0);
                uint16_t d = emit_node(OP_FADD, FLAG_PURE | FLAG_FLOAT, 0, his, dlo, WIRE_NONE, 0);
                if (!ty_is_f32(to)) return d;
                return coerce_wire(d, make_type(TY_F64), to);
            }
            bool signed_rv32 = g_cf.target_arch == ARCH_RV32 && !ty_is_unsigned(from);
            if (!ty_is_unsigned(from) && !signed_rv32)
                cf_die((int)cur_line(), "floating point from a signed wide integer is not implemented yet");
            /* hi and lo are exact as doubles; hi*2^lb + lo rounds once. */
            uint16_t lo = emit_node(OP_UTOF, FLAG_PURE | FLAG_FLOAT, 0, wide_ld(w, 0), WIRE_NONE, WIRE_NONE, 0);
            uint8_t high_op = signed_rv32 ? OP_ITOF : OP_UTOF;
            uint16_t hi = emit_node(high_op, FLAG_PURE | FLAG_FLOAT, 0, wide_ld(w, hi_off), WIRE_NONE, WIRE_NONE, 0);
            double scale_val = lb == 32 ? 4294967296.0 : 65536.0;
            uint64_t scale_bits;
            memcpy(&scale_bits, &scale_val, 8);
            uint16_t scale = emit_const_f64((int64_t)scale_bits);
            uint16_t his = emit_node(OP_FMUL, FLAG_PURE | FLAG_FLOAT, 0, hi, scale, WIRE_NONE, 0);
            uint16_t d = emit_node(OP_FADD, FLAG_PURE | FLAG_FLOAT, 0, his, lo, WIRE_NONE, 0);
            if (cf_wide_bits() <= 32 || !ty_is_f32(to)) return d;
            /* Below 2^53 the sum above is exact, so the single f32 rounding
             * is correct.  Above it, round to odd at 53 bits first:
             * y = v >> 11 with the dropped bits folded into the low bit.
             * (double)y and * 2^11 are exact, so f32(y * 2^11) then has
             * exactly one rounding (a midpoint of v stays a midpoint, and a
             * non-midpoint keeps a sticky low bit).  Rounding the f64 sum
             * instead rounds twice and can cross an f32 midpoint
             * (see 46_u64_fp_conversions). */
            uint16_t vlo = wide_ld(w, 0), vhi = wide_ld(w, hi_off);
            uint16_t ylo = emit_node(OP_OR, FLAG_PURE, 0,
                                    emit_node(OP_SHL_IMM, FLAG_PURE, 21, vhi, WIRE_NONE, WIRE_NONE, 0),
                                    emit_node(OP_LSR_IMM, FLAG_PURE, 11, vlo, WIRE_NONE, WIRE_NONE, 0),
                                    WIRE_NONE, 0);
            uint16_t sticky = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE,
                                        emit_node(OP_SHL_IMM, FLAG_PURE, 21, vlo, WIRE_NONE, WIRE_NONE, 0),
                                        WIRE_NONE, WIRE_NONE, 0);
            ylo = emit_node(OP_OR, FLAG_PURE, 0, ylo, sticky, WIRE_NONE, 0);
            uint16_t yhi = emit_node(signed_rv32 ? OP_ASR_IMM : OP_LSR_IMM, FLAG_PURE, 11, vhi, WIRE_NONE, WIRE_NONE, 0);
            uint16_t scale11 = emit_const_f64(0x40A0000000000000LL);  /* 2^11 */
            uint16_t dro = emit_node(OP_FMUL, FLAG_PURE | FLAG_FLOAT, 0,
                                     emit_node(OP_FADD, FLAG_PURE | FLAG_FLOAT, 0,
                                               emit_node(OP_FMUL, FLAG_PURE | FLAG_FLOAT, 0,
                                                         emit_node(high_op, FLAG_PURE | FLAG_FLOAT, 0, yhi,
                                                                   WIRE_NONE, WIRE_NONE, 0),
                                                         scale, WIRE_NONE, 0),
                                               emit_node(OP_UTOF, FLAG_PURE | FLAG_FLOAT, 0, ylo,
                                                         WIRE_NONE, WIRE_NONE, 0),
                                               WIRE_NONE, 0),
                                     scale11, WIRE_NONE, 0);
            /* Merge on memory: both arms store the f64 they selected. */
            uint16_t slot = wide_slot();
            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_F64, 0), wide_addr(slot), WIRE_NONE, d, 0);
            uint32_t keep = alloc_label();
            uint16_t small = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, vhi,
                                       emit_const_int(0x200000), WIRE_NONE, 0);
            if (signed_rv32) {
                uint16_t negative_small = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, vhi,
                                                    emit_const_int(-0x200000), WIRE_NONE, 0);
                small = emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, small, negative_small, WIRE_NONE, 0);
            }
            emit_node(OP_BRNZ, 0, 0, small, WIRE_NONE, WIRE_NONE, (int32_t)keep);
            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_F64, 0), wide_addr(slot), WIRE_NONE, dro, 0);
            emit_label(keep);
            /* The loaded value is an f64: FLAG_FLOAT keeps PnR from handing it
             * an integer register the FP emitter would then spill to an
             * unassigned slot. */
            return coerce_wire(emit_node(OP_MEM_LD, FLAG_FLOAT, MEM_AUX(MEM_F64, 0),
                                         wide_addr(slot), WIRE_NONE, WIRE_NONE, 0),
                               make_type(TY_F64), to);
        }
        if (ty_is_quad(to))
            cf_die((int)cur_line(), "conversion between wide integers and floating point is not implemented yet");
        return coerce_wire(wide_ld(w, 0),
                           cf_int_type(ty_is_unsigned(from)), to);
    }
    return w;
}

/* a < b as a boolean wire. */
static uint16_t wide_lt(uint16_t a, uint16_t b, bool is_unsigned) {
    int32_t hi_off = (int32_t)cf_wide_limb_bytes();
    uint16_t ah = wide_ld(a, hi_off), bh = wide_ld(b, hi_off);
    uint16_t al = wide_ld(a, 0), bl = wide_ld(b, 0);
    uint16_t hi_lt = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, is_unsigned ? CC_LO : CC_LT,
                               ah, bh, WIRE_NONE, 0);
    uint16_t hi_eq = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ah, bh, WIRE_NONE, 0);
    uint16_t lo_lt = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, al, bl, WIRE_NONE, 0);
    return emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, hi_lt,
                     emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, hi_eq, lo_lt, WIRE_NONE, 0),
                     WIRE_NONE, 0);
}

static ExprVal wide_shift(ExprVal lhs, ExprVal rhs, bool left, bool arith) {
    uint32_t wb = cf_wide_bits();
    uint32_t lb = cf_wide_limb_bits();
    int32_t hi_off = (int32_t)cf_wide_limb_bytes();
    if (!ty_is_wide_int(lhs.type)) {
        /* The result type is the promoted left operand; a wide count only
         * contributes its low word. */
        uint16_t cnt = coerce_wire(rhs.wire, rhs.type, cf_int_type(false));
        uint16_t w = emit_node(left ? OP_SHL : (arith ? OP_ASR : OP_LSR), FLAG_PURE, 0,
                               lhs.wire, cnt, WIRE_NONE, 0);
        return (ExprVal){ w, cf_int_type(false) };
    }
    uint16_t src = convert_wide(lhs.wire, lhs.type, cf_wide_int_type(true));
    /* Constant counts are the common case: unroll them into a handful of
     * machine-word shifts instead of the runtime bit-at-a-time loop. */
    const Node *cn = &g_cf.nodes[rhs.wire];
    int64_t kconst = -1;
    if (!ty_is_wide_int(rhs.type)) {
        if (cn->op == OP_CONST && !(cn->flags & FLAG_FLOAT)) kconst = g_cf.consts[cn->imm];
        else if (cn->op == OP_AND && g_cf.nodes[cn->in1].op == OP_CONST) {
            const Node *m = &g_cf.nodes[cn->in1];
            if (g_cf.consts[m->imm] == (int64_t)(wb - 1) && g_cf.nodes[cn->in0].op == OP_CONST)
                kconst = g_cf.consts[g_cf.nodes[cn->in0].imm] & (int64_t)(wb - 1);
        }
    }
    if (kconst >= 0) {
        unsigned k = (unsigned)(kconst & (int64_t)(wb - 1));
        uint16_t lo = wide_ld(src, 0), hi = wide_ld(src, hi_off);
        if (k == 0) return (ExprVal){ wide_make(lo, hi), lhs.type };
        uint16_t nlo, nhi;
        if (left) {
            if (k < lb) {
                nlo = emit_node(OP_SHL_IMM, FLAG_PURE, k, lo, WIRE_NONE, WIRE_NONE, 0);
                nhi = emit_node(OP_OR, FLAG_PURE, 0,
                                emit_node(OP_SHL_IMM, FLAG_PURE, k, hi, WIRE_NONE, WIRE_NONE, 0),
                                emit_node(OP_LSR_IMM, FLAG_PURE, lb - k, lo, WIRE_NONE, WIRE_NONE, 0),
                                WIRE_NONE, 0);
            } else if (k == lb) {
                nlo = emit_const_int(0); nhi = lo;
            } else {
                nlo = emit_const_int(0);
                nhi = emit_node(OP_SHL_IMM, FLAG_PURE, k - lb, lo, WIRE_NONE, WIRE_NONE, 0);
            }
        } else if (k < lb) {
            nlo = emit_node(OP_OR, FLAG_PURE, 0,
                            emit_node(OP_LSR_IMM, FLAG_PURE, k, lo, WIRE_NONE, WIRE_NONE, 0),
                            emit_node(OP_SHL_IMM, FLAG_PURE, lb - k, hi, WIRE_NONE, WIRE_NONE, 0),
                            WIRE_NONE, 0);
            nhi = emit_node(arith ? OP_ASR_IMM : OP_LSR_IMM, FLAG_PURE, k, hi, WIRE_NONE, WIRE_NONE, 0);
        } else if (k == lb) {
            nlo = hi;
            nhi = arith ? emit_node(OP_ASR_IMM, FLAG_PURE, lb - 1, hi, WIRE_NONE, WIRE_NONE, 0)
                        : emit_const_int(0);
        } else {
            nlo = arith ? emit_node(OP_ASR_IMM, FLAG_PURE, k - lb, hi, WIRE_NONE, WIRE_NONE, 0)
                        : emit_node(OP_LSR_IMM, FLAG_PURE, k - lb, hi, WIRE_NONE, WIRE_NONE, 0);
            nhi = arith ? emit_node(OP_ASR_IMM, FLAG_PURE, lb - 1, hi, WIRE_NONE, WIRE_NONE, 0)
                        : emit_const_int(0);
        }
        return (ExprVal){ wide_make(nlo, nhi), lhs.type };
    }
    uint16_t cnt = emit_node(OP_AND, FLAG_PURE, 0,
                             convert_wide(rhs.wire, rhs.type, cf_int_type(true)),
                             emit_const_int((int64_t)(wb - 1)), WIRE_NONE, 0);
    uint32_t cnt_off = reserve_local_storage(cf_int_type(true), 0);
    uint16_t cnt_addr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                  (int32_t)cnt_off);
    emit_node(OP_MEM_ST, 0, MEM_AUX(wide_limb_kind(), 0), cnt_addr, WIRE_NONE, cnt, 0);
    uint16_t res = wide_make(wide_ld(src, 0), wide_ld(src, hi_off));

    uint32_t top = alloc_label(), end = alloc_label();
    emit_label(top);
    uint16_t c = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(wide_limb_kind(), 0), wide_addr_cnt(cnt_off),
                           WIRE_NONE, WIRE_NONE, 0);
    emit_node(OP_BRZ, 0, 0, c, WIRE_NONE, WIRE_NONE, (int32_t)end);
    uint16_t lo = wide_ld(res, 0), hi = wide_ld(res, hi_off);
    uint16_t nlo, nhi;
    if (left) {
        nhi = emit_node(OP_OR, FLAG_PURE, 0,
                        emit_node(OP_SHL_IMM, FLAG_PURE, 1, hi, WIRE_NONE, WIRE_NONE, 0),
                        emit_node(OP_LSR_IMM, FLAG_PURE, lb - 1, lo, WIRE_NONE, WIRE_NONE, 0),
                        WIRE_NONE, 0);
        nlo = emit_node(OP_SHL_IMM, FLAG_PURE, 1, lo, WIRE_NONE, WIRE_NONE, 0);
    } else {
        nlo = emit_node(OP_OR, FLAG_PURE, 0,
                        emit_node(OP_LSR_IMM, FLAG_PURE, 1, lo, WIRE_NONE, WIRE_NONE, 0),
                        emit_node(OP_SHL_IMM, FLAG_PURE, lb - 1, hi, WIRE_NONE, WIRE_NONE, 0),
                        WIRE_NONE, 0);
        nhi = emit_node(arith ? OP_ASR_IMM : OP_LSR_IMM, FLAG_PURE, 1, hi, WIRE_NONE, WIRE_NONE, 0);
    }
    wide_st(res, 0, nlo);
    wide_st(res, hi_off, nhi);
    uint16_t cnt2 = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(wide_limb_kind(), 0), wide_addr_cnt(cnt_off),
                              WIRE_NONE, WIRE_NONE, 0);
    emit_node(OP_MEM_ST, 0, MEM_AUX(wide_limb_kind(), 0), wide_addr_cnt(cnt_off), WIRE_NONE,
              emit_node(OP_SUB, FLAG_PURE, 0, cnt2, emit_const_int(1), WIRE_NONE, 0), 0);
    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)top);
    emit_label(end);
    return (ExprVal){ res, lhs.type };
}

static ExprVal wide_binary(uint16_t op, ExprVal lhs, ExprVal rhs);

/* Unsigned wide division by a restoring loop over the bits of `a`.  The
 * loop body is emitted once; `i` lives in its own stack slot. */
static uint16_t wide_udivmod(uint16_t a_in, uint16_t b_in, bool want_rem) {
    uint32_t wb = cf_wide_bits();
    int32_t hi_off = (int32_t)cf_wide_limb_bytes();
    /* Loop-carried state lives in fixed slots and is updated in place, so both
     * sides of the `if` merge on the same memory (SSA wires cannot). */
    uint16_t q = wide_from_const(0);
    uint16_t r = wide_from_const(0);
    uint16_t x = wide_make(wide_ld(a_in, 0), wide_ld(a_in, hi_off));
    uint32_t i_off = reserve_local_storage(cf_int_type(true), 0);
    emit_node(OP_MEM_ST, 0, MEM_AUX(wide_limb_kind(), 0), wide_addr_cnt(i_off), WIRE_NONE,
              emit_const_int((int64_t)wb), 0);
    uint32_t top = alloc_label(), end = alloc_label(), skip = alloc_label();
    emit_label(top);
    uint16_t i = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(wide_limb_kind(), 0), wide_addr_cnt(i_off),
                           WIRE_NONE, WIRE_NONE, 0);
    emit_node(OP_BRZ, 0, 0, i, WIRE_NONE, WIRE_NONE, (int32_t)end);
    emit_node(OP_MEM_ST, 0, MEM_AUX(wide_limb_kind(), 0), wide_addr_cnt(i_off), WIRE_NONE,
              emit_node(OP_SUB, FLAG_PURE, 0, i, emit_const_int(1), WIRE_NONE, 0), 0);

    ExprVal one = { emit_const_int(1), cf_int_type(false) };
    ExprVal sh_hi = { emit_const_int((int64_t)(wb - 1)), cf_int_type(false) };
    CType uw = cf_wide_int_type(true);

    /* r = (r << 1) | (x >> (wb-1)) */
    ExprVal rv = wide_binary(TOK_LSHIFT, (ExprVal){ r, uw }, one);
    ExprVal tb = wide_binary(TOK_RSHIFT, (ExprVal){ x, uw }, sh_hi);
    tb = wide_binary(TOK_AMP, tb, one);
    rv = wide_binary(TOK_PIPE, rv, tb);
    emit_object_copy(wide_addr(r), rv.wire, cf_wide_bytes(), 0, 0);
    /* x <<= 1; q <<= 1 */
    ExprVal xv = wide_binary(TOK_LSHIFT, (ExprVal){ x, uw }, one);
    emit_object_copy(wide_addr(x), xv.wire, cf_wide_bytes(), 0, 0);
    ExprVal qv = wide_binary(TOK_LSHIFT, (ExprVal){ q, uw }, one);
    emit_object_copy(wide_addr(q), qv.wire, cf_wide_bytes(), 0, 0);

    /* if (r < b) skip, else subtract (r == b must still subtract). */
    uint16_t lt = wide_lt(r, b_in, true);
    emit_node(OP_BRNZ, 0, 0, lt, WIRE_NONE, WIRE_NONE, (int32_t)skip);
    ExprVal diff = wide_binary(TOK_MINUS, (ExprVal){ r, uw }, (ExprVal){ b_in, uw });
    emit_object_copy(wide_addr(r), diff.wire, cf_wide_bytes(), 0, 0);
    ExprVal qor = wide_binary(TOK_PIPE, (ExprVal){ q, uw }, one);
    emit_object_copy(wide_addr(q), qor.wire, cf_wide_bytes(), 0, 0);
    emit_label(skip);
    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)top);
    emit_label(end);
    return want_rem ? r : q;
}

static ExprVal wide_binary(uint16_t op, ExprVal lhs, ExprVal rhs) {
    if (op == TOK_LSHIFT) return wide_shift(lhs, rhs, true, false);
    if (op == TOK_RSHIFT) return wide_shift(lhs, rhs, false, !ty_is_unsigned(lhs.type));

    int32_t hi_off = (int32_t)cf_wide_limb_bytes();
    CType wt = cf_wide_int_type(ty_is_unsigned(lhs.type) || ty_is_unsigned(rhs.type));
    uint16_t a = convert_wide(lhs.wire, lhs.type, wt);
    uint16_t b = convert_wide(rhs.wire, rhs.type, wt);
    if (op == TOK_SLASH || op == TOK_PERCENT) {
        bool sgn = !ty_is_unsigned(wt);
        CType uw = cf_wide_int_type(true);
        /* Work on magnitudes selected with branches (a MUX over handles would
         * select an address, not a value). */
        uint16_t ua = wide_make(wide_ld(a, 0), wide_ld(a, hi_off));
        uint16_t ub = wide_make(wide_ld(b, 0), wide_ld(b, hi_off));
        uint16_t neg_a = 0, neg_b = 0;
        if (sgn) {
            uint32_t la = alloc_label(), lb = alloc_label();
            neg_a = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, wide_ld(a, hi_off),
                              emit_const_int(0), WIRE_NONE, 0);
            emit_node(OP_BRZ, 0, 0, neg_a, WIRE_NONE, WIRE_NONE, (int32_t)la);
            /* Negate as 0 - a: `a - 0` would be a no-op. */
            emit_object_copy(wide_addr(ua),
                             wide_binary(TOK_MINUS, (ExprVal){wide_from_const(0), cf_wide_int_type(false)},
                                         (ExprVal){a, cf_wide_int_type(false)}).wire,
                             cf_wide_bytes(), 0, 0);
            emit_label(la);
            neg_b = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, wide_ld(b, hi_off),
                              emit_const_int(0), WIRE_NONE, 0);
            emit_node(OP_BRZ, 0, 0, neg_b, WIRE_NONE, WIRE_NONE, (int32_t)lb);
            emit_object_copy(wide_addr(ub),
                             wide_binary(TOK_MINUS, (ExprVal){wide_from_const(0), cf_wide_int_type(false)},
                                         (ExprVal){b, cf_wide_int_type(false)}).wire,
                             cf_wide_bytes(), 0, 0);
            emit_label(lb);
        }
        uint16_t res = wide_udivmod(ua, ub, op == TOK_PERCENT);
        if (sgn) {
            /* C: the quotient takes the sign of the dividend; the remainder
             * takes the sign of the dividend too. */
            uint16_t neg = op == TOK_PERCENT ? neg_a
                                            : emit_node(OP_XOR, FLAG_PURE | FLAG_BOOL, 0,
                                                        neg_a, neg_b, WIRE_NONE, 0);
            uint32_t done = alloc_label();
            emit_node(OP_BRZ, 0, 0, neg, WIRE_NONE, WIRE_NONE, (int32_t)done);
            emit_object_copy(wide_addr(res),
                             wide_binary(TOK_MINUS, (ExprVal){wide_from_const(0), cf_wide_int_type(false)},
                                         (ExprVal){res, cf_wide_int_type(false)}).wire,
                             cf_wide_bytes(), 0, 0);
            emit_label(done);
        }
        (void)uw;
        return (ExprVal){ res, wt };
    }

    uint16_t al = wide_ld(a, 0), ah = wide_ld(a, hi_off);
    uint16_t bl = wide_ld(b, 0), bh = wide_ld(b, hi_off);
    uint16_t lo, hi;
    switch (op) {
    case TOK_PLUS:
        lo = emit_node(OP_ADD, FLAG_PURE, 0, al, bl, WIRE_NONE, 0);
        hi = emit_node(OP_ADD, FLAG_PURE, 0,
                       emit_node(OP_ADD, FLAG_PURE, 0, ah, bh, WIRE_NONE, 0),
                       emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, lo, al, WIRE_NONE, 0),
                       WIRE_NONE, 0);
        return (ExprVal){ wide_make(lo, hi), wt };
    case TOK_MINUS:
        lo = emit_node(OP_SUB, FLAG_PURE, 0, al, bl, WIRE_NONE, 0);
        hi = emit_node(OP_SUB, FLAG_PURE, 0,
                       emit_node(OP_SUB, FLAG_PURE, 0, ah, bh, WIRE_NONE, 0),
                       emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, al, bl, WIRE_NONE, 0),
                       WIRE_NONE, 0);
        return (ExprVal){ wide_make(lo, hi), wt };
    case TOK_STAR: {
        /* Schoolbook wide multiply on native limbs.  The high limb of a
         * limb product is OP_MULHI32: the word-width high product. */
        uint16_t mlo = emit_node(OP_MUL, FLAG_PURE, 0, al, bl, WIRE_NONE, 0);
        uint16_t t1 = emit_node(OP_MULHI32, FLAG_PURE, 0, al, bl, WIRE_NONE, 0);
        uint16_t t2 = emit_node(OP_MUL, FLAG_PURE, 0, al, bh, WIRE_NONE, 0);
        uint16_t t3 = emit_node(OP_MUL, FLAG_PURE, 0, ah, bl, WIRE_NONE, 0);
        uint16_t mhi = emit_node(OP_ADD, FLAG_PURE, 0, t1,
                                 emit_node(OP_ADD, FLAG_PURE, 0, t2, t3, WIRE_NONE, 0),
                                 WIRE_NONE, 0);
        return (ExprVal){ wide_make(mlo, mhi), wt };
    }
    case TOK_AMP: case TOK_PIPE: case TOK_CARET:
        return (ExprVal){ wide_make(
            emit_node(op == TOK_AMP ? OP_AND : op == TOK_PIPE ? OP_OR : OP_XOR,
                      FLAG_PURE, 0, al, bl, WIRE_NONE, 0),
            emit_node(op == TOK_AMP ? OP_AND : op == TOK_PIPE ? OP_OR : OP_XOR,
                      FLAG_PURE, 0, ah, bh, WIRE_NONE, 0)), wt };
    case TOK_EQ: case TOK_NE: {
        uint16_t diff = emit_node(OP_OR, FLAG_PURE, 0,
                                  emit_node(OP_XOR, FLAG_PURE, 0, al, bl, WIRE_NONE, 0),
                                  emit_node(OP_XOR, FLAG_PURE, 0, ah, bh, WIRE_NONE, 0),
                                  WIRE_NONE, 0);
        uint16_t eq = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                diff, emit_const_int(0), WIRE_NONE, 0);
        if (op == TOK_NE)
            eq = emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, eq, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){ eq, cf_int_type(false) };
    }
    case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE: {
        bool u = ty_is_unsigned(wt);
        uint16_t r;
        if (op == TOK_LT) r = wide_lt(a, b, u);
        else if (op == TOK_GE) r = emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0,
                                            wide_lt(a, b, u), WIRE_NONE, WIRE_NONE, 0);
        else if (op == TOK_GT) r = wide_lt(b, a, u);
        else r = emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0,
                           wide_lt(b, a, u), WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){ r, cf_int_type(false) };
    }
    default:
        cf_die((int)cur_line(), "this wide integer operator is not implemented yet");
        return (ExprVal){ WIRE_NONE, wt };
    }
}

static ExprVal wide_increment(LVal lv, bool subtract, bool updated) {
    int32_t hi_off = (int32_t)cf_wide_limb_bytes();
    ExprVal old = lval_to_rval(lv);
    if (!updated) {
        uint16_t copy = wide_make(wide_ld(old.wire, 0), wide_ld(old.wire, hi_off));
        old.wire = copy;
    }
    ExprVal one = { emit_const_int(1), cf_int_type(false) };
    ExprVal value = wide_binary(subtract ? TOK_MINUS : TOK_PLUS, old, one);
    emit_mem_store(lv, value.wire);
    return updated ? value : old;
}

/* ---- __int128 integer arithmetic on 64-bit limbs -----------------------
 * Values are 16-byte memory objects (lo/hi qwords, native order).  Add,
 * subtract, multiply (64x64->128 partials), shifts and comparisons are
 * synthesized from 64-bit limb ops; division/remainder use the standard
 * libcalls (__udivti3 etc.), matching GCC's ABI for __int128. */
static int32_t i128_lo_off(void) { return cf_target_big_endian() ? 8 : 0; }
static int32_t i128_hi_off(void) { return cf_target_big_endian() ? 0 : 8; }
static uint16_t i128_slot(CType type) {
    return emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)reserve_local_storage(type, 0));
}
static uint16_t i128_ld(uint16_t addr, int32_t off) {
    return emit_node(OP_MEM_LD, 0, MEM_AUX(MEM_I64, 0) | MEM_AUX_VOLATILE,
                     addr, WIRE_NONE, WIRE_NONE, off);
}
static void i128_st(uint16_t addr, int32_t off, uint16_t v) {
    emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0) | MEM_AUX_VOLATILE,
              addr, WIRE_NONE, v, off);
}
static uint16_t i128_make(uint16_t lo, uint16_t hi, CType type) {
    uint16_t slot = i128_slot(type);
    i128_st(slot, i128_lo_off(), lo);
    i128_st(slot, i128_hi_off(), hi);
    return slot;
}
/* float <-> __int128 conversion by 64-bit limb splitting (as in
 * convert_wide): dividing by 2^64 is exact in binary FP, and the high
 * limb's double has a 53-bit significand, so UTOF/FTOU round-trip it
 * exactly; the remainder is likewise exact.  Negatives convert by
 * magnitude then negation, matching libgcc (including its wrap for
 * unsigned targets, where C makes the conversion UB anyway). */
static uint16_t convert_i128(uint16_t wire, CType from, CType to) {
    uint16_t scale = emit_const_f64(0x43F0000000000000LL); /* 2^64 */
    uint16_t zero = emit_const_int(0);
    if (ty_is_128int(to)) {
        uint16_t d = coerce_wire(wire, from, make_type(TY_F64));
        uint16_t neg = emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_LT, d,
                                 emit_const_f64(0), WIRE_NONE, 0);
        uint16_t nd = emit_node(OP_FNEG, FLAG_PURE | FLAG_FLOAT, 0, d, WIRE_NONE, WIRE_NONE, 0);
        uint16_t mag = emit_node(OP_MUX, FLAG_PURE | FLAG_FLOAT, 0, nd, d, neg, 0);
        uint16_t dhi = emit_node(OP_FDIV, FLAG_PURE | FLAG_FLOAT, 0, mag, scale, WIRE_NONE, 0);
        uint16_t hi = emit_node(OP_FTOU, FLAG_PURE, 0, dhi, WIRE_NONE, WIRE_NONE, 0);
        uint16_t hid = emit_node(OP_UTOF, FLAG_PURE | FLAG_FLOAT, 0, hi, WIRE_NONE, WIRE_NONE, 0);
        uint16_t rem = emit_node(OP_FSUB, FLAG_PURE | FLAG_FLOAT, 0, mag,
                                 emit_node(OP_FMUL, FLAG_PURE | FLAG_FLOAT, 0, hid, scale, WIRE_NONE, 0),
                                 WIRE_NONE, 0);
        uint16_t lo = emit_node(OP_FTOU, FLAG_PURE, 0, rem, WIRE_NONE, WIRE_NONE, 0);
        {
            /* Magnitude, negated when the source is negative.  For an
             * unsigned target a negative source is UB in C and libgcc
             * wraps the same way, so one path serves both. */
            uint16_t nlo = emit_node(OP_SUB, FLAG_PURE, 0, zero, lo, WIRE_NONE, 0);
            uint16_t borrow = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, lo, zero, WIRE_NONE, 0);
            uint16_t nhi = emit_node(OP_SUB, FLAG_PURE, 0,
                                     emit_node(OP_SUB, FLAG_PURE, 0, zero, hi, WIRE_NONE, 0),
                                     borrow, WIRE_NONE, 0);
            lo = emit_node(OP_MUX, FLAG_PURE, 0, nlo, lo, neg, 0);
            hi = emit_node(OP_MUX, FLAG_PURE, 0, nhi, hi, neg, 0);
        }
        return i128_make(lo, hi, to);
    }
    {
        uint16_t lo = i128_ld(wire, i128_lo_off()), hi = i128_ld(wire, i128_hi_off());
        uint16_t neg = zero;
        if (!ty_is_unsigned(from)) {
            neg = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, hi, zero, WIRE_NONE, 0);
            uint16_t nlo = emit_node(OP_SUB, FLAG_PURE, 0, zero, lo, WIRE_NONE, 0);
            uint16_t borrow = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, lo, zero, WIRE_NONE, 0);
            uint16_t nhi = emit_node(OP_SUB, FLAG_PURE, 0,
                                     emit_node(OP_SUB, FLAG_PURE, 0, zero, hi, WIRE_NONE, 0),
                                     borrow, WIRE_NONE, 0);
            lo = emit_node(OP_MUX, FLAG_PURE, 0, nlo, lo, neg, 0);
            hi = emit_node(OP_MUX, FLAG_PURE, 0, nhi, hi, neg, 0);
        }
        uint16_t d = emit_node(OP_FADD, FLAG_PURE | FLAG_FLOAT, 0,
                               emit_node(OP_FMUL, FLAG_PURE | FLAG_FLOAT, 0,
                                         emit_node(OP_UTOF, FLAG_PURE | FLAG_FLOAT, 0, hi, WIRE_NONE, WIRE_NONE, 0),
                                         scale, WIRE_NONE, 0),
                               emit_node(OP_UTOF, FLAG_PURE | FLAG_FLOAT, 0, lo, WIRE_NONE, WIRE_NONE, 0),
                               WIRE_NONE, 0);
        if (!ty_is_unsigned(from)) {
            uint16_t nd = emit_node(OP_FNEG, FLAG_PURE | FLAG_FLOAT, 0, d, WIRE_NONE, WIRE_NONE, 0);
            d = emit_node(OP_MUX, FLAG_PURE | FLAG_FLOAT, 0, nd, d, neg, 0);
        }
        return ty_is_f32(to) ? coerce_wire(d, make_type(TY_F64), to) : d;
    }
}
/* High 64 bits of the unsigned 64x64 product, via 32-bit halves. */
static uint16_t i128_mulhi64(uint16_t a, uint16_t b) {
    uint16_t mask = emit_const_int(0xFFFFFFFFLL);
    uint16_t a0 = emit_node(OP_AND, FLAG_PURE, 0, a, mask, WIRE_NONE, 0);
    uint16_t a1 = emit_node(OP_LSR_IMM, FLAG_PURE, 32, a, WIRE_NONE, WIRE_NONE, 0);
    uint16_t b0 = emit_node(OP_AND, FLAG_PURE, 0, b, mask, WIRE_NONE, 0);
    uint16_t b1 = emit_node(OP_LSR_IMM, FLAG_PURE, 32, b, WIRE_NONE, WIRE_NONE, 0);
    uint16_t p0 = emit_node(OP_MUL, FLAG_PURE, 0, a0, b0, WIRE_NONE, 0);
    uint16_t p1 = emit_node(OP_MUL, FLAG_PURE, 0, a0, b1, WIRE_NONE, 0);
    uint16_t p2 = emit_node(OP_MUL, FLAG_PURE, 0, a1, b0, WIRE_NONE, 0);
    uint16_t p3 = emit_node(OP_MUL, FLAG_PURE, 0, a1, b1, WIRE_NONE, 0);
    uint16_t t = emit_node(OP_ADD, FLAG_PURE, 0,
                   emit_node(OP_ADD, FLAG_PURE, 0,
                             emit_node(OP_LSR_IMM, FLAG_PURE, 32, p0, WIRE_NONE, WIRE_NONE, 0),
                             emit_node(OP_AND, FLAG_PURE, 0, p1, mask, WIRE_NONE, 0), WIRE_NONE, 0),
                   emit_node(OP_AND, FLAG_PURE, 0, p2, mask, WIRE_NONE, 0), WIRE_NONE, 0);
    return emit_node(OP_ADD, FLAG_PURE, 0,
           emit_node(OP_ADD, FLAG_PURE, 0,
                     emit_node(OP_ADD, FLAG_PURE, 0, p3,
                               emit_node(OP_LSR_IMM, FLAG_PURE, 32, p1, WIRE_NONE, WIRE_NONE, 0), WIRE_NONE, 0),
                     emit_node(OP_LSR_IMM, FLAG_PURE, 32, p2, WIRE_NONE, WIRE_NONE, 0), WIRE_NONE, 0),
           emit_node(OP_LSR_IMM, FLAG_PURE, 32, t, WIRE_NONE, WIRE_NONE, 0), WIRE_NONE, 0);
}

static ExprVal int128_binary(uint16_t op, ExprVal lhs, ExprVal rhs) {
    bool uns = ty_is_unsigned(lhs.type) || ty_is_unsigned(rhs.type);
    CType wt = make_type(uns ? TY_U128 : TY_I128);
    if (op == TOK_SLASH || op == TOK_PERCENT) {
        const char *sym = uns ? (op == TOK_SLASH ? "__udivti3" : "__umodti3")
                              : (op == TOK_SLASH ? "__divti3" : "__modti3");
        ExprVal args[] = {{coerce_wire(lhs.wire, lhs.type, wt), wt},
                          {coerce_wire(rhs.wire, rhs.type, wt), wt}};
        return (ExprVal){typed_libcall(sym, wt, args, 2), wt};
    }
    if (op == TOK_LSHIFT || op == TOK_RSHIFT) {
        CType lt = make_type(ty_is_unsigned(lhs.type) ? TY_U128 : TY_I128);
        uint16_t a = coerce_wire(lhs.wire, lhs.type, lt);
        uint16_t alo = i128_ld(a, i128_lo_off()), ahi = i128_ld(a, i128_hi_off());
        uint16_t s = coerce_wire(rhs.wire, rhs.type, make_type(TY_U64));
        uint16_t smod = emit_node(OP_AND, FLAG_PURE, 0, s, emit_const_int(63), WIRE_NONE, 0);
        uint16_t ge64 = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, s, emit_const_int(64), WIRE_NONE, 0);
        uint16_t ge128 = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, s, emit_const_int(128), WIRE_NONE, 0);
        uint16_t zero = emit_const_int(0);
        uint16_t lo, hi;
        if (op == TOK_LSHIFT) {
            uint16_t lo_sh = emit_node(OP_SHL, FLAG_PURE, 0, alo, smod, WIRE_NONE, 0);
            uint16_t hi_sh = emit_node(OP_SHL, FLAG_PURE, 0, ahi, smod, WIRE_NONE, 0);
            uint16_t cross = emit_node(OP_LSR, FLAG_PURE, 0, alo,
                                       emit_node(OP_SUB, FLAG_PURE, 0, emit_const_int(64), smod, WIRE_NONE, 0),
                                       WIRE_NONE, 0);
            uint16_t smod0 = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, smod, WIRE_NONE, WIRE_NONE, 0);
            cross = emit_node(OP_MUX, FLAG_PURE, 0, zero, cross, smod0, 0);
            uint16_t hi_mid = emit_node(OP_OR, FLAG_PURE, 0, hi_sh, cross, WIRE_NONE, 0);
            lo = emit_node(OP_MUX, FLAG_PURE, 0, zero, lo_sh, ge64, 0);
            hi = emit_node(OP_MUX, FLAG_PURE, 0,
                           zero,
                           emit_node(OP_MUX, FLAG_PURE, 0, lo_sh, hi_mid, ge64, 0),
                           ge128, 0);
        } else {
            bool arith = !ty_is_unsigned(lhs.type);
            uint16_t hi_sh = emit_node(arith ? OP_ASR : OP_LSR, FLAG_PURE, 0, ahi, smod, WIRE_NONE, 0);
            uint16_t cross = emit_node(OP_SHL, FLAG_PURE, 0, ahi,
                                       emit_node(OP_SUB, FLAG_PURE, 0, emit_const_int(64), smod, WIRE_NONE, 0),
                                       WIRE_NONE, 0);
            uint16_t smod0 = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ, smod, WIRE_NONE, WIRE_NONE, 0);
            cross = emit_node(OP_MUX, FLAG_PURE, 0, zero, cross, smod0, 0);
            uint16_t lo_mid = emit_node(OP_OR, FLAG_PURE, 0,
                                        emit_node(OP_LSR, FLAG_PURE, 0, alo, smod, WIRE_NONE, 0),
                                        cross, WIRE_NONE, 0);
            uint16_t fill = arith ? emit_node(OP_ASR_IMM, FLAG_PURE, 63, ahi, WIRE_NONE, WIRE_NONE, 0) : zero;
            lo = emit_node(OP_MUX, FLAG_PURE, 0,
                           fill,
                           emit_node(OP_MUX, FLAG_PURE, 0, hi_sh, lo_mid, ge64, 0),
                           ge128, 0);
            hi = emit_node(OP_MUX, FLAG_PURE, 0,
                           fill,
                           emit_node(OP_MUX, FLAG_PURE, 0, fill, hi_sh, ge64, 0),
                           ge128, 0);
        }
        (void)zero;
        return (ExprVal){i128_make(lo, hi, lt), lt};
    }
    uint16_t a = coerce_wire(lhs.wire, lhs.type, wt);
    uint16_t b = coerce_wire(rhs.wire, rhs.type, wt);
    uint16_t alo = i128_ld(a, i128_lo_off()), ahi = i128_ld(a, i128_hi_off());
    uint16_t blo = i128_ld(b, i128_lo_off()), bhi = i128_ld(b, i128_hi_off());
    switch (op) {
    case TOK_PLUS: {
        uint16_t lo = emit_node(OP_ADD, FLAG_PURE, 0, alo, blo, WIRE_NONE, 0);
        uint16_t hi = emit_node(OP_ADD, FLAG_PURE, 0,
                                emit_node(OP_ADD, FLAG_PURE, 0, ahi, bhi, WIRE_NONE, 0),
                                emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, lo, alo, WIRE_NONE, 0),
                                WIRE_NONE, 0);
        return (ExprVal){i128_make(lo, hi, wt), wt};
    }
    case TOK_MINUS: {
        uint16_t lo = emit_node(OP_SUB, FLAG_PURE, 0, alo, blo, WIRE_NONE, 0);
        uint16_t hi = emit_node(OP_SUB, FLAG_PURE, 0,
                                emit_node(OP_SUB, FLAG_PURE, 0, ahi, bhi, WIRE_NONE, 0),
                                emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, alo, blo, WIRE_NONE, 0),
                                WIRE_NONE, 0);
        return (ExprVal){i128_make(lo, hi, wt), wt};
    }
    case TOK_STAR: {
        uint16_t lo = emit_node(OP_MUL, FLAG_PURE, 0, alo, blo, WIRE_NONE, 0);
        uint16_t hi = emit_node(OP_ADD, FLAG_PURE, 0,
                                emit_node(OP_ADD, FLAG_PURE, 0,
                                          i128_mulhi64(alo, blo),
                                          emit_node(OP_MUL, FLAG_PURE, 0, alo, bhi, WIRE_NONE, 0), WIRE_NONE, 0),
                                emit_node(OP_MUL, FLAG_PURE, 0, ahi, blo, WIRE_NONE, 0), WIRE_NONE, 0);
        return (ExprVal){i128_make(lo, hi, wt), wt};
    }
    case TOK_AMP: case TOK_PIPE: case TOK_CARET: {
        uint8_t opc = op == TOK_AMP ? OP_AND : op == TOK_PIPE ? OP_OR : OP_XOR;
        return (ExprVal){i128_make(emit_node(opc, FLAG_PURE, 0, alo, blo, WIRE_NONE, 0),
                                   emit_node(opc, FLAG_PURE, 0, ahi, bhi, WIRE_NONE, 0), wt), wt};
    }
    case TOK_EQ: case TOK_NE: case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE: {
        uint16_t eq_hi = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ahi, bhi, WIRE_NONE, 0);
        uint16_t eq_lo = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, alo, blo, WIRE_NONE, 0);
        uint16_t eq = emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, eq_hi, eq_lo, WIRE_NONE, 0);
        uint16_t lt_hi = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, uns ? CC_LO : CC_LT, ahi, bhi, WIRE_NONE, 0);
        uint16_t lt_lo = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, alo, blo, WIRE_NONE, 0);
        uint16_t lt = emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, lt_hi,
                                emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, eq_hi, lt_lo, WIRE_NONE, 0),
                                WIRE_NONE, 0);
        uint16_t r;
        switch (op) {
        case TOK_EQ: r = eq; break;
        case TOK_NE: r = emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, eq, WIRE_NONE, WIRE_NONE, 0); break;
        case TOK_LT: r = lt; break;
        case TOK_LE: r = emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, lt, eq, WIRE_NONE, 0); break;
        case TOK_GT: r = emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0,
                                   emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, lt, eq, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, 0); break;
        default: /* GE: !LT */ r = emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, lt, WIRE_NONE, WIRE_NONE, 0); break;
        }
        return (ExprVal){r, make_type(TY_I32)};
    }
    default:
        cf_die((int)cur_line(), "invalid __int128 operator");
        return (ExprVal){WIRE_NONE, wt};
    }
}

static ExprVal quad_binary(uint16_t op, ExprVal lhs, ExprVal rhs) {
    CType type = make_type(TY_F128);
    if (cf_uses_x87_quad()) {
        uint16_t a = coerce_wire(lhs.wire, lhs.type, type);
        uint16_t b = coerce_wire(rhs.wire, rhs.type, type);
        uint8_t sub;
        switch (op) {
        case TOK_PLUS:  sub = X87_ADD; break;
        case TOK_MINUS: sub = X87_SUB; break;
        case TOK_STAR:  sub = X87_MUL; break;
        case TOK_SLASH: sub = X87_DIV; break;
        case TOK_EQ:    sub = X87_CMP_EQ; break;
        case TOK_NE:    sub = X87_CMP_NE; break;
        case TOK_LT:    sub = X87_CMP_LT; break;
        case TOK_LE:    sub = X87_CMP_LE; break;
        case TOK_GT:    sub = X87_CMP_GT; break;
        case TOK_GE:    sub = X87_CMP_GE; break;
        default:
            cf_die((int)cur_line(), "invalid long double operator");
            return (ExprVal){WIRE_NONE, type};
        }
        if (op >= TOK_PLUS && op <= TOK_SLASH) {
            uint16_t slot = quad_result_slot(type);
            /* The node's own result is the address of the slot, so the value's
             * dataflow keeps the write ordered with its later reads. */
            return (ExprVal){x87_node(sub, 0, a, b, slot), type};
        }
        uint16_t r = x87_node(sub, FLAG_PURE | FLAG_BOOL, a, b, WIRE_NONE);
        return (ExprVal){r, make_type(TY_I32)};
    }
    const char *symbol;
    uint8_t comparison = 0;
    switch (op) {
    case TOK_PLUS: symbol = "__addtf3"; break;
    case TOK_MINUS: symbol = "__subtf3"; break;
    case TOK_STAR: symbol = "__multf3"; break;
    case TOK_SLASH: symbol = "__divtf3"; break;
    case TOK_EQ: symbol = "__eqtf2"; comparison = CC_EQ; break;
    case TOK_NE: symbol = "__netf2"; comparison = CC_NE; break;
    case TOK_LT: symbol = "__letf2"; comparison = CC_LT; break;
    case TOK_LE: symbol = "__letf2"; comparison = CC_LE; break;
    case TOK_GT: symbol = "__getf2"; comparison = CC_GT; break;
    case TOK_GE: symbol = "__getf2"; comparison = CC_GE; break;
    default:
        cf_die((int)cur_line(), "invalid long double operator");
        return (ExprVal){WIRE_NONE, type};
    }
    ExprVal args[] = {{coerce_wire(lhs.wire, lhs.type, type), type},
                      {coerce_wire(rhs.wire, rhs.type, type), type}};
    if (op >= TOK_PLUS && op <= TOK_SLASH) {
        return (ExprVal){typed_libcall(symbol, type, args, 2), type};
    }
    CType integer = make_type(TY_I32);
    uint16_t difference = typed_libcall(symbol, integer, args, 2);
    return (ExprVal){emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, comparison,
                               difference, WIRE_NONE, WIRE_NONE, 0), integer};
}

static ExprVal quad_increment(LVal lv, bool subtract, bool updated) {
    ExprVal old = lval_to_rval(lv);
    if (!updated) {
        uint16_t copy = quad_result_slot(old.type);
        emit_struct_copy(copy, old.wire, cf_type_size(old.type));
        old.wire = copy;
    }
    ExprVal one = {emit_const_int(1), make_type(TY_I32)};
    ExprVal value = ty_is_128int(lv.type)
                        ? int128_binary(subtract ? TOK_MINUS : TOK_PLUS, old, one)
                        : quad_binary(subtract ? TOK_MINUS : TOK_PLUS, old, one);
    emit_mem_store(lv, value.wire);
    return updated ? value : old;
}

/* Arguments of the calls being parsed, innermost last.  Nested calls share
 * this array instead of each keeping MAX_CALL_ARGS of them on the stack. */
static ExprVal *s_call_args;
static uint32_t s_call_arg_count, s_call_arg_capacity;

/* Parses `args)` onto s_call_args, from the returned index on. */
static uint32_t parse_call_args(uint32_t line, uint8_t *count) {
    uint32_t base = s_call_arg_count;
    uint8_t nargs = 0;
    if (peek_kind() != TOK_RPAREN) {
        for (;;) {
            if (nargs >= MAX_CALL_ARGS) cf_die((int)line, "too many call arguments (max %d)", MAX_CALL_ARGS);
            ExprVal arg = synth_assign();
            if (s_call_arg_count == s_call_arg_capacity) {
                uint32_t capacity = s_call_arg_capacity ? 2 * s_call_arg_capacity : 64;
                ExprVal *args = realloc(s_call_args, (size_t)capacity * sizeof(*args));
                if (!args) cf_die((int)line, "cannot grow call argument stack");
                s_call_args = args;
                s_call_arg_capacity = capacity;
            }
            s_call_args[s_call_arg_count++] = arg;
            nargs++;
            if (peek_kind() == TOK_COMMA) { cf_token_pos++; continue; }
            break;
        }
    }
    expect_tok(TOK_RPAREN, "')'");
    *count = nargs;
    return base;
}

static CF_NOINLINE ExprVal finish_indirect_call(ExprVal fn_ev, uint32_t line, const ExprVal *args, uint8_t nargs);

static CF_NOINLINE ExprVal synth_indirect_call(ExprVal fn_ev, uint32_t line) {
    expect_tok(TOK_LPAREN, "'('");
    if (fn_ev.type.fn_sig == 0) {
        cf_die((int)line, "called object is not a function or function pointer");
    }
    uint8_t nargs;
    uint32_t base = parse_call_args(line, &nargs);
    ExprVal result = finish_indirect_call(fn_ev, line, nargs ? s_call_args + base : NULL, nargs);
    s_call_arg_count = base;
    return result;
}

static CF_NOINLINE ExprVal finish_indirect_call(ExprVal fn_ev, uint32_t line, const ExprVal *args, uint8_t nargs) {
    const FnSig *sig = &g_cf.fn_sigs[fn_ev.type.fn_sig - 1];
    check_call_arity((int)line, CF_STR_LIT("indirect call"), (unsigned)nargs,
                     sig->num_params, sig->is_variadic != 0, sig->no_prototype != 0);
    uint16_t coerced[MAX_CALL_ARGS];
    CType    ptys[MAX_CALL_ARGS];
    bool     is_vas[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < nargs; i++) {
        is_vas[i] = sig->is_variadic && (i >= sig->num_params);
        if (!is_vas[i] && i < sig->num_params) {
            ptys[i] = g_cf.param_types[sig->param_offset + i];
        } else {
            ptys[i] = variadic_arg_type(args[i].type);
        }
        coerced[i] = external_arg(args[i], ptys[i]);
        if (sig->is_variadic && variadic_core_arg_wanted(i, sig->num_params))
            arm32_variadic_core_arg(&ptys[i], &coerced[i]);
    }
#ifdef CF_EMBED
    if (embed_abi_wanted(sig->ret_type, ptys, (uint8_t)nargs))
        return embed_abi_call(CF_ABI_TARGET_INDIRECT, 0, fn_ev.wire, sig->ret_type, ptys, coerced, (uint8_t)nargs,
                              sig->is_variadic ? sig->num_params : (uint8_t)nargs, sig->is_variadic, line);
#endif
    uint16_t result = call_result_slot(sig->ret_type);
    uint16_t wide = wide_result_slot(sig->ret_type);
    uint16_t slot = result != WIRE_NONE ? result : wide;
    uint8_t int_idx = 0, fp_idx = 0;
    uint16_t vararg_cnt = 0;
    bool in_gprs = variadic_args_in_gprs(sig->is_variadic);
    for (uint8_t i = 0; i < nargs; i++) {
        uint16_t an = emit_typed_arg(ptys[i], coerced[i], &int_idx, in_gprs ? &int_idx : &fp_idx);
        g_cf.nodes[an].next = is_vas[i] ? vararg_cnt++ : in_gprs ? ARG_NAMED_IN_GPR : 0xFFFFu;
    }
    uint8_t rfl = type_wire_flags(sig->ret_type);
    uint16_t call_w = emit_node(OP_CALL_IND, rfl, (uint8_t)nargs,
                                fn_ev.wire, WIRE_NONE, slot, 0);
    g_cf.nodes[call_w].next = vararg_cnt;
    /* imm: declared return kind (0 void, 1 int/ptr, 2 f64, 3 f32). Backends
     * that need an exact callee signature (Wasm call_indirect) use it; the
     * fixed-register backends ignore it. */
    g_cf.nodes[call_w].imm = g_cf.target_arch == ARCH_X86 && ty_is_quad(sig->ret_type) ? 12
                           : wide != WIRE_NONE ? 8
                           : (sig->ret_type.base == TY_VOID) ? 0
                           : ty_is_f32(sig->ret_type) ? 3
                           : ty_is_float(sig->ret_type) ? 2 : 1;
    /* LLVM indirect calls need the exact integer widths and pointer types. */
    if (g_cf.target_arch == ARCH_LLVM)
        g_cf.nodes[call_w].imm |= (int32_t)fn_ev.type.fn_sig << 8;
#ifndef CF_EMBED
    /* x86-64: mark the r10 caller-buffer struct return for the backend. */
    if (g_cf.target_arch == ARCH_X64 && ty_is_struct(sig->ret_type))
        g_cf.nodes[call_w].imm |= (int32_t)(1 << 28);
#endif
    /* A wide integer result is an address.  On IA-32 the call writes the pair to
     * the hidden result slot and leaves nothing in a register, so the slot is
     * the value; elsewhere the call's own result wire already carries it. */
    ExprVal r = { ((g_cf.target_arch == ARCH_X86 || cf_target_int16()) && wide != WIRE_NONE) ? wide
                   : result != WIRE_NONE ? result : normalize_incoming(call_w, sig->ret_type), sig->ret_type };
    return r;
}

static bool is_assign_op(uint16_t k) {
    return k == TOK_ASSIGN || (k >= TOK_PLUSEQ && k <= TOK_RSHIFTEQ);
}

static ExprVal synth_postfix(LVal *out_lv, bool for_assignment);
static ExprVal synth_generic(void);
static ExprVal synth_generic_lv(LVal *out_lv);
static ExprVal synth_postfix_tail(LVal *out_lv, LVal lv, ExprVal ev, bool for_assignment);
static LVal synth_compound_literal(CType type);

static LVal function_name_literal(void) {
    uint32_t len = (uint32_t)strlen(s_cur_core->name) + 1;
    uint32_t *saved = &s_cur_core->name_literal;
    if (!*saved) *saved = cf_c_store_text(s_cur_core->name, len) + 1;
    uint16_t addr = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                              (int32_t)(*saved - 1));
    CType array = make_type(cf_char_is_unsigned() ? TY_U8 : TY_I8);
    cf_decl_apply_dims(&array, len);
    return (LVal){LV_MEM, 0, addr, WIRE_NONE, 0, 0, array};
}

/* Index of the closing token, or zero for an unbalanced group. */
static uint32_t paren_group_close(uint32_t start) {
    unsigned depth = 1;
    for (uint32_t i = start + 1; i < g_cf.tok_count; i++) {
        uint16_t kind = g_cf.tokens[i].kind;
        if (kind == TOK_LPAREN) depth++;
        else if (kind == TOK_RPAREN && --depth == 0) return i;
    }
    return 0;
}

static bool is_compound_literal(uint32_t pos) {
    if (g_cf.tokens[pos].kind != TOK_LPAREN || !cf_is_type_start(pos + 1)) return false;
    uint32_t close = paren_group_close(pos);
    return close && g_cf.tokens[close + 1].kind == TOK_LBRACE;
}

/* Redundant grouping around a compound literal: ((T){...}). */
static bool is_grouped_compound_literal(uint32_t pos) {
    while (g_cf.tokens[pos].kind == TOK_LPAREN && g_cf.tokens[pos + 1].kind == TOK_LPAREN &&
           !cf_is_type_start(pos + 1))
        pos++;
    return is_compound_literal(pos);
}

/* Recognize the grouped postfix chains for which the caller needs an lvalue.
 * Subscripts and grouped bases can contain arbitrary expressions. */
static bool paren_group_is_lvalue(uint32_t lp) {
    CF_CHECK_STACK();
    uint32_t p = lp + 1;
    if (p >= g_cf.tok_count || cf_is_type_start(p)) return false;
    bool dereference = g_cf.tokens[p].kind == TOK_STAR;
    while (g_cf.tokens[p].kind == TOK_STAR) p++;
    while (dereference && g_cf.tokens[p].kind == TOK_LPAREN && cf_is_type_start(p + 1)) {
        uint32_t close = paren_group_close(p);
        if (!close) return false;
        p = close + 1;
    }
    /* `&(x)` / `*(cast)&x`: a unary & before the operand keeps it an lvalue. */
    if (g_cf.tokens[p].kind == TOK_AMP) p++;
    bool lvalue;
    if (g_cf.tokens[p].kind == TOK_IDENT || is_string_token(&g_cf.tokens[p])) {
        lvalue = true;
        p++;
    } else if (g_cf.tokens[p].kind == TOK_LPAREN) {
        uint32_t close = paren_group_close(p);
        if (!close) return false;
        bool cast = cf_is_type_start(p + 1) && g_cf.tokens[close + 1].kind != TOK_LBRACE;
        if (cast && !dereference) return false;
        lvalue = !cast && (dereference || paren_group_is_lvalue(p));
        p = close + 1;
    } else {
        return false;
    }
    while (p < g_cf.tok_count) {
        uint16_t k = g_cf.tokens[p++].kind;
        if (k == TOK_RPAREN) return lvalue || dereference;
        if (k == TOK_INC || k == TOK_DEC) {
            /* Postfix on the operand: `*buf++` stays a deref lvalue, a
             * plain `(x++)` group is an rvalue. */
            if (!dereference) lvalue = false;
        } else if (k == TOK_DOT || k == TOK_ARROW) {
            if (g_cf.tokens[p++].kind != TOK_IDENT) return false;
            lvalue = true;
        } else if (k == TOK_LPAREN) {
            uint32_t close = paren_group_close(p - 1);
            if (!close) return false;
            p = close + 1;
            lvalue = false;
        } else if (k == TOK_LBRACK) {
            unsigned depth = 1;
            while (p < g_cf.tok_count && depth) {
                k = g_cf.tokens[p++].kind;
                if (k == TOK_LBRACK) depth++;
                else if (k == TOK_RBRACK) depth--;
            }
            lvalue = true;
        } else {
            return false;
        }
    }
    return false;
}

/* Parse `( <postfix chain> )` and return its value, reporting the lvalue when
 * the group really is one (out_lv->kind stays LV_NONE otherwise).  The caller
 * checks paren_group_is_lvalue() first, so this never re-parses.
 *
 * The dereference case has to mirror what the ordinary `*` operator does rather
 * than invent a memory lvalue: `(*fp)` on a function pointer is still a function
 * designator (C99 6.3.2.3), and for struct/array operands `*p` yields the
 * *address*, not a load.  Fabricating an LV_MEM there emitted a wild load
 * (SIGBUS on tests/programs/13) and an extra address node elsewhere. */
static ExprVal synth_paren_lvalue(LVal *out_lv) {
    expect_tok(TOK_LPAREN, "'('");
    out_lv->kind     = LV_NONE;
    out_lv->idx_wire = WIRE_NONE;

    ExprVal ev;
    if (peek_kind() == TOK_STAR) {
        cf_token_pos++;
        ExprVal p = synth_unary(NULL);
        CType dt = cf_deref_type(p.type);
        if (p.type.fn_sig > 0 && p.type.ptr_depth == 1 && !p.type.is_array) {
            ev = p;                                  /* (*fp) == fp */
        } else {
            out_lv->kind      = LV_MEM;
            out_lv->addr_wire = p.wire;
            out_lv->idx_wire  = WIRE_NONE;
            out_lv->offset    = 0;
            out_lv->scale     = 0;
            out_lv->type      = dt;
            ev.wire = WIRE_NONE;
            ev.type = dt;
        }
    } else if (peek_kind() == TOK_AMP || peek_kind() == TOK_PLUS || peek_kind() == TOK_MINUS ||
               peek_kind() == TOK_BANG || peek_kind() == TOK_TILDE || peek_kind() == TOK_INC ||
               peek_kind() == TOK_DEC || peek_kind() == TOK_KW_SIZEOF ||
               peek_kind() == TOK_KW_ALIGNOF ||
               tok_is_ident_eq(cur_tok(), CF_STR_LIT("__extension__"))) {
        /* `(&x)`, `(-x)`, ...: unary-led content is not a postfix primary. */
        ev = synth_unary(out_lv);
    } else {
        ev = synth_postfix(out_lv, false);
    }

    expect_tok(TOK_RPAREN, "')'");
    return ev;
}

static ExprVal synth_binary_op(uint16_t op, ExprVal lhs, ExprVal rhs);
static uint16_t compound_to_binop(uint16_t op);
#include "frontend/objc/expr.inc"

static ExprVal synth_postfix(LVal *out_lv, bool for_assignment) {
    CF_CHECK_STACK();
    if (out_lv) out_lv->kind = LV_NONE;
    Token *t = cur_tok();
    ExprVal ev = { WIRE_NONE, cf_int_type(false) };
    LVal lv;
    memset(&lv, 0, sizeof(lv));
    lv.kind = LV_NONE;
    lv.idx_wire = WIRE_NONE;

    if (g_cf.objc_mode && (t->kind == TOK_LBRACK || t->kind == TOK_OBJC_AT)) {
        ev = objc_expression();
    } else if (t->kind == TOK_INT) {
        cf_token_pos++;
        ev.wire = emit_const_int(t->val);
        ev.type = int_literal_type(t);
        if (ty_is_wide_int(ev.type)) ev.wire = wide_from_const((uint64_t)t->val);
    } else if (t->kind == TOK_CHAR) {
        cf_token_pos++;
        ev.wire = emit_const_int(t->val);
        ev.type = char_literal_type(t);
    } else if (t->kind == TOK_KW_TRUE) {
        cf_token_pos++;
        ev.wire = emit_const_int(1);
        ev.type = make_type(TY_BOOL);
    } else if (t->kind == TOK_KW_FALSE) {
        cf_token_pos++;
        ev.wire = emit_const_int(0);
        ev.type = make_type(TY_BOOL);
    } else if (t->kind == TOK_KW_NULL) {
        cf_token_pos++;
        ev.wire = emit_const_int(0);
        ev.type = cf_ptr_to(make_type(TY_VOID));
    } else if (t->kind == TOK_FLOAT) {
        cf_token_pos++;
        if (t->len == TOKEN_FLOAT128) {
            ev.wire = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)t->val);
            ev.type = make_type(TY_F128);
        } else if (t->len == 1) {
            double dv = 0.0;
            memcpy(&dv, &t->val, 8);
            ev.wire = emit_const_f32((float)dv);
            ev.type = make_type(TY_F32);
        } else {
            ev.wire = emit_const_f64(t->val);
            ev.type = t->len == TOKEN_FLOAT_LONG_DOUBLE ? long_double_type() : make_type(TY_F64);
        }
    } else if (t->kind == TOK_IMAG) {
        cf_token_pos++;
        CType elem;
        uint16_t im;
        if (t->len == TOKEN_FLOAT128) {
            elem = make_type(TY_F128);
            im = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)t->val);
        } else if (t->len == 1) {
            double dv = 0.0;
            memcpy(&dv, &t->val, 8);
            elem = make_type(TY_F32);
            im = emit_const_f32((float)dv);
        } else {
            elem = t->len == TOKEN_FLOAT_LONG_DOUBLE ? long_double_type() : make_type(TY_F64);
            im = emit_const_f64(t->val);
        }
        CType ctype = cf_complex_type(elem);
        ev.wire = complex_make(ctype, complex_zero(elem), im);
        ev.type = ctype;
    } else if (is_string_token(t)) {
        cf_token_pos++;
        uint16_t wire = emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                  (int32_t)string_pool_offset(t));
        CType type = string_element_type(t);
        cf_decl_apply_dims(&type, (uint32_t)t->len + 1);
        lv = (LVal){LV_MEM, 0, wire, WIRE_NONE, 0, 0, type};
    } else if (t->kind == TOK_LPAREN) {
        /* Calls and subscripts use the value of a grouped base. A direct
         * member access can still need its address for an assignment. */
        uint32_t close = paren_group_close(cf_token_pos);
        uint16_t next = close ? g_cf.tokens[close + 1].kind : TOK_EOF;
        if (g_cf.tokens[cf_token_pos + 1].kind == TOK_LBRACE) {
            cf_token_pos++;
            synth_block(&ev);
            expect_tok(TOK_RPAREN, "')' after statement expression");
            if (ev.wire == WIRE_NONE) ev.wire = emit_const_int(0);
        } else if (next == TOK_LBRACE && cf_is_type_start(cf_token_pos + 1)) {
            cf_token_pos++;
            CType type = cf_parse_type_name();
            expect_tok(TOK_RPAREN, "')' before compound literal initializer");
            lv = synth_compound_literal(type);
        } else if (close && (next == TOK_INC || next == TOK_DEC ||
                   (out_lv && (!for_assignment || is_assign_op(next) || next == TOK_DOT))) &&
                   paren_group_is_lvalue(cf_token_pos)) {
            ev = synth_paren_lvalue(&lv);
        } else {
            cf_token_pos++;
            ev = synth_expr();
            expect_tok(TOK_RPAREN, "')'");
        }
    } else if (t->kind == TOK_IDENT) {
        CfStr name = tok_name(t);
        uint32_t line = t->line;
        cf_token_pos++;

        int li = cf_synth_find_local(name);
        uint32_t bucket = li < 0 ? cf_str_hash(name) & (SYM_HASH_BUCKETS - 1) : 0;
        int gi = li < 0 ? find_symbol_in_bucket(SYM_GLOBAL, name, bucket) : -1;
        /* An `extern` *variable* of function-pointer type is not a function:
         * `colfunc()` must load the pointer and call through it (indirect),
         * not emit a direct call to the symbol.  In link mode the symbol
         * exists as a data symbol, so a direct call would jump into .data. */
        int xe = li < 0 && gi < 0 ? find_symbol_in_bucket(SYM_EXTERN, name, bucket) : -1;
        bool name_is_extern_var = (xe >= 0 && g_cf.externs[xe].is_var);
        if (li < 0 && gi < 0 && xe < 0 && s_cur_core_id >= 0 &&
            (cf_str_eq(name, CF_STR_LIT("__func__")) || cf_str_eq(name, CF_STR_LIT("__FUNCTION__")))) {
            lv = function_name_literal();
        } else if (peek_kind() == TOK_LPAREN && li < 0 && gi < 0 && !name_is_extern_var) {
            if (cf_str_eq(name, CF_STR_LIT("_Generic"))) ev = synth_generic();
            else ev = synth_call_by_name(name, line, bucket);
        } else {
            if (li >= 0) {
                LocalVar *v = &s_locals[li];
                if (v->global_idx >= 0) {
                    GlobalVar *g = &g_cf.globals[v->global_idx];
                    lv.kind      = LV_MEM;
                    lv.addr_wire = g->thread_local
                        ? emit_node(OP_TLS_ADDR, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                    v->global_idx)
                        : emit_node(OP_GLOB_ADDR, FLAG_PURE, 0,
                                    WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)g->data_off);
                    lv.idx_wire  = WIRE_NONE;
                    lv.offset    = 0;
                    lv.scale     = 0;
                    lv.type      = g->type;
                } else if (v->on_stack) {
                    lv.kind      = LV_MEM;
                    lv.addr_wire = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                             WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)v->stack_off);
                    lv.idx_wire  = WIRE_NONE;
                    lv.offset    = 0;
                    lv.scale     = 0;
                    lv.type      = v->type;
                } else if (v->asm_reg >= 0) {
                    lv.kind = LV_REGASM;
                    lv.slot = v->asm_reg;
                    lv.type = v->type;
                } else {
                    lv.kind = LV_FLOP;
                    lv.slot = v->slot;
                    lv.type = v->type;
                }
            } else if (gi >= 0) {
                GlobalVar *g = &g_cf.globals[gi];
                if (g->asm_reg) {
                    lv.kind = LV_REGASM;
                    lv.slot = g->asm_reg - 1;
                    lv.type = g->type;
                    lv.idx_wire = WIRE_NONE;
                    lv.offset = 0;
                    lv.scale = 0;
                } else {
                    lv.kind      = LV_MEM;
                    lv.addr_wire = g->thread_local
                        ? emit_node(OP_TLS_ADDR, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, gi)
                        : emit_node(OP_GLOB_ADDR, FLAG_PURE, 0,
                                    WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)g->data_off);
                    lv.idx_wire  = WIRE_NONE;
                    lv.offset    = 0;
                    lv.scale     = 0;
                    lv.type      = g->type;
                }
            } else {
                int ei = find_symbol_in_bucket(SYM_ENUM, name, bucket);
                if (ei >= 0) {
                    ev.wire = emit_const_int(s_enum_values[ei]);
                    ev.type = cf_int_type(false);
                } else {
                    int cid = find_symbol_in_bucket(SYM_CORE, name, bucket);
                    if (cid >= 0) {
#ifndef CF_EMBED
                        if (CF_DEBUG && CF_DEBUG->analysis)
                            cf_analysis_occurrence((unsigned)cid, (unsigned)(t - g_cf.tokens), false);
#endif
                        ev.wire = emit_node(OP_CORE_ADDR, FLAG_PURE, 0,
                                            WIRE_NONE, WIRE_NONE, WIRE_NONE, cid);
                        ev.type = fn_ptr_type_for_core(cid);
                    } else {
                        int xid = xe;
                        if (xid >= 0 && g_cf.externs[xid].is_var && g_cf.externs[xid].asm_reg) {
                            lv.kind = LV_REGASM;
                            lv.slot = g_cf.externs[xid].asm_reg - 1;
                            lv.type = g_cf.externs[xid].ret_type;
                            lv.idx_wire = WIRE_NONE;
                            lv.offset = 0;
                            lv.scale = 0;
                        } else if (xid >= 0 && g_cf.externs[xid].is_var) {
                            /* extern object: its address comes from dlsym, and
                             * it is a real lvalue, so `x = 1` works too. */
                            CType vt = g_cf.externs[xid].ret_type;
                            lv.kind      = LV_MEM;
                            lv.addr_wire = g_cf.externs[xid].thread_local
                                ? emit_node(OP_TLS_ADDR, 0, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, xid)
                                : emit_node(OP_CORE_ADDR, FLAG_PURE, 1,
                                            WIRE_NONE, WIRE_NONE, WIRE_NONE, xid);
                            lv.idx_wire  = WIRE_NONE;
                            lv.offset    = 0;
                            lv.scale     = 0;
                            lv.type      = vt;
                        } else if (xid >= 0) {
                            ev.wire = emit_node(OP_CORE_ADDR, FLAG_PURE, 1,
                                                WIRE_NONE, WIRE_NONE, WIRE_NONE, xid);
                            ev.type = fn_ptr_type_for_extern(xid);
                        } else {
                            cf_die((int)line, "undeclared identifier '%.*s'", CF_STR_FMT(name));
                        }
                    }
                }
            }
        }
    } else {
    }

    return synth_postfix_tail(out_lv, lv, ev, for_assignment);
}

static ExprVal synth_postfix_tail(LVal *out_lv, LVal lv, ExprVal ev, bool for_assignment) {
    for (;;) {
        uint16_t k = peek_kind();
        if (k == TOK_LBRACK) {
            cf_token_pos++;
            ExprVal base_ev = (lv.kind != LV_NONE) ? lval_to_rval(lv) : ev;
            if (!ty_is_ptr_or_arr(base_ev.type)) {
                cf_die((int)cur_line(), "subscripted value is not a pointer or array");
            }
            CType elem_ty = cf_deref_type(base_ev.type);
            ExprVal idx_ev = synth_expr();
            expect_tok(TOK_RBRACK, "']'");
            if (g_cf.objc_mode && base_ev.type.base == TY_VOID && base_ev.type.ptr_depth == 1) {
                bool keyed = idx_ev.type.ptr_depth != 0;
                bool write = peek_kind() == TOK_ASSIGN;
                const char *sel = write ? (keyed ? "setObject:forKeyedSubscript:" : "setObject:atIndexedSubscript:") :
                                          (keyed ? "objectForKeyedSubscript:" : "objectAtIndexedSubscript:");
                ExprVal args[4] = {base_ev, objc_lookup("sel_registerName", sel), idx_ev, idx_ev};
                if (write) {
                    cf_token_pos++;
                    args[2] = synth_assign();
                    if (!args[2].type.ptr_depth) cf_die(cur_line(), "expected Objective-C object");
                }
                lv.kind = LV_NONE;
                ev = objc_call(cf_objc_dispatch(objc_method(sel, NULL)), args);
                if (write) { ev = args[2]; break; }
                continue;
            }
            uint16_t idx_w = (idx_ev.type.ptr_depth == 0 && !idx_ev.type.is_array &&
                              !ty_is_wide_int(idx_ev.type) &&
                              (idx_ev.type.base == TY_I32 || idx_ev.type.base == TY_I64))
                             ? idx_ev.wire
                             : coerce_wire(idx_ev.wire, idx_ev.type, word_int_type(true));

            uint32_t esz = cf_type_size(elem_ty);
            uint8_t sc = size_to_scale(esz);
            lv.kind   = LV_MEM;
            lv.offset = 0;
            lv.type   = elem_ty;
            if (sc != 0xFF) {
                lv.addr_wire = base_ev.wire;
                lv.idx_wire  = idx_w;
                lv.scale     = sc;
            } else {
                uint16_t sc_c = emit_const_int((int64_t)esz);
                uint16_t boff = emit_node(OP_MUL, FLAG_PURE, 0, idx_w, sc_c, WIRE_NONE, 0);
                lv.addr_wire = emit_node(OP_ADD, FLAG_PURE, 0, base_ev.wire, boff, WIRE_NONE, 0);
                lv.idx_wire  = WIRE_NONE;
                lv.scale     = 0;
            }
            ev.wire = WIRE_NONE;
            continue;
        }
        /* AUDIT[RED] OBJC-08 (source): dot-syntax triggers on ANY C pointer (p.length -> objc_msgSend) */
        if (g_cf.objc_mode && k == TOK_DOT && (lv.kind == LV_NONE ? ev.type : lv.type).ptr_depth) {
            cf_token_pos++;
            ExprVal obj = lv.kind == LV_NONE ? ev : lval_to_rval(lv);
            lv.kind = LV_NONE;
            char name[128], setter[136];
            objc_identifier(name, sizeof(name));
            uint16_t operation = peek_kind();
            bool write = is_assign_op(operation);
            snprintf(setter, sizeof(setter), "set%c%s:", toupper((unsigned char)name[0]), name+1);
            const char *sel = write ? setter : name;
            const CfObjcMethod *method = objc_method(sel, NULL);
            if (!method || strlen(method->arguments) != (unsigned)write)
                cf_die(cur_line(), "unknown Objective-C accessor '%s'", sel);
            ExprVal args[3] = {obj, objc_lookup("sel_registerName", sel)};
            if (write) {
                cf_token_pos++;
                if (operation == TOK_ASSIGN) args[2] = synth_assign();
                else {
                    const CfObjcMethod *getter = objc_method(name, NULL);
                    if (!getter || *getter->arguments || objc_geometry(getter))
                        cf_die(cur_line(), "expected scalar Objective-C getter");
                    ExprVal get[] = {obj, objc_lookup("sel_registerName", name)};
                    ExprVal old = objc_call(cf_objc_dispatch(getter), get);
                    args[2] = synth_binary_op(compound_to_binop(operation), old, synth_assign());
                }
            }
            ev = objc_geometry(method) ? objc_invoke(method, args) : objc_call(cf_objc_dispatch(method), args);
            if (write) { ev = args[2]; break; }
            continue;
        }
        if (k == TOK_DOT || k == TOK_ARROW) {
            cf_token_pos++;
            uint16_t base_addr;
            CType st_ty;
            if (k == TOK_DOT) {
                if (lv.kind == LV_MEM) {
                    base_addr = lval_address(lv);
                    st_ty = lv.type;
                } else {
                    base_addr = ev.wire;
                    st_ty = ev.type;
                }
            } else {
                ExprVal pev = (lv.kind != LV_NONE) ? lval_to_rval(lv) : ev;
                base_addr = pev.wire;
                st_ty = cf_deref_type(pev.type);
            }
            if (!ty_is_struct(st_ty)) {
                cf_die((int)cur_line(), "member access on non-struct type");
            }
            if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected field name");
            CfStr fname = tok_name(cur_tok());
            cf_token_pos++;

            const StructDef *sd = type_record(st_ty);
            RecordMember member = require_field(sd, fname);
            lv = member_lval(member.field, base_addr);
            lv.offset = (int32_t)member.offset;
            if (cf_volatile_qualified(st_ty)) cf_qualify_volatile(&lv.type);
            ev.wire      = WIRE_NONE;
            continue;
        }
        if (k == TOK_INC || k == TOK_DEC) {
            cf_token_pos++;
            if (lv.kind == LV_NONE) cf_die((int)cur_line(), "lvalue required for postfix ++/--");
            if (cf_type_is_complex(lv.type)) {
                ev = complex_increment(lv, k == TOK_DEC, false);
                lv.kind = LV_NONE;
                continue;
            }
            if (atomic_object(lv.type)) {
                ev = atomic_update(lv, (ExprVal){emit_const_int(1), cf_int_type(false)}, k == TOK_DEC, false);
                lv.kind = LV_NONE;
                continue;
            }
            if (ty_is_quad(lv.type) || ty_is_128int(lv.type)) {
                ev = quad_increment(lv, k == TOK_DEC, false);
                lv.kind = LV_NONE;
                continue;
            }
            if (ty_is_wide_int(lv.type)) {
                ev = wide_increment(lv, k == TOK_DEC, false);
                lv.kind = LV_NONE;
                continue;
            }
            ExprVal old_v = lval_to_rval(lv);
            uint16_t next_w;
            if (ty_is_float(lv.type)) {
                uint16_t one = ty_is_f32(lv.type) ? emit_const_f32(1.0f) : emit_const_f64(0x3FF0000000000000LL);
                next_w = emit_node(k == TOK_INC ? OP_FADD : OP_FSUB, FLAG_PURE | type_wire_flags(lv.type),
                                   0, old_v.wire, one, WIRE_NONE, 0);
            } else {
                int64_t step = (lv.type.ptr_depth > 0) ? (int64_t)cf_type_size(cf_deref_type(lv.type)) : 1;
                uint16_t one = emit_const_int(step);
                next_w = emit_node(k == TOK_INC ? OP_ADD : OP_SUB, FLAG_PURE, 0, old_v.wire, one, WIRE_NONE, 0);
                emit_overflow_check(k == TOK_INC ? OP_ADD : OP_SUB, old_v.wire, one, next_w, lv.type);
                if (lv.type.ptr_depth == 0 && lv.type.base != TY_I32 && lv.type.base != TY_I64 && lv.type.base != TY_U64) {
                    /* The addend is a native int, not a 64-bit object.  Coercing
                     * from TY_I64 is wrong where 64-bit integers are lowered as
                     * an address of a pair (IA-32): the result would be
                     * reinterpreted as a pointer to an 8-byte wide value. */
                    next_w = convert_value(next_w, word_int_type(false), lv.type);
                }
            }
            if (lv.kind == LV_FLOP) write_flop((uint16_t)lv.slot, next_w);
            else emit_mem_store(lv, next_w);
            lv.kind = LV_NONE;
            ev = old_v;
            continue;
        }
        if (k == TOK_LPAREN) {
            ExprVal fn_ev = (lv.kind != LV_NONE) ? lval_to_rval(lv) : ev;
            lv.kind = LV_NONE;
            ev = synth_indirect_call(fn_ev, cur_line());
            continue;
        }
        break;
    }

    if (out_lv && lv.kind != LV_NONE && (!for_assignment || is_assign_op(peek_kind()))) {
        *out_lv = lv;
        ev.type = lv.type;
        return ev;
    }
    if (lv.kind != LV_NONE) {
        return lval_to_rval(lv);
    }
    return ev;
}

static LVal synth_operand_lvalue(void) {
    LVal lv;
    if (peek_kind() == TOK_STAR) {
        cf_token_pos++;
        ExprVal pointer = synth_unary(NULL);
        return (LVal){LV_MEM, 0, pointer.wire, WIRE_NONE, 0, 0, cf_deref_type(pointer.type)};
    }
    if (peek_kind() == TOK_AMP) {
        /* `&(&x)->f`: the inner & cancels against the outer postfix chain;
         * the operand lvalue is x itself. */
        cf_token_pos++;
        return synth_operand_lvalue();
    }
    if (peek_kind() == TOK_IDENT && tok_is_ident_eq(cur_tok(), CF_STR_LIT("_Generic"))) {
        LVal glv;
        memset(&glv, 0, sizeof(glv));
        glv.kind = LV_NONE;
        ExprVal g = synth_generic_lv(&glv);
        if (glv.kind == LV_NONE) return glv;
        LVal out;
        memset(&out, 0, sizeof(out));
        out.kind = LV_NONE;
        out.idx_wire = WIRE_NONE;
        {
            /* Arrow wants a pointer-typed base: a dereferenced cast
             * result carries the pointee type with a pointer wire, while
             * a member/variable glv already has the value type. Other
             * postfix (dot/subscript) keeps the lvalue itself. */
            if (peek_kind() == TOK_ARROW) {
                LVal none;
                memset(&none, 0, sizeof(none));
                none.kind = LV_NONE;
                none.idx_wire = WIRE_NONE;
                ExprVal pev = g.type.ptr_depth ? g : (ExprVal){ g.wire, cf_ptr_to(glv.type) };
                synth_postfix_tail(&out, none, pev, false);
            } else {
                synth_postfix_tail(&out, glv, g, false);
            }
        }
        return out.kind != LV_NONE ? out : glv;
    }
    if (peek_kind() == TOK_LPAREN && !is_compound_literal(cf_token_pos) &&
        cf_is_type_start(cf_token_pos + 1)) {
        /* Cast: `&((Item *)p->data)->size`. synth_postfix would read the
         * parenthesized type as a grouping and the type name as a variable,
         * so parse the cast as a unary expression and take the memory
         * lvalue it points at; trailing postfix (`->field`, `[i]`) then
         * applies through the tail. */
        ExprVal ev = synth_unary(NULL);
        if (!ev.type.ptr_depth && !ev.type.fn_sig)
            return (LVal){LV_NONE, 0, WIRE_NONE, WIRE_NONE, 0, 0, ev.type};
        LVal deref = {LV_MEM, 0, ev.wire, WIRE_NONE, 0, 0, cf_deref_type(ev.type)};
        LVal out;
        memset(&out, 0, sizeof(out));
        out.kind = LV_NONE;
        out.idx_wire = WIRE_NONE;
        /* The tail reads the cast value through `ev` (lv stays LV_NONE so
         * `->` dereferences the pointer value, not a loaded pointee). */
        uint32_t after_cast = cf_token_pos;
        /* Only member/call/subscript postfix applies through the tail;
         * ++/-- and assignment operators act on the dereferenced object
         * itself, so hand the bare deref lvalue back for those. */
        if (peek_kind() != TOK_DOT && peek_kind() != TOK_ARROW &&
            peek_kind() != TOK_LBRACK && peek_kind() != TOK_LPAREN)
            return deref;
        LVal none;
        memset(&none, 0, sizeof(none));
        none.kind = LV_NONE;
        none.idx_wire = WIRE_NONE;
        synth_postfix_tail(&out, none, ev, false);
        if (cf_token_pos == after_cast) return deref;
        return out;
    }
    if (peek_kind() == TOK_LPAREN && !is_compound_literal(cf_token_pos) &&
        g_cf.tokens[cf_token_pos + 1].kind != TOK_LBRACE &&
        !cf_is_type_start(cf_token_pos + 1)) {
        /* Parenthesized lvalue: `&(*p)`, `&(x)`, `(*p).field` through grouping.
         * Statement expressions `({ ... })` go through synth_postfix. */
        uint32_t open_tok = cf_token_pos;
        uint32_t save_nodes = g_cf.node_count, save_consts = g_cf.const_count;
        uint32_t saved_vars = save_var_cache();
        uint16_t saved_core_locals = s_cur_core ? s_cur_core->num_locals : 0;
        cf_token_pos++;
        LVal inner = synth_operand_lvalue();
        if (peek_kind() != TOK_RPAREN) {
            /* Inner lvalue parse stopped at a binary operator (e.g.
             * `(p + i)`: the operand is a parenthesized pointer rvalue,
             * and a following `->`/`[]` postfix applies to it, as in
             * `&((p + i)->f)`): rewind, locate the matching close paren,
             * and take the rvalue-reparse path below.  When no postfix
             * follows, that path restores state and returns LV_NONE so
             * speculative probes still reparse as rvalues. */
            uint32_t close_tok = open_tok;
            int depth = 0;
            for (uint32_t p = open_tok; p < g_cf.tok_count; p++) {
                uint16_t tk = g_cf.tokens[p].kind;
                if (tk == TOK_LPAREN || tk == TOK_LBRACK || tk == TOK_LBRACE) depth++;
                else if (tk == TOK_RPAREN || tk == TOK_RBRACK || tk == TOK_RBRACE) {
                    if (--depth == 0) { close_tok = p; break; }
                }
            }
            cf_token_pos = close_tok + 1;
            memset(&inner, 0, sizeof(inner));
            inner.kind = LV_NONE;
            inner.idx_wire = WIRE_NONE;
            goto paren_rvalue_reparse;
        }
        cf_token_pos++;
      paren_rvalue_reparse:
        if (inner.kind == LV_NONE) {
            /* Parenthesized rvalue with no lvalue (function designator
             * `&(fn)`, statement expression `&(stmt-expr)->field`): reparse
             * as an rvalue and expose it through the postfix tail, exactly
             * like the cast branch above. */
            uint32_t after_group = cf_token_pos;
            cf_token_pos = open_tok;
            g_cf.node_count = save_nodes;
            g_cf.const_count = save_consts;
            restore_var_cache(saved_vars);
            if (s_cur_core) s_cur_core->num_locals = saved_core_locals;
            LVal lv2;
            memset(&lv2, 0, sizeof(lv2));
            lv2.kind = LV_NONE;
            lv2.idx_wire = WIRE_NONE;
            ExprVal ev = synth_postfix(&lv2, false);
            if (lv2.kind != LV_NONE) return lv2;
            if (peek_kind() == TOK_RPAREN && cf_token_pos != after_group) cf_token_pos++;
            if ((ev.type.fn_sig || ev.type.ptr_depth) && cf_token_pos == after_group)
                return (LVal){LV_MEM, 0, ev.wire, WIRE_NONE, 0, 0, cf_deref_type(ev.type)};
            cf_token_pos = after_group;
            g_cf.node_count = save_nodes;
            g_cf.const_count = save_consts;
            restore_var_cache(saved_vars);
            if (s_cur_core) s_cur_core->num_locals = saved_core_locals;
            return inner;
        }
        {
            uint16_t pk = peek_kind();
            if (pk != TOK_DOT && pk != TOK_ARROW && pk != TOK_LBRACK &&
                pk != TOK_LPAREN && pk != TOK_INC && pk != TOK_DEC)
                return inner;   /* address only: do not load the pointee */
        }
        LVal out;
        memset(&out, 0, sizeof(out));
        out.kind = LV_NONE;
        out.idx_wire = WIRE_NONE;
        if ((peek_kind() == TOK_ARROW || peek_kind() == TOK_LBRACK) &&
            inner.kind == LV_MEM && !inner.type.ptr_depth && !inner.type.is_array) {
            /* Inner is a dereferenced object (`(cast)ptr`): `->`/`[]` after
             * the group applies to its address, not a loaded pointee. */
            ExprVal pev = { lval_address(inner), cf_ptr_to(inner.type) };
            LVal none;
            memset(&none, 0, sizeof(none));
            none.kind = LV_NONE;
            none.idx_wire = WIRE_NONE;
            synth_postfix_tail(&out, none, pev, false);
        } else if (inner.kind == LV_MEM) {
            /* The tail loads through `inner` itself where it needs a value;
             * passing lval_to_rval(inner) here would emit a spurious load
             * (visible on volatile pointees) for `.`/`->` chains. */
            ExprVal placeholder = { WIRE_NONE, inner.type };
            synth_postfix_tail(&out, inner, placeholder, false);
        } else {
            synth_postfix_tail(&out, inner, lval_to_rval(inner), false);
        }
        return out.kind != LV_NONE ? out : inner;
    }
    synth_postfix(&lv, false);
    return lv;
}

static void write_va_cursor(LVal list, uint16_t value) {
    if (list.kind == LV_FLOP) write_flop((uint16_t)list.slot, value);
    else emit_mem_store(list, value);
}

/* The va_list's record, where the platform's va_list is one (AAPCS64's
 * record, SysV x86-64's __va_list_tag[1]); otherwise WIRE_NONE, for a
 * va_list that is a cursor. */
static uint16_t va_list_record(LVal list) {
    if (uses_arm_va_record()) return lval_address(list);
    if (uses_sysv_va_record()) return lval_to_rval(list).wire;
    return WIRE_NONE;
}

static ExprVal synth_va_call(CfStr name, uint32_t line) {
    bool start = cf_str_eq(name, CF_STR_LIT("va_start"));
    if (start && (!s_cur_core || !s_cur_core->is_variadic))
        cf_die((int)line, "va_start used in a non-variadic function");
    if (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 &&
        g_cf.target_arch != ARCH_X86 && g_cf.target_arch != ARCH_ARM32 &&
        g_cf.target_arch != ARCH_MIPS32 && g_cf.target_arch != ARCH_RV32 &&
        g_cf.target_arch != ARCH_PPC32 && g_cf.target_arch != ARCH_OR1K &&
        g_cf.target_arch != ARCH_S390X && g_cf.target_arch != ARCH_LOONGARCH64 &&
        g_cf.target_arch != ARCH_I8086 && g_cf.target_arch != ARCH_RV64 &&
        g_cf.target_arch != ARCH_JVM && g_cf.target_arch != ARCH_LLVM)
        cf_die((int)line, "variadic definitions and va_list operations require ARM64, ARM32, MIPS32, RV32, RV64, PPC32, OpenRISC, s390x, LoongArch64, x86-64, IA-32, 8086, JVM or LLVM");

    LVal list = synth_operand_lvalue();
    if (list.kind == LV_NONE || !is_va_list(list.type))
        cf_die((int)line, "%.*s: first argument must be a va_list", CF_STR_FMT(name));
    if (start) {
        expect_tok(TOK_COMMA, "',' before last named parameter");
        expect_tok(TOK_IDENT, "last named parameter");
        uint16_t record = va_list_record(list);
        uint16_t value = cf_ir_va_start(s_cur_core, record, line);
        if (record == WIRE_NONE) write_va_cursor(list, value);
    } else if (cf_str_eq(name, CF_STR_LIT("va_copy"))) {
        expect_tok(TOK_COMMA, "',' before source va_list");
        LVal src = synth_operand_lvalue();
        if (src.kind == LV_NONE || !is_va_list(src.type))
            cf_die((int)line, "va_copy: second argument must be a va_list");
        uint16_t record = va_list_record(list);
        uint16_t value = cf_ir_va_copy(s_cur_core, record, lval_to_rval(src).wire, line);
        if (record == WIRE_NONE) write_va_cursor(list, value);
    } else if (cf_str_eq(name, CF_STR_LIT("va_arg"))) {
        expect_tok(TOK_COMMA, "',' before the va_arg type");
        CType type = cf_parse_type_name();
        reject_unsupported_long_double(type, "va_arg type");
        expect_tok(TOK_RPAREN, "')' after va_arg");
#ifdef CF_EMBED
        if (cf_abi_is_aggregate(type)) return embed_va_arg_aggregate(list, type, line);
#endif
        /* The internal convention passes a struct value as the address of the
         * object, and a variadic argument is one 8-byte slot holding that
         * address.  Fetch the slot and copy the object into a frame temp: C
         * says the va_arg result may be modified without touching the
         * argument the caller passed. */
        if (ty_is_struct(type)) {
            CType pt = addr_of_type(type);
            uint16_t next;
            uint16_t cursor = uses_arm_va_record() ? lval_address(list)
                                                   : lval_to_rval(list).wire;
            uint16_t slot_addr = cf_ir_va_arg(cursor, pt, &next, line);
            if (next != WIRE_NONE) write_va_cursor(list, next);
            LVal slot_lv = {LV_MEM, 0, slot_addr, WIRE_NONE, 0, 0, pt};
            uint16_t src = emit_mem_load(slot_lv);
            uint32_t off = reserve_local_storage(type, 0);
            uint16_t dst = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                     WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
            emit_struct_copy(dst, src, cf_type_size(type));
            return (ExprVal){dst, type};
        }
        if (type.is_array || (!type.ptr_depth && type.base == TY_VOID))
            cf_die((int)line, "va_arg requires a scalar type");
        uint16_t next;
        uint16_t cursor = uses_arm_va_record() ? lval_address(list) : lval_to_rval(list).wire;
        uint16_t addr = cf_ir_va_arg(cursor, type, &next, line);
        if (next != WIRE_NONE) write_va_cursor(list, next);
        LVal value = {LV_MEM, 0, addr, WIRE_NONE, 0, 0, type};
        return (ExprVal){emit_mem_load(value), type};
    }
    expect_tok(TOK_RPAREN, "')' after va_list operation");
    return (ExprVal){emit_const_int(0), make_type(TY_VOID)};
}

static int synth_atomic_order(uint8_t op, uint32_t line, int fallback) {
    ExprVal ordering = synth_assign();
    const Node *n = &g_cf.nodes[ordering.wire];
    if (n->op != OP_CONST || (n->flags & FLAG_FLOAT)) return fallback;
    int64_t order = g_cf.consts[n->imm];
    if (order < ATOMIC_RELAXED || order > ATOMIC_SEQ_CST ||
        (op == OP_ATOMIC_LD && (order == ATOMIC_RELEASE || order == ATOMIC_ACQ_REL)) ||
        (op == OP_ATOMIC_ST && order != ATOMIC_RELAXED && order != ATOMIC_RELEASE && order != ATOMIC_SEQ_CST))
        cf_die((int)line, "invalid atomic memory order");
    return (int)order;
}

static int parse_atomic_order(uint8_t op, uint32_t line, int fallback) {
    expect_tok(TOK_COMMA, "',' before atomic memory order");
    return synth_atomic_order(op, line, fallback);
}

static int strongest_failure_order(int success) {
    if (success == ATOMIC_RELEASE) return ATOMIC_RELAXED;
    if (success == ATOMIC_ACQ_REL) return ATOMIC_ACQUIRE;
    return success;
}

static CType atomic_builtin_type(CType pointer, uint32_t line) {
    CType type = cf_deref_type(pointer);
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 &&
         g_cf.target_arch != ARCH_X86 && g_cf.target_arch != ARCH_METAL && g_cf.target_arch != ARCH_CUDA &&
         g_cf.target_arch != ARCH_PPC32 &&
         g_cf.target_arch != ARCH_MIPS32 &&
         g_cf.target_arch != ARCH_ARM32 &&
         g_cf.target_arch != ARCH_OR1K && g_cf.target_arch != ARCH_LOONGARCH64 &&
         g_cf.target_arch != ARCH_JVM && g_cf.target_arch != ARCH_LLVM &&
         g_cf.target_arch != ARCH_RV32 && g_cf.target_arch != ARCH_RV64 &&
         g_cf.target_arch != ARCH_S390X) ||
        (g_cf.cli_flags & CLI_VERILOG) || type.is_array ||
        (!type.ptr_depth && (type.base == TY_VOID || type.base >= TY_F32)))
        cf_die((int)line, "atomic builtins require an integer or pointer object on ARM64, x86-64, IA-32, ARM32, PPC32, MIPS32, OR1K, RV32, RV64, s390x, LoongArch64, JVM, LLVM, CUDA or Metal");
    if (g_cf.target_arch == ARCH_METAL && cf_mem_width(type_to_mem_kind(type)) != 4)
        cf_die((int)line, "GPU/Metal requires a 32-bit atomic object");
    type.atomic_level = 0;
    return type;
}

static void check_atomic_alignment(uint16_t address, CType type) {
    unsigned width = cf_mem_width(type_to_mem_kind(type));
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) || width == 1) return;
    uint16_t misaligned = emit_node(OP_AND, FLAG_PURE, 0, address,
                                    emit_const_int(width - 1), WIRE_NONE, 0);
    emit_trap_guard(misaligned, "misaligned atomic address");
}

/* How an atomic builtin takes its memory order and what it returns. */
typedef enum {
    ATOMIC_FORM_FETCH,     /* __atomic_fetch_OP: the old value */
    ATOMIC_FORM_NEW,       /* __atomic_OP_fetch: the new value */
    ATOMIC_FORM_SYNC,      /* __sync_fetch_and_OP: the old value, sequentially consistent */
    ATOMIC_FORM_SYNC_NEW,  /* __sync_OP_and_fetch */
    ATOMIC_FORM_SYNC_LOCK, /* __sync_lock_test_and_set: acquire */
} AtomicForm;

static uint16_t atomic_new_value(enum AtomicRmw rmw, CType type, uint16_t old, uint16_t value) {
    uint8_t op = rmw == ATOMIC_RMW_AND ? OP_AND : rmw == ATOMIC_RMW_OR ? OP_OR : rmw == ATOMIC_RMW_XOR ? OP_XOR : OP_ADD;
    uint16_t wire = emit_node(op, FLAG_PURE, 0, old, value, WIRE_NONE, 0);
    /* The result is one machine word: I64 on LP64, I32 on ILP32.  Coercing
     * from I64 on a 32-bit target would treat the word as a wide-int handle
     * and materialise a bogus memory load. */
    return coerce_wire(wire, word_int_type(ty_is_unsigned(type)), type);
}

static ExprVal synth_atomic_builtin_form(uint8_t op, enum AtomicRmw rmw, AtomicForm form, uint32_t line);

static ExprVal synth_atomic_builtin(uint8_t op, enum AtomicRmw rmw, uint32_t line) {
    return synth_atomic_builtin_form(op, rmw, ATOMIC_FORM_FETCH, line);
}

static ExprVal synth_atomic_builtin_form(uint8_t op, enum AtomicRmw rmw, AtomicForm form, uint32_t line) {
    ExprVal pointer = synth_assign();
    CType type = atomic_builtin_type(pointer.type, line);
    if ((op == OP_ATOMIC_ADD || (op == OP_ATOMIC_RMW && rmw != ATOMIC_RMW_EXCHANGE)) &&
         !type.ptr_depth && type.base == TY_BOOL)
        cf_die((int)line, "atomic fetch requires an integer other than _Bool or a pointer");
    uint16_t value = WIRE_NONE;
    if (op != OP_ATOMIC_LD) {
        expect_tok(TOK_COMMA, "',' before atomic value");
        ExprVal operand = synth_assign();
        if (rmw == ATOMIC_RMW_C11_ADD || rmw == ATOMIC_RMW_C11_SUB) {
            value = atomic_addend(type, operand, rmw == ATOMIC_RMW_C11_SUB);
        } else {
            value = coerce_wire(operand.wire, operand.type, type);
            if (rmw == ATOMIC_RMW_SUB) value = emit_node(OP_NEG, FLAG_PURE, 0, value, WIRE_NONE, WIRE_NONE, 0);
        }
    }
    int order = form == ATOMIC_FORM_SYNC_LOCK ? ATOMIC_ACQUIRE
              : form == ATOMIC_FORM_SYNC || form == ATOMIC_FORM_SYNC_NEW ? ATOMIC_SEQ_CST
              : parse_atomic_order(op, line, ATOMIC_SEQ_CST);
    expect_tok(TOK_RPAREN, "')' after atomic operation");
    check_atomic_alignment(pointer.wire, type);
    if (op == OP_ATOMIC_RMW) order |= (int)rmw << ATOMIC_ORDER_BITS;
    uint16_t wire = emit_atomic(op, type, pointer.wire, value, order);
    if (form == ATOMIC_FORM_NEW || form == ATOMIC_FORM_SYNC_NEW) wire = atomic_new_value(rmw, type, wire, value);
    return (ExprVal){wire, op == OP_ATOMIC_ST ? make_type(TY_VOID) : type};
}

/* __sync_val_compare_and_swap and __sync_bool_compare_and_swap. */
static ExprVal synth_sync_compare_and_swap(bool returns_value, uint32_t line) {
    ExprVal pointer = synth_assign();
    CType type = atomic_builtin_type(pointer.type, line);
    expect_tok(TOK_COMMA, "',' before the old value");
    ExprVal old = synth_assign();
    expect_tok(TOK_COMMA, "',' before the new value");
    ExprVal desired = synth_assign();
    expect_tok(TOK_RPAREN, "')' after compare and swap");
    uint16_t value = coerce_wire(desired.wire, desired.type, type);
    uint32_t offset = reserve_local_storage(type, 0);
    uint16_t slot = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)offset);
    LVal expected = {LV_MEM, 0, slot, WIRE_NONE, 0, 0, type};
    emit_mem_store(expected, coerce_wire(old.wire, old.type, type));
    check_atomic_alignment(pointer.wire, type);
    uint16_t swapped = emit_node(OP_ATOMIC_CAS, FLAG_BOOL, type_to_mem_kind(type), pointer.wire, slot, value,
                                 ATOMIC_SEQ_CST | (ATOMIC_SEQ_CST << ATOMIC_ORDER_BITS));
    if (!returns_value) return (ExprVal){swapped, make_type(TY_BOOL)};
    return (ExprVal){emit_mem_load(expected), type};
}

/* __atomic_test_and_set and __atomic_clear, on the byte at any pointer. */
static ExprVal synth_atomic_flag(bool set, uint32_t line) {
    ExprVal pointer = synth_assign();
    if (!ty_is_ptr_or_arr(pointer.type)) cf_die((int)line, "atomic flag operations require a pointer");
    CType type = atomic_builtin_type(cf_ptr_to(make_type(TY_U8)), line);
    int order = parse_atomic_order(set ? OP_ATOMIC_RMW : OP_ATOMIC_ST, line, ATOMIC_SEQ_CST);
    expect_tok(TOK_RPAREN, "')' after atomic flag operation");
    if (!set) {
        emit_atomic(OP_ATOMIC_ST, type, pointer.wire, emit_const_int(0), order);
        return (ExprVal){WIRE_NONE, make_type(TY_VOID)};
    }
    order |= ATOMIC_RMW_EXCHANGE << ATOMIC_ORDER_BITS;
    uint16_t old = emit_atomic(OP_ATOMIC_RMW, type, pointer.wire, emit_const_int(1), order);
    uint16_t was_set = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, old, emit_const_int(0), WIRE_NONE, 0);
    return (ExprVal){was_set, make_type(TY_BOOL)};
}

/* __atomic_always_lock_free and __atomic_is_lock_free: objects of 1, 2, 4
 * and 8 bytes are. */
static ExprVal synth_atomic_lock_free(void) {
    int64_t size = cf_parse_const_expr();
    expect_tok(TOK_COMMA, "',' before the object pointer");
    (void)synth_assign();
    expect_tok(TOK_RPAREN, "')' after lock-free query");
    bool lock_free = size == 1 || size == 2 || size == 4 || size == 8;
    return (ExprVal){emit_const_int(lock_free), make_type(TY_BOOL)};
}

static ExprVal synth_atomic_fence(bool thread, uint32_t line) {
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 &&
         g_cf.target_arch != ARCH_X86 && g_cf.target_arch != ARCH_METAL && g_cf.target_arch != ARCH_CUDA &&
         g_cf.target_arch != ARCH_PPC32 &&
         g_cf.target_arch != ARCH_MIPS32 &&
         g_cf.target_arch != ARCH_ARM32 &&
         g_cf.target_arch != ARCH_OR1K && g_cf.target_arch != ARCH_LOONGARCH64 &&
         g_cf.target_arch != ARCH_JVM && g_cf.target_arch != ARCH_LLVM &&
         g_cf.target_arch != ARCH_RV32 && g_cf.target_arch != ARCH_RV64 &&
         g_cf.target_arch != ARCH_S390X) ||
        (g_cf.cli_flags & CLI_VERILOG))
        cf_die((int)line, "atomic fences require ARM64, x86-64, IA-32, ARM32, PPC32, MIPS32, OR1K, RV32, RV64, s390x, LoongArch64, JVM, LLVM, CUDA or Metal");
    int order = ATOMIC_SEQ_CST;
    if (peek_kind() != TOK_RPAREN) order = synth_atomic_order(OP_ATOMIC_FENCE, line, ATOMIC_SEQ_CST);
    expect_tok(TOK_RPAREN, "')' after atomic fence");
    if (order != ATOMIC_RELAXED) {
        if (thread) emit_node(OP_ATOMIC_FENCE, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, order);
        else emit_node(OP_COMPILER_BARRIER, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    }
    return (ExprVal){WIRE_NONE, make_type(TY_VOID)};
}

typedef struct {
    const char *name;
    uint8_t op;
    uint8_t rmw;
    uint8_t form;
} AtomicBuiltin;

/* ---- Pointer authentication builtins (arm64e) ---------------------------- */

static bool ptrauth_enabled(void) {
#ifdef CF_EMBED
    return g_cf.target_arch == ARCH_ARM64 && cf_embed_arm64_ptrauth();
#else
    return false;
#endif
}

static uint64_t siphash_rotate(uint64_t x, unsigned bits) {
    return (x << bits) | (x >> (64 - bits));
}

static void siphash_round(uint64_t v[4]) {
    v[0] += v[1]; v[1] = siphash_rotate(v[1], 13); v[1] ^= v[0]; v[0] = siphash_rotate(v[0], 32);
    v[2] += v[3]; v[3] = siphash_rotate(v[3], 16); v[3] ^= v[2];
    v[0] += v[3]; v[3] = siphash_rotate(v[3], 21); v[3] ^= v[0];
    v[2] += v[1]; v[1] = siphash_rotate(v[1], 17); v[1] ^= v[2]; v[2] = siphash_rotate(v[2], 32);
}

/* SipHash-2-4 of `bytes`, under the key LLVM uses for its stable
 * discriminators. */
static uint64_t ptrauth_siphash(const uint8_t *bytes, size_t length) {
    static const uint8_t key[16] = { 0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79,
                                     0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4 };
    uint64_t k0 = 0, k1 = 0;
    for (unsigned i = 0; i < 8; i++) {
        k0 |= (uint64_t)key[i] << (8 * i);
        k1 |= (uint64_t)key[8 + i] << (8 * i);
    }
    uint64_t v[4] = { k0 ^ UINT64_C(0x736f6d6570736575), k1 ^ UINT64_C(0x646f72616e646f6d),
                      k0 ^ UINT64_C(0x6c7967656e657261), k1 ^ UINT64_C(0x7465646279746573) };
    size_t whole = length & ~(size_t)7;
    for (size_t i = 0; i <= whole; i += 8) {
        uint64_t m = 0;
        if (i < whole) {
            for (unsigned j = 0; j < 8; j++) m |= (uint64_t)bytes[i + j] << (8 * j);
        } else {
            m = (uint64_t)(length & 0xFF) << 56;
            for (size_t j = 0; j < (length & 7); j++) m |= (uint64_t)bytes[i + j] << (8 * j);
        }
        v[3] ^= m;
        siphash_round(v);
        siphash_round(v);
        v[0] ^= m;
    }
    v[2] ^= 0xFF;
    for (unsigned i = 0; i < 4; i++) siphash_round(v);
    return v[0] ^ v[1] ^ v[2] ^ v[3];
}

/* As clang's __builtin_ptrauth_string_discriminator: never zero, and fits
 * a blend. */
static uint64_t ptrauth_string_discriminator(uint32_t line) {
    const Token *string = cur_tok();
    if (string->kind != TOK_STR) cf_die((int)line, "string discriminator requires a string literal");
    cf_token_pos++;
    uint64_t hash = ptrauth_siphash((const uint8_t *)g_cf.str_pool + string_pool_offset(string), string->len);
    return hash % 0xFFFF + 1;
}

static int ptrauth_key_argument(uint32_t line) {
    int64_t key = cf_parse_const_expr();
    if (key < 0 || key > 3) cf_die((int)line, "invalid pointer authentication key");
    return (int)key;
}

static ExprVal ptrauth_pointer(uint32_t line) {
    ExprVal value = synth_assign();
    if (!value.type.ptr_depth && !value.type.fn_sig)
        cf_die((int)line, "pointer authentication requires a pointer");
    return value;
}

/* A discriminator or other extra data: a pointer or an integer. */
static uint16_t ptrauth_extra_data(uint32_t line) {
    ExprVal value = synth_assign();
    if (value.type.is_array || ty_is_struct(value.type) || ty_is_float(value.type) || ty_is_quad(value.type))
        cf_die((int)line, "pointer authentication data must be a pointer or an integer");
    return coerce_wire(value.wire, value.type, make_type(TY_U64));
}

static uint16_t emit_ptrauth(enum PtrauthOperation operation, int key, uint16_t value, uint16_t modifier) {
    return emit_node(OP_ARM64_PTRAUTH, 0, 0, value, modifier, WIRE_NONE, (int32_t)operation | key << 4);
}

/* Dynamic stack storage is shared by __builtin_alloca and block-scope
 * variable-length arrays: the frame prologue marks the arena, the emitter
 * rounds the size and the address to 16 bytes, and SP is restored on return. */
void cf_require_dynamic_stack(int line) {
    if ((g_cf.target_arch != ARCH_RV64 && g_cf.target_arch != ARCH_X86 &&
         g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 &&
         g_cf.target_arch != ARCH_ARM32 && g_cf.target_arch != ARCH_RV32 &&
         g_cf.target_arch != ARCH_PPC32 && g_cf.target_arch != ARCH_MIPS32 &&
         g_cf.target_arch != ARCH_OR1K && g_cf.target_arch != ARCH_S390X &&
         g_cf.target_arch != ARCH_SH2 && g_cf.target_arch != ARCH_LOONGARCH64 &&
         g_cf.target_arch != ARCH_JVM &&
         g_cf.target_arch != ARCH_LLVM) ||
        (g_cf.cli_flags & CLI_VERILOG))
        cf_die(line, "run-time stack storage requires the native ARM64, ARM32, IA-32, RV64, RV32, "
                     "PPC32, MIPS32, OR1K, s390x, LoongArch64 or x86-64 emitter, or the JVM or LLVM target");
    if (!s_cur_core) cf_die(line, "run-time stack storage requires a function body");
    s_cur_core->dynamic_stack = true;
}

static ExprVal synth_ptrauth_builtin(CfStr name, uint32_t line) {
    if (!ptrauth_enabled()) cf_die((int)line, "'%.*s' requires pointer authentication", CF_STR_FMT(name));
    ExprVal result;
    if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_strip"))) {
        result = ptrauth_pointer(line);
        expect_tok(TOK_COMMA, "',' before the key");
        result.wire = emit_ptrauth(PTRAUTH_STRIP, ptrauth_key_argument(line), result.wire, WIRE_NONE);
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_sign_unauthenticated")) ||
               cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_sign_constant"))) {
        result = ptrauth_pointer(line);
        expect_tok(TOK_COMMA, "',' before the key");
        int key = ptrauth_key_argument(line);
        expect_tok(TOK_COMMA, "',' before the discriminator");
        result.wire = emit_ptrauth(PTRAUTH_SIGN, key, result.wire, ptrauth_extra_data(line));
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_auth"))) {
        result = ptrauth_pointer(line);
        expect_tok(TOK_COMMA, "',' before the key");
        int key = ptrauth_key_argument(line);
        expect_tok(TOK_COMMA, "',' before the discriminator");
        result.wire = emit_ptrauth(PTRAUTH_AUTH, key, result.wire, ptrauth_extra_data(line));
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_auth_and_resign"))) {
        result = ptrauth_pointer(line);
        expect_tok(TOK_COMMA, "',' before the old key");
        int old_key = ptrauth_key_argument(line);
        expect_tok(TOK_COMMA, "',' before the old discriminator");
        uint16_t old_data = ptrauth_extra_data(line);
        expect_tok(TOK_COMMA, "',' before the new key");
        int new_key = ptrauth_key_argument(line);
        expect_tok(TOK_COMMA, "',' before the new discriminator");
        uint16_t new_data = ptrauth_extra_data(line);
        uint16_t authenticated = emit_ptrauth(PTRAUTH_AUTH, old_key, result.wire, old_data);
        result.wire = emit_ptrauth(PTRAUTH_SIGN, new_key, authenticated, new_data);
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_blend_discriminator"))) {
        uint16_t pointer = ptrauth_extra_data(line);
        expect_tok(TOK_COMMA, "',' before the integer");
        uint16_t integer = ptrauth_extra_data(line);
        uint16_t low = emit_node(OP_AND, FLAG_PURE, 0, pointer, emit_const_int(INT64_C(0x0000FFFFFFFFFFFF)),
                                 WIRE_NONE, 0);
        uint16_t high = emit_node(OP_AND, FLAG_PURE, 0, integer, emit_const_int(0xFFFF), WIRE_NONE, 0);
        high = emit_node(OP_SHL, FLAG_PURE, 0, high, emit_const_int(48), WIRE_NONE, 0);
        result = (ExprVal){emit_node(OP_OR, FLAG_PURE, 0, low, high, WIRE_NONE, 0), make_type(TY_U64)};
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_sign_generic_data"))) {
        uint16_t value = ptrauth_extra_data(line);
        expect_tok(TOK_COMMA, "',' before the data");
        uint16_t data = ptrauth_extra_data(line);
        result = (ExprVal){emit_ptrauth(PTRAUTH_SIGN_GENERIC, 0, value, data), make_type(TY_U64)};
    } else if (cf_str_eq(name, CF_STR_LIT("__builtin_ptrauth_string_discriminator"))) {
        result = (ExprVal){emit_const_int((int64_t)ptrauth_string_discriminator(line)), make_type(TY_U64)};
    } else {
        cf_die((int)line, "unsupported pointer authentication builtin '%.*s'", CF_STR_FMT(name));
    }
    expect_tok(TOK_RPAREN, "')' after pointer authentication builtin");
    return result;
}

static const AtomicBuiltin s_atomic_builtins[] = {
    { "__atomic_add_fetch", OP_ATOMIC_ADD, ATOMIC_RMW_ADD, ATOMIC_FORM_NEW },
    { "__atomic_sub_fetch", OP_ATOMIC_ADD, ATOMIC_RMW_SUB, ATOMIC_FORM_NEW },
    { "__atomic_and_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_AND, ATOMIC_FORM_NEW },
    { "__atomic_or_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_OR, ATOMIC_FORM_NEW },
    { "__atomic_xor_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_XOR, ATOMIC_FORM_NEW },
    { "__sync_fetch_and_add", OP_ATOMIC_ADD, ATOMIC_RMW_ADD, ATOMIC_FORM_SYNC },
    { "__sync_fetch_and_sub", OP_ATOMIC_ADD, ATOMIC_RMW_SUB, ATOMIC_FORM_SYNC },
    { "__sync_fetch_and_and", OP_ATOMIC_RMW, ATOMIC_RMW_AND, ATOMIC_FORM_SYNC },
    { "__sync_fetch_and_or", OP_ATOMIC_RMW, ATOMIC_RMW_OR, ATOMIC_FORM_SYNC },
    { "__sync_fetch_and_xor", OP_ATOMIC_RMW, ATOMIC_RMW_XOR, ATOMIC_FORM_SYNC },
    { "__sync_add_and_fetch", OP_ATOMIC_ADD, ATOMIC_RMW_ADD, ATOMIC_FORM_SYNC_NEW },
    { "__sync_sub_and_fetch", OP_ATOMIC_ADD, ATOMIC_RMW_SUB, ATOMIC_FORM_SYNC_NEW },
    { "__sync_and_and_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_AND, ATOMIC_FORM_SYNC_NEW },
    { "__sync_or_and_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_OR, ATOMIC_FORM_SYNC_NEW },
    { "__sync_xor_and_fetch", OP_ATOMIC_RMW, ATOMIC_RMW_XOR, ATOMIC_FORM_SYNC_NEW },
    { "__sync_lock_test_and_set", OP_ATOMIC_RMW, ATOMIC_RMW_EXCHANGE, ATOMIC_FORM_SYNC_LOCK },
};

/* The builtins above, the __sync ones that take no value, and the flag,
 * fence and lock-free ones; false if `name` is none of them. */
static bool synth_more_atomic_builtins(CfStr name, uint32_t line, ExprVal *result) {
    for (size_t i = 0; i < sizeof(s_atomic_builtins) / sizeof(s_atomic_builtins[0]); i++) {
        const AtomicBuiltin *b = &s_atomic_builtins[i];
        if (cf_str_eq(name, cf_str(b->name, strlen(b->name)))) {
            *result = synth_atomic_builtin_form(b->op, (enum AtomicRmw)b->rmw, (AtomicForm)b->form, line);
            return true;
        }
    }
    if (cf_str_eq(name, CF_STR_LIT("__sync_val_compare_and_swap"))) *result = synth_sync_compare_and_swap(true, line);
    else if (cf_str_eq(name, CF_STR_LIT("__sync_bool_compare_and_swap"))) *result = synth_sync_compare_and_swap(false, line);
    else if (cf_str_eq(name, CF_STR_LIT("__sync_lock_release"))) {
        ExprVal pointer = synth_assign();
        CType type = atomic_builtin_type(pointer.type, line);
        expect_tok(TOK_RPAREN, "')' after lock release");
        check_atomic_alignment(pointer.wire, type);
        emit_atomic(OP_ATOMIC_ST, type, pointer.wire, emit_const_int(0), ATOMIC_RELEASE);
        *result = (ExprVal){WIRE_NONE, make_type(TY_VOID)};
    }
    else if (cf_str_eq(name, CF_STR_LIT("__sync_synchronize"))) *result = synth_atomic_fence(true, line);
    else if (cf_str_eq(name, CF_STR_LIT("__atomic_signal_fence"))) *result = synth_atomic_fence(false, line);
    else if (cf_str_eq(name, CF_STR_LIT("__atomic_test_and_set"))) *result = synth_atomic_flag(true, line);
    else if (cf_str_eq(name, CF_STR_LIT("__atomic_clear"))) *result = synth_atomic_flag(false, line);
    else if (cf_str_eq(name, CF_STR_LIT("__atomic_always_lock_free")) ||
             cf_str_eq(name, CF_STR_LIT("__atomic_is_lock_free"))) *result = synth_atomic_lock_free();
    else return false;
    return true;
}

static ExprVal synth_atomic_compare_exchange(uint32_t line) {
    ExprVal pointer = synth_assign();
    CType type = atomic_builtin_type(pointer.type, line);
    expect_tok(TOK_COMMA, "',' before expected value pointer");
    ExprVal expected = synth_assign();
    CType expected_type = cf_deref_type(expected.type);
    if (expected_type.base != type.base || expected_type.ptr_depth != type.ptr_depth || expected_type.is_array ||
        atomic_object(expected_type))
        cf_die((int)line, "expected value must point to the atomic object's value type");
    expect_tok(TOK_COMMA, "',' before desired value");
    ExprVal desired = synth_assign();
    uint16_t value = coerce_wire(desired.wire, desired.type, type);
    expect_tok(TOK_COMMA, "',' before weak argument");
    (void)synth_assign(); /* A strong exchange also satisfies the weak operation. */
    int success = parse_atomic_order(OP_ATOMIC_CAS, line, ATOMIC_SEQ_CST);
    int limit = strongest_failure_order(success);
    int failure = parse_atomic_order(OP_ATOMIC_LD, line, limit);
    expect_tok(TOK_RPAREN, "')' after compare exchange");
    if (failure > limit)
        cf_die((int)line, "compare-exchange failure order exceeds the success order");
    check_atomic_alignment(pointer.wire, type);
    check_atomic_alignment(expected.wire, type);
    int orders = success | (failure << ATOMIC_ORDER_BITS);
    uint16_t wire = emit_node(OP_ATOMIC_CAS, FLAG_BOOL, type_to_mem_kind(type),
                              pointer.wire, expected.wire, value, orders);
    return (ExprVal){wire, make_type(TY_BOOL)};
}

enum FloatClassification { FLOAT_INFINITY, FLOAT_NAN, FLOAT_FINITE, FLOAT_SIGN };

static ExprVal synth_float_classification(enum FloatClassification kind) {
    ExprVal value = synth_assign();
    expect_tok(TOK_RPAREN, "')' after classification operand");
    bool quad = ty_is_quad(value.type);
    if (!quad && !ty_is_float(value.type))
        cf_die((int)cur_line(), "floating classification requires a floating operand");
    bool f32 = ty_is_f32(value.type);
    if (quad && cf_uses_x87_quad()) {
        /* x87 80-bit layout: [0..7] mantissa (bit 63 is the explicit integer
         * bit), [8..9] sign bit + 15-bit exponent. */
        LVal hi = {LV_MEM, 0, value.wire, WIRE_NONE, 8, 0, make_type(TY_U16)};
        uint16_t es = emit_mem_load(hi);
        if (kind == FLOAT_SIGN) {
            uint16_t sign = emit_node(OP_AND, FLAG_PURE, 0, es, emit_const_int(0x8000),
                                      WIRE_NONE, 0);
            return (ExprVal){emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE,
                                       sign, WIRE_NONE, WIRE_NONE, 0),
                             cf_int_type(false)};
        }
        uint16_t exp = emit_node(OP_AND, FLAG_PURE, 0, es, emit_const_int(0x7fff),
                                 WIRE_NONE, 0);
        uint16_t is_max = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                    exp, WIRE_NONE, WIRE_NONE, 0x7fff);
        if (kind == FLOAT_FINITE)
            return (ExprVal){emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE,
                                       exp, WIRE_NONE, WIRE_NONE, 0x7fff),
                             make_type(TY_I32)};
        LVal lo = {LV_MEM, 0, value.wire, WIRE_NONE, 0, 0, make_type(TY_U64)};
        uint16_t mant = emit_mem_load(lo);
        uint16_t int_bit = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, mant,
                                     emit_const_int(INT64_MIN), WIRE_NONE, 0);
        uint16_t test = kind == FLOAT_INFINITY
                      ? int_bit
                      : emit_node(OP_XOR, FLAG_PURE, 0, int_bit, emit_const_int(1),
                                  WIRE_NONE, 0);
        return (ExprVal){emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, is_max, test,
                                   WIRE_NONE, 0), cf_int_type(false)};
    }
    LVal object = {LV_MEM, 0, value.wire, WIRE_NONE, quad ? 8 : 0, 0, value.type};
    if (!quad) {
        uint32_t offset = reserve_local_storage(value.type, 0);
        object.addr_wire = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                                    WIRE_NONE, (int32_t)offset);
        emit_mem_store(object, value.wire);
    }
    object.type = make_type(f32 ? TY_U32 : TY_U64);
    uint16_t bits = emit_mem_load(object);
    uint16_t limit = emit_const_int(f32 ? INT32_MAX : INT64_MAX);
    if (kind != FLOAT_SIGN) {
        bits = emit_node(OP_AND, FLAG_PURE, 0, bits, limit, WIRE_NONE, 0);
        limit = emit_const_int(quad ? INT64_C(0x7fff000000000000) :
                              f32 ? 0x7f800000 : INT64_C(0x7ff0000000000000));
        if (quad) {
            /* A binary128 NaN may have nonzero fraction bits only in its low word. */
            object.offset = 0;
            uint16_t low = emit_mem_load(object);
            uint16_t nonzero = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                        low, emit_const_int(0), WIRE_NONE, 0);
            bits = emit_node(OP_OR, FLAG_PURE, 0, bits, nonzero, WIRE_NONE, 0);
        }
    }
    uint8_t comparison = kind == FLOAT_INFINITY ? CC_EQ : kind == FLOAT_FINITE ? CC_LO : CC_HI;
    uint16_t result = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, comparison, bits, limit, WIRE_NONE, 0);
    return (ExprVal){result, cf_int_type(false)};
}

/* A string literal argument materialises as OP_STR_ADDR with the pool offset
 * in imm; the pool is NUL-terminated, so its text is recoverable here. */
static bool literal_text(uint16_t wire, const char **text) {
    if (wire == WIRE_NONE || wire >= g_cf.node_count) return false;
    const Node *n = &g_cf.nodes[wire];
    if (n->op != OP_STR_ADDR) return false;
    *text = g_cf.str_pool + n->imm;
    return true;
}

/* printf on a bare-metal target: the 32-bit backends do not implement
 * variadic function definitions, so the call is expanded here into a call to
 * a fixed-arity runtime entry point.  __cf_printf8(fmt, a0..a7) formats from a
 * word array; the runtime that provides it is linked with the program (see
 * tests/baremetal/mini_libc.c).  Only conversions whose argument fits in one
 * machine word are accepted. */
static bool is_bare_metal_target(void) {
    return (g_cf.cli_flags & CLI_BARE_METAL) != 0;
}

static ExprVal expand_formatted_call(uint32_t line, const ExprVal *args, uint8_t nargs,
                                     int fixed, CfStr entry8, CfStr entry16) {
    const char *fmt;
    if (!literal_text(args[fixed - 1].wire, &fmt))
        cf_die((int)line, "formatted builtin needs a string literal format");
    ExprVal words[19];
    int nwords = 0, ai = fixed;
    for (int k = 0; k < fixed; k++) words[k] = args[k];
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') continue;
        p++;
        if (*p == '%') continue;
        while (*p && (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0')) p++;
        if (*p == '*') cf_die((int)line, "formatted builtin does not support '*' width");
        while (*p >= '0' && *p <= '9') p++;
        if (*p == '.') {
            p++;
            if (*p == '*') cf_die((int)line, "formatted builtin does not support '*' precision");
            while (*p >= '0' && *p <= '9') p++;
        }
        int longs = 0;
        while (*p == 'l') { longs++; p++; }
        if (*p == 'z' || *p == 't' || *p == 'j') { longs = 2; p++; }
        else if (*p == 'h') { p++; if (*p == 'h') p++; }
        char conv = *p;
        if (!conv) break;
        if (ai >= nargs) cf_die((int)line, "formatted builtin: format needs more arguments");
        ExprVal a = args[ai++];
        switch (conv) {
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            if (!ty_is_float(a.type))
                cf_die((int)line, "formatted builtin: %%%c needs a floating-point argument", conv);
            if (conv != 'f' && conv != 'F')
                cf_die((int)line, "formatted builtin only supports %%f/%%F for floating point");
            /* A double travels as the two words of its bit pattern: store it
             * to an 8-byte slot and pass both halves, which the runtime
             * reassembles in the same memory order. */
            uint16_t slot = wide_slot();
            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_F64, 0), slot, WIRE_NONE, a.wire, 0);
            words[fixed + nwords] = (ExprVal){emit_node(OP_MEM_LD, 0, MEM_AUX(MEM_U32, 0) | MEM_AUX_VOLATILE,
                                                       slot, WIRE_NONE, WIRE_NONE, 0), make_type(TY_U32)};
            words[fixed + nwords + 1] = (ExprVal){emit_node(OP_MEM_LD, 0, MEM_AUX(MEM_U32, 0) | MEM_AUX_VOLATILE,
                                                           slot, WIRE_NONE, WIRE_NONE, 4), make_type(TY_U32)};
            nwords += 2;
            break;
        }
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'c':
        case 's': case 'p':
            /* 64-bit integers are handles on a 32-bit target; the runtime
             * reads the pair through the handle.  Octal 64 is not handled. */
            if (longs >= 2 && conv == 'o')
                cf_die((int)line, "formatted builtin does not support %%llo yet");
            if (ty_is_float(a.type))
                cf_die((int)line, "formatted builtin: %%%c needs an integer argument", conv);
            words[fixed + nwords] = ty_is_wide_int(a.type)
                ? (ExprVal){a.wire, make_type(TY_U32)}
                : (ExprVal){convert_value(a.wire, a.type, make_type(TY_U32)), make_type(TY_U32)};
            nwords++;
            break;
        default:
            cf_die((int)line, "formatted builtin: unsupported conversion '%%%c'", conv);
        }
    }
    if (ai != (int)nargs)
        cf_die((int)line, "formatted builtin: format uses %d arguments, %d given", ai - fixed, (int)nargs - fixed);
    if (nwords > 16) cf_die((int)line, "formatted builtin supports at most 16 argument words");
    /* Two fixed arities: every extra parameter is a word in the argument
     * array, and passing zeros past the last one costs only stack space. */
    bool wide_call = nwords > 8;
    int slots = wide_call ? 16 : 8;
    CfStr entry = wide_call ? entry16 : entry8;
    for (int k = nwords; k < slots; k++)
        words[fixed + k] = (ExprVal){emit_const_int(0), make_type(TY_U32)};
    return finish_call_by_name(entry, line, cf_str_hash(entry) & (SYM_HASH_BUCKETS - 1),
                               words, (uint8_t)(fixed + slots), UINT32_MAX);
}

static ExprVal expand_printf(uint32_t line, const ExprVal *args, uint8_t nargs) {
    return expand_formatted_call(line, args, nargs, 1,
                                 CF_STR_LIT("__cf_printf8"), CF_STR_LIT("__cf_printf16"));
}

static ExprVal expand_snprintf(uint32_t line, const ExprVal *args, uint8_t nargs) {
    return expand_formatted_call(line, args, nargs, 3,
                                 CF_STR_LIT("__cf_snprintf8"), CF_STR_LIT("__cf_snprintf16"));
}

/* Constant-fold libc string calls whose result is fully specified.  strcmp and
 * friends are deliberately absent: only the sign of their result is defined, so
 * folding them could change programs that compare the exact value. */
static bool fold_string_builtin(CfStr name, const ExprVal *args, uint8_t nargs,
                                uint32_t bucket, ExprVal *out) {
    if (nargs != 1 || !cf_str_eq(name, CF_STR_LIT("strlen"))) return false;
    int eid = find_symbol_in_bucket(SYM_EXTERN, name, bucket);
    if (eid < 0 || g_cf.externs[eid].is_var ||
        find_symbol_in_bucket(SYM_CORE, name, bucket) >= 0) return false;
    const char *text;
    if (!literal_text(args[0].wire, &text)) return false;
    *out = (ExprVal){emit_const_int((int64_t)strlen(text)), g_cf.externs[eid].ret_type};
    return true;
}

/* Largest comparisons and copies the string builtins expand in place.  The
 * string bound is one page-guarded pair of words. */
enum { INLINE_MEMORY_BYTES = 32, INLINE_STRING_BYTES = 16 };

static bool ends_equality_operand(uint16_t kind) {
    return kind == TOK_RPAREN || kind == TOK_RBRACK || kind == TOK_RBRACE || kind == TOK_SEMI ||
           kind == TOK_COMMA || kind == TOK_COLON || kind == TOK_QUEST || kind == TOK_LAND || kind == TOK_LOR;
}

/* Whether the call that ends just before the current token only has its result
 * tested against zero.  Only the sign of a string comparison is specified, so
 * the expansions below may replace nothing else. */
static bool call_tested_for_zero(CfStr name) {
    uint32_t end = cf_token_pos, at = end, depth = 0;
    if (!end || end + 2 >= g_cf.tok_count || g_cf.tokens[end - 1].kind != TOK_RPAREN) return false;
    do {
        if (!at--) return false;
        if (g_cf.tokens[at].kind == TOK_RPAREN) depth++;
        if (g_cf.tokens[at].kind == TOK_LPAREN) depth--;
    } while (depth);
    if (at < 3 || g_cf.tokens[at - 1].kind != TOK_IDENT ||
        !cf_str_eq(tok_name(&g_cf.tokens[at - 1]), name)) return false;
    uint16_t before = g_cf.tokens[at - 2].kind, after = g_cf.tokens[end].kind;
    if (before == TOK_BANG) return true;
    bool starts = before == TOK_LPAREN || before == TOK_LAND || before == TOK_LOR || before == TOK_ASSIGN ||
                  before == TOK_KW_RETURN || before == TOK_COMMA || before == TOK_QUEST ||
                  before == TOK_COLON || before == TOK_SEMI || before == TOK_LBRACE;
    if (!starts) return false;
    if (after == TOK_EQ || after == TOK_NE)
        return g_cf.tokens[end + 1].kind == TOK_INT && g_cf.tokens[end + 1].val == 0 &&
               ends_equality_operand(g_cf.tokens[end + 2].kind);
    if (after == TOK_LAND || after == TOK_LOR || after == TOK_QUEST) return true;
    if (after != TOK_RPAREN) return false;
    return before == TOK_LAND || before == TOK_LOR ||
           (before == TOK_LPAREN && (g_cf.tokens[at - 3].kind == TOK_KW_IF ||
                                     g_cf.tokens[at - 3].kind == TOK_KW_WHILE));
}

static bool constant_size(ExprVal value, uint64_t limit, uint32_t *size) {
    if (value.wire == WIRE_NONE || ty_is_float(value.type)) return false;
    const Node *n = &g_cf.nodes[value.wire];
    if (n->op != OP_CONST || (n->flags & FLAG_FLOAT)) return false;
    uint64_t bytes = (uint64_t)g_cf.consts[n->imm];
    *size = (uint32_t)bytes;
    return bytes <= limit;
}

static uint64_t little_endian_word(const char *bytes, uint32_t width) {
    uint64_t word = 0;
    for (uint32_t i = 0; i < width; i++) word |= (uint64_t)(uint8_t)bytes[i] << (8 * i);
    return word;
}

static uint16_t load_word(uint16_t base, uint32_t offset, uint32_t width) {
    uint8_t kind = width == 8 ? MEM_I64 : width == 4 ? MEM_U32 : width == 2 ? MEM_U16 : MEM_U8;
    return emit_node(OP_MEM_LD, FLAG_PURE | (width < 8 ? FLAG_NONNEG : 0), MEM_AUX(kind, 0),
                     base, WIRE_NONE, WIRE_NONE, (int32_t)offset);
}

/* Nonzero iff the first `size` bytes differ.  Reads exactly those bytes, with
 * the last word overlapping the previous one instead of a tail of small loads. */
static uint16_t emit_bytes_differ(uint16_t left, uint16_t right, const char *text, uint32_t size) {
    uint16_t result = WIRE_NONE;
    for (uint32_t at = 0; at < size;) {
        uint32_t width = size >= 8 ? 8 : size >= 4 ? 4 : size >= 2 ? 2 : 1;
        if (at + width > size) at = size - width;
        uint16_t a = load_word(left, at, width);
        uint16_t b = text ? emit_const_int((int64_t)little_endian_word(text + at, width))
                          : load_word(right, at, width);
        uint16_t diff = emit_node(OP_XOR, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
        result = result == WIRE_NONE ? diff : emit_node(OP_OR, FLAG_PURE, 0, result, diff, WIRE_NONE, 0);
        at += width;
    }
    return result == WIRE_NONE ? emit_const_int(0) : result;
}

static uint16_t emit_nonzero(uint16_t wire) {
    return emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, wire, emit_const_int(0), WIRE_NONE, 0);
}

static bool inline_string_builtins(CfStr name, uint32_t bucket, int *eid) {
    if ((g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) ||
        (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL | CLI_GPU_RUN | CLI_GPU_DUMP | CLI_DENSITY)))
        return false;
    *eid = find_symbol_in_bucket(SYM_EXTERN, name, bucket);
    return *eid >= 0 && !g_cf.externs[*eid].is_var && find_symbol_in_bucket(SYM_CORE, name, bucket) < 0;
}

/* Expand small fixed-size copies, and equality tests of short strings, into
 * integer loads and compares. */
static bool expand_string_builtin(CfStr name, uint32_t line, uint32_t bucket, const ExprVal *args,
                                  uint8_t nargs, ExprVal *out) {
    if (nargs < 2 || nargs > 3 || name.len != (nargs == 2 ? 6 : name.ptr[0] == 's' ? 7 : 6)) return false;
    bool copy = nargs == 3 && cf_str_eq(name, CF_STR_LIT("memcpy"));
    bool memory = nargs == 3 && cf_str_eq(name, CF_STR_LIT("memcmp"));
    bool bounded = nargs == 3 && cf_str_eq(name, CF_STR_LIT("strncmp"));
    if (!copy && !memory && !bounded && !(nargs == 2 && cf_str_eq(name, CF_STR_LIT("strcmp")))) return false;
    int eid;
    if (!inline_string_builtins(name, bucket, &eid)) return false;
    uint32_t size = 0;
    if (nargs == 3 && !constant_size(args[2], bounded ? INT32_MAX : INLINE_MEMORY_BYTES, &size)) return false;
    CType type = g_cf.externs[eid].ret_type;
    if (copy) {
        emit_object_copy(args[0].wire, args[1].wire, size, 0, 0);
        *out = (ExprVal){args[0].wire, type};
        return true;
    }
    if (!call_tested_for_zero(name)) return false;
    const char *text = NULL;
    uint16_t left = args[0].wire, right = args[1].wire;
    if (!literal_text(right, &text) && literal_text(left, &text)) left = right;
    if (memory) {
        if (text && text + size > g_cf.str_pool + g_cf.str_used) return false;
        *out = (ExprVal){emit_nonzero(emit_bytes_differ(left, right, text, size)), type};
        return true;
    }
    if (!text) return false;
    uint64_t need = strlen(text) + 1;
    if (bounded && size < need) need = size;
    if (!need || need > INLINE_STRING_BYTES) return false;

    /* The other string may end before the literal does.  Reading past its
     * terminator is harmless while the words stay within the page that holds
     * its first byte; next to a page boundary let the library decide. */
    uint32_t span = need > 8 ? 16 : need & (need - 1) ? 8 : (uint32_t)need;
    uint32_t slow = alloc_label(), end = alloc_label();
    int slot = alloc_temp_int_slot();
    uint16_t page = emit_node(OP_AND, FLAG_PURE | FLAG_NONNEG, 0, left, emit_const_int(4095), WIRE_NONE, 0);
    uint16_t fits = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE, page, emit_const_int(4096 - span), WIRE_NONE, 0);
    emit_cond_branch(OP_BRZ, fits, slow);
    uint16_t differ = WIRE_NONE;
    for (uint32_t at = 0; at < need; at += 8) {
        uint32_t used = need - at < 8 ? (uint32_t)(need - at) : 8;
        /* A power-of-two piece needs no mask, only a narrower load. */
        uint32_t width = used & (used - 1) ? 8 : used;
        uint16_t word = load_word(left, at, width);
        uint16_t diff = emit_node(OP_XOR, FLAG_PURE, 0, word,
                                  emit_const_int((int64_t)little_endian_word(text + at, used)), WIRE_NONE, 0);
        if (width != used)
            diff = emit_node(OP_SHL_IMM, FLAG_PURE, (uint8_t)(64 - 8 * used), diff, WIRE_NONE, WIRE_NONE, 0);
        differ = at ? emit_node(OP_OR, FLAG_PURE, 0, differ, diff, WIRE_NONE, 0) : diff;
    }
    emit_node(OP_FFLOP_WR, 0, 0, emit_nonzero(differ), WIRE_NONE, WIRE_NONE, slot);
    flush_and_invalidate_flops();
    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
    emit_label(slow);
    ExprVal again[3];
    for (uint8_t i = 0; i < nargs; i++) {
        again[i] = args[i];
        /* Keep the literal's address off the fast path. */
        if (args[i].wire == left || !literal_text(args[i].wire, &text)) continue;
        Node *address = &g_cf.nodes[args[i].wire];
        again[i].wire = emit_node(OP_STR_ADDR, address->flags, address->aux,
                                  WIRE_NONE, WIRE_NONE, WIRE_NONE, address->imm);
        address->flags |= FLAG_DEAD;
    }
    ExprVal called = emit_extern_call(name, line, eid, again, nargs);
    emit_node(OP_FFLOP_WR, 0, 0, emit_nonzero(called.wire), WIRE_NONE, WIRE_NONE, slot);
    emit_block_label(end);
    *out = (ExprVal){emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_BOOL, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, slot), type};
    return true;
}

/* Reverse the byte order of an integer of `bytes` bytes. */
static uint16_t emit_byte_swap(uint16_t wire, unsigned bytes) {
    uint16_t result = WIRE_NONE;
    for (unsigned i = 0; i < bytes; i++) {
        uint16_t piece = wire;
        if (i) piece = emit_node(OP_LSR_IMM, FLAG_PURE, i * 8, piece, WIRE_NONE, WIRE_NONE, 0);
        piece = mask_wire(piece, 0xff);
        unsigned shift = (bytes - 1 - i) * 8;
        if (shift) piece = emit_node(OP_SHL_IMM, FLAG_PURE, shift, piece, WIRE_NONE, WIRE_NONE, 0);
        result = i ? emit_node(OP_OR, FLAG_PURE, 0, result, piece, WIRE_NONE, 0) : piece;
    }
    return result;
}

static ExprVal synth_bswap(unsigned bytes, uint32_t line) {
    ExprVal value = synth_assign();
    expect_tok(TOK_RPAREN, "')' after the byte-swap operand");
    if (value.type.ptr_depth || value.type.is_array ||
        value.type.base < TY_BOOL || value.type.base > TY_U64)
        cf_die((int)line, "byte-swap requires an integer operand");
    CType type = make_type(bytes == 2 ? TY_U16 : bytes == 4 ? TY_U32 : TY_U64);
    return (ExprVal){emit_byte_swap(coerce_wire(value.wire, value.type, type), bytes), type};
}

enum OverflowOp { OVERFLOW_ADD, OVERFLOW_SUB, OVERFLOW_MUL };

/* Two's-complement magnitude as an unsigned 64-bit wire; INT64_MIN -> 2^63. */
static uint16_t unsigned_magnitude(uint16_t wire) {
    uint16_t mask = emit_node(OP_ASR_IMM, FLAG_PURE, 63, wire, WIRE_NONE, WIRE_NONE, 0);
    return emit_node(OP_SUB, FLAG_PURE, 0,
                     emit_node(OP_XOR, FLAG_PURE, 0, wire, mask, WIRE_NONE, 0),
                     mask, WIRE_NONE, 0);
}

static uint16_t emit_bool_and(uint16_t a, uint16_t b) {
    return emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, a, b, WIRE_NONE, 0);
}

static uint16_t emit_bool_or(uint16_t a, uint16_t b) {
    return emit_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, a, b, WIRE_NONE, 0);
}

/* Scalar lowering for explicit byte-search builtins. Evaluate arguments
 * only once, including expressions with side effects. Keep loop invariants
 * in slots so the allocator sees their lifetime across the backedge. */
static ExprVal synth_scalar_bytes(uint16_t p, uint16_t q, const uint16_t *keys,
                                  unsigned n, unsigned width) {
    bool count = q == WIRE_NONE;
    int index = alloc_temp_int_slot(), total = count ? alloc_temp_int_slot() : -1;
    int inputs[10];
    uint32_t loop = alloc_label(), done = alloc_label();
    for (unsigned i = 0; i < n+2; i++) {
        if (count && i == 1) continue;
        inputs[i] = alloc_temp_int_slot();
        uint16_t v = i == 0 ? p : i == 1 ? q :
            emit_node(OP_UXTB, FLAG_PURE | FLAG_NONNEG, 0, keys[i-2], WIRE_NONE, WIRE_NONE, 0);
        emit_node(OP_FFLOP_WR, 0, 0, v, WIRE_NONE, WIRE_NONE, inputs[i]);
    }
    emit_node(OP_FFLOP_WR, 0, 0, emit_const_int(0), WIRE_NONE, WIRE_NONE, index);
    if (count) emit_node(OP_FFLOP_WR, 0, 0, emit_const_int(0), WIRE_NONE, WIRE_NONE, total);
    emit_block_label(loop);
    uint16_t pos = read_flop(index);
    uint16_t left = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U8, 0), read_flop(inputs[0]), pos, WIRE_NONE, 0);
    uint16_t right = count ? WIRE_NONE :
        emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U8, 0), read_flop(inputs[1]), pos, WIRE_NONE, 0);
    uint16_t hit = WIRE_NONE;
    for (unsigned i = 0; i < n; i += 2) {
        uint16_t match = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, left, read_flop(inputs[i+2]), WIRE_NONE, 0);
        if (!count) {
            uint16_t eq = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, right, read_flop(inputs[i+3]), WIRE_NONE, 0);
            match = emit_bool_and(match, eq);
        }
        hit = i ? emit_bool_or(hit, match) : match;
    }
    if (count) {
        uint16_t sum = emit_node(OP_ADD, FLAG_PURE | FLAG_NONNEG, 0, read_flop(total), hit, WIRE_NONE, 0);
        emit_node(OP_FFLOP_WR, 0, 0, sum, WIRE_NONE, WIRE_NONE, total);
    } else emit_cond_branch(OP_BRNZ, hit, done);
    uint16_t next = emit_node(OP_ADD_IMM, FLAG_PURE | FLAG_NONNEG, 0, pos, WIRE_NONE, WIRE_NONE, 1);
    emit_node(OP_FFLOP_WR, 0, 0, next, WIRE_NONE, WIRE_NONE, index);
    uint16_t more = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_LO, next, WIRE_NONE, WIRE_NONE, width);
    emit_cond_branch(OP_BRNZ, more, loop);
    emit_label(done);
    return (ExprVal){read_flop(count ? total : index), cf_int_type(false)};
}

/* Form one mask for up to four pairs. Keep the two input streams
 * independent so the caller can probe arbitrary byte positions. */
static uint16_t synth_pair_mask(uint16_t p, uint16_t q, int off,
                                const uint16_t *keys, unsigned n, bool arm, bool masked,
                                uint16_t *lf, uint16_t newline) {
    uint8_t vec = FLAG_PURE | FLAG_FLOAT;
    uint16_t left = emit_node(OP_VLOAD, vec, VEC_I8x16, p, WIRE_NONE, WIRE_NONE, off);
    uint16_t right = emit_node(OP_VLOAD, vec, VEC_I8x16, q, WIRE_NONE, WIRE_NONE, off);
    if (lf) *lf = emit_node(OP_VCMPEQZ, vec, VEC_I8x16, left, newline, WIRE_NONE, 0);
    if (masked) {
        /* Discard only the bits selected by the caller, independently
         * for each input. A folded letter may border punctuation. */
        left = emit_node(OP_VBIT, vec, 0, left, keys[2], WIRE_NONE, 0);
        right = emit_node(OP_VBIT, vec, 0, right, keys[3], WIRE_NONE, 0);
        n = 2;
    }
    uint16_t mask = WIRE_NONE;
    for (unsigned i = 0; i < n; i += 2) {
        uint16_t a = keys[i], b = keys[i+1];
        uint16_t hit;
        if (arm) {
            uint16_t x = emit_node(OP_VCMPEQZ, vec, VEC_I8x16, left, a, WIRE_NONE, 0);
            uint16_t y = emit_node(OP_VCMPEQZ, vec, VEC_I8x16, right, b, WIRE_NONE, 0);
            hit = emit_node(OP_VBIT, vec, 0, x, y, WIRE_NONE, 0);
        } else {
            uint16_t x = emit_node(OP_VBIT, vec, 2, left, a, WIRE_NONE, 0);
            uint16_t y = emit_node(OP_VBIT, vec, 2, right, b, WIRE_NONE, 0);
            uint16_t z = emit_node(OP_VBIT, vec, 1, x, y, WIRE_NONE, 0);
            hit = emit_node(OP_VCMPEQZ, vec, VEC_I8x16, z, WIRE_NONE, WIRE_NONE, 0);
        }
        mask = i ? emit_node(OP_VBIT, vec, 1, mask, hit, WIRE_NONE, 0) : hit;
    }
    return mask;
}

static uint16_t synth_first_lane(uint16_t bits, bool arm) {
    if (!arm) bits = emit_node(OP_OR, FLAG_PURE, 0, bits, emit_const_int(65536), WIRE_NONE, 0);
    uint16_t pos = emit_node(OP_CTZ, FLAG_PURE | FLAG_NONNEG, 0, bits, WIRE_NONE, WIRE_NONE, 0);
    if (arm) pos = emit_node(OP_LSR_IMM, FLAG_PURE | FLAG_NONNEG, 2, pos, WIRE_NONE, WIRE_NONE, 0);
    return pos;
}

static uint16_t synth_arm_lane_weights(void) {
    return emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I64x2,
                     emit_const_int(0x0804020180402010LL), WIRE_NONE, WIRE_NONE, 0);
}

static uint16_t synth_arm_byte_mask(uint16_t masks[4], uint16_t weights) {
    /* Pack 64 comparisons without a hit branch. Weight groups of
     * four lanes in alternating high and low nibbles, then ADDP
     * twice. SHRN #4 joins adjacent groups into one byte. */
    uint8_t vec = FLAG_PURE | FLAG_FLOAT;
    for (int i = 0; i < 4; i++)
        masks[i] = emit_node(OP_VBIT, vec, 0, masks[i], weights, WIRE_NONE, 0);
    uint16_t a = emit_node(OP_VADD, vec, VEC_I8x16, masks[0], masks[1], WIRE_NONE, 1);
    uint16_t b = emit_node(OP_VADD, vec, VEC_I8x16, masks[2], masks[3], WIRE_NONE, 1);
    uint16_t packed = emit_node(OP_VADD, vec, VEC_I8x16, a, b, WIRE_NONE, 1);
    return emit_node(OP_VANY, FLAG_PURE, VEC_I8x16, packed, WIRE_NONE, WIRE_NONE, 4);
}

static uint16_t synth_mask_output(uint32_t line) {
    expect_tok(TOK_COMMA, "',' before output mask");
    ExprVal out = synth_assign();
    if (out.type.ptr_depth != 1 || out.type.is_array || cf_deref_type(out.type).base != TY_U64)
        cf_die((int)line, "output mask requires a pointer to uint64_t");
    return out.wire;
}

static void synth_store_mask(uint16_t dest, uint16_t masks[4], uint16_t weights) {
    LVal lv = {LV_MEM, 0, dest, WIRE_NONE, 0, 0, make_type(TY_U64)};
    emit_mem_store(lv, synth_arm_byte_mask(masks, weights));
}

/* Each 16-byte load supplies one or two class masks and an
 * optional LF mask. Pack in address order before shifting so the
 * neighbors of a separator can lie in different NEON vectors. */
enum ByteScan { SCAN_RANGE, SCAN_FLANKED, SCAN_SET, SCAN_SETS };
static ExprVal synth_scan_mask64(uint32_t line, enum ByteScan mode) {
    bool flanked = mode == SCAN_FLANKED;
    if (g_cf.target_arch != ARCH_ARM64 || g_cf.no_simd ||
        (g_cf.cli_flags & (CLI_VERILOG | CLI_GPU_RUN | CLI_GPU_DUMP)))
        cf_die((int)line, "byte mask requires ARM64 SIMD");
    ExprVal p = synth_assign();
    if (!p.type.ptr_depth) cf_die((int)line, "byte mask expects a pointer");
    uint8_t vec = FLAG_PURE | FLAG_FLOAT;
    uint16_t keys[5], eq[4], in[4], lf[4];
    uint16_t second = WIRE_NONE;
    if (mode == SCAN_SET || mode == SCAN_SETS) {
        expect_tok(TOK_COMMA, "',' before byte tables");
        ExprVal table = synth_assign();
        if (!table.type.ptr_depth) cf_die((int)line, "byte tables require a pointer");
        keys[1] = emit_node(OP_VLOAD, vec, VEC_I8x16, table.wire, WIRE_NONE, WIRE_NONE, 0);
        keys[2] = emit_node(OP_VLOAD, vec, VEC_I8x16, table.wire, WIRE_NONE, WIRE_NONE, 16);
        if (mode == SCAN_SETS) {
            keys[3] = emit_node(OP_VLOAD, vec, VEC_I8x16, table.wire, WIRE_NONE, WIRE_NONE, 32);
            keys[4] = emit_node(OP_VLOAD, vec, VEC_I8x16, table.wire, WIRE_NONE, WIRE_NONE, 48);
            second = synth_mask_output(line);
        }
    } else for (unsigned i = flanked ? 0 : 1; i < 3; i++) {
        expect_tok(TOK_COMMA, "',' before byte");
        ExprVal x = synth_assign();
        uint16_t byte = ty_is_float(x.type) ? coerce_wire(x.wire, x.type, make_type(TY_U8)) : x.wire;
        keys[i] = emit_node(OP_VSPLAT, vec, VEC_I8x16, byte, WIRE_NONE, WIRE_NONE, 0);
    }
    uint16_t omit_left = WIRE_NONE, omit_right = WIRE_NONE;
    if (flanked) {
        expect_tok(TOK_COMMA, "',' before left exclusion mask");
        ExprVal a = synth_assign();
        omit_left = coerce_wire(a.wire, a.type, make_type(TY_U64));
        expect_tok(TOK_COMMA, "',' before right exclusion mask");
        ExprVal b = synth_assign();
        omit_right = coerce_wire(b.wire, b.type, make_type(TY_U64));
    }
    uint16_t dest = WIRE_NONE, newline = WIRE_NONE;
    if (peek_kind() == TOK_COMMA) {
        dest = synth_mask_output(line);
        newline = emit_node(OP_VSPLAT, vec, VEC_I8x16, emit_const_int(10), WIRE_NONE, WIRE_NONE, 0);
    }
    expect_tok(TOK_RPAREN, "')' after byte mask");
    for (unsigned i = 0; i < 4; i++) {
        uint16_t v = emit_node(OP_VLOAD, vec, VEC_I8x16, p.wire, WIRE_NONE, WIRE_NONE, i*16);
        if (flanked) eq[i] = emit_node(OP_VCMPEQZ, vec, VEC_I8x16, v, keys[0], WIRE_NONE, 0);
        if (dest != WIRE_NONE) lf[i] = emit_node(OP_VCMPEQZ, vec, VEC_I8x16, v, newline, WIRE_NONE, 0);
        if (mode == SCAN_SET || mode == SCAN_SETS) {
            if (mode == SCAN_SETS)
                eq[i] = emit_node(OP_VBYTESET, vec, VEC_I8x16, v, keys[3], keys[4], 0);
            in[i] = emit_node(OP_VBYTESET, vec, VEC_I8x16, v, keys[1], keys[2], 0);
            continue;
        }
        uint16_t diff = emit_node(OP_VSUB, vec, VEC_I8x16, v, keys[1], WIRE_NONE, 0);
        in[i] = emit_node(OP_VCMPEQZ, vec, VEC_I8x16, keys[2], diff, WIRE_NONE, 1);
    }
    uint16_t weights = synth_arm_lane_weights();
    if (dest != WIRE_NONE) synth_store_mask(dest, lf, weights);
    if (second != WIRE_NONE) synth_store_mask(second, eq, weights);
    uint16_t classes = synth_arm_byte_mask(in, weights);
    if (!flanked) return (ExprVal){classes, make_type(TY_U64)};
    uint16_t centers = synth_arm_byte_mask(eq, weights);
    uint16_t left = emit_node(OP_SHL_IMM, FLAG_PURE, 1, classes, WIRE_NONE, WIRE_NONE, 0);
    uint16_t right = emit_node(OP_LSR_IMM, FLAG_PURE, 1, classes, WIRE_NONE, WIRE_NONE, 0);
    left = emit_node(OP_OR, FLAG_PURE, 0, left, omit_left, WIRE_NONE, 0);
    right = emit_node(OP_OR, FLAG_PURE, 0, right, omit_right, WIRE_NONE, 0);
    uint16_t both = emit_node(OP_AND, FLAG_PURE, 0, left, right, WIRE_NONE, 0);
    return (ExprVal){emit_node(OP_AND, FLAG_PURE, 0, both, centers, WIRE_NONE, 0), make_type(TY_U64)};
}

/* Return the first matching lane or the input width. PAIR_BITS64
 * returns all lanes for a byte pair with optional per-byte masks. PAIR_LINES64
 * returns all matching lanes and stores the first stream's LF mask.
 * Both pointers must address the full 16 or 64 readable bytes. */
enum PairSearch { PAIR_FIRST16, PAIR_FIRST64, PAIR_MASKED64, PAIR_BITS64, PAIR_LINES64, PAIR_MASKED_LINES64, PAIR_CHOICES64 };
static ExprVal synth_pair_search(uint32_t line, enum PairSearch mode) {
    bool bulk = mode != PAIR_FIRST16;
    bool masked = mode == PAIR_MASKED64 || mode == PAIR_MASKED_LINES64;
    bool choices = mode == PAIR_CHOICES64;
    bool lines = choices || mode == PAIR_LINES64 || mode == PAIR_MASKED_LINES64;
    bool arm = g_cf.target_arch == ARCH_ARM64;
    if ((!arm && g_cf.target_arch != ARCH_X64) || (g_cf.cli_flags & (CLI_VERILOG | CLI_GPU_RUN | CLI_GPU_DUMP)))
        cf_die((int)line, "byte pair search requires ARM64 or x86-64");
    ExprVal p = synth_assign();
    expect_tok(TOK_COMMA, "',' between input pointers");
    ExprVal q = synth_assign();
    if (!p.type.ptr_depth || !q.type.ptr_depth)
        cf_die((int)line, "byte pair search expects two pointers");
    /* Put the output before a variable-length list of pairs. */
    uint16_t dest = choices ? synth_mask_output(line) : WIRE_NONE;
    bool bits_only = mode == PAIR_BITS64;
    unsigned limit = bits_only ? 4 : !lines || choices ? 8 : masked ? 4 : 2;
    uint16_t bytes[8];
    unsigned n = 0;
    do {
        expect_tok(TOK_COMMA, "',' before byte pair");
        ExprVal x = synth_assign();
        expect_tok(TOK_COMMA, "',' between bytes");
        ExprVal y = synth_assign();
        /* VSPLAT.16B reads just the low byte of an integer. */
        bytes[n++] = ty_is_float(x.type) ? coerce_wire(x.wire, x.type, make_type(TY_U8)) : x.wire;
        bytes[n++] = ty_is_float(y.type) ? coerce_wire(y.wire, y.type, make_type(TY_U8)) : y.wire;
    } while (n < limit && peek_kind() == TOK_COMMA);
    if (bits_only) {
        if (!arm || g_cf.no_simd) cf_die((int)line, "pair mask requires ARM64 SIMD");
        masked = n == 4;
    }
    uint16_t newline = WIRE_NONE, lf[4];
    if (lines) {
        if (!arm || g_cf.no_simd) cf_die((int)line, "pair line mask requires ARM64 SIMD");
        if (!choices) dest = synth_mask_output(line);
        newline = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I8x16, emit_const_int(10), WIRE_NONE, WIRE_NONE, 0);
    }
    expect_tok(TOK_RPAREN, "')' after byte pairs");
    if (masked && (n != 4 || g_cf.no_simd))
        cf_die((int)line, "masked pair requires SIMD, two bytes and two masks");
    if (g_cf.no_simd) return synth_scalar_bytes(p.wire, q.wire, bytes, n, bulk ? 64 : 16);
    uint16_t keys[8];
    for (unsigned i = 0; i < n; i++)
        keys[i] = emit_node(OP_VSPLAT, FLAG_PURE | FLAG_FLOAT, VEC_I8x16,
                            bytes[i], WIRE_NONE, WIRE_NONE, 0);
    uint16_t masks[4];
    for (unsigned i = 0; i < (bulk ? 4u : 1u); i++)
        masks[i] = synth_pair_mask(p.wire, q.wire, i*16, keys, n, arm, masked, lines ? &lf[i] : NULL, newline);
    /* ARM64 returns a nibble per comparison, PMOVMSKB a single bit. */
    if (!bulk) {
        uint16_t bits = emit_node(OP_VANY, FLAG_PURE, VEC_I8x16, masks[0], WIRE_NONE, WIRE_NONE, arm ? 4 : 0);
        return (ExprVal){synth_first_lane(bits, arm), cf_int_type(false)};
    }

    if (arm) {
        uint16_t weights = synth_arm_lane_weights();
        if (lines) synth_store_mask(dest, lf, weights);
        uint16_t bits = synth_arm_byte_mask(masks, weights);
        if (lines || bits_only) return (ExprVal){bits, make_type(TY_U64)};
        uint16_t lane = emit_node(OP_CTZ, FLAG_PURE | FLAG_NONNEG, 0, bits, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){lane, cf_int_type(false)};
    }

    /* A miss needs just one scalar test. Only materialize the four
     * individual masks on a hit, without reading either stream again. */
    uint16_t lo = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 1, masks[0], masks[1], WIRE_NONE, 0);
    uint16_t hi = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 1, masks[2], masks[3], WIRE_NONE, 0);
    uint16_t mask = emit_node(OP_VBIT, FLAG_PURE | FLAG_FLOAT, 1, lo, hi, WIRE_NONE, 0);
    uint16_t any = emit_node(OP_VANY, FLAG_PURE, VEC_I8x16, mask, WIRE_NONE, WIRE_NONE, 0);
    int slot = alloc_temp_int_slot();
    uint32_t done = alloc_label();
    emit_node(OP_FFLOP_WR, 0, 0, emit_const_int(64), WIRE_NONE, WIRE_NONE, slot);
    emit_cond_branch(OP_BRZ, any, done);
    uint16_t bits = emit_node(OP_VANY, FLAG_PURE, VEC_I8x16, masks[3], WIRE_NONE, WIRE_NONE, 0);
    uint16_t base = emit_const_int(48);
    for (int i = 2; i >= 0; i--) {
        uint16_t prev = emit_node(OP_VANY, FLAG_PURE, VEC_I8x16, masks[i], WIRE_NONE, WIRE_NONE, 0);
        uint16_t hit = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, prev, WIRE_NONE, WIRE_NONE, 0);
        bits = emit_node(OP_MUX, FLAG_PURE, 0, prev, bits, hit, 0);
        base = emit_node(OP_MUX, FLAG_PURE | FLAG_NONNEG, 0, emit_const_int(i*16), base, hit, 0);
    }
    uint16_t pos = emit_node(OP_ADD, FLAG_PURE | FLAG_NONNEG, 0, base, synth_first_lane(bits, false), WIRE_NONE, 0);
    emit_node(OP_FFLOP_WR, 0, 0, pos, WIRE_NONE, WIRE_NONE, slot);
    flush_and_invalidate_flops();
    emit_label(done);
    return (ExprVal){emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_NONNEG, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, slot),
                     cf_int_type(false)};
}

/* Count occurrences of one byte in 16 or 64 readable bytes. NEON masks
 * contain -1 for each hit, so their negated sum fits in one byte. */
static ExprVal synth_count_byte(uint32_t line, unsigned size) {
    bool arm = g_cf.target_arch == ARCH_ARM64;
    if ((!arm && g_cf.target_arch != ARCH_X64) || (g_cf.cli_flags & (CLI_VERILOG | CLI_GPU_RUN | CLI_GPU_DUMP)))
        cf_die((int)line, "__builtin_cf_count_byte%u requires ARM64 or x86-64", size);
    ExprVal p = synth_assign();
    if (!p.type.ptr_depth) cf_die((int)line, "byte count expects a pointer");
    expect_tok(TOK_COMMA, "',' before byte");
    ExprVal x = synth_assign();
    expect_tok(TOK_RPAREN, "')' after byte");
    uint8_t vec = FLAG_PURE | FLAG_FLOAT;
    uint16_t byte = ty_is_float(x.type) ? coerce_wire(x.wire, x.type, make_type(TY_U8)) : x.wire;
    if (g_cf.no_simd) return synth_scalar_bytes(p.wire, WIRE_NONE, &byte, 1, size);
    uint16_t key = emit_node(OP_VSPLAT, vec, VEC_I8x16, byte, WIRE_NONE, WIRE_NONE, 0);
    uint16_t sum = WIRE_NONE;
    for (unsigned off = 0; off < size; off += 16) {
        uint16_t v = emit_node(OP_VLOAD, vec, VEC_I8x16, p.wire, WIRE_NONE, WIRE_NONE, off);
        if (!arm) v = emit_node(OP_VBIT, vec, 2, v, key, WIRE_NONE, 0);
        uint16_t eq = emit_node(OP_VCMPEQZ, vec, VEC_I8x16, v, arm ? key : WIRE_NONE, WIRE_NONE, 0);
        if (arm) {
            sum = off ? emit_node(OP_VADD, vec, VEC_I8x16, sum, eq, WIRE_NONE, 0) : eq;
        } else {
            uint16_t bits = emit_node(OP_VANY, FLAG_PURE, VEC_I8x16, eq, WIRE_NONE, WIRE_NONE, 0);
            if (off) {
                bits = emit_node(OP_SHL_IMM, FLAG_PURE, off, bits, WIRE_NONE, WIRE_NONE, 0);
                bits = emit_node(OP_OR, FLAG_PURE, 0, sum, bits, WIRE_NONE, 0);
            }
            sum = bits;
        }
    }
    if (arm) {
        sum = emit_node(OP_VHSUM, FLAG_PURE, VEC_I8x16, sum, WIRE_NONE, WIRE_NONE, 0);
        sum = emit_node(OP_NEG, FLAG_PURE, 0, sum, WIRE_NONE, WIRE_NONE, 0);
        sum = emit_node(OP_AND, FLAG_PURE | FLAG_NONNEG, 0, sum, emit_const_int(255), WIRE_NONE, 0);
    } else sum = emit_node(OP_POPCNT, FLAG_PURE | FLAG_NONNEG, 0, sum, WIRE_NONE, WIRE_NONE, 0);
    return (ExprVal){sum, cf_int_type(false)};
}

/* __builtin_{add,sub,mul}_overflow: store the wrapped result through the
 * destination pointer and yield whether the mathematical result fits its
 * type. */
static ExprVal synth_overflow_builtin(enum OverflowOp op, uint32_t line, bool type_only) {
    ExprVal a = synth_assign();
    expect_tok(TOK_COMMA, "',' before the second operand");
    ExprVal b = synth_assign();
    expect_tok(TOK_COMMA, "',' before the result pointer");
    CType res;
    uint16_t out_wire = WIRE_NONE;
    if (type_only) {
        /* __builtin_*_overflow_p: the third argument supplies only its
         * type and is not evaluated. */
        uint32_t saved_nodes = g_cf.node_count;
        ExprVal t = synth_assign();
        g_cf.node_count = saved_nodes;
        res = t.type;
        if (res.ptr_depth || res.is_array || res.base < TY_BOOL || res.base > TY_U64)
            cf_die((int)line, "the result type argument must be an integer type");
    } else {
        ExprVal out = synth_assign();
        out_wire = out.wire;
        res = cf_deref_type(out.type);
        if (out.type.ptr_depth != 1 || out.type.is_array || res.ptr_depth || res.is_array ||
            res.base < TY_BOOL || res.base > TY_U64)
            cf_die((int)line, "the result argument must point to an integer");
    }
    expect_tok(TOK_RPAREN, "')' after the result pointer");

    bool is_signed = !ty_is_unsigned(res);
    CType work = make_type(is_signed ? TY_I64 : TY_U64);
    uint16_t aw = coerce_wire(a.wire, a.type, work);
    uint16_t bw = coerce_wire(b.wire, b.type, work);
    uint8_t opcode = op == OVERFLOW_ADD ? OP_ADD : op == OVERFLOW_SUB ? OP_SUB : OP_MUL;
    uint16_t sum = emit_node(opcode, FLAG_PURE, 0, aw, bw, WIRE_NONE, 0);
    if (!type_only) {
        LVal lv = {LV_MEM, 0, out_wire, WIRE_NONE, 0, 0, res};
        emit_mem_store(lv, coerce_wire(sum, work, res));
    }

    unsigned width = (unsigned)cf_type_size(res) * 8;
    if (width < 64) {
        /* The operands were widened to 64 bits, so the wrapped sum only
         * needs to be range-checked against the destination type. */
        int64_t max = is_signed ? (int64_t)((1ULL << (width - 1)) - 1)
                                : (int64_t)((1ULL << width) - 1);
        uint16_t hi = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL,
                                is_signed ? CC_GT : CC_HI, sum, emit_const_int(max),
                                WIRE_NONE, 0);
        if (!is_signed) return (ExprVal){hi, make_type(TY_BOOL)};
        uint16_t lo = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, sum,
                                emit_const_int(-(int64_t)(1ULL << (width - 1))),
                                WIRE_NONE, 0);
        return (ExprVal){emit_bool_or(lo, hi), make_type(TY_BOOL)};
    }

    uint16_t overflow;
    if (op == OVERFLOW_ADD) {
        if (is_signed) {
            uint16_t signs = emit_node(OP_AND, FLAG_PURE, 0,
                                       emit_node(OP_XOR, FLAG_PURE, 0, aw, sum, WIRE_NONE, 0),
                                       emit_node(OP_XOR, FLAG_PURE, 0, bw, sum, WIRE_NONE, 0),
                                       WIRE_NONE, 0);
            overflow = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_LT, signs,
                                 WIRE_NONE, WIRE_NONE, 0);
        } else {
            overflow = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, sum, aw, WIRE_NONE, 0);
        }
    } else if (op == OVERFLOW_SUB) {
        if (is_signed) {
            uint16_t signs = emit_node(OP_AND, FLAG_PURE, 0,
                                       emit_node(OP_XOR, FLAG_PURE, 0, aw, bw, WIRE_NONE, 0),
                                       emit_node(OP_XOR, FLAG_PURE, 0, aw, sum, WIRE_NONE, 0),
                                       WIRE_NONE, 0);
            overflow = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_LT, signs,
                                 WIRE_NONE, WIRE_NONE, 0);
        } else {
            overflow = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, aw, bw, WIRE_NONE, 0);
        }
    } else {
        /* |a| * |b| overflows when it exceeds the largest magnitude the
         * destination sign allows: 2^63-1 positive, 2^63 negative. Check
         * |b| > limit / |a| without dividing by zero. */
        uint16_t ua = is_signed ? unsigned_magnitude(aw) : aw;
        uint16_t ub = is_signed ? unsigned_magnitude(bw) : bw;
        uint16_t limit = emit_const_int(-1);
        if (is_signed) {
            uint16_t negative = emit_node(OP_LSR_IMM, FLAG_PURE, 63,
                                          emit_node(OP_XOR, FLAG_PURE, 0, aw, bw, WIRE_NONE, 0),
                                          WIRE_NONE, WIRE_NONE, 0);
            limit = emit_node(OP_ADD, FLAG_PURE, 0, emit_const_int(INT64_MAX), negative,
                              WIRE_NONE, 0);
        }
        uint16_t nonzero = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, ua,
                                     WIRE_NONE, WIRE_NONE, 0);
        uint16_t divisor = emit_node(OP_OR, FLAG_PURE, 0, ua,
                                     emit_node(OP_XOR, FLAG_PURE, 0, nonzero,
                                               emit_const_int(1), WIRE_NONE, 0),
                                     WIRE_NONE, 0);
        uint16_t quotient = emit_node(OP_UDIV, FLAG_PURE, 0, limit, divisor, WIRE_NONE, 0);
        uint16_t too_big = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HI, ub, quotient,
                                     WIRE_NONE, 0);
        overflow = emit_bool_and(nonzero, too_big);
    }
    return (ExprVal){overflow, make_type(TY_BOOL)};
}

static void skip_generic_assoc_expr(void);

/* Runtime offsetof: like parse_offsetof_args but array subscripts may be
 * runtime expressions (container_of with node[idx]). Constant subscripts
 * fold into the offset; others emit mul/add wire arithmetic. */
static ExprVal parse_offsetof_runtime(void) {
    CType type = cf_parse_type_name();
    expect_tok(TOK_COMMA, "',' before offsetof member designator");
    uint64_t acc_const = 0;
    uint16_t acc_wire = WIRE_NONE;
    bool first = true;
    for (;;) {
        if (first || peek_kind() == TOK_DOT) {
            if (!first) cf_token_pos++;
            if (!ty_is_struct(type) || !type_record(type)->defined)
                cf_die((int)cur_line(), "member designator requires a complete struct or union");
            if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected member name");
            RecordMember member = require_field(type_record(type), tok_name(cur_tok()));
            cf_token_pos++;
            if (member.field->bit_size) cf_die((int)cur_line(), "bit-field has no addressable offset");
            acc_const += member.offset;
            type = member.field->type;
            first = false;
        } else if (peek_kind() == TOK_LBRACK) {
            if (!type.is_array || type.ptr_to_arr)
                cf_die((int)cur_line(), "subscript requires an array object");
            cf_token_pos++;
            ExprVal idx = synth_expr();
            expect_tok(TOK_RBRACK, "']' after offsetof subscript");
            type = cf_deref_type(type);
            uint64_t esz = cf_type_size(type);
            const Node *nd = idx.wire != WIRE_NONE ? &g_cf.nodes[idx.wire] : NULL;
            if (nd && nd->op == OP_CONST) {
                acc_const += (uint64_t)g_cf.consts[nd->imm] * esz;
            } else {
                uint16_t iw = convert_value(idx.wire, idx.type, word_int_type(true));
                if (esz != 1) {
                    uint16_t ew = emit_const_int((int64_t)esz);
                    iw = emit_node(OP_MUL, FLAG_PURE, 0, iw, ew, WIRE_NONE, 0);
                }
                acc_wire = acc_wire == WIRE_NONE ? iw
                    : emit_node(OP_ADD, FLAG_PURE, 0, acc_wire, iw, WIRE_NONE, 0);
            }
        } else {
            break;
        }
    }
    expect_tok(TOK_RPAREN, "')' after offsetof");
    uint16_t result = acc_wire;
    if (result == WIRE_NONE) {
        result = emit_const_int((int64_t)acc_const);
    } else if (acc_const) {
        result = emit_node(OP_ADD, FLAG_PURE, 0, result,
                           emit_const_int((int64_t)acc_const), WIRE_NONE, 0);
    }
    return (ExprVal){result, word_int_type(true)};
}

static bool synth_inline_always(int cid, uint16_t *args, unsigned nargs, ExprVal *out);

static CF_NOINLINE ExprVal synth_call_by_name(CfStr name, uint32_t line, uint32_t bucket) {
    uint32_t token = cf_token_pos - 1;
    expect_tok(TOK_LPAREN, "'('");

    if (s_generated_source && cf_str_eq(name, CF_STR_LIT("__cf_i64_from_bits"))) {
        ExprVal bits = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        if (bits.type.base != TY_U64 || bits.type.ptr_depth || bits.type.is_array)
            cf_die((int)line, "__cf_i64_from_bits requires an unsigned 64-bit integer");
        /* Signedness is carried by uses of the wire. All 64 bits survive. */
        return (ExprVal){bits.wire, make_type(TY_I64)};
    }
    /* __builtin_memcpy/memmove/memset/memcmp are plain calls to the library
     * symbols of the same name (the kernel provides its own); the string
     * folder in finish_call_by_name still applies when they are known. */
    {
        static const char *const mem_alias[][2] = {
            {"__builtin_memcpy", "memcpy"}, {"__builtin_memmove", "memmove"},
            {"__builtin_memset", "memset"}, {"__builtin_memcmp", "memcmp"},
            {"__builtin_strlen", "strlen"},
        };
        for (size_t i = 0; i < sizeof(mem_alias) / sizeof(mem_alias[0]); i++)
            if (cf_str_eq(name, cf_str_cstr(mem_alias[i][0]))) {
                name = cf_str_cstr(mem_alias[i][1]);
                bucket = cf_str_hash(name) & (SYM_HASH_BUCKETS - 1);
#ifndef CF_EMBED
                /* GCC accepts the builtin with no declaration in scope;
                 * supply the standard prototype when the program has not. */
                if (cf_synth_find_symbol(SYM_EXTERN, name) < 0 &&
                    cf_synth_find_symbol(SYM_GLOBAL, name) < 0 &&
                    cf_synth_find_symbol(SYM_CORE, name) < 0) {
                    if (g_cf.extern_count >= MAX_EXTERNS) cf_die((int)line, "too many externs");
                    int eid = (int)g_cf.extern_count++;
                    ExternFn *fn = &g_cf.externs[eid];
                    memset(fn, 0, sizeof(*fn));
                    sym_index_add(SYM_EXTERN, eid, cf_str_terminate(fn->name, name));
                    bool is_memcmp = cf_str_eq(name, CF_STR_LIT("memcmp"));
                    bool is_memset = cf_str_eq(name, CF_STR_LIT("memset"));
                    bool is_strlen = cf_str_eq(name, CF_STR_LIT("strlen"));
                    fn->ret_type = make_type(is_memcmp ? TY_I32 : TY_VOID);
                    if (is_strlen) fn->ret_type = word_int_type(true);
                    else if (!is_memcmp) fn->ret_type = cf_ptr_to(make_type(TY_VOID));
                    fn->num_params = is_strlen ? 1 : 3;
                    fn->param_offset = cf_reserve_param_types(fn->num_params);
                    CType *params = g_cf.param_types + fn->param_offset;
                    params[0] = cf_ptr_to(make_type(TY_VOID));
                    if (!is_strlen) {
                        params[1] = is_memset ? cf_int_type(false) : cf_ptr_to(make_type(TY_VOID));
                        params[2] = word_int_type(true);
                    }
                }
#endif
                break;
            }
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_constant_p")))
        return (ExprVal){emit_const_int(builtin_constant_p_arg()), make_type(TY_I32)};
    if (cf_str_eq(name, CF_STR_LIT("__builtin_object_size"))) {
        skip_builtin_call_args();
        return (ExprVal){emit_const_int(-1), word_int_type(true)};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_choose_expr"))) {
        ConstInt cond = parse_const_cond(true);
        expect_tok(TOK_COMMA, "',' in __builtin_choose_expr");
        uint32_t yes_pos = cf_token_pos;
        skip_generic_assoc_expr();
        expect_tok(TOK_COMMA, "',' in __builtin_choose_expr");
        uint32_t no_pos = cf_token_pos;
        skip_generic_assoc_expr();
        expect_tok(TOK_RPAREN, "')' after __builtin_choose_expr");
        uint32_t end_pos = cf_token_pos;
        cf_token_pos = const_truth(cond) ? yes_pos : no_pos;
        ExprVal chosen = synth_assign();
        cf_token_pos = end_pos;
        return chosen;
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_types_compatible_p"))) {
        CType ta = cf_parse_type_name();
        expect_tok(TOK_COMMA, "',' in __builtin_types_compatible_p");
        CType tb = cf_parse_type_name();
        expect_tok(TOK_RPAREN, "')' after __builtin_types_compatible_p");
        return (ExprVal){emit_const_int(cf_const_types_compatible(ta, tb)), make_type(TY_I32)};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_unreachable")) ||
        cf_str_eq(name, CF_STR_LIT("__builtin_trap"))) {
        expect_tok(TOK_RPAREN, "')' after builtin");
        /* ud2 on x86, permanently-undefined instruction elsewhere: control
         * must never fall through either builtin. */
        if (g_cf.target_arch == ARCH_X64 || g_cf.target_arch == ARCH_X86)
            emit_node(OP_ASM_FIXED, 0, 2, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0x0B0F);
        else if (g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_RV64)
            emit_node(OP_ASM_FIXED, 0, 4, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        else
            emit_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){emit_const_int(0), make_type(TY_VOID)};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_frame_address"))) {
        int64_t level = cf_parse_const_expr();
        expect_tok(TOK_RPAREN, "')' after __builtin_frame_address");
        if (g_cf.target_arch != ARCH_X64 && g_cf.target_arch != ARCH_X86)
            cf_die((int)line, "__builtin_frame_address requires the x86-64/IA-32 emitter");
        if (level < 0 || level > 32)
            cf_die((int)line, "__builtin_frame_address level out of range");
        uint16_t addr = emit_node(OP_FRAME_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)level);
        return (ExprVal){addr, addr_of_type(make_type(TY_VOID))};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_offsetof")))
        return parse_offsetof_runtime();
    if (cf_str_eq(name, CF_STR_LIT("__builtin_isinf"))) return synth_float_classification(FLOAT_INFINITY);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_isnan"))) return synth_float_classification(FLOAT_NAN);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_isfinite"))) return synth_float_classification(FLOAT_FINITE);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_signbit"))) return synth_float_classification(FLOAT_SIGN);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_complex"))) {
        ExprVal re = synth_assign();
        expect_tok(TOK_COMMA, "',' between the real and imaginary parts");
        ExprVal im = synth_assign();
        expect_tok(TOK_RPAREN, "')' after __builtin_complex");
        CType elem = usual_arith_type(re.type, im.type);
        if (!ty_is_float(elem) && !ty_is_quad(elem)) elem = make_type(TY_F64);
        re.wire = coerce_wire(re.wire, re.type, elem);
        im.wire = coerce_wire(im.wire, im.type, elem);
        CType ct = cf_complex_type(elem);
        return (ExprVal){complex_make(ct, re.wire, im.wire), ct};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_creal")) || cf_str_eq(name, CF_STR_LIT("__builtin_cimag"))) {
        bool imaginary = cf_str_eq(name, CF_STR_LIT("__builtin_cimag"));
        ExprVal v = synth_assign();
        expect_tok(TOK_RPAREN, "')' after the complex-part builtin");
        if (!cf_type_is_complex(v.type)) {
            if (!imaginary) return v;
            CType elem = usual_arith_type(v.type, make_type(TY_F64));
            return (ExprVal){complex_zero(elem), elem};
        }
        CType elem = cf_complex_element(v.type);
        return (ExprVal){complex_part_load(v.type, v.wire, imaginary), elem};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_conj"))) {
        ExprVal v = synth_assign();
        expect_tok(TOK_RPAREN, "')' after __builtin_conj");
        if (!cf_type_is_complex(v.type)) return v;
        CType elem = cf_complex_element(v.type);
        uint16_t re = complex_part_load(v.type, v.wire, false);
        uint16_t im = complex_negate(elem, complex_part_load(v.type, v.wire, true));
        return (ExprVal){complex_make(v.type, re, im), v.type};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_expect"))) {
        ExprVal value = synth_assign();
        expect_tok(TOK_COMMA, "',' before the expected value");
        (void)cf_parse_const_expr();
        expect_tok(TOK_RPAREN, "')'");
        /* CFabric currently has no branch probability hints. */
        CType type = make_type(TY_I64);
        return (ExprVal){coerce_wire(value.wire, value.type, type), type};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_return_address"))) {
        if ((g_cf.target_arch != ARCH_X86 && g_cf.target_arch != ARCH_X64) ||
            (g_cf.cli_flags & CLI_VERILOG))
            cf_die((int)line, "__builtin_return_address requires the x86-64/IA-32 emitter");
        int64_t level = cf_parse_const_expr();
        expect_tok(TOK_RPAREN, "')'");
        if (level < 0 || level > 32)
            cf_die((int)line, "__builtin_return_address level out of range");
        uint16_t address = emit_node(OP_RET_ADDR, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)level);
        return (ExprVal){address, addr_of_type(make_type(TY_VOID))};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_extract_return_addr")) ||
        cf_str_eq(name, CF_STR_LIT("__builtin_frob_return_addr"))) {
        /* On x86-64/IA-32 GCC compiles both to the identity. */
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        CType pt = addr_of_type(make_type(TY_VOID));
        return (ExprVal){coerce_wire(a.wire, a.type, pt), pt};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_alloca"))) {
        cf_require_dynamic_stack((int)line);
        ExprVal count = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t size = coerce_wire(count.wire, count.type, make_type(TY_U64));
        uint16_t address = emit_node(OP_ALLOCA, 0, 0, size, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){address, addr_of_type(make_type(TY_VOID))};
    }

    if (cf_str_eq(name, CF_STR_LIT("__builtin_ffs")) || cf_str_eq(name, CF_STR_LIT("__builtin_ffsll"))) {
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, make_type(TY_U32));
        uint16_t z = emit_node(OP_CTZ, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        uint16_t zp1 = emit_node(OP_ADD_IMM, FLAG_PURE | FLAG_NONNEG, 0, z, WIRE_NONE, WIRE_NONE, 1);
        uint16_t nz = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, w, WIRE_NONE, WIRE_NONE, 0);
        uint16_t count = emit_node(OP_MUX, FLAG_PURE | FLAG_NONNEG, 0, zp1, emit_const_int(0), nz, 0);
        return (ExprVal){count, cf_int_type(false)};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_prefetch"))) {
        (void)synth_assign();
        while (peek_kind() == TOK_COMMA) {
            cf_token_pos++;
            (void)synth_assign();
        }
        expect_tok(TOK_RPAREN, "')'");
        return (ExprVal){emit_const_int(0), make_type(TY_VOID)};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_cfabric_bf16")) ||
        cf_str_eq(name, CF_STR_LIT("__builtin_cfabric_fp16"))) {
        bool half = cf_str_eq(name, CF_STR_LIT("__builtin_cfabric_fp16"));
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        if (a.type.base != TY_U16 || a.type.ptr_depth || a.type.is_array)
            cf_die((int)line, "packed conversion requires an unsigned short");
        /* PTX wires already hold raw IEEE bits. Keep the conversion in
         * registers so the kernel needs no per-thread stack slot. */
        if (g_cf.target_arch == ARCH_CUDA) {
            CType fp = make_type(TY_F32);
            return (ExprVal){typed_libcall(half ? "cf_cuda_from_f16" : "cf_cuda_from_bf16", fp, &a, 1), fp};
        }
        if (half) {
            CType fp = make_type(TY_F32);
            if (g_cf.target_arch == ARCH_METAL)
                return (ExprVal){typed_libcall("cf_metal_from_f16", fp, &a, 1), fp};
            if (g_cf.target_arch == ARCH_HIP)
                return (ExprVal){typed_libcall("cf_hip_from_f16", fp, &a, 1), fp};
            if (g_cf.target_arch != ARCH_ARM64 && !x64_target_f16c())
                cf_die((int)line, "FP16 conversion requires ARM64, x64 v3, HIP, Metal or CUDA");
            return (ExprVal){emit_node(OP_F16_F32, FLAG_PURE | FLAG_FLOAT | FLAG_F32, 0,
                                       a.wire, WIRE_NONE, WIRE_NONE, 0), fp};
        }
        /* Scalar remainder or non-SIMD target. Preserve all exponent and
         * payload bits by reinterpreting the shifted word as FP32. */
        uint16_t bits = emit_node(OP_SHL_IMM, FLAG_PURE, 16, a.wire, WIRE_NONE, WIRE_NONE, 0);
        if (g_cf.target_arch == ARCH_ARM64)
            return (ExprVal){emit_node(OP_BITS_F32, FLAG_PURE | FLAG_FLOAT | FLAG_F32, 0,
                                       bits, WIRE_NONE, WIRE_NONE, 0), make_type(TY_F32)};
        uint16_t slot = wide_slot();
        emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U32, 0), wide_addr(slot), WIRE_NONE, bits, 0);
        uint16_t fp = emit_node(OP_MEM_LD, FLAG_FLOAT | FLAG_F32, MEM_AUX(MEM_F32, 0) | MEM_AUX_VOLATILE,
                                wide_addr(slot), WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){fp, make_type(TY_F32)};
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_bswap16"))) return synth_bswap(2, line);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_bswap32"))) return synth_bswap(4, line);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_bswap64"))) return synth_bswap(8, line);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_add_overflow"))) return synth_overflow_builtin(OVERFLOW_ADD, line, false);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_sub_overflow"))) return synth_overflow_builtin(OVERFLOW_SUB, line, false);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_mul_overflow"))) return synth_overflow_builtin(OVERFLOW_MUL, line, false);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_add_overflow_p"))) return synth_overflow_builtin(OVERFLOW_ADD, line, true);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_sub_overflow_p"))) return synth_overflow_builtin(OVERFLOW_SUB, line, true);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_mul_overflow_p"))) return synth_overflow_builtin(OVERFLOW_MUL, line, true);

    if (CF_STR_PREFIX_GT_LIT(name.ptr, name.len, "__builtin_ptrauth_")) return synth_ptrauth_builtin(name, line);

    if (cf_str_eq(name, CF_STR_LIT("va_start")) || cf_str_eq(name, CF_STR_LIT("va_arg")) ||
        cf_str_eq(name, CF_STR_LIT("va_end")) || cf_str_eq(name, CF_STR_LIT("va_copy")))
        return synth_va_call(name, line);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_va_start")))
        return synth_va_call(CF_STR_LIT("va_start"), line);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_va_arg")))
        return synth_va_call(CF_STR_LIT("va_arg"), line);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_va_end")))
        return synth_va_call(CF_STR_LIT("va_end"), line);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_va_copy")))
        return synth_va_call(CF_STR_LIT("va_copy"), line);

    ExprVal atomic;
    if (synth_more_atomic_builtins(name, line, &atomic)) return atomic;
    if (cf_str_eq(name, CF_STR_LIT("__atomic_thread_fence"))) return synth_atomic_fence(true, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_fetch_add")))
        return synth_atomic_builtin(OP_ATOMIC_ADD, ATOMIC_RMW_ADD, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_fetch_sub")))
        return synth_atomic_builtin(OP_ATOMIC_ADD, ATOMIC_RMW_SUB, line);
    if (cf_str_eq(name, CF_STR_LIT("__cf_atomic_fetch_add")))
        return synth_atomic_builtin(OP_ATOMIC_ADD, ATOMIC_RMW_C11_ADD, line);
    if (cf_str_eq(name, CF_STR_LIT("__cf_atomic_fetch_sub")))
        return synth_atomic_builtin(OP_ATOMIC_ADD, ATOMIC_RMW_C11_SUB, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_fetch_and")))
        return synth_atomic_builtin(OP_ATOMIC_RMW, ATOMIC_RMW_AND, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_fetch_or")))
        return synth_atomic_builtin(OP_ATOMIC_RMW, ATOMIC_RMW_OR, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_fetch_xor")))
        return synth_atomic_builtin(OP_ATOMIC_RMW, ATOMIC_RMW_XOR, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_exchange_n")))
        return synth_atomic_builtin(OP_ATOMIC_RMW, ATOMIC_RMW_EXCHANGE, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_compare_exchange_n")))
        return synth_atomic_compare_exchange(line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_load_n")))
        return synth_atomic_builtin(OP_ATOMIC_LD, ATOMIC_RMW_ADD, line);
    if (cf_str_eq(name, CF_STR_LIT("__atomic_store_n")))
        return synth_atomic_builtin(OP_ATOMIC_ST, ATOMIC_RMW_ADD, line);

    /* Hardware Math & Bare-Metal Built-in Intrinsics */
    if (cf_str_eq(name, CF_STR_LIT("__builtin_cf_count_byte16")))
        return synth_count_byte(line, 16);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_cf_count_byte64")))
        return synth_count_byte(line, 64);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_cf_range_mask64")))
        return synth_scan_mask64(line, SCAN_RANGE);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_cf_sets_mask64")))
        return synth_scan_mask64(line, SCAN_SETS);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_cf_set_mask64")))
        return synth_scan_mask64(line, SCAN_SET);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_cf_flanked_mask64")))
        return synth_scan_mask64(line, SCAN_FLANKED);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_cf_first_pair16")))
        return synth_pair_search(line, PAIR_FIRST16);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_cf_first_pair64")))
        return synth_pair_search(line, PAIR_FIRST64);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_cf_pair_mask64")))
        return synth_pair_search(line, PAIR_BITS64);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_cf_masked_pair64")))
        return synth_pair_search(line, PAIR_MASKED64);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_cf_choices_lines64")))
        return synth_pair_search(line, PAIR_CHOICES64);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_cf_masked_pair_lines64")))
        return synth_pair_search(line, PAIR_MASKED_LINES64);
    if (cf_str_eq(name, CF_STR_LIT("__builtin_cf_pair_lines64")))
        return synth_pair_search(line, PAIR_LINES64);
    if (cf_str_eq(name, CF_STR_LIT("sqrt")) || cf_str_eq(name, CF_STR_LIT("sqrtf"))) {
        bool f32 = name.len == sizeof("sqrtf") - 1;
        CType ty = make_type(f32 ? TY_F32 : TY_F64);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, ty);
        ExprVal r = { emit_node(OP_FSQRT, FLAG_PURE | type_wire_flags(ty), 0, w, WIRE_NONE, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("fabs")) || cf_str_eq(name, CF_STR_LIT("fabsf"))) {
        bool f32 = name.len == sizeof("fabsf") - 1;
        CType ty = make_type(f32 ? TY_F32 : TY_F64);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, ty);
        ExprVal r = { emit_node(OP_FABS, FLAG_PURE | type_wire_flags(ty), 0, w, WIRE_NONE, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("floor")) || cf_str_eq(name, CF_STR_LIT("floorf"))) {
        bool f32 = name.len == sizeof("floorf") - 1;
        CType ty = make_type(f32 ? TY_F32 : TY_F64);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, ty);
        ExprVal r = { emit_node(OP_FFLOOR, FLAG_PURE | type_wire_flags(ty), 0, w, WIRE_NONE, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("fmin")) || cf_str_eq(name, CF_STR_LIT("fminf")) ||
        cf_str_eq(name, CF_STR_LIT("fmax")) || cf_str_eq(name, CF_STR_LIT("fmaxf"))) {
        bool f32 = name.len == sizeof("fminf") - 1;
        bool is_max = (name.ptr[2] == 'a');
        CType ty = make_type(f32 ? TY_F32 : TY_F64);
        ExprVal a = synth_assign(); expect_tok(TOK_COMMA, "','");
        ExprVal b = synth_assign(); expect_tok(TOK_RPAREN, "')'");
        uint16_t wa = coerce_wire(a.wire, a.type, ty);
        uint16_t wb = coerce_wire(b.wire, b.type, ty);
        ExprVal r = { emit_node(is_max ? OP_FMAX : OP_FMIN, FLAG_PURE | type_wire_flags(ty), 0,
                                wa, wb, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("__builtin_popcount")) || cf_str_eq(name, CF_STR_LIT("__builtin_popcountl")) ||
        cf_str_eq(name, CF_STR_LIT("__builtin_popcountll"))) {
        /* The parameter is unsigned int (suffix 0), unsigned long (1) or
         * unsigned long long (2); `long` is 32-bit on ILP32 and LLP64. */
        unsigned suffix = name.len - (sizeof("__builtin_popcount") - 1);
        bool is32 = suffix == 0 || (suffix == 1 && cf_long_size() == 4);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, make_type(is32 ? TY_U32 : TY_U64));
        if (is32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        uint16_t count;
        if (!is32 && ty_is_wide_int(make_type(TY_U64))) {
            /* ILP32 IA-32: the 64-bit operand is a handle; the 64-bit count
             * is the sum of the two machine-word counts. */
            uint16_t plo = emit_node(OP_POPCNT, FLAG_PURE | FLAG_NONNEG, 0, wide_ld(w, 0), WIRE_NONE, WIRE_NONE, 0);
            uint16_t phi = emit_node(OP_POPCNT, FLAG_PURE | FLAG_NONNEG, 0, wide_ld(w, 4), WIRE_NONE, WIRE_NONE, 0);
            count = emit_node(OP_ADD, FLAG_PURE | FLAG_NONNEG, 0, plo, phi, WIRE_NONE, 0);
        } else {
            count = emit_node(OP_POPCNT, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        }
        return (ExprVal){count, cf_int_type(false)};
    }
    bool leading = cf_str_eq(name, CF_STR_LIT("__builtin_clz")) || cf_str_eq(name, CF_STR_LIT("__builtin_clzl")) ||
                   cf_str_eq(name, CF_STR_LIT("__builtin_clzll"));
    if (leading || cf_str_eq(name, CF_STR_LIT("__builtin_ctz")) || cf_str_eq(name, CF_STR_LIT("__builtin_ctzl")) ||
        cf_str_eq(name, CF_STR_LIT("__builtin_ctzll"))) {
        /* The parameter is unsigned int (suffix 0), unsigned long (1) or
         * unsigned long long (2); `long` is 32-bit on ILP32 and LLP64. */
        unsigned suffix = name.len - (sizeof("__builtin_ctz") - 1);
        bool is32 = suffix == 0 || (suffix == 1 && cf_long_size() == 4);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, make_type(is32 ? TY_U32 : TY_U64));
        if (is32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        uint16_t count;
        if (!is32 && ty_is_wide_int(make_type(TY_U64))) {
            /* ILP32 IA-32: the 64-bit operand is a handle; combine the
             * machine-word counts of the two halves.  The op contract is a
             * 64-bit count, so per half the backend yields clz32+32 (64 if
             * 0) and ctz32 (64 if 0). */
            uint16_t lo = wide_ld(w, 0), hi = wide_ld(w, 4);
            if (leading) {
                /* clz64 = hi ? clz32(hi) : 32 + clz32(lo) */
                uint16_t chi = emit_node(OP_CLZ, FLAG_PURE | FLAG_NONNEG, 0, hi, WIRE_NONE, WIRE_NONE, 0);
                chi = emit_node(OP_SUB_IMM, FLAG_PURE | FLAG_NONNEG, 0, chi, WIRE_NONE, WIRE_NONE, 32);
                uint16_t clo = emit_node(OP_CLZ, FLAG_PURE | FLAG_NONNEG, 0, lo, WIRE_NONE, WIRE_NONE, 0);
                uint16_t nz = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, hi, WIRE_NONE, WIRE_NONE, 0);
                count = emit_node(OP_MUX, FLAG_PURE | FLAG_NONNEG, 0, chi, clo, nz, 0);
            } else {
                /* ctz64 = lo ? ctz32(lo) : 32 + ctz32(hi) */
                uint16_t tlo = emit_node(OP_CTZ, FLAG_PURE | FLAG_NONNEG, 0, lo, WIRE_NONE, WIRE_NONE, 0);
                uint16_t thi = emit_node(OP_CTZ, FLAG_PURE | FLAG_NONNEG, 0, hi, WIRE_NONE, WIRE_NONE, 0);
                uint16_t ahi = emit_node(OP_ADD_IMM, FLAG_PURE | FLAG_NONNEG, 0, thi, WIRE_NONE, WIRE_NONE, 32);
                uint16_t nzhi = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, hi, WIRE_NONE, WIRE_NONE, 0);
                uint16_t alt = emit_node(OP_MUX, FLAG_PURE | FLAG_NONNEG, 0, ahi, emit_const_int(64), nzhi, 0);
                uint16_t nzlo = emit_node(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_NE, lo, WIRE_NONE, WIRE_NONE, 0);
                count = emit_node(OP_MUX, FLAG_PURE | FLAG_NONNEG, 0, tlo, alt, nzlo, 0);
            }
        } else {
            count = emit_node(leading ? OP_CLZ : OP_CTZ, FLAG_PURE | FLAG_NONNEG, 0,
                              w, WIRE_NONE, WIRE_NONE, 0);
        }
        if (leading && is32)
            count = emit_node(OP_SUB_IMM, FLAG_PURE | FLAG_NONNEG, 0, count, WIRE_NONE, WIRE_NONE, 32);
        return (ExprVal){count, cf_int_type(false)};
    }
    if (cf_str_eq(name, CF_STR_LIT("abs")) || cf_str_eq(name, CF_STR_LIT("llabs"))) {
        CType ty = name.ptr[0] == 'l' ? make_type(TY_I64) : cf_int_type(false);
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = coerce_wire(a.wire, a.type, ty);
        ExprVal r = { emit_node(OP_ABS, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0), ty };
        return r;
    }
    /* Trap/context intrinsics (cfabric/kernel.h). CSR numbers and
     * architectural register encodings must be compile-time constants. */
    if (cf_str_eq(name, CF_STR_LIT("karch_csr_read"))) {
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        int64_t csr = 0;
        if (!synth_const_wire_value(a.wire, &csr, 0) || csr < 0 || csr > 0xfff)
            cf_die((int)cur_line(), "karch_csr_read requires a constant CSR number (0..0xfff)");
        CType ty = make_type(cf_long_size() == 8 ? TY_U64 : TY_U32);
        uint16_t w = emit_node(OP_CSR_READ, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)csr);
        return (ExprVal){ w, ty };
    }
    if (cf_str_eq(name, CF_STR_LIT("karch_csr_write")) ||
        cf_str_eq(name, CF_STR_LIT("karch_csr_set")) ||
        cf_str_eq(name, CF_STR_LIT("karch_csr_clear"))) {
        ExprVal a = synth_assign();
        expect_tok(TOK_COMMA, "','");
        ExprVal v = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        int64_t csr = 0;
        if (!synth_const_wire_value(a.wire, &csr, 0) || csr < 0 || csr > 0xfff)
            cf_die((int)cur_line(), "karch_csr_write/set/clear require a constant CSR number (0..0xfff)");
        uint8_t op = cf_str_eq(name, CF_STR_LIT("karch_csr_write")) ? OP_CSR_WRITE
                   : cf_str_eq(name, CF_STR_LIT("karch_csr_set"))   ? OP_CSR_SET
                                                                   : OP_CSR_CLEAR;
        emit_node(op, 0, 0, v.wire, WIRE_NONE, WIRE_NONE, (int32_t)csr);
        return (ExprVal){ emit_const_int(0), make_type(TY_VOID) };
    }
    if (cf_str_eq(name, CF_STR_LIT("karch_irq_enable")) ||
        cf_str_eq(name, CF_STR_LIT("karch_irq_disable"))) {
        expect_tok(TOK_RPAREN, "')'");
        uint8_t op = name.ptr[10] == 'e' ? OP_IRQ_ENABLE : OP_IRQ_DISABLE;
        emit_node(op, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){ emit_const_int(0), make_type(TY_VOID) };
    }
    if (cf_str_eq(name, CF_STR_LIT("karch_ctx_switch"))) {
        ExprVal old_sp = synth_assign();
        expect_tok(TOK_COMMA, "','");
        ExprVal new_sp = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        emit_node(OP_CTX_SWITCH, 0, 0, old_sp.wire, new_sp.wire, WIRE_NONE, 0);
        return (ExprVal){ emit_const_int(0), make_type(TY_VOID) };
    }
    if (cf_str_eq(name, CF_STR_LIT("karch_a64_sysreg_read"))) {
        if (g_cf.target_arch != ARCH_ARM64)
            cf_die((int)cur_line(), "karch_a64_sysreg_read is ARM64 only");
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        int64_t enc = 0;
        if (!synth_const_wire_value(a.wire, &enc, 0) || enc < 0 || enc > 0xffff)
            cf_die((int)cur_line(), "karch_a64_sysreg_read requires a constant 16-bit encoding");
        uint16_t w = emit_node(OP_A64_SYSREG_READ, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)enc);
        return (ExprVal){ w, make_type(TY_U64) };
    }
    if (cf_str_eq(name, CF_STR_LIT("karch_a64_sysreg_write"))) {
        if (g_cf.target_arch != ARCH_ARM64)
            cf_die((int)cur_line(), "karch_a64_sysreg_write is ARM64 only");
        ExprVal a = synth_assign();
        expect_tok(TOK_COMMA, "','");
        ExprVal v = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        int64_t enc = 0;
        if (!synth_const_wire_value(a.wire, &enc, 0) || enc < 0 || enc > 0xffff)
            cf_die((int)cur_line(), "karch_a64_sysreg_write requires a constant 16-bit encoding");
        emit_node(OP_A64_SYSREG_WRITE, 0, 0, v.wire, WIRE_NONE, WIRE_NONE, (int32_t)enc);
        return (ExprVal){ emit_const_int(0), make_type(TY_VOID) };
    }
    if (cf_str_eq(name, CF_STR_LIT("karch_a64_isb"))) {
        if (g_cf.target_arch != ARCH_ARM64)
            cf_die((int)cur_line(), "karch_a64_isb is ARM64 only");
        expect_tok(TOK_RPAREN, "')'");
        emit_node(OP_A64_ISB, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){ emit_const_int(0), make_type(TY_VOID) };
    }
    if (cf_str_eq(name, CF_STR_LIT("karch_a64_tlbi_vmalle1"))) {
        if (g_cf.target_arch != ARCH_ARM64)
            cf_die((int)cur_line(), "karch_a64_tlbi_vmalle1 is ARM64 only");
        expect_tok(TOK_RPAREN, "')'");
        emit_node(OP_A64_TLBI_VMALLE1, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){ emit_const_int(0), make_type(TY_VOID) };
    }
    if (cf_str_eq(name, CF_STR_LIT("karch_cp15_read"))) {
        if (g_cf.target_arch != ARCH_ARM32)
            cf_die((int)cur_line(), "karch_cp15_read is ARM32 only");
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        int64_t enc = 0;
        if (!synth_const_wire_value(a.wire, &enc, 0) || enc < 0 || enc > 0x3fff)
            cf_die((int)cur_line(), "karch_cp15_read requires a constant encoding");
        uint16_t w = emit_node(OP_CP15_READ, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)enc);
        return (ExprVal){ w, make_type(TY_U32) };
    }
    if (cf_str_eq(name, CF_STR_LIT("karch_cp15_write"))) {
        if (g_cf.target_arch != ARCH_ARM32)
            cf_die((int)cur_line(), "karch_cp15_write is ARM32 only");
        ExprVal a = synth_assign();
        expect_tok(TOK_COMMA, "','");
        ExprVal v = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        int64_t enc = 0;
        if (!synth_const_wire_value(a.wire, &enc, 0) || enc < 0 || enc > 0x3fff)
            cf_die((int)cur_line(), "karch_cp15_write requires a constant encoding");
        emit_node(OP_CP15_WRITE, 0, 0, v.wire, WIRE_NONE, WIRE_NONE, (int32_t)enc);
        return (ExprVal){ emit_const_int(0), make_type(TY_VOID) };
    }
    if (cf_str_eq(name, CF_STR_LIT("karch_cpsr_read"))) {
        if (g_cf.target_arch != ARCH_ARM32)
            cf_die((int)cur_line(), "karch_cpsr_read is ARM32 only");
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = emit_node(OP_MRS_CPSR, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){ w, make_type(TY_U32) };
    }
    if (cf_str_eq(name, CF_STR_LIT("karch_syscall"))) {
        if (g_cf.target_arch != ARCH_RV64 && g_cf.target_arch != ARCH_RV32 &&
            g_cf.target_arch != ARCH_ARM32 && g_cf.target_arch != ARCH_X64 &&
            g_cf.target_arch != ARCH_ARM64)
            cf_die((int)cur_line(), "karch_syscall is currently rv32/rv64/arm32/x64/arm64 only");
        ExprVal nr = synth_assign();
        expect_tok(TOK_COMMA, "','");
        ExprVal arg = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint16_t w = emit_node(OP_SYSCALL, 0, 0, nr.wire, arg.wire, WIRE_NONE, 0);
        return (ExprVal){ w, make_type(cf_long_size() == 8 ? TY_U64 : TY_U32) };
    }
    if (cf_str_eq(name, CF_STR_LIT("karch_enter_user"))) {
        if (g_cf.target_arch != ARCH_RV64 && g_cf.target_arch != ARCH_RV32 &&
            g_cf.target_arch != ARCH_ARM32 && g_cf.target_arch != ARCH_X64 &&
            g_cf.target_arch != ARCH_ARM64)
            cf_die((int)cur_line(), "karch_enter_user is currently rv32/rv64/arm32/x64/arm64 only");
        ExprVal entry = synth_assign();
        expect_tok(TOK_COMMA, "','");
        ExprVal usp = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        emit_node(OP_ENTER_USER, 0, 0, entry.wire, usp.wire, WIRE_NONE, 0);
        return (ExprVal){ emit_const_int(0), make_type(TY_VOID) };
    }
    if (cf_str_eq(name, CF_STR_LIT("karch_lgdt")) ||
        cf_str_eq(name, CF_STR_LIT("karch_ltr")) ||
        cf_str_eq(name, CF_STR_LIT("karch_set_cr3"))) {
        if (g_cf.target_arch != ARCH_X64)
            cf_die((int)cur_line(), "karch_lgdt/ltr/set_cr3 are x86-64 only");
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint8_t op = cf_str_eq(name, CF_STR_LIT("karch_lgdt")) ? OP_LGDT
                   : cf_str_eq(name, CF_STR_LIT("karch_ltr")) ? OP_LTR : OP_SET_CR3;
        emit_node(op, 0, 0, a.wire, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){ emit_const_int(0), make_type(TY_VOID) };
    }
    if (cf_str_eq(name, CF_STR_LIT("karch_idt_load"))) {
        if (g_cf.target_arch != ARCH_X64)
            cf_die((int)cur_line(), "karch_idt_load is x86-64 only");
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        emit_node(OP_LIDT, 0, 0, a.wire, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){ emit_const_int(0), make_type(TY_VOID) };
    }
    if (cf_str_eq(name, CF_STR_LIT("mmio_read8")) || cf_str_eq(name, CF_STR_LIT("mmio_read32")) || cf_str_eq(name, CF_STR_LIT("mmio_read64"))) {
        ExprVal a = synth_assign();
        expect_tok(TOK_RPAREN, "')'");
        uint8_t op = (name.ptr[9] == '8') ? OP_PEEK8 : (name.ptr[9] == '3' ? OP_PEEK32 : OP_PEEK64);
        CType ty   = make_type((name.ptr[9] == '8') ? TY_U8 : (name.ptr[9] == '3' ? TY_U32 : TY_U64));
        ExprVal r  = { emit_node(op, FLAG_NONNEG, 0, a.wire, WIRE_NONE, WIRE_NONE, 0), ty };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("mmio_write8")) || cf_str_eq(name, CF_STR_LIT("mmio_write32")) || cf_str_eq(name, CF_STR_LIT("mmio_write64"))) {
        ExprVal a = synth_assign(); expect_tok(TOK_COMMA, "','");
        ExprVal v = synth_assign(); expect_tok(TOK_RPAREN, "')'");
        uint8_t op = (name.ptr[10] == '8') ? OP_POKE8 : (name.ptr[10] == '3' ? OP_POKE32 : OP_POKE64);
        emit_node(op, 0, 0, a.wire, v.wire, WIRE_NONE, 0);
        ExprVal r = { emit_const_int(0), make_type(TY_VOID) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("io_inb"))) {
        ExprVal p = synth_assign(); expect_tok(TOK_RPAREN, "')'");
        ExprVal r = { emit_node(OP_INB, FLAG_NONNEG, 0, p.wire, WIRE_NONE, WIRE_NONE, 0), make_type(TY_U8) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("io_outb")) || cf_str_eq(name, CF_STR_LIT("io_outw"))) {
        ExprVal p = synth_assign(); expect_tok(TOK_COMMA, "','");
        ExprVal v = synth_assign(); expect_tok(TOK_RPAREN, "')'");
        emit_node(name.ptr[6] == 'b' ? OP_OUTB : OP_OUTW, 0, 0, p.wire, v.wire, WIRE_NONE, 0);
        ExprVal r = { emit_const_int(0), make_type(TY_VOID) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("timer_ticks"))) {
        expect_tok(TOK_RPAREN, "')'");
        ExprVal r = { emit_node(OP_TIMER_TICKS, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0), make_type(TY_U64) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("timer_freq"))) {
        expect_tok(TOK_RPAREN, "')'");
        ExprVal r = { emit_node(OP_TIMER_FREQ, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0), make_type(TY_U64) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("cpu_wfi"))) {
        expect_tok(TOK_RPAREN, "')'");
        emit_node(OP_WFI, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { emit_const_int(0), make_type(TY_VOID) };
        return r;
    }
    if (cf_str_eq(name, CF_STR_LIT("cpu_poweroff"))) {
        expect_tok(TOK_RPAREN, "')'");
        emit_node(OP_POWEROFF, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { emit_const_int(0), make_type(TY_VOID) };
        return r;
    }

    /* Evaluate argument expressions first (so all OP_ARG nodes are contiguous!) */
    uint8_t nargs;
    uint32_t base = parse_call_args(line, &nargs);
    ExprVal result = finish_call_by_name(name, line, bucket, nargs ? s_call_args + base : NULL, nargs, token);
    s_call_arg_count = base;
    return result;
}

/* Track constant arguments at direct calls to static callees, for
 * constant-parameter propagation in the optimizer (seeding entry flop
 * state).  Soundness: every direct call site in the TU records here;
 * address-taken or aliased callees are invalidated at Pass-B end. */
/* Cached debug-env probe: record_param_consts/finish_call_by_name run
 * per call site, and cf_safe_getenv rescans the environment each time. */
static bool cf_param_debug(void) {
    static int cached = -1;
    if (cached < 0) cached = cf_safe_getenv("CF_PARAM_DEBUG") != NULL;
    return cached != 0;
}

/* (cid,param) -> param_consts index, open addressing.  Slots validate
 * against the live entry array, so stale slots from a previous TU in
 * the same process (embed) fail validation and are probed past. */
static int32_t *s_param_const_index;
static uint32_t s_param_const_index_cap, s_param_const_index_count;
static uint64_t param_const_hash(int32_t cid, unsigned p) {
    uint64_t h = (uint64_t)(uint32_t)cid * UINT64_C(2654435761) ^ (uint64_t)(p + 1) * UINT64_C(40503);
    h ^= h >> 29;
    return h;
}
static CfParamConst *param_const_find(int32_t cid, unsigned p) {
    if (!s_param_const_index_cap) return NULL;
    uint64_t h = param_const_hash(cid, p);
    uint32_t at = (uint32_t)h & (s_param_const_index_cap - 1);
    while (s_param_const_index[at]) {
        uint32_t idx = (uint32_t)s_param_const_index[at] - 1;
        if (idx < g_cf.param_const_count &&
            g_cf.param_consts[idx].core_id == cid &&
            g_cf.param_consts[idx].param_idx == p)
            return &g_cf.param_consts[idx];
        at = (at + 1) & (s_param_const_index_cap - 1);
    }
    return NULL;
}
static void param_const_index_insert(uint32_t idx) {
    if ((s_param_const_index_count + 1) * 10 > s_param_const_index_cap * 7) {
        uint32_t ncap = s_param_const_index_cap ? s_param_const_index_cap * 2 : 256;
        int32_t *ns = calloc(ncap, sizeof(*ns));
        if (!ns) cf_die(0, "out of memory in param const tracking");
        for (uint32_t i = 0; i < g_cf.param_const_count; i++) {
            uint64_t h = param_const_hash(g_cf.param_consts[i].core_id,
                                          g_cf.param_consts[i].param_idx);
            uint32_t at = (uint32_t)h & (ncap - 1);
            while (ns[at]) at = (at + 1) & (ncap - 1);
            ns[at] = (int32_t)i + 1;
        }
        free(s_param_const_index);
        s_param_const_index = ns;
        s_param_const_index_cap = ncap;
        s_param_const_index_count = g_cf.param_const_count;
    }
    CfParamConst *e = &g_cf.param_consts[idx];
    uint64_t h = param_const_hash(e->core_id, e->param_idx);
    uint32_t at = (uint32_t)h & (s_param_const_index_cap - 1);
    while (s_param_const_index[at]) {
        uint32_t cur = (uint32_t)s_param_const_index[at] - 1;
        if (cur < g_cf.param_const_count &&
            g_cf.param_consts[cur].core_id == e->core_id &&
            g_cf.param_consts[cur].param_idx == e->param_idx)
            break;
        at = (at + 1) & (s_param_const_index_cap - 1);
    }
    if (!s_param_const_index[at]) s_param_const_index_count++;
    s_param_const_index[at] = (int32_t)idx + 1;
}

static void record_param_consts(int32_t cid, const uint16_t *argwires,
                                unsigned nargs, unsigned nparams) {
    if (cid < 0 || (uint32_t)cid >= g_cf.core_count) return;
    /* Lean definitions must remain valid for arbitrary theorem inputs. */
    if (g_cf.lean_output || !g_cf.cores[cid].is_static) return;
    unsigned lim = nargs < nparams ? nargs : nparams;
    for (unsigned p = 0; p < lim; p++) {
        CfParamConst *e = param_const_find(cid, p);
        if (!e) {
            if (g_cf.param_const_count == g_cf.param_const_cap) {
                uint32_t nc = g_cf.param_const_cap ? g_cf.param_const_cap * 2 : 64;
                CfParamConst *na = realloc(g_cf.param_consts, nc * sizeof(*na));
                if (!na) cf_die(0, "out of memory in param const tracking");
                g_cf.param_consts = na;
                g_cf.param_const_cap = nc;
            }
            uint32_t new_idx = g_cf.param_const_count++;
            e = &g_cf.param_consts[new_idx];
            e->core_id = cid;
            e->param_idx = (uint8_t)p;
            e->state = 0;
            e->val = 0;
            param_const_index_insert(new_idx);
        }
        if (e->state == 2) continue;
        int64_t v = 0;
        bool is_const = synth_const_wire_value(argwires[p], &v, 0);
        if (!is_const && argwires[p] != WIRE_NONE &&
            g_cf.nodes[argwires[p]].op == OP_FFLOP_RD) {
            /* Predicate results arrive as FFLOP_RD of the inline result
             * slot: consult the expansion-segment constancy table. */
            int32_t slot = g_cf.nodes[argwires[p]].imm;
            for (uint32_t ei2 = 0; ei2 < g_cf.inl_result_const_count; ei2++)
                if (g_cf.inl_result_consts[ei2].core_id == s_cur_core_id &&
                    g_cf.inl_result_consts[ei2].slot == (uint16_t)slot) {
                    is_const = true;
                    v = g_cf.inl_result_consts[ei2].val;
                    break;
                }
        }
        if (cf_param_debug() && strstr(g_cf.cores[cid].name, "clear_shadow"))
            fprintf(stderr, "[param-const] %s p%u wire=%u isconst=%d v=%lld state=%d\n", g_cf.cores[cid].name, p, argwires[p], (int)is_const, (long long)v, (int)e->state);
        if (is_const) {
            if (e->state == 0) { e->state = 1; e->val = v; }
            else if (e->val != v) e->state = 2;
        } else {
            e->state = 2;
        }
    }
    /* Fewer actual args than parameters (variadic-ish call): the missing
     * parameters are not constant-tracked. */
    for (unsigned p = lim; p < nparams; p++) {
        CfParamConst *e = param_const_find(cid, p);
        if (e) e->state = 2;
    }
}

static CF_NOINLINE ExprVal finish_call_by_name(CfStr name, uint32_t line, uint32_t bucket, const ExprVal *args,
                                               uint8_t nargs, uint32_t token) {
    {
        ExprVal folded;
        if (fold_string_builtin(name, args, nargs, bucket, &folded) ||
            expand_string_builtin(name, line, bucket, args, nargs, &folded)) return folded;
    }

    /* A bare-metal printf is expanded into the fixed-arity runtime call when
     * the program links the runtime that defines it. */
    if (cf_str_eq(name, CF_STR_LIT("printf")) && is_bare_metal_target() && cf_target_ilp32() &&
        cf_synth_find_symbol(SYM_CORE, CF_STR_LIT("__cf_printf8")) >= 0)
        return expand_printf(line, args, nargs);
    if (cf_str_eq(name, CF_STR_LIT("snprintf")) && is_bare_metal_target() && cf_target_ilp32() &&
        nargs >= 3 && cf_synth_find_symbol(SYM_CORE, CF_STR_LIT("__cf_snprintf8")) >= 0)
        return expand_snprintf(line, args, nargs);

    /* Check internal IP Core first, then Extern C FFI */
    int cid = find_symbol_in_bucket(SYM_CORE, name, bucket);
#ifndef CF_EMBED
    if (cid >= 0 && CF_DEBUG && CF_DEBUG->analysis)
        cf_analysis_occurrence((unsigned)cid, token, false);
#else
    (void)token;
#endif
    if (cid >= 0) {
        IPCore *cal = &g_cf.cores[cid];
        check_call_arity((int)line, name, (unsigned)nargs,
                         cal->num_params, cal->is_variadic != 0, cal->no_prototype != 0);
        uint16_t coerced[MAX_CALL_ARGS];
        CType    ptys[MAX_CALL_ARGS];
        for (uint8_t i = 0; i < nargs; i++) {
            ptys[i] = i < cal->num_params ? g_cf.param_types[cal->param_offset + i] : variadic_arg_type(args[i].type);
            coerced[i] = call_arg_value(args[i], ptys[i]);
            if (cal->is_variadic && variadic_core_arg_wanted(i, cal->num_params))
                arm32_variadic_core_arg(&ptys[i], &coerced[i]);
        }
        if (cf_param_debug() && strstr(cal->name, "fpu_restore"))
            fprintf(stderr, "[gate] %s cid=%d static=%d hint=%d cs=%u nargs=%u nparams=%u\n", cal->name, cid, (int)cal->is_static, (int)cal->inline_hint, cf_synth_callsite_count(cid), nargs, cal->num_params);
        record_param_consts(cid, coerced, nargs, cal->num_params);
        if (!cal->weak && (cal->inline_hint || (cal->is_static && cf_synth_callsite_count(cid) == 1)) &&
            cid != s_cur_core_id && s_inline_depth < 24) {
            ExprVal ir;
            if (synth_inline_always(cid, coerced, nargs, &ir)) return ir;
        }
        /* Empty-body callee: the call is a no-op (arguments were already
         * evaluated above for their side effects).  Skipping it also drops
         * argument relocations to symbols that exist only to be passed to
         * the stub (e.g. __retpoline_sites to the empty apply_retpolines
         * when retpoline support is compiled out).  A weak definition is
         * only a fallback: a strong definition in another translation
         * unit must win at link time, so the call has to survive as a
         * symbolic call (the kernel's __weak trap_init stub in init/main.c
         * must not swallow the real trap_init in arch/x86/kernel/traps.c). */
        if (!cal->weak && cid != s_cur_core_id && !ty_is_struct(cal->ret_type) &&
            !ty_is_quad(cal->ret_type) && !ty_is_wide_int(cal->ret_type)) {
            const FuncBodyInfo *fb = func_body_for_core((uint32_t)cid);
            if (fb && fb->body_end - fb->body_tok == 2) {
                uint16_t z = ty_is_float(cal->ret_type)
                    ? (cal->ret_type.base == TY_F32 ? emit_const_f32(0) : emit_const_f64(0))
                    : emit_const_int(0);
                return (ExprVal){z, cal->ret_type};
            }
        }
#ifdef CF_EMBED
        if (cal->is_variadic && embed_abi_wanted(cal->ret_type, ptys, nargs))
            return embed_abi_variadic_core_call((uint32_t)cid, ptys, coerced, nargs, line);
#endif
        uint16_t result = call_result_slot(cal->ret_type);
        uint16_t wide = wide_result_slot(cal->ret_type);
        uint16_t slot = result != WIRE_NONE ? result : wide;
        uint8_t int_idx = 0, fp_idx = 0;
        uint16_t vararg_cnt = 0;
        bool in_gprs = variadic_args_in_gprs(cal->is_variadic);
        for (uint8_t i = 0; i < nargs; i++) {
            bool is_va = cal->is_variadic && (i >= cal->num_params);
            uint16_t an = emit_typed_arg(ptys[i], coerced[i], &int_idx, in_gprs ? &int_idx : &fp_idx);
            g_cf.nodes[an].next = is_va ? vararg_cnt++ : in_gprs ? ARG_NAMED_IN_GPR : 0xFFFFu;
        }
        uint8_t rfl = type_wire_flags(cal->ret_type);
        uint16_t call_w = emit_node(OP_CORE_CALL, rfl, (uint8_t)nargs,
                                    WIRE_NONE, WIRE_NONE, slot, cid);
        g_cf.nodes[call_w].next = vararg_cnt;   /* nvarargs, not an operand */
        /* A wide integer result is an address.  On IA-32 the call writes the pair to
     * the hidden result slot and leaves nothing in a register, so the slot is
     * the value; elsewhere the call's own result wire already carries it.
     * x86-64 struct returns: `result` is the caller buffer passed in r10
     * (in2) and the call's own result wire is its address; using call_w as
     * the value keeps IR-inlined calls correct, since the inliner maps the
     * call node to the callee's returned object address. */
    uint16_t val_w = result != WIRE_NONE
        ? ((g_cf.target_arch == ARCH_X64 && ty_is_struct(cal->ret_type)) ? call_w : result)
        : normalize_incoming(call_w, cal->ret_type);
    ExprVal r = { ((g_cf.target_arch == ARCH_X86 || cf_target_int16()) && wide != WIRE_NONE) ? wide
                   : val_w, cal->ret_type };
        if (ty_is_struct(cal->ret_type) && result == WIRE_NONE) {
            /* The callee returns the address of its own frame object. Copy it into a
             * caller temp immediately: the next callee's prologue reuses that memory,
             * so passing the address straight through would read clobbered bytes
             * (e.g. f(g()) where both take/return a struct by value). */
            uint32_t al = cf_type_align(cal->ret_type);
            uint32_t sz = cf_type_size(cal->ret_type);
            s_cur_core->local_mem_cursor = (s_cur_core->local_mem_cursor + al - 1) & ~(al - 1);
            int32_t off = (int32_t)s_cur_core->local_mem_cursor;
            s_cur_core->local_mem_cursor += sz;
            if (s_cur_core->local_mem_cursor > s_cur_core->local_mem_bytes)
                s_cur_core->local_mem_bytes = s_cur_core->local_mem_cursor;
            cf_record_local_object(s_cur_core, (uint32_t)off, sz);
            uint16_t dst = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                     WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
            emit_struct_copy(dst, call_w, sz);
            r.wire = dst;
        }
        return r;
    }

    int eid = find_symbol_in_bucket(SYM_EXTERN, name, bucket);
    if (eid < 0) {
        /* Implicit declarations are invalid in C99 and cannot be lowered
         * correctly: the ABI needs the fixed/variadic split to know which
         * arguments go in registers and which on the stack. Guessing produced
         * a call whose callee read a garbage register and segfaulted. */
        cf_die((int)line, "implicit declaration of function '%.*s' "
                          "(add its header or a prototype)", CF_STR_FMT(name));
    }
    return emit_extern_call(name, line, eid, args, nargs);
}

static CF_NOINLINE ExprVal emit_extern_call(CfStr name, uint32_t line, int eid, const ExprVal *args,
                                            uint8_t nargs) {
    ExternFn *ef = &g_cf.externs[eid];
    if (ef->is_var) cf_die((int)line, "'%.*s' is a variable, not a function", CF_STR_FMT(name));
    check_call_arity((int)line, name, (unsigned)nargs,
                     ef->num_params, ef->is_variadic != 0, ef->no_prototype != 0);
    uint16_t coerced[MAX_CALL_ARGS];
    CType    ptys[MAX_CALL_ARGS];
    bool     is_vas[MAX_CALL_ARGS];
    for (uint8_t i = 0; i < nargs; i++) {
        is_vas[i] = ef->is_variadic && (i >= ef->num_params);
        if (!is_vas[i] && i < ef->num_params) {
            ptys[i] = g_cf.param_types[ef->param_offset + i];
        } else {
            ptys[i] = variadic_arg_type(args[i].type);
        }
        coerced[i] = external_arg(args[i], ptys[i]);
        if (ef->is_variadic && variadic_core_arg_wanted(i, ef->num_params))
            arm32_variadic_core_arg(&ptys[i], &coerced[i]);
    }
#ifdef CF_EMBED
    if (embed_abi_wanted(ef->ret_type, ptys, nargs))
        return embed_abi_call(CF_ABI_TARGET_IMPORT, (uint32_t)eid, WIRE_NONE, ef->ret_type, ptys, coerced, nargs,
                              ef->is_variadic ? ef->num_params : nargs, ef->is_variadic, line);
#endif
    uint16_t quad = quad_result_slot(ef->ret_type);
    uint16_t wide = wide_result_slot(ef->ret_type);
#ifdef CF_EMBED
    uint16_t sret = WIRE_NONE;
#else
    /* x86-64 struct returns use the r10 caller buffer (see
     * call_result_slot), for cross-TU CF callees too. */
    uint16_t sret = (g_cf.target_arch == ARCH_X64 && ty_is_struct(ef->ret_type))
                        ? call_result_slot(ef->ret_type) : WIRE_NONE;
#endif
    uint16_t slot = sret != WIRE_NONE ? sret : quad != WIRE_NONE ? quad : wide;
    uint8_t int_idx = 0, fp_idx = 0;
    uint16_t vararg_cnt = 0;
    bool in_gprs = variadic_args_in_gprs(ef->is_variadic);
    for (uint8_t i = 0; i < nargs; i++) {
        uint16_t an = emit_typed_arg(ptys[i], coerced[i], &int_idx, in_gprs ? &int_idx : &fp_idx);
        g_cf.nodes[an].next = is_vas[i] ? vararg_cnt++ : in_gprs ? ARG_NAMED_IN_GPR : 0xFFFFu;
    }
    uint8_t rfl = type_wire_flags(ef->ret_type);
    uint16_t call_w = emit_node(OP_EXTERN_CALL, rfl, (uint8_t)nargs,
                                WIRE_NONE, WIRE_NONE, slot, eid);
    g_cf.nodes[call_w].next = vararg_cnt;
    /* A wide integer result is an address.  On IA-32 the call writes the pair to
     * the hidden result slot and leaves nothing in a register, so the slot is
     * the value; elsewhere the call's own result wire already carries it. */
    ExprVal r = { sret != WIRE_NONE ? call_w
                   : ((g_cf.target_arch == ARCH_X86 || cf_target_int16()) && wide != WIRE_NONE) ? wide
                   : quad != WIRE_NONE ? quad : normalize_incoming(call_w, ef->ret_type), ef->ret_type };
    return r;
}

static CType synth_unevaluated_operand_type(void);

static uint32_t parse_sizeof(void) {
    cf_token_pos++;
    bool compound = is_compound_literal(cf_token_pos);
    /* sizeof of a variable-length array is a run-time value, and the frontend
     * folds sizeof to a constant, so reject it instead of silently reporting
     * the size of the pointer the object decays to. */
    for (uint32_t probe = cf_token_pos; probe < g_cf.tok_count;
         probe++) {
        if (g_cf.tokens[probe].kind == TOK_LPAREN) continue;
        if (g_cf.tokens[probe].kind == TOK_IDENT) {
            int vla = cf_synth_find_local(tok_name(&g_cf.tokens[probe]));
            if (vla >= 0 && s_locals[vla].is_vla)
                cf_die((int)cur_line(), "sizeof of a variable-length array is not supported");
        }
        break;
    }
    if (!compound && peek_kind() == TOK_LPAREN && cf_is_type_start(cf_token_pos + 1)) {
        cf_token_pos++;
        CType ty = cf_parse_type_name();
        expect_tok(TOK_RPAREN, "')' after sizeof");
        return cf_type_size(ty);
    }
    return cf_type_size(synth_unevaluated_operand_type());
}

/* Parse an unevaluated operand (sizeof/typeof) speculatively, roll back
 * everything it allocated, and report only its type. Token position ends
 * just past the operand (and any redundant wrapping parentheses). */
static CType synth_unevaluated_operand_type(void) {
    bool compound = is_compound_literal(cf_token_pos);
    /* File-scope operands use the same expression parser, with scratch storage
     * for the frame bookkeeping of the discarded expression. */
    IPCore *core = s_cur_core;
    if (!core) {
        static IPCore scratch;
        cf_reset_core(&scratch);
        s_cur_core = &scratch;
    }
    unsigned parens = 0;
    if (peek_kind() == TOK_LPAREN && !compound) {
        uint32_t close = paren_group_close(cf_token_pos);
        cf_token_pos++;
        parens++;
        while (close && peek_kind() == TOK_LPAREN && !cf_is_type_start(cf_token_pos + 1) &&
               g_cf.tokens[cf_token_pos + 1].kind != TOK_LBRACE &&
               paren_group_close(cf_token_pos) == close - 1) {
            cf_token_pos++;
            parens++;
            close--;
        }
    }
    /* The operand is parsed speculatively and then discarded, so EVERYTHING
     * it allocated has to be rolled back -- not just the nodes.  Restoring
     * only node_count left s_var_wire[] pointing at a node id that the next
     * emit_node() reused, so `sizeof(a[i++])` made a later read of `i`
     * silently yield an unrelated value (the sizeof constant itself). */
    uint32_t saved_nodes   = g_cf.node_count;
    uint32_t saved_consts  = g_cf.const_count;
    uint32_t saved_labels  = g_cf.label_count;
    uint16_t saved_locals  = s_cur_core->num_locals;
    uint32_t saved_storage = s_cur_core->local_mem_cursor;
    uint32_t saved_objs = cf_local_object_snapshot();
    uint32_t saved_vars = save_var_cache();
    CType ty;
    uint16_t operand = peek_kind();
    if (parens && !paren_group_is_lvalue(cf_token_pos - 1) && !is_compound_literal(cf_token_pos)) {
        s_deref_fn_designator = false;
        ty = synth_expr().type;
        /* A bare function designator has function type, not pointer type;
         * likewise `*fp` where fp is a function pointer: the decay-back in
         * synth_unary's STAR case must not leak into typeof's result. */
        if ((operand == TOK_IDENT || (operand == TOK_STAR && s_deref_fn_designator)) &&
            ty.fn_sig && ty.ptr_depth == 1)
            ty.ptr_depth = 0;
    } else if (operand == TOK_IDENT && tok_is_ident_eq(cur_tok(), CF_STR_LIT("_Generic"))) {
        ty = synth_unary(NULL).type;
    } else if (operand == TOK_STAR || operand == TOK_AMP || operand == TOK_LAND ||
               operand == TOK_PLUS || operand == TOK_MINUS || operand == TOK_BANG ||
               operand == TOK_TILDE || operand == TOK_INC || operand == TOK_DEC ||
               operand == TOK_KW_SIZEOF || operand == TOK_KW_ALIGNOF) {
        s_deref_fn_designator = false;
        ty = synth_unary(NULL).type;
        if (operand == TOK_STAR && s_deref_fn_designator && ty.fn_sig && ty.ptr_depth == 1)
            ty.ptr_depth = 0;
    } else {
        LVal lv;
        ExprVal ev = synth_postfix(&lv, false);
        if (lv.kind == LV_BITFIELD) cf_die((int)cur_line(), "sizeof applied to a bit-field");
        ty = (lv.kind != LV_NONE) ? lv.type : ev.type;
        if (lv.kind == LV_NONE && operand == TOK_IDENT && ty.fn_sig && ty.ptr_depth == 1)
            ty.ptr_depth = 0;
    }
    while (parens--) expect_tok(TOK_RPAREN, "')'");
    g_cf.node_count  = saved_nodes;   /* discard speculative nodes */
    g_cf.const_count = saved_consts;
    g_cf.label_count = saved_labels > s_user_lbl_highwater ? saved_labels : s_user_lbl_highwater;
    s_cur_core->num_locals = saved_locals;
    s_cur_core->local_mem_cursor = saved_storage;
    cf_local_object_restore(s_cur_core, saved_objs);
    s_cur_core = core;
    restore_var_cache(saved_vars);
    return ty;
}

/* __auto_type deduction: parse the initializer assignment-expression
 * speculatively (full rollback like the sizeof helper) and report its
 * type. The caller restores the token position to reparse for real. */
CType cf_synth_auto_type_operand(void) {
    IPCore *core = s_cur_core;
    if (!core) {
        static IPCore scratch;
        cf_reset_core(&scratch);
        s_cur_core = &scratch;
    }
    uint32_t saved_nodes   = g_cf.node_count;
    uint32_t saved_consts  = g_cf.const_count;
    uint32_t saved_labels  = g_cf.label_count;
    uint16_t saved_locals  = s_cur_core->num_locals;
    uint32_t saved_storage = s_cur_core->local_mem_cursor;
    uint32_t saved_objs = cf_local_object_snapshot();
    uint32_t saved_vars = save_var_cache();
    CType ty = synth_assign().type;
    g_cf.node_count  = saved_nodes;
    g_cf.const_count = saved_consts;
    g_cf.label_count = saved_labels > s_user_lbl_highwater ? saved_labels : s_user_lbl_highwater;
    s_cur_core->num_locals = saved_locals;
    s_cur_core->local_mem_cursor = saved_storage;
    cf_local_object_restore(s_cur_core, saved_objs);
    s_cur_core = core;
    restore_var_cache(saved_vars);
    return ty;
}

/* GNU typeof/__typeof__: the typeof token is already consumed. Accepts a
 * parenthesized type name or an unevaluated expression; either way only
 * the type survives, exactly like sizeof's speculative parse. */
CType cf_synth_typeof_operand(void) {
    if (peek_kind() == TOK_LPAREN && cf_is_type_start(cf_token_pos + 1)) {
        uint32_t open = cf_token_pos;
        cf_token_pos++;
        CType ty = cf_parse_type_name();
        if (peek_kind() == TOK_RPAREN) {
            cf_token_pos++;
            return ty;
        }
        cf_token_pos = open;   /* it was an expression, not a type name */
    }
    return synth_unevaluated_operand_type();
}

static void skip_generic_assoc_expr(void) {
    int depth = 0;
    while (peek_kind() != TOK_EOF) {
        uint16_t tk = peek_kind();
        if (depth == 0 && (tk == TOK_COMMA || tk == TOK_RPAREN)) break;
        if (tk == TOK_LPAREN || tk == TOK_LBRACK || tk == TOK_LBRACE) depth++;
        else if (tk == TOK_RPAREN || tk == TOK_RBRACK || tk == TOK_RBRACE) {
            if (depth > 0) depth--;
        }
        cf_token_pos++;
    }
}

static bool generic_type_match(CType a, CType b) {
    return a.base == b.base && a.ptr_depth == b.ptr_depth && a.fn_sig == b.fn_sig &&
           a.is_array == b.is_array && a.ptr_to_arr == b.ptr_to_arr &&
           a.array_len == b.array_len && a.inner_shape == b.inner_shape &&
           a.const_quals == b.const_quals;
}

static ExprVal synth_generic(void) {
    return synth_generic_lv(NULL);
}

static ExprVal synth_generic_lv(LVal *out_lv) {
    uint32_t line = cur_line();
    cf_token_pos++; /* _Generic */
    expect_tok(TOK_LPAREN, "'(' after _Generic");
    /* The controlling expression is not evaluated: roll back EVERYTHING
     * its speculative synthesis allocated, exactly like the sizeof helper.
     * Restoring only node_count left s_var_wire[] pointing at the discarded
     * FFLOP_RD node id, which the next emit_node() reused -- so after a
     * branch (cache invalidated, hence a fresh RD) the selected association's
     * re-read of the controlling variable silently yielded whatever node
     * landed on that id next (a CONST 0 for slab_folio(slab), dereferenced
     * as a NULL base in __folio_set_slab). */
    IPCore *spec_core = s_cur_core;
    uint32_t saved_nodes   = g_cf.node_count;
    uint32_t saved_consts  = g_cf.const_count;
    uint32_t saved_labels  = g_cf.label_count;
    uint16_t saved_locals  = spec_core ? spec_core->num_locals : 0;
    uint32_t saved_storage = spec_core ? spec_core->local_mem_cursor : 0;
    uint32_t saved_objs = cf_local_object_snapshot();
    uint32_t saved_vars    = save_var_cache();
    ExprVal ctrl = synth_assign();
    g_cf.node_count  = saved_nodes; /* controlling expression is not evaluated */
    g_cf.const_count = saved_consts;
    g_cf.label_count = saved_labels > s_user_lbl_highwater ? saved_labels : s_user_lbl_highwater;
    if (spec_core) {
        spec_core->num_locals = saved_locals;
        spec_core->local_mem_cursor = saved_storage;
        cf_local_object_restore(spec_core, saved_objs);
    }
    s_cur_core = spec_core;
    restore_var_cache(saved_vars);
    CType ctype = ctrl.type;
    if (ctype.is_array) {
        ctype.is_array = 0;
        ctype = cf_ptr_to(ctype);
    }
    /* The controlling expression undergoes lvalue conversion, dropping
     * qualifiers on the outermost type but keeping pointee qualifiers. */
    cf_unqualify_const_top(&ctype);
    expect_tok(TOK_COMMA, "',' after _Generic controlling expression");

    int32_t match_pos = -1;
    int32_t default_pos = -1;
    while (peek_kind() != TOK_RPAREN && peek_kind() != TOK_EOF) {
        if (peek_kind() == TOK_KW_DEFAULT) {
            cf_token_pos++;
            expect_tok(TOK_COLON, "':' after default in _Generic");
            if (default_pos < 0) default_pos = (int32_t)cf_token_pos;
            skip_generic_assoc_expr();
        } else {
            CType assoc = cf_parse_type_name();
            expect_tok(TOK_COLON, "':' after type in _Generic");
            if (match_pos < 0 && generic_type_match(ctype, assoc))
                match_pos = (int32_t)cf_token_pos;
            skip_generic_assoc_expr();
        }
        if (peek_kind() == TOK_COMMA) cf_token_pos++;
        else break;
    }
    expect_tok(TOK_RPAREN, "')' after _Generic");
    int32_t chosen = (match_pos >= 0) ? match_pos : default_pos;
    if (chosen < 0) cf_die((int)line, "_Generic: no matching type and no default");
    uint32_t end_pos = cf_token_pos;
    if (out_lv) {
        /* Same full rollback as the controlling expression when the lvalue
         * fast path is discarded below (bare-cast fallthrough reparse):
         * synth_operand_lvalue may cache FFLOP_RD wires for discarded
         * nodes, which must not survive the rewind. */
        IPCore *lv_core = s_cur_core;
        uint32_t saved_nodes   = g_cf.node_count;
        uint32_t saved_consts  = g_cf.const_count;
        uint32_t saved_labels  = g_cf.label_count;
        uint16_t saved_locals  = lv_core ? lv_core->num_locals : 0;
        uint32_t saved_storage = lv_core ? lv_core->local_mem_cursor : 0;
    uint32_t saved_objs = cf_local_object_snapshot();
        uint32_t saved_vars    = save_var_cache();
        cf_token_pos = (uint32_t)chosen;
        *out_lv = synth_operand_lvalue();
        if (out_lv->kind != LV_NONE) {
            /* A bare cast association `(T *)p` fabricates a deref lvalue in
             * synth_operand_lvalue whose "value" is the pointer itself, not
             * a load of the pointee: fall through to synth_assign for the
             * rvalue.  Casts with a trailing postfix (`(T *)p->f`) are
             * genuine member lvalues and keep the fast path. */
            bool cast_bare = false;
            if (g_cf.tokens[(uint32_t)chosen].kind == TOK_LPAREN &&
                cf_is_type_start((uint32_t)chosen + 1)) {
                uint32_t cast_close = paren_group_close((uint32_t)chosen);
                cast_bare = true;
                int depth = 0;
                for (uint32_t p = cast_close + 1; p < end_pos; p++) {
                    uint16_t tk = g_cf.tokens[p].kind;
                    if (tk == TOK_LPAREN || tk == TOK_LBRACK || tk == TOK_LBRACE) depth++;
                    else if (tk == TOK_RPAREN || tk == TOK_RBRACK || tk == TOK_RBRACE) depth--;
                    else if (depth == 0 && tk == TOK_COMMA) break;
                    else if (depth == 0 && (tk == TOK_DOT || tk == TOK_ARROW || tk == TOK_LBRACK))
                        cast_bare = false;
                }
            }
            if (!cast_bare) {
                cf_token_pos = end_pos;
                /* Keep the emitted nodes and their variable-cache entries;
                 * just drop the snapshot slot. */
                s_var_snapshot_count = saved_vars;
                return lval_to_rval(*out_lv);
            }
        }
        g_cf.node_count  = saved_nodes;
        g_cf.const_count = saved_consts;
        g_cf.label_count = saved_labels > s_user_lbl_highwater ? saved_labels : s_user_lbl_highwater;
        if (lv_core) {
            lv_core->num_locals = saved_locals;
            lv_core->local_mem_cursor = saved_storage;
            cf_local_object_restore(lv_core, saved_objs);
        }
        s_cur_core = lv_core;
        restore_var_cache(saved_vars);
        out_lv->kind = LV_NONE;
    }
    cf_token_pos = (uint32_t)chosen;
    ExprVal res = synth_assign();
    cf_token_pos = end_pos;
    return res;
}

static ExprVal synth_unary(LVal *assignment) {
    CF_CHECK_STACK();
    uint16_t k = peek_kind();

    if (k == TOK_IDENT && tok_is_ident_eq(cur_tok(), CF_STR_LIT("_Generic"))) {
        LVal glv;
        memset(&glv, 0, sizeof(glv));
        glv.kind = LV_NONE;
        ExprVal g = synth_generic_lv(assignment ? &glv : NULL);
        if (assignment && glv.kind != LV_NONE && is_assign_op(peek_kind())) {
            *assignment = glv;
            return (ExprVal){0};
        }
        LVal none;
        memset(&none, 0, sizeof(none));
        none.kind = LV_NONE;
        if (glv.kind != LV_NONE && assignment) {
            LVal tail_lv;
            memset(&tail_lv, 0, sizeof(tail_lv));
            tail_lv.kind = LV_NONE;
            tail_lv.idx_wire = WIRE_NONE;
            ExprVal r;
            if (peek_kind() == TOK_ARROW) {
                ExprVal pev = g.type.ptr_depth ? g : (ExprVal){ g.wire, cf_ptr_to(glv.type) };
                r = synth_postfix_tail(&tail_lv, none, pev, false);
            } else {
                r = synth_postfix_tail(&tail_lv, glv, g, false);
            }
            if (tail_lv.kind != LV_NONE && is_assign_op(peek_kind())) {
                *assignment = tail_lv;
                return (ExprVal){0};
            }
            if (tail_lv.kind != LV_NONE) return lval_to_rval(tail_lv);
            return r;
        }
        return synth_postfix_tail(NULL, none, g, false);
    }

    if (k == TOK_IDENT && tok_is_ident_eq(cur_tok(), CF_STR_LIT("__extension__"))) {
        cf_token_pos++;
        return synth_unary(assignment);
    }

    /* GNU __real__ / __imag__: the selected part, an lvalue if the operand is. */
    if (k == TOK_IDENT &&
        (tok_is_ident_eq(cur_tok(), CF_STR_LIT("__real__")) ||
         tok_is_ident_eq(cur_tok(), CF_STR_LIT("__imag__")))) {
        bool imaginary = tok_is_ident_eq(cur_tok(), CF_STR_LIT("__imag__"));
        cf_token_pos++;
        LVal part;
        part.kind = LV_NONE;
        ExprVal v = synth_unary(&part);
        if (!cf_type_is_complex(v.type))
            cf_die((int)cur_line(), "__%s__ requires a complex operand", imaginary ? "imag" : "real");
        CType elem = cf_complex_element(v.type);
        if (part.kind != LV_NONE) {
            LVal field = part;
            field.type = elem;
            field.offset += complex_part_offset(v.type, imaginary);
            if (assignment) {
                *assignment = field;
                return (ExprVal){0};
            }
            return lval_to_rval(field);
        }
        LVal field = {LV_MEM, 0, v.wire, WIRE_NONE,
                      complex_part_offset(v.type, imaginary), 0, elem};
        return lval_to_rval(field);
    }

    if (k == TOK_LAND) {
        uint32_t label = parse_label_address();
        return (ExprVal){emit_node(OP_LABEL_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                                  WIRE_NONE, (int32_t)label), cf_ptr_to(make_type(TY_VOID))};
    }

    if (k == TOK_KW_ALIGNOF) {
        ExprVal r = { emit_const_int(parse_alignof()), word_int_type(true) };
        return r;
    }

    /* Cast: (Type)expr */
    if (k == TOK_LPAREN && cf_is_type_start(cf_token_pos + 1)) {
        cf_token_pos++;
        CType target = cf_parse_type_name();
        expect_tok(TOK_RPAREN, "')' after cast");
        if (peek_kind() == TOK_LBRACE)
            return synth_postfix_tail(assignment, synth_compound_literal(target), (ExprVal){0}, true);
        ExprVal v = synth_unary(NULL);
        /* AUDIT[ORANGE] C-16 (source): (void)expr returns int 0 instead of TY_VOID */
        if (target.base == TY_VOID && target.ptr_depth == 0 && target.fn_sig == 0) {
            /* `(void)expr;` discards the value but keeps its side effects. */
            ExprVal r = { emit_const_int(0), cf_int_type(false) };
            return r;
        }
        ExprVal r = { convert_value(v.wire, v.type, target), target };
        return r;
    }

    if (k == TOK_KW_SIZEOF) {
        ExprVal r = { emit_const_int(parse_sizeof()), word_int_type(true) };
        return r;
    }

    if (k == TOK_PLUS) {
        cf_token_pos++;
        return synth_unary(NULL);
    }
    if (k == TOK_MINUS) {
        cf_token_pos++;
        ExprVal v = synth_unary(NULL);
        if (cf_type_is_complex(v.type)) {
            CType elem = cf_complex_element(v.type);
            uint16_t re = complex_negate(elem, complex_part_load(v.type, v.wire, false));
            uint16_t im = complex_negate(elem, complex_part_load(v.type, v.wire, true));
            return (ExprVal){complex_make(v.type, re, im), v.type};
        }
        if (ty_is_128int(v.type)) {
            CType wt = v.type;
            uint16_t lo = i128_ld(v.wire, i128_lo_off()), hi = i128_ld(v.wire, i128_hi_off());
            uint16_t zero = emit_const_int(0);
            uint16_t nlo = emit_node(OP_SUB, FLAG_PURE, 0, zero, lo, WIRE_NONE, 0);
            uint16_t nz  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, lo, zero, WIRE_NONE, 0);
            uint16_t nhi = emit_node(OP_SUB, FLAG_PURE, 0,
                                     emit_node(OP_SUB, FLAG_PURE, 0, zero, hi, WIRE_NONE, 0),
                                     nz, WIRE_NONE, 0);
            return (ExprVal){ i128_make(nlo, nhi, wt), wt };
        }
        if (ty_is_wide_int(v.type)) {
            uint16_t lo = wide_ld(v.wire, 0), hi = wide_ld(v.wire, (int32_t)cf_wide_limb_bytes());
            uint16_t zero = emit_const_int(0);
            uint16_t nlo = emit_node(OP_SUB, FLAG_PURE, 0, zero, lo, WIRE_NONE, 0);
            uint16_t nz  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, lo, zero, WIRE_NONE, 0);
            uint16_t nhi = emit_node(OP_SUB, FLAG_PURE, 0,
                                    emit_node(OP_SUB, FLAG_PURE, 0, zero, hi, WIRE_NONE, 0),
                                    nz, WIRE_NONE, 0);
            return (ExprVal){ wide_make(nlo, nhi), v.type };
        }
        if (ty_is_quad(v.type)) {
            if (cf_uses_x87_quad()) {
                uint16_t slot = quad_result_slot(v.type);
                v.wire = x87_node(X87_NEG, 0, v.wire, WIRE_NONE, slot);
            } else {
                v.wire = typed_libcall("__negtf2", v.type, &v, 1);
            }
            return v;
        }
        if (ty_is_float(v.type)) {
            ExprVal r = { emit_node(OP_FNEG, FLAG_PURE | type_wire_flags(v.type), 0,
                                    v.wire, WIRE_NONE, WIRE_NONE, 0), v.type };
            return r;
        }
        CType rt = (cf_type_size(v.type) < cf_type_size(cf_int_type(false))) ? cf_int_type(false) : v.type;
        uint16_t w = emit_node(OP_NEG, FLAG_PURE, 0, v.wire, WIRE_NONE, WIRE_NONE, 0);
        emit_overflow_check(OP_NEG, v.wire, WIRE_NONE, w, rt);
        if (rt.base == TY_U32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        else if (rt.base == TY_I32) w = emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { w, rt };
        return r;
    }
    if (k == TOK_TILDE) {
        cf_token_pos++;
        ExprVal v = synth_unary(NULL);
        if (cf_type_is_complex(v.type)) {
            /* GNU extension: ~z is the conjugate of z. */
            CType elem = cf_complex_element(v.type);
            uint16_t re = complex_part_load(v.type, v.wire, false);
            uint16_t im = complex_negate(elem, complex_part_load(v.type, v.wire, true));
            return (ExprVal){complex_make(v.type, re, im), v.type};
        }
        if (ty_is_quad(v.type)) cf_die((int)cur_line(), "invalid long double operator");
        if (ty_is_wide_int(v.type))
            return (ExprVal){ wide_make(
                emit_node(OP_BITNOT, FLAG_PURE, 0, wide_ld(v.wire, 0), WIRE_NONE, WIRE_NONE, 0),
                emit_node(OP_BITNOT, FLAG_PURE, 0, wide_ld(v.wire, (int32_t)cf_wide_limb_bytes()), WIRE_NONE, WIRE_NONE, 0)), v.type };
        CType rt = (cf_type_size(v.type) < cf_type_size(cf_int_type(false))) ? cf_int_type(false) : v.type;
        uint16_t w = emit_node(OP_BITNOT, FLAG_PURE, 0, v.wire, WIRE_NONE, WIRE_NONE, 0);
        if (rt.base == TY_U32) w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
        else if (rt.base == TY_I32) w = emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
        ExprVal r = { w, rt };
        return r;
    }
    if (k == TOK_BANG) {
        cf_token_pos++;
        ExprVal v = synth_unary(NULL);
        if (cf_type_is_complex(v.type)) {
            uint16_t nonzero = coerce_wire(v.wire, v.type, make_type(TY_BOOL));
            return (ExprVal){emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, nonzero,
                                       WIRE_NONE, WIRE_NONE, 0), cf_int_type(false)};
        }
        if (ty_is_quad(v.type)) v.wire = quad_truth(v.wire);
        if (ty_is_wide_int(v.type)) { v.wire = wide_truth(v.wire); v.type = cf_int_type(false); }
        if (ty_is_float(v.type)) {
            uint16_t z = ty_is_f32(v.type) ? emit_const_f32(0.0f) : emit_const_f64(0);
            ExprVal r = { emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL | (ty_is_f32(v.type) ? FLAG_F32 : 0),
                                    CC_EQ, v.wire, z, WIRE_NONE, 0), cf_int_type(false) };
            return r;
        }
        ExprVal r = { emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, v.wire, WIRE_NONE, WIRE_NONE, 0),
                      cf_int_type(false) };
        return r;
    }
    if (k == TOK_AMP) {
        cf_token_pos++;
        if (peek_kind() == TOK_IDENT) {
            CfStr fname = tok_name(cur_tok());
            /* `&name` is the function's address; `&name(...)` is not -- that is
             * the address of a call result, e.g. Doom-style
             * `&cur_tok()->val`, which is an ordinary member lvalue. */
            bool followed_by_call = (g_cf.tokens[cf_token_pos + 1].kind == TOK_LPAREN);
            if (!followed_by_call && cf_synth_find_local(fname) < 0 && cf_synth_find_symbol(SYM_GLOBAL, fname) < 0) {
                int cid = cf_synth_find_symbol(SYM_CORE, fname);
                if (cid >= 0) {
                    cf_token_pos++;
                    ExprVal r = { emit_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cid),
                                  fn_ptr_type_for_core(cid) };
                    return r;
                }
                int xid = cf_synth_find_symbol(SYM_EXTERN, fname);
                if (xid >= 0 && !g_cf.externs[xid].is_var) {
                    cf_token_pos++;
                    ExprVal r = { emit_node(OP_CORE_ADDR, FLAG_PURE, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, xid),
                                  fn_ptr_type_for_extern(xid) };
                    return r;
                }
            }
        }
        LVal lv = synth_operand_lvalue();
        if (lv.kind == LV_NONE) cf_die((int)cur_line(), "cannot take address of non-lvalue");
        if (lv.kind == LV_FLOP) {
            /* Address-taken register local the escape prescan missed
             * (e.g. `&x` behind a cast): spill it to a stack home and
             * demote the local so later accesses go through memory. */
            uint32_t off = reserve_local_storage(lv.type, 0);
            uint16_t saddr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                       WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
            LVal home = { LV_MEM, 0, saddr, WIRE_NONE, 0, 0, lv.type };
            emit_mem_store(home, read_flop((uint16_t)lv.slot));
            for (uint32_t li = 0; li < s_local_count; li++)
                if (!s_locals[li].on_stack && s_locals[li].slot == lv.slot) {
                    s_locals[li].on_stack = 1;
                    s_locals[li].stack_off = off;
                }
            s_var_wire[lv.slot] = WIRE_NONE;
            s_var_dirty[lv.slot] = 0;
            lv = home;
        }
        ExprVal r = { lval_address(lv), addr_of_type(lv.type) };
        return r;
    }
    if (k == TOK_STAR) {
        cf_token_pos++;
        ExprVal p = synth_unary(NULL);
        if (assignment && is_assign_op(peek_kind())) {
            s_deref_fn_designator = false;
            *assignment = (LVal){LV_MEM, 0, p.wire, WIRE_NONE, 0, 0, cf_deref_type(p.type)};
            return (ExprVal){0};
        }
        if (p.type.fn_sig > 0 && p.type.ptr_depth == 1 && !p.type.is_array) {
            s_deref_fn_designator = true;
            return p; /* A function designator decays back to the same pointer. */
        }
        s_deref_fn_designator = false;
        CType dt = cf_deref_type(p.type);
        if (dt.is_array && !dt.ptr_to_arr) {
            ExprVal r = { p.wire, dt };
            return r;
        }
        LVal lv = { LV_MEM, 0, p.wire, WIRE_NONE, 0, 0, dt };
        return lval_to_rval(lv);
    }
    if (k == TOK_INC || k == TOK_DEC) {
        cf_token_pos++;
        LVal lv = synth_operand_lvalue();
        if (lv.kind == LV_NONE) cf_die((int)cur_line(), "lvalue required for prefix ++/--");
        if (cf_type_is_complex(lv.type)) return complex_increment(lv, k == TOK_DEC, true);
        if (atomic_object(lv.type))
            return atomic_update(lv, (ExprVal){emit_const_int(1), cf_int_type(false)}, k == TOK_DEC, true);
        if (ty_is_quad(lv.type) || ty_is_128int(lv.type)) return quad_increment(lv, k == TOK_DEC, true);
        if (ty_is_wide_int(lv.type)) return wide_increment(lv, k == TOK_DEC, true);
        ExprVal old_v = lval_to_rval(lv);
        uint16_t next_w;
        if (ty_is_float(lv.type)) {
            uint16_t one = ty_is_f32(lv.type) ? emit_const_f32(1.0f) : emit_const_f64(0x3FF0000000000000LL);
            next_w = emit_node(k == TOK_INC ? OP_FADD : OP_FSUB, FLAG_PURE | type_wire_flags(lv.type),
                               0, old_v.wire, one, WIRE_NONE, 0);
        } else {
            int64_t step = (lv.type.ptr_depth > 0) ? (int64_t)cf_type_size(cf_deref_type(lv.type)) : 1;
            uint16_t one = emit_const_int(step);
            next_w = emit_node(k == TOK_INC ? OP_ADD : OP_SUB, FLAG_PURE, 0, old_v.wire, one, WIRE_NONE, 0);
            emit_overflow_check(k == TOK_INC ? OP_ADD : OP_SUB, old_v.wire, one, next_w, lv.type);
            if (lv.type.ptr_depth == 0 && lv.type.base != TY_I32 && lv.type.base != TY_I64 && lv.type.base != TY_U64) {
                /* See synth_postfix_tail: the arithmetic result is a native
                 * int, so narrow/zero-extend it from the target word type. */
                next_w = convert_value(next_w, word_int_type(false), lv.type);
            }
        }
        if (lv.kind == LV_FLOP) write_flop((uint16_t)lv.slot, next_w);
        else emit_mem_store(lv, next_w);
        if (lv.kind == LV_BITFIELD) next_w = narrow_bitfield(lv, next_w);
        ExprVal r = { next_w, lv.type };
        return r;
    }

    return synth_postfix(assignment, true);
}

/* Usual arithmetic conversions with at least one complex operand: the
 * element type is the usual arithmetic type of the operands' real types. */
static CType complex_arith_type(CType a, CType b) {
    CType ea = cf_type_is_complex(a) ? cf_complex_element(a) : a;
    CType eb = cf_type_is_complex(b) ? cf_complex_element(b) : b;
    CType elem = usual_arith_type(ea, eb);
    if (ty_is_quad(elem) || elem.unsupported_long_double) elem = long_double_type();
    return cf_complex_type(elem);
}

static uint16_t complex_fp(uint8_t op, CType elem, uint16_t a, uint16_t b) {
    if (ty_is_quad(elem)) {
        uint16_t c_op = op == OP_FADD ? TOK_PLUS : op == OP_FSUB ? TOK_MINUS :
                        op == OP_FMUL ? TOK_STAR : TOK_SLASH;
        return quad_binary(c_op, (ExprVal){a, elem}, (ExprVal){b, elem}).wire;
    }
    return emit_node(op, FLAG_PURE | type_wire_flags(elem), 0, a, b, WIRE_NONE, 0);
}

static uint16_t complex_negate(CType elem, uint16_t value) {
    if (ty_is_quad(elem))
        return quad_binary(TOK_MINUS, (ExprVal){complex_zero(elem), elem},
                           (ExprVal){value, elem}).wire;
    return emit_node(OP_FNEG, FLAG_PURE | type_wire_flags(elem), 0,
                     value, WIRE_NONE, WIRE_NONE, 0);
}

/* |x| for a real value of `elem`: a quad is an address, so clear its sign bit
 * in a private copy rather than treating the address as a float. */
static uint16_t complex_abs(CType elem, uint16_t value) {
    if (ty_is_quad(elem)) {
        uint32_t off = reserve_local_storage(elem, 0);
        uint16_t dst = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                 WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
        complex_quad_copy(dst, value);
        uint16_t hi = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_I64, 0),
                                dst, WIRE_NONE, WIRE_NONE, 8);
        /* x87's sign is bit 15 of the exponent word; IEEE binary128's is the
         * top bit of the high word. */
        int64_t sign_mask = cf_uses_x87_quad() ? 0x7FFF : INT64_MAX;
        hi = emit_node(OP_AND, FLAG_PURE, 0, hi, emit_const_int(sign_mask), WIRE_NONE, 0);
        emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), dst, WIRE_NONE, hi, 8);
        return dst;
    }
    return emit_node(OP_FABS, FLAG_PURE | type_wire_flags(elem), 0,
                     value, WIRE_NONE, WIRE_NONE, 0);
}

static ExprVal complex_binary_op(uint16_t op, ExprVal lhs, ExprVal rhs) {
    if (ty_is_ptr_or_arr(lhs.type) || ty_is_ptr_or_arr(rhs.type))
        cf_die((int)cur_line(), "invalid operands to binary expression");
    CType ct = complex_arith_type(lhs.type, rhs.type);
    CType elem = cf_complex_element(ct);
    uint16_t lw = convert_value(lhs.wire, lhs.type, ct);
    uint16_t rw = convert_value(rhs.wire, rhs.type, ct);
    uint16_t lre = complex_part_load(ct, lw, false), lim = complex_part_load(ct, lw, true);
    uint16_t rre = complex_part_load(ct, rw, false), rim = complex_part_load(ct, rw, true);
    if (op == TOK_EQ || op == TOK_NE) {
        uint16_t re_eq, im_eq;
        if (ty_is_quad(elem)) {
            re_eq = quad_binary(TOK_EQ, (ExprVal){lre, elem}, (ExprVal){rre, elem}).wire;
            im_eq = quad_binary(TOK_EQ, (ExprVal){lim, elem}, (ExprVal){rim, elem}).wire;
        } else {
            uint8_t fl = FLAG_PURE | FLAG_BOOL | (ty_is_f32(elem) ? FLAG_F32 : 0);
            re_eq = emit_node(OP_FCMP, fl, CC_EQ, lre, rre, WIRE_NONE, 0);
            im_eq = emit_node(OP_FCMP, fl, CC_EQ, lim, rim, WIRE_NONE, 0);
        }
        uint16_t both = emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, re_eq, im_eq, WIRE_NONE, 0);
        if (op == TOK_NE) both = emit_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, both, WIRE_NONE, WIRE_NONE, 0);
        return (ExprVal){both, cf_int_type(false)};
    }
    if (op != TOK_PLUS && op != TOK_MINUS && op != TOK_STAR && op != TOK_SLASH)
        cf_die((int)cur_line(), "invalid operator on complex values");
    uint16_t re, im;
    if (op == TOK_PLUS || op == TOK_MINUS) {
        uint8_t nop = op == TOK_PLUS ? OP_FADD : OP_FSUB;
        re = complex_fp(nop, elem, lre, rre);
        im = complex_fp(nop, elem, lim, rim);
    } else if (op == TOK_STAR) {
        uint16_t ac = complex_fp(OP_FMUL, elem, lre, rre);
        uint16_t bd = complex_fp(OP_FMUL, elem, lim, rim);
        uint16_t ad = complex_fp(OP_FMUL, elem, lre, rim);
        uint16_t bc = complex_fp(OP_FMUL, elem, lim, rre);
        re = complex_fp(OP_FSUB, elem, ac, bd);
        im = complex_fp(OP_FADD, elem, ad, bc);
    } else {
        /* Smith's algorithm: scale by the larger denominator part so the
         * intermediate squares cannot overflow or underflow.  A float divide
         * is carried out in double precision, as libgcc's __divsc3 does when
         * the hardware has double. */
        CType work = ty_is_f32(elem) ? make_type(TY_F64) : elem;
        if (ty_is_f32(elem)) {
            lre = coerce_wire(lre, elem, work); lim = coerce_wire(lim, elem, work);
            rre = coerce_wire(rre, elem, work); rim = coerce_wire(rim, elem, work);
        }
        uint16_t abs_re = complex_abs(work, rre);
        uint16_t abs_im = complex_abs(work, rim);
        uint16_t im_bigger = ty_is_quad(work)
            ? quad_binary(TOK_LT, (ExprVal){abs_re, work}, (ExprVal){abs_im, work}).wire
            : emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL | (ty_is_f32(work) ? FLAG_F32 : 0),
                        CC_LT, abs_re, abs_im, WIRE_NONE, 0);
        uint16_t ratio_im = complex_fp(OP_FDIV, work, rre, rim);
        uint16_t ratio_re = complex_fp(OP_FDIV, work, rim, rre);
        uint16_t den_im = complex_fp(OP_FADD, work,
                                    complex_fp(OP_FMUL, work, rre, ratio_im), rim);
        uint16_t den_re = complex_fp(OP_FADD, work,
                                    complex_fp(OP_FMUL, work, rim, ratio_re), rre);
        uint16_t re_im = complex_fp(OP_FDIV, work,
                                   complex_fp(OP_FADD, work,
                                              complex_fp(OP_FMUL, work, lre, ratio_im), lim),
                                   den_im);
        uint16_t im_im = complex_fp(OP_FDIV, work,
                                   complex_fp(OP_FSUB, work,
                                              complex_fp(OP_FMUL, work, lim, ratio_im), lre),
                                   den_im);
        uint16_t re_re = complex_fp(OP_FDIV, work,
                                   complex_fp(OP_FADD, work,
                                              complex_fp(OP_FMUL, work, lim, ratio_re), lre),
                                   den_re);
        uint16_t im_re = complex_fp(OP_FDIV, work,
                                   complex_fp(OP_FSUB, work,
                                              lim, complex_fp(OP_FMUL, work, lre, ratio_re)),
                                   den_re);
        re = emit_node(OP_MUX, FLAG_PURE | type_wire_flags(work), 0, re_im, re_re, im_bigger, 0);
        im = emit_node(OP_MUX, FLAG_PURE | type_wire_flags(work), 0, im_im, im_re, im_bigger, 0);
        if (ty_is_f32(elem)) {
            re = coerce_wire(re, work, elem);
            im = coerce_wire(im, work, elem);
        }
    }
    return (ExprVal){complex_make(ct, re, im), ct};
}

/* GCC extends ++/-- to complex operands: the increment is the real 1. */
static ExprVal complex_increment(LVal lv, bool subtract, bool updated) {
    ExprVal old = lval_to_rval(lv);
    if (!updated) {
        uint32_t off = reserve_local_storage(old.type, 0);
        uint16_t copy = emit_node(OP_STACK_ADDR, FLAG_PURE, 0,
                                  WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
        emit_struct_copy(copy, old.wire, cf_type_size(old.type));
        old.wire = copy;
    }
    ExprVal one = {emit_const_int(1), cf_int_type(false)};
    ExprVal value = complex_binary_op(subtract ? TOK_MINUS : TOK_PLUS, old, one);
    emit_mem_store(lv, value.wire);
    return updated ? value : old;
}

static ExprVal synth_binary_op(uint16_t op, ExprVal lhs, ExprVal rhs) {
    if (ty_is_128int(lhs.type) || ty_is_128int(rhs.type))
        return int128_binary(op, lhs, rhs);
    /* Pointer arithmetic first: on a 32-bit target `ptr + uint64_t` has a
     * wide-int operand, and falling into wide_binary would add the raw index
     * without the element-size scale (f + i became &f + i, not &f + i*4). */
    if ((op == TOK_PLUS || op == TOK_MINUS) && (ty_is_ptr_or_arr(lhs.type) || ty_is_ptr_or_arr(rhs.type))) {
        if (op == TOK_MINUS && ty_is_ptr_or_arr(lhs.type) && ty_is_ptr_or_arr(rhs.type)) {
            uint32_t esz = cf_type_size(cf_deref_type(lhs.type));
            uint16_t diff = emit_node(OP_SUB, FLAG_PURE, 0, lhs.wire, rhs.wire, WIRE_NONE, 0);
            if (esz > 1) {
                uint16_t c = emit_const_int((int64_t)esz);
                diff = emit_node(OP_SDIV, FLAG_PURE, 0, diff, c, WIRE_NONE, 0);
            }
            ExprVal r = { diff, word_int_type(false) };
            return r;
        }
        if (op == TOK_PLUS && ty_is_ptr_or_arr(lhs.type) && ty_is_ptr_or_arr(rhs.type))
            cf_die((int)cur_line(), "invalid operands to binary '+' (cannot add two pointers)");
        if (op == TOK_MINUS && !ty_is_ptr_or_arr(lhs.type))
            cf_die((int)cur_line(), "invalid operands to binary '-' (cannot subtract pointer from integer)");
        ExprVal ptr = ty_is_ptr_or_arr(lhs.type) ? lhs : rhs;
        ExprVal idx = ty_is_ptr_or_arr(lhs.type) ? rhs : lhs;
        uint32_t esz = cf_type_size(cf_deref_type(ptr.type));
        /* `&sym +/- const` in native-object x86-64 mode: fold to an
         * absolute materialization (movabs + ABS64 reloc) so the value
         * is the link-time address +/- const.  A RIP-relative lea plus
         * a runtime add/sub gives the wrong value when the code runs
         * at a different address than linked (early boot code such as
         * __startup_64 computing _text - __START_KERNEL_map).  Never
         * under -fPIE/-fPIC: there the lea+add runtime value is the
         * correct one, and ABS64 would create a text relocation the
         * -pie link rejects (compressed/vdso-style objects). */
        if (cf_abi_arch() == ARCH_X64 && (g_cf.cli_flags & CLI_HOSTED_OBJ) &&
            !(g_cf.cli_flags & (CLI_SHARED | CLI_PIC)) && esz >= 1 &&
            (op == TOK_PLUS || ty_is_ptr_or_arr(lhs.type))) {
            uint16_t pw = ptr.wire;
            for (uint32_t steps = 0; pw != WIRE_NONE && pw < g_cf.node_count &&
                                     g_cf.nodes[pw].op == OP_COPY; ) {
                if (++steps > g_cf.node_count) break;
                pw = g_cf.nodes[pw].in0;
            }
            int64_t cval = 0;
            if (pw != WIRE_NONE && pw < g_cf.node_count &&
                ((g_cf.nodes[pw].op == OP_GLOB_ADDR && g_cf.nodes[pw].aux == 0) ||
                 (g_cf.nodes[pw].op == OP_CORE_ADDR && g_cf.nodes[pw].aux <= 1)) &&
                synth_const_wire_value(idx.wire, &cval, 0)) {
                uint64_t bytes = (uint64_t)cval * (uint64_t)esz;
                int64_t ad = op == TOK_PLUS ? (int64_t)bytes : -(int64_t)bytes;
                uint16_t cw = emit_const_int(ad);
                uint16_t w = emit_node(g_cf.nodes[pw].op, FLAG_PURE,
                                       (g_cf.nodes[pw].op == OP_CORE_ADDR && g_cf.nodes[pw].aux == 1) ? 3 : 2,
                                       WIRE_NONE, cw, WIRE_NONE, g_cf.nodes[pw].imm);
                ExprVal r = { w, ptr.type };
                return r;
            }
        }
        uint16_t iw = coerce_wire(idx.wire, idx.type, word_int_type(true));
        if (esz > 1) {
            uint16_t c = emit_const_int((int64_t)esz);
            iw = emit_node(OP_MUL, FLAG_PURE, 0, iw, c, WIRE_NONE, 0);
        }
        uint16_t w = emit_node(op == TOK_PLUS ? OP_ADD : OP_SUB, FLAG_PURE, 0, ptr.wire, iw, WIRE_NONE, 0);
        ExprVal r = { w, ptr.type };
        return r;
    }
    if (cf_type_is_complex(lhs.type) || cf_type_is_complex(rhs.type))
        return complex_binary_op(op, lhs, rhs);
    if (ty_is_quad(lhs.type) || ty_is_quad(rhs.type))
        return quad_binary(op, lhs, rhs);
    if (ty_is_wide_int(lhs.type) || ty_is_wide_int(rhs.type))
        return wide_binary(op, lhs, rhs);

    /* Comparison operators */
    if (op == TOK_EQ || op == TOK_NE || op == TOK_LT || op == TOK_LE || op == TOK_GT || op == TOK_GE) {
        if (ty_is_float(lhs.type) || ty_is_float(rhs.type)) {
            CType ct = usual_arith_type(lhs.type, rhs.type);
            uint16_t lw = coerce_wire(lhs.wire, lhs.type, ct);
            uint16_t rw = coerce_wire(rhs.wire, rhs.type, ct);
            uint8_t cc = CC_EQ;
            if (op == TOK_EQ) cc = CC_EQ;
            else if (op == TOK_NE) cc = CC_NE;
            else if (op == TOK_LT) cc = CC_LT;
            else if (op == TOK_LE) cc = CC_LE;
            else if (op == TOK_GT) cc = CC_GT;
            else if (op == TOK_GE) cc = CC_GE;
            uint16_t w = emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL | (ty_is_f32(ct) ? FLAG_F32 : 0),
                                   cc, lw, rw, WIRE_NONE, 0);
            ExprVal r = { w, cf_int_type(false) };
            return r;
        }
        /* Pointers compare in the target's word type: U64 on LP64, but U32 on
         * ILP32 (IA-32), where coercing to U64 turns each operand into an
         * 8-byte pair and the OP_CMP then compares the pair addresses instead
         * of the pointer values. */
        CType ct = (ty_is_ptr_or_arr(lhs.type) || ty_is_ptr_or_arr(rhs.type))
                   ? word_int_type(true) : usual_arith_type(lhs.type, rhs.type);
        uint16_t lw = coerce_wire(lhs.wire, lhs.type, ct);
        uint16_t rw = coerce_wire(rhs.wire, rhs.type, ct);
        bool u = ty_is_unsigned(ct);
        uint8_t cc = CC_EQ;
        if (op == TOK_EQ) cc = CC_EQ;
        else if (op == TOK_NE) cc = CC_NE;
        else if (op == TOK_LT) cc = u ? CC_LO : CC_LT;
        else if (op == TOK_LE) cc = u ? CC_LS : CC_LE;
        else if (op == TOK_GT) cc = u ? CC_HI : CC_GT;
        else if (op == TOK_GE) cc = u ? CC_HS : CC_GE;
        ExprVal r = { emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, lw, rw, WIRE_NONE, 0), cf_int_type(false) };
        return r;
    }

    /* Arithmetic & Bitwise */
    bool shift = op == TOK_LSHIFT || op == TOK_RSHIFT;
    CType ct = usual_arith_type(lhs.type, rhs.type);
    if (shift) {
        if (s_check_overflow && (!integer_width(lhs.type) || !integer_width(rhs.type)))
            cf_die((int)cur_line(), "shift requires integer operands");
        /* C: shifts use integer promotion on the LEFT operand only; the right
         * (the count) never participates in the result type.  Folding both
         * sides together made `int64 >> uint64` unsigned and emitted a logical
         * shift (zero-fill) for a negative value, which is a miscompile the
         * existing test corpus never reached because its shifts are all
         * constant-folded (found by the shiftdiv fuzzer, seed 3). */
        ct = usual_arith_type(lhs.type, cf_int_type(false));
    }
    uint16_t lw = coerce_wire(lhs.wire, lhs.type, ct);
    /* Retain the full count and sign-extend signed counts for the unsigned guard. */
    CType count_type = shift && s_check_overflow ? make_type(TY_U64) : ct;
    uint16_t rw = coerce_wire(rhs.wire, rhs.type, count_type);

    if (ty_is_float(ct)) {
        uint8_t nop = OP_FADD;
        if (op == TOK_PLUS)  nop = OP_FADD;
        else if (op == TOK_MINUS) nop = OP_FSUB;
        else if (op == TOK_STAR)  nop = OP_FMUL;
        else if (op == TOK_SLASH) nop = OP_FDIV;
        else cf_die((int)cur_line(), "invalid floating-point operator");
        ExprVal r = { emit_node(nop, FLAG_PURE | type_wire_flags(ct), 0, lw, rw, WIRE_NONE, 0), ct };
        return r;
    }

    bool u = ty_is_unsigned(ct);
    uint8_t nop = OP_ADD;
    switch (op) {
    case TOK_PLUS:    nop = OP_ADD; break;
    case TOK_MINUS:   nop = OP_SUB; break;
    case TOK_STAR:    nop = OP_MUL; break;
    case TOK_SLASH:   nop = u ? OP_UDIV : OP_SDIV; break;
    case TOK_PERCENT: nop = u ? OP_UMOD : OP_SMOD; break;
    case TOK_AMP:     nop = OP_AND; break;
    case TOK_PIPE:    nop = OP_OR;  break;
    case TOK_CARET:   nop = OP_XOR; break;
    case TOK_LSHIFT:  nop = OP_SHL; break;
    case TOK_RSHIFT:  nop = u ? OP_LSR : OP_ASR; break;
    default: cf_die((int)cur_line(), "invalid binary operator");
    }
    if (nop == OP_SDIV || nop == OP_SMOD) emit_div_overflow_check(lw, rw, ct);
    if (nop == OP_SDIV || nop == OP_SMOD || nop == OP_UDIV || nop == OP_UMOD)
        emit_div_zero_check(rw);
    if (shift) emit_shift_check(lw, rw, ct, nop == OP_SHL);
    /* Identity folds with a constant operand (x & 0, x | 0, x + 0, x * 1):
     * returning the other operand (or a constant) directly keeps dead
     * guards recognizable at synth time (IS_DAX with S_DAX=0, flag & 0). */
    {
        int64_t lc = 0, rc = 0;
        bool lk = synth_const_wire_value(lw, &lc, 0);
        bool rk = synth_const_wire_value(rw, &rc, 0);
        if (lk || rk) {
            int64_t c = lk ? lc : rc;
            uint16_t other = lk ? rw : lw;
            bool take_other = false, take_const = false;
            int64_t cr = 0;
            switch (nop) {
            case OP_AND: if (c == 0) { take_const = true; cr = 0; } else if (c == -1) take_other = true; break;
            case OP_OR:  if (c == 0) take_other = true; else if (c == -1) { take_const = true; cr = -1; } break;
            case OP_XOR: if (c == 0) take_other = true; break;
            case OP_ADD: if (c == 0) take_other = true; break;
            case OP_SUB: if (rk && rc == 0) { take_other = true; other = lw; } break;
            case OP_MUL: if (c == 0) { take_const = true; cr = 0; } else if (c == 1) take_other = true; break;
            case OP_SHL: case OP_LSR: case OP_ASR:
                if (rk && rc == 0 && !lk) take_other = true;
                break;
            default: break;
            }
            if (take_const) {
                ExprVal r = { coerce_wire(emit_const_int(cr), word_int_type(true), ct), ct };
                return r;
            }
            if (take_other) {
                ExprVal r = { other, ct };
                return r;
            }
        }
    }
    uint16_t w = emit_node(nop, FLAG_PURE, 0, lw, rw, WIRE_NONE, 0);
    set_node_hls_type(w, ct);
    emit_overflow_check(nop, lw, rw, w, ct);
    if (ct.base == TY_U32 && (nop == OP_ADD || nop == OP_SUB || nop == OP_MUL || nop == OP_SHL)) {
        w = emit_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, w, WIRE_NONE, WIRE_NONE, 0);
    } else if (ct.base == TY_I32 && (nop == OP_SHL)) {
        w = emit_node(OP_SXTW, FLAG_PURE, 0, w, WIRE_NONE, WIRE_NONE, 0);
    }
    ExprVal r = { w, ct };
    return r;
}

static int binop_prec(uint16_t k) {
    switch (k) {
    case TOK_STAR: case TOK_SLASH: case TOK_PERCENT: return 10;
    case TOK_PLUS: case TOK_MINUS: return 9;
    case TOK_LSHIFT: case TOK_RSHIFT: return 8;
    case TOK_LT: case TOK_LE: case TOK_GT: case TOK_GE: return 7;
    case TOK_EQ: case TOK_NE: return 6;
    case TOK_AMP: return 5;
    case TOK_CARET: return 4;
    case TOK_PIPE: return 3;
    case TOK_LAND: return 2;
    case TOK_LOR: return 1;
    default: return 0;
    }
}

static uint16_t to_bool_wire(ExprVal v) {
    if (cf_type_is_complex(v.type)) return coerce_wire(v.wire, v.type, make_type(TY_BOOL));
    if (ty_is_quad(v.type)) return quad_truth(v.wire);
    if (ty_is_wide_int(v.type)) return wide_truth(v.wire);
    if (ty_is_float(v.type)) {
        uint16_t z = ty_is_f32(v.type) ? emit_const_f32(0.0f) : emit_const_f64(0);
        return emit_node(OP_FCMP, FLAG_PURE | FLAG_BOOL | (ty_is_f32(v.type) ? FLAG_F32 : 0),
                         CC_NE, v.wire, z, WIRE_NONE, 0);
    }
    return v.wire;
}

static ExprVal synth_prec_tail(ExprVal lhs, int min_prec) {
    for (;;) {
        uint16_t op = peek_kind();
        int prec = binop_prec(op);
        if (prec < min_prec) break;
        cf_token_pos++;

        if (op == TOK_LAND || op == TOK_LOR) {
            /* Constant LHS short-circuits the whole operator: skip the
             * RHS tokens (not evaluated) or take the RHS value directly. */
            {
                uint16_t lc0 = to_bool_wire(lhs);
                int64_t lcv = 0;
                if (synth_const_wire_value(lc0, &lcv, 0)) {
                    bool is_and = (op == TOK_LAND);
                    bool lhs_true = lcv != 0;
                    if ((is_and && !lhs_true) || (!is_and && lhs_true)) {
                        /* Skip RHS expression tokens at this precedence. */
                        int depth = 0;
                        while (peek_kind() != TOK_EOF) {
                            uint16_t tk = peek_kind();
                            if (depth == 0) {
                                if (tk == TOK_SEMI || tk == TOK_COMMA || tk == TOK_COLON ||
                                    tk == TOK_QUEST ||
                                    tk == TOK_RBRACE || tk == TOK_RPAREN || tk == TOK_RBRACK ||
                                    is_assign_op(tk)) break;
                                int p2 = binop_prec(tk);
                                if (p2 && p2 < prec + 1) break;
                            }
                            if (tk == TOK_LPAREN || tk == TOK_LBRACK || tk == TOK_LBRACE) depth++;
                            else if (tk == TOK_RPAREN || tk == TOK_RBRACK || tk == TOK_RBRACE) {
                                if (depth == 0) break;
                                depth--;
                            }
                            cf_token_pos++;
                        }
                        lhs.wire = emit_const_int(is_and ? 0 : 1);
                        lhs.type = cf_int_type(false);
                    } else {
                        ExprVal rhs = synth_prec_tail(synth_unary(NULL), prec + 1);
                        lhs.wire = coerce_wire(rhs.wire, rhs.type, make_type(TY_BOOL));
                        lhs.type = cf_int_type(false);
                    }
                    continue;
                }
            }
            /* Short-circuit && / || */
            uint32_t lbl_short = alloc_label();
            uint32_t lbl_end   = alloc_label();
            /* Allocate a temporary Flip-Flop slot? Even cleaner: evaluate via local temp slot */
            if (s_cur_core->num_locals == MAX_LOCALS)
                cf_die((int)cur_line(), "too many locals for &&/||");
            uint16_t tmp_slot = cf_add_core_slot(s_cur_core, (FlopSlot){0});
            cf_flop_count(s_cur_core, 0);

            uint16_t lc = to_bool_wire(lhs);
            emit_cond_branch(op == TOK_LAND ? OP_BRZ : OP_BRNZ, lc, lbl_short);
            ExprVal rhs = synth_prec_tail(synth_unary(NULL), prec + 1);
            uint16_t rb = coerce_wire(rhs.wire, rhs.type, make_type(TY_BOOL));
            emit_node(OP_FFLOP_WR, 0, 0, rb, WIRE_NONE, WIRE_NONE, tmp_slot);
            flush_and_invalidate_flops();
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);

            emit_label(lbl_short);
            uint16_t sc = emit_const_int(op == TOK_LAND ? 0 : 1);
            emit_node(OP_FFLOP_WR, 0, 0, sc, WIRE_NONE, WIRE_NONE, tmp_slot);
            emit_block_label(lbl_end);
            lhs.wire = emit_node(OP_FFLOP_RD, FLAG_PURE | FLAG_BOOL, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, tmp_slot);
            lhs.type = cf_int_type(false);
            continue;
        }

        ExprVal rhs = synth_prec_tail(synth_unary(NULL), prec + 1);
        lhs = synth_binary_op(op, lhs, rhs);
    }
    return lhs;
}

static bool volatile_name(CfStr name) {
    int id = cf_synth_find_local(name);
    if (id >= 0) return s_locals[id].type.volatile_quals != 0;
    id = cf_synth_find_symbol(SYM_GLOBAL, name);
    if (id >= 0) return g_cf.globals[id].type.volatile_quals != 0;
    id = cf_synth_find_symbol(SYM_EXTERN, name);
    return id >= 0 && g_cf.externs[id].is_var && g_cf.externs[id].ret_type.volatile_quals != 0;
}

static bool expr_tokens_are_pure(uint32_t start, uint32_t end) {
    bool has_volatile_types = cf_decl_has_volatile_types();
    for (uint32_t i = start; i < end; i++) {
        uint16_t k = g_cf.tokens[i].kind;
        if (k == TOK_INC || k == TOK_DEC || is_assign_op(k) ||
            k == TOK_LAND || k == TOK_LOR || k == TOK_LBRACK || k == TOK_ARROW ||
            k == TOK_KW_VOLATILE || (k == TOK_DOT && has_volatile_types)) {
            return false;
        }
        /* `/` and `%` are not harmless to evaluate on the path not taken: a
         * ternary lowers both arms and selects (`c ? a / d : k` became a MUX
         * over an unconditional divide), x86's divide traps when the divisor is
         * zero, and ARM's returns zero -- so `d ? a / d : 7` crashed the JIT on
         * x86-64 and quietly worked on arm64. The IR-level if-conversion already
         * refuses to speculate a division; this is the same rule, at the frontend
         * where the branchless ternary is chosen. */
        if (k == TOK_SLASH || k == TOK_PERCENT) return false;
        if (k == TOK_STAR) {
            /* Allow binary multiply (preceded by value), reject unary pointer dereference *p */
            if (i == start) return false;
            uint16_t prev = g_cf.tokens[i - 1].kind;
            if (prev != TOK_IDENT && prev != TOK_INT && prev != TOK_FLOAT &&
                prev != TOK_CHAR) {
                return false;
            }
        }
        if (k == TOK_IDENT && ((i + 1 < end && g_cf.tokens[i + 1].kind == TOK_LPAREN) ||
                               (has_volatile_types && volatile_name(tok_name(&g_cf.tokens[i]))))) {
            return false;
        }
    }
    return true;
}

static CType merge_volatile_pointee(CType type, CType other) {
    if (type.ptr_depth && type.ptr_depth == other.ptr_depth && other.volatile_quals &&
        cf_volatile_qualified(cf_deref_type(other))) {
        CType pointee = cf_deref_type(type);
        cf_qualify_volatile(&pointee);
        type.volatile_quals = pointee.volatile_quals;
    }
    return type;
}

static ExprVal synth_cond_tail(ExprVal first) {
    CF_CHECK_STACK();
    ExprVal c = synth_prec_tail(first, 1);
    if (peek_kind() != TOK_QUEST) return c;
    cf_token_pos++;
    if (peek_kind() == TOK_COLON) {
        /* GNU omitted middle operand: `cond ?: alt` evaluates cond once and
         * only evaluates alt when cond is falsy (short-circuiting). */
        cf_token_pos++;
        uint32_t lbl_else = alloc_label();
        uint32_t lbl_end  = alloc_label();
        uint16_t cw = to_bool_wire(c);
        emit_cond_branch(OP_BRZ, cw, lbl_else);
        if (s_cur_core->num_locals == MAX_LOCALS)
            cf_die((int)cur_line(), "too many locals for ternary");
        ExprVal tv = c;
        if (!ty_is_float(tv.type) && !ty_is_ptr_or_arr(tv.type) &&
            !ty_is_struct(tv.type) && tv.type.base != TY_VOID &&
            cf_type_size(tv.type) < cf_type_size(cf_int_type(false))) {
            tv.wire = coerce_wire(tv.wire, tv.type, cf_int_type(false));
            tv.type = cf_int_type(false);
        }
        bool is_fp = ty_is_float(tv.type);
        uint16_t tmp_slot = cf_add_core_slot(s_cur_core, (FlopSlot){
            .is_fp = is_fp, .is_f32 = ty_is_f32(tv.type),
        });
        cf_flop_count(s_cur_core, is_fp);
        emit_node(OP_FFLOP_WR, type_wire_flags(tv.type), 0, tv.wire, WIRE_NONE, WIRE_NONE, tmp_slot);
        flush_and_invalidate_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);

        emit_label(lbl_else);
        ExprVal fv = synth_cond_tail(synth_unary(NULL));
        bool fv_is_ptr = ty_is_ptr_or_arr(fv.type) && !ty_is_ptr_or_arr(tv.type);
        CType rt = fv_is_ptr
            ? merge_volatile_pointee(fv.type, tv.type)
            : (ty_is_ptr_or_arr(tv.type) || ty_is_struct(tv.type) || tv.type.base == TY_VOID)
                ? merge_volatile_pointee(tv.type, fv.type)
                : usual_arith_type(tv.type, fv.type);
        uint16_t fw = fv_is_ptr ? fv.wire : coerce_wire(fv.wire, fv.type, rt);
        emit_node(OP_FFLOP_WR, type_wire_flags(rt), 0, fw, WIRE_NONE, WIRE_NONE, tmp_slot);
        flush_and_invalidate_flops();
        emit_label(lbl_end);
        uint16_t res_w = emit_node(OP_FFLOP_RD, type_wire_flags(rt), 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, tmp_slot);
        return (ExprVal){ res_w, rt };
    }

    /* Scan to find ':' and end of ternary to test if pure -> Branchless OP_MUX! */
    uint32_t t_start = cf_token_pos;
    int depth = 0, qdepth = 0;
    uint32_t colon_pos = 0;
    uint32_t p = cf_token_pos;
    while (g_cf.tokens[p].kind != TOK_EOF) {
        uint16_t k = g_cf.tokens[p].kind;
        if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
        else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (depth == 0) break; depth--; }
        else if (k == TOK_QUEST && depth == 0) qdepth++;
        else if (k == TOK_COLON && depth == 0) {
            if (qdepth == 0) { colon_pos = p; break; }
            qdepth--;
        } else if ((k == TOK_SEMI || k == TOK_COMMA || k == TOK_RBRACE) && depth == 0) break;
        p++;
    }
    uint32_t f_start = colon_pos + 1;
    p = f_start; depth = 0;
    while (g_cf.tokens[p].kind != TOK_EOF) {
        uint16_t k = g_cf.tokens[p].kind;
        if (k == TOK_LPAREN || k == TOK_LBRACK) depth++;
        else if (k == TOK_RPAREN || k == TOK_RBRACK) { if (depth == 0) break; depth--; }
        else if ((k == TOK_SEMI || k == TOK_COMMA || k == TOK_RBRACE || k == TOK_COLON) && depth == 0) break;
        p++;
    }
    uint32_t f_end = p;

    if (colon_pos > t_start && expr_tokens_are_pure(t_start, colon_pos) && expr_tokens_are_pure(f_start, f_end)) {
        /* Pure branchless FPGA 2:1 MUX! */
        uint16_t cw = to_bool_wire(c);
        ExprVal tv = synth_expr();
        expect_tok(TOK_COLON, "':' in ternary");
        ExprVal fv = synth_cond_tail(synth_unary(NULL));
        /* A struct value is an address, and OP_MUX produces one wire, so a
         * struct ternary cannot be branchless: copy whichever arm was taken
         * into one temp object in the frame.  Both arms are already
         * synthesised here (they are pure, so evaluating both is harmless).
         * Without this a struct CType reached coerce_wire(), which looked up a
         * bogus struct id and crashed the compiler on `S r = c ? x : y;`. */
        if (ty_is_struct(tv.type) || ty_is_struct(fv.type)) {
            /* Complex arms follow the usual arithmetic conversions before the
             * object copy; plain structs just need matching types. */
            if (cf_type_is_complex(tv.type) || cf_type_is_complex(fv.type)) {
                CType ct = complex_arith_type(tv.type, fv.type);
                tv.wire = convert_value(tv.wire, tv.type, ct);
                fv.wire = convert_value(fv.wire, fv.type, ct);
                tv.type = fv.type = ct;
            }
            CType    st    = ty_is_struct(tv.type) ? tv.type : fv.type;
            uint32_t al    = cf_type_align(st);
            uint32_t bytes = cf_type_size(st);
            s_cur_core->local_mem_cursor = (s_cur_core->local_mem_cursor + al - 1) & ~(al - 1);
            uint16_t tmp = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                                     WIRE_NONE, (int32_t)s_cur_core->local_mem_cursor);
            s_cur_core->local_mem_cursor += bytes;
            if (s_cur_core->local_mem_cursor > s_cur_core->local_mem_bytes)
                s_cur_core->local_mem_bytes = s_cur_core->local_mem_cursor;
            cf_record_local_object(s_cur_core, (uint32_t)g_cf.nodes[tmp].imm, bytes);

            uint32_t lbl_else = alloc_label();
            uint32_t lbl_end  = alloc_label();
            emit_node(OP_BRZ, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)lbl_else);
            emit_struct_copy(tmp, tv.wire, bytes);
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
            emit_label(lbl_else);
            emit_struct_copy(tmp, fv.wire, bytes);
            emit_label(lbl_end);

            ExprVal rs = { tmp, st };
            return rs;
        }
        CType rt = (ty_is_ptr_or_arr(tv.type) || ty_is_ptr_or_arr(fv.type))
            ? (ty_is_ptr_or_arr(tv.type) ? merge_volatile_pointee(tv.type, fv.type)
                                         : merge_volatile_pointee(fv.type, tv.type))
            : usual_arith_type(tv.type, fv.type);
        uint16_t tw = coerce_wire(tv.wire, tv.type, rt);
        uint16_t fw = coerce_wire(fv.wire, fv.type, rt);
        g_cf.stat_mux_gates++;
        ExprVal r = { emit_node(OP_MUX, FLAG_PURE | type_wire_flags(rt), 0, tw, fw, cw, 0), rt };
        return r;
    }

    /* General branching ternary (supports calls / memory loads / side effects) */
    uint32_t lbl_else = alloc_label();
    uint32_t lbl_end  = alloc_label();
    uint16_t cw = to_bool_wire(c);
    emit_cond_branch(OP_BRZ, cw, lbl_else);

    ExprVal tv = synth_expr();
    expect_tok(TOK_COLON, "':' in ternary");

    if (s_cur_core->num_locals == MAX_LOCALS)
        cf_die((int)cur_line(), "too many locals for ternary");
    /* C99 6.5.15: integer promotion applies to both arms before the common type
     * is chosen. Without it a narrow unsigned true arm made the false arm's -1
     * store as 0xFFFF, so `at < n ? table[at] : -1` returned 65535. */
    if (!ty_is_float(tv.type) && !ty_is_ptr_or_arr(tv.type) &&
        !ty_is_struct(tv.type) && tv.type.base != TY_VOID &&
        cf_type_size(tv.type) < cf_type_size(cf_int_type(false))) {
        tv.wire = coerce_wire(tv.wire, tv.type, cf_int_type(false));
        tv.type = cf_int_type(false);
    }
    bool is_fp = ty_is_float(tv.type);
    uint16_t tmp_slot = cf_add_core_slot(s_cur_core, (FlopSlot){
        .is_fp = is_fp, .is_f32 = ty_is_f32(tv.type),
    });
    cf_flop_count(s_cur_core, is_fp);

    emit_node(OP_FFLOP_WR, type_wire_flags(tv.type), 0, tv.wire, WIRE_NONE, WIRE_NONE, tmp_slot);
    flush_and_invalidate_flops();
    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);

    emit_label(lbl_else);
    ExprVal fv = synth_cond_tail(synth_unary(NULL));
    bool fv_is_ptr = ty_is_ptr_or_arr(fv.type) && !ty_is_ptr_or_arr(tv.type);
    CType rt;
    if (cf_type_is_complex(tv.type) || cf_type_is_complex(fv.type))
        rt = tv.type;   /* the true arm was already stored with this type */
    else rt = fv_is_ptr
        ? merge_volatile_pointee(fv.type, tv.type)
        : (ty_is_ptr_or_arr(tv.type) || ty_is_struct(tv.type) || tv.type.base == TY_VOID)
            ? merge_volatile_pointee(tv.type, fv.type)
            : usual_arith_type(tv.type, fv.type);
    uint16_t fw = fv_is_ptr ? fv.wire : coerce_wire(fv.wire, fv.type, rt);
    /* The true value was saved before the false arm supplied its type.
     * If the common type needs a different FP format, convert on the
     * true edge and join in a slot of the common type. */
    uint16_t result = tmp_slot;
    if (ty_is_float(rt) && rt.base != tv.type.base) {
        if (s_cur_core->num_locals == MAX_LOCALS)
            cf_die((int)cur_line(), "too many locals for ternary");
        result = cf_add_core_slot(s_cur_core, (FlopSlot){ .is_fp = true, .is_f32 = ty_is_f32(rt) });
        cf_flop_count(s_cur_core, true);
    }
    emit_node(OP_FFLOP_WR, type_wire_flags(rt), 0, fw, WIRE_NONE, WIRE_NONE, result);
    if (result != tmp_slot) {
        uint32_t join = alloc_label();
        flush_and_invalidate_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)join);
        emit_label(lbl_end);
        uint16_t tw = coerce_wire(read_flop(tmp_slot), tv.type, rt);
        emit_node(OP_FFLOP_WR, type_wire_flags(rt), 0, tw, WIRE_NONE, WIRE_NONE, result);
        lbl_end = join;
    }
    emit_block_label(lbl_end);
    uint16_t rw = emit_node(OP_FFLOP_RD, FLAG_PURE | type_wire_flags(rt), 0,
                            WIRE_NONE, WIRE_NONE, WIRE_NONE, result);
    if (!fv_is_ptr) rw = coerce_wire(rw, rt, rt);
    ExprVal r = { rw, rt };
    return r;
}

static uint16_t compound_to_binop(uint16_t k) {
    switch (k) {
    case TOK_PLUSEQ:    return TOK_PLUS;
    case TOK_MINUSEQ:   return TOK_MINUS;
    case TOK_STAREQ:    return TOK_STAR;
    case TOK_SLASHEQ:   return TOK_SLASH;
    case TOK_PERCENTEQ: return TOK_PERCENT;
    case TOK_AMPEQ:     return TOK_AMP;
    case TOK_PIPEEQ:    return TOK_PIPE;
    case TOK_CARETEQ:   return TOK_CARET;
    case TOK_LSHIFTEQ:  return TOK_LSHIFT;
    case TOK_RSHIFTEQ:  return TOK_RSHIFT;
    default: return TOK_PLUS;
    }
}

static ExprVal synth_assign(void) {
    CF_CHECK_STACK();
    /* A unary expression can start either an assignment or a conditional.
     * Keep its lvalue only if an assignment operator follows it. */
    LVal lv;
    lv.kind = LV_NONE;
    ExprVal first = synth_unary(&lv);
    if (lv.kind == LV_NONE) return synth_cond_tail(first);

    /* Array-to-pointer conversion applies to reads. Storing the address
     * of the RHS into the first bytes of an array corrupts its contents. */
    if (lv.type.is_array && !lv.type.ptr_to_arr)
        cf_die((int)cur_line(), "cannot assign to an array");
    if (cf_const_qualified(lv.type))
        cf_die((int)cur_line(), "assignment of read-only location");

    uint16_t aop = peek_kind();
    cf_token_pos++;
    ExprVal rhs = synth_assign();
    if (atomic_object(lv.type) && aop != TOK_ASSIGN) {
        if (aop == TOK_PLUSEQ || aop == TOK_MINUSEQ)
            return atomic_update(lv, rhs, aop == TOK_MINUSEQ, true);
        if (aop == TOK_AMPEQ || aop == TOK_PIPEEQ || aop == TOK_CARETEQ)
            return atomic_bitwise_update(lv, rhs, aop);
        cf_die((int)cur_line(), "unsupported atomic compound assignment");
    }
    if (aop == TOK_ASSIGN && ty_is_struct(lv.type)) {
        if (!cf_type_is_complex(lv.type) &&
            (!ty_is_struct(rhs.type) || rhs.type.base != lv.type.base))
            cf_die((int)cur_line(), "incompatible types when assigning to struct/union");
        uint16_t address = lval_address(lv);
        uint8_t vaux = volatile_mem_aux(lv.type);
        /* A complex object may be assigned from any arithmetic value; the
         * conversion produces the address of the two-part result. */
        uint16_t source = cf_type_is_complex(lv.type)
                          ? convert_value(rhs.wire, rhs.type, lv.type) : rhs.wire;
        emit_object_copy(address, source, cf_type_size(lv.type), vaux, 0);
        ExprVal r = { vaux ? rhs.wire : address, lv.type };
        cf_unqualify_volatile(&r.type);
        return r;
    }
    uint16_t val_w;
    if (aop == TOK_ASSIGN) {
        val_w = convert_value(rhs.wire, rhs.type, lv.type);
    } else {
        ExprVal cur = lval_to_rval(lv);
        ExprVal res = synth_binary_op(compound_to_binop(aop), cur, rhs);
        val_w = convert_value(res.wire, res.type, lv.type);
    }
    if (lv.kind == LV_FLOP) write_flop((uint16_t)lv.slot, val_w);
    else emit_mem_store(lv, val_w);
    if (lv.kind == LV_BITFIELD) val_w = narrow_bitfield(lv, val_w);
    ExprVal r = { val_w, lv.type };
    return r;
}

static ExprVal synth_expr(void) {
    ExprVal v = synth_assign();
    while (peek_kind() == TOK_COMMA) {
        cf_token_pos++;
        v = synth_assign();
    }
    return v;
}

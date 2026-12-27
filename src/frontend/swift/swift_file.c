#include "swift_internal.h"
#if defined(__APPLE__)
#include <sys/stat.h>
#include <sys/file.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#endif

static const CType fd_type = {.base = TY_I32};
static const CType word_type = {.base = TY_I64};
static const CType pointer_type = {.base = TY_VOID, .ptr_depth = 1};

static uint16_t compare(int cc, uint16_t a, uint16_t b) {
    return sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, a, b, WIRE_NONE, 0);
}

static void require_valid(uint16_t valid, int line) {
    uint32_t ok = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, valid, WIRE_NONE, WIRE_NONE, ok);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
}

/* Swift String and Data carry one byte per word. POSIX expects contiguous
 * bytes. Only file names are NUL terminated, and must not contain NULs. */
static uint16_t pack_bytes(SwiftParser *p, SwVal value, int terminated, int path, int line) {
    uint16_t buf;
    if (terminated) {
        require_valid(compare(CC_LE, value.w[1], sw_const(p->string_limit)), line);
        buf = sw_stack_buffer(p, p->string_limit + 1);
    } else {
        /* Data and UTF-8 views already carry a length. Pack exactly the
         * required storage, rounded up to a nonempty arena allocation. */
        require_valid(compare(CC_LS, value.w[1], sw_const(SW_FIELD_ARENA_WORDS * 8)), line);
        uint16_t rounded = sw_node(OP_ADD, FLAG_PURE, 0, value.w[1], sw_const(7), WIRE_NONE, 0);
        uint16_t words = sw_node(OP_LSR, FLAG_PURE, 0, rounded, sw_const(3), WIRE_NONE, 0);
        buf = sw_field_arena_alloc_words(p, sw_node(OP_MUX, FLAG_PURE, 0, words, sw_const(1), words, 0), line);
    }
    unsigned index = sw_new_slot(p->core);
    sw_write_slot(index, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(index);
    sw_node(OP_BRZ, 0, 0, compare(CC_LT, i, value.w[1]), WIRE_NONE, WIRE_NONE, done);
    uint16_t addr = sw_array_elem_addr(p, value.w[0], i, line);
    uint16_t ch = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
    if (path) require_valid(ch, line);
    uint16_t dst = sw_node(OP_ADD, FLAG_PURE, 0, buf, i, WIRE_NONE, 0);
    sw_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), dst, WIRE_NONE, ch, 0);
    sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    if (terminated) {
        uint16_t end = sw_node(OP_ADD, FLAG_PURE, 0, buf, value.w[1], WIRE_NONE, 0);
        sw_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), end, WIRE_NONE, sw_const(0), 0);
    }
    return buf;
}

uint16_t sw_packed_bytes(SwiftParser *p, SwVal value, int path, int line) {
    return pack_bytes(p, value, path, path, line);
}

uint16_t sw_errno_address(SwiftParser *p, int line) {
    return sw_extern_call(p, "__error", pointer_type, NULL, 0, NULL, line);
}

static SwVal pointer_body(SwiftParser *p, uint16_t ptr, int type, int mutable, int line) {
    sw_expect_sym(p, "{");
    unsigned saved = p->var_count;
    int rebound = sw_type_intern(p, SW_T_C_POINTER, mutable, type);
    SwVal address = {.type = rebound, .n = 1, .w = {ptr}};
    char param[48] = "$0";
    if (p->lex.t.kind == SW_ID) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_ID && !strcmp(look.t.text, "in")) {
            cf_str_copy(param, sizeof(param), p->lex.t.text);
            p->lex = look;
            sw_next(&p->lex);
        }
    }
    sw_add_local(p, param, rebound, address, line);
    SwVal result = sw_transform_body(p, SW_TYPE_INVALID, type, 0, line);
    sw_expect_sym(p, "}");
    p->var_count = saved;
    result.lv_var = NULL;
    result.lv_mem = 0;
    return result;
}

SwVal sw_with_pointer(SwiftParser *p, int line) {
    sw_expect_word(p, "to");
    sw_expect_sym(p, ":");
    SwVal input = sw_expr(p, 1);
    if (input.type != SW_TYPE_INT && !sw_fixed_integer(p, input.type))
        sw_die(line, "withUnsafePointer expects an integer");
    sw_expect_sym(p, ")");
    uint16_t ptr = sw_stack_buffer(p, 8);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), ptr, WIRE_NONE, input.w[0], 0);
    return pointer_body(p, ptr, input.type, 0, line);
}

SwVal sw_pointer_member(SwiftParser *p, SwVal value, const char *name, int line) {
    SwType pointer = p->types[value.type];
    if (!strcmp(name, "withMemoryRebound")) {
        sw_expect_sym(p, "(");
        sw_expect_word(p, "to");
        sw_expect_sym(p, ":");
        int type = sw_parse_type(p);
        sw_expect_sym(p, ".");
        sw_expect_word(p, "self");
        sw_expect_sym(p, ",");
        sw_expect_word(p, "capacity");
        sw_expect_sym(p, ":");
        uint16_t count = sw_int_wire(p, sw_expr(p, 1), "capacity", line);
        require_valid(compare(CC_GE, count, sw_const(0)), line);
        sw_expect_sym(p, ")");
        return pointer_body(p, value.w[0], type, pointer.ref, line);
    }
    if (strcmp(name, "pointee")) sw_die(line, "unsupported pointer member '%s'", name);
#if defined(__APPLE__)
    if (p->ifaddrs_type && pointer.inner == p->ifaddrs_type) {
        /* Snapshot the fields while libc still owns the linked list. */
        static const unsigned offsets[] = {offsetof(struct ifaddrs, ifa_next), offsetof(struct ifaddrs, ifa_name),
            offsetof(struct ifaddrs, ifa_flags), offsetof(struct ifaddrs, ifa_addr), offsetof(struct ifaddrs, ifa_netmask)};
        SwVal record = {.type = pointer.inner};
        for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
            int mem = i == 2 ? MEM_U32 : MEM_I64;
            uint16_t field = sw_node(OP_MEM_LD, 0, MEM_AUX(mem, 0), value.w[0], WIRE_NONE, WIRE_NONE, offsets[i]);
            if (mem == MEM_I64) record.w[record.n++] = compare(CC_NE, field, sw_const(0));
            record.w[record.n++] = field;
        }
        return record;
    }
    if (p->sockaddr_type && (pointer.inner == p->sockaddr_type || pointer.inner == p->sockaddr_in_type ||
                            pointer.inner == p->in_addr_type)) {
        int family = pointer.inner == p->sockaddr_type;
        unsigned offset = family ? offsetof(struct sockaddr, sa_family) :
            pointer.inner == p->sockaddr_in_type ? offsetof(struct sockaddr_in, sin_addr.s_addr) : offsetof(struct in_addr, s_addr);
        uint16_t field = sw_node(OP_MEM_LD, 0, MEM_AUX((family ? MEM_U8 : MEM_U32), 0), value.w[0], WIRE_NONE, WIRE_NONE, offset);
        return (SwVal){.type = pointer.inner, .n = 1, .w = {field}};
    }
#endif
    int kind;
    switch (p->types[pointer.inner].kind) {
    case SW_T_INT: case SW_T_INT64: case SW_T_UINT64: kind = MEM_I64; break;
    case SW_T_INT32: kind = MEM_I32; break;
    case SW_T_UINT32: kind = MEM_U32; break;
    case SW_T_UINT8: kind = MEM_U8; break;
    default: sw_die(line, "unsupported native pointer element"); return sw_void_value();
    }
    uint16_t word = sw_node(OP_MEM_LD, 0, MEM_AUX(kind, 0), value.w[0], WIRE_NONE, WIRE_NONE, 0);
    return (SwVal){.type = pointer.inner, .n = 1, .w = {word}};
}

int sw_posix_primary(SwiftParser *p, const char *name, SwVal *out, int line) {
#if defined(__APPLE__)
    static const struct { const char *name; int value; } constants[] = {
        {"O_CREAT", O_CREAT}, {"O_RDWR", O_RDWR}, {"O_RDONLY", O_RDONLY}, {"O_WRONLY", O_WRONLY},
        {"O_CLOEXEC", O_CLOEXEC}, {"O_NOFOLLOW", O_NOFOLLOW}, {"O_EXCL", O_EXCL},
        {"LOCK_EX", LOCK_EX}, {"LOCK_SH", LOCK_SH}, {"LOCK_NB", LOCK_NB}, {"LOCK_UN", LOCK_UN},
        {"EINVAL", EINVAL}, {"ELOOP", ELOOP}, {"EINTR", EINTR}, {"EAGAIN", EAGAIN},
        {"EWOULDBLOCK", EWOULDBLOCK}, {"IFF_UP", IFF_UP}, {"IFF_LOOPBACK", IFF_LOOPBACK}, {"AF_INET", AF_INET}
    };
    if (!p->imports_foundation || !cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG)) return 0;
    int create = !strcmp(name, "open"), close_fd = !strcmp(name, "close"), lock = !strcmp(name, "flock");
    int error = !strcmp(name, "errno");
    if (p->ifaddrs_type && (!strcmp(name, "getifaddrs") || !strcmp(name, "freeifaddrs"))) {
        if (sw_find_var(p, name) || sw_func(p, name)) return 0;
        int get = !strcmp(name, "getifaddrs");
        int ptr = sw_type_intern(p, SW_T_C_POINTER, 1, p->ifaddrs_type);
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        if (get) {
            sw_expect_sym(p, "&");
            SwVar *cursor = sw_var(p, p->lex.t.text, line);
            if (!cursor->is_var || cursor->type != sw_type_intern(p, SW_T_OPTIONAL, 0, ptr))
                sw_die(line, "getifaddrs expects mutable optional ifaddrs pointer storage");
            sw_next(&p->lex);
            sw_expect_sym(p, ")");
            uint16_t buf = sw_stack_buffer(p, 8);
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), buf, WIRE_NONE, sw_const(0), 0);
            uint16_t status = sw_extern_call(p, "getifaddrs", fd_type, &buf, 1, &pointer_type, line);
            uint16_t head = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), buf, WIRE_NONE, WIRE_NONE, 0);
            sw_write_var(p, cursor, (SwVal){.type = cursor->type, .n = 2, .w = {compare(CC_NE, head, sw_const(0)), head}});
            *out = (SwVal){.type = sw_type_intern(p, SW_T_INT32, 0, 0), .n = 1, .w = {sw_actor_norm(status, 32, false)}};
        } else {
            SwVal head = sw_convert(p, sw_expr(p, 1), ptr, line);
            sw_expect_sym(p, ")");
            sw_extern_call(p, "freeifaddrs", (CType){.base = TY_VOID}, head.w, 1, &pointer_type, line);
            *out = sw_void_value();
        }
        return 1;
    }
    if (!create && !close_fd && !lock && !error && !strchr(name, '_') && name[0] != 'E') return 0;
    if (sw_find_var(p, name) || sw_func(p, name)) return 0;
    if (!create && !close_fd && !lock && !error) {
        for (unsigned i = 0; i < sizeof(constants)/sizeof(constants[0]); i++) {
            if (strcmp(name, constants[i].name)) continue;
            sw_next(&p->lex);
            *out = (SwVal){.type = sw_type_intern(p, SW_T_INT32, 0, 0), .n = 1, .w = {sw_const(constants[i].value)}};
            return 1;
        }
        return 0;
    }
    int type = sw_type_intern(p, SW_T_INT32, 0, 0);
    sw_next(&p->lex);
    if (error) {
        uint16_t addr = sw_errno_address(p, line);
        *out = (SwVal){.type = type, .n = 1, .w = {sw_node(OP_MEM_LD, 0, MEM_I32, addr, WIRE_NONE, WIRE_NONE, 0)}};
        return 1;
    }
    sw_expect_sym(p, "(");
    SwVal first = sw_expr(p, 1);
    uint16_t result;
    if (create) {
        if (first.type < 0 || p->types[first.type].kind != SW_T_FS_PATH)
            sw_die(line, "open requires a file system representation");
        sw_expect_sym(p, ",");
        SwVal flags = sw_convert(p, sw_expr(p, 1), type, line);
        sw_expect_sym(p, ",");
        sw_expect_word(p, "mode_t");
        sw_expect_sym(p, "(");
        uint16_t mode = sw_int_wire(p, sw_expr(p, 1), "mode_t", line);
        sw_expect_sym(p, ")");
        require_valid(compare(CC_LS, mode, sw_const(UINT16_MAX)), line);
        CType params[] = {pointer_type, fd_type};
        int id = sw_extern_id(p, "open", fd_type, 2, params);
        g_cf.externs[id].is_variadic = 1;
        uint16_t args[] = {sw_packed_bytes(p, first, 1, line), flags.w[0], mode};
        for (int i = 0; i < 3; i++) {
            uint16_t node = sw_node(OP_ARG, 0, i, args[i], WIRE_NONE, WIRE_NONE, i == 1 ? 4 : 8);
            g_cf.nodes[node].next = i == 2 ? 0 : UINT16_MAX;
        }
        result = sw_node(OP_EXTERN_CALL, 0, 3, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
        g_cf.nodes[result].next = 1;
        p->core->has_calls = true;
    } else {
        first = sw_convert(p, first, type, line);
        uint16_t args[] = {first.w[0], WIRE_NONE};
        CType params[] = {fd_type, fd_type};
        if (lock) {
            sw_expect_sym(p, ",");
            args[1] = sw_convert(p, sw_expr(p, 1), type, line).w[0];
        }
        result = sw_extern_call(p, name, fd_type, args, lock ? 2 : 1, params, line);
    }
    sw_expect_sym(p, ")");
    *out = (SwVal){.type = type, .n = 1, .w = {sw_actor_norm(result, 32, false)}};
    return 1;
#else
    (void)p; (void)name; (void)out; (void)line;
    return 0;
#endif
}

SwVal sw_lstat(SwiftParser *p, int line) {
#if defined(__APPLE__)
    sw_expect_sym(p, "(");
    SwVal path = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    sw_expect_sym(p, ",");
    sw_expect_sym(p, "&");
    if (p->lex.t.kind != SW_ID) sw_die(line, "expected a stat variable");
    SwVar *info = sw_var(p, p->lex.t.text, line);
    if (!info->is_var || info->type != p->stat_type) sw_die(line, "lstat requires mutable stat storage");
    sw_next(&p->lex);
    sw_expect_sym(p, ")");
    /* Keep libc's padded native layout private and copy only the fields
     * exposed by the Swift value. A failed call leaves the value intact. */
    uint16_t buf = sw_stack_buffer(p, sizeof(struct stat));
    uint16_t args[] = {sw_packed_bytes(p, path, 1, line), buf};
    CType types[] = {pointer_type, pointer_type};
    const char *symbol = g_cf.target_arch == ARCH_X64 ? "lstat$INODE64" : "lstat";
    uint16_t status = sw_extern_call(p, symbol, fd_type, args, 2, types, line);
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, status, WIRE_NONE, WIRE_NONE, done);
    static const unsigned offsets[] = {offsetof(struct stat, st_dev), offsetof(struct stat, st_ino),
        offsetof(struct stat, st_nlink), offsetof(struct stat, st_blocks), offsetof(struct stat, st_size)};
    static const int kinds[] = {MEM_I32, MEM_I64, MEM_U16, MEM_I64, MEM_I64};
    for (int j = 0; j < 5; j++) {
        uint16_t field = sw_node(OP_MEM_LD, 0, MEM_AUX(kinds[j], 0), buf, WIRE_NONE, WIRE_NONE, offsets[j]);
        sw_write_slot(info->slots[j], field);
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return (SwVal){.type = sw_type_intern(p, SW_T_INT32, 0, 0), .n = 1,
                   .w = {sw_actor_norm(status, 32, false)}};
#else
    (void)p;
    sw_die(line, "lstat requires a native Darwin build");
    return sw_void_value();
#endif
}

SwVal sw_parse_double(SwiftParser *p, SwVal text, int line) {
    if (g_cf.cli_flags & CLI_VERILOG) sw_die(line, "Double(String) requires native code");
    uint16_t bytes = pack_bytes(p, text, 1, 0, line);
    uint16_t end = sw_stack_buffer(p, 8);
    CType params[] = {{.base = TY_I8, .ptr_depth = 1}, {.base = TY_I8, .ptr_depth = 2}};
    uint16_t args[] = {bytes, end};
    uint16_t fp = sw_extern_call(p, "strtod", (CType){.base = TY_F64}, args, 2, params, line);
    uint16_t stop = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), end, WIRE_NONE, WIRE_NONE, 0);
    uint16_t limit = sw_node(OP_ADD, FLAG_PURE, 0, bytes, text.w[1], WIRE_NONE, 0);
    /* strtod skips leading whitespace. Swift requires the full input,
     * including any embedded NUL, to be part of the numeric literal. */
    uint16_t first = sw_node(OP_MEM_LD, 0, MEM_AUX(MEM_U8, 0), bytes, WIRE_NONE, WIRE_NONE, 0);
    uint16_t valid = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, compare(CC_GT, first, sw_const(32)),
                             compare(CC_EQ, stop, limit), WIRE_NONE, 0);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_DOUBLE), .n = 2,
                   .w = {valid, sw_double_bits(p, fp, 0)}};
}

static SwVal file_result(SwiftParser *p, int type, uint16_t success, uint16_t value, int line) {
    int result = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type);
    SwVal out = {.type = result, .n = 2, .w = {success, value}};
    return sw_effect_result(p, out, p->try_mode, line);
}

SwVal sw_file_handle(SwiftParser *p, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "FileHandle requires native macOS");
    int type = sw_type_intern(p, SW_T_FILE_HANDLE, 0, 0);
    if (sw_accept_sym(p, ".")) {
        const char *names[] = {"standardInput", "standardOutput", "standardError"};
        int fd = 0;
        while (fd < 3 && strcmp(p->lex.t.text, names[fd])) fd++;
        if (p->lex.t.kind != SW_ID || fd == 3) sw_die(line, "expected a standard file handle");
        sw_next(&p->lex);
        if (!p->standard_handles_ready) {
            p->standard_handles = sw_global_alloc(p, "__swift_stdio", 24, 8, word_type);
            memset(g_cf.data_arena + p->standard_handles, 0, 24);
            p->standard_handles_ready = 1;
        }
        uint16_t slot = sw_node(OP_ADD, FLAG_PURE, 0, sw_glob_addr(p->standard_handles),
                                sw_const(8 * fd), WIRE_NONE, 0);
        /* Native objects use zero-filled storage. Preserve -1 after close. */
        if (fd) {
            uint16_t old = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), slot, WIRE_NONE, WIRE_NONE, 0);
            uint16_t value = sw_node(OP_MUX, FLAG_PURE, 0, old, sw_const(fd),
                                     compare(CC_NE, old, sw_const(0)), 0);
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), slot, WIRE_NONE, value, 0);
        }
        return (SwVal){.type = type, .n = 1, .w = {slot}};
    }
    sw_expect_sym(p, "(");
    int reading = !strcmp(p->lex.t.text, "forReadingFrom");
    if (p->lex.t.kind != SW_ID || (!reading && strcmp(p->lex.t.text, "forWritingTo")))
        sw_die(line, "expected FileHandle(forReadingFrom:) or FileHandle(forWritingTo:)");
    sw_next(&p->lex);
    sw_expect_sym(p, ":");
    SwVal url = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    if (url.type < 0 || p->types[url.type].kind != SW_T_URL) sw_die(line, "expected a file URL");
    uint16_t slot = sw_alloc_words(p, 1, "FileHandle", line);
    unsigned descriptor = sw_new_slot(p->core);
    sw_write_slot(descriptor, sw_const(-1));
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, compare(CC_LO, url.w[2], sw_const(2)), WIRE_NONE, WIRE_NONE, done);
    /* Darwin O_RDONLY or O_WRONLY with O_CLOEXEC. Open an existing file without truncation. */
    uint16_t args[] = {sw_packed_bytes(p, url, 1, line), sw_const(reading ? 0x1000000 : 0x1000001)};
    CType params[] = {pointer_type, fd_type};
    sw_write_slot(descriptor, sw_extern_call(p, "open", fd_type, args, 2, params, line));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    uint16_t fd = sw_read_slot(descriptor);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), slot, WIRE_NONE, fd, 0);
    return file_result(p, type, compare(CC_LO, fd, sw_const(0x80000000LL)), slot, line);
}

/* A short write advances the buffer. Zero progress and errors terminate
 * the loop, leaving the success flag clear. */
static uint16_t write_data(SwiftParser *p, uint16_t fd, SwVal data, int line) {
    uint16_t buf = sw_packed_bytes(p, data, 0, line);
    unsigned offset = sw_new_slot(p->core);
    sw_write_slot(offset, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(offset);
    uint16_t left = sw_node(OP_SUB, FLAG_PURE, 0, data.w[1], i, WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, left, WIRE_NONE, WIRE_NONE, done);
    uint16_t src = sw_node(OP_ADD, FLAG_PURE, 0, buf, i, WIRE_NONE, 0);
    uint16_t args[] = {fd, src, left};
    CType params[] = {fd_type, pointer_type, word_type};
    uint16_t n = sw_extern_call(p, "write", word_type, args, 3, params, line);
    sw_node(OP_BRZ, 0, 0, compare(CC_GT, n, sw_const(0)), WIRE_NONE, WIRE_NONE, done);
    sw_write_slot(offset, sw_node(OP_ADD, FLAG_PURE, 0, i, n, WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return compare(CC_EQ, sw_read_slot(offset), data.w[1]);
}

/* Keep EOF (success with nil) distinct from a failed read. Only the
 * actual payload needs long-lived storage, even for a large request. */
static SwVal read_data(SwiftParser *p, SwVal handle, int line) {
    sw_expect_sym(p, "(");
    sw_expect_word(p, "upToCount");
    sw_expect_sym(p, ":");
    uint16_t limit = sw_int_wire(p, sw_expr(p, 1), "read size", line);
    sw_expect_sym(p, ")");
    require_valid(compare(CC_GE, limit, sw_const(0)), line);
    uint16_t fd = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), handle.w[0], WIRE_NONE, WIRE_NONE, 0);
    uint16_t buf = sw_extern_call(p, "malloc", pointer_type, &limit, 1, &word_type, line);
    uint16_t args[] = {fd, buf, limit};
    CType params[] = {fd_type, pointer_type, word_type};
    uint16_t n = sw_extern_call(p, "read", word_type, args, 3, params, line);
    uint16_t present = compare(CC_GT, n, sw_const(0));
    uint16_t count = sw_node(OP_MUX, FLAG_PURE, 0, n, sw_const(0), present, 0);
    uint16_t base = sw_field_arena_alloc_words(p, count, line);
    sw_unpack_bytes(p, base, buf, count, line);
    sw_extern_call(p, "free", (CType){.base = TY_VOID}, &buf, 1, &pointer_type, line);
    int data = sw_type_intern(p, SW_T_DATA, 0, 0);
    int optional = sw_type_intern(p, SW_T_OPTIONAL, 0, data);
    int result = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, optional);
    SwVal value = {.type = result, .n = 4, .w = {compare(CC_GE, n, sw_const(0)), present, base, count}};
    return sw_effect_result(p, value, p->try_mode, line);
}

SwVal sw_handle_member(SwiftParser *p, SwVal handle, const char *name, int line) {
    if (!strcmp(name, "read")) return read_data(p, handle, line);
    int write = !strcmp(name, "write");
    int seek = !strcmp(name, "seekToEnd");
    if (!write && !seek && strcmp(name, "close")) sw_die(line, "unsupported FileHandle member '%s'", name);
    sw_expect_sym(p, "(");
    int throwing = 1;
    SwVal data = {0};
    if (write) {
        throwing = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "contentsOf");
        if (throwing) {
            sw_next(&p->lex);
            sw_expect_sym(p, ":");
        }
        data = sw_expr(p, 1);
        if (data.type < 0 || p->types[data.type].kind != SW_T_DATA) sw_die(line, "write requires Data");
    }
    sw_expect_sym(p, ")");
    uint16_t fd = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), handle.w[0], WIRE_NONE, WIRE_NONE, 0);
    if (seek) {
        uint16_t args[] = {fd, sw_const(0), sw_const(2)};
        CType params[] = {fd_type, word_type, fd_type};
        uint16_t pos = sw_extern_call(p, "lseek", word_type, args, 3, params, line);
        int type = sw_type_intern(p, SW_T_UINT64, 0, 0);
        return file_result(p, type, compare(CC_GE, pos, sw_const(0)), pos, line);
    }
    uint16_t ok;
    if (write) {
        ok = write_data(p, fd, data, line);
        if (!throwing) {
            require_valid(ok, line);
            return sw_void_value();
        }
    } else {
        /* All aliases share this slot, even if the OS later reuses the fd. */
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), handle.w[0], WIRE_NONE, sw_const(-1), 0);
        uint16_t rc = sw_extern_call(p, "close", fd_type, &fd, 1, &fd_type, line);
        ok = compare(CC_EQ, rc, sw_const(0));
    }
    return file_result(p, sw_type_intern(p, SW_T_UNIT, 0, 0), ok, sw_const(0), line);
}

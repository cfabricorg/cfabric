#include "cfabric_ir.h"
#include "policy.h"

#include <stdlib.h>
#include <string.h>

#include "native_batches.inc"

/* Match direct extern calls after the frontend has resolved local definitions.
 * Numbers come from Linux x86 syscall_64.tbl, asm-generic/unistd.h and s390
 * syscall.tbl, and XNU bsd/kern/syscalls.master. Only include LP64 calls with
 * libc argument layout and nonnegative results. -1 means keep the call. */
int cf_syscall_number(const Node *call) {
    if (!g_cf.inline_syscalls || call->op != OP_EXTERN_CALL) return -1;
    bool darwin = cf_target_darwin();
    if (!darwin && g_cf.target_os != CF_OS_LINUX) return -1;
    if (darwin && g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) return -1;
    /* The static s390x Linux image uses the bare-metal output path. */
    bool s390x = g_cf.target_arch == ARCH_S390X;
    if (!s390x && (g_cf.cli_flags & CLI_BARE_METAL)) return -1;
    bool x64 = g_cf.target_arch == ARCH_X64;
    if (!s390x && !x64 && g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_RV64)
        return -1;
    const ExternFn *fn = &g_cf.externs[call->imm];
    if (fn->weak || fn->weak_undefined || fn->asm_label || fn->no_inline ||
        fn->visibility > VIS_DEFAULT || fn->is_var || fn->is_variadic ||
        fn->ret_type.ptr_depth || fn->ret_type.is_array || fn->num_params != call->aux)
        return -1;

    enum { BUFFER = 255 };
    static const struct {
        const char *name;
        uint16_t x64, generic, s390x, darwin;
        uint8_t result, argc, args[4];
    } calls[] = {
        {"read",        0,  63,   3,   3, TY_I64, 3, {TY_I32, BUFFER, TY_U64}},
        {"write",       1,  64,   4,   4, TY_I64, 3, {TY_I32, BUFFER, TY_U64}},
        {"pread",      17,  67, 180, 153, TY_I64, 4, {TY_I32, BUFFER, TY_U64, TY_I64}},
        {"pwrite",     18,  68, 181, 154, TY_I64, 4, {TY_I32, BUFFER, TY_U64, TY_I64}},
        {"close",       3,  57,   6,   6, TY_I32, 1, {TY_I32}},
        {"dup",        32,  23,  41,  41, TY_I32, 1, {TY_I32}},
        {"fsync",      74,  82, 118,  95, TY_I32, 1, {TY_I32}},
        {"ftruncate",  77,  46,  93, 201, TY_I32, 2, {TY_I32, TY_I64}},
        {"lseek",       8,  62,  19, 199, TY_I64, 3, {TY_I32, TY_I64, TY_I32}},
        {"getpid",     39, 172,  20,  20, TY_I32, 0, {0}},
        {"getppid",   110, 173,  64,  39, TY_I32, 0, {0}},
        {"getuid",    102, 174, 199,  24, TY_U32, 0, {0}},
        {"geteuid",   107, 175, 201,  25, TY_U32, 0, {0}},
        {"getgid",    104, 176, 200,  47, TY_U32, 0, {0}},
        {"getegid",   108, 177, 202,  43, TY_U32, 0, {0}},
        /* Linux uses exit_group, Darwin uses SYS_exit. exit() needs libc cleanup. */
        {"_exit",     231,  94, 248,   1, TY_VOID, 1, {TY_I32}},
        {"_Exit",     231,  94, 248,   1, TY_VOID, 1, {TY_I32}},
    };
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        if (calls[i].argc != fn->num_params || calls[i].result != fn->ret_type.base ||
            strcmp(fn->name, calls[i].name)) continue;
        for (unsigned j = 0; j < fn->num_params; j++) {
            CType t = g_cf.param_types[fn->param_offset + j];
            if (t.is_array || t.fn_sig) return -1;
            if (calls[i].args[j] == BUFFER) {
                if (t.ptr_depth != 1 || (t.base != TY_VOID && t.base != TY_I8 && t.base != TY_U8))
                    return -1;
            } else if (t.ptr_depth || t.base != calls[i].args[j]) return -1;
        }
        if (darwin) return calls[i].darwin;
        if (s390x) return calls[i].s390x;
        return x64 ? calls[i].x64 : calls[i].generic;
    }
    return -1;
}

typedef struct JitUnitData {
    struct JitUnitData *previous;
    uint32_t data_size;
} JitUnitData;

/* The API keeps all compiled entry points live, including their static data. */
static JitUnitData *s_jit_units;
JitUnitData *cf_select_jit_units(JitUnitData *units) {
    JitUnitData *previous = s_jit_units;
    s_jit_units = units;
    return previous;
}

enum { JIT_UNIT_HEADER = 16 };

uint8_t *cf_jit_data_ptr(void) {
    return g_cf.jit_unit_data ? g_cf.jit_unit_data : g_cf.data_arena + g_cf.data_base;
}

const char *cf_jit_strings_ptr(void) {
    if (g_cf.jit_unit_data || cf_link_active())
        return (const char *)cf_jit_data_ptr() + ((g_cf.data_used + 15u) & ~15u);
    return g_cf.str_pool;
}

static void prepare_jit_unit_data(void) {
    /* A library JIT function can outlive its ExternFn. Keep the descriptor
     * and name in the same persistent pool as this unit's string literals. */
    if (cf_jit_preinit_scalars() && !cf_target_windows()) {
        for (uint32_t i = 0; i < g_cf.extern_count; i++) {
            ExternFn *ef = &g_cf.externs[i];
            if (!ef->thread_local) continue;
            CfJitTlsRef ref = {0};
            ef->jit_tls_ref = cf_store_literal(&ref, sizeof(ref)) + 1;
            cf_store_literal(ef->name, strlen(ef->name) + 1);
        }
    }
    if (!g_cf.lib_mode || cf_link_active() || (!g_cf.data_used && !g_cf.str_used)) return;
    size_t globals = (g_cf.data_used + 15u) & ~15u;
    JitUnitData *unit = calloc(1, JIT_UNIT_HEADER + globals + g_cf.str_used);
    if (!unit) cf_die(0, "cannot allocate JIT unit data");
    unit->data_size = g_cf.data_used;
    unit->previous = s_jit_units;
    s_jit_units = unit;
    g_cf.jit_unit_data = (uint8_t *)unit + JIT_UNIT_HEADER;
    if (g_cf.str_used) memcpy(g_cf.jit_unit_data + globals, g_cf.str_pool, g_cf.str_used);
}

const char *cf_jit_tls_ref(ExternFn *symbol) {
    const char *ref = cf_jit_strings_ptr() + (symbol->jit_tls_ref - 1);
    if (!symbol->resolved_addr) {
        /* Link mode must wait for later definitions before trying the host.
         * Record one descriptor relocation per used symbol. */
        if (cf_link_active()) {
            uint32_t off = (uint32_t)(ref - (const char *)g_cf.data_arena);
            cf_link_record_reloc(CF_LINK_TLS_RELOC | off, symbol->name);
        } else if (!cf_resolve_extern(symbol->name)) {
            cf_die(0, "unresolved external symbol '%s' (not available for this target)", symbol->name);
        }
        symbol->resolved_addr = (void *)ref;
    }
    return ref;
}

void *cf_jit_tls_extern_addr(const char *ref) {
    CfJitTlsRef desc;
    memcpy(&desc, ref, sizeof(desc));   /* literal pool may be unaligned */
    if (desc.image) return cf_jit_tls_addr(desc.image, 0, desc.size);
    return cf_resolve_extern(ref + sizeof(desc));
}

static void apply_scalar_global_inits(void) {
    if (!cf_jit_preinit_scalars() || g_cf.global_init_count == 0) return;
    uint8_t *base = cf_jit_data_ptr();
    if (!base) return;
    for (uint32_t i = 0; i < g_cf.global_init_count; i++) {
        const GlobalInit *init = &g_cf.global_inits[i];
        if (init->sym_kind != INIT_VALUE) continue;
        if (!cf_function_gc_init_live(init->data_off)) continue;
        uint8_t *dst = base + init->data_off;
        switch (init->mem_kind) {
        case MEM_I8: case MEM_U8:
            { uint8_t v = (uint8_t)init->val; memcpy(dst, &v, 1); break; }
        case MEM_I16: case MEM_U16:
            { uint16_t v = (uint16_t)init->val; memcpy(dst, &v, 2); break; }
        case MEM_I32: case MEM_U32: case MEM_F32:
            { uint32_t v = (uint32_t)init->val; memcpy(dst, &v, 4); break; }
        default:
            { uint64_t v = (uint64_t)init->val; memcpy(dst, &v, 8); break; }
        }
    }
}

void cf_discard_jit_unit_data(void) {
    if (!g_cf.jit_unit_data) return;
    JitUnitData *unit = s_jit_units;
    s_jit_units = unit->previous;
    cf_jit_tls_invalidate();
    g_cf.jit_unit_data = NULL;
    free(unit);
}

void cf_release_jit_units(void) {
    while (s_jit_units) {
        g_cf.data_used = s_jit_units->data_size;
        g_cf.jit_unit_data = (uint8_t *)s_jit_units + JIT_UNIT_HEADER;
        cf_discard_jit_unit_data();
    }
}

/* Link synthesis uses object mode for batching and symbol retention. Both
 * emission paths need JIT relocations when writing to the linker's slab. */
static uint32_t native_emission_flags(void) {
    uint32_t saved = g_cf.cli_flags;
    if (cf_link_active()) g_cf.cli_flags &= ~CLI_HOSTED_OBJ;
    return saved;
}

int cf_codegen_object_batches(int64_t start, int64_t parsed, int64_t lowered,
                              bool (*load)(void *), void *context) {
    bool trace = cf_safe_getenv("CF_LINK_TRACE") != NULL;
    bool time_phases = trace || (g_cf.cli_flags & CLI_DUMP_STATS);
    int64_t opt_ns = 0, pnr_ns = 0, emit_ns = 0;
    bool arm = g_cf.target_arch == ARCH_ARM64;
    g_cf.object_ir_batched = true;
    uint32_t saved_flags = native_emission_flags();
    prepare_jit_unit_data();
    /* Scalar global initializers are pre-applied to the data arena here
     * (cf_codegen does the same); without this a JIT-linked program runs
     * with zero-initialized scalar globals. */
    if (cf_link_active()) apply_scalar_global_inits();
    cf_fabric_write_enable();
    if (arm) cf_arm64_emit_start();
    else cf_x64_emit_start();
    while (load(context)) {
        int64_t before = time_phases ? cf_now_ns() : 0;
        cf_opt_netlist();
        int64_t after_opt = time_phases ? cf_now_ns() : 0;
        cf_pnr_allocate(g_cf.target_arch);
        int64_t after_pnr = time_phases ? cf_now_ns() : 0;
        if (g_cf.cli_flags & CLI_DUMP_NETLIST) cf_netlist_dump(stderr, NULL);
        if (arm) cf_arm64_emit_batch();
        else cf_x64_emit_batch();
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            IPCore *core = &g_cf.cores[c];
            if (core->state != CF_CORE_PRUNED && core->is_defined) core->state = CF_CORE_EMITTED;
        }
        if (time_phases) {
            opt_ns += after_opt - before;
            pnr_ns += after_pnr - after_opt;
            emit_ns += cf_now_ns() - after_pnr;
        }
    }
    if (arm) cf_arm64_emit_finish();
    else cf_x64_emit_finish();
    g_cf.cli_flags = saved_flags;
    cf_unit_transition(CF_UNIT_EMITTED);
    /* In a link the slab must stay writable for cf_link_finalize's reloc
     * patching (mirrors cf_codegen); exec_enable here would fault it. */
    if (!cf_link_active()) cf_fabric_exec_enable();
    if (!cf_link_active() && !(g_cf.cli_flags & (CLI_HOSTED_OBJ | CLI_BARE_METAL)) &&
        g_cf.target_arch == HOST_ARCH)
        cf_fabric_flush_icache(g_cf.jit_buf, g_cf.jit_len);
    g_cf.compile_ns = cf_now_ns() - start;
    g_cf.parse_ns = parsed - start;
    g_cf.ir_gen_ns = lowered - parsed;
    g_cf.opt_ns = opt_ns;
    g_cf.codegen_ns = pnr_ns + emit_ns;
    if (trace) {
        fprintf(stderr, "[phase] lex %.2f synth %.2f opt %.2f pnr %.2f emit %.2f ms\n",
                (double)(parsed - start) / 1e6, (double)(lowered - parsed) / 1e6,
                (double)opt_ns / 1e6, (double)pnr_ns / 1e6, (double)emit_ns / 1e6);
    }
    return 0;
}

int cf_codegen(int64_t start, int64_t parsed, int64_t lowered) {
    cf_function_gc_prepare(false);
    if (cf_function_gc_discovering()) return 0;
    bool trace_phase = cf_safe_getenv("CF_LINK_TRACE") != NULL;
    bool trace_step = cf_safe_getenv("CF_JIT_TRACE") != NULL;

    /* Keep the frontend's scalar operations and function boundaries intact.
     * BPF and LLVM both consume the scalar netlist directly. */
    if (g_cf.target_arch == ARCH_LLVM || g_cf.target_arch == ARCH_BPF ||
        g_cf.target_arch == ARCH_SBPF) {
        const char *backend = g_cf.target_arch == ARCH_LLVM ? "llvm" : "bpf";
        if (!cf_ir_validate(backend)) cf_die(0, "%s: invalid netlist", backend);
        if (g_cf.no_free) cf_elide_free_calls();
        g_cf.parse_ns = parsed - start;
        g_cf.ir_gen_ns = lowered - parsed;
        g_cf.opt_ns = g_cf.codegen_ns = 0;
        g_cf.compile_ns = cf_now_ns() - start;
        g_cf.jit_len = 0;
        return 0;
    }

    if (trace_step) fprintf(stderr, "[step] opt\n");
    cf_opt_netlist();
    int64_t t_opt = cf_now_ns();

    g_cf.parse_ns = parsed - start;
    g_cf.ir_gen_ns = lowered - parsed;
    g_cf.opt_ns = t_opt - lowered;

    /* GPU targets produce kernel source text, not machine code in the JIT slab. */
    if (g_cf.target_arch == ARCH_CUDA || g_cf.target_arch == ARCH_HIP ||
        g_cf.target_arch == ARCH_METAL) {
        cf_gpu_emit_source();
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            IPCore *core = &g_cf.cores[c];
            if (core->state != CF_CORE_PRUNED && core->is_defined) core->state = CF_CORE_EMITTED;
        }
        cf_unit_transition(CF_UNIT_EMITTED);
        g_cf.jit_len = 0;
        int64_t tg = cf_now_ns();
        g_cf.compile_ns = tg - start;
        g_cf.codegen_ns = tg - t_opt;
        return 0;
    }

    if (g_cf.target_arch == ARCH_WASM) {
        cf_fabric_write_enable();
        cf_bitstream_emit_wasm();
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            IPCore *core = &g_cf.cores[c];
            if (core->state != CF_CORE_PRUNED && core->is_defined) core->state = CF_CORE_EMITTED;
        }
        cf_unit_transition(CF_UNIT_EMITTED);
        cf_fabric_exec_enable();
        int64_t tw = cf_now_ns();
        g_cf.compile_ns = tw - start;
        g_cf.codegen_ns = tw - t_opt;
        return 0;
    }

    /* The JVM backend does its own lowering and emission in main.c's output
     * phase; no JIT slab or register allocation is involved. */
    if (g_cf.target_arch == ARCH_JVM) {
        g_cf.compile_ns = cf_now_ns() - start;
        g_cf.codegen_ns = g_cf.compile_ns - (t_opt - start);
        return 0;
    }

    if (trace_step) fprintf(stderr, "[step] pnr\n");
    cf_pnr_allocate(g_cf.target_arch);
    int64_t t_pnr = cf_now_ns();

    if (!(g_cf.cli_flags & CLI_VERILOG) && !g_cf.lean_output) {
        uint32_t saved_flags = native_emission_flags();
        prepare_jit_unit_data();
        apply_scalar_global_inits();
        if (trace_step) fprintf(stderr, "[step] emit\n");
        cf_fabric_write_enable();
        if (cf_emit_console_program()) {
            g_cf.cores[g_cf.main_core_id].jit_offset = 0;
        } else if (g_cf.console_only) {
            cf_die(0, "TypeScript on this target requires constant console output and a constant exit status");
        } else if (g_cf.target_arch == ARCH_ARM64) {
            cf_bitstream_emit_arm64();
        } else if (g_cf.target_arch == ARCH_RV64) {
            cf_bitstream_emit_rv64();
        } else if (g_cf.target_arch == ARCH_RV32) {
            cf_bitstream_emit_rv32();
        } else if (g_cf.target_arch == ARCH_PPC32) {
            cf_bitstream_emit_ppc32();
        } else if (g_cf.target_arch == ARCH_MIPS32) {
            cf_bitstream_emit_mips32();
        } else if (g_cf.target_arch == ARCH_OR1K) {
            cf_bitstream_emit_or1k();
        } else if (g_cf.target_arch == ARCH_LOONGARCH64) {
            cf_bitstream_emit_loongarch64();
        } else if (g_cf.target_arch == ARCH_S390X) {
            cf_bitstream_emit_s390x();
        } else if (g_cf.target_arch == ARCH_XTENSA) {
            cf_bitstream_emit_xtensa();
        } else if (g_cf.target_arch == ARCH_Z80) {
            cf_bitstream_emit_z80();
        } else if (g_cf.target_arch == ARCH_6502) {
            cf_bitstream_emit_6502();
        } else if (g_cf.target_arch == ARCH_65816) {
            cf_bitstream_emit_65816();
        } else if (g_cf.target_arch == ARCH_M68K) {
            cf_bitstream_emit_68k();
        } else if (g_cf.target_arch == ARCH_SH2) {
            cf_bitstream_emit_sh2();
        } else if (g_cf.target_arch == ARCH_I8086) {
            cf_bitstream_emit_8086();
        } else if (g_cf.target_arch == ARCH_PDP11) {
            cf_bitstream_emit_pdp11();
        } else if (g_cf.target_arch == ARCH_AVR) {
            cf_bitstream_emit_avr();
        } else if (g_cf.target_arch == ARCH_6809) {
            cf_bitstream_emit_6809();
        } else if (g_cf.target_arch == ARCH_ARM32) {
            if (g_cf.cli_flags & CLI_DENSITY) cf_bitstream_emit_arm32_thumb();
            else cf_bitstream_emit_arm32();
        } else if (g_cf.target_arch == ARCH_X86) {
            cf_bitstream_emit_x86();
        } else {
            cf_bitstream_emit_x64();
        }
        g_cf.cli_flags = saved_flags;
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            IPCore *core = &g_cf.cores[c];
            if (core->state != CF_CORE_PRUNED && core->is_defined) core->state = CF_CORE_EMITTED;
        }
        cf_unit_transition(CF_UNIT_EMITTED);
        if (!cf_link_active()) {
            cf_fabric_exec_enable();
            if (!(g_cf.cli_flags & CLI_BARE_METAL) && g_cf.target_arch == HOST_ARCH) {
                cf_fabric_flush_icache(g_cf.jit_buf, g_cf.jit_len);
            }
        }
    }

    int64_t t1 = cf_now_ns();
    g_cf.compile_ns = t1 - start;
    g_cf.codegen_ns = t1 - t_opt;
    if (trace_phase) {
        fprintf(stderr, "[phase] lex %.2f synth %.2f opt %.2f pnr %.2f emit %.2f ms\n",
                (double)(parsed - start) / 1e6, (double)(lowered - parsed) / 1e6,
                (double)(t_opt - lowered) / 1e6, (double)(t_pnr - t_opt) / 1e6,
                (double)(t1 - t_pnr) / 1e6);
    }
    return 0;
}

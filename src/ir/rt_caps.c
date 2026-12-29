#include "rt_caps.h"

#include <stdio.h>
#include <string.h>

/* ============================================================================
 * The catalog
 *
 * Adding a capability is three things: an id in rt_caps.h, an entry here, and
 * an emitter below. Nothing else in the compiler needs to know it exists: the C
 * frontend discovers the name in the token stream, registers the symbol from
 * the signature recorded here, and every backend consumes the nodes.
 * ============================================================================ */

typedef struct {
    const char *name;
    uint16_t    ret_base;
    uint8_t     ret_ptr;
    uint16_t    param_base[CF_RT_MAX_PARAMS];
    uint8_t     param_ptr[CF_RT_MAX_PARAMS];
    uint8_t     nparams;
    /* One-line description for --rt-list. */
    const char *summary;
    bool        verilog_ok;   /* false = the capability has no RTL form */
    CfRtKind    kind;
    /* CF_RT_KIND_CORE only: the C source the compiler compiles into the image.
     * CORE capabilities have no netlist body, so this is their whole definition. */
    const char *source;
    /* CF_RT_KIND_CORE only: the C symbol the source defines, when it is not the
     * capability's own name (the TypeScript runtime already owns `__cf_ts_*`). */
    const char *symbol;
    uint8_t     group;        /* CF_RT_GROUP_C or CF_RT_GROUP_TS */
    bool        keep_call;    /* emit as a shared helper core, never inline */
} CfRtCapEntry;

#ifndef CF_EMBED
/* The TypeScript prelude is generated from the runtime's own headers by
 * tools/gen_ts_core_prelude.py and committed, so the layouts a CORE unit sees
 * cannot drift from the ones the linked runtime uses. `make test-rt` fails when
 * the committed file is stale. */
static const char s_ts_core_prelude[] =
#include "ts_core_prelude.inc"
;

/* Shared tracing GC core, generated from src/runtime/gc/gc_core.c. */
static const char s_gc_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef _Bool bool;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
    "void *malloc(size_t);\n"
    "void free(void *);\n"
    "void *calloc(size_t, size_t);\n"
    "void *realloc(void *, size_t);\n"
    "void abort(void);\n";

static const char s_gc_core_unit[] =
#include "gc_core_unit.inc"
;

static const char s_fiber_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef _Bool bool;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
#if defined(__APPLE__)
    "#define CF_RT_FIBER_DARWIN 1\n"
#else
    "#define CF_RT_FIBER_POSIX 1\n"
#endif
    "void *malloc(size_t);\n"
    "void *calloc(size_t, size_t);\n"
    "void free(void *);\n"
    "void abort(void);\n"
    "int getcontext(void *);\n"
    "void makecontext(void *ctx, void (*fn)(void), int argc);\n"
    "int setcontext(const void *);\n"
    "int _setjmp(void *);\n"
    "void _longjmp(void *, int);\n"
    "void *mmap(void *, unsigned long, int, int, int, long);\n"
    "int mprotect(void *, unsigned long, int);\n";

static const char s_fiber_core_unit[] =
#include "fiber_core_unit.inc"
;

static const char s_map_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef _Bool bool;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
    "void *malloc(size_t);\n"
    "void *calloc(size_t, size_t);\n"
    "void *realloc(void *, size_t);\n"
    "void free(void *);\n"
    "void *memcpy(void *, const void *, size_t);\n"
    "void abort(void);\n";

static const char s_map_core_unit[] =
#include "map_core_unit.inc"
;

static const char s_utf8_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef _Bool bool;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
    "void abort(void);\n";

static const char s_utf8_core_unit[] =
#include "utf8_core_unit.inc"
;

static const char s_buf_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef _Bool bool;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
    "void *calloc(size_t n, size_t size);\n"
    "void *realloc(void *ptr, size_t size);\n"
    "void free(void *ptr);\n"
    "void abort(void);\n";

static const char s_buf_core_unit[] =
#include "buf_core_unit.inc"
;

static const char s_ic_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef _Bool bool;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
    "void abort(void);\n";

static const char s_ic_core_unit[] =
#include "ic_core_unit.inc"
;

static const char s_exc_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef _Bool bool;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
    "void *calloc(size_t, size_t);\n"
    "void *realloc(void *, size_t);\n"
    "void free(void *);\n"
    "void abort(void);\n";

static const char s_exc_core_unit[] =
#include "exc_core_unit.inc"
;

static const char s_vec_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef _Bool bool;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
    "void *calloc(size_t, size_t);\n"
    "void *realloc(void *, size_t);\n"
    "void free(void *);\n"
    "void *memcpy(void *, const void *, size_t);\n"
    "void abort(void);\n";

static const char s_vec_core_unit[] =
#include "vec_core_unit.inc"
;

static const char s_intern_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef _Bool bool;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
    "void *malloc(size_t);\n"
    "void *calloc(size_t, size_t);\n"
    "void *realloc(void *, size_t);\n"
    "void free(void *);\n"
    "void abort(void);\n";

static const char s_intern_core_unit[] =
#include "intern_core_unit.inc"
;

static const char s_obj_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef _Bool bool;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
    "void *malloc(size_t);\n"
    "void *calloc(size_t, size_t);\n"
    "void *realloc(void *, size_t);\n"
    "void free(void *);\n"
    "void abort(void);\n";

static const char s_obj_core_unit[] =
#include "obj_core_unit.inc"
;

static const char s_async_core_prelude[] =
    "typedef unsigned long size_t;\n"
    "typedef long long int64_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef int int32_t;\n"
    "typedef unsigned long uintptr_t;\n"
    "void *malloc(size_t sz);\n"
    "void *calloc(size_t n, size_t sz);\n"
    "void *realloc(void *p, size_t sz);\n"
    "void abort(void);\n"
    "void *cfrt_fiber_create(void *entry, void *arg, uint64_t stack_size);\n"
    "void *cfrt_fiber_resume(void *handle, void *arg);\n"
    "void *cfrt_fiber_yield(void *value);\n"
    "uint32_t cfrt_fiber_done(void *handle);\n";

static const char s_async_core_unit[] =
#include "async_core_unit.inc"
;

#if CF_RT_HTTP
static const char s_http_core_prelude[] =
    "typedef unsigned long size_t;\n"
    "typedef long long int64_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef int int32_t;\n"
    "typedef unsigned long uintptr_t;\n"
    "void *malloc(size_t sz);\n"
    "void *calloc(size_t n, size_t sz);\n"
    "void *realloc(void *p, size_t sz);\n"
    "void abort(void);\n"
    "int snprintf(char *buf, size_t n, const char *fmt, ...);\n"
    "int socket(int domain, int type, int proto);\n"
    "int setsockopt(int fd, int level, int opt, const void *val, uint32_t len);\n"
    "int bind(int fd, const void *addr, uint32_t len);\n"
    "int listen(int fd, int backlog);\n"
    "int accept(int fd, void *addr, void *len);\n"
    "long long read(int fd, void *buf, size_t n);\n"
    "long long write(int fd, const void *buf, size_t n);\n"
    "int close(int fd);\n"
    "typedef struct CfPollFd { int fd; short events; short revents; } CfPollFd;\n"
    "int poll(CfPollFd *fds, unsigned long nfds, int timeout);\n";

static const char s_http_core_unit[] =
#include "http_core_unit.inc"
;
#endif

static const char s_strops_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef _Bool bool;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
    "void *malloc(size_t);\n"
    "void abort(void);\n";

static const char s_strops_core_unit[] =
#include "strops_core_unit.inc"
;

static const char s_bigint_core_unit[] =
    "double ldexp(double, int);\n"
    "double floor(double);\n"
    "double fmod(double, double);\n"
    "double pow(double, double);\n"
    "int snprintf(char *, size_t, const char *, ...);\n"
    "double strtod(const char *, char **);\n"
    "void free(void *);\n"
    "void *memcpy(void *, const void *, size_t);\n"
    "void *memset(void *, int, size_t);\n"
#include "bigint_core_unit.inc"
;

static const char s_rng_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n";

static const char s_rng_core_unit[] =
#include "rng_core_unit.inc"
;

static const char s_q_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef _Bool bool;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
    "void *malloc(size_t);\n"
    "void free(void *);\n"
    "void *memset(void *, int, size_t);\n"
    "double sin(double);\n"
    "double cos(double);\n"
    "double sqrt(double);\n";

static const char s_q_core_unit[] =
#include "q_core_unit.inc"
;

static const char s_qdm_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef _Bool bool;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
    "void *malloc(size_t);\n"
    "void free(void *);\n"
    "void *memcpy(void *, const void *, size_t);\n"
    "void *memset(void *, int, size_t);\n"
    "double sin(double);\n"
    "double cos(double);\n"
    "double sqrt(double);\n";

static const char s_qdm_core_unit[] =
#include "qdm_core_unit.inc"
;

static const char s_stab_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef _Bool bool;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
    "void *malloc(size_t);\n"
    "void free(void *);\n";

static const char s_stab_core_unit[] =
#include "stab_core_unit.inc"
;

static const char s_hash_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
    "void *malloc(size_t);\n"
    "void abort(void);\n";

static const char s_hash_core_unit[] =
#include "hash_core_unit.inc"
;

static const char s_re_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n";

static const char s_re_core_unit[] =
#include "re_core_unit.inc"
;

static const char s_json_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n"
    "void *malloc(size_t);\n"
    "void abort(void);\n";

static const char s_json_core_unit[] =
#include "json_core_unit.inc"
;

static const char s_wren_aux_core_prelude[] =
    "#ifndef CF_RT_BASIC_TYPES\n"
    "#define CF_RT_BASIC_TYPES\n"
    "#ifdef _WIN64\n"
    "typedef unsigned long long size_t;\n"
    "#else\n"
    "typedef unsigned long size_t;\n"
    "#endif\n"
    "typedef _Bool bool;\n"
    "typedef unsigned int uint32_t;\n"
    "typedef unsigned long long uint64_t;\n"
    "#endif\n";

static const char s_wren_aux_core_unit[] =
#include "wren_aux_core_unit.inc"
;

/* JSON is embedded whole: one unit defines both entry points, and binding by
 * symbol picks up both. Generated from ts_json.c (see tools/gen_ts_json_unit.py). */
static const char s_ts_json_unit[] =
#include "ts_json_unit.inc"
;

static const char s_ts_search_unit[] =
#include "ts_search_unit.inc"
;

static const char s_ts_bigint_unit[] =
#include "ts_bigint_unit.inc"
;

static const char s_ts_error_unit[] =
#include "ts_error_unit.inc"
;

static const char s_ts_node_unit[] =
    "#include <errno.h>\n#include <spawn.h>\n#include <pwd.h>\n#include <dirent.h>\n#include <sys/stat.h>\n#include <fcntl.h>\n#include <unistd.h>\n"
#include "ts_node_unit.inc"
;

/* The Lisp runtime: written as ordinary C in src/runtime/lisp/lisp_core.c and
 * generated into this unit by tools/gen_core_unit.py. It needs no prelude --
 * no libc, no allocation, only the caller's cells. */
static const char s_lisp_unit[] =
#include "lisp_core_unit.inc"
;

/* The hardware-safe evaluator: ordinary C, appended to the program and compiled
 * into netlist cores. See src/runtime/lisp/lisp_vm.c. */
static const char s_lisp_vm_unit[] =
#include "lisp_vm_unit.inc"
;

/* The same evaluator with captured environments. A program that does not close
 * over a frame never names it and never pays its ~1,900 LUTs. */
static const char s_lisp_vm_capture_unit[] =
#include "lisp_vm_capture_unit.inc"
;

/* The scheduler's decision: ordinary C too, because it is a loop and a shift,
 * which the HLS subset covers exactly. See src/runtime/sched.c. */
static const char s_sched_unit[] =
#include "sched_unit.inc"
;
#endif

static const CfRtCapEntry s_caps[CF_RT_CAP_COUNT] = {
    [CF_RT_CAP_NONE] = { .name = 0 },
#ifndef CF_EMBED
    [CF_RT_CAP_CRC32] = {
        .name       = "cfrt_crc32",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32 },
        .nparams    = 2,
        .summary    = "incremental CRC-32 over one byte (zlib-compatible)",
        .verilog_ok = true,
    },
    [CF_RT_CAP_SAT_ADD_I16] = {
        .name       = "cfrt_sat_add_i16",
        .ret_base   = TY_I32,
        .param_base = { TY_I32, TY_I32 },
        .nparams    = 2,
        .summary    = "saturating 16-bit add, clamped to [-32768, 32767]",
        .verilog_ok = true,
    },
    /* A ring buffer over a caller-supplied array of unsigned words. The array
     * owns both the header and the storage, so the capability has no static
     * state of its own and a kernel that declares the array keeps it in local
     * BRAM. Layout (unsigned words):
     *   ring[0] = capacity, ring[1] = write index, ring[2] = read index,
     *   ring[3 .. 3+capacity-1] = data. */
    [CF_RT_CAP_RING_INIT] = {
        .name       = "cfrt_ring_init",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "reset a ring over ring[0..] and return its capacity",
        .verilog_ok = true,
    },
    [CF_RT_CAP_RING_PUSH] = {
        .name       = "cfrt_ring_push",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "append one word; 1 stored, 0 when full",
        .verilog_ok = true,
    },
    [CF_RT_CAP_RING_POP] = {
        .name       = "cfrt_ring_pop",
        .ret_base   = TY_U32,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "remove one word; 0 when empty, so check cfrt_ring_count first",
        .verilog_ok = true,
    },
    [CF_RT_CAP_RING_COUNT] = {
        .name       = "cfrt_ring_count",
        .ret_base   = TY_U32,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "words currently buffered",
        .verilog_ok = true,
    },
    /* A bump allocator over a caller-supplied array of unsigned words. Byte
     * granular but four-byte aligned. Header (bytes): capacity, used; the
     * storage follows at byte 12. No free, by design: the point is a bound the
     * frontend can prove, which is what a heap-capable language needs on
     * hardware as much as on the host. */
    [CF_RT_CAP_POOL_INIT] = {
        .name       = "cfrt_pool_init",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "reset an arena over pool[0..] and return its byte capacity",
        .verilog_ok = true,
    },
    [CF_RT_CAP_POOL_ALLOC] = {
        .name       = "cfrt_pool_alloc",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "allocate bytes, 4-byte aligned; 0 when the arena is full",
        .verilog_ok = true,
    },
    [CF_RT_CAP_POOL_USED] = {
        .name       = "cfrt_pool_used",
        .ret_base   = TY_U32,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "bytes handed out since init or reset",
        .verilog_ok = true,
    },
    [CF_RT_CAP_POOL_RESET] = {
        .name       = "cfrt_pool_reset",
        .ret_base   = TY_U32,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "hand every allocation back; returns the capacity",
        .verilog_ok = true,
    },
    /* An 8-byte aligned word arena. Same caller-owned bump model as
     * cfrt_pool_alloc, but with the used counter in a 64-bit slot at offset 0,
     * payload starting at offset 8, and the capacity supplied by the caller so
     * a zero-initialized global needs no init call. Returns 0 on exhaustion. */
    [CF_RT_CAP_POOL8_ALLOC] = {
        .name       = "cfrt_pool8_alloc",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32, TY_U32, TY_U32 },
        .param_ptr  = { 1, 0, 0 },
        .nparams    = 3,
        .summary    = "8-byte aligned bump allocation from a bounded word arena, 0 when full",
        .verilog_ok = true,
    },
    /* Shared bulk-memory helpers. They stay as calls so RTL gets one compact
     * copy/fill loop per design instead of a copy at every call site. */
    [CF_RT_CAP_BLOCK_COPY8] = {
        .name       = "cfrt_block_copy8",
        .ret_base   = TY_U32,
        .param_base = { TY_U64, TY_U64, TY_U32 },
        .param_ptr  = { 1, 1, 0 },
        .nparams    = 3,
        .summary    = "copy count 64-bit words forward; returns count",
        .verilog_ok = true,
        .keep_call  = true,
    },
    [CF_RT_CAP_BLOCK_FILL8] = {
        .name       = "cfrt_block_fill8",
        .ret_base   = TY_U32,
        .param_base = { TY_U64, TY_U32, TY_U64 },
        .param_ptr  = { 1, 0, 0 },
        .nparams    = 3,
        .summary    = "fill count 64-bit words with a value; returns count",
        .verilog_ok = true,
        .keep_call  = true,
    },
    /* A channel between two FSMDs. Same header as cfrt_ring_* natively (so the
     * two share an implementation), but in RTL it becomes a port set on each
     * kernel and one cf_fifo module in the top. The channel is a global array
     * so both kernels can name it; its size is 4 header words + the depth. */
    [CF_RT_CAP_FIFO_INIT] = {
        .name       = "cfrt_fifo_init",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "reset a channel over chan[0..]; returns its depth",
        .verilog_ok = true,
        .kind       = CF_RT_KIND_PORT,
    },
    [CF_RT_CAP_FIFO_PUSH] = {
        .name       = "cfrt_fifo_push",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "enqueue one word; 1 stored, 0 when full",
        .verilog_ok = true,
        .kind       = CF_RT_KIND_PORT,
    },
    [CF_RT_CAP_FIFO_POP] = {
        .name       = "cfrt_fifo_pop",
        .ret_base   = TY_U32,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "dequeue one word; check cfrt_fifo_count first",
        .verilog_ok = true,
        .kind       = CF_RT_KIND_PORT,
    },
    [CF_RT_CAP_FIFO_COUNT] = {
        .name       = "cfrt_fifo_count",
        .ret_base   = TY_U32,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "words currently buffered",
        .verilog_ok = true,
        .kind       = CF_RT_KIND_PORT,
    },
    /* Actor-facing names over the same channel storage and scheduler policy.
     * These are aliases, not a second mailbox implementation: natively they
     * reuse the channel ring, and in RTL they drive the same cf_fifo ports. */
    [CF_RT_CAP_ACTOR_INIT] = {
        .name       = "cfrt_actor_init",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "reset an actor mailbox over chan[0..]; returns its depth",
        .verilog_ok = true,
        .kind       = CF_RT_KIND_PORT,
    },
    [CF_RT_CAP_ACTOR_SEND] = {
        .name       = "cfrt_actor_send",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "send one message; 1 stored, 0 when full (nonblocking)",
        .verilog_ok = true,
        .kind       = CF_RT_KIND_PORT,
    },
    [CF_RT_CAP_ACTOR_RECV] = {
        .name       = "cfrt_actor_recv",
        .ret_base   = TY_U32,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "receive one message; check cfrt_actor_ready first",
        .verilog_ok = true,
        .kind       = CF_RT_KIND_PORT,
    },
    [CF_RT_CAP_ACTOR_READY] = {
        .name       = "cfrt_actor_ready",
        .ret_base   = TY_U32,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "whether an actor mailbox has a message",
        .verilog_ok = true,
        .kind       = CF_RT_KIND_PORT,
    },
    /* The first CORE capability: no netlist body at all. The compiler compiles
     * this text with its own frontend and binds the result into the image, so
     * the capability reaches a program without a header and without a library.
     * It exists to prove that path; CORE is where runtimes that are too
     * pointer-shaped for nodes (the TypeScript runtime, a Lisp reader) will go.
     * CORE is native-only -- see docs/rt-roadmap.md -- and the frontend refuses
     * it on every target that has no link step. */
    [CF_RT_CAP_MIX32] = {
        .name       = "cfrt_mix32",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32 },
        .nparams    = 2,
        .summary    = "32-bit hash combine (CORE: compiled C, native only)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .source =
            "unsigned cfrt_mix32(unsigned a, unsigned b) {\n"
            "    unsigned h = a ^ (b + 0x9e3779b9u + (a << 6) + (a >> 2));\n"
            "    h ^= h >> 16;\n"
            "    h *= 0x85ebca6bu;\n"
            "    h ^= h >> 13;\n"
            "    return h;\n"
            "}\n",
    },
    /* The first ports of the TypeScript runtime. The unit is selected by
     * language, not by a `cfrt_` token: a TS program calls these by their own
     * names, which the frontend already emits.
     *
     * COUPLING: the struct prefixes `CfTsString` in
     * `src/micro/ts/ts_runtime.h` (refs, length, then the UTF-16 text). Only
     * the two leading fields are touched here, and a drift in them would corrupt
     * reference counts rather than fail to compile -- so keep this text in step
     * with that header, or replace the duplication with a generated prelude (see
     * docs/rt-roadmap.md). */
    [CF_RT_CAP_TS_STRING_RETAIN] = {
        .name       = "cfrt_ts_string_retain",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript string refcount: retain (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_string_retain",
        .source =
            "CfTsString *__cf_ts_string_retain(CfTsString *string) {\n"
            "    if (string->refs) string->refs++;\n"
            "    return string;\n"
            "}\n",
    },
    [CF_RT_CAP_TS_STRING_RELEASE] = {
        .name       = "cfrt_ts_string_release",
        .ret_base   = TY_VOID,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript string refcount: release (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_string_release",
        .source =
            "void __cf_ts_string_release(CfTsString *string) {\n"
            "    if (string->refs && --string->refs == 0) cf_ts_free_string(string);\n"
            "}\n",
    },
    [CF_RT_CAP_TS_ANY_EMPTY] = {
        .name       = "cfrt_ts_any_empty",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_BOOL },
        .nparams    = 1,
        .summary    = "TypeScript boxed undefined / null (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_any_empty",
        .source =
            "static CfTsAny cf_ts_core_empty[2];\n"
            "CfTsAny *__cf_ts_any_empty(bool is_null) {\n"
            "    CfTsAny *value = &cf_ts_core_empty[is_null ? 1 : 0];\n"
            "    value->lifetime.refs = 0;\n"
            "    value->tag = is_null ? CF_TS_NULL : CF_TS_UNDEFINED;\n"
            "    return value;\n"
            "}\n",
    },
    [CF_RT_CAP_TS_ANY_FROM_NUMBER] = {
        .name       = "cfrt_ts_any_from_number",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_F64 },
        .nparams    = 1,
        .summary    = "TypeScript boxed number (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_any_from_number",
        .source =
            "CfTsAny *__cf_ts_any_from_number(double number) {\n"
            "    if (number >= -1 && number <= CF_TS_SMALL_NUMBER_MAX) {\n"
            "        int i = (int)number;\n"
            "        if ((double)i == number && (i != 0 || 1.0 / number > 0)) {\n"
            "            unsigned slot = (unsigned)(i + 1);\n"
            "            if (!cf_ts_core_small_ready[slot]) {\n"
            "                cf_ts_core_small_numbers[slot].lifetime.refs = 0;\n"
            "                cf_ts_core_small_numbers[slot].tag = CF_TS_NUMBER;\n"
            "                cf_ts_core_small_numbers[slot].as.number = (double)i;\n"
            "                cf_ts_core_small_ready[slot] = 1;\n"
            "            }\n"
            "            return &cf_ts_core_small_numbers[slot];\n"
            "        }\n"
            "    }\n"
            "    CfTsAny *value = cf_ts_box_alloc();\n"
            "    value->lifetime.refs = 1;\n"
            "    value->tag = CF_TS_NUMBER;\n"
            "    value->as.number = number;\n"
            "    return value;\n"
            "}\n",
    },
    [CF_RT_CAP_TS_ANY_FROM_BOOL] = {
        .name       = "cfrt_ts_any_from_bool",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_BOOL },
        .nparams    = 1,
        .summary    = "TypeScript boxed boolean (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_any_from_bool",
        .source =
            "CfTsAny *__cf_ts_any_from_bool(bool boolean) {\n"
            "    CfTsAny *value = &cf_ts_core_boolean_boxes[boolean ? 1 : 0];\n"
            "    value->lifetime.refs = 0;\n"
            "    value->tag = CF_TS_BOOLEAN;\n"
            "    value->as.boolean = boolean;\n"
            "    return value;\n"
            "}\n",
    },
    [CF_RT_CAP_TS_ANY_EXPECT_NUMBER] = {
        .name       = "cfrt_ts_any_expect_number",
        .ret_base   = TY_F64,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript typed boundary: expect a number (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_any_expect_number",
        .source =
            "double __cf_ts_any_expect_number(const CfTsAny *value) {\n"
            "    cf_ts_core_expect_tag(value, CF_TS_NUMBER, \"number\");\n"
            "    return value->as.number;\n"
            "}\n",
    },
    [CF_RT_CAP_TS_ANY_EXPECT_BOOL] = {
        .name       = "cfrt_ts_any_expect_bool",
        .ret_base   = TY_BOOL,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript typed boundary: expect a boolean (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_any_expect_bool",
        .source =
            "bool __cf_ts_any_expect_bool(const CfTsAny *value) {\n"
            "    cf_ts_core_expect_tag(value, CF_TS_BOOLEAN, \"boolean\");\n"
            "    return value->as.boolean;\n"
            "}\n",
    },
    [CF_RT_CAP_TS_ANY_TRUTHY] = {
        .name       = "cfrt_ts_any_truthy",
        .ret_base   = TY_BOOL,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript truthiness of a boxed value (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_any_truthy",
        .source =
            "bool __cf_ts_any_truthy(const CfTsAny *value) {\n"
            "    if (value->tag == CF_TS_UNDEFINED || value->tag == CF_TS_NULL) return false;\n"
            "    if (value->tag == CF_TS_BOOLEAN) return value->as.boolean;\n"
            "    if (value->tag == CF_TS_BIGINT) return ((const CfTsBigInt *)value)->length != 0;\n"
            "    if (value->tag == CF_TS_NUMBER)\n"
            "        return value->as.number != 0 && value->as.number == value->as.number;\n"
            "    if (value->tag == CF_TS_STRING) return value->as.string->length != 0;\n"
            "    return true;\n"
            "}\n",
    },
    [CF_RT_CAP_TS_ANY_RETAIN] = {
        .name       = "cfrt_ts_any_retain",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript boxed value: retain (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_any_retain",
        .source =
            "CfTsAny *__cf_ts_any_retain(CfTsAny *value) {\n"
            "    if (!value) cf_ts_core_error(\"module constant read before initialization\");\n"
            "    if (value->lifetime.refs) value->lifetime.refs++;\n"
            "    return value;\n"
            "}\n"
,
    },
    [CF_RT_CAP_TS_STRING_EQUAL] = {
        .name       = "cfrt_ts_string_equal",
        .ret_base   = TY_BOOL,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "TypeScript string equality by code unit (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_string_equal",
        .source =
            "bool __cf_ts_string_equal(const CfTsString *left, const CfTsString *right) {\n"
            "    if (left == right) return true;\n"
            "    return left->length == right->length && cf_ts_same_words(left->text, right->text, left->length);\n"
            "}\n"
,
    },
    [CF_RT_CAP_TS_ANY_ARRAY] = {
        .name       = "cfrt_ts_any_array",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = {  },
        .nparams    = 0,
        .summary    = "TypeScript boxed array (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_any_array",
        .source =
            "CfTsAny *__cf_ts_any_array(void) {\n"
            "    TsAggregate *aggregate = cf_ts_aggregate_pool;\n"
            "    if (aggregate) {\n"
            "        cf_ts_aggregate_pool = *(TsAggregate **)aggregate;\n"
            "        cf_ts_aggregate_pool_count--;\n"
            "    } else {\n"
            "        aggregate = calloc(1, sizeof(TsAggregate));\n"
            "        if (!aggregate) abort();\n"
            "    }\n"
            "    aggregate->value.lifetime.refs = 1;\n"
            "    aggregate->value.tag = CF_TS_ARRAY;\n"
            "    aggregate->value.as.collection = &aggregate->collection;\n"
            "    aggregate->collection.length = 0;\n"
            "    aggregate->events = 0;\n"
            "    aggregate->prototype = 0;\n"
            "    aggregate->callback = 0;\n"
            "    aggregate->table = 0;\n"
            "    aggregate->collection.file_url = false;\n"
            "    aggregate->collection.error = false;\n"
            "    aggregate->collection.file_type = 0;\n"
            "    aggregate->collection.regexp = 0;\n"
            "    aggregate->collection.frozen = false;\n"
            "    return &aggregate->value;\n"
            "}\n"
,
    },
    [CF_RT_CAP_TS_ANY_OBJECT] = {
        .name       = "cfrt_ts_any_object",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = {  },
        .nparams    = 0,
        .summary    = "TypeScript boxed object (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_any_object",
        .source =
            "CfTsAny *__cf_ts_any_object(void) {\n"
            "    TsAggregate *aggregate = cf_ts_aggregate_pool;\n"
            "    if (aggregate) {\n"
            "        cf_ts_aggregate_pool = *(TsAggregate **)aggregate;\n"
            "        cf_ts_aggregate_pool_count--;\n"
            "    } else {\n"
            "        aggregate = calloc(1, sizeof(TsAggregate));\n"
            "        if (!aggregate) abort();\n"
            "    }\n"
            "    aggregate->value.lifetime.refs = 1;\n"
            "    aggregate->value.tag = CF_TS_OBJECT;\n"
            "    aggregate->value.as.collection = &aggregate->collection;\n"
            "    aggregate->collection.length = 0;\n"
            "    aggregate->events = 0;\n"
            "    aggregate->prototype = 0;\n"
            "    aggregate->callback = 0;\n"
            "    aggregate->table = 0;\n"
            "    aggregate->collection.file_url = false;\n"
            "    aggregate->collection.error = false;\n"
            "    aggregate->collection.file_type = 0;\n"
            "    aggregate->collection.regexp = 0;\n"
            "    aggregate->collection.frozen = false;\n"
            "    return &aggregate->value;\n"
            "}\n"
            "CfTsAny *__cf_ts_any_object_literal(size_t count) {\n"
            "    TsAggregate *aggregate = cf_ts_aggregate_pool;\n"
            "    if (aggregate) {\n"
            "        cf_ts_aggregate_pool = *(TsAggregate **)aggregate;\n"
            "        cf_ts_aggregate_pool_count--;\n"
            "    } else {\n"
            "        aggregate = calloc(1, sizeof(TsAggregate));\n"
            "        if (!aggregate) abort();\n"
            "    }\n"
            "    aggregate->value.lifetime.refs = 1;\n"
            "    aggregate->value.tag = CF_TS_OBJECT;\n"
            "    aggregate->value.as.collection = &aggregate->collection;\n"
            "    aggregate->collection.length = 0;\n"
            "    if (count <= CF_TS_INLINE_ENTRIES && aggregate->collection.entries != aggregate->collection.first) {\n"
            "        free(aggregate->collection.entries);\n"
            "        aggregate->collection.entries = 0;\n"
            "        aggregate->collection.capacity = 0;\n"
            "    }\n"
            "    if (aggregate->collection.capacity < count) {\n"
            "        if (!aggregate->collection.entries) aggregate->collection.capacity = 0;\n"
            "        while (aggregate->collection.capacity < count)\n"
            "            cf_ts_grow_entries(&aggregate->collection);\n"
            "    }\n"
            "    aggregate->events = 0;\n"
            "    aggregate->prototype = 0;\n"
            "    aggregate->callback = 0;\n"
            "    aggregate->table = 0;\n"
            "    aggregate->collection.file_url = false;\n"
            "    aggregate->collection.error = false;\n"
            "    aggregate->collection.file_type = 0;\n"
            "    aggregate->collection.regexp = 0;\n"
            "    aggregate->collection.frozen = false;\n"
            "    if (aggregate->collection.lookup) aggregate->collection.stale = true;\n"
            "    return &aggregate->value;\n"
            "}\n"
            "CfTsAny *__cf_ts_object_create(CfTsAny *prototype) {\n"
            "    CfTsAny *value = __cf_ts_any_object();\n"
            "    if (prototype->tag != CF_TS_NULL) ((TsAggregate *)value)->prototype = __cf_ts_any_retain(prototype);\n"
            "    return value;\n"
            "}\n"
            "void __cf_ts_freeze(CfTsAny *value) {\n"
            "    if (value->tag == CF_TS_ARRAY || value->tag == CF_TS_OBJECT)\n"
            "        ((TsAggregate *)value)->collection.frozen = true;\n"
            "    if (value->tag == CF_TS_OBJECT) {\n"
            "        /* Compiled code writes numbers only over a 1. */\n"
            "        CfTsCollection *c = value->as.collection;\n"
            "        for (size_t i = 0; i < c->length; i++) if (c->entries[i].numeric) c->entries[i].numeric = 2;\n"
            "        value->shape = 0;\n"
            "    }\n"
            "    if (value->tag == CF_TS_BUFFER && value->as.byte_length)\n"
            "        cf_ts_core_error(\"cannot freeze nonempty Buffer\");\n"
            "}\n"
            "bool __cf_ts_is_frozen(const CfTsAny *value) {\n"
            "    if (value->tag == CF_TS_ARRAY || value->tag == CF_TS_OBJECT)\n"
            "        return ((const TsAggregate *)value)->collection.frozen;\n"
            "    return value->tag != CF_TS_BUFFER || !value->as.byte_length;\n"
            "}\n"
            "static void cf_ts_check_writable(const CfTsAny *value) {\n"
            "    if ((value->tag == CF_TS_ARRAY || value->tag == CF_TS_OBJECT) &&\n"
            "        ((const TsAggregate *)value)->collection.frozen) cf_ts_core_error(\"cannot modify frozen value\");\n"
            "}\n"
,
    },
    [CF_RT_CAP_TS_ARRAY_PUSH] = {
        .name       = "cfrt_ts_array_push",
        .ret_base   = TY_F64,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "TypeScript array append (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_array_push",
        .source =
            "static CfTsProperty *cf_ts_array_append(CfTsAny *array, CfTsAny *value) {\n"
            "    if (array->tag != CF_TS_ARRAY)\n"
            "        cf_ts_core_expect_tag(array, CF_TS_ARRAY, \"array\");\n"
            "    if (((const TsAggregate *)array)->collection.frozen) cf_ts_core_error(\"cannot modify frozen value\");\n"
            "    CfTsCollection *collection = array->as.collection;\n"
            "    if (collection->dense_kind) cf_ts_collection_materialize(collection);\n"
            "    size_t length = collection->length;\n"
            "    if (length == collection->capacity) {\n"
            "        cf_ts_grow_entries(collection);\n"
            "    }\n"
            "    CfTsProperty *entry = &collection->entries[length];\n"
            "    entry->key = 0;\n"
            "    entry->index = 0;\n"
            "    entry->flags = 0;\n"
            "    cf_ts_slot_fill(entry, value);\n"
            "    collection->length = length + 1;\n"
            "    return entry;\n"
            "}\n"
            "double __cf_ts_array_push(CfTsAny *array, CfTsAny *value) {\n"
            "    if (array->tag == CF_TS_ARRAY && !((const TsAggregate *)array)->collection.frozen) {\n"
            "        CfTsCollection *c = array->as.collection;\n"
            "        if (value->tag == CF_TS_NUMBER &&\n"
            "            (c->dense_kind == CF_TS_DENSE_NUMBER ||\n"
            "             (!c->dense_kind && !c->length && !c->entries))) {\n"
            "            size_t len = c->length;\n"
            "            c->dense_kind = CF_TS_DENSE_NUMBER;\n"
            "            cf_ts_collection_ensure_dense(c, len + 1, sizeof(double));\n"
            "            ((double *)c->dense_data)[len] = value->as.number;\n"
            "            c->length = len + 1;\n"
            "            return (double)(len + 1);\n"
            "        }\n"
            "        if (value->tag == CF_TS_BOOLEAN &&\n"
            "            (c->dense_kind == CF_TS_DENSE_BOOL ||\n"
            "             (!c->dense_kind && !c->length && !c->entries))) {\n"
            "            size_t len = c->length;\n"
            "            c->dense_kind = CF_TS_DENSE_BOOL;\n"
            "            cf_ts_collection_ensure_dense(c, len + 1, sizeof(unsigned char));\n"
            "            ((unsigned char *)c->dense_data)[len] = value->as.boolean ? 1 : 0;\n"
            "            c->length = len + 1;\n"
            "            return (double)(len + 1);\n"
            "        }\n"
            "    }\n"
            "    cf_ts_array_append(array, value);\n"
            "    return (double)array->as.collection->length;\n"
            "}\n"
            "double __cf_ts_array_push_bool(CfTsAny *array, bool boolean) {\n"
            "    if (array->tag == CF_TS_ARRAY && !((const TsAggregate *)array)->collection.frozen) {\n"
            "        CfTsCollection *c = array->as.collection;\n"
            "        if (c->dense_kind == CF_TS_DENSE_BOOL ||\n"
            "            (!c->dense_kind && !c->length && !c->entries)) {\n"
            "            size_t len = c->length;\n"
            "            c->dense_kind = CF_TS_DENSE_BOOL;\n"
            "            cf_ts_collection_ensure_dense(c, len + 1, sizeof(unsigned char));\n"
            "            ((unsigned char *)c->dense_data)[len] = boolean ? 1 : 0;\n"
            "            c->length = len + 1;\n"
            "            return (double)(len + 1);\n"
            "        }\n"
            "    }\n"
            "    CfTsAny *value = &cf_ts_core_boolean_boxes[boolean ? 1 : 0];\n"
            "    value->lifetime.refs = 0;\n"
            "    value->tag = CF_TS_BOOLEAN;\n"
            "    value->as.boolean = boolean;\n"
            "    cf_ts_array_append(array, value);\n"
            "    return (double)array->as.collection->length;\n"
            "}\n"
            "void __cf_ts_array_push_fill_bool(CfTsAny *array, double count, bool boolean) {\n"
            "    if (!(count > 0.0)) return;\n"
            "    size_t n = (size_t)count;\n"
            "    if (array->tag == CF_TS_ARRAY && !((const TsAggregate *)array)->collection.frozen) {\n"
            "        CfTsCollection *c = array->as.collection;\n"
            "        if (c->dense_kind == CF_TS_DENSE_BOOL ||\n"
            "            (!c->dense_kind && !c->length && !c->entries)) {\n"
            "            size_t len = c->length;\n"
            "            c->dense_kind = CF_TS_DENSE_BOOL;\n"
            "            cf_ts_collection_ensure_dense(c, len + n, sizeof(unsigned char));\n"
            "            memset((unsigned char *)c->dense_data + len, boolean ? 1 : 0, n);\n"
            "            c->length = len + n;\n"
            "            return;\n"
            "        }\n"
            "    }\n"
            "    for (size_t i = 0; i < n; i++) __cf_ts_array_push_bool(array, boolean);\n"
            "}\n"
,
    },
    [CF_RT_CAP_TS_ANY_RELEASE] = {
        .name       = "cfrt_ts_any_release",
        .ret_base   = TY_VOID,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript boxed value: release, iterative (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_any_release",
        .source =

            "void *cf_ts_box_alloc(void) {\n"
            "    CfTsAny *box = cf_ts_box_pool;\n"
            "    if (!box) {\n"
            "        box = malloc(sizeof(CfTsAny));\n"
            "        if (!box) abort();\n"
            "        return box;\n"
            "    }\n"
            "    cf_ts_box_pool = *(CfTsAny **)box;\n"
            "    cf_ts_box_pool_count--;\n"
            "    return box;\n"
            "}\n"
            "void cf_ts_box_free(void *value) {\n"
            "    if (cf_ts_box_pool_count < CF_TS_BOX_POOL_LIMIT) {\n"
            "        *(CfTsAny **)value = cf_ts_box_pool;\n"
            "        cf_ts_box_pool = value;\n"
            "        cf_ts_box_pool_count++;\n"
            "        return;\n"
            "    }\n"
            "    free(value);\n"
            "}\n"
            "void *cf_ts_aggregate_alloc(void) {\n"
            "    TsAggregate *aggregate = cf_ts_aggregate_pool;\n"
            "    if (!aggregate) {\n"
            "        aggregate = calloc(1, sizeof(TsAggregate));\n"
            "        if (!aggregate) abort();\n"
            "        return aggregate;\n"
            "    }\n"
            "    cf_ts_aggregate_pool = *(TsAggregate **)aggregate;\n"
            "    cf_ts_aggregate_pool_count--;\n"
            "    return aggregate;\n"
            "}\n"
            "void cf_ts_aggregate_free(void *object) {\n"
            "    TsAggregate *aggregate = (TsAggregate *)object;\n"
            "    CfTsCollection *collection = &aggregate->collection;\n"
            "    aggregate->events = 0;\n"
            "    aggregate->prototype = 0;\n"
            "    aggregate->callback = 0;\n"
            "    aggregate->table = 0;\n"
            "    aggregate->collection.file_type = 0;\n"
            "    aggregate->collection.regexp = 0;\n"
            "    aggregate->collection.file_url = false;\n"
            "    aggregate->collection.error = false;\n"
            "    aggregate->collection.frozen = false;\n"
            "    collection->length = 0;\n"
            "    if (collection->dense_kind) cf_ts_collection_free_dense(collection);\n"
            "    if (cf_ts_aggregate_pool_count < CF_TS_AGGREGATE_POOL_LIMIT) {\n"
            "        if (collection->lookup && collection->capacity)\n"
            "            collection->stale = true;\n"
            "        ((CfTsAny *)aggregate)->shape = 0;\n"
            "        ((TsAggregate *)aggregate)->collection.accessors = false;\n"
            "        *(TsAggregate **)aggregate = cf_ts_aggregate_pool;\n"
            "        cf_ts_aggregate_pool = aggregate;\n"
            "        cf_ts_aggregate_pool_count++;\n"
            "        return;\n"
            "    }\n"
            "    if (collection->entries != collection->first) free(collection->entries);\n"
            "    free(collection->lookup);\n"
            "    free(aggregate);\n"
            "}\n"
            "static void cf_ts_core_queue_release(CfTsAny **pending, CfTsAny *value) {\n"
            "    if (!value->lifetime.refs || --value->lifetime.refs) return;\n"
            "    value->lifetime.pending_release = *pending;\n"
            "    *pending = value;\n"
            "}\n"
            "static void cf_ts_release_string(CfTsString *string) {\n"
            "    if (string->refs && --string->refs == 0) cf_ts_free_string(string);\n"
            "}\n"
            "static void cf_ts_any_release_deep(CfTsAny *value) {\n"
            "    CfTsAny *pending, *current;\n"
            "    if (value->tag == CF_TS_NUMBER) { cf_ts_box_free(value); return; }\n"
            "    if (value->tag == CF_TS_STRING) {\n"
            "        cf_ts_release_string(value->as.string);\n"
            "        cf_ts_box_free(value);\n"
            "        return;\n"
            "    }\n"
            "    value->lifetime.pending_release = 0;\n"
            "    pending = value;\n"
            "    while (pending) {\n"
            "        current = pending;\n"
            "        pending = current->lifetime.pending_release;\n"
            "        if (current->tag == CF_TS_OBJECT || current->tag == CF_TS_ARRAY ||\n"
            "            current->tag == CF_TS_BUFFER || current->tag == CF_TS_PROMISE) {\n"
            "            if (cf_ts_weak_tables ||\n"
            "                (current->tag == CF_TS_OBJECT && ((const TsAggregate *)current)->table))\n"
            "                cf_ts_table_release(&pending, current);\n"
            "        }\n"
            "        if (current->tag == CF_TS_PROMISE) {\n"
            "            CfTsAny *result = ((TsPromise *)current)->result;\n"
            "            if (result && result->lifetime.refs && --result->lifetime.refs == 0) {\n"
            "                result->lifetime.pending_release = pending;\n"
            "                pending = result;\n"
            "            }\n"
            "        }\n"
            "        if (current->tag == CF_TS_ARRAY || current->tag == CF_TS_OBJECT) {\n"
            "            CfTsCollection *collection = current->as.collection;\n"
            "            bool keep_dense = collection->dense_kind == CF_TS_DENSE_NUMBER &&\n"
            "                              collection->dense_data &&\n"
            "                              collection->capacity == 16 &&\n"
            "                              cf_ts_dense_agg_pool_count < CF_TS_DENSE_AGG_POOL_LIMIT;\n"
            "            if (keep_dense) {\n"
            "                collection->length = 0;\n"
            "            } else if (collection->dense_kind != CF_TS_DENSE_NONE) {\n"
            "                cf_ts_collection_free_dense(collection);\n"
            "                collection->length = 0;\n"
            "            } else {\n"
            "                CfTsProperty *entry = collection->entries;\n"
            "                CfTsProperty *limit = entry + collection->length;\n"
            "                for (; entry < limit; entry++) {\n"
            "                    CfTsString *key = entry->key;\n"
            "                    if (key && key->refs && --key->refs == 0) cf_ts_free_string(key);\n"
            "                    if (entry->numeric) continue;\n"
            "                    CfTsAny *child = entry->slot.box;\n"
            "                    if (child->lifetime.refs && --child->lifetime.refs == 0) {\n"
            "                        if (child->tag == CF_TS_NUMBER) cf_ts_box_free(child);\n"
            "                        else if (child->tag == CF_TS_STRING) {\n"
            "                            cf_ts_release_string(child->as.string);\n"
            "                            cf_ts_box_free(child);\n"
            "                        } else {\n"
            "                            child->lifetime.pending_release = pending;\n"
            "                            pending = child;\n"
            "                        }\n"
            "                    }\n"
            "                }\n"
            "            }\n"
            "            CfTsAny *events = ((TsAggregate *)current)->events;\n"
            "            if (events && events->lifetime.refs && --events->lifetime.refs == 0) {\n"
            "                events->lifetime.pending_release = pending;\n"
            "                pending = events;\n"
            "            }\n"
            "            CfTsAny *prototype = ((TsAggregate *)current)->prototype;\n"
            "            if (prototype && prototype->lifetime.refs && --prototype->lifetime.refs == 0) {\n"
            "                prototype->lifetime.pending_release = pending;\n"
            "                pending = prototype;\n"
            "            }\n"
            "            if (collection->lookup && collection->capacity) collection->stale = true;\n"
            "            if (keep_dense) {\n"
            "                *(TsAggregate **)current = cf_ts_dense_agg_pool;\n"
            "                cf_ts_dense_agg_pool = (TsAggregate *)current;\n"
            "                cf_ts_dense_agg_pool_count++;\n"
            "            } else if (cf_ts_aggregate_pool_count < CF_TS_AGGREGATE_POOL_LIMIT) {\n"
            "                current->shape = 0;\n"
            "                ((TsAggregate *)current)->collection.accessors = false;\n"
            "                *(TsAggregate **)current = cf_ts_aggregate_pool;\n"
            "                cf_ts_aggregate_pool = (TsAggregate *)current;\n"
            "                cf_ts_aggregate_pool_count++;\n"
            "            } else {\n"
            "                if (collection->entries != collection->first) free(collection->entries);\n"
            "                free(collection->lookup);\n"
            "                free(current);\n"
            "            }\n"
            "            continue;\n"
            "        }\n"
            "        if (current->tag == CF_TS_STRING) {\n"
            "            cf_ts_release_string(current->as.string);\n"
            "            cf_ts_box_free(current);\n"
            "        } else if (current->tag == CF_TS_NUMBER)\n"
            "            cf_ts_box_free(current);\n"
            "        else if (current->tag == CF_TS_BIGINT) {\n"
            "            CfTsBigInt *big = (CfTsBigInt *)current;\n"
            "            if (big->capacity == 4 && cf_ts_bigint_pool_count < CF_TS_BIGINT_POOL_LIMIT) {\n"
            "                *(CfTsBigInt **)big = cf_ts_bigint_pool;\n"
            "                cf_ts_bigint_pool = big;\n"
            "                cf_ts_bigint_pool_count++;\n"
            "            } else free(big);\n"
            "        } else\n"
            "            free(current);\n"
            "    }\n"
            "}\n"
            "void __cf_ts_any_release(CfTsAny *value) {\n"
            "    uint64_t refs = value->lifetime.refs;\n"
            "    if (!refs) return;\n"
            "    if (refs > 1) { value->lifetime.refs = refs - 1; return; }\n"
            "    value->lifetime.refs = 0;\n"
            "    if (value->tag == CF_TS_NUMBER) { cf_ts_box_free(value); return; }\n"
            "    if (value->tag == CF_TS_STRING) {\n"
            "        CfTsString *string = value->as.string;\n"
            "        if (string->refs && --string->refs == 0) cf_ts_free_string(string);\n"
            "        cf_ts_box_free(value);\n"
            "        return;\n"
            "    }\n"
            "    cf_ts_any_release_deep(value);\n"
            "}\n"
,
    },
    [CF_RT_CAP_TS_OBJECT_SET] = {
        .name       = "cfrt_ts_object_set",
        .ret_base   = TY_VOID,
        .param_base = { TY_U32, TY_U32, TY_U32 },
        .param_ptr  = { 1, 1, 1 },
        .nparams    = 3,
        .summary    = "TypeScript object property set (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_object_set",
        .source =
#include "ts_object_unit.inc"
,
    },
    [CF_RT_CAP_TS_NEW_STRING] = {
        .name       = "cfrt_ts_new_string",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32 },
        .nparams    = 1,
        .summary    = "TypeScript string allocation (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "cf_ts_new_string",
        .source =
            "enum { CF_TS_STRING_POOL_CLASS = 16, CF_TS_STRING_POOL_MAX = 256 };\n"
            "static CfTsString *cf_ts_string_pool[CF_TS_STRING_POOL_MAX / CF_TS_STRING_POOL_CLASS + 1];\n"
            "void cf_ts_free_string(CfTsString *string);\n"
            "CfTsString *cf_ts_new_string(size_t length) {\n"
            "    size_t bytes = cf_ts_string_bytes(length);\n"
            "    if (bytes <= CF_TS_STRING_POOL_MAX) {\n"
            "        size_t cls = (bytes + CF_TS_STRING_POOL_CLASS - 1) / CF_TS_STRING_POOL_CLASS;\n"
            "        CfTsString *string = cf_ts_string_pool[cls];\n"
            "        if (string) {\n"
            "            cf_ts_string_pool[cls] = *(CfTsString **)string;\n"
            "            string->refs = 1;\n"
            "            string->length = length;\n"
            "            cf_ts_pad_string(string, length);\n"
            "            return string;\n"
            "        }\n"
            "        /* A later string in this class may need the entire slot. */\n"
            "        bytes = cls * CF_TS_STRING_POOL_CLASS;\n"
            "    }\n"
            "    CfTsString *string = malloc(bytes);\n"
            "    if (!string) abort();\n"
            "    string->refs = 1;\n"
            "    string->length = length;\n"
            "    cf_ts_pad_string(string, length);\n"
            "    return string;\n"
            "}\n"
            "void cf_ts_free_string(CfTsString *string) {\n"
            "    size_t bytes = cf_ts_string_bytes(string->length);\n"
            "    if (bytes <= CF_TS_STRING_POOL_MAX) {\n"
            "        size_t cls = (bytes + CF_TS_STRING_POOL_CLASS - 1) / CF_TS_STRING_POOL_CLASS;\n"
            "        *(CfTsString **)string = cf_ts_string_pool[cls];\n"
            "        cf_ts_string_pool[cls] = string;\n"
            "        return;\n"
            "    }\n"
            "    free(string);\n"
            "}\n"
,
    },
    [CF_RT_CAP_TS_JOIN_PARTS] = {
        .name       = "cfrt_ts_join_parts",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "TypeScript string concatenation of parts (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_join_parts",
        .source =
            "CfTsString *__cf_ts_join_parts(CfTsStringPart *parts, size_t count) {\n"
            "    size_t i, j, length = 0;\n"
            "    CfTsString *string;\n"
            "    uint16_t *out;\n"
            "    for (i = 0; i < count; i++) {\n"
            "        CfTsStringPart *part = &parts[i];\n"
            "        if (part->kind == CF_TS_PART_STRING || part->kind == CF_TS_PART_OWNED_STRING) {\n"
            "            part->length = part->value.string->length;\n"
            "        } else if (part->kind == CF_TS_PART_NUMBER) {\n"
            "            part->length = cf_ts_format_number(part->value.number, part->ascii);\n"
            "        } else if (part->kind == CF_TS_PART_BOOLEAN) {\n"
            "            if (part->value.boolean) {\n"
            "                part->ascii[0] = 't'; part->ascii[1] = 'r';\n"
            "                part->ascii[2] = 'u'; part->ascii[3] = 'e';\n"
            "                part->length = 4;\n"
            "            } else {\n"
            "                part->ascii[0] = 'f'; part->ascii[1] = 'a'; part->ascii[2] = 'l';\n"
            "                part->ascii[3] = 's'; part->ascii[4] = 'e';\n"
            "                part->length = 5;\n"
            "            }\n"
            "        } else {\n"
            "            cf_ts_core_part_to_string(part);\n"
            "        }\n"
            "        length += part->length;\n"
            "    }\n"
            "    string = cf_ts_new_string(length);\n"
            "    out = string->text;\n"
            "    for (i = 0; i < count; i++) {\n"
            "        CfTsStringPart *part = &parts[i];\n"
            "        if (part->kind == CF_TS_PART_STRING || part->kind == CF_TS_PART_OWNED_STRING) {\n"
            "            /* Whole words: the padding they carry is overwritten by the\n"
            "             * next part, or is the padding this string needs. */\n"
            "            const uint16_t *text = part->value.string->text;\n"
            "            if (part->length <= 32) {\n"
            "                for (j = 0; j < part->length; j += 4)\n"
            "                    *(uint64_t *)(out + j) = *(const uint64_t *)(text + j);\n"
            "            } else memcpy(out, text, part->length * sizeof(uint16_t));\n"
            "            if (part->kind == CF_TS_PART_OWNED_STRING)\n"
            "                __cf_ts_string_release((CfTsString *)part->value.string);\n"
            "        } else if (part->length) {\n"
            "            for (j = 0; j < part->length; j++)\n"
            "                out[j] = (unsigned char)part->ascii[j];\n"
            "        }\n"
            "        out += part->length;\n"
            "    }\n"
            "    return string;\n"
            "}\n",
    },
    [CF_RT_CAP_TS_ANY_FROM_STRING] = {
        .name       = "cfrt_ts_any_from_string",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript boxed string (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_any_from_string",
        .source =
            "CfTsAny *__cf_ts_any_from_string(CfTsString *string) {\n"
            "    CfTsAny *value = cf_ts_box_alloc();\n"
            "    value->lifetime.refs = 1;\n"
            "    value->tag = CF_TS_STRING;\n"
            "    value->as.string = __cf_ts_string_retain(string);\n"
            "    return value;\n"
            "}\n"
,
    },
    [CF_RT_CAP_TS_ANY_EXPECT_STRING] = {
        .name       = "cfrt_ts_any_expect_string",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript typed boundary: expect a string (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_any_expect_string",
        .source =
            "CfTsString *__cf_ts_any_expect_string(const CfTsAny *value) {\n"
            "    cf_ts_core_expect_tag(value, CF_TS_STRING, \"string\");\n"
            "    return __cf_ts_string_retain(value->as.string);\n"
            "}\n"
,
    },
    [CF_RT_CAP_TS_BOX_OWNED_STRING] = {
        .name       = "cfrt_ts_box_owned_string",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript box an owned string (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "cf_ts_box_owned_string",
        .source =
            "CfTsAny *cf_ts_box_owned_string(CfTsString *string) {\n"
            "    CfTsAny *value = cf_ts_box_alloc();\n"
            "    value->lifetime.refs = 1;\n"
            "    value->tag = CF_TS_STRING;\n"
            "    value->as.string = string;\n"
            "    return value;\n"
            "}\n"
,
    },
    [CF_RT_CAP_TS_ANY_ADD] = {
        .name       = "cfrt_ts_any_add",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "TypeScript addition and concatenation (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_any_add",
        .source =
            "static double cf_ts_core_numeric(const CfTsAny *value) {\n"
            "    if (value->tag == CF_TS_UNDEFINED) return 0.0 / 0.0;\n"
            "    if (value->tag == CF_TS_NULL) return 0;\n"
            "    if (value->tag == CF_TS_BOOLEAN) return value->as.boolean;\n"
            "    if (value->tag == CF_TS_NUMBER) return value->as.number;\n"
            "    abort();\n"
            "}\n"
            "CfTsAny *__cf_ts_any_add(const CfTsAny *left, const CfTsAny *right) {\n"
            "    CfTsStringPart parts[2];\n"
            "    if (left->tag == CF_TS_NUMBER && right->tag == CF_TS_NUMBER)\n"
            "        return __cf_ts_any_from_number(left->as.number + right->as.number);\n"
            "    if (left->tag == CF_TS_BUFFER || right->tag == CF_TS_BUFFER)\n"
            "        cf_ts_core_error(\"use Buffer.toString() before addition\");\n"
            "    if (left->tag == CF_TS_ARRAY || right->tag == CF_TS_ARRAY) {\n"
            "        fprintf(stderr, \"cfabric: TypeScript: array coercion in addition is unsupported\\n\");\n"
            "        exit(1);\n"
            "    }\n"
            "    if (left->tag == CF_TS_STRING || right->tag == CF_TS_STRING ||\n"
            "        left->tag == CF_TS_OBJECT || right->tag == CF_TS_OBJECT) {\n"
            "        parts[0].kind = CF_TS_PART_ANY;\n"
            "        parts[0].value.any = left;\n"
            "        parts[1].kind = CF_TS_PART_ANY;\n"
            "        parts[1].value.any = right;\n"
            "        return cf_ts_box_owned_string(__cf_ts_join_parts(parts, 2));\n"
            "    }\n"
            "    if (left->tag == CF_TS_BIGINT || right->tag == CF_TS_BIGINT)\n"
            "        return __cf_ts_arithmetic(left, right, '+');\n"
            "    return __cf_ts_any_from_number(cf_ts_core_numeric(left) + cf_ts_core_numeric(right));\n"
            "}\n"
,
    },
    [CF_RT_CAP_TS_ANY_EQUAL] = {
        .name       = "cfrt_ts_any_equal",
        .ret_base   = TY_BOOL,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "TypeScript strict equality (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_any_equal",
        .source =
            "bool __cf_ts_any_equal(const CfTsAny *left, const CfTsAny *right) {\n"
            "    if (left->tag != right->tag) return false;\n"
            "    if (left->tag == CF_TS_UNDEFINED || left->tag == CF_TS_NULL) return true;\n"
            "    if (left->tag == CF_TS_BOOLEAN) return left->as.boolean == right->as.boolean;\n"
            "    if (left->tag == CF_TS_NUMBER) return left->as.number == right->as.number;\n"
            "    if (left->tag == CF_TS_BIGINT) {\n"
            "        const CfTsBigInt *a = (const CfTsBigInt *)left, *b = (const CfTsBigInt *)right;\n"
            "        return a->negative == b->negative && a->length == b->length &&\n"
            "               !memcmp(a->words, b->words, a->length * sizeof(uint32_t));\n"
            "    }\n"
            "    if (left->tag == CF_TS_STRING)\n"
            "        return __cf_ts_string_equal(left->as.string, right->as.string);\n"
            "    return left == right;\n"
            "}\n"
,
    },
    [CF_RT_CAP_TS_ANY_GET] = {
        .name       = "cfrt_ts_any_get",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "TypeScript property read, including length (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_any_get",
        .source =
            "static CfTsAny *cf_ts_core_get_property(const CfTsAny *value, const CfTsString *key) {\n"
            "    if (value->tag == CF_TS_OBJECT) {\n"
            "        const CfTsAny *receiver = value;\n"
            "        TsTable *table = ((const TsAggregate *)value)->table;\n"
            "        if (table && key->length == 4 && key->text[0] == 's' && key->text[1] == 'i' &&\n"
            "            key->text[2] == 'z' && key->text[3] == 'e') return cf_ts_table_size(table);\n"
            "        do {\n"
            "            CfTsCollection *object = value->as.collection;\n"
            "            CfTsProperty *field = cf_ts_find_field(object, key);\n"
            "            if (field) return cf_ts_property_value(receiver, field);\n"
            "            value = ((const TsAggregate *)value)->prototype;\n"
            "        } while (value);\n"
            "    } else if (value->tag == CF_TS_ARRAY || value->tag == CF_TS_STRING || value->tag == CF_TS_BUFFER) {\n"
            "        size_t length = value->tag == CF_TS_ARRAY\n"
            "            ? value->as.collection->length\n"
            "            : (value->tag == CF_TS_BUFFER ? value->as.byte_length : value->as.string->length);\n"
            "        if (cf_ts_core_length_key(key))\n"
            "            return __cf_ts_any_from_number((double)length);\n"
            "        {\n"
            "            uint32_t index = cf_ts_core_array_index(key);\n"
            "            if (index != 0xffffffffu && index < length) {\n"
            "                if (value->tag == CF_TS_BUFFER)\n"
            "                    return __cf_ts_any_from_number(((const unsigned char *)(value + 1))[index]);\n"
            "                if (value->tag == CF_TS_ARRAY) {\n"
            "                    CfTsCollection *c = value->as.collection;\n"
            "                    if (c->dense_kind == CF_TS_DENSE_NUMBER)\n"
            "                        return __cf_ts_any_from_number(((const double *)c->dense_data)[index]);\n"
            "                    if (c->dense_kind == CF_TS_DENSE_BOOL) {\n"
            "                        CfTsAny *b = &cf_ts_core_boolean_boxes[((const unsigned char *)c->dense_data)[index] ? 1 : 0];\n"
            "                        b->lifetime.refs = 0; b->tag = CF_TS_BOOLEAN; b->as.boolean = ((const unsigned char *)c->dense_data)[index] != 0;\n"
            "                        return b;\n"
            "                    }\n"
            "                    return cf_ts_slot_own(&c->entries[index]);\n"
            "                }\n"
            "                {\n"
            "                    CfTsString *unit = cf_ts_new_string(1);\n"
            "                    unit->text[0] = value->as.string->text[index];\n"
            "                    return cf_ts_box_owned_string(unit);\n"
            "                }\n"
            "            }\n"
            "        }\n"
            "        if (value->tag == CF_TS_BUFFER) return cf_ts_byte_field(value, key);\n"
            "        if (value->tag == CF_TS_ARRAY && ((const TsAggregate *)value)->prototype)\n"
            "            return cf_ts_core_get_property(((const TsAggregate *)value)->prototype, key);\n"
            "    }\n"
            "    return __cf_ts_any_empty(false);\n"
            "}\n"
            "static void cf_ts_check_receiver(const CfTsAny *value) {\n"
            "    if (value->tag == CF_TS_NULL || value->tag == CF_TS_UNDEFINED)\n"
            "        cf_ts_core_error(\"cannot read a property of null or undefined\");\n"
            "}\n"
            "CfTsAny *__cf_ts_get_name(const CfTsAny *value, const CfTsString *key) {\n"
            "    if (value->tag == CF_TS_OBJECT) {\n"
            "        CfTsCollection *object = value->as.collection;\n"
            "        const TsAggregate *aggregate = (const TsAggregate *)value;\n"
            "        if ((!object->lookup || object->stale) && object->length <= 8 && !aggregate->table) {\n"
            "            size_t i;\n"
            "            bool accessor = false;\n"
            "            for (i = 0; i < object->length; i++) {\n"
            "                CfTsProperty *field = &object->entries[i];\n"
            "                bool same = field->key == key;\n"
            "                if (!same && field->key->length == key->length)\n"
            "                    same = cf_ts_same_words(field->key->text, key->text, key->length);\n"
            "                if (same) {\n"
            "                    if (!(field->flags & CF_TS_ACCESSOR)) return cf_ts_slot_own(field);\n"
            "                    accessor = true;\n"
            "                    break;\n"
            "                }\n"
            "            }\n"
            "            if (!accessor && !aggregate->prototype) return __cf_ts_any_empty(false);\n"
            "        }\n"
            "        if (object->lookup && !object->stale && object->capacity) {\n"
            "            uint64_t hash = cf_ts_text_hash(key);\n"
            "            size_t mask = object->capacity * 2 - 1;\n"
            "            size_t slot = (size_t)hash & mask;\n"
            "            bool accessor = false;\n"
            "            while (object->lookup[slot]) {\n"
            "                CfTsProperty *field = &object->entries[object->lookup[slot] - 1];\n"
            "                bool same = field->key == key;\n"
            "                if (!same && field->key->length == key->length)\n"
            "                    same = cf_ts_same_words(field->key->text, key->text, key->length);\n"
            "                if (same) {\n"
            "                    if (!(field->flags & CF_TS_ACCESSOR)) return cf_ts_slot_own(field);\n"
            "                    accessor = true;\n"
            "                    break;\n"
            "                }\n"
            "                slot = (slot + 1) & mask;\n"
            "            }\n"
            "            if (!accessor && !((const TsAggregate *)value)->prototype && !((const TsAggregate *)value)->table)\n"
            "                return __cf_ts_any_empty(false);\n"
            "        }\n"
            "    }\n"
            "    cf_ts_check_receiver(value);\n"
            "    return cf_ts_core_get_property(value, key);\n"
            "}\n"
            "/* Borrow only plain own properties. No user code may run between\n"
            " * this lookup and the caller's load of the slot. */\n"
            "CfTsProperty *__cf_ts_field_at(const CfTsAny *value, const CfTsString *key, CfTsSite *site) {\n"
            "    if (value->tag != CF_TS_OBJECT || ((const TsAggregate *)value)->table) return 0;\n"
            "    CfTsProperty *field = cf_ts_site_field((CfTsAny *)value, key, site);\n"
            "    return field && !(field->flags & CF_TS_ACCESSOR) ? field : 0;\n"
            "}\n"
            "CfTsAny *__cf_ts_get_name_at(const CfTsAny *value, const CfTsString *key, CfTsSite *site) {\n"
            "    CfTsProperty *field = __cf_ts_field_at(value, key, site);\n"
            "    return field ? cf_ts_slot_own(field) : __cf_ts_get_name(value, key);\n"
            "}\n"
            "/* A computed key can change even when the object shape stays the same.\n"
            " * Only immortal strings may be remembered across calls. */\n"
            "CfTsProperty *__cf_ts_key_field_at(const CfTsAny *value, const CfTsString *key, CfTsKeySite *site) {\n"
            "    if (site->key && site->key != key && (site->key->length != key->length ||\n"
            "        !cf_ts_same_words(site->key->text, key->text, key->length))) {\n"
            "        for (int i = 0; i < CF_TS_SITE_BUCKETS; i++) site->fields.bucket[i].object = (uint64_t)-1;\n"
            "        for (int i = 0; i < CF_TS_SITE_FIXED; i++) site->fields.fixed[i].object = (uint64_t)-1;\n"
            "        site->key = 0;\n"
            "    }\n"
            "    CfTsProperty *field = __cf_ts_field_at(value, key, &site->fields);\n"
            "    if (!key->refs) site->key = key;\n"
            "    else if (field && !field->key->refs) site->key = field->key;\n"
            "    return field;\n"
            "}\n"
            "CfTsAny *__cf_ts_get_key_at(const CfTsAny *value, const CfTsString *key, CfTsKeySite *site) {\n"
            "    CfTsProperty *field = __cf_ts_key_field_at(value, key, site);\n"
            "    return field ? cf_ts_slot_own(field) : __cf_ts_get_name(value, key);\n"
            "}\n"
            "/* Probe a loop invariant without running a getter or following a prototype.\n"
            " * NaN, including an actual NaN field, selects the ordinary loop. */\n"
            "double __cf_ts_own_number(const CfTsAny *value, const CfTsString *key) {\n"
            "    if (value->tag == CF_TS_OBJECT && !((const TsAggregate *)value)->table) {\n"
            "        CfTsProperty *field = cf_ts_find_field(value->as.collection, key);\n"
            "        if (field && field->numeric && !(field->flags & CF_TS_ACCESSOR)) return field->slot.number;\n"
            "    }\n"
            "    return 0.0 / 0.0;\n"
            "}\n"
            "static CfTsAny *cf_ts_get_converted(const CfTsAny *value, CfTsStringPart *part) {\n"
            "    cf_ts_check_receiver(value);\n"
            "    CfTsString *name = __cf_ts_join_parts(part, 1);\n"
            "    CfTsAny *property = cf_ts_core_get_property(value, name);\n"
            "    __cf_ts_string_release(name);\n"
            "    return property;\n"
            "}\n"
            "static CfTsAny *cf_ts_dense_item(const CfTsAny *value, double index) {\n"
            "    if (value->tag == CF_TS_ARRAY && index >= 0 && index < 4294967295.0) {\n"
            "        uint32_t i = (uint32_t)index;\n"
            "        if ((double)i == index && i < value->as.collection->length) {\n"
            "            if (value->as.collection->dense_kind) cf_ts_collection_materialize(value->as.collection);\n"
            "            return cf_ts_slot_own(&value->as.collection->entries[i]);\n"
            "        }\n"
            "    }\n"
            "    return NULL;\n"
            "}\n"
            "static CfTsAny *cf_ts_index_miss(const CfTsAny *value, double index) {\n"
            "    /* Misses can still resolve through a prototype or a named property. */\n"
            "    CfTsStringPart part;\n"
            "    part.kind = CF_TS_PART_NUMBER;\n"
            "    part.value.number = index;\n"
            "    return cf_ts_get_converted(value, &part);\n"
            "}\n"
            "static CfTsAny *cf_ts_dense_item_slow(const CfTsAny *value, double index) {\n"
            "    CfTsAny *item = cf_ts_dense_item(value, index);\n"
            "    return item ? item : cf_ts_index_miss(value, index);\n"
            "}\n"
            "CfTsAny *__cf_ts_get_index(const CfTsAny *value, double index) {\n"
            "    if (value->tag == CF_TS_ARRAY && index >= 0 && index < 4294967295.0) {\n"
            "        uint32_t i = (uint32_t)index;\n"
            "        if ((double)i == index) {\n"
            "            CfTsCollection *collection = value->as.collection;\n"
            "            if (i < collection->length) {\n"
            "                if (collection->dense_kind == CF_TS_DENSE_NUMBER)\n"
            "                    return __cf_ts_any_from_number(((const double *)collection->dense_data)[i]);\n"
            "                if (collection->dense_kind == CF_TS_DENSE_BOOL) {\n"
            "                    CfTsAny *b = &cf_ts_core_boolean_boxes[((const unsigned char *)collection->dense_data)[i] ? 1 : 0];\n"
            "                    b->lifetime.refs = 0; b->tag = CF_TS_BOOLEAN; b->as.boolean = ((const unsigned char *)collection->dense_data)[i] != 0;\n"
            "                    return b;\n"
            "                }\n"
            "                return cf_ts_slot_own(&collection->entries[i]);\n"
            "            }\n"
            "        }\n"
            "    }\n"
            "    return cf_ts_dense_item_slow(value, index);\n"
            "}\n"
            "static double cf_ts_get_number_miss(const CfTsAny *value, double index) {\n"
            "    CfTsAny *item = cf_ts_dense_item_slow(value, index);\n"
            "    double result = item->tag == CF_TS_NUMBER ? item->as.number :\n"
            "        __cf_ts_any_expect_number(item);\n"
            "    __cf_ts_any_release(item);\n"
            "    return result;\n"
            "}\n"
            "double __cf_ts_get_number(const CfTsAny *value, double index) {\n"
            "    if (value->tag == CF_TS_ARRAY && index >= 0 && index < 4294967295.0) {\n"
            "        uint32_t i = (uint32_t)index;\n"
            "        if ((double)i == index) {\n"
            "            CfTsCollection *collection = value->as.collection;\n"
            "            if (i < collection->length) {\n"
            "                if (collection->dense_kind == CF_TS_DENSE_NUMBER)\n"
            "                    return ((const double *)collection->dense_data)[i];\n"
            "                if (collection->dense_kind) cf_ts_collection_materialize(collection);\n"
            "                if (collection->entries[i].numeric) return collection->entries[i].slot.number;\n"
            "                CfTsAny *item = collection->entries[i].slot.box;\n"
            "                if (item->tag == CF_TS_NUMBER) return item->as.number;\n"
            "                cf_ts_core_expect_tag(item, CF_TS_NUMBER, \"number\");\n"
            "            }\n"
            "        }\n"
            "    }\n"
            "    return cf_ts_get_number_miss(value, index);\n"
            "}\n"
            "bool __cf_ts_any_truthy(const CfTsAny *value);\n"
            "static bool cf_ts_get_bool_miss(const CfTsAny *value, double index) {\n"
            "    CfTsAny *item = cf_ts_dense_item_slow(value, index);\n"
            "    bool result = __cf_ts_any_truthy(item);\n"
            "    __cf_ts_any_release(item);\n"
            "    return result;\n"
            "}\n"
            "bool __cf_ts_get_bool(const CfTsAny *value, double index) {\n"
            "    if (value->tag == CF_TS_ARRAY && index >= 0 && index < 4294967295.0) {\n"
            "        uint32_t i = (uint32_t)index;\n"
            "        if ((double)i == index) {\n"
            "            CfTsCollection *collection = value->as.collection;\n"
            "            if (i < collection->length) {\n"
            "                if (collection->dense_kind == CF_TS_DENSE_BOOL)\n"
            "                    return ((const unsigned char *)collection->dense_data)[i] != 0;\n"
            "                if (collection->dense_kind == CF_TS_DENSE_NUMBER)\n"
            "                    return ((const double *)collection->dense_data)[i] != 0.0 &&\n"
            "                           ((const double *)collection->dense_data)[i] == ((const double *)collection->dense_data)[i];\n"
            "                CfTsAny *item = cf_ts_slot_box(collection, &collection->entries[i]);\n"
            "                if (item->tag == CF_TS_BOOLEAN) return item->as.boolean;\n"
            "                return __cf_ts_any_truthy(item);\n"
            "            }\n"
            "        }\n"
            "    }\n"
            "    return cf_ts_get_bool_miss(value, index);\n"
            "}\n"
            "CfTsAny *__cf_ts_any_get(const CfTsAny *value, const CfTsAny *key) {\n"
            "    if (key->tag == CF_TS_STRING) return __cf_ts_get_name(value, key->as.string);\n"
            "    if (key->tag == CF_TS_NUMBER) return __cf_ts_get_index(value, key->as.number);\n"
            "    CfTsStringPart part;\n"
            "    part.kind = CF_TS_PART_ANY;\n"
            "    part.value.any = key;\n"
            "    return cf_ts_get_converted(value, &part);\n"
            "}\n"
            "double __cf_ts_number(const CfTsAny *value);\n"
            "double __cf_ts_get_length_number(const CfTsAny *value, const CfTsString *key) {\n"
            "    CfTsAny *item;\n"
            "    double result;\n"
            "    if (value->tag == CF_TS_ARRAY) return (double)value->as.collection->length;\n"
            "    if (value->tag == CF_TS_STRING) return (double)value->as.string->length;\n"
            "    if (value->tag == CF_TS_BUFFER) return (double)value->as.byte_length;\n"
            "    item = __cf_ts_get_name(value, key);\n"
            "    result = __cf_ts_number(item);\n"
            "    __cf_ts_any_release(item);\n"
            "    return result;\n"
            "}\n"
,
    },
    [CF_RT_CAP_TS_LOG_PARTS] = {
        .name       = "cfrt_ts_log_parts",
        .ret_base   = TY_VOID,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "TypeScript console output of parts (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_log_parts",
        .source =
            "void __cf_ts_log_parts(CfTsStringPart *parts, size_t count) {\n"
            "    TsOutput out;\n"
            "    size_t i, j;\n"
            "    out.used = 0;\n"
            "    out.high = 0;\n"
            "    fflush(0);\n"
            "    for (i = 0; i < count; i++) {\n"
            "        cf_ts_core_part_to_string(&parts[i]);\n"
            "        if (parts[i].kind == CF_TS_PART_STRING || parts[i].kind == CF_TS_PART_OWNED_STRING) {\n"
            "            for (j = 0; j < parts[i].length; j++)\n"
            "                cf_ts_core_put_unit(&out, parts[i].value.string->text[j]);\n"
            "            if (parts[i].kind == CF_TS_PART_OWNED_STRING)\n"
            "                __cf_ts_string_release((CfTsString *)parts[i].value.string);\n"
            "        } else {\n"
            "            for (j = 0; j < parts[i].length; j++)\n"
            "                cf_ts_core_put_unit(&out, (unsigned char)parts[i].ascii[j]);\n"
            "        }\n"
            "    }\n"
            "    cf_ts_core_put_unit(&out, '\\n');\n"
            "    cf_ts_core_flush(&out);\n"
            "}\n"
,
    },
    [CF_RT_CAP_TS_STRING_LOG] = {
        .name       = "cfrt_ts_string_log",
        .ret_base   = TY_VOID,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript console output of one string (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_string_log",
        /* Keep string-only output independent of generic value formatting. */
        .source =
            "void __cf_ts_string_log(const CfTsString *string) {\n"
            "    TsOutput out;\n"
            "    size_t i;\n"
            "    out.used = 0;\n"
            "    out.high = 0;\n"
            "    fflush(0);\n"
            "    for (i = 0; i < string->length; i++) cf_ts_core_put_unit(&out, string->text[i]);\n"
            "    cf_ts_core_put_unit(&out, '\\n');\n"
            "    cf_ts_core_flush(&out);\n"
            "}\n"
,
    },
    [CF_RT_CAP_TS_ARRAY_FILTER_BOOLEAN] = {
        .name       = "cfrt_ts_array_filter_boolean",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript filter array by truthiness (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_array_filter_boolean",
        .source =
            "CfTsAny *__cf_ts_array_filter_boolean(const CfTsAny *array) {\n"
            "    CfTsAny *out;\n"
            "    size_t i;\n"
            "    cf_ts_core_expect_tag(array, CF_TS_ARRAY, \"array\");\n"
            "    if (array->as.collection->dense_kind) cf_ts_collection_materialize(array->as.collection);\n"
            "    out = __cf_ts_any_array();\n"
            "    for (i = 0; i < array->as.collection->length; i++) {\n"
            "        CfTsAny *item = cf_ts_slot_box(array->as.collection, &array->as.collection->entries[i]);\n"
            "        if (__cf_ts_any_truthy(item)) __cf_ts_array_push(out, item);\n"
            "    }\n"
            "    return out;\n"
            "}\n",
    },
    [CF_RT_CAP_TS_STRING_INCLUDES] = {
        .name       = "cfrt_ts_string_includes",
        .ret_base   = TY_BOOL,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "TypeScript UTF-16 substring search (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_string_includes",
        .source     = s_ts_search_unit,
    },
    [CF_RT_CAP_TS_STRING_SLICE] = {
        .name       = "cfrt_ts_string_slice",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32, TY_F64, TY_F64 },
        .param_ptr  = { 1, 0, 0 },
        .nparams    = 3,
        .summary    = "TypeScript UTF-16 slice (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_string_slice",
        .source =
            "static size_t cf_ts_slice_index(double index, size_t length) {\n"
            "    if (index != index || index <= -(double)length) return 0;\n"
            "    if (index >= (double)length) return length;\n"
            "    if (index <= -1) return length - (size_t)(-index);\n"
            "    return index > 0 ? (size_t)index : 0;\n"
            "}\n"
            "static CfTsString *cf_ts_substring(const CfTsString *text, size_t first, size_t last) {\n"
            "    size_t count = first < last ? last - first : 0;\n"
            "    CfTsString *out = cf_ts_new_string(count);\n"
            "    const uint16_t *from = text->text + first;\n"
            "    if (count <= 32) {\n"
            "        size_t i = 0;\n"
            "        for (; i + 4 <= count; i += 4)\n"
            "            *(uint64_t *)(out->text + i) = *(const uint64_t *)(from + i);\n"
            "        if (i < count)\n"
            "            *(uint64_t *)(out->text + i) = *(const uint64_t *)(from + i) & ((1ULL << ((count - i) * 16)) - 1);\n"
            "    } else memcpy(out->text, from, count * sizeof(uint16_t));\n"
            "    return out;\n"
            "}\n"
            "CfTsString *__cf_ts_string_slice(const CfTsString *text, double start, double end) {\n"
            "    return cf_ts_substring(text, cf_ts_slice_index(start, text->length),\n"
            "                           cf_ts_slice_index(end, text->length));\n"
            "}\n"
            "double __cf_ts_string_slice_length(const CfTsString *text, double start, double end) {\n"
            "    size_t first = cf_ts_slice_index(start, text->length);\n"
            "    size_t last = cf_ts_slice_index(end, text->length);\n"
            "    return (double)(first < last ? last - first : 0);\n"
            "}\n",
    },
    [CF_RT_CAP_TS_STRING_TRIM] = {
        .name       = "cfrt_ts_string_trim",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript strip ECMAScript whitespace (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_string_trim",
        .source =
            "static bool cf_ts_trim_space(uint16_t c) {\n"
            "    return (c >= 9 && c <= 13) || c == 32 || c == 0xa0 || c == 0x1680 ||\n"
            "           (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 ||\n"
            "           c == 0x202f || c == 0x205f || c == 0x3000 || c == 0xfeff;\n"
            "}\n"
            "CfTsString *__cf_ts_string_trim(const CfTsString *text) {\n"
            "    size_t first = 0, last = text->length;\n"
            "    while (first < last && cf_ts_trim_space(text->text[first])) first++;\n"
            "    while (first < last && cf_ts_trim_space(text->text[last - 1])) last--;\n"
            "    return cf_ts_substring(text, first, last);\n"
            "}\n",
    },
    [CF_RT_CAP_TS_MATH_EXTREME] = {
        .name       = "cfrt_ts_math_extreme",
        .ret_base   = TY_F64,
        .param_base = { TY_F64, TY_F64, TY_BOOL },
        .nparams    = 3,
        .summary    = "TypeScript two-argument Math.min and Math.max (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_math_extreme",
        .source =
            "double __cf_ts_math_extreme(double a, double b, bool maximum) {\n"
            "    if (a != a) return a;\n"
            "    if (b != b) return b;\n"
            "    if (a == 0 && b == 0) return (1.0 / a > 0) == maximum ? a : b;\n"
            "    return (a > b) == maximum ? a : b;\n"
            "}\n"
            "double fmod(double x, double y);\n"
            "double __cf_ts_remainder(double x, double y) {\n"
            "    if (x >= -9007199254740991.0 && x <= 9007199254740991.0 &&\n"
            "        y >= -9007199254740991.0 && y <= 9007199254740991.0) {\n"
            "        long long a = (long long)x, b = (long long)y;\n"
            "        if ((double)a == x && (double)b == y && b != 0) {\n"
            "            double r = (double)(a % b);\n"
            "            if (r == 0 && 1.0 / x < 0) r = -0.0;\n"
            "            return r;\n"
            "        }\n"
            "    }\n"
            "    return fmod(x, y);\n"
            "}\n",
    },
    [CF_RT_CAP_TS_TYPEOF] = {
        .name       = "cfrt_ts_typeof",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript typeof (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_typeof",
        .source =
            "CfTsString *__cf_ts_typeof(const CfTsAny *value) {\n"
            "    const char *name = \"object\";\n"
            "    if (value->tag == CF_TS_OBJECT && ((TsAggregate *)value)->callback) name = \"function\";\n"
            "    size_t n = 0, i;\n"
            "    CfTsString *out;\n"
            "    if (value->tag == CF_TS_UNDEFINED) name = \"undefined\";\n"
            "    if (value->tag == CF_TS_BOOLEAN) name = \"boolean\";\n"
            "    if (value->tag == CF_TS_NUMBER) name = \"number\";\n"
            "    if (value->tag == CF_TS_BIGINT) name = \"bigint\";\n"
            "    if (value->tag == CF_TS_STRING) name = \"string\";\n"
            "    while (name[n]) n++;\n"
            "    out = cf_ts_new_string(n);\n"
            "    for (i = 0; i < n; i++) out->text[i] = name[i];\n"
            "    return out;\n"
            "}\n",
    },
    [CF_RT_CAP_TS_NULLISH] = {
        .name       = "cfrt_ts_nullish",
        .ret_base   = TY_BOOL,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript null or undefined check (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_nullish",
        .source =
            "bool __cf_ts_nullish(const CfTsAny *value) {\n"
            "    return value->tag == CF_TS_NULL || value->tag == CF_TS_UNDEFINED;\n"
            "}\n",
    },
    [CF_RT_CAP_TS_ARRAY_JOIN] = {
        .name       = "cfrt_ts_array_join",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "TypeScript join flat array values (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_array_join",
        .source =
            "CfTsString *__cf_ts_array_join(const CfTsAny *array, const CfTsString *separator) {\n"
            "    size_t i, n, used = 0;\n"
            "    CfTsStringPart *parts;\n"
            "    CfTsString *text;\n"
            "    cf_ts_core_expect_tag(array, CF_TS_ARRAY, \"array\");\n"
            "    if (array->as.collection->dense_kind) cf_ts_collection_materialize(array->as.collection);\n"
            "    n = array->as.collection->length;\n"
            "    if (!n) return cf_ts_new_string(0);\n"
            "    /* Recursive arrays contribute an empty field to join. */\n"
            "    static const CfTsAny *joining[256];\n"
            "    static size_t depth;\n"
            "    for (i = 0; i < depth; i++) if (joining[i] == array) return cf_ts_new_string(0);\n"
            "    if (depth == 256) cf_ts_core_error(\"array nesting exceeds join limit\");\n"
            "    joining[depth++] = array;\n"
            "    if (n > (size_t)-1 / (2 * sizeof(CfTsStringPart))) abort();\n"
            "    parts = malloc(2 * n * sizeof(CfTsStringPart));\n"
            "    if (!parts) abort();\n"
            "    for (i = 0; i < n; i++) {\n"
            "        const CfTsAny *entry = cf_ts_slot_box(array->as.collection, &array->as.collection->entries[i]);\n"
            "        if (i) {\n"
            "            parts[used].kind = CF_TS_PART_STRING;\n"
            "            parts[used++].value.string = separator;\n"
            "        }\n"
            "        if (!__cf_ts_nullish(entry)) {\n"
            "            parts[used].kind = CF_TS_PART_ANY;\n"
            "            parts[used++].value.any = entry;\n"
            "        }\n"
            "    }\n"
            "    text = __cf_ts_join_parts(parts, used);\n"
            "    depth--;\n"
            "    free(parts);\n"
            "    return text;\n"
            "}\n",
    },
    [CF_RT_CAP_TS_THROW_ERROR] = {
        .name       = "cfrt_ts_throw_error",
        .ret_base   = TY_VOID,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript exception propagation and uncaught errors (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_throw_error",
        .source     = s_ts_error_unit,
    },
    [CF_RT_CAP_TS_FS] = {
        .name       = "cfrt_ts_fs",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript node:fs, node:path, node:os, node:child_process, node:crypto, node:util and Buffer (CORE, TS runtime)",
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_fs_read",
        .source     = s_ts_node_unit,
    },
    [CF_RT_CAP_TS_BIGINT] = {
        .name       = "cfrt_ts_bigint",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript arbitrary-precision integers (CORE, TS runtime)",
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_bigint",
        .source     = s_ts_bigint_unit,
    },
    [CF_RT_CAP_TS_JSON] = {
        .name       = "cfrt_ts_json",
        .ret_base   = TY_U32,
        .ret_ptr    = 1,
        .param_base = { TY_U32 },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "TypeScript JSON.parse and JSON.stringify (CORE, TS runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_TS,
        .symbol     = "__cf_ts_json_parse",
        .source     = s_ts_json_unit,
    },
    /* A unit defines more than one entry point; the source hangs off one entry
     * so it is included once, and the others exist for --rt-list and for the
     * prototype a C program is registered against. */
    [CF_RT_CAP_LISP_INIT] = {
        .name       = "cfrt_lisp_init",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "Lisp: reset a caller-owned cell heap (CORE, Lisp runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_LISP,
    },
    [CF_RT_CAP_LISP_EVAL] = {
        .name       = "cfrt_lisp_eval",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_VOID },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "Lisp: read and evaluate one form in the heap (CORE, Lisp runtime)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_LISP,
        .source     = s_lisp_unit,
    },
    [CF_RT_CAP_LISP_TO_INT] = {
        .name       = "cfrt_lisp_to_int",
        .ret_base   = TY_I32,
        .param_base = { TY_U32 },
        .nparams    = 1,
        .summary    = "Lisp: decode a fixnum result, 0 for any other value (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_LISP,
    },
    [CF_RT_CAP_LISP_PRINT] = {
        .name       = "cfrt_lisp_print",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32, TY_VOID, TY_U32 },
        .param_ptr  = { 1, 0, 1, 0 },
        .nparams    = 4,
        .summary    = "Lisp: format a value into a buffer, returning its length (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_LISP,
    },
    [CF_RT_CAP_LISP_VM] = {
        .name       = "cfrt_lisp_vm",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "Lisp: evaluate a bytecode program, as netlist (LOWERED)",
        .verilog_ok = true,
        .kind       = CF_RT_KIND_LOWERED,
        .group      = CF_RT_GROUP_LISP,
        .source     = s_lisp_vm_unit,
    },
    [CF_RT_CAP_LISP_VM_CAPTURE] = {
        .name       = "cfrt_lisp_vm_capture",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "Lisp: evaluate bytecode that closes over frames (LOWERED, tagged)",
        .verilog_ok = true,
        .kind       = CF_RT_KIND_LOWERED,
        .group      = CF_RT_GROUP_LISP,
        .source     = s_lisp_vm_capture_unit,
    },
    [CF_RT_CAP_LISP_CAPTURES] = {
        .name       = "cfrt_lisp_captures",
        .ret_base   = TY_U32,
        .param_base = { 0 },
        .nparams    = 0,
        .summary    = "Lisp: whether the last compile needs the capture VM (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_LISP,
    },
    [CF_RT_CAP_SCHED_NEXT] = {
        .name       = "cfrt_sched_next",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 0, 0 },
        .nparams    = 2,
        .summary    = "Scheduler: the next ready actor, round-robin (LOWERED)",
        .verilog_ok = true,
        .kind       = CF_RT_KIND_LOWERED,
        .group      = CF_RT_GROUP_C,
        .source     = s_sched_unit,
    },
    [CF_RT_CAP_ACTOR_NEXT] = {
        .name       = "cfrt_actor_next",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_U32 },
        .param_ptr  = { 0, 0 },
        .nparams    = 2,
        .summary    = "Actor scheduler: next ready actor, round-robin (LOWERED)",
        .verilog_ok = true,
        .kind       = CF_RT_KIND_LOWERED,
        .group      = CF_RT_GROUP_C,
        .source     = s_sched_unit,
    },
    [CF_RT_CAP_LISP_COMPILE] = {
        .name       = "cfrt_lisp_compile",
        .ret_base   = TY_U32,
        .param_base = { TY_U32, TY_VOID, TY_U32, TY_U32 },
        .param_ptr  = { 1, 1, 1, 0 },
        .nparams    = 4,
        .summary    = "Lisp: read a form and emit bytecode for cfrt_lisp_vm (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_LISP,
    },
    [CF_RT_CAP_GC_INIT] = {
        .name       = "cfrt_gc_init",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .nparams    = 0,
        .summary    = "GC: create a tracing heap (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_GC,
        .source     = s_gc_core_unit,
    },
    [CF_RT_CAP_GC_SET_TRACE] = {
        .name       = "cfrt_gc_set_trace",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_VOID, TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1, 1, 1 },
        .nparams    = 4,
        .summary    = "GC: install trace/cleanup callbacks (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_GC,
    },
    [CF_RT_CAP_GC_SET_ROOT] = {
        .name       = "cfrt_gc_set_root",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1, 1 },
        .nparams    = 3,
        .summary    = "GC: install root-scan callback (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_GC,
    },
    [CF_RT_CAP_GC_SET_STRESS] = {
        .name       = "cfrt_gc_set_stress",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_U32 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "GC: collect before every allocation when enabled (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_GC,
    },
    [CF_RT_CAP_GC_ALLOC] = {
        .name       = "cfrt_gc_alloc",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_U64, TY_U32 },
        .param_ptr  = { 1, 0, 0 },
        .nparams    = 3,
        .summary    = "GC: allocate a traced payload object (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_GC,
    },
    [CF_RT_CAP_GC_MARK] = {
        .name       = "cfrt_gc_mark",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "GC: mark a payload object from a hook (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_GC,
    },
    [CF_RT_CAP_GC_COLLECT] = {
        .name       = "cfrt_gc_collect",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "GC: run a full collection (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_GC,
    },
    [CF_RT_CAP_GC_SET_THRESHOLD] = {
        .name       = "cfrt_gc_set_threshold",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "GC: set collection byte threshold (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_GC,
    },
    [CF_RT_CAP_GC_DESTROY] = {
        .name       = "cfrt_gc_destroy",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "GC: destroy heap and free all allocations (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_GC,
    },
    [CF_RT_CAP_FIBER_CREATE] = {
        .name       = "cfrt_fiber_create",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_VOID, TY_U64 },
        .param_ptr  = { 1, 1, 0 },
        .nparams    = 3,
        .summary    = "Fiber: create a stack/context (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_FIBER,
        .source     = s_fiber_core_unit,
    },
    [CF_RT_CAP_FIBER_RESUME] = {
        .name       = "cfrt_fiber_resume",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "Fiber: resume a suspended fiber (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_FIBER,
    },
    [CF_RT_CAP_FIBER_YIELD] = {
        .name       = "cfrt_fiber_yield",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Fiber: yield back to the resumer (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_FIBER,
    },
    [CF_RT_CAP_FIBER_SWITCH] = {
        .name       = "cfrt_fiber_switch",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "Fiber: symmetric switch to a fiber or main (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_FIBER,
    },
    [CF_RT_CAP_FIBER_SWITCH_FN] = {
        .name       = "cfrt_fiber_switch_fn",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .nparams    = 0,
        .summary    = "Fiber: return direct fast-switch function pointer (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_FIBER,
    },
    [CF_RT_CAP_FIBER_DONE] = {
        .name       = "cfrt_fiber_done",
        .ret_base   = TY_U32,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Fiber: whether a fiber has completed (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_FIBER,
    },
    [CF_RT_CAP_FIBER_FREE] = {
        .name       = "cfrt_fiber_free",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Fiber: release a fiber's stack/context (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_FIBER,
    },
    [CF_RT_CAP_WREN_BIND] = {
        .name       = "cfrt_wren_bind",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Wren: bind auxiliary runtime hook table (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_WREN,
        .source     = s_wren_aux_core_unit,
    },
    [CF_RT_CAP_WREN_SEQ_TO_LIST] = {
        .name       = "cfrt_wren_seq_to_list",
        .ret_base   = TY_U64,
        .param_base = { TY_U64 },
        .param_ptr  = { 0 },
        .nparams    = 1,
        .summary    = "Wren: materialize sequence into a list (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_WREN,
    },
    [CF_RT_CAP_WREN_SEQ_EACH] = {
        .name       = "cfrt_wren_seq_each",
        .ret_base   = TY_U64,
        .param_base = { TY_U64, TY_U64 },
        .param_ptr  = { 0, 0 },
        .nparams    = 2,
        .summary    = "Wren: Sequence.each helper (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_WREN,
    },
    [CF_RT_CAP_WREN_SEQ_ALL] = {
        .name       = "cfrt_wren_seq_all",
        .ret_base   = TY_U64,
        .param_base = { TY_U64, TY_U64 },
        .param_ptr  = { 0, 0 },
        .nparams    = 2,
        .summary    = "Wren: Sequence.all helper (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_WREN,
    },
    [CF_RT_CAP_WREN_SEQ_ANY] = {
        .name       = "cfrt_wren_seq_any",
        .ret_base   = TY_U64,
        .param_base = { TY_U64, TY_U64 },
        .param_ptr  = { 0, 0 },
        .nparams    = 2,
        .summary    = "Wren: Sequence.any helper (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_WREN,
    },
    [CF_RT_CAP_WREN_SEQ_COUNT_ALL] = {
        .name       = "cfrt_wren_seq_count_all",
        .ret_base   = TY_I32,
        .param_base = { TY_U64 },
        .param_ptr  = { 0 },
        .nparams    = 1,
        .summary    = "Wren: Sequence.count helper (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_WREN,
    },
    [CF_RT_CAP_WREN_SEQ_COUNT_FN] = {
        .name       = "cfrt_wren_seq_count_fn",
        .ret_base   = TY_I32,
        .param_base = { TY_U64, TY_U64 },
        .param_ptr  = { 0, 0 },
        .nparams    = 2,
        .summary    = "Wren: Sequence.count(fn) helper (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_WREN,
    },
    [CF_RT_CAP_WREN_SEQ_CONTAINS] = {
        .name       = "cfrt_wren_seq_contains",
        .ret_base   = TY_I32,
        .param_base = { TY_U64, TY_U64 },
        .param_ptr  = { 0, 0 },
        .nparams    = 2,
        .summary    = "Wren: Sequence.contains helper (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_WREN,
    },
    [CF_RT_CAP_WREN_SEQ_REDUCE1] = {
        .name       = "cfrt_wren_seq_reduce1",
        .ret_base   = TY_U64,
        .param_base = { TY_U64, TY_U64 },
        .param_ptr  = { 0, 0 },
        .nparams    = 2,
        .summary    = "Wren: Sequence.reduce(fn) helper (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_WREN,
    },
    [CF_RT_CAP_WREN_SEQ_REDUCE2] = {
        .name       = "cfrt_wren_seq_reduce2",
        .ret_base   = TY_U64,
        .param_base = { TY_U64, TY_U64, TY_U64 },
        .param_ptr  = { 0, 0, 0 },
        .nparams    = 3,
        .summary    = "Wren: Sequence.reduce(seed, fn) helper (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_WREN,
    },
    [CF_RT_CAP_WREN_SEQ_JOIN] = {
        .name       = "cfrt_wren_seq_join",
        .ret_base   = TY_U64,
        .param_base = { TY_U64, TY_U64 },
        .param_ptr  = { 0, 0 },
        .nparams    = 2,
        .summary    = "Wren: Sequence.join helper (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_WREN,
    },
    [CF_RT_CAP_WREN_STR_SPLIT] = {
        .name       = "cfrt_wren_str_split",
        .ret_base   = TY_U64,
        .param_base = { TY_U64, TY_U64 },
        .param_ptr  = { 0, 0 },
        .nparams    = 2,
        .summary    = "Wren: String.split helper (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_WREN,
    },
    [CF_RT_CAP_WREN_STR_REPLACE] = {
        .name       = "cfrt_wren_str_replace",
        .ret_base   = TY_U64,
        .param_base = { TY_U64, TY_U64, TY_U64 },
        .param_ptr  = { 0, 0, 0 },
        .nparams    = 3,
        .summary    = "Wren: String.replace helper (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_WREN,
    },
    [CF_RT_CAP_WREN_STR_TRIM] = {
        .name       = "cfrt_wren_str_trim",
        .ret_base   = TY_U64,
        .param_base = { TY_U64, TY_VOID, TY_U64, TY_I32 },
        .param_ptr  = { 0, 1, 0, 0 },
        .nparams    = 4,
        .summary    = "Wren: String.trim helper (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_WREN,
    },
    [CF_RT_CAP_WREN_LIST_SORT] = {
        .name       = "cfrt_wren_list_sort",
        .ret_base   = TY_VOID,
        .param_base = { TY_U64, TY_U64 },
        .param_ptr  = { 0, 0 },
        .nparams    = 2,
        .summary    = "Wren: List.sort helper (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_WREN,
    },
    [CF_RT_CAP_MAP_CREATE] = {
        .name       = "cfrt_omap_create",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_U64, TY_U64, TY_VOID, TY_VOID },
        .param_ptr  = { 0, 0, 1, 1 },
        .nparams    = 4,
        .summary    = "Map: create an insertion-ordered byte-cell map (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_MAP,
        .source     = s_map_core_unit,
    },
    [CF_RT_CAP_MAP_FREE] = {
        .name       = "cfrt_omap_free",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Map: free an ordered map (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_MAP,
    },
    [CF_RT_CAP_MAP_GET] = {
        .name       = "cfrt_omap_get",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "Map: look up a key and return its value cell (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_MAP,
    },
    [CF_RT_CAP_MAP_SET] = {
        .name       = "cfrt_omap_set",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1, 1 },
        .nparams    = 3,
        .summary    = "Map: insert or update a key/value cell pair (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_MAP,
    },
    [CF_RT_CAP_MAP_COUNT] = {
        .name       = "cfrt_omap_count",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Map: number of entries (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_MAP,
    },
    [CF_RT_CAP_MAP_KEY_AT] = {
        .name       = "cfrt_omap_key_at",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "Map: key cell by insertion index (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_MAP,
    },
    [CF_RT_CAP_MAP_VAL_AT] = {
        .name       = "cfrt_omap_val_at",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "Map: value cell by insertion index (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_MAP,
    },
    [CF_RT_CAP_OMAP_U64_CREATE] = {
        .name       = "cfrt_omap_u64_create",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .nparams    = 0,
        .summary    = "Map: create an ordered u64->u64 map (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_MAP,
    },
    [CF_RT_CAP_Q_ALLOC] = {
        .name       = "cfrt_q_alloc",
        .ret_base   = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_I64 }, .param_ptr = { 0 }, .nparams = 1,
        .summary    = "Qubits: allocate an n-qubit statevector, NULL past 24 (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
        .source     = s_q_core_unit,
    },
    [CF_RT_CAP_Q_FREE] = {
        .name       = "cfrt_q_free",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary    = "Qubits: release a statevector handle (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_GATE1] = {
        .name       = "cfrt_q_gate1",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_I64, TY_F64 },
        .param_ptr  = { 1, 0, 0, 0 }, .nparams = 4,
        .summary    = "Qubits: 1-qubit gate (H X Y Z S T Rx Ry Rz P), code + theta (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_U3] = {
        .name       = "cfrt_q_u3",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_F64, TY_F64, TY_F64 },
        .param_ptr  = { 1, 0, 0, 0, 0 }, .nparams = 5,
        .summary    = "Qubits: U3(theta, phi, lambda) single-qubit gate (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_GATE2] = {
        .name       = "cfrt_q_gate2",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_I64, TY_I64, TY_F64 },
        .param_ptr  = { 1, 0, 0, 0, 0 }, .nparams = 5,
        .summary    = "Qubits: 2-qubit gate (CX CZ CY SWAP CRz CP CH CRy CRx), code + theta (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_GATE3] = {
        .name       = "cfrt_q_gate3",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_I64, TY_I64, TY_I64 },
        .param_ptr  = { 1, 0, 0, 0, 0 }, .nparams = 5,
        .summary    = "Qubits: 3-qubit gate (CCX CSWAP) (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_CGATE] = {
        .name       = "cfrt_q_cgate",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_I64, TY_I64, TY_F64 },
        .param_ptr  = { 1, 0, 0, 0, 0 }, .nparams = 5,
        .summary    = "Qubits: 1-qubit gate code on target when all mask bits are 1 (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_PHASE_MASK] = {
        .name       = "cfrt_q_phase_mask",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_F64 },
        .param_ptr  = { 1, 0, 0 }, .nparams = 3,
        .summary    = "Qubits: apply e^{i theta} where all mask bits are 1 (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_MEASURE] = {
        .name       = "cfrt_q_measure",
        .ret_base   = TY_I64,
        .param_base = { TY_VOID, TY_I64 }, .param_ptr = { 1, 0 }, .nparams = 2,
        .summary    = "Qubits: sample qubit, collapse and renormalize, returns 0/1 (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_RESET] = {
        .name       = "cfrt_q_reset",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64 }, .param_ptr = { 1, 0 }, .nparams = 2,
        .summary    = "Qubits: measure and flip a qubit back to |0> (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_PROB] = {
        .name       = "cfrt_q_prob",
        .ret_base   = TY_F64,
        .param_base = { TY_VOID, TY_I64 }, .param_ptr = { 1, 0 }, .nparams = 2,
        .summary    = "Qubits: marginal probability P(qubit == 1) (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_RE] = {
        .name       = "cfrt_q_re",
        .ret_base   = TY_F64,
        .param_base = { TY_VOID, TY_I64 }, .param_ptr = { 1, 0 }, .nparams = 2,
        .summary    = "Qubits: real part of amplitude at basis index (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_IM] = {
        .name       = "cfrt_q_im",
        .ret_base   = TY_F64,
        .param_base = { TY_VOID, TY_I64 }, .param_ptr = { 1, 0 }, .nparams = 2,
        .summary    = "Qubits: imaginary part of amplitude at basis index (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_SAMPLE] = {
        .name       = "cfrt_q_sample",
        .ret_base   = TY_I64,
        .param_base = { TY_VOID, TY_I64 }, .param_ptr = { 1, 0 }, .nparams = 2,
        .summary    = "Qubits: sample all qubits in mask (result bits in place) (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_BITFLIP] = {
        .name       = "cfrt_q_bitflip",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_F64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary    = "Qubits: stochastic bit-flip (X) channel with probability p (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_PHASEFLIP] = {
        .name       = "cfrt_q_phaseflip",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_F64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary    = "Qubits: stochastic phase-flip (Z) channel with probability p (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_DEPOLARIZE] = {
        .name       = "cfrt_q_depolarize",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_F64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary    = "Qubits: stochastic 1-qubit depolarizing channel, X/Y/Z each p/3 (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_Q_SEED] = {
        .name       = "cfrt_q_seed",
        .ret_base   = TY_VOID,
        .param_base = { TY_U64 }, .param_ptr = { 0 }, .nparams = 1,
        .summary    = "Qubits: seed the measurement PRNG (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_Q,
    },
    [CF_RT_CAP_DM_ALLOC] = {
        .name       = "cfrt_dm_alloc",
        .ret_base   = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_I64 }, .param_ptr = { 0 }, .nparams = 1,
        .summary    = "Density matrix: allocate an n-qubit mixed state, NULL past 10 (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
        .source     = s_qdm_core_unit,
    },
    [CF_RT_CAP_DM_FREE] = {
        .name       = "cfrt_dm_free",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary    = "Density matrix: release a handle (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_GATE1] = {
        .name       = "cfrt_dm_gate1",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_I64, TY_F64 },
        .param_ptr  = { 1, 0, 0, 0 }, .nparams = 4,
        .summary    = "Density matrix: 1-qubit gate by code (H X Y Z S T Rx Ry Rz P) (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_U3] = {
        .name       = "cfrt_dm_u3",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_F64, TY_F64, TY_F64 },
        .param_ptr  = { 1, 0, 0, 0, 0 }, .nparams = 5,
        .summary    = "Density matrix: U3(theta, phi, lambda) (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_GATE2] = {
        .name       = "cfrt_dm_gate2",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_I64, TY_I64, TY_F64 },
        .param_ptr  = { 1, 0, 0, 0, 0 }, .nparams = 5,
        .summary    = "Density matrix: 2-qubit gate (CX CZ CY SWAP CRz CP CH CRy CRx) (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_BITFLIP] = {
        .name       = "cfrt_dm_bitflip",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_F64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary    = "Density matrix: exact bit-flip channel with probability p (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_PHASEFLIP] = {
        .name       = "cfrt_dm_phaseflip",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_F64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary    = "Density matrix: exact phase-flip channel with probability p (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_DEPOLARIZE] = {
        .name       = "cfrt_dm_depolarize",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_F64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary    = "Density matrix: exact 1-qubit depolarizing channel (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_PROB] = {
        .name       = "cfrt_dm_prob",
        .ret_base   = TY_F64,
        .param_base = { TY_VOID, TY_I64 }, .param_ptr = { 1, 0 }, .nparams = 2,
        .summary    = "Density matrix: P(qubit == 1) from the diagonal (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_PROB_INDEX] = {
        .name       = "cfrt_dm_prob_index",
        .ret_base   = TY_F64,
        .param_base = { TY_VOID, TY_I64 }, .param_ptr = { 1, 0 }, .nparams = 2,
        .summary    = "Density matrix: diagonal population of basis state i (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_PURITY] = {
        .name       = "cfrt_dm_purity",
        .ret_base   = TY_F64,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary    = "Density matrix: purity Tr(rho^2) (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_SEED] = {
        .name       = "cfrt_dm_seed",
        .ret_base   = TY_VOID,
        .param_base = { TY_U64 }, .param_ptr = { 0 }, .nparams = 1,
        .summary    = "Density matrix: seed the measurement PRNG (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_CGATE] = {
        .name       = "cfrt_dm_cgate",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_I64, TY_I64, TY_F64 },
        .param_ptr  = { 1, 0, 0, 0, 0 }, .nparams = 5,
        .summary    = "Density matrix: 1-qubit gate on target when all mask bits are 1 (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_PHASE_MASK] = {
        .name       = "cfrt_dm_phase_mask",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_F64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary    = "Density matrix: phase unitary e^{i theta} on masked subspace (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_GATE3] = {
        .name       = "cfrt_dm_gate3",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_I64, TY_I64, TY_I64 },
        .param_ptr  = { 1, 0, 0, 0, 0 }, .nparams = 5,
        .summary    = "Density matrix: 3-qubit gate (0 CCX, 1 CSWAP) (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_RESET] = {
        .name       = "cfrt_dm_reset",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64 }, .param_ptr = { 1, 0 }, .nparams = 2,
        .summary    = "Density matrix: trace out qubit and re-prepare |0> (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_AMPLITUDE_DAMP] = {
        .name       = "cfrt_dm_amplitude_damp",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_F64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary    = "Density matrix: amplitude-damping channel with rate gamma (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_MEASURE] = {
        .name       = "cfrt_dm_measure",
        .ret_base   = TY_I64,
        .param_base = { TY_VOID, TY_I64 }, .param_ptr = { 1, 0 }, .nparams = 2,
        .summary    = "Density matrix: projective Z measurement, sample and collapse (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_RE] = {
        .name       = "cfrt_dm_re",
        .ret_base   = TY_F64,
        .param_base = { TY_VOID, TY_I64, TY_I64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary    = "Density matrix: real part of rho[i][j] (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_IM] = {
        .name       = "cfrt_dm_im",
        .ret_base   = TY_F64,
        .param_base = { TY_VOID, TY_I64, TY_I64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary    = "Density matrix: imaginary part of rho[i][j] (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_DM_LINEAR_ENTROPY] = {
        .name       = "cfrt_dm_linear_entropy",
        .ret_base   = TY_F64,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary    = "Density matrix: linear entropy 1 - Tr(rho^2) (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_QDM,
    },
    [CF_RT_CAP_ST_ALLOC] = {
        .name       = "cfrt_st_alloc",
        .ret_base   = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_I64 }, .param_ptr = { 0 }, .nparams = 1,
        .summary    = "Stabilizer: allocate n Clifford qubits (1..1024), NULL otherwise (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STAB,
        .source     = s_stab_core_unit,
    },
    [CF_RT_CAP_ST_FREE] = {
        .name       = "cfrt_st_free",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary    = "Stabilizer: release a handle (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STAB,
    },
    [CF_RT_CAP_ST_SEED] = {
        .name       = "cfrt_st_seed",
        .ret_base   = TY_VOID,
        .param_base = { TY_U64 }, .param_ptr = { 0 }, .nparams = 1,
        .summary    = "Stabilizer: seed the measurement PRNG (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STAB,
    },
    [CF_RT_CAP_ST_GATE1] = {
        .name       = "cfrt_st_gate1",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_I64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary    = "Stabilizer: Clifford 1-qubit gate (0 H, 1 X, 2 Y, 3 Z, 4 S, 5 SDG) (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STAB,
    },
    [CF_RT_CAP_ST_GATE2] = {
        .name       = "cfrt_st_gate2",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64, TY_I64, TY_I64 },
        .param_ptr  = { 1, 0, 0, 0 }, .nparams = 4,
        .summary    = "Stabilizer: Clifford 2-qubit gate (0 CX, 1 CZ, 2 SWAP, 3 CY) (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STAB,
    },
    [CF_RT_CAP_ST_MEASURE] = {
        .name       = "cfrt_st_measure",
        .ret_base   = TY_I64,
        .param_base = { TY_VOID, TY_I64, TY_I64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary    = "Stabilizer: measure qubit in basis (0 Z, 1 X, 2 Y), collapse (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STAB,
    },
    [CF_RT_CAP_ST_PROB] = {
        .name       = "cfrt_st_prob",
        .ret_base   = TY_F64,
        .param_base = { TY_VOID, TY_I64 }, .param_ptr = { 1, 0 }, .nparams = 2,
        .summary    = "Stabilizer: P(qubit == 1) = 0, 0.5 or 1 without collapse (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STAB,
    },
    [CF_RT_CAP_ST_CLONE] = {
        .name       = "cfrt_st_clone",
        .ret_base   = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary    = "Stabilizer: copy a handle (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STAB,
    },
    [CF_RT_CAP_ST_RESET] = {
        .name       = "cfrt_st_reset",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I64 }, .param_ptr = { 1, 0 }, .nparams = 2,
        .summary    = "Stabilizer: measure Z and flip back to |0> (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STAB,
    },
    [CF_RT_CAP_ST_SAMPLE] = {
        .name       = "cfrt_st_sample",
        .ret_base   = TY_I64,
        .param_base = { TY_VOID, TY_I64 }, .param_ptr = { 1, 0 }, .nparams = 2,
        .summary    = "Stabilizer: sample qubits 0..62 without modifying the state (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STAB,
    },
    [CF_RT_CAP_ST_EXPECT] = {
        .name       = "cfrt_st_expect",
        .ret_base   = TY_I64,
        .param_base = { TY_VOID, TY_U64, TY_U64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary    = "Stabilizer: Pauli expectation on qubits 0..63 (+1/-1/0) (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STAB,
    },
    [CF_RT_CAP_UTF8_COUNT] = {
        .name       = "cfrt_utf8_count",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "String: count UTF-8 code points (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STR,
        .source     = s_utf8_core_unit,
    },
    [CF_RT_CAP_UTF8_DECODE_LEN] = {
        .name       = "cfrt_utf8_decode_len",
        .ret_base   = TY_U64,
        .param_base = { TY_U8 },
        .param_ptr  = { 0 },
        .nparams    = 1,
        .summary    = "String: UTF-8 sequence byte length for a lead byte (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STR,
    },
    [CF_RT_CAP_UTF8_DECODE] = {
        .name       = "cfrt_utf8_decode",
        .ret_base   = TY_I32,
        .param_base = { TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "String: decode one UTF-8 code point, -1 if invalid (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STR,
    },
    [CF_RT_CAP_UTF8_ENCODE_LEN] = {
        .name       = "cfrt_utf8_encode_len",
        .ret_base   = TY_U64,
        .param_base = { TY_I32 },
        .param_ptr  = { 0 },
        .nparams    = 1,
        .summary    = "String: encoded UTF-8 byte length for a code point (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STR,
    },
    [CF_RT_CAP_UTF8_ENCODE] = {
        .name       = "cfrt_utf8_encode",
        .ret_base   = TY_U64,
        .param_base = { TY_I32, TY_VOID },
        .param_ptr  = { 0, 1 },
        .nparams    = 2,
        .summary    = "String: encode one UTF-8 code point (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STR,
    },
    [CF_RT_CAP_UTF8_CP_TO_BYTE] = {
        .name       = "cfrt_utf8_cp_to_byte",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID, TY_U64, TY_U64 },
        .param_ptr  = { 1, 0, 0 },
        .nparams    = 3,
        .summary    = "String: byte offset of a code-point index (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STR,
    },
    [CF_RT_CAP_STR_HASH] = {
        .name       = "cfrt_str_hash",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "String: FNV-1a hash of bytes (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STR,
    },
    [CF_RT_CAP_STR_FIND] = {
        .name       = "cfrt_str_find",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID, TY_U64, TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0, 1, 0 },
        .nparams    = 4,
        .summary    = "String: byte-substring search returning offset (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STR,
    },
    [CF_RT_CAP_STR_CONTAINS] = {
        .name       = "cfrt_str_contains",
        .ret_base   = TY_U32,
        .param_base = { TY_VOID, TY_U64, TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0, 1, 0 },
        .nparams    = 4,
        .summary    = "String: byte-substring search (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_STR,
    },
    [CF_RT_CAP_IC_GET] = {
        .name       = "cfrt_ic_get",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_U64, TY_U64, TY_VOID },
        .param_ptr  = { 1, 0, 0, 1 },
        .nparams    = 4,
        .summary    = "Inline cache: lookup or resolve a key pair (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_IC,
        .source     = s_ic_core_unit,
    },
    [CF_RT_CAP_IC_CLEAR] = {
        .name       = "cfrt_ic_clear",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Inline cache: invalidate an entry (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_IC,
    },
    [CF_RT_CAP_EXC_CREATE] = {
        .name       = "cfrt_exc_create",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .nparams    = 0,
        .summary    = "Exception stack: allocate frame stack (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_EXC,
        .source     = s_exc_core_unit,
    },
    [CF_RT_CAP_EXC_FREE] = {
        .name       = "cfrt_exc_free",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Exception stack: free frame stack (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_EXC,
    },
    [CF_RT_CAP_EXC_SET_HOOKS] = {
        .name       = "cfrt_exc_set_hooks",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_VOID, TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1, 1, 1 },
        .nparams    = 4,
        .summary    = "Exception stack: install unwind and GC-root restore hooks (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_EXC,
    },
    [CF_RT_CAP_EXC_PUSH] = {
        .name       = "cfrt_exc_push",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_VOID, TY_U64 },
        .param_ptr  = { 1, 1, 0 },
        .nparams    = 3,
        .summary    = "Exception stack: push handler frame (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_EXC,
    },
    [CF_RT_CAP_EXC_POP] = {
        .name       = "cfrt_exc_pop",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Exception stack: pop handler frame (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_EXC,
    },
    [CF_RT_CAP_EXC_THROW] = {
        .name       = "cfrt_exc_throw",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_U64, TY_VOID },
        .param_ptr  = { 1, 0, 1 },
        .nparams    = 3,
        .summary    = "Exception stack: unwind to top handler (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_EXC,
    },
    [CF_RT_CAP_EXC_CURRENT_TAG] = {
        .name       = "cfrt_exc_current_tag",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Exception stack: current exception tag (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_EXC,
    },
    [CF_RT_CAP_EXC_CURRENT_PAYLOAD] = {
        .name       = "cfrt_exc_current_payload",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Exception stack: current exception payload (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_EXC,
    },
    [CF_RT_CAP_EXC_CLEAR] = {
        .name       = "cfrt_exc_clear",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Exception stack: clear current exception (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_EXC,
    },
    [CF_RT_CAP_VEC_CREATE] = {
        .name       = "cfrt_vec_create",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_U64 },
        .param_ptr  = { 0 },
        .nparams    = 1,
        .summary    = "Vector: allocate dynamic 64-bit value vector (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_VEC,
        .source     = s_vec_core_unit,
    },
    [CF_RT_CAP_VEC_FREE] = {
        .name       = "cfrt_vec_free",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Vector: free vector (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_VEC,
    },
    [CF_RT_CAP_VEC_LEN] = {
        .name       = "cfrt_vec_len",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Vector: element count (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_VEC,
    },
    [CF_RT_CAP_VEC_GET] = {
        .name       = "cfrt_vec_get",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "Vector: read element by index (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_VEC,
    },
    [CF_RT_CAP_VEC_SET] = {
        .name       = "cfrt_vec_set",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_U64, TY_U64 },
        .param_ptr  = { 1, 0, 0 },
        .nparams    = 3,
        .summary    = "Vector: write element by index (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_VEC,
    },
    [CF_RT_CAP_VEC_PUSH] = {
        .name       = "cfrt_vec_push",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "Vector: append element (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_VEC,
    },
    [CF_RT_CAP_VEC_POP] = {
        .name       = "cfrt_vec_pop",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Vector: pop last element (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_VEC,
    },
    [CF_RT_CAP_VEC_CLEAR] = {
        .name       = "cfrt_vec_clear",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Vector: reset length to zero (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_VEC,
    },
    [CF_RT_CAP_VEC_REVERSE] = {
        .name       = "cfrt_vec_reverse",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Vector: reverse elements in place (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_VEC,
    },
    [CF_RT_CAP_VEC_EXTEND] = {
        .name       = "cfrt_vec_extend",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "Vector: append all elements of another vector (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_VEC,
    },
    [CF_RT_CAP_VEC_SLICE] = {
        .name       = "cfrt_vec_slice",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_U64, TY_U64, TY_U64 },
        .param_ptr  = { 1, 0, 0, 0 },
        .nparams    = 4,
        .summary    = "Vector: slice [start:stop:step] with negative indices (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_VEC,
    },
    [CF_RT_CAP_INTERN_CREATE] = {
        .name       = "cfrt_intern_create",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .nparams    = 0,
        .summary    = "String intern: allocate interning table (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_INTERN,
        .source     = s_intern_core_unit,
    },
    [CF_RT_CAP_INTERN_FREE] = {
        .name       = "cfrt_intern_free",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "String intern: free interning table (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_INTERN,
    },
    [CF_RT_CAP_INTERN_GET] = {
        .name       = "cfrt_intern_get",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_VOID, TY_U64 },
        .param_ptr  = { 1, 1, 0 },
        .nparams    = 3,
        .summary    = "String intern: return canonical NUL-terminated string (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_INTERN,
    },
    [CF_RT_CAP_CELL_NEW] = {
        .name       = "cfrt_cell_new",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_U64 },
        .param_ptr  = { 0 },
        .nparams    = 1,
        .summary    = "Object/closure: allocate mutable captured cell (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
        .source     = s_obj_core_unit,
    },
    [CF_RT_CAP_CELL_GET] = {
        .name       = "cfrt_cell_get",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Object/closure: read cell value (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_CELL_SET] = {
        .name       = "cfrt_cell_set",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "Object/closure: write cell value (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_CLOSURE_NEW] = {
        .name       = "cfrt_closure_new",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "Object/closure: allocate closure record (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_CLOSURE_SET_CELL] = {
        .name       = "cfrt_closure_set_cell",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_U64, TY_VOID },
        .param_ptr  = { 1, 0, 1 },
        .nparams    = 3,
        .summary    = "Object/closure: store captured cell slot (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_CLOSURE_GET_CELL] = {
        .name       = "cfrt_closure_get_cell",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "Object/closure: load captured cell slot (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_CLOSURE_FN] = {
        .name       = "cfrt_closure_fn",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Object/closure: read function pointer (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_CLASS_NEW] = {
        .name       = "cfrt_class_new",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "Object/class: allocate class descriptor (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_CLASS_SET_ATTR] = {
        .name       = "cfrt_class_set_attr",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_VOID, TY_U64 },
        .param_ptr  = { 1, 1, 0 },
        .nparams    = 3,
        .summary    = "Object/class: define class attribute or method (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_CLASS_GET_ATTR] = {
        .name       = "cfrt_class_get_attr",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "Object/class: lookup attribute along base chain (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_CLASS_BASE] = {
        .name       = "cfrt_class_base",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Object/class: return base class pointer (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_OBJ_NEW] = {
        .name       = "cfrt_obj_new",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Object: allocate instance of class (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_OBJ_CLASS] = {
        .name       = "cfrt_obj_class",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Object: return instance class pointer (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_OBJ_ISINSTANCE] = {
        .name       = "cfrt_obj_isinstance",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "Object: check class or base-class membership (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_OBJ_SET_ATTR] = {
        .name       = "cfrt_obj_set_attr",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_VOID, TY_U64 },
        .param_ptr  = { 1, 1, 0 },
        .nparams    = 3,
        .summary    = "Object: set instance attribute (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_OBJ_GET_ATTR] = {
        .name       = "cfrt_obj_get_attr",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "Object: get instance or inherited class attribute (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_DICT_NEW] = {
        .name       = "cfrt_dict_new",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .nparams    = 0,
        .summary    = "Dict: allocate insertion-ordered int/str dict (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_DICT_LEN] = {
        .name       = "cfrt_dict_len",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Dict: entry count (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_DICT_SET] = {
        .name       = "cfrt_dict_set",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_U64, TY_U64, TY_U64 },
        .param_ptr  = { 1, 0, 0, 0 },
        .nparams    = 4,
        .summary    = "Dict: insert/update key-value pair (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_DICT_GET] = {
        .name       = "cfrt_dict_get",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID, TY_U64, TY_U64, TY_U64 },
        .param_ptr  = { 1, 0, 0, 0 },
        .nparams    = 4,
        .summary    = "Dict: lookup key with default value (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_DICT_HAS] = {
        .name       = "cfrt_dict_has",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID, TY_U64, TY_U64 },
        .param_ptr  = { 1, 0, 0 },
        .nparams    = 3,
        .summary    = "Dict: membership test (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_DICT_KEY_AT] = {
        .name       = "cfrt_dict_key_at",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "Dict: key by insertion order index (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_DICT_VAL_AT] = {
        .name       = "cfrt_dict_val_at",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "Dict: value by insertion order index (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_CLASS_NEW_MULTI] = {
        .name = "cfrt_class_new_multi", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID, TY_VOID, TY_U64 }, .param_ptr = { 1, 1, 0 }, .nparams = 3,
        .summary = "Class: allocate with multiple bases & C3 MRO (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_CLASS_NAME] = {
        .name = "cfrt_class_name", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "Class: name string (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_CLASS_ISSUBCLASS] = {
        .name = "cfrt_class_issubclass", .ret_base = TY_U64,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "Class: MRO subclass test (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_OBJ_HAS_ATTR] = {
        .name = "cfrt_obj_has_attr", .ret_base = TY_U64,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "Object: attribute presence test (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_OBJ_DEL_ATTR] = {
        .name = "cfrt_obj_del_attr", .ret_base = TY_VOID,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "Object: delete instance attribute (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_DYN_BOX] = {
        .name = "cfrt_dyn_box", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_U64, TY_U64 }, .param_ptr = { 0, 0 }, .nparams = 2,
        .summary = "Dynamic: box tagged value (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_DYN_KIND] = {
        .name = "cfrt_dyn_kind", .ret_base = TY_U64,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "Dynamic: value tag (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_DYN_UNBOX] = {
        .name = "cfrt_dyn_unbox", .ret_base = TY_U64,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "Dynamic: value payload (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_DICT_DEL] = {
        .name = "cfrt_dict_del", .ret_base = TY_U64,
        .param_base = { TY_VOID, TY_U64, TY_U64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary = "Dict: delete entry preserving order (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_DICT_POP] = {
        .name = "cfrt_dict_pop", .ret_base = TY_U64,
        .param_base = { TY_VOID, TY_U64, TY_U64, TY_U64 }, .param_ptr = { 1, 0, 0, 0 }, .nparams = 4,
        .summary = "Dict: pop entry with default (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_DICT_UPDATE] = {
        .name = "cfrt_dict_update", .ret_base = TY_VOID,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "Dict: merge src entries into dst (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_DICT_SETDEFAULT] = {
        .name = "cfrt_dict_setdefault", .ret_base = TY_U64,
        .param_base = { TY_VOID, TY_U64, TY_U64, TY_U64 }, .param_ptr = { 1, 0, 0, 0 }, .nparams = 4,
        .summary = "Dict: get or insert default (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_OBJ,
    },
    [CF_RT_CAP_SO_LEN] = {
        .name = "cfrt_so_len", .ret_base = TY_U64,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "String ops: byte length (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_STROPS, .source = s_strops_core_unit,
    },
    [CF_RT_CAP_SO_EQ] = {
        .name = "cfrt_so_eq", .ret_base = TY_U64,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "String ops: equality (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_STROPS,
    },
    [CF_RT_CAP_SO_CONCAT] = {
        .name = "cfrt_so_concat", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "String ops: concatenate (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_STROPS,
    },
    [CF_RT_CAP_SO_REPEAT] = {
        .name = "cfrt_so_repeat", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID, TY_U64 }, .param_ptr = { 1, 0 }, .nparams = 2,
        .summary = "String ops: repeat (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_STROPS,
    },
    [CF_RT_CAP_SO_UPPER] = {
        .name = "cfrt_so_upper", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "String ops: ASCII uppercase (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_STROPS,
    },
    [CF_RT_CAP_SO_LOWER] = {
        .name = "cfrt_so_lower", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "String ops: ASCII lowercase (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_STROPS,
    },
    [CF_RT_CAP_SO_STRIP] = {
        .name = "cfrt_so_strip", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "String ops: trim whitespace (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_STROPS,
    },
    [CF_RT_CAP_SO_SLICE] = {
        .name = "cfrt_so_slice", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID, TY_U64, TY_U64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary = "String ops: slice with negative indices (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_STROPS,
    },
    [CF_RT_CAP_SO_STARTSWITH] = {
        .name = "cfrt_so_startswith", .ret_base = TY_U64,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "String ops: startswith (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_STROPS,
    },
    [CF_RT_CAP_SO_ENDSWITH] = {
        .name = "cfrt_so_endswith", .ret_base = TY_U64,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "String ops: endswith (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_STROPS,
    },
    [CF_RT_CAP_SO_FIND] = {
        .name = "cfrt_so_find", .ret_base = TY_I64,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "String ops: substring find (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_STROPS,
    },
    [CF_RT_CAP_SO_REPLACE] = {
        .name = "cfrt_so_replace", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID, TY_VOID, TY_VOID }, .param_ptr = { 1, 1, 1 }, .nparams = 3,
        .summary = "String ops: replace substring (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_STROPS,
    },
    [CF_RT_CAP_SO_FROM_I64] = {
        .name = "cfrt_so_from_i64", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_I64 }, .param_ptr = { 0 }, .nparams = 1,
        .summary = "String ops: format int64 to string (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_STROPS,
    },
    [CF_RT_CAP_SO_CHR] = {
        .name = "cfrt_so_chr", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_U64 }, .param_ptr = { 0 }, .nparams = 1,
        .summary = "String ops: code point to 1-byte string (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_STROPS,
    },
    [CF_RT_CAP_SO_ORD] = {
        .name = "cfrt_so_ord", .ret_base = TY_U64,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "String ops: first byte code point (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_STROPS,
    },
    [CF_RT_CAP_BIGINT_OP] = {
        .name = "cfrt_bigint_op", .ret_base = TY_I64,
        .param_base = { TY_I64, TY_I64, TY_I64 }, .nparams = 3,
        .summary = "Integer arithmetic with promotion (CORE)",
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_BIGINT, .source = s_bigint_core_unit,
    },
    [CF_RT_CAP_BIGINT_PARSE] = {
        .name = "cfrt_bigint_parse", .ret_base = TY_I64,
        .param_base = { TY_I8 }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "Parse integer digits (CORE)",
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_BIGINT,
    },
    [CF_RT_CAP_BIGINT_TEXT] = {
        .name = "cfrt_bigint_text", .ret_base = TY_I8, .ret_ptr = 1,
        .param_base = { TY_I64 }, .nparams = 1,
        .summary = "Format decimal integer (CORE)",
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_BIGINT,
    },
    [CF_RT_CAP_BIGINT_FLOAT] = {
        .name = "cfrt_bigint_float", .ret_base = TY_F64,
        .param_base = { TY_I64 }, .nparams = 1,
        .summary = "Convert an integer to binary64 (CORE)",
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_BIGINT,
    },
    [CF_RT_CAP_BIGINT_FROM_FLOAT] = {
        .name = "cfrt_bigint_from_float", .ret_base = TY_I64,
        .param_base = { TY_F64 }, .nparams = 1,
        .summary = "Truncate binary64 to an integer (CORE)",
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_BIGINT,
    },
    [CF_RT_CAP_BIGINT_COMPARE_FLOAT] = {
        .name = "cfrt_bigint_compare_float", .ret_base = TY_I64,
        .param_base = { TY_I64, TY_F64, TY_I64 }, .nparams = 3,
        .summary = "BigInt compare_float (CORE)",
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_BIGINT,
    },
    [CF_RT_CAP_BIGINT_RATIO] = {
        .name = "cfrt_bigint_ratio", .ret_base = TY_F64,
        .param_base = { TY_I64, TY_I64 }, .nparams = 2,
        .summary = "BigInt ratio (CORE)",
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_BIGINT,
    },
    [CF_RT_CAP_BIGINT_BOX_FLOAT] = {
        .name = "cfrt_bigint_box_float", .ret_base = TY_I64,
        .param_base = { TY_F64 }, .nparams = 1,
        .summary = "BigInt box_float (CORE)",
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_BIGINT,
    },
    [CF_RT_CAP_BIGINT_EPOCH] = {
        .name = "cfrt_bigint_epoch", .ret_base = TY_I64,
        .nparams = 0,
        .summary = "BigInt epoch (CORE)",
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_BIGINT,
    },
    [CF_RT_CAP_BIGINT_TRACK] = {
        .name = "cfrt_bigint_track", .ret_base = TY_I64,
        .param_base = { TY_U64, TY_I64 }, .nparams = 2,
        .summary = "BigInt track (CORE)",
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_BIGINT,
    },
    [CF_RT_CAP_BIGINT_DUE] = {
        .name = "cfrt_bigint_due", .ret_base = TY_I64,
        .param_base = { TY_U64 }, .nparams = 1,
        .summary = "BigInt due (CORE)",
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_BIGINT,
    },
    [CF_RT_CAP_BIGINT_MARK] = {
        .name = "cfrt_bigint_mark", .ret_base = TY_I64,
        .param_base = { TY_U64 }, .nparams = 1,
        .summary = "BigInt mark (CORE)",
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_BIGINT,
    },
    [CF_RT_CAP_BIGINT_SWEEP] = {
        .name = "cfrt_bigint_sweep", .ret_base = TY_I64,
        .param_base = { TY_U64 }, .nparams = 1,
        .summary = "BigInt sweep (CORE)",
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_BIGINT,
    },
    [CF_RT_CAP_BIGINT_CLEAR] = {
        .name = "cfrt_bigint_clear", .ret_base = TY_I64,
        .summary = "Release promoted integers (CORE)",
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_BIGINT,
    },
    [CF_RT_CAP_RNG_SEED] = {
        .name = "cfrt_rng_seed", .ret_base = TY_VOID,
        .param_base = { TY_U64 }, .param_ptr = { 0 }, .nparams = 1,
        .summary = "PRNG: seed xoshiro256** (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_RNG, .source = s_rng_core_unit,
    },
    [CF_RT_CAP_RNG_NEXT_U64] = {
        .name = "cfrt_rng_next_u64", .ret_base = TY_U64, .nparams = 0,
        .summary = "PRNG: next 64-bit random value (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_RNG,
    },
    [CF_RT_CAP_RNG_RANDINT] = {
        .name = "cfrt_rng_randint", .ret_base = TY_I64,
        .param_base = { TY_I64, TY_I64 }, .param_ptr = { 0, 0 }, .nparams = 2,
        .summary = "PRNG: inclusive integer in [lo, hi] (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_RNG,
    },
    [CF_RT_CAP_RNG_UNIFORM01] = {
        .name = "cfrt_rng_uniform01", .ret_base = TY_F64, .nparams = 0,
        .summary = "PRNG: uniform double in [0, 1) (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_RNG,
    },
    [CF_RT_CAP_HEX_ENCODE] = {
        .name = "cfrt_hex_encode", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "Crypto/codec: lowercase hex encode (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_HASH, .source = s_hash_core_unit,
    },
    [CF_RT_CAP_SHA256_HEX] = {
        .name = "cfrt_sha256_hex", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "Crypto/codec: SHA-256 hex digest (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_HASH,
    },
    [CF_RT_CAP_RE_MATCH] = {
        .name = "cfrt_re_match", .ret_base = TY_U64,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "Regex: anchored match at start (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_RE, .source = s_re_core_unit,
    },
    [CF_RT_CAP_RE_SEARCH] = {
        .name = "cfrt_re_search", .ret_base = TY_I64,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "Regex: search returning offset or -1 (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_RE,
    },
    [CF_RT_CAP_RE_TEST] = {
        .name = "cfrt_re_test", .ret_base = TY_U64,
        .param_base = { TY_VOID, TY_VOID, TY_VOID, TY_VOID }, .param_ptr = { 1, 1, 1, 1 }, .nparams = 4,
        .summary = "Regex: boolean test with a precomputed byte DFA (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_RE,
    },
    [CF_RT_CAP_JSON_QUOTE] = {
        .name = "cfrt_json_quote", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "JSON: quote/escape string (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_JSON, .source = s_json_core_unit,
    },
    [CF_RT_CAP_JSON_GET_STR] = {
        .name = "cfrt_json_get_str", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "JSON: extract string field by key (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_JSON,
    },
    [CF_RT_CAP_JSON_GET_I64] = {
        .name = "cfrt_json_get_i64", .ret_base = TY_I64,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "JSON: extract int64 field by key (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_JSON,
    },
    [CF_RT_CAP_ASYNC_SPAWN] = {
        .name = "cfrt_async_spawn", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "Async: spawn cooperative task on fiber (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_ASYNC, .source = s_async_core_unit,
    },
    [CF_RT_CAP_ASYNC_RUN] = {
        .name = "cfrt_async_run", .ret_base = TY_U64,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "Async: run event loop until task completes (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_ASYNC,
    },
    [CF_RT_CAP_ASYNC_AWAIT] = {
        .name = "cfrt_async_await", .ret_base = TY_U64,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "Async: await task completion (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_ASYNC,
    },
    [CF_RT_CAP_ASYNC_YIELD_NOW] = {
        .name = "cfrt_async_yield_now", .ret_base = TY_VOID,
        .nparams = 0,
        .summary = "Async: yield one scheduler turn (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_ASYNC,
    },
    [CF_RT_CAP_ASYNC_DONE] = {
        .name = "cfrt_async_done", .ret_base = TY_U64,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "Async: task completion predicate (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_ASYNC,
    },
    [CF_RT_CAP_ASYNC_RESULT] = {
        .name = "cfrt_async_result", .ret_base = TY_U64,
        .param_base = { TY_VOID }, .param_ptr = { 1 }, .nparams = 1,
        .summary = "Async: completed task result value (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_ASYNC,
    },
#if CF_RT_HTTP
    [CF_RT_CAP_HTTP_APP_NEW] = {
        .name = "cfrt_http_app_new", .ret_base = TY_VOID, .ret_ptr = 1,
        .nparams = 0,
        .summary = "HTTP: create native HTTP/1.1 router (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_HTTP, .source = s_http_core_unit,
    },
    [CF_RT_CAP_HTTP_ROUTE] = {
        .name = "cfrt_http_route", .ret_base = TY_VOID,
        .param_base = { TY_VOID, TY_VOID, TY_VOID, TY_VOID }, .param_ptr = { 1, 1, 1, 1 }, .nparams = 4,
        .summary = "HTTP: register exact or {param} route (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_HTTP,
    },
    [CF_RT_CAP_HTTP_ROUTE_MATCH] = {
        .name = "cfrt_http_route_match", .ret_base = TY_I64,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "HTTP: match exact or {param} route (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_HTTP,
    },
    [CF_RT_CAP_HTTP_QUERY_GET] = {
        .name = "cfrt_http_query_get", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID, TY_VOID }, .param_ptr = { 1, 1 }, .nparams = 2,
        .summary = "HTTP: extract query string parameter (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_HTTP,
    },
    [CF_RT_CAP_HTTP_DISPATCH] = {
        .name = "cfrt_http_dispatch", .ret_base = TY_VOID, .ret_ptr = 1,
        .param_base = { TY_VOID, TY_VOID, TY_VOID, TY_VOID }, .param_ptr = { 1, 1, 1, 1 }, .nparams = 4,
        .summary = "HTTP: dispatch request to route handler (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_HTTP,
    },
    [CF_RT_CAP_HTTP_SERVE] = {
        .name = "cfrt_http_serve", .ret_base = TY_U64,
        .param_base = { TY_VOID, TY_U64, TY_U64 }, .param_ptr = { 1, 0, 0 }, .nparams = 3,
        .summary = "HTTP: run keep-alive HTTP/1.1 TCP server (CORE)", .verilog_ok = false,
        .kind = CF_RT_KIND_CORE, .group = CF_RT_GROUP_HTTP,
    },
#endif
    [CF_RT_CAP_BUF_NEW] = {
        .name       = "cfrt_buf_new",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_U64, TY_U64 },
        .param_ptr  = { 0, 0 },
        .nparams    = 2,
        .summary    = "Buffer: allocate a growable element/byte buffer (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
        .source     = s_buf_core_unit,
    },
    [CF_RT_CAP_BUF_FREE] = {
        .name       = "cfrt_buf_free",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Buffer: free a growable buffer (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_LEN] = {
        .name       = "cfrt_buf_len",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Buffer: element count (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_CAP] = {
        .name       = "cfrt_buf_cap",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Buffer: allocated capacity (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_DATA] = {
        .name       = "cfrt_buf_data",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Buffer: raw backing pointer (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_CLEAR] = {
        .name       = "cfrt_buf_clear",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Buffer: reset length to zero (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_PUSH] = {
        .name       = "cfrt_buf_push",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "Buffer: append one element by pointer (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_POP] = {
        .name       = "cfrt_buf_pop",
        .ret_base   = TY_I32,
        .param_base = { TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1 },
        .nparams    = 2,
        .summary    = "Buffer: pop one element into optional output pointer (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_GET] = {
        .name       = "cfrt_buf_get",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "Buffer: pointer to element at index or NULL (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_PUSH_BYTES] = {
        .name       = "cfrt_buf_push_bytes",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_VOID, TY_U64 },
        .param_ptr  = { 1, 1, 0 },
        .nparams    = 3,
        .summary    = "Buffer: append raw bytes (elem_size == 1) (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_MAP_NEW] = {
        .name       = "cf_map_new",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_U64, TY_U64 },
        .param_ptr  = { 0, 0 },
        .nparams    = 2,
        .summary    = "Map: allocate a byte-keyed hash map (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_MAP_INSERT] = {
        .name       = "cf_map_insert",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID, TY_VOID, TY_U64, TY_VOID, TY_VOID },
        .param_ptr  = { 1, 1, 0, 1, 1 },
        .nparams    = 5,
        .summary    = "Map: insert/replace entry, returns replaced flag (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_MAP_GET] = {
        .name       = "cf_map_get",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_VOID, TY_U64 },
        .param_ptr  = { 1, 1, 0 },
        .nparams    = 3,
        .summary    = "Map: value pointer by key or NULL (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_MAP_REMOVE] = {
        .name       = "cf_map_remove",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID, TY_VOID, TY_U64, TY_VOID },
        .param_ptr  = { 1, 1, 0, 1 },
        .nparams    = 4,
        .summary    = "Map: remove by key into optional out (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_MAP_LEN] = {
        .name       = "cf_map_len",
        .ret_base   = TY_U64,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Map: entry count (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_MAP_KEY_AT] = {
        .name       = "cf_map_key_at",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_U64, TY_U64 },
        .param_ptr  = { 1, 0, 1 },
        .nparams    = 3,
        .summary    = "Map: key pointer and length by ordinal (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_MAP_VAL_AT] = {
        .name       = "cf_map_val_at",
        .ret_base   = TY_VOID,
        .ret_ptr    = 1,
        .param_base = { TY_VOID, TY_U64 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "Map: value pointer by ordinal (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_MAP_CLEAR] = {
        .name       = "cf_map_clear",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID },
        .param_ptr  = { 1 },
        .nparams    = 1,
        .summary    = "Map: drop all entries (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
    [CF_RT_CAP_BUF_MAP_SET_ORDER] = {
        .name       = "cf_map_set_order",
        .ret_base   = TY_VOID,
        .param_base = { TY_VOID, TY_I32 },
        .param_ptr  = { 1, 0 },
        .nparams    = 2,
        .summary    = "Map: select deterministic key ordering mode (CORE)",
        .verilog_ok = false,
        .kind       = CF_RT_KIND_CORE,
        .group      = CF_RT_GROUP_BUF,
    },
#endif
};

/* Declarations shared by every capability in a group. Each capability's own
 * source stays self-contained -- it is the unit that must not repeat a typedef. */
static const char *const s_group_prelude[] = {
    [CF_RT_GROUP_C] = NULL,
#ifndef CF_EMBED
    [CF_RT_GROUP_TS] = s_ts_core_prelude,
    [CF_RT_GROUP_LISP] = NULL,
    [CF_RT_GROUP_GC] = s_gc_core_prelude,
    [CF_RT_GROUP_FIBER] = s_fiber_core_prelude,
    [CF_RT_GROUP_MAP] = s_map_core_prelude,
    [CF_RT_GROUP_STR] = s_utf8_core_prelude,
    [CF_RT_GROUP_IC] = s_ic_core_prelude,
    [CF_RT_GROUP_WREN] = s_wren_aux_core_prelude,
    [CF_RT_GROUP_BUF] = s_buf_core_prelude,
    [CF_RT_GROUP_EXC] = s_exc_core_prelude,
    [CF_RT_GROUP_VEC] = s_vec_core_prelude,
    [CF_RT_GROUP_INTERN] = s_intern_core_prelude,
    [CF_RT_GROUP_OBJ] = s_obj_core_prelude,
    [CF_RT_GROUP_STROPS] = s_strops_core_prelude,
    [CF_RT_GROUP_BIGINT] = s_strops_core_prelude,
    [CF_RT_GROUP_RNG] = s_rng_core_prelude,
    [CF_RT_GROUP_Q] = s_q_core_prelude,
    [CF_RT_GROUP_QDM] = s_qdm_core_prelude,
    [CF_RT_GROUP_STAB] = s_stab_core_prelude,
    [CF_RT_GROUP_HASH] = s_hash_core_prelude,
    [CF_RT_GROUP_RE] = s_re_core_prelude,
    [CF_RT_GROUP_JSON] = s_json_core_prelude,
    [CF_RT_GROUP_ASYNC] = s_async_core_prelude,
#if CF_RT_HTTP
    [CF_RT_GROUP_HTTP] = s_http_core_prelude,
#endif
#endif
};

const char *cf_rt_cap_group_prelude(int group) {
    if (group < 0 || group >= (int)(sizeof s_group_prelude / sizeof s_group_prelude[0])) return NULL;
    return s_group_prelude[group];
}

CfRtKind cf_rt_cap_kind(CfRtCap cap) {
    if (cap <= CF_RT_CAP_NONE || cap >= CF_RT_CAP_COUNT) return CF_RT_KIND_INLINE;
    return s_caps[cap].kind;
}

bool cf_rt_cap_keep_call(CfRtCap cap) {
    if (cap <= CF_RT_CAP_NONE || cap >= CF_RT_CAP_COUNT) return false;
    return s_caps[cap].keep_call;
}

const char *cf_rt_cap_source(CfRtCap cap) {
    if (cap <= CF_RT_CAP_NONE || cap >= CF_RT_CAP_COUNT) return NULL;
    CfRtKind kind = s_caps[cap].kind;
    return (kind == CF_RT_KIND_CORE || kind == CF_RT_KIND_LOWERED) ? s_caps[cap].source : NULL;
}

const char *cf_rt_cap_symbol(CfRtCap cap) {
    if (cap <= CF_RT_CAP_NONE || cap >= CF_RT_CAP_COUNT) return NULL;
    if (s_caps[cap].kind != CF_RT_KIND_CORE) return NULL;
    return s_caps[cap].symbol ? s_caps[cap].symbol : s_caps[cap].name;
}

int cf_rt_cap_group(CfRtCap cap) {
    if (cap <= CF_RT_CAP_NONE || cap >= CF_RT_CAP_COUNT) return CF_RT_GROUP_C;
    return s_caps[cap].group;
}

const char *cf_rt_cap_name(CfRtCap cap) {
    if (cap <= CF_RT_CAP_NONE || cap >= CF_RT_CAP_COUNT) return NULL;
    return s_caps[cap].name;
}

CfRtCap cf_rt_cap_lookup(CfStr name) {
    for (int i = CF_RT_CAP_NONE + 1; i < CF_RT_CAP_COUNT; i++) {
        const char *n = s_caps[i].name;
        if (!n) continue;
        size_t len = strlen(n);
        if (name.len == len && memcmp(name.ptr, n, len) == 0) return (CfRtCap)i;
    }
    return CF_RT_CAP_NONE;
}

bool cf_rt_cap_signature(CfRtCap cap, CType *ret, CType *params, uint8_t *nparams) {
    if (cap <= CF_RT_CAP_NONE || cap >= CF_RT_CAP_COUNT) return false;
    const CfRtCapEntry *e = &s_caps[cap];
    if (!e->name) return false;
    *ret = (CType){ .base = e->ret_base, .ptr_depth = e->ret_ptr };
    for (uint8_t i = 0; i < e->nparams; i++)
        params[i] = (CType){ .base = e->param_base[i], .ptr_depth = e->param_ptr[i] };
    *nparams = e->nparams;
    return true;
}

#ifndef CF_EMBED
/* --- netlist emission helpers ------------------------------------------- */

static uint16_t rt_node(uint8_t op, uint8_t flags, uint8_t aux,
                        uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES)
        cf_die(0, "netlist node overflow while synthesizing a runtime capability");
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}

static uint16_t rt_param(uint8_t slot) {
    return rt_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, slot);
}

static uint16_t rt_const(int64_t value) {
    uint8_t flags = FLAG_PURE | (value >= 0 ? FLAG_NONNEG : 0);
    return rt_node(OP_CONST, flags, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                   (int32_t)cf_add_const(value));
}

static uint16_t rt_bin(uint8_t op, uint16_t a, uint16_t b, uint8_t bits, bool uns) {
    uint16_t w = rt_node(op, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
    cf_ir_set_node_bits(w, bits, uns);
    return w;
}

static uint16_t rt_and_imm(uint16_t a, int64_t mask, uint8_t bits, bool uns) {
    uint16_t w = rt_node(OP_AND_IMM, FLAG_PURE, 0, a, WIRE_NONE, WIRE_NONE,
                         (int32_t)cf_add_const(mask));
    cf_ir_set_node_bits(w, bits, uns);
    return w;
}

static uint16_t rt_lsr_imm(uint16_t a, uint8_t amount, uint8_t bits, bool uns) {
    uint16_t w = rt_node(OP_LSR_IMM, FLAG_PURE, amount, a, WIRE_NONE, WIRE_NONE, 0);
    cf_ir_set_node_bits(w, bits, uns);
    return w;
}

/* --- capabilities -------------------------------------------------------- */

/* Incremental CRC-32 over one byte, zlib-compatible:
 *
 *   unsigned c = (crc ^ 0xFFFFFFFFu) ^ (word & 0xFFu);
 *   for (int i = 0; i < 8; i++)
 *       c = (c >> 1) ^ (0xEDB88320u & -(c & 1u));
 *   return c ^ 0xFFFFFFFFu;
 *
 * So `cfrt_crc32(0, 'a')` is 0xE8B7BE43 and the result chains, exactly like
 * zlib's crc32(). Eight iterations unrolled: no memory, no state, so it lowers
 * to a combinational XOR tree on FPGA and to straight-line code natively. */
static void emit_crc32(IPCore *core) {
    (void)core;
    uint16_t crc  = rt_param(0);
    uint16_t word = rt_param(1);
    /* Incoming arguments may carry junk above their declared width. */
    crc  = rt_and_imm(crc, 0xFFFFFFFF, 32, true);
    word = rt_and_imm(word, 0xFFFFFFFF, 32, true);

    uint16_t ones = rt_const(0xFFFFFFFF);
    uint16_t c = rt_bin(OP_XOR, rt_bin(OP_XOR, crc, ones, 32, true),
                        rt_and_imm(word, 0xFF, 32, true), 32, true);
    for (int i = 0; i < 8; i++) {
        uint16_t bit  = rt_and_imm(c, 1, 32, true);
        uint16_t mask = rt_bin(OP_SUB, rt_const(0), bit, 32, true);
        uint16_t poly = rt_bin(OP_AND, rt_const(0xEDB88320), mask, 32, true);
        c = rt_bin(OP_XOR, rt_lsr_imm(c, 1, 32, true), poly, 32, true);
    }
    uint16_t out = rt_bin(OP_XOR, c, ones, 32, true);
    rt_node(OP_RET, 0, 0, rt_and_imm(out, 0xFFFFFFFF, 32, true), WIRE_NONE, WIRE_NONE, 0);
}

/* Saturating 16-bit add:
 *
 *   long s = (long)a + (long)b;
 *   if (s > 32767)  s = 32767;
 *   if (s < -32768) s = -32768;
 *   return (int)s;
 *
 * The MUX form keeps it branch-free, which is what the HLS scheduler wants. */
static void emit_sat_add_i16(IPCore *core) {
    (void)core;
    uint16_t a = rt_param(0);
    uint16_t b = rt_param(1);
    uint16_t high = rt_const(32767);
    uint16_t low  = rt_const(-32768);

    uint16_t sum = rt_bin(OP_ADD, a, b, 32, false);
    /* Choose with OP_CMP against constant wires, not OP_CMP_IMM: negative
     * immediates are not encodable by every backend's cmp-immediate form. */
    uint16_t over  = rt_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, sum, high, WIRE_NONE, 0);
    uint16_t under = rt_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, sum, low, WIRE_NONE, 0);
    uint16_t clamped_low = rt_node(OP_MUX, FLAG_PURE, 0, low, sum, under, 0);
    uint16_t clamped     = rt_node(OP_MUX, FLAG_PURE, 0, high, clamped_low, over, 0);
    cf_ir_set_node_bits(clamped, 32, false);

    rt_node(OP_RET, 0, 0, clamped, WIRE_NONE, WIRE_NONE, 0);
}

/* --- ring buffer ---------------------------------------------------------- */

/* Caller-owned layout, in 32-bit words. Keeping the header inside the array is
 * what makes this synthesizable: no static state, no allocator, and a kernel
 * that declares the array keeps the whole thing in local BRAM. The explicit
 * count is what lets the ring hold exactly `ring[0]` words; head/tail alone can
 * only distinguish full from empty by wasting a slot. */
enum {
    RT_RING_CAP_OFF   = 0,
    RT_RING_HEAD_OFF  = 4,
    RT_RING_TAIL_OFF  = 8,
    RT_RING_LEN_OFF   = 12,
    RT_RING_DATA_OFF  = 16,
};

static uint16_t rt_u32_load(uint16_t base, int32_t off) {
    uint16_t w = rt_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U32, 0),
                         base, WIRE_NONE, WIRE_NONE, off);
    cf_ir_set_node_bits(w, 32, true);
    return w;
}

static uint16_t rt_u32_load_idx(uint16_t base, uint16_t index, int32_t off) {
    /* aux scale = 2, so the address is base + (index << 2) + off. */
    uint16_t w = rt_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U32, 2),
                         base, index, WIRE_NONE, off);
    cf_ir_set_node_bits(w, 32, true);
    return w;
}

static void rt_u32_store(uint16_t base, int32_t off, uint16_t value) {
    rt_node(OP_MEM_ST, 0, MEM_AUX(MEM_U32, 0), base, WIRE_NONE, value, off);
}

static void rt_u32_store_idx(uint16_t base, uint16_t index, int32_t off, uint16_t value) {
    rt_node(OP_MEM_ST, 0, MEM_AUX(MEM_U32, 2), base, index, value, off);
}

static uint16_t rt_add(uint16_t a, uint16_t b) {
    return rt_bin(OP_ADD, a, b, 32, true);
}

/* Pointer arithmetic: keep the result 64-bit so the HLS width analysis does not
 * truncate an address. */
static uint16_t rt_add64(uint16_t a, uint16_t b) {
    uint16_t w = rt_node(OP_ADD, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
    cf_ir_set_node_bits(w, 64, true);
    return w;
}

static uint16_t rt_gt_u32(uint16_t a, uint16_t b) {
    return rt_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HI, a, b, WIRE_NONE, 0);
}

static uint16_t rt_eq(uint16_t a, uint16_t b) {
    return rt_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, a, b, WIRE_NONE, 0);
}

/* choose(cond, when_true, when_false) — OP_MUX computes in2 ? in0 : in1. */
static uint16_t rt_choose(uint16_t cond, uint16_t when_true, uint16_t when_false) {
    uint16_t w = rt_node(OP_MUX, FLAG_PURE, 0, when_true, when_false, cond, 0);
    cf_ir_set_node_bits(w, 32, true);
    return w;
}

static void rt_branch(uint8_t op, uint16_t condition, uint32_t target) {
    rt_node(op, 0, 0, condition, WIRE_NONE, WIRE_NONE, (int32_t)target);
}

static void rt_label(uint32_t label) {
    rt_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)label);
}

/* Compiler-side view of the ring header, read once per call. */
typedef struct {
    uint16_t cap, head, tail, len;
} RtRing;

static RtRing rt_ring_open(uint16_t ring) {
    RtRing r;
    r.cap  = rt_u32_load(ring, RT_RING_CAP_OFF);
    r.head = rt_u32_load(ring, RT_RING_HEAD_OFF);
    r.tail = rt_u32_load(ring, RT_RING_TAIL_OFF);
    r.len  = rt_u32_load(ring, RT_RING_LEN_OFF);
    return r;
}

static void emit_ring_init(IPCore *core) {
    (void)core;
    uint16_t ring = rt_param(0);
    uint16_t cap  = rt_param(1);
    rt_u32_store(ring, RT_RING_CAP_OFF,  cap);
    rt_u32_store(ring, RT_RING_HEAD_OFF, rt_const(0));
    rt_u32_store(ring, RT_RING_TAIL_OFF, rt_const(0));
    rt_u32_store(ring, RT_RING_LEN_OFF,  rt_const(0));
    rt_node(OP_RET, 0, 0, cap, WIRE_NONE, WIRE_NONE, 0);
}

/* unsigned cfrt_ring_push(unsigned *ring, unsigned value) {
 *     unsigned cap = ring[0], head = ring[1], len = ring[3];
 *     if (len == cap) return 0;              // full
 *     unsigned next = head + 1; if (next == cap) next = 0;
 *     ring[4 + head] = value;
 *     ring[1] = next;
 *     ring[3] = len + 1;
 *     return 1;
 * } */
static void emit_ring_push(IPCore *core) {
    (void)core;
    uint16_t ring = rt_param(0);
    uint16_t value = rt_param(1);
    RtRing r = rt_ring_open(ring);

    uint32_t over = cf_new_label(0);
    rt_branch(OP_BRNZ, rt_eq(r.len, r.cap), over);

    uint16_t next  = rt_add(r.head, rt_const(1));
    uint16_t wraps = rt_eq(next, r.cap);
    next = rt_choose(wraps, rt_const(0), next);

    rt_u32_store_idx(ring, r.head, RT_RING_DATA_OFF, value);
    rt_u32_store(ring, RT_RING_HEAD_OFF, next);
    rt_u32_store(ring, RT_RING_LEN_OFF, rt_add(r.len, rt_const(1)));
    rt_node(OP_RET, 0, 0, rt_const(1), WIRE_NONE, WIRE_NONE, 0);

    rt_label(over);
    rt_node(OP_RET, 0, 0, rt_const(0), WIRE_NONE, WIRE_NONE, 0);
}

/* unsigned cfrt_ring_pop(unsigned *ring) {
 *     unsigned cap = ring[0], tail = ring[2], len = ring[3];
 *     if (len == 0) return 0;                // empty
 *     unsigned v = ring[4 + tail];
 *     unsigned next = tail + 1; if (next == cap) next = 0;
 *     ring[2] = next;
 *     ring[3] = len - 1;
 *     return v;
 * } */
static void emit_ring_pop(IPCore *core) {
    (void)core;
    uint16_t ring = rt_param(0);
    RtRing r = rt_ring_open(ring);

    uint32_t empty = cf_new_label(0);
    rt_branch(OP_BRNZ, rt_eq(r.len, rt_const(0)), empty);

    uint16_t value = rt_u32_load_idx(ring, r.tail, RT_RING_DATA_OFF);
    uint16_t next  = rt_add(r.tail, rt_const(1));
    uint16_t wraps = rt_eq(next, r.cap);
    next = rt_choose(wraps, rt_const(0), next);
    rt_u32_store(ring, RT_RING_TAIL_OFF, next);
    rt_u32_store(ring, RT_RING_LEN_OFF, rt_bin(OP_SUB, r.len, rt_const(1), 32, true));
    rt_node(OP_RET, 0, 0, value, WIRE_NONE, WIRE_NONE, 0);

    rt_label(empty);
    rt_node(OP_RET, 0, 0, rt_const(0), WIRE_NONE, WIRE_NONE, 0);
}

static void emit_ring_count(IPCore *core) {
    (void)core;
    rt_node(OP_RET, 0, 0, rt_u32_load(rt_param(0), RT_RING_LEN_OFF),
            WIRE_NONE, WIRE_NONE, 0);
}

/* --- bump allocator ------------------------------------------------------- */

/* Header in the caller's array, byte offsets: capacity, then used. Storage
 * follows at byte 12, four-byte aligned. No free, by design: a bound the
 * frontend can prove is what a heap-capable language needs on hardware as much
 * as on the host. */
enum {
    RT_POOL_CAP_OFF  = 0,
    RT_POOL_USED_OFF = 4,
    RT_POOL_DATA_OFF = 12,
};

static uint32_t emit_pool_init(IPCore *core) {
    (void)core;
    uint16_t pool  = rt_param(0);
    uint16_t bytes = rt_param(1);
    uint16_t cap   = rt_and_imm(bytes, ~(int64_t)3, 32, true);
    rt_u32_store(pool, RT_POOL_CAP_OFF,  cap);
    rt_u32_store(pool, RT_POOL_USED_OFF, rt_const(0));
    rt_node(OP_RET, 0, 0, cap, WIRE_NONE, WIRE_NONE, 0);
    return 0;
}

/* unsigned *cfrt_pool_alloc(unsigned *pool, unsigned bytes) {
 *     unsigned cap = pool[0], used = pool[1];
 *     unsigned need = (bytes + 3) & ~3u;
 *     if (bytes > 0xFFFFFFFCu || used + need > cap) return 0;
 *     unsigned *p = (unsigned *)((char *)pool + 12 + used);
 *     pool[1] = used + need;
 *     return p;
 * } */
static void emit_pool_alloc(IPCore *core) {
    (void)core;
    uint16_t pool  = rt_param(0);
    uint16_t bytes = rt_param(1);

    uint16_t cap  = rt_u32_load(pool, RT_POOL_CAP_OFF);
    uint16_t used = rt_u32_load(pool, RT_POOL_USED_OFF);

    uint16_t need = rt_and_imm(rt_add(bytes, rt_const(3)), ~(int64_t)3, 32, true);
    uint16_t next = rt_add(used, need);

    uint16_t too_big = rt_gt_u32(bytes, rt_const(0xFFFFFFFC));
    uint16_t too_late = rt_gt_u32(next, cap);
    uint16_t bad = rt_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, too_big, too_late, WIRE_NONE, 0);
    cf_ir_set_node_bits(bad, 1, true);

    uint32_t fail = cf_new_label(0);
    rt_branch(OP_BRNZ, bad, fail);

    uint16_t base = rt_add64(pool, rt_const(RT_POOL_DATA_OFF));
    uint16_t addr = rt_add64(base, used);
    cf_ir_set_node_bits(addr, 64, true);
    rt_u32_store(pool, RT_POOL_USED_OFF, next);
    rt_node(OP_RET, 0, 0, addr, WIRE_NONE, WIRE_NONE, 0);

    rt_label(fail);
    rt_node(OP_RET, 0, 0, rt_const(0), WIRE_NONE, WIRE_NONE, 0);
}

static void emit_pool_used(IPCore *core) {
    (void)core;
    rt_node(OP_RET, 0, 0, rt_u32_load(rt_param(0), RT_POOL_USED_OFF),
            WIRE_NONE, WIRE_NONE, 0);
}

static void emit_pool_reset(IPCore *core) {
    (void)core;
    uint16_t pool = rt_param(0);
    rt_u32_store(pool, RT_POOL_USED_OFF, rt_const(0));
    rt_node(OP_RET, 0, 0, rt_u32_load(pool, RT_POOL_CAP_OFF), WIRE_NONE, WIRE_NONE, 0);
}

/* --- shared block memory helpers ----------------------------------------- */

static uint16_t rt_u64_load_idx(uint16_t base, uint16_t index) {
    uint16_t w = rt_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_I64, 3),
                         base, index, WIRE_NONE, 0);
    cf_ir_set_node_bits(w, 64, false);
    return w;
}

static void rt_u64_store_idx(uint16_t base, uint16_t index, uint16_t value) {
    rt_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 3), base, index, value, 0);
}

static uint16_t rt_lt_u32(uint16_t a, uint16_t b) {
    return rt_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, a, b, WIRE_NONE, 0);
}

static uint16_t rt_cap_local_slot(IPCore *core) {
    cf_flop_count(core, 0);
    return cf_add_core_slot(core, (FlopSlot){0});
}

static uint16_t rt_slot_read(uint16_t slot) {
    return rt_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                   (int32_t)slot);
}

static void rt_slot_write(uint16_t slot, uint16_t value) {
    rt_node(OP_FFLOP_WR, 0, 0, value, WIRE_NONE, WIRE_NONE, (int32_t)slot);
}

/* unsigned cfrt_block_copy8(unsigned long *dst, unsigned long *src,
 *                           unsigned count) {
 *     unsigned i;
 *     for (i = 0; i < count; i++) dst[i] = src[i];
 *     return count;
 * }
 */
static void emit_block_copy8(IPCore *core) {
    uint16_t dst = rt_param(0);
    uint16_t src = rt_param(1);
    uint16_t count = rt_param(2);
    uint16_t idx_slot = rt_cap_local_slot(core);
    uint32_t loop = cf_new_label(0);
    uint32_t done = cf_new_label(0);

    rt_slot_write(idx_slot, rt_const(0));
    rt_label(loop);
    uint16_t idx = rt_slot_read(idx_slot);
    cf_ir_set_node_bits(idx, 32, true);
    rt_branch(OP_BRNZ, rt_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS,
                               idx, count, WIRE_NONE, 0), done);
    uint16_t word = rt_u64_load_idx(src, idx);
    rt_u64_store_idx(dst, idx, word);
    rt_slot_write(idx_slot, rt_add(idx, rt_const(1)));
    rt_branch(OP_JMP, WIRE_NONE, loop);
    rt_label(done);
    rt_node(OP_RET, 0, 0, count, WIRE_NONE, WIRE_NONE, 0);
}

/* unsigned cfrt_block_fill8(unsigned long *dst, unsigned count,
 *                           unsigned long value) {
 *     unsigned i;
 *     for (i = 0; i < count; i++) dst[i] = value;
 *     return count;
 * }
 */
static void emit_block_fill8(IPCore *core) {
    uint16_t dst = rt_param(0);
    uint16_t count = rt_param(1);
    uint16_t value = rt_param(2);
    uint16_t idx_slot = rt_cap_local_slot(core);
    uint32_t loop = cf_new_label(0);
    uint32_t done = cf_new_label(0);

    rt_slot_write(idx_slot, rt_const(0));
    rt_label(loop);
    uint16_t idx = rt_slot_read(idx_slot);
    cf_ir_set_node_bits(idx, 32, true);
    rt_branch(OP_BRNZ, rt_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS,
                               idx, count, WIRE_NONE, 0), done);
    rt_u64_store_idx(dst, idx, value);
    rt_slot_write(idx_slot, rt_add(idx, rt_const(1)));
    rt_branch(OP_JMP, WIRE_NONE, loop);
    rt_label(done);
    rt_node(OP_RET, 0, 0, count, WIRE_NONE, WIRE_NONE, 0);
}

/* unsigned *cfrt_pool8_alloc(unsigned *pool, unsigned bytes,
 *                            unsigned capacity) {
 *     unsigned used = *(unsigned *)pool;
 *     if (bytes > 0xFFFFFFF8u) return 0;
 *     unsigned need = (bytes + 7u) & ~7u;
 *     if (need < bytes || used > capacity || need > capacity - used) return 0;
 *     *(unsigned *)pool = used + need;
 *     return (unsigned *)((char *)pool + 8 + used);
 * }
 */
static void emit_pool8_alloc(IPCore *core) {
    (void)core;
    uint16_t pool = rt_param(0);
    uint16_t bytes = rt_param(1);
    uint16_t capacity = rt_param(2);

    uint16_t used = rt_u32_load(pool, 0);
    uint16_t need = rt_and_imm(rt_add(bytes, rt_const(7)), ~(int64_t)7, 32, true);
    uint16_t next = rt_add(used, need);

    uint16_t too_big = rt_gt_u32(bytes, rt_const(0xFFFFFFF8));
    uint16_t wrapped = rt_lt_u32(need, bytes);
    uint16_t over_cap = rt_gt_u32(next, capacity);
    uint16_t bad1 = rt_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0,
                            too_big, wrapped, WIRE_NONE, 0);
    cf_ir_set_node_bits(bad1, 1, true);
    uint16_t bad = rt_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0,
                           bad1, over_cap, WIRE_NONE, 0);
    cf_ir_set_node_bits(bad, 1, true);

    uint32_t fail = cf_new_label(0);
    rt_branch(OP_BRNZ, bad, fail);

    uint16_t base = rt_add64(pool, rt_const(8));
    uint16_t addr = rt_add64(base, used);
    cf_ir_set_node_bits(addr, 64, true);
    rt_u32_store(pool, 0, next);
    rt_node(OP_RET, 0, 0, addr, WIRE_NONE, WIRE_NONE, 0);

    rt_label(fail);
    rt_node(OP_RET, 0, 0, rt_const(0), WIRE_NONE, WIRE_NONE, 0);
}

/* --- channel: single-producer single-consumer, lock-free ------------------ */

/* The ring above keeps an explicit occupancy word, which is fine inside one
 * FSMD but unsafe between threads: both sides would write it. The channel
 * instead uses two monotonic counters that each side owns outright, so the
 * occupancy is derived (head - tail, wrap-safe) and no word is ever written by
 * both ends. The address is `counter % depth`, which costs one divide and keeps
 * the capacity exact (a head/tail-only ring would waste a slot).
 *
 * Ordering is the textbook SPSC pattern: the data write happens before the
 * index is published with release, and a consumer reads the index with acquire
 * before touching the data. */
enum {
    RT_CH_CAP_OFF   = 0,    /* depth */
    RT_CH_HEAD_OFF  = 4,    /* producer-owned, monotonic */
    RT_CH_TAIL_OFF  = 8,    /* consumer-owned, monotonic */
    RT_CH_LOCK_OFF  = 12,   /* producer try-lock; several producers share a channel */
    RT_CH_DATA_OFF  = 16,   /* 4 header words, then the slots */
};

static uint16_t rt_addr(uint16_t base, int32_t off) {
    return rt_add64(base, rt_const(off));
}

static uint16_t rt_ld_atomic(uint16_t base, int32_t off, int order) {
    uint16_t w = rt_node(OP_ATOMIC_LD, 0, MEM_U32, rt_addr(base, off), WIRE_NONE, WIRE_NONE, order);
    cf_ir_set_node_bits(w, 32, true);
    return w;
}

static void rt_st_atomic(uint16_t base, int32_t off, uint16_t value, int order) {
    rt_node(OP_ATOMIC_ST, 0, MEM_U32, rt_addr(base, off), value, WIRE_NONE, order);
}

/* Atomic exchange, returning the previous value: the channel's try-lock. */
static uint16_t rt_xchg(uint16_t base, int32_t off, uint16_t value, int order) {
    uint16_t w = rt_node(OP_ATOMIC_RMW, 0, MEM_U32, rt_addr(base, off), value, WIRE_NONE,
                         order | (ATOMIC_RMW_EXCHANGE << ATOMIC_ORDER_BITS));
    cf_ir_set_node_bits(w, 32, true);
    return w;
}

static uint16_t rt_ld_plain(uint16_t base, int32_t off) {
    return rt_u32_load(base, off);
}

static void emit_fifo_native_init(IPCore *core) {
    (void)core;
    uint16_t chan  = rt_param(0);
    uint16_t depth = rt_param(1);
    rt_u32_store(chan, RT_CH_CAP_OFF,  depth);
    rt_u32_store(chan, RT_CH_HEAD_OFF, rt_const(0));
    rt_u32_store(chan, RT_CH_TAIL_OFF, rt_const(0));
    rt_u32_store(chan, RT_CH_LOCK_OFF, rt_const(0));
    rt_node(OP_RET, 0, 0, depth, WIRE_NONE, WIRE_NONE, 0);
}

/* unsigned cfrt_fifo_push(unsigned *chan, unsigned v) {
 *     unsigned cap = atomic_load(&chan[0]), head = chan[1];
 *     unsigned tail = atomic_load_acquire(&chan[2]);
 *     if (head - tail >= cap) return 0;              // full
 *     chan[4 + head % cap] = v;
 *     atomic_store_release(&chan[1], head + 1);
 *     return 1;
 * } */
static void emit_fifo_native_push(IPCore *core) {
    (void)core;
    uint16_t chan = rt_param(0);
    uint16_t v    = rt_param(1);

    /* Several producers may share a channel, and the head update is a
     * read-modify-write, so it runs under a try-lock in the otherwise unused
     * fourth header word. Losing the lock is reported exactly like a full
     * channel: the caller's retry loop is the backpressure contract, and a
     * single-producer program never sees contention. */
    uint16_t busy = rt_xchg(chan, RT_CH_LOCK_OFF, rt_const(1), ATOMIC_ACQUIRE);
    uint32_t contended = cf_new_label(0);
    rt_branch(OP_BRNZ, rt_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                               busy, rt_const(0), WIRE_NONE, 0), contended);

    uint16_t cap   = rt_ld_atomic(chan, RT_CH_CAP_OFF, ATOMIC_ACQUIRE);
    uint16_t head  = rt_ld_plain(chan, RT_CH_HEAD_OFF);
    uint16_t tail  = rt_ld_atomic(chan, RT_CH_TAIL_OFF, ATOMIC_ACQUIRE);
    uint16_t used  = rt_bin(OP_SUB, head, tail, 32, true);

    uint32_t full = cf_new_label(0);
    rt_branch(OP_BRNZ, rt_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, used, cap, WIRE_NONE, 0), full);

    uint16_t idx = rt_bin(OP_UMOD, head, cap, 32, true);
    rt_u32_store_idx(chan, idx, RT_CH_DATA_OFF, v);
    rt_st_atomic(chan, RT_CH_HEAD_OFF, rt_add(head, rt_const(1)), ATOMIC_RELEASE);
    rt_st_atomic(chan, RT_CH_LOCK_OFF, rt_const(0), ATOMIC_RELEASE);
    rt_node(OP_RET, 0, 0, rt_const(1), WIRE_NONE, WIRE_NONE, 0);

    rt_label(full);
    rt_st_atomic(chan, RT_CH_LOCK_OFF, rt_const(0), ATOMIC_RELEASE);
    rt_node(OP_RET, 0, 0, rt_const(0), WIRE_NONE, WIRE_NONE, 0);

    rt_label(contended);
    rt_node(OP_RET, 0, 0, rt_const(0), WIRE_NONE, WIRE_NONE, 0);
}

/* unsigned cfrt_fifo_pop(unsigned *chan) {
 *     unsigned cap = atomic_load(&chan[0]), tail = chan[2];
 *     unsigned head = atomic_load_acquire(&chan[1]);
 *     if (head == tail) return 0;                    // empty
 *     unsigned v = chan[4 + tail % cap];
 *     atomic_store_release(&chan[2], tail + 1);
 *     return v;
 * } */
static void emit_fifo_native_pop(IPCore *core) {
    (void)core;
    uint16_t chan = rt_param(0);

    uint16_t cap  = rt_ld_atomic(chan, RT_CH_CAP_OFF, ATOMIC_ACQUIRE);
    uint16_t tail = rt_ld_plain(chan, RT_CH_TAIL_OFF);
    uint16_t head = rt_ld_atomic(chan, RT_CH_HEAD_OFF, ATOMIC_ACQUIRE);

    uint32_t empty = cf_new_label(0);
    rt_branch(OP_BRNZ, rt_eq(head, tail), empty);

    uint16_t idx = rt_bin(OP_UMOD, tail, cap, 32, true);
    uint16_t v   = rt_u32_load_idx(chan, idx, RT_CH_DATA_OFF);
    rt_st_atomic(chan, RT_CH_TAIL_OFF, rt_add(tail, rt_const(1)), ATOMIC_RELEASE);
    rt_node(OP_RET, 0, 0, v, WIRE_NONE, WIRE_NONE, 0);

    rt_label(empty);
    rt_node(OP_RET, 0, 0, rt_const(0), WIRE_NONE, WIRE_NONE, 0);
}

static void emit_fifo_native_count(IPCore *core) {
    (void)core;
    uint16_t chan = rt_param(0);
    uint16_t head = rt_ld_atomic(chan, RT_CH_HEAD_OFF, ATOMIC_ACQUIRE);
    uint16_t tail = rt_ld_plain(chan, RT_CH_TAIL_OFF);
    rt_node(OP_RET, 0, 0, rt_bin(OP_SUB, head, tail, 32, true), WIRE_NONE, WIRE_NONE, 0);
}

/* unsigned cfrt_actor_ready(unsigned *chan) {
 *     return cfrt_fifo_count(chan) != 0u;
 * } */
static void emit_actor_native_ready(IPCore *core) {
    (void)core;
    uint16_t chan = rt_param(0);
    uint16_t head = rt_ld_atomic(chan, RT_CH_HEAD_OFF, ATOMIC_ACQUIRE);
    uint16_t tail = rt_ld_plain(chan, RT_CH_TAIL_OFF);
    uint16_t count = rt_bin(OP_SUB, head, tail, 32, true);
    uint16_t ready = rt_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                             count, rt_const(0), WIRE_NONE, 0);
    rt_node(OP_RET, 0, 0, ready, WIRE_NONE, WIRE_NONE, 0);
}

#endif

void cf_rt_cap_emit(IPCore *core, CfRtCap cap) {
#ifdef CF_EMBED
    (void)core;
#endif
    switch (cap) {
#ifndef CF_EMBED
    case CF_RT_CAP_CRC32:       emit_crc32(core); break;
    case CF_RT_CAP_SAT_ADD_I16: emit_sat_add_i16(core); break;
    case CF_RT_CAP_RING_INIT:   emit_ring_init(core); break;
    case CF_RT_CAP_RING_PUSH:   emit_ring_push(core); break;
    case CF_RT_CAP_RING_POP:    emit_ring_pop(core); break;
    case CF_RT_CAP_RING_COUNT:  emit_ring_count(core); break;
    case CF_RT_CAP_POOL_INIT:   emit_pool_init(core); break;
    case CF_RT_CAP_POOL_ALLOC:  emit_pool_alloc(core); break;
    case CF_RT_CAP_POOL_USED:   emit_pool_used(core); break;
    case CF_RT_CAP_POOL_RESET:  emit_pool_reset(core); break;
    case CF_RT_CAP_POOL8_ALLOC: emit_pool8_alloc(core); break;
    case CF_RT_CAP_BLOCK_COPY8: emit_block_copy8(core); break;
    case CF_RT_CAP_BLOCK_FILL8: emit_block_fill8(core); break;
    case CF_RT_CAP_FIFO_INIT:   emit_fifo_native_init(core); break;
    case CF_RT_CAP_FIFO_PUSH:   emit_fifo_native_push(core); break;
    case CF_RT_CAP_FIFO_POP:    emit_fifo_native_pop(core); break;
    case CF_RT_CAP_FIFO_COUNT:  emit_fifo_native_count(core); break;
    case CF_RT_CAP_ACTOR_INIT:  emit_fifo_native_init(core); break;
    case CF_RT_CAP_ACTOR_SEND:  emit_fifo_native_push(core); break;
    case CF_RT_CAP_ACTOR_RECV:  emit_fifo_native_pop(core); break;
    case CF_RT_CAP_ACTOR_READY: emit_actor_native_ready(core); break;
#endif
    default:
        cf_die(0, "runtime capability '%s' has no emitter", cf_rt_cap_name(cap));
    }
}

#ifndef CF_EMBED
/* --- listing ------------------------------------------------------------- */

static const char *ty_name(uint16_t base) {
    switch (base) {
    case TY_VOID: return "void";
    case TY_I8:   return "i8";
    case TY_U8:   return "u8";
    case TY_I16:  return "i16";
    case TY_U16:  return "u16";
    case TY_I32:  return "i32";
    case TY_U32:  return "u32";
    case TY_I64:  return "i64";
    case TY_U64:  return "u64";
    case TY_F32:  return "f32";
    case TY_F64:  return "f64";
    default:      return "?";
    }
}

void cf_rt_cap_list(FILE *out) {
    for (int i = CF_RT_CAP_NONE + 1; i < CF_RT_CAP_COUNT; i++) {
        const CfRtCapEntry *e = &s_caps[i];
        if (!e->name) continue;
        fprintf(out, "%-22s %s%s(", e->name, ty_name(e->ret_base), e->ret_ptr ? " *" : "");
        if (e->nparams == 0) {
            fprintf(out, "void");
        } else {
            for (uint8_t p = 0; p < e->nparams; p++)
                fprintf(out, "%s%s%s", p ? ", " : "", ty_name(e->param_base[p]),
                        e->param_ptr[p] ? " *" : "");
        }
        fprintf(out, ")");
        if (e->kind == CF_RT_KIND_CORE)      fprintf(out, "  [native only: compiled C]");
        else if (e->kind == CF_RT_KIND_LOWERED) fprintf(out, "  [netlist: C body]");
        else if (!e->verilog_ok)             fprintf(out, "  [native only]");
        if (e->summary) fprintf(out, "  -- %s", e->summary);
        fputc('\n', out);
    }
}
#endif

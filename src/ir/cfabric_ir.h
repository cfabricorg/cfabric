/* ============================================================================
 * CFabric — Shared Constants, 16-Byte FPGA Circuit Netlist IR & Static State
 * Static compiler tables and growable source buffers.
 * ============================================================================ */
#ifndef CFABRIC_IR_H
#define CFABRIC_IR_H

#include <float.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <setjmp.h>
#include <stdio.h>   /* FILE: cf_netlist_dump() */

#include "frontend/config.h"
#include "cf_str.h"
#include "cfabric.h"

#define SRC_BUF_INITIAL_SIZE (1024u * 1024u)

/* --- Static Table Capacities --- */
#define MAX_NODES         65534     /* 64K-2 netlist nodes (u16 before WIRE_NONE) */
#define MAX_VERILOG_BLOCKS 4096
#define MAX_CORES         32768      /* Up to 32768 compiled functions (IP Cores); kernel TUs with header inlines exceed 8192 */
#define STATIC_LABELS     65536
#define MAX_LABELS        (2 * STATIC_LABELS) /* Label IDs are shared across object batches */
#define MAX_FIXUPS        16384     /* Forward branch/call patch entries */
#ifdef CF_EMBED
/* Keep per-slot optimizer and register allocator frames within the
 * embedded API's 256 KiB stack budget. */
#define MAX_LOCALS        4096
#else
#define MAX_LOCALS        16384
#endif
#define PNR_WORDS         ((MAX_LOCALS + 63) / 64)  /* 64-bit words per Flip-Flop
                                     * liveness/def bitset.  These used to be a
                                     * hard-coded [2] (128 slots) while
                                     * MAX_LOCALS was 512, so any function with
                                     * >=128 live flip-flops indexed one word
                                     * past the end and corrupted the adjacent
                                     * basic block's row. */
#define MAX_GLOBALS       (INT16_MAX + 1u) /* Highest index fits LocalVar.global_idx */
#define MAX_EXTERNS       8192       /* Public declarations, including unused header declarations */
#define MAX_USER_SYMS     256       /* Up to 256 cf_add_symbol() host bindings */
#define MAX_STRUCTS       8192      /* Up to 8192 struct/union definitions (kernel TUs need ~2k+) */
#define MAX_TYPEDEFS      4096       /* Up to 4096 typedef aliases */
#define CF_IDENT_SIZE     1024       /* Identifier bytes, including the terminator */
#define MAX_CALL_ARGS     127       /* C99 minimum for arguments and parameters */
#define CF_PARAM_WORDS    ((MAX_CALL_ARGS + 63) / 64)

/* Is the *host ABI* Darwin?  Emitted code follows the host it will run on, and
 * CFabric only ever emits for the machine it was built on, so this is a
 * build-time decision. It cannot key on __APPLE__ alone: JIT builds omit
 * that macro so third-party code skips paths that need SDK headers (TIGR asks for
 * TargetConditionals.h).  __CFABRIC__ implies the host ABI, and a CFabric built
 * on another OS needs its own branch here.
 *
 * This is load-bearing, not cosmetic: the arm64 varargs convention differs.
 * Darwin passes them on the stack, Linux in registers -- keyed wrongly, a
 * variadic call silently passes its arguments in the wrong place (the JIT'd
 * compiler printed "hi 1868884960" for "hi %d" with 42). */
#if defined(__APPLE__) || (defined(__CFABRIC__) && defined(__CF_TARGET_DARWIN__))
#define CF_ABI_DARWIN 1
#else
#define CF_ABI_DARWIN 0
#endif

/* The host's long double, by significand width: 64 for x87's 80-bit
 * format, 113 for IEEE binary128.  A build may define it to stand in for
 * a host that it does not run on. */
#ifndef CF_HOST_LDBL_MANT_DIG
#define CF_HOST_LDBL_MANT_DIG LDBL_MANT_DIG
#endif

#if defined(__linux__) && defined(__aarch64__) && CF_HOST_LDBL_MANT_DIG == 113
#define CF_NATIVE_ARM_QUAD 1
#else
#define CF_NATIVE_ARM_QUAD 0
#endif

/* x86-64 SysV `long double` is x87 80-bit extended precision, stored in 16
 * bytes. Native execution requires matching host and target formats. */
#if defined(__x86_64__) && !defined(_WIN32) && CF_HOST_LDBL_MANT_DIG == 64
#define CF_NATIVE_X87_QUAD 1
#else
#define CF_NATIVE_X87_QUAD 0
#endif

/* The host's long double is x87's 80-bit format: x86-64 SysV, and MinGW. */
#if CF_HOST_LDBL_MANT_DIG == 64
#define CF_HOST_X87_LONG_DOUBLE 1
#else
#define CF_HOST_X87_LONG_DOUBLE 0
#endif

/* The host is x86-64 with IEEE binary128 long double, as Android has it,
 * which code generation for x86-64 does not have. */
#if defined(__x86_64__) && CF_HOST_LDBL_MANT_DIG == 113
#define CF_HOST_X64_BINARY128 1
#else
#define CF_HOST_X64_BINARY128 0
#endif

/* The host compiler is MinGW's, whose C types follow GCC's rules on Windows
 * where they are implementation-defined, rather than MSVC's. */
#ifdef __MINGW32__
#define CF_HOST_MINGW 1
#else
#define CF_HOST_MINGW 0
#endif

#define TOKEN_FLOAT128 2
#define TOKEN_FLOAT_LONG_DOUBLE 3
#define ARG_QUAD 0x80u
/* ARM64 four-double aggregate: OP_RET.in0 points at the payload.
 * On external calls the in2 OP_STACK_ADDR carries this marker. */
#define ARM64_HFA4D 0x40u
/* OP_ARG.next: a named argument that goes in the integer registers even if
 * it is floating point (a variadic callee on Windows arm64).  Variadic
 * arguments carry their position among the variadic ones instead. */
#define ARG_NAMED_IN_GPR 0xFFFEu
/* RV64 bare-metal fixed layout (see src/bm_rv64.c) */
#define BM_RV64_BASE        0x80000000ULL  /* 512-byte M-mode boot stub */
#define BM_RV64_DISPATCH    0x80000200ULL  /* SMP dispatcher window (512 B) */
#define BM_RV64_SYNC        0x80000400ULL  /* SMP handshake block (128 B) */
#define BM_RV64_CODE_BASE   0x80000480ULL  /* compiled code + literal pool */
#define BM_RV64_STR_BASE    0x80180000ULL  /* string literal pool */
#define BM_RV64_DATA_BASE   0x80200000ULL  /* global/static data arena */
#define BM_RV64_STACK_TOP   0x81000000ULL
#define BM_RV64_MAX_HARTS   8

/* RV32 bare-metal fixed layout (see src/bm_rv32.c).  QEMU virt DRAM starts at
 * 0x80000000 on both XLENs; the single-hart RV32 image keeps the RV64 map. */
#define BM_RV32_BASE        0x80000000u   /* 256-byte M-mode boot stub */
#define BM_RV32_CODE_BASE   0x80000100u   /* compiled code + literal pool */
#define BM_RV32_STR_BASE    0x80180000u   /* string literal pool */
#define BM_RV32_DATA_BASE   0x80200000u   /* global/static data arena */
#define BM_RV32_STACK_TOP   0x81000000u

/* PPC32 bare-metal layout for QEMU's `bamboo` machine (PPC440EP, big-endian).
 * The NS16550A console sits at 0xef600300. */
#define BM_PPC32_BASE       0x01000000u   /* 256-byte boot stub */
#define BM_PPC32_CODE_BASE  0x01000100u   /* compiled code + literal pool */
#define BM_PPC32_STACK_TOP  0x08000000u   /* top of the 128 MB RAM window */
#define BM_PPC32_UART       0xef600300u

/* MIPS32 bare-metal layout for QEMU's `malta` machine (big-endian, O32).
 * The image runs in kseg0 at 0x80000000; the FPGA 16550 UART is at
 * 0xbf000900 (physical 0x1f000900, connected to the third serial port). */
#define BM_MIPS32_BASE       0x80100000u   /* 256-byte boot stub (phys 0x100000,
                                            * clear of QEMU's 0x2000 argument block) */
#define BM_MIPS32_CODE_BASE  0x80100100u   /* compiled code + literal pool */
#define BM_MIPS32_STACK_TOP  0x88000000u   /* top of the 128 MB RAM window */
#define BM_MIPS32_UART       0xbf000900u
#define BM_MIPS32_UART_LSR   0x28u          /* 16550 line-status register (regshift 3) */

/* PlayStation 1 layout (MIPS R3000A, little-endian MIPS I).  The BIOS loads a
 * PS-X EXE payload at BM_PSX_BASE; the boot stub occupies the first
 * BM_PSX_STUB_SIZE bytes and the compiled code follows.  Main RAM is 2 MB. */
#define BM_PSX_BASE          0x80010000u
#define BM_PSX_STUB_SIZE     0x100u
#define BM_PSX_CODE_BASE     (BM_PSX_BASE + BM_PSX_STUB_SIZE)
#define BM_PSX_STACK_TOP     0x801FFFF0u
#define BM_PSX_RAM_TOP       0x80200000u
#define BM_PSX_TTY           0x1F802080u   /* PCSX-Redux debug output byte port */

/* Nintendo 64 layout (MIPS R4300i, big-endian MIPS III).  The cartridge IPL3
 * loads an ELF appended to the ROM into RDRAM and jumps to BM_N64_BASE. */
#define BM_N64_BASE          0x80000400u
#define BM_N64_STUB_SIZE     0x100u
#define BM_N64_CODE_BASE     (BM_N64_BASE + BM_N64_STUB_SIZE)
#define BM_N64_STACK_TOP     0x803FFFF0u
#define BM_N64_RDRAM_TOP     0x80400000u

/* OpenRISC 1000 bare-metal layout for QEMU's `or1k-sim` machine.  RAM starts
 * at 0; the first NS16550A console is at 0x90000000. */
#define BM_OR1K_BASE       0x00100000u   /* 256-byte boot stub */
#define BM_OR1K_CODE_BASE  0x00100100u   /* compiled code + literal pool */
#define BM_OR1K_STACK_TOP  0x08000000u   /* top of the 128 MB RAM window */
#define BM_OR1K_UART       0x90000000u
#define BM_OR1K_UART_LSR   0x05u          /* 16550 line-status register (regshift 0) */

/* Xtensa bare-metal layout for QEMU `-M sim -cpu dc232b` (the known-good test
 * vehicle).  Virtual RAM is the MMU window at 0xD0000000; the reset vector is
 * ROM at 0xFE000000.  The ELF writer places a reset stub there that jumps to
 * the entry stub at BM_XTENSA_CODE_BASE, followed by the emitted code. */
#define BM_XTENSA_ROM_BASE   0xFE000000ULL
#define BM_XTENSA_RAM_BASE   0xD0000000ULL
#define BM_XTENSA_CODE_BASE  0xD0001000ULL  /* 32-byte entry stub */
#define BM_XTENSA_CODE_START 0xD0001020ULL  /* emitted code + literal pools */
#define BM_XTENSA_STR_BASE   0xD0080000ULL
#define BM_XTENSA_DATA_BASE  0xD0100000ULL
#define BM_XTENSA_STACK_TOP  0xD7FFFFF0ULL

/* IA-32 bare-metal layout for QEMU `-kernel` (Multiboot1 ELF32).
 * 0x00100000 code + Multiboot header, 0x00180000 strings, 0x00400000 data,
 * stack growing down from 0x00800000. */
#define BM_X86_CODE_BASE    0x00100000ULL
#define BM_X86_STR_BASE     0x00180000ULL
#define BM_X86_DATA_BASE    0x00400000ULL
#define BM_X86_STACK_TOP    0x00800000ULL

#define JIT_BUF_SIZE      4194304   /* 4 MB executable JIT fabric slab */
/* Fixed-size SH-2 startup stubs (see bm_sh2.c).  The code base is the stub's
 * end, so these must agree with the emitter's address fixups. */
#define CF_SH2_ELF_STUB_LEN     32u
#define CF_SH2_SATURN_STUB_LEN  32u
/* Lazy-paged global/static data arena (address space only: untouched
 * pages are never faulted in, and it is zero-filled by mmap).  The Swift
 * frontend's static tables alone exceed 128 MiB when compiling the
 * compiler itself; linking CFabric needs ~1 GiB in total.  Kept under
 * 4 GiB so 32-bit data offsets cannot wrap. */
#define DATA_ARENA_SIZE   3221225472u

#define WIRE_NONE         0xFFFFu
#define REG_NONE          0xFFu
#define REG_SPILLED       0xFEu

/* Target Architectures */
#define ARCH_ARM64        0
#define ARCH_X64          1
#define ARCH_RV64         2
#define ARCH_WASM         3
#define ARCH_CUDA         4   /* NVIDIA: PTX loaded in-process via the CUDA driver */
#define ARCH_HIP          5   /* AMD: HIP C compiled in-process via hiprtc */
#define ARCH_METAL        6   /* Apple: MSL compiled in-process via the Metal framework */
#define ARCH_XTENSA       7   /* Espressif ESP32/S2/S3: Xtensa LX6/LX7, 32-bit ILP32 */
#define ARCH_Z80          8   /* Zilog Z80: 8-bit CPU, 16-bit addressing */

/* Z80 output platform, selected by the CLI/extension (see CFState.z80_machine). */
#define CF_Z80_MACHINE_GENERIC 0   /* CP/M, ZX Spectrum, Game Boy */
#define CF_Z80_MACHINE_CPC     1   /* Amstrad CPC 464/664 */
#define CF_Z80_MACHINE_MSX1    2   /* MSX1 (TMS9918A) */
#define CF_Z80_MACHINE_MSX2    3   /* MSX2 (V9938) */
#define ARCH_6502         9   /* MOS 6502: 8-bit CPU, 16-bit addressing */
#define ARCH_M68K         10  /* Motorola 68000: 32-bit big-endian ILP32 */
#define ARCH_X86          11  /* Intel IA-32: 32-bit little-endian ILP32 */
#define ARCH_I8086        12  /* Intel 8086: 16-bit real-mode MS-DOS .COM */
#define ARCH_PDP11        13  /* Digital PDP-11: 16-bit, 64 KiB, DL11 console */
#define ARCH_ARM32        14  /* ARM 32-bit AArch32 (ARMv7-A): 32-bit little-endian ILP32 */
#define ARCH_RV32         15  /* RISC-V 32-bit (RV32IMAFD): 32-bit little-endian ILP32 */
#define ARCH_PPC32        16  /* PowerPC 32-bit (G2/440, big-endian): ILP32 */
#define ARCH_MIPS32       17  /* MIPS32 (big-endian, O32 ABI): ILP32 */
#define ARCH_OR1K         18  /* OpenRISC 1000 (big-endian): ILP32 */
#define ARCH_JVM          19  /* JVM: classfile v49, shadow-heap C99 subset */
#define ARCH_LLVM         20  /* Readable LP64 LLVM IR for Clang. */
#define ARCH_S390X        21  /* IBM z/Architecture (big-endian LP64): Linux, z/OS */
#define ARCH_65816        22  /* WDC 65C816: 16-bit 6502-compatible, ILP16 */
#define ARCH_6809         23  /* Motorola 6809: 16-bit big-endian, Vectrex */
#define ARCH_SH2          24  /* Hitachi SuperH SH-2 (SH7604): 32-bit big-endian ILP32 */
#define ARCH_AVR          25  /* AVR5, ATmega328P */
#define ARCH_LOONGARCH64  26  /* LoongArch LA64, LP64D */
#define ARCH_BPF          27  /* Linux little-endian eBPF */
#define ARCH_SBPF         28  /* Solana sBPF v0 */

/* IA-32 instruction-set level.  i386 is the architectural baseline; i686 is
 * the P6 (Pentium Pro) level, which adds cmov, bswap and fcmov.  The level is
 * a codegen gate, not a different ABI. */
#define CF_CPU_RV32IMC   5
#define CF_CPU_RV32IMAC  6
#define CF_CPU_DEFAULT    0
#define CF_CPU_X86_I386   1
#define CF_CPU_X86_I686   2
#define CF_CPU_DOS_386    3   /* MS-DOS 16-bit real mode, 80386 instructions */
#define CF_CPU_DOS_8086   4   /* strict Intel 8086 instruction set */

#if defined(__aarch64__) || defined(_M_ARM64)
#define HOST_ARCH         ARCH_ARM64
#elif defined(__x86_64__) || defined(_M_X64)
#define HOST_ARCH         ARCH_X64
#elif defined(__riscv) && (__riscv_xlen == 64)
#define HOST_ARCH         ARCH_RV64
#else
#error "CFabric requires an ARM64 (AArch64), x86-64, or RISC-V 64-bit host"
#endif

/* Target operating systems.  The code generator has always followed the host
 * ABI; cross-compilation needs the ABI separated from the host it is running
 * on.  Bare-metal and WebAssembly outputs keep the host OS value because their
 * ABIs are selected by target_arch, not by the hosted C runtime. */
enum CfTargetOs {
    CF_OS_LINUX = 0,
    CF_OS_DARWIN,
    CF_OS_WINDOWS,
    CF_OS_FREEBSD,
    CF_OS_NETBSD,
    CF_OS_OPENBSD,
    CF_OS_DRAGONFLY,
    CF_OS_DOS,
    CF_OS_ZOS,       /* z/OS UNIX System Services (ELF64, OS linkage) */
    CF_OS_SOLANA,
    CF_OS_NONE,
};

#if defined(__APPLE__)
#define HOST_OS CF_OS_DARWIN
#elif defined(_WIN32)
#define HOST_OS CF_OS_WINDOWS
#else
#define HOST_OS CF_OS_LINUX
#endif

/* CLI Flags */
#define CLI_DUMP_NETLIST  (1u << 0)
#define CLI_DUMP_DISASM   (1u << 1)
#define CLI_DUMP_STATS    (1u << 2)
#define CLI_INLINE_CODE   (1u << 3)
#define CLI_BARE_METAL    (1u << 4)
#define CLI_VERILOG       (1u << 5)
#define CLI_ZBB           (1u << 6)   /* RV64 only: use Zbb (cpop/ctz) instead of SWAR */
#define CLI_WASM_NAMES    (1u << 7)   /* emit the wasm "name" custom section */
#define CLI_EMIT_ONLY     (1u << 8)   /* native: emit but do not execute (tooling/triage) */
#define CLI_LINK          (1u << 9)   /* multiple sources: separate compilation + link */
#define CLI_HOSTED_EXE    (1u << 10)  /* write a native user-space executable */
#define CLI_HOSTED_OBJ    (1u << 11)  /* write a native relocatable object */
#define CLI_PIC           (1u << 12)  /* expose -fPIC preprocessor macros */
#define CLI_HOSTED        (CLI_HOSTED_EXE | CLI_HOSTED_OBJ)
#define CLI_GPU_DUMP      (1u << 13)  /* write GPU source instead of launching */
#define CLI_GPU_RUN       (1u << 14)
#define CLI_GPU_PERSIST   (1u << 15)
#define CLI_GPU_AUTOLOOP  (1u << 16)  /* rewrite counted loops as GPU threads */
#define CLI_GPU_KERNEL    (1u << 17)  /* emit only the named kernel core */
#define CLI_GPU_SERIAL_LOOP (1u << 18) /* auto-loop declined the source */
#define CLI_DENSITY       (1u << 19) /* prefer compact instruction encodings (per-target) */
#define CLI_HEATMAP       (1u << 20) /* print component & wire heat map summary */
#define CLI_CHECKED       (1u << 21) /* verify the opt-in frontend subset */
#if CF_FRONTEND_VALA
#define CLI_CHECKED_VIEWS (1u << 22) /* verify Vala local array views */
#endif
#define CLI_VERILOG_COMB_DIV (1u << 23) /* --verilog: keep single-cycle combinational / and % */
#define CLI_VERILOG_STREAM   (1u << 24) /* --verilog: emit in_valid/in_ready/out_valid/out_ready */
#define CLI_OVERFLOW      (1u << 23) /* trap on signed integer overflow */
#define CLI_TIMING        (1u << 24) /* print static timing (long/short path) per core */
#define CLI_GC_FUNCTIONS  (1u << 25) /* discard functions unreachable from output roots */
#define CLI_TFORTH_UNSAFE (1u << 26) /* allow raw TForth extern declarations */
#define CLI_TFORTH_DIRECT (1u << 27) /* lower supported TForth words directly */
#define CLI_RT_SYNTH      (1u << 28) /* --rt=synth: use synthesized CORE units where they exist */
#define CLI_RT_EMBEDDED   (1u << 29) /* --rt=embedded was asked for explicitly */
#define CLI_SHARED        (1u << 30) /* shared library with host-controlled lifetime */
#define CLI_DEBUG         (1u << 31) /* native DWARF line tables */
#define CF_X64_FIX_MACHO_TLS 15u     /* x86-64 Mach-O TLV descriptor displacement */
#define CF_X64_FIX_TLS_INDEX 16u     /* x86-64 PE TLS module-index displacement */
#define CF_X86_FIX_TLS_INDEX 10u     /* IA-32 PE TLS module-index absolute */
#define CF_TFORTH_RESULT_LENGTH "__tf_result_len" /* first parameter of a private owned result */

/* ============================================================================
 * Token Struct (16 bytes)
 * ============================================================================ */
/* Keep tokens at 16 bytes even for large embedded runtime sources. */
#define CF_TOKEN_MAX_LEN 0xffffffu
typedef struct {
    uint32_t kind : 8;
    uint32_t len : 24;
    uint32_t line;
    int64_t  val;     /* int64 / f64 bit-pattern / offset into pp_buf or str_pool */
} Token;

enum TokKind {
    TOK_EOF = 0,
    TOK_INT,          /* val = int64 value, len = suffix flags (1=U, 2=L/LL) */
    TOK_FLOAT,        /* val = f64 bits, or string-pool offset for TOKEN_FLOAT128 */
    TOK_CHAR,         /* val = value, len = 1 (int), or the base type + 1 of L'', u'' or U'' */
    TOK_STR,          /* val = offset into g_cf.str_pool, len = byte length (excl NUL) */
    TOK_IDENT,        /* val = offset into g_cf.pp_buf, len = ident len */
    TOK_WSTR,         /* L"", u"" or U"": val = str_pool offset | element base type << 32,
                         len = code units (excl the terminating one) */
    TOK_META_STR = 7, /* compiler metadata (inline asm templates/constraints):
                         val = offset into g_cf.meta_pool, never emitted */

    /* Keywords */
    TOK_KW_VOID = 10,
    TOK_KW_BOOL,
    TOK_KW_CHAR,
    TOK_KW_SHORT,
    TOK_KW_INT,
    TOK_KW_LONG,
    TOK_KW_SIGNED,
    TOK_KW_UNSIGNED,
    TOK_KW_FLOAT,
    TOK_KW_DOUBLE,
    TOK_KW_STRUCT,
    TOK_KW_UNION,
    TOK_KW_ENUM,
    TOK_KW_TYPEDEF,
    TOK_KW_CONST,
    TOK_KW_STATIC,
    TOK_KW_EXTERN,
    TOK_KW_INLINE,
    TOK_KW_RESTRICT,
    TOK_KW_VOLATILE,
    TOK_KW_REGISTER,
    TOK_KW_IF,
    TOK_KW_ELSE,
    TOK_KW_WHILE,
    TOK_KW_DO,
    TOK_KW_FOR,
    TOK_KW_SWITCH,
    TOK_KW_CASE,
    TOK_KW_DEFAULT,
    TOK_KW_BREAK,
    TOK_KW_CONTINUE,
    TOK_KW_GOTO,
    TOK_KW_RETURN,
    TOK_KW_SIZEOF,
    TOK_KW_ALIGNOF,
    TOK_KW_ALIGNAS,
    TOK_KW_TRUE,
    TOK_KW_FALSE,
    TOK_KW_NULL,

    /* Single-char punctuation & operators */
    TOK_LPAREN = 60,
    TOK_RPAREN,
    TOK_LBRACE,
    TOK_RBRACE,
    TOK_LBRACK,
    TOK_RBRACK,
    TOK_SEMI,
    TOK_COMMA,
    TOK_DOT,
    TOK_COLON,
    TOK_QUEST,
    TOK_PLUS,
    TOK_MINUS,
    TOK_STAR,
    TOK_SLASH,
    TOK_PERCENT,
    TOK_AMP,
    TOK_PIPE,
    TOK_CARET,
    TOK_TILDE,
    TOK_BANG,
    TOK_ASSIGN,
    TOK_LT,
    TOK_GT,

    /* Multi-char operators */
    TOK_ARROW = 90,   /* -> */
    TOK_INC,          /* ++ */
    TOK_DEC,          /* -- */
    TOK_LSHIFT,       /* << */
    TOK_RSHIFT,       /* >> */
    TOK_LE,           /* <= */
    TOK_GE,           /* >= */
    TOK_EQ,           /* == */
    TOK_NE,           /* != */
    TOK_LAND,         /* && */
    TOK_LOR,          /* || */
    TOK_PLUSEQ,       /* += */
    TOK_MINUSEQ,      /* -= */
    TOK_STAREQ,       /* *= */
    TOK_SLASHEQ,      /* /= */
    TOK_PERCENTEQ,    /* %= */
    TOK_AMPEQ,        /* &= */
    TOK_PIPEEQ,       /* |= */
    TOK_CARETEQ,      /* ^= */
    TOK_LSHIFTEQ,     /* <<= */
    TOK_RSHIFTEQ,     /* >>= */
    TOK_ELLIPSIS,     /* ... */
    TOK_KW_ATOMIC,
    TOK_KW_COMPLEX,
    TOK_IMAG,         /* imaginary floating constant: val/len encoded as TOK_FLOAT */
    TOK_OBJC_AT,
    TOK_VIRTUAL_EXTERN /* Like extern, with a pointer to a precomputed prototype in val. */
};

/* ============================================================================
 * 16-Byte Flat FPGA Circuit Netlist Node
 * ============================================================================ */
#define FLAG_LIVE    0x01u
#define FLAG_PURE    0x02u
#define FLAG_NONNEG  0x04u
#define FLAG_BOOL    0x08u
#define FLAG_PINNED  0x10u
#define FLAG_COLD    0x10u   /* OP_LABEL: rarely reached, emitted after the rest */
#define FLAG_DEAD    0x20u
#define FLAG_FLOAT   0x40u   /* Wire carries FP value (d-reg/xmm-reg) */
#define FLAG_F32     0x80u   /* Combined with FLAG_FLOAT: 32-bit float (else f64) */

typedef struct {
    uint8_t  op;
    uint8_t  flags;
    uint8_t  reg;     /* 0..31 GPR, 32..63 FP/XMM, REG_SPILLED, REG_NONE */
    uint8_t  aux;     /* CC_*, shift/scale, mem_kind|scale, arg_reg_idx */
    uint16_t in0;
    uint16_t in1;
    uint16_t in2;
    uint16_t next;    /* spill slot, imm2, vararg_slot, or extra count */
    int32_t  imm;     /* const_pool idx, byte offset, label_id, slot, core/extern id */
} Node;

/* Physical register encoding helpers */
#define REG_IS_FP(r)     ((r) >= 32 && (r) < 64)
#define REG_FP_NUM(r)    ((r) - 32)
#define REG_MAKE_FP(n)   ((uint8_t)(32 + (n)))

/* Condition Codes (portable across ARM64, x86-64, Verilog) */
enum CondCode {
    CC_EQ = 0,        /* == */
    CC_NE = 1,        /* != */
    CC_LT = 2,        /* <  (signed) */
    CC_LE = 3,        /* <= (signed) */
    CC_GT = 4,        /* >  (signed) */
    CC_GE = 5,        /* >= (signed) */
    CC_LO = 6,        /* <  (unsigned) */
    CC_LS = 7,        /* <= (unsigned) */
    CC_HI = 8,        /* >  (unsigned) */
    CC_HS = 9,        /* >= (unsigned) */
    /* Negated ordered floating-point comparisons (unordered compares true).
     * These are produced only where the backend can honor NaN semantics. */
    CC_NGT = 10,      /* !(>)  */
    CC_NGE = 11,      /* !(>=) */
    CC_NLT = 12,      /* !(<)  */
    CC_NLE = 13       /* !(<=) */
};

/* SIMD Vector Lane Kinds (stored in aux of OP_V*). VEC_F32x8 is
 * 256-bit and only produced for x86-64 targets with AVX enabled. */
enum VecKind {
    VEC_I8x16 = 0,
    VEC_I32x4 = 1,
    VEC_F32x4 = 2,
    VEC_F64x2 = 3,
    VEC_I64x2 = 4,
    VEC_F32x8 = 5
};

static inline uint32_t cf_vec_bytes(uint8_t kind) {
    return kind == VEC_F32x8 ? 32u : 16u;
}

/* Memory width & signedness kinds (stored in aux & 0x0F of OP_MEM_LD/ST) */
enum MemKind {
    MEM_I8  = 0,
    MEM_U8  = 1,
    MEM_I16 = 2,
    MEM_U16 = 3,
    MEM_I32 = 4,
    MEM_U32 = 5,
    MEM_I64 = 6,
    MEM_F32 = 7,
    MEM_F64 = 8
};

static inline uint8_t cf_mem_width(uint8_t kind) {
    static const uint8_t widths[] = {1, 1, 2, 2, 4, 4, 8, 4, 8};
    return widths[kind];
}

#define MEM_AUX(kind, scale)  ((uint8_t)(((kind) & 0x0F) | (((scale) & 0x03) << 4)))
#define MEM_AUX_KIND(aux)     ((aux) & 0x0F)
#define MEM_AUX_SCALE(aux)    (((aux) >> 4) & 0x03)
#define MEM_AUX_VOLATILE      0x40u
/* Private transient result tuple. A callee writes aligned words and returns
 * the base. Callers must consume them immediately through the call wire.
 * Ordered like volatile memory, but unused result lanes can be discarded. */
#define MEM_AUX_RESULT        0x80u

/* Netlist Opcodes */
enum NetOp {
    OP_NOP = 0,
    OP_CONST,         /* imm = const_pool idx */
    OP_COPY,          /* in0 */

    /* Combinational Integer LUT Ops (pure) */
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_SDIV,          /* C signed truncating division */
    OP_SMOD,          /* C signed remainder */
    OP_UDIV,          /* C unsigned division */
    OP_UMOD,          /* C unsigned remainder */
    OP_AND,
    OP_OR,
    OP_XOR,
    OP_SHL,
    OP_ASR,           /* signed arithmetic right shift */
    OP_LSR,           /* unsigned logical right shift */
    OP_NEG,
    OP_BITNOT,
    OP_LNOT,
    OP_ABS,
    OP_POPCNT,        /* 64-bit population count */
    OP_CTZ,           /* 64-bit count trailing zeros (64 if 0) */
    OP_CMP,           /* in0 <aux:CC> in1 -> 0/1 */

    /* Width Sign / Zero Extensions (pure) */
    OP_SXTB,
    OP_SXTH,
    OP_SXTW,
    OP_UXTB,
    OP_UXTH,
    OP_UXTW,

    /* FPGA Branchless MUX, DSP Slices & Immediate Peepholes (pure) */
    OP_MUX,           /* in2 ? in0 : in1 (int, f32, or f64) */
    OP_MUX_CMP_IMM,   /* (in2 <aux:CC> imm) ? in0 : in1 */
    OP_MUX_TST1,      /* (in2 & 1) == 0 ? in0 : (in1 + aux)  (aux=0: csel, aux=1: csinc!) */
    OP_DSP_MADD,      /* in0 * in1 + in2 */
    OP_DSP_MSUB,      /* in2 - in0 * in1 */
    OP_DSP_ADD_SHL,   /* in0 + (in1 << aux) */
    OP_DSP_ADD_ASR,   /* in0 + (in1 >>s aux) */
    OP_SMULH,         /* signed high 64 bits of (in0 * in1) */
    OP_MULHI32,       /* unsigned high 32 bits of the 32x32 product */
    OP_SHL_IMM,       /* in0 << aux */
    OP_ASR_IMM,       /* in0 >>s aux */
    OP_LSR_IMM,       /* in0 >>u aux */
    OP_AND_IMM,       /* in0 & const[imm] */
    OP_ADD_IMM,       /* in0 + imm */
    OP_SUB_IMM,       /* in0 - imm */
    OP_CMP_IMM,       /* in0 <aux:CC> imm -> 0/1 */

    /* IEEE-754 Floating-Point Hardware Ops (pure; FLAG_FLOAT [+ FLAG_F32]) */
    OP_FADD,
    OP_FSUB,
    OP_FMUL,
    OP_FDIV,
    OP_FNEG,
    OP_FABS,
    OP_FSQRT,
    OP_FFLOOR,
    OP_FMIN,          /* IEEE-754 min (in0 < in1 ? in0 : in1) */
    OP_FMAX,          /* IEEE-754 max (in0 > in1 ? in0 : in1) */
    OP_FCMP,          /* in0 <aux:CC> in1 -> int 0/1 */
    OP_DSP_FMADD,     /* in0 * in1 + in2 */
    OP_DSP_FMSUB,     /* in2 - in0 * in1 */
    OP_ITOF,          /* signed int64 -> f64/f32 */
    OP_UTOF,          /* unsigned uint64 -> f64/f32 */
    OP_FTOI,          /* f64/f32 -> signed int64 (trunc) */
    OP_FTOU,          /* f64/f32 -> unsigned uint64 (trunc) */
    OP_F32_TO_F64,
    OP_F64_TO_F32,

    /* Flip-Flops (Local Variables) */
    OP_FFLOP_RD,      /* imm = local_slot */
    OP_FFLOP_WR,      /* imm = local_slot, in0 = wire */

    /* Addresses & Typed Memory */
    OP_STACK_ADDR,    /* imm = offset within core's local_mem frame */
    OP_GLOB_ADDR,     /* imm = data arena byte offset, aux = initializer destination */
    OP_STR_ADDR,      /* imm = byte offset within g_cf.str_pool */
    OP_CORE_ADDR,     /* imm = core_id -> runtime JIT code pointer */
    OP_MEM_LD,        /* in0 = base, in1 = idx/WIRE_NONE, imm = off, aux = MEM_AUX */
    OP_MEM_ST,        /* in0 = base, in1 = idx/WIRE_NONE, in2 = val, imm = off, aux = MEM_AUX */

    /* Control Flow & IP Cores */
    OP_LABEL,         /* imm = label_id */
    OP_JMP,           /* imm = label_id */
    OP_BRZ,           /* if in0 == 0 goto label[imm] */
    OP_BRNZ,          /* if in0 != 0 goto label[imm] */
    OP_BR_CMP,        /* if (in0 <aux:CC> in1) goto label[imm] */
    OP_BR_CMP_IMM,    /* if (in0 <aux:CC> (int16_t)next) goto label[imm] */
    OP_BR_FCMP,       /* if (fp in0 <aux:CC> in1) goto label[imm] */
    OP_ARG,           /* in0 = val, aux = reg_idx, next = vararg_slot(0xFFFF if fixed), imm = scalar size if known */
    OP_CORE_CALL,     /* imm = core_id, aux = nargs, next = nvarargs */
    OP_CORE_TAIL,     /* imm = core_id, aux = nargs */
    OP_EXTERN_CALL,   /* imm = extern_id, aux = nargs, next = nvarargs */
    OP_CALL_IND,      /* in0 = fn ptr wire, aux = nargs, next = nvarargs */
    OP_RET,           /* in0 = return wire or WIRE_NONE */
    OP_VA_BASE,       /* aux = enum VaArea; imm = bytes past the start of that area */

    /* 128-bit SIMD Vector Ops (NEON on ARM64 / SSE2+SSE4.1 on x86-64; FLAG_FLOAT) */
    OP_VLOAD,         /* 128-bit load: in0=base, in1=idx/WIRE_NONE, imm=off */
    OP_VSTORE,        /* 128-bit store: in0=base, in1=idx/WIRE_NONE, in2=val, imm=off */
    OP_VSPLAT,        /* broadcast scalar in0 to 128-bit lane kind aux=VEC_* */
    OP_VADD,          /* 128-bit lane add (aux=VEC_*), imm=1 for ARM64 pairwise byte add */
    OP_VSUB,          /* 128-bit lane sub (aux=VEC_*) */
    OP_VMUL,          /* 128-bit lane mul (aux=VEC_*) */
    OP_VFMA,          /* 128-bit in2 + in0 * in1 (aux=VEC_F32x4/VEC_F64x2) */
    OP_VBIT,          /* 128-bit bitwise: aux=0:AND, 1:OR, 2:XOR */
    OP_VMIN,          /* 128-bit lane min (aux=VEC_I32x4/VEC_F32x4/VEC_F64x2) */
    OP_VMAX,          /* 128-bit lane max (aux=VEC_I32x4/VEC_F32x4/VEC_F64x2) */
    OP_VCMPEQZ,       /* lane equality mask against zero, or ARM64 byte vector in1; imm=1 for unsigned >= */
    OP_VHSUM,         /* horizontal sum of 128-bit in0 (aux=VEC_*) -> scalar;
                       * imm = OP_VMIN/OP_VMAX reduces VEC_I32x4 with that instead */
    OP_VPADAL,        /* in0 = accumulator, in1 = u8x16 source: acc += pairwise-widen(src)
                       * into u32x4 lanes (aux = VEC_I8x16) or u64x2 lanes (aux = VEC_I64x2) */
    OP_VPACK2,        /* pack two f64 scalars (in0, in1) into VEC_F64x2 */
    OP_VFCMP_LE,      /* 128-bit lane in0 <= in1 -> all-ones/0 mask (aux=VEC_F64x2) */
    OP_VANY,          /* non-zero GPR for a nonempty vector comparison mask.
                       * imm=4 packs ARM64 byte predicates into 4 bits per lane */
    /* Bare-Metal MMIO & CPU Intrinsics */
    OP_PEEK8,
    OP_PEEK32,
    OP_PEEK64,
    OP_POKE8,
    OP_POKE32,
    OP_POKE64,
    OP_INB,
    OP_OUTB,
    OP_OUTW,
    OP_TIMER_TICKS,
    OP_TIMER_FREQ,
    OP_WFI,
    OP_POWEROFF,

    /* Kernel/trap intrinsics (cfabric/kernel.h):
     *   OP_CSR_READ   imm = CSR number, result = value
     *   OP_CSR_WRITE/SET/CLEAR  imm = CSR number, in0 = value
     *   OP_IRQ_ENABLE/DISABLE   architecturally enable/disable interrupts
     *   OP_CTX_SWITCH in0 = &old_sp slot, in1 = new_sp
     * RISC-V implements every op here; other backends add their own
     * equivalent (ARM32 CP15/CPSR, x64 sti/cli) as support lands. */
    OP_CSR_READ,
    OP_CSR_WRITE,
    OP_CSR_SET,
    OP_CSR_CLEAR,
    OP_IRQ_ENABLE,
    OP_IRQ_DISABLE,
    OP_CTX_SWITCH,
    OP_LIDT,          /* x86-64: load a 10-byte IDT descriptor (in0) */
    OP_LGDT,          /* x86-64: load a 10-byte GDT descriptor (in0) */
    OP_LTR,           /* x86-64: load task register (in0 = selector) */
    OP_SET_CR3,       /* x86-64: load CR3 (in0 = page table root) */
    OP_CP15_READ,     /* ARM32: imm = cp15 encoding, result = MRC value */
    OP_CP15_WRITE,    /* ARM32: imm = cp15 encoding, in0 = MCR value */
    OP_MRS_CPSR,      /* ARM32: read CPSR */
    OP_A64_SYSREG_READ,  /* ARM64: imm = packed sysreg encoding, result = MRS value */
    OP_A64_SYSREG_WRITE, /* ARM64: imm = packed sysreg encoding, in0 = MSR value */
    OP_A64_ISB,          /* ARM64: instruction synchronization barrier */
    OP_A64_TLBI_VMALLE1, /* ARM64: dsb ish; tlbi vmalle1; dsb ish; isb */
    OP_SYSCALL,       /* in0=nr, in1=arg; result = syscall return value */
    OP_ENTER_USER,    /* in0=entry, in1=user sp; drop to user mode (no return) */

    OP_LABEL_ADDR,    /* void * address of label imm */
    OP_JMP_IND,       /* jump to the address in in0 */
    OP_SWITCH_TBL,    /* dense jump table: in0 = value, imm = switch_tables index */
    OP_ATOMIC_LD,     /* aux = MemKind, imm = memory order */
    OP_ATOMIC_ST,
    OP_ATOMIC_ADD,    /* return the old value */
    OP_COMPILER_BARRIER,
    OP_BREAKPOINT,    /* imm = ARM64 breakpoint immediate */
    OP_CLZ,           /* 64-bit count leading zeros (64 if 0) */
    OP_ALLOCA,        /* in0 = size, returns a pointer into this function's stack */
    OP_ATOMIC_RMW,    /* aux = MemKind, imm = memory order and AtomicRmw */
    OP_ATOMIC_CAS,    /* in0 = object, in1 = expected pointer, in2 = desired */
    OP_ATOMIC_FENCE,  /* imm = memory order */
    OP_TLS_ADDR,      /* imm = thread-local symbol ID, aux = extern */
    OP_MEM_BLOCK,     /* in0 = destination, in1 = source or WIRE_NONE for zero, imm = byte count */
    OP_ASM_FIXED,     /* imm = instruction bits, aux = encoded byte count */
    OP_ARM64_ASM_REG, /* imm = instruction bits with registers supplied by PnR */
    OP_ASM_BYTES,     /* imm = string-pool offset + 1, aux = encoded byte count */
    OP_X86_ASM_STAGE, /* in0 = value, imm = physical IA-32 register to load it into */
    OP_X86_ASM_STORE, /* in0 = physical IA-32 register, imm = frame offset to store it to */
    OP_RET_ADDR,      /* aux = frame level; returns the caller's return address */
    OP_X87,           /* aux = enum X87Op; x86-64 extended-precision `long double`.
                       * Arithmetic/conversions write a 16-byte result slot in
                       * in2; comparisons/truth/conversions to scalars produce
                       * the node's own result wire. */
    OP_ARM64_PTRAUTH, /* in0 = value, in1 = modifier, imm = PtrauthOperation | key << 4 */
    OP_FRAME_ADDR,    /* imm = frame level; returns the frame pointer at that level */
    OP_REG_READ,      /* imm = physical register; result is its current value */
    OP_REG_WRITE,     /* imm = physical register; in0 = value to write there */
    OP_ASM_SECTION_DATA, /* imm = CfAsmSecChunk index (inline-asm .pushsection data) */
    OP_VBF16_F32,     /* widen low (imm=0) or high (imm=1) four BF16 lanes of in0 */
    OP_F16_F32, OP_VF16_F32, /* ARM64 IEEE half widening, scalar or low/high four lanes */
    OP_BITS_F32,      /* move low 32 integer bits into an FP32 register unchanged */
    OP_DOT_F32,       /* FP32 pointers in0/in1 and a positive element count in2 */
    OP_VBYTESET,      /* ARM64: mask lanes where in1[in0 & 15] intersects in2[in0 >> 4] */
    OP_COUNT
};

/* Sub-operations of OP_X87.  A `long double` value is the address of a
 * 16-byte x87 extended-precision object, exactly like TY_F128 on ARM64. */
enum X87Op {
    X87_ADD, X87_SUB, X87_MUL, X87_DIV, X87_NEG,
    X87_CMP_EQ, X87_CMP_NE, X87_CMP_LT, X87_CMP_LE, X87_CMP_GT, X87_CMP_GE,
    X87_TRUTH,
    X87_FROM_F64, X87_FROM_F32, X87_TO_F64, X87_TO_F32,
    X87_FROM_I64, X87_FROM_U64, X87_TO_I64, X87_TO_U64,
};

static inline bool cf_op_is_atomic(uint8_t op) {
    return (op >= OP_ATOMIC_LD && op <= OP_ATOMIC_ADD) ||
           (op >= OP_ATOMIC_RMW && op <= OP_ATOMIC_FENCE);
}

enum AtomicRmw { ATOMIC_RMW_ADD, ATOMIC_RMW_SUB, ATOMIC_RMW_AND,
                 ATOMIC_RMW_OR, ATOMIC_RMW_XOR, ATOMIC_RMW_EXCHANGE,
                 ATOMIC_RMW_C11_ADD, ATOMIC_RMW_C11_SUB };
#define ATOMIC_ORDER_BITS 3

static inline bool cf_op_is_inline_asm(uint8_t op) {
    return op == OP_COMPILER_BARRIER || op == OP_BREAKPOINT ||
           op == OP_ASM_FIXED || op == OP_ARM64_ASM_REG || op == OP_ARM64_PTRAUTH ||
           op == OP_ASM_BYTES || op == OP_X86_ASM_STAGE || op == OP_X86_ASM_STORE;
}

/* Trap/context intrinsics are opaque barriers to every generic optimizer
 * pass: they read and write architectural state outside the C memory
 * model and must never be hoisted, duplicated, speculated or reordered. */
static inline bool cf_op_is_arch_sys(uint8_t op) {
    return op >= OP_CSR_READ && op <= OP_ENTER_USER;
}

static inline bool cf_op_is_opaque(uint8_t op) {
    return cf_op_is_inline_asm(op) || cf_op_is_arch_sys(op);
}

/* Pointer authentication; an authentication failure traps as arm64e's does. */
enum PtrauthOperation { PTRAUTH_SIGN, PTRAUTH_AUTH, PTRAUTH_STRIP, PTRAUTH_SIGN_GENERIC };

static inline bool cf_mem_is_volatile(const Node *node) {
    return (node->op == OP_MEM_LD || node->op == OP_MEM_ST) && (node->aux & (MEM_AUX_VOLATILE | MEM_AUX_RESULT));
}

/* ============================================================================
 * Compact C99 Type System Representation
 * ============================================================================ */
enum BaseType {
    TY_VOID = 0,
    TY_BOOL,
    TY_I8,
    TY_U8,
    TY_I16,
    TY_U16,
    TY_I32,
    TY_U32,
    TY_I64,
    TY_U64,
    TY_F32,
    TY_F64,
    TY_F128,
    TY_I128,
    TY_U128,
    TY_STRUCT_BASE = 16,  /* Translation-unit records start here. */
    /* The va_list record: AAPCS64's, or SysV x86-64's __va_list_tag. */
    TY_ARM_VA_LIST = TY_STRUCT_BASE + MAX_STRUCTS
};

typedef struct {
    uint16_t base;        /* enum BaseType or TY_STRUCT_BASE + struct_id */
    uint16_t fn_sig;      /* 0 = ordinary type, otherwise function signature index + 1 */
    uint8_t  ptr_depth;   /* 0 = value, 1 = T*, 2 = T**, ... */
    uint8_t  is_array:1;  /* 1 if array type (decays to pointer in rvalue) */
    uint8_t  unsupported_long_double:1; /* long double computed as double, its own format being unsupported */
    uint8_t  :2;
    uint8_t  ptr_to_arr:4;/* Pointer layers outside the array shape */
    uint32_t alignment;   /* scalar typedef override, or 0 for natural alignment */
    uint8_t  atomic_level; /* atomic qualifier at pointer depth + 1, or zero */
    uint32_t array_len;   /* Element count of the outermost array dimension */
    uint32_t inner_shape; /* Index + 1 of the remaining dimensions, or zero */
    uint32_t volatile_quals; /* C qualifier list, outermost depth first */
    uint32_t const_quals;    /* Bit d set when pointer depth d is const-qualified */
} CType;

enum AtomicOrder {
    ATOMIC_RELAXED, ATOMIC_CONSUME, ATOMIC_ACQUIRE,
    ATOMIC_RELEASE, ATOMIC_ACQ_REL, ATOMIC_SEQ_CST,
};

typedef struct {
    CType   ret_type;
    uint32_t param_offset;
    uint8_t num_params;
    uint8_t is_variadic;
    uint8_t no_prototype;  /* old-style (K&R) parameter list: calls need not match */
} FnSig;

typedef struct {
    uint64_t nonnull_params[CF_PARAM_WORDS];
    bool returns_nonnull;
} FnNullability;

typedef struct {
    CfStr    name;
    uint32_t quad_offset; /* Stack offset for a binary128 parameter. */
} FunctionParam;

typedef struct {
    uint64_t stack, gr_top, vr_top;
    int32_t gr_offs, vr_offs;
} ArmVaList;

static inline bool ty_is_float(CType t) {
    return t.ptr_depth == 0 && !t.is_array && (t.base == TY_F32 || t.base == TY_F64);
}
static inline bool ty_is_f32(CType t) {
    return t.ptr_depth == 0 && !t.is_array && t.base == TY_F32;
}
static inline bool ty_is_quad(CType t) {
    return t.ptr_depth == 0 && !t.is_array && t.base == TY_F128;
}
/* __int128 values travel as 16-byte memory objects (like TY_F128 slots);
 * arithmetic on them is rejected by the synthesizer for now. */
static inline bool ty_is_128int(CType t) {
    return t.ptr_depth == 0 && !t.is_array && (t.base == TY_I128 || t.base == TY_U128);
}
static inline bool ty_is_ptr_or_arr(CType t) {
    return t.ptr_depth > 0 || t.is_array != 0;
}
static inline bool ty_is_unsigned(CType t) {
    if (t.ptr_depth > 0 || t.is_array) return true;
    return t.base == TY_BOOL || t.base == TY_U8 || t.base == TY_U16 ||
           t.base == TY_U32  || t.base == TY_U64 || t.base == TY_U128;
}
static inline bool ty_is_struct(CType t) {
    return t.ptr_depth == 0 && !t.is_array && t.base >= TY_STRUCT_BASE;
}

/* Whether `t` is a `_Complex` object (a record marked in StructDef). */
bool  cf_type_is_complex(CType t);
/* The real element type of a `_Complex` type, or `t` itself otherwise. */
CType cf_complex_element(CType t);

/* ============================================================================
 * Metadata Structs (Struct, Global, Extern, IP Core)
 * ============================================================================ */
typedef struct {
    CfStr    name;       /* borrows the current translation unit's pp_buf */
    CType    type;
    uint32_t offset;
    uint32_t alignment;
    bool     packed;
    uint8_t  bit_size;   /* zero for ordinary fields, bit-field width + 1 otherwise */
    uint8_t  bit_shift;  /* bit offset within the first byte */
} StructField;

typedef struct {
    char        name[CF_IDENT_SIZE];
    uint32_t    size;
    uint32_t    align;
    uint16_t    num_fields;
    uint16_t    defined;
    uint16_t    field_capacity;
    bool        is_union;
    bool        transparent_union; /* __transparent_union__: passed as a member value */
    /* Base type of a `_Complex T` record's element (TY_F32/TY_F64/TY_F128),
     * or zero for an ordinary struct or union.  Complex values are ordinary
     * two-field records otherwise, so storage, initialization and the
     * internal aggregate calling convention apply unchanged. */
    uint8_t     complex_element;
    StructField *fields;
} StructDef;

extern const StructDef cf_arm_va_list_record;
extern const StructDef cf_sysv_va_list_record;
const StructDef *cf_va_list_record(void);

enum SymbolVisibility { VIS_UNSET, VIS_DEFAULT, VIS_HIDDEN, VIS_PROTECTED, VIS_INTERNAL };

typedef struct {
    char     name[CF_IDENT_SIZE];
    CType    type;
    uint32_t data_off;
    uint32_t byte_size;
    uint32_t static_bss_off;
    uint8_t  has_init;
    uint8_t  is_static;    /* file-scope `static`: not a link-visible symbol */
    uint8_t  in_static_bss;
    uint8_t  addr_taken;
    uint16_t replacement; /* object mode: canonical definition index + 1 */
    uint16_t alignment;   /* zero uses the natural type alignment */
    uint8_t  visibility;
    bool     weak;
    bool     thread_local;
    bool     runtime_state;
    uint32_t section;   /* ELF section name: string-pool offset + 1, or 0 */
    int32_t  asm_reg;   /* register asm("...") label: physical register + 1, or 0 */
} GlobalVar;

enum GlobalInitKind {
    INIT_VALUE, INIT_CORE, INIT_EXTERN, INIT_STRING, INIT_GLOBAL, INIT_MASKED_BYTE, INIT_LABEL,
};

typedef struct {
    uint32_t data_off;
    uint8_t  mem_kind;
    uint8_t  sym_kind;
    uint32_t sym_id;
    int64_t  val;
    uint8_t  pc_rel; /* value is sym + val - field_addr (prel32/64) */
} GlobalInit;

/* Inline-asm side-stream data (.pushsection blocks: altinstructions,
 * bug table, extable). The synthesizer records chunks and relocations
 * here; the x86-64 emitter collects them in emission order and the ELF
 * object writer materializes them as named sections. */
enum CfAsmSecRelocType {
    CF_ASMSEC_PC32_LABEL = 1,  /* PC32 to a label in another chunk */
    CF_ASMSEC_ABS32_SYM,       /* R_X86_64_32 to a symbol */
    CF_ASMSEC_ABS64_SYM,       /* R_X86_64_64 to a symbol */
    CF_ASMSEC_PC32_SYM,        /* R_X86_64_PC32 to a symbol */
    CF_ASMSEC_ABS64_STRING,    /* R_X86_64_64 to a string-pool offset */
    CF_ASMSEC_PC32_BRANCH,     /* PC32 to a label (text-stream branch) */
    CF_ASMSEC_ABS32_LABEL,     /* R_X86_64_32 to a label in another chunk */
    CF_ASMSEC_ABS64_LABEL,     /* R_X86_64_64 to a label in another chunk */
    CF_ASMSEC_PC32_IRLABEL,    /* PC32 to an IR (C) label; sym_id = label id */
    CF_ASMSEC_PC64_IRLABEL,    /* PC64 to an IR (C) label; sym_id = label id */
    CF_ASMSEC_ABS32_IRLABEL,   /* R_X86_64_32 to an IR (C) label */
    CF_ASMSEC_ABS64_IRLABEL,   /* R_X86_64_64 to an IR (C) label */
    CF_ASMSEC_PC64_SYM,        /* R_X86_64_PC64 to a symbol */
    CF_ASMSEC_PC32_IRBRANCH,   /* PC32 branch to an IR (C) label (addend -4) */
    CF_ASMSEC_PC32_STRING,     /* PC32 to a string-pool offset */
    CF_ASMSEC_ABS32_STRING,    /* R_X86_64_32 to a string-pool offset */
    CF_ASMSEC_PC64_STRING,     /* PC64 to a string-pool offset */
    CF_ASMSEC_ABS32S_LABEL,    /* R_X86_64_32S to a label (imm32 operand) */
};
enum CfAsmSecSymKind { CF_ASMSEC_SYM_NONE = 0, CF_ASMSEC_SYM_CORE, CF_ASMSEC_SYM_GLOBAL, CF_ASMSEC_SYM_EXTERN,
                       CF_ASMSEC_SYM_IRLABEL, CF_ASMSEC_SYM_PARAM, CF_ASMSEC_SYM_STRING };
typedef struct {
    uint32_t chunk;         /* owning chunk index */
    uint32_t off;           /* field offset within the chunk */
    uint8_t  type;          /* enum CfAsmSecRelocType */
    uint8_t  sym_kind;      /* enum CfAsmSecSymKind (SYM_* for ABS/PC32_SYM) */
    uint32_t sym_id;        /* core/global/extern index, or string-pool offset */
    uint32_t target_chunk;  /* LABEL kinds: chunk holding the target label */
    uint32_t target_off;    /* LABEL kinds: label offset within target chunk */
    int64_t  addend;
} CfAsmSecReloc;
typedef struct {
    uint32_t name_off;      /* string-pool offset + 1 of section name, 0 = text */
    uint32_t flags;         /* ELF SHF_* bits */
    uint32_t bytes_off;     /* string-pool offset of the raw bytes */
    uint32_t len;
    uint32_t reloc_start;
    uint32_t nreloc;
} CfAsmSecChunk;
typedef struct {
    uint32_t chunk;
    uint32_t jit_off;       /* text chunks: jit_buf offset where bytes landed */
    int32_t  core;          /* owning core for text chunks, else -1 */
} CfAsmSecEmitted;
/* One `.set alias, target` from a file-scope asm block (sys_ni.c syscall
 * aliases): the writer emits alias as a defined symbol at target's address. */
typedef struct {
    uint32_t name_off;      /* string-pool offset of the alias name */
    uint32_t target_off;    /* string-pool offset of the target name */
    bool     weak;          /* `.weak alias` seen for this name */
} CfFsAlias;
/* One named label defined in an inline-asm template: the writer emits it
 * as a TU-local symbol at the label's chunk offset (e.g.
 * int3_selftest_ip, referenced by C code via &label). */
typedef struct {
    uint32_t name_off;      /* string-pool offset of the label name */
    uint32_t chunk;         /* asmsec chunk containing the label */
    uint32_t off;           /* byte offset within the chunk */
    uint32_t sym_id;        /* writer-assigned symbol index, 0 = unassigned */
} CfAsmLabelSym;
/* Constant-argument tracking for static callees: state 1 = every recorded
 * call site passes the same constant, 2 = varies (do not propagate). */
typedef struct {
    int32_t core_id;
    uint8_t param_idx;
    uint8_t state;
    int64_t val;
} CfParamConst;
/* Constancy of a synth-inline result flop in a caller core, computed over
 * the expansion segment (if every write to the slot agrees on a constant,
 * reads of it after the expansion are that constant). */
typedef struct {
    int32_t core_id;
    uint16_t slot;
    int64_t val;
} CfInlResultConst;

/* VA_VARARGS is the JVM target's cursor-based va_list: the base of the
 * argument area the caller packed, before adding the named parameters'
 * 8-byte slots.  It is emitted last so the numeric encodings the register
 * targets use stay put. */
enum VaArea { VA_STACK, VA_GR_TOP, VA_VR_TOP, VA_VARARGS };

typedef struct {
    char     name[CF_IDENT_SIZE];
    CType    ret_type;          /* is_var: the variable's type */
    uint32_t param_offset;
    uint8_t  num_params;
    uint8_t  is_variadic;
    uint8_t  no_prototype;
    uint8_t  is_var;            /* 1 = extern *variable*, 0 = function */
    uint8_t  visibility;
    bool     no_inline;
    bool     weak;
    bool     thread_local;
    bool     weak_undefined;
    FnNullability nullability;
    uint32_t asm_label;         /* offset plus one into the string pool */
    uint32_t section;           /* ELF section name: string-pool offset + 1, or 0 */
    uint32_t alignment;         /* requested function entry alignment, or 0 */
    int32_t  asm_reg;           /* register asm("...") label: physical register + 1, or 0 */
    uint32_t jit_tls_ref;       /* JIT TLS descriptor offset plus one in the literal pool */
    void    *resolved_addr;     /* dlsym(name); for a var, the object's address */
} ExternFn;

/* One local object's extent inside a core's stack frame. */
typedef struct {
    uint32_t off;
    uint32_t size;
} CfLocalObject;

typedef struct {
    char     name[CF_IDENT_SIZE];
    void    *addr;
} UserSym;

typedef struct {
    uint8_t  is_fp;
    uint8_t  is_f32;
    uint8_t  is_vec;     /* SIMD slot */
    uint8_t  vec_kind;   /* VecKind when is_vec (0 for legacy 128-bit slots) */
    uint8_t  phys;       /* Assigned physical register or REG_SPILLED */
    uint16_t spill_idx;  /* Overflow stack slot when spilled */
} FlopSlot;

typedef struct {
    char     name[CF_IDENT_SIZE];
    CType    ret_type;
    FlopSlot *slots;
    uint32_t param_offset;
    uint32_t body_param_offset;
    uint32_t name_literal;    /* String pool offset plus one for __func__. */
    uint8_t  num_params;
    uint8_t  is_defined;
    uint8_t  state;            /* CFCoreState */
    uint8_t  has_calls;
    uint8_t  has_tail_call;    /* Contains OP_CORE_TAIL: the frame layout must
                                * survive a bare branch back to body_offset, so
                                * the emitters give this core a real frame. */
    bool     sret_r10;         /* x86-64 C frontend: struct return goes through
                                * the caller buffer whose address arrives in
                                * r10 (saved by the x64 backend prologue), so
                                * OP_RET copies the result there instead of
                                * returning the address of a dead frame temp. */
    uint8_t  is_static;
    uint8_t  is_interrupt;     /* __attribute__((interrupt)): trap entry wrapper. */
    uint8_t  interrupt_kind;   /* ARM32: 1="irq", 2="undef" (default). */
    uint8_t  py_export;         /* Frontend marks this as an exported entry point (py-ext). */
    bool     is_asm;           /* A standalone assembly label uses its literal object symbol name. */
    bool     has_checked_memory;
    bool     has_volatile_memory;
    bool     has_contract_checks;
    bool     checked_scalar_inline; /* Eligible for scalar-only inlining in a checked caller. */
    bool     extern_inline;       /* `extern inline` definition: TU-local emission only */
    uint8_t  checked_thread_worker; /* Zero, or the checked worker's capture mode. */
    bool     checked_borrow_result;
    bool     private_abi;     /* Skip public JIT lookup for an internal calling convention. */
    uint32_t start_node;
    uint32_t end_node;
    /* Extents of the C local objects in this core's stack frame, recorded by
     * the frontend so SROA can confine a leaked address to its object. */
    uint32_t local_obj_offset;
    uint16_t local_obj_count;
    uint16_t local_objs_lost;
    uint32_t cold_start;       /* Start of outlined cold loop-exit blocks (0 if none) */
    uint16_t num_int_flops;    /* Integer Flip-Flop slots used */
    uint16_t num_fp_flops;     /* FP Flip-Flop slots used */
    uint16_t num_spills;       /* Spilled combinational wires */
    uint8_t  is_variadic;      /* 1 if defined with `...` (va_start is legal) */
    uint8_t  no_prototype;     /* old-style (K&R) parameter list */
    uint8_t  uses_va_start;
    uint8_t  label_addresses;
    bool     duff_label;    /* case label inside a loop/if arm (Duff device) */
    uint8_t  visibility;
    bool     no_inline;
    bool     inline_hint;
    bool     always_inline;    /* GCC always_inline: must inline at every call */
    bool     synth_inlined;    /* always_inline: synthesized at a call site */
    bool     is_pure;          /* __attribute__((pure)): result depends only on memory state */
    bool     no_profile;
    bool     macho_initializer; /* Emit a loader entry in __mod_init_func. */
    bool     no_fp_contract;  /* Keep floating-point multiply and add separately rounded. */
    bool     weak;
    FnNullability nullability;
    uint32_t section;       /* ELF section name: string-pool offset + 1, or 0 */
    uint32_t alignment;     /* requested entry alignment (aligned attr), or 0 */
    uint32_t local_mem_bytes;  /* Stack frame high-water mark (frame size) */
    uint32_t local_mem_cursor; /* Bump cursor for stack-slot reuse at scope exit */
    bool     dynamic_stack;
    uint32_t jit_offset;       /* Byte offset of prologue in jit_buf */
    uint32_t body_offset;      /* Byte offset right after prologue for tail-call */
    uint16_t num_extra_flops;            /* Count of spilled Flip-Flop slots */
    uint16_t num_locals;
    uint16_t slot_capacity;
    uint32_t used_callee_mask;           /* Bitmask of callee-saved GPRs used by this core */
    uint32_t used_callee_fp_mask;        /* Bitmask of callee-saved FPRs used by this core */
    uint8_t  par_unrolled;               /* Spatial unroll factor applied (0 = none) */
    uint32_t par_unroll_start;           /* Node range of the unrolled region */
    uint32_t par_unroll_end;
    uint8_t  hls_kernel;                 /* #pragma cf hls kernel / #[hw] */
    uint8_t  hls_stream;                 /* #pragma cf hls stream / #[stream] */
    uint8_t  hls_ret_bits;               /* Return bitwidth 1..64 (0 = unspecified) */
    uint8_t  hls_ret_unsigned;           /* 1 if unsigned return type */
    uint8_t  hls_pipeline_ii;            /* #pragma cf hls pipeline II */
    uint8_t  hls_param_bits[16];         /* Parameter bitwidths 1..64 (0 = unspecified) */
    uint8_t  hls_param_unsigned[16];     /* 1 if unsigned parameter type */
    /* --size-report only: what the frontend calls this core, and where. */
    char        *origin;
    const char  *origin_file;
    uint32_t     origin_line;
} IPCore;

/* Slot reads inherit their width from the slot. The allocator and
 * emitters must agree on whether a spill preserves all 128 bits. */
static inline bool cf_wire_is_vec(const IPCore *core, const Node *n) {
    uint8_t op = n->op;
    if (op == OP_FFLOP_RD) return core->slots[n->imm].is_vec;
    return op == OP_VLOAD || op == OP_VSPLAT || op == OP_VADD || op == OP_VSUB ||
           op == OP_VMUL || op == OP_VFMA || op == OP_VBIT || op == OP_VMIN ||
           op == OP_VMAX || op == OP_VCMPEQZ || op == OP_VBYTESET || op == OP_VPADAL ||
           op == OP_VPACK2 || op == OP_VFCMP_LE || op == OP_VBF16_F32 || op == OP_VF16_F32;
}

/* Spill-slot units (8 bytes each on x64) a wire occupies: 4 for
 * 256-bit vectors, 2 for 128-bit vectors, 1 otherwise. */
static inline uint32_t cf_wire_vec_units(const IPCore *core, const Node *n) {
    if (!cf_wire_is_vec(core, n)) return 1;
    if (n->op == OP_FFLOP_RD)
        return core->slots[n->imm].vec_kind == VEC_F32x8 ? 4u : 2u;
    return n->aux == VEC_F32x8 ? 4u : 2u;
}

static inline bool cf_core_has_body(const IPCore *core) {
    return core->is_defined && core->start_node < core->end_node;
}

void cf_grow_core_slots(IPCore *core);

static inline uint16_t cf_add_core_slot(IPCore *core, FlopSlot slot) {
    uint16_t index = core->num_locals;
    if (index == core->slot_capacity) cf_grow_core_slots(core);
    core->slots[index] = slot;
    core->num_locals++;
    return index;
}

/* Count a freshly allocated Flip-Flop.  `flop_bank_slot[]` used to record a bank
 * index alongside these counters, but nothing ever read it back -- PnR colours
 * slots by live interval, not by bank -- so the array was 2 KB of write-only
 * state per core.  This helper keeps the increment at each allocation point
 * explicit instead of hiding it in a dead store. */
static inline void cf_flop_count(IPCore *core, int is_fp) {
    if (is_fp) core->num_fp_flops++;
    else       core->num_int_flops++;
}

/* ============================================================================
 * Master Static Compiler State
 * ============================================================================ */
typedef struct {
    uint32_t line;
    uint8_t  kind;
    uint16_t value;
    uint8_t  used;
} CfHlsPragmaEntry;

typedef struct {
    char    *pp_buf; /* Stable while tokens and the parser borrow its text. */

    /* Tokens */
    Token   *tokens;
    uint32_t tok_count;

    /* Keep translation-unit cursors together so resetting them does not
     * touch the pages at the ends of the bulk tables. */
    uint32_t node_count;
    int64_t  *consts;
    uint32_t const_count;
    char     *str_pool;
    uint32_t str_used;
    char     *meta_pool;      /* non-emitted metadata text (inline asm) */
    uint32_t meta_used;
    uint32_t label_count;
#define MAX_SWITCH_TABLES  128
#define MAX_SWITCH_ENTRIES 4096
    struct {
        uint32_t entry_offset;
        uint32_t count;
        uint32_t default_lbl;
        int64_t  min_val;
    } switch_tables[MAX_SWITCH_TABLES];
    uint32_t switch_labels[MAX_SWITCH_ENTRIES];
    uint32_t switch_tbl_count;
    uint32_t switch_lbl_count;

    /* Symbol and type table cursors */
    uint32_t  struct_count;
    FnSig    *fn_sigs;
    uint32_t  fn_sig_count;
    /* Translation-unit pools. Offsets survive growth while parsing. */
    CType         *param_types;
    CfLocalObject *local_objects;
    uint32_t  local_object_count;
    FunctionParam *body_params;
    GlobalInit    *global_inits;
    uint32_t  global_init_count;
    uint32_t  global_count;
    uint32_t  data_used;
    uint32_t  extern_count;
    uint32_t  required_libraries;
    uint32_t  core_count;
    int32_t   init_core_id;    /* Core initializing non-zero globals, or -1 */
    int32_t   main_core_id;    /* Entry core (`main` or `kmain`), or -1 */

    /* Persistent Host Bindings (survive across cf_compile calls) */
    uint32_t  user_sym_count;

    /* Include search paths & CLI -D macros */
    char      **inc_dirs;
    uint32_t  inc_dir_count;
    struct CfPkgConfig *packages;
#if CF_FRONTEND_VALA
    CfValaProfile vala_profile;
#endif
    char      base_dir[256];
    uint32_t  cli_def_count;
    uint32_t  cli_undef_count; /* -U<name>: macros to drop after built-ins */

    /* JIT & Data Fabric Arenas */
    uint8_t  *jit_slab_base;
    uint8_t  *jit_slab_cur;
    uint8_t  *jit_buf;
    uint32_t  jit_len;
    uint16_t  z80_code_base;
    uint8_t   z80_is_gb;       /* 1 = Game Boy Sharp SM83 (LR35902) mode */
    uint8_t   z80_machine;     /* CF_Z80_MACHINE_*: output platform for Z80 */
    uint8_t   mips_le;         /* 1 = little-endian MIPS (PS1, mipsel) */
    uint8_t   mips1;           /* 1 = MIPS I instruction subset (R3000A) */
    uint8_t   mips_is_psx;     /* 1 = PlayStation 1 (PS-X EXE, TTY console) */
    uint8_t   mips_is_n64;     /* 1 = Nintendo 64 (cartridge ROM, VI output) */
    const char *n64_ipl3;      /* --n64-ipl3: IPL3 bootcode image to embed */
    uint16_t  m6502_code_base;
    uint16_t  m6502_stack_top;
    uint8_t   m6502_target;    /* 0=raw, 1=c64(.prg), 2=apple2(.a2), 3=apple1(.a1/.mon), 4=bbc(.ssd), 5=atari800(.xex), 6=nes(.nes) */
    uint32_t  m68k_code_base;
    uint8_t   m68k_target;     /* 0=raw(.bin), 1=atari_st(.prg/.tos), 2=amiga(.adf), 3=genesis(.md/.gen) */
    uint8_t   m68k_genesis;    /* 1 = Sega Genesis / Mega Drive cartridge ROM */
    uint32_t  sh2_code_base;  /* runtime address of the first emitted SH-2 instruction */
    uint8_t   sh2_target;     /* 0=ELF (QEMU), 3=Saturn ROM cart (.ss), 4=Saturn CD (.iso) */
    const char *saturn_ipbin; /* optional IP.BIN supplying security/area code */
    bool      i8086_exe;
    uint8_t   console_code_len; /* nonzero for direct DOS or CP/M console code */
    bool      console_only;    /* frontend requires constant output on this target */
    bool      dos_vga13;
    char      dos_preload[64];
    uint8_t   la_linux;        /* LA64 Linux process entry instead of QEMU virt */
    uint8_t   pdp11_rt11;      /* 1 = -o *.sav: RT-11 image, EMT console I/O */
    uint32_t  jit_slab_size;   /* requested minimum before init, mapped size afterwards */
    uint32_t  jit_base_off;    /* link mode: where this TU's code starts in jit_buf */
    uint32_t  data_base;       /* link mode: where this TU's data starts in data_arena */
    uint8_t  *data_arena;
    uint8_t  *jit_unit_data;

    /* Compilation Config & Telemetry */
    uint32_t  cli_flags;
    bool      lean_output;    /* --lean: emit a Lean model of the IR (--lean-check/--lean-force) */
    bool      lean_check;
    bool      lean_force;
    bool      tls_desc;      /* emit TLSDESC TLS accesses where supported */
    int       c_std;           /* 0 = default (C17), 99 = C99, 11 = C11, 17 = C17, 23 = C23 */
    bool      holyc_core;      /* -std=holyc disables HolyC extensions */
    /* Zero-malloc (static text buffers) is the default. Set --grow-buffers,
     * CF_GROW_BUFFERS=1 or cf_set_buffer_growth(1) to allow heap growth. */
    bool      allow_buffer_growth;
    bool      analysis_only; /* C language server worker, no code generation */
    /* Safe-compile host policy (src/policy.c): when on, compilation must
     * not execute generated code, spawn host tools, dlopen libraries,
     * consult the environment, or read outside safe_roots. */
    bool      objc_mode;
    bool      objc_appkit, objc_webkit;
    bool      safe_mode;
    char      **safe_roots;
    uint32_t  safe_root_count;
    char      **safe_inputs;
    uint32_t  safe_input_count;
#ifndef CF_EMBED
    struct CfDebug *debug;      /* allocated only for -g output */
#endif
    unsigned  gpu_sm;           /* Explicit architecture-specific PTX target, zero for portable PTX */
    bool      gpu_packed_mma;  /* prepacked 16 x 16 weight tiles */
    bool      gpu_tensor_cores; /* opt-in Chapel matrix projections with rounded inputs */
    bool      gpu_bf16_batch;   /* Resolved dense x, w, y, rows, cols, batch grid */
    uint8_t   gpu_gfx103x;      /* RDNA2 stepping + 1, zero for HIP source */
    unsigned  gpu_required_threads; /* Optional one-dimensional CUDA .reqntid */
    bool      gpu_inline_args;  /* CUDA source ABI for by-value argument slots */
    bool      size_report;      /* --size-report: rank emitted functions by code size */
    bool      no_simd;          /* --no-simd: scalar code, retaining the target FP ABI */
    bool      inline_syscalls;  /* --syscalls: inline selected Linux or macOS libc calls */
    bool      no_free;          /* --no-free: elide direct libc free calls */
    const char *structured_grid_body; /* Optional structured grid body, borrowed during codegen. */
    int       target_arch;
    uint32_t  rv32_ram_base;   /* instruction bus; zero selects QEMU virt */
    uint32_t  rv32_dram_base;  /* same RAM on the data bus */
    uint32_t  rv32_stack_top;
    int       target_cpu;      /* ISA level within target_arch (CF_CPU_*) */
    int       target_os;       /* enum CfTargetOs; defaults to the host OS */
    const char *target_platform; /* Explicit platform selection for frontend conditions */
    bool      explain_parallel; /* report C loop decisions to stderr */
    int       par_threads;     /* >0: auto-parallelize loops (0 = off) */
    int       par_unroll;      /* 1: force spatial unroll on native targets (testing) */
    bool      cli_no_opt;      /* -O0 requested, applied per supported frontend */
    bool      opt_size;        /* -Os requested: prefer size over speed */
    bool      no_stdinc;       /* -nostdinc: no hosted virtual headers (kernel builds) */
    int       char_signedness; /* -funsigned-char=1 / -fsigned-char=-1 / 0 = target default */
    bool      kernel_model;    /* -mcmodel=kernel: non-PIC kernel address model */
    bool      no_sse;          /* -mno-sse/-mno-avx...: FP/vector codegen must not use XMM */
    int       regparm;         /* -mregparm=N: first N integer args in eax/edx/ecx (i386) */
    bool      code16gcc;       /* -m16: i386 .code16gcc mode (kernel setup/realmode C) */
    const char *asm_out_path;  /* standalone asm object output path (-c builds) */
    bool      pp_only_no_tokens; /* --preprocess-only: skip tokenization */
    bool      asm_object_done; /* standalone asm already wrote the ELF object */
    bool      no_opt;          /* skip optimization passes for the current input */
    bool      batch_child;     /* template-batch child: append tokens, keep registries */
    uint32_t  batch_tok_start, batch_pp_start, batch_pp_lines, batch_map_start;
    uint32_t  batch_forced_lines; /* forced -include lines prepended in fresh compiles */
    uint32_t  batch_span_start, batch_line_start, batch_body_start;
    const char *batch_pp_base; /* pp_buf base snapshot (realloc guard) */
    bool      java_assertions; /* -ea enables assert statements in Java source */
    int64_t   compile_ns;
    int64_t   parse_ns;
    int64_t   ir_gen_ns;
    int64_t   opt_ns;
    int64_t   codegen_ns;
    int64_t   exec_ns;
    uint32_t  stat_const_fold;
    uint32_t  stat_dsp_fusions;
    uint32_t  stat_mux_gates;
    uint32_t  stat_tail_calls;
    uint32_t  stat_dead_pruned;
    uint32_t  stat_nodes_live;
    uint32_t  static_bss_size;
    bool      object_ir_batched;
    bool      function_gc_prepared;
    bool      function_gc_keep_exports; /* standalone runtime unit linked into another image */
    char      (*runtime_roots)[CF_IDENT_SIZE]; /* imports of the program being linked */
    uint32_t  runtime_root_count;
    bool      partial_object_ir;
    bool      object_batching;   /* CF_OBJECT_JOBS requested on x86-64 */
    uint8_t   unit_state;        /* CFUnitState */
    CfAsmSecChunk *asmsec_chunks;
    uint32_t  asmsec_chunk_count, asmsec_chunk_cap;
    CfAsmSecReloc *asmsec_relocs;
    uint32_t  asmsec_reloc_count, asmsec_reloc_cap;
    CfAsmSecEmitted *asmsec_emitted;
    uint32_t  asmsec_emitted_count, asmsec_emitted_cap;
    uint32_t *asmsec_lbl_off;     /* IR-label jit offsets captured at emit (asm goto) */
    uint32_t  asmsec_lbl_cap;
    CfFsAlias *fs_aliases;        /* file-scope asm `.set` symbol aliases */
    uint32_t  fs_alias_count, fs_alias_cap;
    CfAsmLabelSym *asm_label_syms; /* inline-asm template label definitions */
    uint32_t  asm_label_sym_count, asm_label_sym_cap;
    CfParamConst *param_consts;   /* per-callsite param constancy records */
    uint32_t  param_const_count, param_const_cap;
    CfInlResultConst *inl_result_consts;
    uint32_t  inl_result_const_count, inl_result_const_cap;

    /* Error Trapping for libcfabric */
    int       lib_mode;
    jmp_buf   err_jmpbuf;
    char      last_err[512];
    const char *diagnostic_file;

    /* Bulk storage, touched as entries are used. */
    Node      nodes[MAX_NODES];
    uint8_t   node_bits[MAX_NODES];      /* Packed HLS width (bits[6:0] | CF_BITS_UNSIGNED) */
    CfHlsPragmaEntry hls_pragmas[256];
    uint32_t  hls_pragma_count;
    StructDef structs[MAX_STRUCTS];
    uint64_t dos_stack_bytes; /* sum of emitted frames plus call overhead */
    GlobalVar globals[MAX_GLOBALS];
    ExternFn  externs[MAX_EXTERNS];
    IPCore    cores[MAX_CORES];
    UserSym   user_syms[MAX_USER_SYMS];
    char      cli_defs_name[64][64];
    char      cli_defs_val[64][128];
    char      cli_undefs[64][64];
} CFState;

/* Called on entry to each function of a recursive cycle, so source that nests
 * too deeply for the embedder's stack is rejected instead of overflowing it. */
#ifdef CF_EMBED
#define CF_CHECK_STACK() cf_embed_check_stack()
#else
#define CF_CHECK_STACK() ((void)0)
#endif

/* Keeps a helper's locals out of its callers' frames, which stay on the
 * stack for the whole of a recursive descent. */
#if defined(_MSC_VER)
#define CF_NOINLINE __declspec(noinline)
#elif defined(__GNUC__)
#define CF_NOINLINE __attribute__((noinline))
#else
#define CF_NOINLINE
#endif

/* Large working tables.  The embedded build allocates them for each compile
 * and returns them after it (embed_runtime.c), so they take no space in the
 * binary and leave no dirty pages behind; each file lists its own in a
 * cf_scratch_<file> table. */
#ifdef CF_EMBED
typedef struct {
    void  **table;
    size_t  size;
} CfScratch;
#define CF_SCRATCH(type, name, count) \
    type *name; enum { name##_scratch_count = (count) }
#define CF_SCRATCH2(type, name, count, inner) \
    type (*name)[inner]; enum { name##_scratch_count = (count) }
#define CF_SCRATCH_EXTERN(type, name, count) type *name
#define CF_SCRATCH_ENTRY(name) {(void **)(void *)&(name), sizeof(*(name)) * name##_scratch_count}
#else
#define CF_SCRATCH(type, name, count) type name[count]
#define CF_SCRATCH2(type, name, count, inner) type name[count][inner]
#define CF_SCRATCH_EXTERN(type, name, count) type name[count]
#endif

#ifdef CF_EMBED
/* Allocated for each compile and released after it (embed_runtime.c). */
extern CFState *cf_embed_state;
#define g_cf (*cf_embed_state)
/* Profiles are read from and written to files, which the embedded build
 * never opens, so their tables shrink to one entry. */
#define CF_PGO_TABLE(n) 1
#else
extern CFState g_cf;
#define CF_PGO_TABLE(n) (n)
#endif
#include "debug_lines.h"

static inline bool cf_rv32_integer(void) {
    return g_cf.target_arch == ARCH_RV32 &&
           (g_cf.target_cpu == CF_CPU_RV32IMC || g_cf.target_cpu == CF_CPU_RV32IMAC);
}

typedef enum {
    CF_UNIT_RESET = 0,
    CF_UNIT_LEXED,
    CF_UNIT_SYNTHESIZED,
    CF_UNIT_GC_PREPARED,
    CF_UNIT_OPTIMIZED,
    CF_UNIT_ALLOCATED,
    CF_UNIT_EMITTED
} CFUnitState;

typedef enum {
    CF_CORE_DECLARED = 0,
    CF_CORE_SYNTHESIZED,   /* Dirty: needs local folding */
    CF_CORE_LOCAL_CLEAN,   /* Converged under pass_const_and_sr */
    CF_CORE_PRUNED,        /* Eliminated by function_gc */
    CF_CORE_OPTIMIZED,     /* Finished all opt.c rounds */
    CF_CORE_ALLOCATED,     /* Finished pnr.c */
    CF_CORE_EMITTED        /* Machine code / Wasm / Verilog emitted */
} CFCoreState;

static inline void cf_unit_transition(CFUnitState next) {
    g_cf.unit_state = (uint8_t)next;
}

static inline void cf_core_mark_dirty(IPCore *core) {
    if (core && core->state != CF_CORE_PRUNED) {
        core->state = CF_CORE_SYNTHESIZED;
    }
}

/* Target data model.  The pointer width is selected by the ISA: every backend
 * except Xtensa is LP64 (8-byte pointers), and Xtensa is ILP32.  `long` is a
 * separate question: Windows x64 is LLP64 (4-byte `long`, 8-byte pointers and
 * `size_t`) while the POSIX 64-bit targets are LP64.  Keep those decisions in
 * one place so the type system, struct layout and ABI cannot disagree. */
static inline bool cf_target_ilp16(void) {
    return g_cf.target_arch == ARCH_AVR || g_cf.target_arch == ARCH_Z80 || g_cf.target_arch == ARCH_6502 ||
           g_cf.target_arch == ARCH_65816 || g_cf.target_arch == ARCH_6809 ||
           g_cf.target_arch == ARCH_I8086 || g_cf.target_arch == ARCH_PDP11;
}
static inline bool cf_target_cpm(void) {
    return g_cf.target_arch == ARCH_Z80 && !g_cf.z80_is_gb && !g_cf.z80_code_base;
}
static inline bool cf_target_pdp11(void) {
    return g_cf.target_arch == ARCH_PDP11;
}
static inline bool cf_target_8086(void) {
    return g_cf.target_arch == ARCH_I8086;
}
/* Targets with a 16-bit C int and a two-word long. */
static inline bool cf_target_int16(void) {
    return cf_target_8086() || g_cf.target_arch == ARCH_AVR;
}
/* MS-DOS defaults to the 80386 instruction set; --cpu=8086 requests the
 * strict 8086 encodings for machines and emulators without a 386. */
static inline bool cf_target_8086_cpu386(void) {
    return g_cf.target_arch == ARCH_I8086 && g_cf.target_cpu != CF_CPU_DOS_8086;
}

/* 32-bit protected-mode MS-DOS (IA-32, direct PM switch, no DPMI host). */
static inline bool cf_target_dos32(void) {
    return g_cf.target_arch == ARCH_X86 && g_cf.target_os == CF_OS_DOS;
}
static inline bool cf_target_ilp32(void) {
    return g_cf.target_arch == ARCH_XTENSA || g_cf.target_arch == ARCH_M68K ||
           g_cf.target_arch == ARCH_X86 || g_cf.target_arch == ARCH_ARM32 ||
           g_cf.target_arch == ARCH_RV32 || g_cf.target_arch == ARCH_PPC32 ||
           g_cf.target_arch == ARCH_MIPS32 || g_cf.target_arch == ARCH_OR1K ||
           g_cf.target_arch == ARCH_SH2;
}
/* Byte order of the target's multi-byte scalars. */
static inline bool cf_target_big_endian(void) {
    if (g_cf.target_arch == ARCH_MIPS32) return !g_cf.mips_le;
    return g_cf.target_arch == ARCH_M68K || g_cf.target_arch == ARCH_PPC32 ||
           g_cf.target_arch == ARCH_OR1K || g_cf.target_arch == ARCH_SH2 ||
           g_cf.target_arch == ARCH_S390X || g_cf.target_arch == ARCH_6809;
}

/* MIPS flavour flags: little-endian (PS1 / mipsel), the MIPS I subset of the
 * R3000A, and the PlayStation 1 machine itself. */
static inline bool cf_mips_le(void) {
    return g_cf.target_arch == ARCH_MIPS32 && g_cf.mips_le;
}
static inline bool cf_mips_mips1(void) {
    return g_cf.target_arch == ARCH_MIPS32 && g_cf.mips1;
}
static inline bool cf_target_psx(void) {
    return g_cf.target_arch == ARCH_MIPS32 && g_cf.mips_is_psx;
}
static inline bool cf_target_n64(void) {
    return g_cf.target_arch == ARCH_MIPS32 && g_cf.mips_is_n64;
}
/* Sega Genesis / Mega Drive: 68000 cartridge ROM with a VDP display. */
static inline bool cf_target_genesis(void) {
    return g_cf.target_arch == ARCH_M68K && g_cf.m68k_genesis;
}
/* Sega Saturn: SH-2 boot ROM cartridge or CD image (or a plain SH-2 ELF
 * for testing). */
static inline bool cf_target_saturn(void) {
    return g_cf.target_arch == ARCH_SH2 &&
           (g_cf.sh2_target == 3u || g_cf.sh2_target == 4u);
}

/* Integers wider than the target's native word are lowered to a small
 * multi-word object: on a 32-bit target a 64-bit integer is two 32-bit limbs,
 * and on the 16-bit 8086 a 32-bit `long` is two 16-bit limbs.  The value is
 * the address of the object; the halves use the target's native word order
 * (low limb first on little-endian targets) so it aliases a native scalar. */
static inline bool ty_is_wide_int(CType t) {
    if (t.ptr_depth > 0 || t.is_array) return false;
    if (cf_target_int16())
        return t.base == TY_I32 || t.base == TY_U32;
    return (g_cf.target_arch == ARCH_X86 || g_cf.target_arch == ARCH_ARM32 ||
            g_cf.target_arch == ARCH_RV32 || g_cf.target_arch == ARCH_PPC32 ||
            g_cf.target_arch == ARCH_MIPS32 || g_cf.target_arch == ARCH_OR1K ||
            g_cf.target_arch == ARCH_SH2) &&
           (t.base == TY_I64 || t.base == TY_U64);
}

/* Geometry of wide integers on this target: 32 bits (two 16-bit limbs) on the
 * 8086, otherwise 64 bits (two 32-bit limbs). */
static inline uint32_t cf_wide_bits(void) { return cf_target_int16() ? 32u : 64u; }
static inline uint32_t cf_wide_limb_bits(void) { return cf_wide_bits() / 2u; }
static inline uint32_t cf_wide_bytes(void) { return cf_wide_bits() / 8u; }
static inline uint32_t cf_wide_limb_bytes(void) { return cf_wide_limb_bits() / 8u; }

/* IA-32 at the P6 level: cmov, bswap and fcmov are available. */
static inline bool cf_x86_686(void) {
    return g_cf.target_arch == ARCH_X86 && g_cf.target_cpu == CF_CPU_X86_I686;
}
static inline bool cf_target_windows(void) {
    return g_cf.target_os == CF_OS_WINDOWS;
}
/* Target-dependent layouts in textual LLVM IR follow the host CPU. */
static inline int cf_abi_arch(void) {
    return g_cf.target_arch == ARCH_LLVM ? HOST_ARCH : g_cf.target_arch;
}
static inline bool cf_target_darwin(void) {
    return g_cf.target_os == CF_OS_DARWIN;
}
static inline bool cf_target_bsd(void) {
    return g_cf.target_os == CF_OS_FREEBSD || g_cf.target_os == CF_OS_NETBSD ||
           g_cf.target_os == CF_OS_OPENBSD || g_cf.target_os == CF_OS_DRAGONFLY;
}
static inline bool cf_elf_direct_entry(void) {
    return cf_target_bsd();
}
static inline uint8_t cf_elf_osabi_byte(void) {
    switch (g_cf.target_os) {
    case CF_OS_FREEBSD: return 9;
    case CF_OS_NETBSD: return 2;
    case CF_OS_OPENBSD: return 12;
    case CF_OS_DRAGONFLY: return 0;
    default: return 0;
    }
}
static inline const char *cf_elf_libc_soname(void) {
    switch (g_cf.target_os) {
    case CF_OS_FREEBSD: return "libc.so.7";
    case CF_OS_NETBSD: return "libc.so.12";
    case CF_OS_OPENBSD: return "libc.so.102.0";
    case CF_OS_DRAGONFLY: return "libc.so.8";
    default: return "libc.so.6";
    }
}
/* glibc keeps libm separate from libc. The BSD libm sonames vary by release,
 * so only the Linux image writers request this DT_NEEDED. */
static inline const char *cf_elf_libm_soname(void) {
    return g_cf.target_os == CF_OS_LINUX ? "libm.so.6" : NULL;
}
static inline bool cf_elf_symbol_needs_libm(const char *name) {
    static const char *const libm[] = {
        "acos", "acosh", "asin", "asinh", "atan", "atan2", "atanh",
        "cbrt", "ceil", "copysign", "cos", "cosh", "erf", "erfc", "exp",
        "exp2", "expm1", "fabs", "fdim", "floor", "fma", "fmax", "fmin",
        "fmod", "frexp", "hypot", "ilogb", "j0", "j1", "jn", "ldexp",
        "lgamma", "llrint", "llround", "log", "log10", "log1p", "log2",
        "logb", "lrint", "lround", "modf", "nan", "nearbyint", "nextafter",
        "nexttoward", "pow", "remainder", "remquo", "rint", "round",
        "scalbln", "scalbn", "sin", "sinh", "sqrt", "tan", "tanh",
        "tgamma", "trunc", "y0", "y1", "yn", NULL
    };
    for (size_t i = 0; libm[i]; i++)
        if (!strcmp(name, libm[i])) return true;
    size_t n = strlen(name);
    if (n > 1 && (name[n - 1] == 'f' || name[n - 1] == 'l') && n < 32) {
        char stem[32];
        memcpy(stem, name, n - 1);
        stem[n - 1] = '\0';
        for (size_t i = 0; libm[i]; i++)
            if (!strcmp(stem, libm[i])) return true;
    }
    return false;
}
static inline const char *cf_elf_interp_path(void) {
    switch (g_cf.target_os) {
    case CF_OS_FREEBSD: return "/libexec/ld-elf.so.1";
    case CF_OS_NETBSD: return "/usr/libexec/ld.elf_so";
    case CF_OS_OPENBSD: return "/usr/libexec/ld.so";
    case CF_OS_DRAGONFLY: return "/libexec/ld-elf.so.2";
    default:
        if (g_cf.target_arch == ARCH_ARM64) return "/lib/ld-linux-aarch64.so.1";
        if (g_cf.target_arch == ARCH_RV64) return "/lib/ld-linux-riscv64-lp64d.so.1";
        if (g_cf.target_arch == ARCH_X86) return "/lib/ld-linux.so.2";
        if (g_cf.target_arch == ARCH_ARM32) return "/lib/ld-linux-armhf.so.3";
        if (g_cf.target_arch == ARCH_RV32) return "/lib/ld-linux-riscv32-ilp32d.so.1";
        if (g_cf.target_arch == ARCH_PPC32) return "/lib/ld.so.1";
        if (g_cf.target_arch == ARCH_MIPS32) return "/lib/ld.so.1";
        if (g_cf.target_arch == ARCH_OR1K) return "/lib/ld.so.1";
        if (g_cf.target_arch == ARCH_S390X) return "/lib/ld64.so.1";
        return "/lib64/ld-linux-x86-64.so.2";
    }
}
static inline bool cf_target_llp64(void) {
    return cf_target_windows() && !cf_target_ilp32() && !cf_target_ilp16();
}
static inline uint32_t cf_ptr_size(void) { return cf_target_ilp16() ? 2u : (cf_target_ilp32() ? 4u : 8u); }
static inline uint32_t cf_long_size(void) {
    return (cf_target_ilp32() || cf_target_llp64() || cf_target_int16() ||
            cf_target_pdp11() || g_cf.target_arch == ARCH_6809) ? 4u : 8u;
}
/* As the platform's C ABI has them: Windows has a 16-bit unsigned wchar_t
 * and wint_t; AAPCS64 makes char, wchar_t and wint_t unsigned, except on
 * Darwin and Windows; elsewhere they are signed, but for glibc's unsigned
 * wint_t. */
static inline bool cf_target_aapcs64_unsigned(void) {
    return g_cf.target_arch == ARCH_ARM64 && g_cf.target_os == CF_OS_LINUX;
}
static inline uint32_t cf_wchar_size(void) {
    if (cf_target_windows() || cf_target_ilp32() || cf_target_int16() ||
        cf_target_pdp11()) return 2u;
    return 4u;
}
static inline bool cf_wchar_is_unsigned(void) {
    if (cf_target_ilp32()) return (wchar_t)-1 > 0;
    return cf_target_windows() || cf_target_8086() || cf_target_aapcs64_unsigned();
}
static inline bool cf_wint_is_unsigned(void) {
    return g_cf.target_os != CF_OS_DARWIN;
}
static inline bool cf_char_is_unsigned(void) {
    if (g_cf.char_signedness > 0) return true;
    if (g_cf.char_signedness < 0) return false;
    /* s390x Linux and z/OS both define plain char as unsigned. */
    if (g_cf.target_arch == ARCH_S390X) return true;
    return cf_target_ilp32() || cf_target_aapcs64_unsigned();
}

static inline bool cf_batches_object_ir(void) {
    if (!(g_cf.cli_flags & CLI_HOSTED_OBJ) || g_cf.par_threads) return false;
    if (g_cf.target_arch == ARCH_ARM64) return true;
    /* x86-64 batches serially by default: the unbatched netlist is capped
     * at 64K nodes, which large kernel translation units exceed. */
    return g_cf.target_arch == ARCH_X64;
}

static inline bool cf_target_gpu(void) {
    return g_cf.target_arch == ARCH_CUDA || g_cf.target_arch == ARCH_HIP ||
           g_cf.target_arch == ARCH_METAL;
}

static inline bool cf_target_checks_overflow(void) {
    return !(g_cf.cli_flags & CLI_VERILOG) &&
           (g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64 ||
            g_cf.target_arch == ARCH_RV64 || g_cf.target_arch == ARCH_WASM);
}

/* Bulk block memory (OP_MEM_BLOCK) is emitted on the three native codegen
 * paths; the wasm, Verilog and GPU emitters have no case for it and keep the
 * per-element unrolled form. */
static inline bool cf_bulk_mem_ok(void) {
    if (g_cf.cli_flags & (CLI_VERILOG | CLI_GPU_RUN | CLI_GPU_DUMP))
        return false;
    return g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64 ||
           g_cf.target_arch == ARCH_RV64 || g_cf.target_arch == ARCH_LLVM || g_cf.target_arch == ARCH_ARM32 ||
           g_cf.target_arch == ARCH_PPC32 || g_cf.target_arch == ARCH_MIPS32 ||
           g_cf.target_arch == ARCH_OR1K || g_cf.target_arch == ARCH_S390X || g_cf.target_arch == ARCH_6809;
}

/* Computed goto (`&&label`, `goto *p`) needs the backend to materialise a code
 * label address (OP_LABEL_ADDR) and an indirect jump (OP_JMP_IND). */
static inline bool cf_computed_goto_ok(void) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    return g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64 ||
           g_cf.target_arch == ARCH_RV64 || g_cf.target_arch == ARCH_ARM32 ||
           g_cf.target_arch == ARCH_RV32 || g_cf.target_arch == ARCH_MIPS32 ||
           g_cf.target_arch == ARCH_PPC32 || g_cf.target_arch == ARCH_OR1K ||
           g_cf.target_arch == ARCH_X86 || g_cf.target_arch == ARCH_S390X || g_cf.target_arch == ARCH_LOONGARCH64 ||
           g_cf.target_arch == ARCH_JVM || g_cf.target_arch == ARCH_LLVM;
}

static inline bool cf_jit_preinit_scalars(void) {
    if (g_cf.cli_flags & (CLI_HOSTED | CLI_BARE_METAL | CLI_VERILOG | CLI_GPU_RUN | CLI_GPU_DUMP))
        return false;
    /* Windows --link also uses the in-memory linker. Cross-target images
     * need their initializer core even when the host ISA matches. */
    return g_cf.target_arch == HOST_ARCH && g_cf.target_os == HOST_OS;
}

/* Emission order can differ from core IDs after batching. */
static inline uint32_t cf_code_owner(uint32_t offset) {
    uint32_t owner = UINT32_MAX;
    if (offset >= g_cf.jit_len) return owner;
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (core->is_defined && core->jit_offset <= offset &&
            (owner == UINT32_MAX || core->jit_offset > g_cf.cores[owner].jit_offset))
            owner = i;
    }
    return owner;
}

static inline uint32_t cf_global_definition(uint32_t id) {
    /* Follow tentative-definition links, bounded by the global count: a
     * damaged/self-referential chain must terminate, not hang codegen. */
    uint32_t steps = g_cf.global_count;
    while (id < g_cf.global_count && g_cf.globals[id].replacement && steps--) {
        uint32_t next = (uint32_t)g_cf.globals[id].replacement - 1;
        if (next == id || next >= g_cf.global_count) break;
        id = next;
    }
    return id;
}

static inline int32_t cf_global_at_offset(uint32_t offset) {
    uint32_t lo = 0, hi = g_cf.global_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (g_cf.globals[mid].data_off <= offset) lo = mid + 1;
        else hi = mid;
    }
    if (!lo) return -1;
    uint32_t idx = lo - 1;
    while (idx > 0 && g_cf.globals[idx].data_off == g_cf.globals[lo - 1].data_off &&
           (g_cf.globals[idx].replacement || g_cf.globals[idx].byte_size == 0)) {
        idx--;
    }
    uint32_t def = cf_global_definition(idx);
    const GlobalVar *gv = &g_cf.globals[def];
    if (gv->byte_size == 0 || offset < gv->data_off || offset >= gv->data_off + gv->byte_size)
        return -1;
    return (int32_t)def;
}

static inline bool cf_preemptible_function(const IPCore *core) {
    if (!(g_cf.cli_flags & CLI_HOSTED_OBJ)) return false;
    if (core->is_static || core->visibility > VIS_DEFAULT) return false;
#ifdef __APPLE__
    return core->weak != 0;
#else
    return core->weak != 0 || (g_cf.cli_flags & CLI_PIC) != 0;
#endif
}

/* Does the target give `long double` its native extended type?  ARM64 SysV
 * uses IEEE binary128; x86-64 SysV uses x87 80-bit.  Windows keeps 64-bit
 * `long double` on both architectures. */
static inline bool cf_uses_quad(void) {
    if (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL)) return false;
    if (cf_target_windows()) return false;
    if (g_cf.target_arch == ARCH_ARM64) return CF_NATIVE_ARM_QUAD != 0;
    if (g_cf.target_arch == ARCH_X64)
        return CF_NATIVE_X87_QUAD != 0 ||
               (g_cf.target_os == CF_OS_LINUX && (g_cf.cli_flags & CLI_HOSTED_OBJ));
    if (g_cf.target_arch == ARCH_X86) return true; /* IA-32 always has the x87 FPU */
    return false;
}

/* Whether long double has a format that code generation does not have,
 * x87's 80-bit format or binary128, and is computed as double, which keeps
 * it out of the ABI: on x86-64 without native x87 support (see
 * CF_NATIVE_X87_QUAD), except for Windows targets outside native MinGW. */
static inline bool cf_long_double_unsupported(void) {
    return g_cf.target_arch == ARCH_X64 && !cf_uses_quad() &&
           (!cf_target_windows() || (CF_HOST_MINGW && CF_HOST_X87_LONG_DOUBLE));
}

/* That format, as diagnostics name it: the host's, where the host is
 * x86-64, and otherwise that of x86-64 SysV. */
static inline const char *cf_unsupported_long_double_format(void) {
    return CF_HOST_X64_BINARY128 ? "IEEE binary128" : "x87's 80-bit format";
}

static inline bool cf_uses_arm_quad(void) {
    return cf_uses_quad() && g_cf.target_arch == ARCH_ARM64;
}

/* x87 extended precision occupies 12 bytes on IA-32 and 16 on x64. */
static inline bool cf_uses_x87_quad(void) {
    return cf_uses_quad() && (g_cf.target_arch == ARCH_X64 || g_cf.target_arch == ARCH_X86);
}

static inline bool cf_core_has_quad_abi(const IPCore *core) {
    if (ty_is_quad(core->ret_type)) return true;
    for (uint8_t p = 0; p < core->num_params; p++) {
        if (ty_is_quad(g_cf.param_types[core->param_offset + p])) return true;
    }
    return false;
}

static inline bool cf_arm64_encode_logical_imm(uint64_t val, bool is64,
                                               uint8_t *out_n, uint8_t *out_immr,
                                               uint8_t *out_imms) {
    if (!is64) {
        uint32_t v32 = (uint32_t)val;
        if (v32 == 0u || v32 == 0xFFFFFFFFu) return false;
        val = (uint64_t)v32 | ((uint64_t)v32 << 32);
    } else if (val == 0ULL || val == ~0ULL) {
        return false;
    }

    unsigned max_size = is64 ? 64u : 32u;
    unsigned size = 2u;
    while (size <= max_size) {
        if (size == 64u || (((val >> size) | (val << (64u - size))) == val)) break;
        size <<= 1;
    }
    if (size > max_size) return false;

    uint64_t emask = (size == 64u) ? ~0ULL : ((1ULL << size) - 1ULL);
    uint64_t elem  = val & emask;
    if (elem == 0ULL || elem == emask) return false;

    unsigned pop = (unsigned)__builtin_popcountll(elem);
    unsigned rot = 0u;
    if ((elem & 1ULL) == 0ULL) {
        unsigned tz = (unsigned)__builtin_ctzll(elem);
        if ((elem >> tz) != ((1ULL << pop) - 1ULL)) return false;
        rot = size - tz;
    } else if ((elem & (1ULL << (size - 1u))) == 0ULL) {
        if (elem != ((1ULL << pop) - 1ULL)) return false;
        rot = 0u;
    } else {
        uint64_t inv  = (~elem) & emask;
        unsigned itz  = (unsigned)__builtin_ctzll(inv);
        unsigned ipop = size - pop;
        if ((inv >> itz) != ((1ULL << ipop) - 1ULL)) return false;
        rot = size - (itz + ipop);
    }

    uint8_t n    = (size == 64u) ? 1u : 0u;
    uint8_t immr = (uint8_t)(rot & (size - 1u));
    uint8_t imms = (uint8_t)((((~(size - 1u)) << 1) | (pop - 1u)) & 0x3Fu);

    /* Decode roundtrip verification matching ARM DecodeBitMasks */
    unsigned comb    = ((unsigned)n << 6) | ((unsigned)(~imms) & 0x3Fu);
    unsigned len     = (comb == 0u) ? 0u : (unsigned)(31 - __builtin_clz(comb));
    if (len < 1u || len > 6u) return false;
    unsigned dsize   = 1u << len;
    unsigned dlevels = dsize - 1u;
    unsigned dS      = (unsigned)imms & dlevels;
    unsigned dR      = (unsigned)immr & dlevels;
    if (dsize != size || dS == dlevels) return false;
    uint64_t welem = (1ULL << (dS + 1u)) - 1ULL;
    uint64_t demask = (dsize == 64u) ? ~0ULL : ((1ULL << dsize) - 1ULL);
    uint64_t delem = (dR == 0u) ? welem
                                : (((welem >> dR) | (welem << (dsize - dR))) & demask);
    for (unsigned s = dsize; s < 64u; s <<= 1) delem |= (delem << s);
    if (delem != val) return false;

    if (out_n)    *out_n = n;
    if (out_immr) *out_immr = immr;
    if (out_imms) *out_imms = imms;
    return true;
}

/* --- Cross-Module Pipeline Entry Points --- */
const char *cf_load_source(const char *path);
char     *cf_load_source_owned(const char *path);
char     *cf_grow_source_buffer(char *buf, const char *initial, size_t *capacity);
int      cf_fabric_init(void);
/* One-shot CLI output only. The slab remains writable and cannot run code. */
int      cf_fabric_init_output(void);
void     cf_fabric_write_enable(void);
void     cf_fabric_exec_enable(void);
#ifdef _WIN32
int64_t  cf_win_now_ns(void);
void     cf_win_flush_icache(void *ptr, size_t len);
int      cf_win_hw_threads(void);
#endif
void     cf_fabric_flush_icache(void *ptr, size_t len);
/* Bytes still available at g_cf.jit_buf.  The emitters bound against this
 * rather than JIT_BUF_SIZE because in library mode jit_buf is an *advanced*
 * cursor into the slab, not its base: checking against the full slab size let
 * a second cf_compile() write up to 4 MB past the end of the mmap. */
uint32_t cf_jit_capacity(void);
uint32_t cf_emit_asm_body(IPCore *core, uint32_t offset, uint32_t *capacity);

static inline bool cf_standalone_asm(void) {
    return g_cf.core_count && g_cf.cores[0].is_asm && !g_cf.node_count;
}
uint32_t cf_grow_object_buffer(uint32_t used, uint32_t additional);

/* --- Separate compilation / link mode (CLI_LINK) --- */
#define CF_LINK_MAX_SYMS   65536
#define CF_LINK_MAX_RELOCS 262144
void     cf_link_begin(void);
uint8_t *cf_jit_data_ptr(void);
/* Address of a defined thread-local global in the calling thread's private
 * JIT TLS block, initialising that block on first use.  `unit` is the data
 * arena of the compilation unit the global belongs to, `offset`/`size` its
 * range inside that unit. */
uint8_t *cf_jit_tls_addr(uint8_t *unit, uint32_t offset, uint32_t size);
/* Drop per-thread TLS blocks when a compilation unit's data is discarded. */
void cf_jit_tls_invalidate(void);
const char *cf_jit_strings_ptr(void);
/* Each JIT import has a template descriptor followed by its NUL-terminated
 * name. A null template selects host lookup on the calling thread. */
typedef struct { uint8_t *image; uint32_t size; } CfJitTlsRef;
const char *cf_jit_tls_ref(ExternFn *symbol);
void    *cf_jit_tls_extern_addr(const char *ref);
/* Ordinary patch offsets are in the code slab (at most 256 MB). This bit
 * marks a descriptor in the data arena, also across forked link workers. */
#define CF_LINK_TLS_RELOC 0x80000000u
void     cf_discard_jit_unit_data(void);
void     cf_link_end(void);
int      cf_link_active(void);
/* 1 while cf_link_finalize() is patching: emit-time resolution defers to a
 * relocation, but the finalizer must still be able to bind host libc. */
int      cf_link_resolving(void);
uint32_t cf_link_data_end(void);
uint32_t cf_link_reloc_count(void);
void     cf_link_set_data_end(uint32_t end);
void     cf_link_add_sym(const char *name, int is_code, uint32_t value, uint32_t body_value);

/* Multi-TU link as a library call (src/link_api.c; public via cfabric.h). */
int      cf_link_files(const char *const *paths, int n,
                       const char *const *inc_dirs, int n_include_dirs,
                       const char *const *defs, int n_defines,
                       int emit_only);
void    *cf_link_entry(void);
void    *cf_link_get_fn(const char *name);
void     cf_link_run_initializers(void);
uint32_t cf_link_code_size(void);
uint32_t cf_link_data_size(void);
uint32_t cf_link_relocation_count(void);
void    *cf_link_lookup(const char *name);
void    *cf_link_lookup_body(const char *name);
void     cf_link_record_reloc(uint32_t patch_off, const char *name);
int      cf_link_reloc_pending(const char *name);
void     cf_link_note_init(uint32_t jit_off);
int      cf_link_finalize(void);
void     cf_link_run_inits(void);
/* Parallel multi-TU link (POSIX fork + shared slab).  The plan must be set
 * before cf_fabric_init() so the slab and data arena are mapped MAP_SHARED;
 * cf_link_files() falls back to the sequential path whenever the plan cannot
 * be honoured or a worker fails. */
/* Doom sets the floor for both: tables.c emits ~378 KB of code and r_plane.c
 * declares ~134 KB of globals, so a smaller slice would reject the very
 * program parallel linking exists for.  The slab is virtual memory, lazily
 * touched, so the larger reserve costs no RSS. */
#define CF_LINK_CODE_SLICE  (1u << 19)   /* 512 KB of code per TU */
#define CF_LINK_DATA_SLICE  (1u << 18)   /* 256 KB of data per TU */
#define CF_LINK_SLAB_MAX    (256u << 20) /* refuse to plan a bigger slab */
void     cf_link_plan_set(int tus, int jobs);
int      cf_link_plan_jobs(void);
int      cf_link_plan_tus(void);
int      cf_link_slab_shared(void);
bool     cf_link_symbol_selected(uint32_t i);
uint32_t cf_link_sym_count(void);
void     cf_link_sym_get(uint32_t i, char *name, size_t cap,
                         int *is_code, uint32_t *value, uint32_t *body_value);
void     cf_link_reloc_get(uint32_t i, uint32_t *patch_off, char *name, size_t cap);
void    *cf_resolve_extern_quiet(const char *name);
int64_t  cf_now_ns(void);
void     cf_die(int line, const char *fmt, ...) __attribute__((noreturn));

/* Source regions that are not the user's file: a LOWERED capability is appended
 * to the translation unit the frontend lexes, so a diagnostic inside it would
 * otherwise name a line past the end of what the user wrote. The pipeline
 * registers the range each body occupies and cf_die names it. */
void     cf_diag_region_reset(void);
void     cf_diag_region_add(const char *name, int first, int last);
/* The region containing `line`, and its first line, or NULL. */
const char *cf_diag_region_find(int line, int *first);
static inline uint32_t cf_label_limit(void) {
    return g_cf.allow_buffer_growth ? MAX_LABELS : STATIC_LABELS;
}

static inline uint32_t cf_new_label(int line) {
    if (g_cf.label_count >= cf_label_limit())
        cf_die(line, g_cf.allow_buffer_growth ? "label table overflow"
                                             : "label table overflow (use --grow-buffers)");
    return g_cf.label_count++;
}
void     cf_add_include_dir(const char *dir);
void     cf_reset_ir(void);
void     cf_reset_core(IPCore *core);
void     cf_core_origin(IPCore *core, const char *file, uint32_t line, const char *fmt, ...);
void     cf_record_local_object(IPCore *core, uint32_t off, uint32_t size);
uint32_t cf_local_object_snapshot(void);
void     cf_local_object_restore(IPCore *core, uint32_t snap);
uint32_t cf_reserve_param_types(uint8_t count);
uint16_t cf_append_fn_sig(FnSig sig, int line);
uint32_t cf_save_body_params(const CfStr *names, uint8_t count);
void     cf_record_global_initializer(GlobalInit init);
uint32_t cf_add_const(int64_t value);

#define CF_BITS_UNSIGNED 0x80u

static inline uint8_t cf_bits_pack(uint8_t bits, bool is_unsigned) {
    if (bits == 0 || bits > 64) bits = 64;
    return (uint8_t)((bits & 0x7Fu) | (is_unsigned ? CF_BITS_UNSIGNED : 0u));
}

static inline uint8_t cf_bits_width(uint8_t packed) {
    uint8_t w = (uint8_t)(packed & 0x7Fu);
    return w ? w : 64;
}

static inline bool cf_bits_is_unsigned(uint8_t packed) {
    return (packed & CF_BITS_UNSIGNED) != 0;
}

static inline void cf_ir_set_node_bits(uint16_t id, uint8_t bits, bool is_unsigned) {
    if ((g_cf.cli_flags & CLI_VERILOG) && id < MAX_NODES) g_cf.node_bits[id] = cf_bits_pack(bits, is_unsigned);
}

static inline uint16_t cf_ir_append(uint8_t op, uint8_t flags, uint8_t aux,
                                    uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    uint16_t id = (uint16_t)g_cf.node_count++;
    g_cf.nodes[id] = (Node){op, flags, REG_NONE, aux, a, b, c, 0, imm};
    if (g_cf.cli_flags & (CLI_VERILOG | CLI_DEBUG)) {
        if (CF_DEBUG) CF_DEBUG->nodes[id] = CF_DEBUG->current;
        else g_cf.node_bits[id] = 0;
    }
    return id;
}
/* Plain fixed-size copies (no partial overlap). WIRE_NONE zeroes the
 * destination. Width limits scalar accesses, block_min sets the bulk cutoff. */
void cf_ir_copy_bytes(uint16_t dst, uint16_t src, uint32_t size, uint32_t width,
                      uint32_t block_min, uint8_t dst_aux, uint8_t src_aux);
/* Update a live, thread-confined 64-bit count and return the new value.
 * A retain can branch before overflow if given a label other than UINT32_MAX. */
uint16_t cf_ir_update_refcount(uint16_t address, int32_t offset, bool retain, uint32_t overflow);
/* Test the signed 64-bit overflow of an already emitted ADD, SUB, or MUL. */
uint16_t cf_ir_i64_overflow(uint8_t op, uint16_t left, uint16_t right, uint16_t result);
/* Test the signed MIN / -1 and MIN % -1 cases before executing the operation. */
uint16_t cf_ir_div_overflow(uint16_t left, uint16_t right, int64_t minimum);
uint16_t cf_ir_integer_series(uint16_t first, uint16_t count);
/* Nonempty [first, stop) modulo 2^64. Pass WIRE_NONE to sum the
 * counter itself, otherwise pass a loop-invariant integer term. */
uint16_t cf_ir_integer_range_delta(uint16_t first, uint16_t stop, uint16_t term);
uint16_t cf_ir_f64_series(uint16_t first, uint16_t stop, uint16_t seed, uint32_t scalar);
bool cf_ir_uses_arm_va_record(void);
uint16_t cf_ir_va_start(IPCore *core, uint16_t storage, int line);
uint16_t cf_ir_va_copy(IPCore *core, uint16_t storage, uint16_t source, int line);
uint16_t cf_ir_va_arg(uint16_t list, CType type, uint16_t *next_list, int line);
uint32_t cf_store_literal(const void *data, size_t length);
uint32_t cf_reserve_literal(size_t length);
enum CfRuntimeLibrary { CF_RUNTIME_GLIB = 1u, CF_RUNTIME_GOBJECT = 2u };
void     cf_load_host_runtime_libraries(uint32_t libraries, int line);
void     cf_load_runtime_libraries(uint32_t libraries, int line);
void    *cf_resolve_extern(const char *name);

/* --- Parallel-region safety predicates (shared by c_synth.c and opt.c) ---
 * c_synth.c uses them to skip a call site it would have to abort on later;
 * opt.c re-checks the emitted netlist as the authority. */
static inline bool cf_par_extern_pure(const char *name) {
    static const char *const k_pure[] = {
        "sqrt", "fabs", "floor", "ceil", "fmin", "fmax", "fmod", "pow",
        "exp", "exp2", "log", "log2", "log10", "sin", "cos", "tan",
        "asin", "acos", "atan", "atan2", "sinh", "cosh", "tanh",
        "round", "trunc", "nearbyint", "rint", "hypot", "cbrt",
        "memcpy", "memmove", "memset", "memcmp", "strlen", "strcmp", "strncmp",
        "abs", "labs", NULL
    };
    for (int i = 0; k_pure[i]; i++) {
        if (strcmp(name, k_pure[i]) == 0) return true;
    }
    return false;
}

/* Does this address expression reach global or string-pool memory? */
static inline bool cf_par_addr_shared(uint16_t w, uint32_t depth) {
    if (w == WIRE_NONE || w >= g_cf.node_count || depth > 24) return false;
    const Node *n = &g_cf.nodes[w];
    switch (n->op) {
    case OP_GLOB_ADDR:
    case OP_STR_ADDR:   return true;
    case OP_STACK_ADDR:
    case OP_FFLOP_RD:
    case OP_CONST:      return false;
    case OP_MEM_LD:     return cf_par_addr_shared(n->in0, depth + 1);
    default:            break;
    }
    return cf_par_addr_shared(n->in0, depth + 1) ||
           cf_par_addr_shared(n->in1, depth + 1) ||
           cf_par_addr_shared(n->in2, depth + 1);
}

/* --- Fork-Join Parallel Loop Runtime (runtime.c) --- */
typedef void (*cf_par_fn)(int64_t chunk, int64_t nchunks, void *ctx);
void     cf_run_parallel(cf_par_fn fn, int nchunks, void *ctx, int64_t trips);
extern bool cf_par_trace;
void     cf_set_par_threads(int n);
int      cf_hw_threads(void);

void     cf_lex_and_preprocess(const char *src, bool use_cli_defines);
bool     cf_write_dependencies(FILE *out, const char *src, const char *path, const char *target);
void     cf_synth_program(bool check_overflow, bool generated_source);
void     cf_synth_program_decls_only(void);
uint32_t cf_array_dimension(uint32_t length, uint32_t next, int line);
CType    cf_array_element(CType t);
uint32_t cf_type_size(CType t);
uint32_t cf_type_align(CType t);
void     cf_elide_free_calls(void);
void     cf_opt_netlist(void);
void     cf_opt_rust_core(IPCore *core);
#define MAX_PGO_BRANCHES 16384
extern CF_SCRATCH_EXTERN(uint32_t, g_cf_node_heat, MAX_NODES);
/* Set by PnR for spilled values that the native emitter may re-execute at each
 * use instead of storing/reloading them (single-use stack-relative loads). */
extern CF_SCRATCH_EXTERN(uint8_t, g_cf_remat, MAX_NODES);
extern uint64_t g_cf_pgo_core_counts[CF_PGO_TABLE(MAX_CORES)];
extern uint64_t g_cf_pgo_lbl_counts[CF_PGO_TABLE(MAX_LABELS)];
extern uint64_t g_cf_pgo_br_taken[CF_PGO_TABLE(MAX_PGO_BRANCHES)];
extern uint64_t g_cf_pgo_br_not_taken[CF_PGO_TABLE(MAX_PGO_BRANCHES)];
extern uint16_t g_cf_pgo_br_core_id[CF_PGO_TABLE(MAX_PGO_BRANCHES)];
extern uint16_t g_cf_pgo_br_ordinal[CF_PGO_TABLE(MAX_PGO_BRANCHES)];
extern uint32_t g_cf_pgo_br_count;
extern char     g_cf_pgo_gen_path[512];
extern char     g_cf_pgo_use_path[512];
uint32_t cf_op_latency(uint8_t op);
void     cf_pgo_save(const char *path);
void     cf_pgo_load(const char *path);
bool     cf_pgo_get_branch(const char *core_name, uint32_t br_ord,
                           uint64_t *taken, uint64_t *not_taken);
double   cf_branch_entropy(uint64_t taken, uint64_t not_taken);
void     cf_compute_core_heat(const IPCore *core);
void     cf_dump_heatmap(void);
/* Static timing: per-wire arrival times in abstract latency units.  A wire
 * with no Flip-Flop-to-Flip-Flop path reports CF_TIMING_NONE for the short
 * (hold) arrival. */
#define CF_TIMING_NONE 0xFFFFFFFFu
void     cf_set_timing_unit(double ns_per_unit);
void     cf_compute_timing(void);
void     cf_dump_timing(void);
uint32_t cf_timing_long(uint32_t node);
uint32_t cf_timing_short(uint32_t node);
uint32_t cf_timing_core_crit(const IPCore *core, double *out_fmax_mhz, uint32_t *out_work);
void     cf_pnr_allocate(int target_arch);
bool     cf_pnr_is_loop_header(uint32_t label, uint32_t position);
bool     cf_pnr_arm_int_store_only(uint32_t wire);
uint32_t cf_pnr_last_use(uint32_t node);

/* Order in which a core is emitted. A block that starts at a FLAG_COLD label
 * and is entered only by branches goes after the rest of the code, ending in a
 * jump to what followed it. */
#define CF_LAYOUT_BLOCKS 512u
#define CF_LAYOUT_NONE   UINT32_MAX
#define CF_LAYOUT_EPI    (UINT32_MAX - 1u)
typedef struct {
    const IPCore *core;
    uint32_t count, next;
    bool     cold;
    struct { uint32_t start, end; } block[CF_LAYOUT_BLOCKS];
} CfLayout;
void     cf_layout_init(CfLayout *layout, const IPCore *core, bool enabled);
bool     cf_layout_step(CfLayout *layout, uint32_t *node, uint32_t *jump);
bool     cf_layout_falls_to(const CfLayout *layout, uint32_t node, uint32_t label);

void     cf_bitstream_emit_arm64(void);
void     cf_arm64_emit_start(void);
void     cf_arm64_emit_batch(void);
void     cf_arm64_emit_finish(void);
#if CF_FRONTEND_C && defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
void     cf_seek_object_batch(uint32_t start);
void     cf_arm64_object_pipeline_begin(bool trace, bool try_source);
void     cf_arm64_object_pipeline_body(uint32_t index, uint32_t nodes);
bool     cf_arm64_object_pipeline_finish(void);
unsigned cf_arm64_object_source_jobs(void);
bool     cf_arm64_object_source_active(void);
void     cf_arm64_object_source_begin(void);
void     cf_arm64_object_source_cancel(void);
void     cf_arm64_object_source_span(uint32_t first, uint32_t end, bool parent_ir);
bool     cf_synth_object_body_span(uint32_t first, uint32_t end);
bool     cf_arm64_object_pipeline_active(void);
#else
static inline bool cf_arm64_object_pipeline_active(void) { return false; }
#endif
bool     cf_load_object_batch(void);
static inline bool cf_object_batch_is_whole_tu(void) { return !g_cf.partial_object_ir; }
bool     cf_arm64_write_elf(FILE *out);
bool     cf_arm64_write_elf_osabi(FILE *out, uint8_t osabi);
bool     cf_arm64_write_macho(FILE *out);
bool     cf_arm64_write_macho_platform(FILE *out, uint32_t platform);
void     cf_arm64_referenced_externs(bool used[MAX_EXTERNS]);
bool     cf_arm64_write_macho_executable(const char *path, const char *identifier);
bool     cf_arm64_write_macho_dylib(const char *path, const char *identifier,
                                    const char *install_name);
int      cf_arm64_link_files(const char *const *paths, int count, const char *out_path,
                             bool shared);
int      cf_arm64_write_elf_executable(const char *path);
int      cf_arm64_write_elf_shared(const char *path, const char *soname);
int      cf_arm64_link_elf_files(const char *const *paths, int count, const char *out_path,
                                 bool shared);
/* In-memory hosted object capture and multi-object linking (arm64 Mach-O/ELF). */
struct CfDwarf;
void    *cf_arm64_capture_object(void);
void     cf_arm64_release_object(void *object);
int      cf_arm64_link_objects(void *const *objects, int count, const char *out_path,
                               const char *identifier, bool shared, bool elf,
                               struct CfDwarf *dbg);
const GlobalInit *cf_global_initializers(uint32_t *count);
void     cf_bitstream_emit_x64(void);
void     cf_x64_reset_fixups(void);
void     cf_x64_emit_start(void);
void     cf_x64_emit_batch(void);
void     cf_x64_emit_finish(void);
enum CfX64FixKind {
    CF_X64_FIX_LBL_REL32 = 0,
    CF_X64_FIX_CORE_REL32,
    CF_X64_FIX_TAIL_REL32,
    CF_X64_FIX_CORE_ABS64,
    CF_X64_FIX_FP_POOL32,
    CF_X64_FIX_ABS_DATA,
    CF_X64_FIX_ABS_STRING,
    CF_X64_FIX_ABS_EXTERN
};
/* IA-32 fixups exported for the ELF32 object writer. */
enum CfX86FixKind {
    CF_X86_FIX_LBL_REL32 = 0,
    CF_X86_FIX_CORE_REL32,
    CF_X86_FIX_EXTERN_REL32,
    CF_X86_FIX_ABS_DATA,
    CF_X86_FIX_ABS_STRING,
    CF_X86_FIX_ABS_CORE,
    CF_X86_FIX_ABS_EXTERN,
    CF_X86_FIX_LBL_ABS32,
    CF_X86_FIX_ABS_TLS,
    CF_X86_FIX_LBL_REL16
};
uint32_t cf_x86_fixup_count(void);
void     cf_x86_fixup_get(uint32_t index, uint32_t *patch_off, uint32_t *kind, uint32_t *target);
int32_t  cf_x86_fixup_addend(uint32_t index);
uint32_t cf_x86_label_offset(uint32_t id);
bool     cf_elf32_x86_write(FILE *out);

uint32_t cf_x64_fixup_count(void);
uint32_t cf_x64_label_offset(uint32_t id);
uint32_t cf_rv64_label_offset(uint32_t id);
int      cf_rv64_write_elf_object(const char *path);
int      cf_rv64_write_elf_executable(const char *path, const char *runtime);
int      cf_rv64_write_elf_shared(const char *path, const char *soname);
int      cf_rv64_link_files(const char *const *paths, int count, const char *out_path,
                            bool shared);
void     cf_x64_fixup_get(uint32_t index, uint32_t *patch_off, uint32_t *kind,
                          uint32_t *target_id);
void     cf_x64_patch_image(uint64_t text_va, uint64_t data_va, uint64_t string_va,
                            bool strings_in_data, uint64_t (*import_va)(const char *));
void     cf_x64_patch_image_ex(uint64_t text_va, uint64_t data_va, uint64_t string_va,
                               bool strings_in_data, uint64_t (*import_va)(const char *),
                               uint64_t (*import_got_va)(const char *));
void     cf_pe_x64_snapshot_tls(uint32_t base);
int      cf_pe_x64_write(const char *path, bool linked);
int      cf_pe_x64_write_dll(const char *path, bool linked);
int      cf_macho_x64_write(const char *path, const char *identifier, struct CfDwarf *debug);
int      cf_pe_arm64_write(const char *path, bool linked);
int      cf_pe_arm64_write_dll(const char *path, bool linked);
uint32_t cf_coff_arm64_write(const char *path);
int      cf_arm64_link_pe_files(const char *const *paths, int count, const char *out_path,
                                bool shared);
int      cf_pe_x86_write(const char *path, bool linked);
int      cf_pe_x86_write_dll(const char *path, bool linked);
int      cf_coff_x86_write(const char *path);
int      cf_x86_link_pe_files(const char *const *paths, int count, const char *out_path,
                              bool shared);
int      cf_x86_write_elf_executable(const char *path);
int      cf_x86_link_elf_files(const char *const *paths, int count, const char *out_path,
                               bool shared);
int      cf_x86_write_elf_shared(const char *path, const char *soname);
int      cf_elf32_hosted_write(const char *path, const char *runtime);
int      cf_elf32_hosted_write_shared(const char *path, const char *soname);
int      cf_elf32_hosted_link_files(const char *const *paths, int count, const char *out_path,
                                    bool shared);
int      cf_x64_link_elf_files(const char *const *paths, int count, const char *out_path,
                               bool shared);
int      cf_x64_write_elf_object(const char *path);
int      cf_x64_write_macho_object(const char *path);
int      cf_x64_write_macho_dylib(const char *path, const char *identifier,
                                  const char *install_name);
int      cf_x64_link_macho_files(const char *const *paths, int count, const char *out_path,
                                 bool shared);
int      cf_x64_write_elf_executable(const char *path, struct CfDwarf *debug);
/* x86-64 in-memory hosted object capture and multi-object executable link. */
void    *cf_x64_capture_object(void);
void     cf_x64_release_object(void *object);
int      cf_x64_link_objects(void *const *objects, int count, const char *out_path,
                             const char *identifier, bool shared, bool elf,
                             struct CfDwarf *debug);
int      cf_x64_write_elf_shared(const char *path, const char *soname);
int      cf_coff_x64_write(const char *path);
uint32_t cf_link_init_count(void);
uint32_t cf_link_init_at(uint32_t index);
uint32_t cf_link_entry_offset(void);
int      cf_link_lookup_off(const char *name, int *is_code, uint32_t *offset);
void     cf_bitstream_emit_rv64(void);
void     cf_bitstream_emit_rv32(void);
void     cf_bitstream_emit_ppc32(void);
void     cf_bitstream_emit_mips32(void);
void     cf_bitstream_emit_or1k(void);
void     cf_bitstream_emit_s390x(void);
#define CF_S390X_SAVE_AREA 160u /* caller-provided area before stack arguments */

/* s390x fixup kinds.  BRANCH and RESOLVED are emitter-internal; the rest are
 * consumed by the ELF writer.  POOL_* fixups point at one 8-byte literal-pool
 * slot holding an address, CALL_* at a BRASL displacement field. */
#define CF_S390X_FIX_BRANCH       0u
#define CF_S390X_FIX_CORE_CALL    1u
#define CF_S390X_FIX_EXTERN_CALL  2u
#define CF_S390X_FIX_POOL_STR     3u
#define CF_S390X_FIX_POOL_GLOB    4u
#define CF_S390X_FIX_POOL_CORE    5u
#define CF_S390X_FIX_POOL_LABEL   6u
#define CF_S390X_FIX_POOL_TEXT    7u
#define CF_S390X_FIX_POOL_ZERO    8u
#define CF_S390X_FIX_RESOLVED     9u
#define CF_S390X_FIX_POOL_EXTERN 10u

typedef struct {
    uint32_t off;
    uint32_t target;
    uint8_t  kind;
} CfS390xFixup;

typedef struct { uint16_t wire; uint8_t size; } S390xArg;
typedef struct { uint32_t off; uint32_t slot; } S390xLarl;
typedef struct { uint32_t off; uint32_t target; uint8_t kind; } S390xPool;

uint32_t cf_s390x_fixup_count(void);
void     cf_s390x_fixup_get(uint32_t index, uint32_t *off, uint32_t *kind,
                            uint32_t *target);
uint32_t cf_s390x_label_offset(uint32_t id);
int      cf_s390x_write_elf_object(const char *path);
void     cf_bm_s390x_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                               uint32_t entry_off, uint32_t init_off, bool has_init,
                               const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
/* OpenRISC fixup records, consumed by the ELF32 OR1K object writer. */
enum CfOr1kFixup {
    CF_OR1K_FIX_BRANCH = 0, /* intra-core l.bf/l.bnf, resolved by the emitter */
    CF_OR1K_FIX_JMP,
    CF_OR1K_FIX_CORE_CALL,  /* l.jal to a core (R_OR1K_INSN_REL_26) */
    CF_OR1K_FIX_STR,        /* movhi/ori pair -> string pool */
    CF_OR1K_FIX_GLOB,       /* movhi/ori pair -> data arena */
    CF_OR1K_FIX_CORE_ADDR,  /* movhi/ori pair -> a core's code */
    CF_OR1K_FIX_LABEL_ADDR,
    CF_OR1K_FIX_TEXT_ADDR,  /* movhi/ori pair -> an image offset */
    CF_OR1K_FIX_SWITCH_ENTRY,
    CF_OR1K_FIX_EXTERN_CALL,
    CF_OR1K_FIX_OBJ_EXTERN
};
uint32_t cf_or1k_fixup_count(void);
void     cf_or1k_fixup_get(uint32_t index, uint32_t *off, uint32_t *kind, uint32_t *target);
uint32_t cf_or1k_label_offset(uint32_t label);
bool     cf_elf32_or1k_write(FILE *out);
/* MIPS32 fixup records, consumed by the ELF32 MIPS object writer. */
enum CfMips32Fixup {
    CF_MIPS32_FIX_BRANCH = 0, /* intra-core beq/bne, resolved by the emitter */
    CF_MIPS32_FIX_JMP,
    CF_MIPS32_FIX_CORE_CALL,  /* jal to a core (R_MIPS_26) */
    CF_MIPS32_FIX_STR,        /* lui/addiu pair -> string pool */
    CF_MIPS32_FIX_GLOB,       /* lui/addiu pair -> data arena */
    CF_MIPS32_FIX_CORE_ADDR,  /* lui/addiu pair -> a core's code */
    CF_MIPS32_FIX_LABEL_ADDR,
    CF_MIPS32_FIX_TEXT_ADDR,  /* lui/addiu pair -> an image offset */
    CF_MIPS32_FIX_SWITCH_ENTRY,
    CF_MIPS32_FIX_EXTERN_CALL,
    CF_MIPS32_FIX_OBJ_EXTERN
};
uint32_t cf_mips32_fixup_count(void);
void     cf_mips32_fixup_get(uint32_t index, uint32_t *off, uint32_t *kind, uint32_t *target);
uint32_t cf_mips32_label_offset(uint32_t label);
bool     cf_elf32_mips_write(FILE *out);
/* PPC32 fixup records, consumed by the ELF32 PPC object writer. */
enum CfPpc32Fixup {
    CF_PPC32_FIX_BRANCH = 0, /* intra-core bc, resolved by the emitter */
    CF_PPC32_FIX_JMP,
    CF_PPC32_FIX_CORE_CALL,  /* bl to a core */
    CF_PPC32_FIX_STR,       /* LIS/ORI pair -> string pool */
    CF_PPC32_FIX_GLOB,      /* LIS/ORI pair -> data arena */
    CF_PPC32_FIX_CORE_ADDR, /* LIS/ORI pair -> a core's code */
    CF_PPC32_FIX_LABEL_ADDR,
    CF_PPC32_FIX_TEXT_ADDR, /* LIS/ORI pair -> an image offset */
    CF_PPC32_FIX_SWITCH_ENTRY,
    CF_PPC32_FIX_EXTERN_CALL,
    CF_PPC32_FIX_OBJ_EXTERN
};
uint32_t cf_ppc32_fixup_count(void);
void     cf_ppc32_fixup_get(uint32_t index, uint32_t *off, uint32_t *kind, uint32_t *target);
uint32_t cf_ppc32_label_offset(uint32_t label);
bool     cf_elf32_ppc_write(FILE *out);
/* RV32 fixup records, consumed by the ELF32 RISC-V object writer. */
enum CfRv32Fixup {
    CF_RV32_FIX_BRANCH = 0,  /* intra-core B/J, resolved by the emitter */
    CF_RV32_FIX_JMP,
    CF_RV32_FIX_CORE_CALL,   /* JAL to a core */
    CF_RV32_FIX_STR,        /* LUI/ADDI pair -> string pool */
    CF_RV32_FIX_GLOB,       /* LUI/ADDI pair -> data arena */
    CF_RV32_FIX_CORE_ADDR,  /* LUI/ADDI pair -> a core's code */
    CF_RV32_FIX_LABEL_ADDR,
    CF_RV32_FIX_SWITCH_ENTRY,
    CF_RV32_FIX_EXTERN_CALL,
    CF_RV32_FIX_OBJ_EXTERN,
    CF_RV32_FIX_OBJ_TLS     /* LUI/ADDI pair for a TLS GOT slot address */
};
uint32_t cf_rv32_fixup_count(void);
void     cf_rv32_fixup_get(uint32_t index, uint32_t *off, uint32_t *kind, uint32_t *target);
uint32_t cf_rv32_label_offset(uint32_t label);
bool     cf_emit_console_program(void);
bool     cf_console_puts(const ExternFn *fn);
bool     cf_console_putchar(const ExternFn *fn);
void     cf_write_console_program(const char *path);
bool     cf_write_mz_header(FILE *file, uint32_t module_size, uint16_t extra,
                            uint16_t ss, uint16_t sp);
uint16_t cf_i8086_startup_size(void);
uint16_t cf_cpm_startup_size(void);
void     cf_bitstream_emit_x86(void);
void     cf_bitstream_emit_xtensa(void);
void     cf_bitstream_emit_z80(void);
void     cf_bitstream_emit_6502(void);
void     cf_bitstream_emit_65816(void);
void     cf_bitstream_emit_68k(void);
void     cf_bitstream_emit_sh2(void);
void     cf_bitstream_emit_8086(void);
void     cf_bitstream_emit_pdp11(void);
int      cf_la_write_object(const char *path);
void     cf_la_write_image(const char *path);
void     cf_bitstream_emit_loongarch64(void);
void     cf_bitstream_emit_avr(void);
void     cf_bitstream_emit_6809(void);
void     cf_bitstream_emit_arm32(void);
void     cf_bitstream_emit_arm32_thumb(void);
bool     cf_elf32_arm_write(FILE *out);
bool     cf_elf32_rv_write(FILE *out);
/* ARM32 relocation records, consumed by the ELF32 ARM object writer. */
enum CfArm32Fixup {
    CF_ARM32_FIX_BRANCH = 0, /* intra-core B/Bcc, resolved by the emitter */
    CF_ARM32_FIX_CORE_CALL,  /* BL to a core */
    CF_ARM32_FIX_STR,       /* literal delta to the string pool */
    CF_ARM32_FIX_GLOB,      /* literal delta to the data arena */
    CF_ARM32_FIX_CORE_ADDR, /* literal delta to a core's code */
    CF_ARM32_FIX_LABEL_ADDR,
    CF_ARM32_FIX_SWITCH_ENTRY,
    CF_ARM32_FIX_OBJ_STR,    /* MOVW/MOVT pair against .rodata */
    CF_ARM32_FIX_OBJ_GLOB,   /* MOVW/MOVT pair against a global */
    CF_ARM32_FIX_OBJ_CORE,   /* MOVW/MOVT pair against a function */
    CF_ARM32_FIX_OBJ_EXTERN, /* MOVW/MOVT pair against an extern */
    CF_ARM32_FIX_EXTERN_CALL,
    CF_ARM32_FIX_OBJ_TLS     /* absolute word holding a TLS GOT slot address */
};
uint32_t cf_arm32_fixup_count(void);
void     cf_arm32_fixup_get(uint32_t index, uint32_t *off, uint32_t *kind, uint32_t *target);
uint32_t cf_arm32_label_offset(uint32_t label);
void     cf_bpf_write(const char *path);
char    *cf_llvm_ir(size_t *length);
void     cf_bitstream_emit_wasm(void);
/* JVM target: lower every core through the typed stack IR and write one
 * classfile.  Strings live after the data arena in a shadow byte heap. */
bool     cf_jvm_emit(char *err, size_t errlen);
bool     cf_jvm_write(const char *path, char *err, size_t errlen);
void     cf_jvm_dispose(void);
extern uint32_t cf_jvm_stat_ins, cf_jvm_stat_locals, cf_jvm_stat_methods;
extern uint32_t cf_jvm_stat_fused, cf_jvm_stat_bytes;
uint32_t cf_jvm_string_base(void);
uint32_t cf_jvm_heap_bytes(void);
/* GPU targets: emit PTX, HIP C or Metal Shading Language from the netlist. */
/* The generated MSL parameter signals a buffer with a 32-bit byte count followed by text. */
#define CF_METAL_STDOUT_CAPACITY (64u * 1024u)
#define CF_METAL_STDOUT_PARAM "device atomic_uint *cf_stdout [[buffer(2)]]"
#define GPU_SRC_CAPACITY (4u * 1024u * 1024u)
void     cf_gpu_emit_source(void);
const char *cf_gpu_source(void);
uint32_t cf_gpu_source_len(void);
bool cf_gpu_restore_source(const char *text, size_t length);
uint32_t cf_gpu_entry_core(void);  /* id of the emitted cf_k_N kernel */
int      cf_gpu_launch(const char *source, uint64_t *args, unsigned nargs,
                       unsigned char *globals, size_t globals_bytes,
                       unsigned blocks, unsigned threads);
int      cf_metal_launch(const char *source, uint64_t *args, unsigned nargs,
                         unsigned char *globals, size_t globals_bytes,
                         unsigned blocks, unsigned threads);
/* Internal benchmark interface. Times are wall-clock intervals in ns. */
typedef struct {
    int64_t setup_ns, copy_in_ns, encode_ns, submit_wait_ns, copy_out_ns;
    int64_t driver_ns, gpu_ns;
    uint64_t max_buffer_bytes, recommended_working_set_bytes;
    unsigned simd_width, max_group_size;
} CfMetalLaunchProfile;
int      cf_metal_launch_profile(const char *source, uint64_t *args, unsigned nargs,
                                 unsigned char *globals, size_t globals_bytes,
                                 unsigned grid, unsigned group_size, CfMetalLaunchProfile *profile);
void    *cf_metal_args_ptr(void);
void    *cf_metal_globals_ptr(void);
int      cf_metal_launch_batch(const char *source, const void *calls, int ncalls,
                               unsigned blocks, unsigned threads);
int      cf_hip_launch(const char *source, uint64_t *args, unsigned nargs,
                       unsigned char *globals, size_t globals_bytes,
                       unsigned blocks, unsigned threads);
void    *cf_hip_args_ptr(void);
void    *cf_hip_globals_ptr(void);
int      cf_hip_launch_batch(const char *source, const void *calls, int ncalls,
                             unsigned blocks, unsigned threads);
int      cf_gpu_launch_batch(const char *source, const void *calls, int ncalls,
                             unsigned blocks, unsigned threads);
void     cf_gpu_emit_persistent(void);
const char *cf_gpu_kernel_filter(void);
void     cf_gpu_set_kernel_filter(const char *name);
uint32_t cf_gpu_device_extra_bytes(unsigned threads);
const char *cf_gpu_autoloop(const char *src);
int      cf_gpu_persistent_start(const char *source, int njobs, unsigned threads_per_job,
                                 size_t globals_bytes);
int      cf_gpu_persistent_submit(int job, const uint64_t *args,
                                  const unsigned char *globals, size_t globals_bytes);
int      cf_gpu_persistent_wait(int job, uint64_t *args,
                                unsigned char *globals, size_t globals_bytes);
void     cf_gpu_persistent_stop(void);
int      cf_hip_persistent_start(const char *source, int njobs, unsigned threads_per_job,
                                 size_t globals_bytes);
int      cf_hip_persistent_submit(int job, const uint64_t *args,
                                  const unsigned char *globals, size_t globals_bytes);
int      cf_hip_persistent_wait(int job, uint64_t *args,
                                unsigned char *globals, size_t globals_bytes);
void     cf_hip_persistent_stop(void);
int      cf_metal_persistent_start(const char *source, int njobs, unsigned threads_per_job,
                                   size_t globals_bytes);
int      cf_metal_persistent_submit(int job, const uint64_t *args,
                                    const unsigned char *globals, size_t globals_bytes);
int      cf_metal_persistent_wait(int job, uint64_t *args,
                                  unsigned char *globals, size_t globals_bytes);
void     cf_metal_persistent_stop(void);
uint32_t cf_bm_arm64_emit_stub(uint8_t *buf, uint32_t *main_bl_off,
                              uint32_t *init_bl_off, uint32_t *str_off_patch);
void     cf_bm_x64_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                         uint32_t entry_off, uint32_t init_off, bool has_init,
                         const uint8_t *str_pool, uint32_t str_len);
void     cf_bm_rv64_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                              uint32_t entry_off, uint32_t init_off, bool has_init,
                              const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_rv32_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                              uint32_t entry_off, uint32_t init_off, bool has_init,
                              const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_ppc32_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                              uint32_t entry_off, uint32_t init_off, bool has_init,
                              const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_mips32_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                               uint32_t entry_off, uint32_t init_off, bool has_init,
                               const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_psx_write_exe(const char *out_path, const uint8_t *code, uint32_t code_len,
                            uint32_t entry_off, uint32_t init_off, bool has_init,
                            const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_n64_write_rom(const char *out_path, const uint8_t *code, uint32_t code_len,
                            uint32_t entry_off, uint32_t init_off, bool has_init,
                            const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_or1k_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                             uint32_t entry_off, uint32_t init_off, bool has_init,
                             const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_x86_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                             uint32_t entry_off, uint32_t init_off, bool has_init,
                             const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_xtensa_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                                uint32_t entry_off, uint32_t init_off, bool has_init,
                                const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_z80_write_com(const char *out_path, const uint8_t *code, uint32_t code_len,
                             uint32_t entry_off, uint32_t init_off, bool has_init,
                             const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_6502_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                          uint32_t entry_off, uint32_t init_off, bool has_init,
                          const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_65816_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                           uint32_t entry_off, uint32_t init_off, bool has_init,
                           const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_68k_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                         uint32_t entry_off, uint32_t init_off, bool has_init,
                         const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_sh2_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                         uint32_t entry_off, uint32_t init_off, bool has_init,
                         const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_i8086_write_com(const char *out_path, const uint8_t *code, uint32_t code_len,
                               uint32_t entry_off, uint32_t init_off, bool has_init,
                               const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_i8086_write_exe(const char *out_path, const uint8_t *code, uint32_t code_len,
                               uint32_t entry_off, uint32_t init_off, bool has_init,
                               const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_x86_dos32_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                               uint32_t entry_off, uint32_t init_off, bool has_init,
                               const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
const uint8_t *cf_dos32_wrapper(bool line, uint32_t *len);
void     cf_x86_dos32_patch(uint8_t *code, uint32_t code_base, uint32_t str_base,
                            uint32_t data_base);
void     cf_bm_pdp11_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                           uint32_t entry_off, uint32_t init_off, bool has_init,
                           const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_avr_write_hex(const char *path, const uint8_t *image, uint32_t len);
void     cf_bm_6809_write(const char *out_path, const uint8_t *code, uint32_t code_len,
                          uint32_t entry_off, uint32_t init_off, bool has_init,
                          const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
void     cf_bm_arm32_write_elf(const char *out_path, const uint8_t *code, uint32_t code_len,
                              uint32_t entry_off, uint32_t init_off, bool has_init,
                              const uint8_t *str_pool, uint32_t str_len, uint32_t data_used);
/* The .COM writer patches string/global absolute references once the final
 * code size fixes their bases. */
void     cf_i8086_patch_data(uint8_t *buf, uint16_t str_base, uint16_t data_base);
void     cf_pdp11_patch_data(uint8_t *buf, uint16_t str_base, uint16_t data_base);
void     cf_m6809_patch_data(uint8_t *buf, uint16_t str_base, uint16_t data_base);
uint32_t cf_i8086_fixup_count(void);
void     cf_i8086_fixup_get(uint32_t index, uint32_t *off, uint32_t *kind, uint32_t *target);
uint32_t cf_i8086_code_base(void);
void     cf_verilog_emit(int out_fd);
void     cf_verilog_emit_tb(int out_fd);
/* Lean model output (--lean): combinational-subset emitter plus the
 * region-aware update/check helpers used by main.c's emit stage. */
bool     cf_lean_precheck(char *errbuf, size_t errsz);
void     cf_lean_emit(int out_fd, const char *source_name,
                     const char *human_text, size_t human_len);
/* 0 = fresh (no file), 1 = marked (human extracted, hash verified),
 * 2 = exists without markers, -1 = read/hash error (errbuf set). */
int      cf_lean_existing_state(const char *path, char **human_out,
                               size_t *human_len_out, char *errbuf, size_t errsz);
/* 0 = checked clean, 1 = elaboration/audit failure, 2 = lean missing/broken. */
int      cf_lean_check_file(const char *path, char *version_out, size_t version_sz,
                           char *errbuf, size_t errsz);
bool     cf_lean_mark_checked(const char *path, const char *version);

enum CfHlsPragmaKind {
    CF_HLS_PRAGMA_NONE = 0,
    CF_HLS_PRAGMA_KERNEL,
    CF_HLS_PRAGMA_PIPELINE,
    CF_HLS_PRAGMA_UNROLL,
    CF_HLS_PRAGMA_STREAM
};
void     cf_hls_pragma_add(uint32_t line, uint8_t kind, uint16_t value);
bool     cf_hls_pragma_take(uint32_t max_line, uint8_t kind, uint16_t *out_value);

/* Debug netlist dump (netlist_dump.c).  Shared by `--netlist` and by the
 * linker's per-TU hook (CF_LINK_NETLIST). */
const char *cf_op_name(uint8_t op);
void     cf_fmt_reg(uint8_t reg, int arch, char *buf);
void     cf_netlist_dump(FILE *f, const char *tu_label);
bool     cf_ir_validate(const char *stage);

int      cf_compile_pipeline(const char *src);
int      cf_compile_generated_c(const char *src, bool check_overflow);
int      cf_codegen(int64_t start, int64_t parsed, int64_t lowered);
int      cf_syscall_number(const Node *call);
/* Only the descriptor operations can fail. Map kernel errors to
 * -1 without introducing a libc dependency for thread-local errno. */
static inline bool cf_syscall_check_error(const Node *call) {
    return call->reg != REG_NONE && call->aux && g_cf.externs[call->imm].ret_type.base != TY_VOID;
}
void     cf_function_gc_add_root(const char *name);
const char *cf_function_gc_root(uint32_t index);
bool     cf_function_gc_is_explicit_root(const char *name);
void     cf_function_gc_begin(int units);
void     cf_function_gc_unit(int unit);
bool     cf_function_gc_discovering(void);
void     cf_function_gc_solve(void);
void     cf_function_gc_end(void);
void     cf_function_gc_prepare(bool c_initializers);
void     cf_function_gc_prepare_batches(bool c_initializers, const Node *const *body_nodes);
bool     cf_function_gc_init_live(uint32_t offset);
/* Direct IR frontends can snapshot completed bodies between functions. */
void     cf_native_batches_reset(void);
void     cf_native_batch_save(uint32_t threshold);
void     cf_native_batches_emit(int64_t start, int64_t parsed);
int      cf_codegen_object_batches(int64_t start, int64_t parsed, int64_t lowered,
                                   bool (*load)(void *), void *context);

#endif /* CFABRIC_IR_H */

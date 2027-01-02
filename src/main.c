/* ============================================================================
 * CFabric — Dual-ISA (ARM64 & x86-64) CLI Driver, Netlist/Disasm Dumper & Stats
 * Usage:
 *   ./cfabric [options] <file.c|file.s> [prog_args...]
 *   ./cfabric [options] -e "<c_code>"
 * Options:
 *   --arch=arm64|x64  Select target ISA (defaults to host ISA)
 *   --netlist         Dump synthesized FPGA circuit netlist
 *   --disasm          Dump raw emitted machine-code hex bytes/words
 *   --stats           Print synthesis, optimization, compile & execution telemetry
 *   --verilog         Emit synthesizable Verilog-2001 HLS RTL (-o out.v or stdout)
 *   --bare-metal      Emit bootable bare-metal kernel (-o kernel.bin / kernel.elf)
 * ============================================================================ */
#include "cfabric_ir.h"
#include "arch/xtensa_layout.h"
#include "rt_caps.h"
#include "rt_core.h"
#include "runtime/pyhost/pyhost_core.h"
#include "frontend/frontend.h"
#include "frontend/diag.h"
#if CF_FRONTEND_CHAPEL
#include "frontend/chapel/chapel.h"
#endif
#include "frontend/c/c_preprocess.h"
#include "arch/object.h"
#include "arch/dwarf.h"
#include "arch/i8086_enc.h"
#if CF_FRONTEND_VALA
#include "frontend/vala/cli.h"
#endif
#if CF_FRONTEND_V
#include "cf_vec.h"
#include "frontend/v/cbridge.h"
#endif
#include "pkgconfig/pkgconfig.h"
#include "link.h"
#include "util.h"
#include "policy.h"
#include "lsp/server.h"
#if CF_LEGACY_MICRO
#include "micro/micro_common.h"
#endif

static CfLanguage g_language = CF_LANG_AUTO;
static bool g_native_objc, g_objc_arc;
static bool g_verilog_tb = false;
static const char *debug_path;
static bool g_linker_force_system = false;

#include <sys/stat.h>

/* .m is shared with MicroMATLAB. Only inspect regular source files, never
 * stdin or arbitrary program arguments during the option pre-scan. */
static bool objc_source(const char *path) {
    struct stat st;
    if (!cf_safe_read_allowed(path) || stat(path, &st) || !S_ISREG(st.st_mode)) return false;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char buf[4097];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    const char *s = buf + strspn(buf, " \t\r\n");
    if (!strncmp(s, "@hw", 3) || !strncmp(s, "@hls", 4)) return false;
    return *s == '#' || *s == '@' || !strncmp(s, "//", 2) || !strncmp(s, "/*", 2) ||
           (*s != '%' && (strchr(s, '{') || strstr(s, "@interface") || strstr(s, "@implementation")));
}

static CfLanguage input_language(const char *path) {
    if (g_language != CF_LANG_AUTO) return g_language;
    CfLanguage lang = cf_frontend_detect((g_cf.cli_flags & CLI_INLINE_CODE) ? NULL : path);
    return lang == CF_LANG_MATLAB && objc_source(path) ? CF_LANG_OBJC : lang;
}
#include "cfabric.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <limits.h>

#define GPU_DEVICE_HEAP_BYTES (1024u * 1024u)
#include <unistd.h>
#include <sys/stat.h>
#include "binopt/binopt.h"

#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
#define CF_HOSTED_POSIX 1
#ifdef __APPLE__
#include <dlfcn.h>
#endif
#include <limits.h>
#include <spawn.h>
#include <sys/wait.h>

extern char **environ;
#endif

static bool g_self_contained_shared;
static bool g_windows_dll;
#ifndef CF_HOSTED_POSIX
static bool uses_macho_objects(void) { return false; }
static bool self_contained_macho_exe(void) { return false; }
static bool self_contained_macho_x64_exe(void) { return false; }
static bool self_contained_elf_target(void) { return false; }
static bool self_contained_elf_arm64_exe(void) { return false; }
static bool self_contained_elf_rv64_exe(void) { return false; }
static bool self_contained_elf_x64_exe(void) { return false; }
static bool self_contained_elf_x86_exe(void) { return false; }
static bool self_contained_elf32_exe(void) { return false; }
static bool elf32_arch(void) { return false; }
static bool native_object_target(void) { return false; }
static bool native_link_target(void) { return false; }
static char *native_gc_flag(void) { return (char *)0; }
#endif

static bool path_ends_with(const char *path, const char *suffix) {
    if (!path) return false;
    size_t n = strlen(path), m = strlen(suffix);
    return n >= m && strcmp(path + n - m, suffix) == 0;
}

static bool i8086_exe_path(const char *path) {
    return path_ends_with(path, ".exe") || path_ends_with(path, ".EXE");
}

static const char *arch_label(int arch) {
    if (arch == ARCH_ARM64) return "ARM64";
    if (arch == ARCH_X86)
        return g_cf.target_os == CF_OS_DOS ? "i386/MS-DOS"
             : (g_cf.target_cpu == CF_CPU_X86_I686 ? "i686" : "i386");
    if (arch == ARCH_RV64)  return "RV64";
    if (arch == ARCH_RV32)  return "RV32";
    if (arch == ARCH_PPC32) return "PPC32";
    if (arch == ARCH_MIPS32) return "MIPS32";
    if (arch == ARCH_OR1K) return "OpenRISC";
    if (arch == ARCH_LOONGARCH64) return "LoongArch64";
    if (arch == ARCH_S390X) return "s390x";
    if (arch == ARCH_XTENSA) return "Xtensa/ESP32";
    if (arch == ARCH_Z80)    return "Z80";
    if (arch == ARCH_6502)   return "6502";
    if (arch == ARCH_65816)  return "65816";
    if (arch == ARCH_AVR)    return "AVR/ATmega328P";
    if (arch == ARCH_6809)   return "6809/Vectrex";
    if (arch == ARCH_M68K)   return "68000";
    if (arch == ARCH_SH2)    return "SH-2";
    if (arch == ARCH_I8086)
        return g_cf.target_cpu == CF_CPU_DOS_8086 ? "8086/MS-DOS" : "386/MS-DOS";
    if (arch == ARCH_PDP11)  return "PDP-11";
    if (arch == ARCH_ARM32)  return "ARM32";
    if (arch == ARCH_CUDA)  return "CUDA/PTX";
    if (arch == ARCH_HIP)   return "HIP/ROCm";
    if (arch == ARCH_METAL) return "Metal/MSL";
    return "x86-64";
}

static bool is_ignored_option(const char *arg) {
    /* Accept these build-system flags as intentional no-ops. In particular,
     * dependency flags do not write depfiles and codegen uses its normal settings. */
    static const char *const ignored[] = {
        "-MD", "-MMD", "-MP",
        "-w", "-pipe",
        "-fno-common", "-fvisibility=hidden", "-fwrapv",
        /* Kernel (Kbuild) flags with no codegen effect in CFabric. The
         * optimizer is not strict-aliasing based, objects are emitted
         * non-PIC unless -fPIC is given, and there is no unwind info. */
        "-fno-strict-aliasing", "-fno-PIE", "-fconserve-stack",
        "-fno-var-tracking-assignments", "-maccumulate-outgoing-args",
        "-mskip-rax-setup", "-mno-3dnow", "-m64", "-v",
        /* Freestanding bare-metal builds: CFabric always compiles without a
         * hosted runtime, and its own codegen already omits frame pointers and
         * stack protectors where it chooses. */
        "-ffreestanding", "-fno-builtin", "-fomit-frame-pointer",
        "-fno-stack-protector", "-fno-unwind-tables",
        "-fno-asynchronous-unwind-tables", "-fasynchronous-unwind-tables", "-fno-ident", "-fno-omit-frame-pointer", "-foptimize-sibling-calls", "-fno-optimize-sibling-calls",
        "-fno-pic", "-fno-pie", "-fno-plt", "-fno-exceptions",
        "-fdata-sections", "-ffunction-sections",
        "-fno-data-sections", "-fno-function-sections",
        "-m32", "-mno-red-zone",
        "-mno-80387", "-mstackrealign", "-fshort-wchar",
    };
    /* Leave -Wl,..., -Wa,..., and -Wp,... to their respective drivers. */
    if (!strncmp(arg, "-W", 2) && (!arg[2] || arg[3] != ',')) return true;
    if (!strncmp(arg, "-mtune=", 7) || !strncmp(arg, "-mpreferred-stack-boundary=", 27))
        return true;   /* accepted: CFabric has one tuning for the baseline */
    /* Kbuild flag families with no CFabric counterpart: loop alignment,
     * macro-prefix remapping (debug info only), CET notes, and the
     * no-opposite hardening switches (CFabric makes none of the
     * assumptions these flags defend against). */
    static const char *const ignored_prefixes[] = {
        "-falign-jumps=", "-falign-loops=", "-falign-functions=",
        "-fmin-function-alignment=", "-fmacro-prefix-map=",
        "-fcf-protection=", "-ftrivial-auto-var-init=",
        /* CFabric's object writer never emits relaxable GOTPCRELX forms,
         * so the assembler's relax toggle is a no-op for -c compiles. */
        "-Wa,-mrelax-relocations=",
    };
    for (size_t i = 0; i < sizeof(ignored_prefixes) / sizeof(ignored_prefixes[0]); i++)
        if (!strncmp(arg, ignored_prefixes[i], strlen(ignored_prefixes[i]))) return true;
    static const char *const ignored_kernel[] = {
        "-fno-allow-store-data-races", "-fno-stack-clash-protection",
        "-fno-stack-check", "-fno-delete-null-pointer-checks",
        "-fno-strict-overflow", "-mno-fp-ret-in-387",
    };
    for (size_t i = 0; i < sizeof(ignored_kernel) / sizeof(ignored_kernel[0]); i++)
        if (!strcmp(arg, ignored_kernel[i])) return true;
    for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
        if (strcmp(arg, ignored[i]) == 0) return true;
    }
    return false;
}

typedef struct { uint32_t id, offset, size; } SizeEntry;

static int size_by_offset(const void *a, const void *b) {
    const SizeEntry *x = a, *y = b;
    return x->offset != y->offset ? (x->offset < y->offset ? -1 : 1) : (x->id < y->id ? -1 : 1);
}

static int size_by_bytes(const void *a, const void *b) {
    const SizeEntry *x = a, *y = b;
    return x->size != y->size ? (x->size > y->size ? -1 : 1) : (x->id < y->id ? -1 : 1);
}

static const char *size_path(const char *path) {
    static char cwd[PATH_MAX];
    if (!cwd[0] && !getcwd(cwd, sizeof(cwd))) cwd[0] = 0;
    size_t len = strlen(cwd);
    return len && !strncmp(path, cwd, len) && path[len] == '/' ? path + len + 1 : path;
}

/* Rank the emitted functions by machine-code bytes, then total them per
 * source file. A function's size runs to the next function's prologue, so
 * literal pools and jump tables count toward the function that owns them. */
static void dump_size_report(void) {
    SizeEntry *entries = malloc((g_cf.core_count + 1) * sizeof(*entries));
    if (!entries) cf_die(0, "cannot allocate the size report");
    uint32_t count = 0;
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (g_cf.console_code_len && (int)i != g_cf.main_core_id) continue;
        if (core->is_defined && core->jit_offset < g_cf.jit_len)
            entries[count++] = (SizeEntry){i, core->jit_offset, 0};
    }
    qsort(entries, count, sizeof(*entries), size_by_offset);
    for (uint32_t i = 0; i < count; i++)
        entries[i].size = (i + 1 < count ? entries[i + 1].offset : g_cf.jit_len) - entries[i].offset;
    qsort(entries, count, sizeof(*entries), size_by_bytes);
    while (count && !entries[count - 1].size) count--;

    double total = g_cf.jit_len ? g_cf.jit_len : 1;
    fprintf(stderr, "=== Code size by function (%u bytes, %u functions) ===\n", g_cf.jit_len, count);
    for (uint32_t i = 0; i < count; i++) {
        const IPCore *core = &g_cf.cores[entries[i].id];
        fprintf(stderr, "%9u %5.1f%%  %s", entries[i].size, 100.0 * entries[i].size / total,
                core->origin ? core->origin : core->name);
        if (core->origin_file) fprintf(stderr, "  %s:%u", size_path(core->origin_file), core->origin_line);
        fputc('\n', stderr);
    }

    /* Per file: reuse the entries, keyed by the first core seen from each file. */
    uint32_t files = 0;
    for (uint32_t i = 0; i < count; i++) {
        const char *file = g_cf.cores[entries[i].id].origin_file;
        uint32_t j = 0;
        while (j < files) {
            const char *other = g_cf.cores[entries[j].id].origin_file;
            if (file == other || (file && other && !strcmp(file, other))) break;
            j++;
        }
        if (j == files) entries[files++] = (SizeEntry){entries[i].id, 1, entries[i].size};
        else entries[j].size += entries[i].size, entries[j].offset++;
    }
    qsort(entries, files, sizeof(*entries), size_by_bytes);
    fprintf(stderr, "=== Code size by file ===\n");
    for (uint32_t i = 0; i < files; i++) {
        const char *file = g_cf.cores[entries[i].id].origin_file;
        fprintf(stderr, "%9u %5.1f%%  %5u fn  %s\n", entries[i].size, 100.0 * entries[i].size / total,
                entries[i].offset, file ? size_path(file) : "(no source location)");
    }
    free(entries);
}

static void dump_disasm(void) {
    fprintf(stderr, "=== Emitted %s Bitstream (%u bytes) ===\n",
            arch_label(g_cf.target_arch), g_cf.jit_len);
    if (g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_RV64) {
        for (uint32_t off = 0; off + 4 <= g_cf.jit_len; off += 4) {
            uint32_t w = 0;
            memcpy(&w, g_cf.jit_buf + off, 4);
            fprintf(stderr, "  %04x: %08x\n", off, w);
        }
    } else {
        for (uint32_t off = 0; off < g_cf.jit_len; off += 16) {
            fprintf(stderr, "  %04x:", off);
            for (uint32_t j = 0; j < 16 && off + j < g_cf.jit_len; j++) {
                fprintf(stderr, " %02x", g_cf.jit_buf[off + j]);
            }
            fprintf(stderr, "\n");
        }
    }
}

extern int g_wasm_wasi;
static int g_wasm_js = 0;

static void write_wasm_js_glue(const char *wasm_path) {
    char js_path[PATH_MAX];
    size_t n = strlen(wasm_path);
    if (n > 5 && !strcmp(wasm_path + n - 5, ".wasm"))
        snprintf(js_path, sizeof(js_path), "%.*s.mjs", (int)(n - 5), wasm_path);
    else
        snprintf(js_path, sizeof(js_path), "%s.mjs", wasm_path);
    cf_safe_check_output(js_path);
    FILE *fp = fopen(js_path, "w");
    if (!fp) {
        fprintf(stderr, "cfabric: warning: cannot write WASM JS glue '%s'\n", js_path);
        return;
    }
    fprintf(fp,
        "// Generated by CFabric --wasm-js (works in Cloudflare Workers, browsers, Node, and Bun)\n"
        "export async function instantiate(wasmSource, extraEnv = {}) {\n"
        "  let memory = null;\n"
        "  const decoder = new TextDecoder('utf-8');\n"
        "  const readCString = (ptr) => {\n"
        "    if (!memory) return '';\n"
        "    const u8 = new Uint8Array(memory.buffer);\n"
        "    let i = Number(ptr), end = i;\n"
        "    while (end < u8.length && u8[end] !== 0) end++;\n"
        "    return decoder.decode(u8.subarray(i, end));\n"
        "  };\n"
        "  const env = {\n"
        "    printf: (fmtPtr) => { const s = readCString(fmtPtr); return s.length; },\n"
        "    sin: Math.sin, cos: Math.cos, tan: Math.tan,\n"
        "    asin: Math.asin, acos: Math.acos, atan: Math.atan, atan2: Math.atan2,\n"
        "    exp: Math.exp, log: Math.log, pow: Math.pow,\n"
        "    sqrt: Math.sqrt, floor: Math.floor, ceil: Math.ceil,\n"
        "    fabs: Math.abs, fmod: (a, b) => a %% b,\n"
        "    ...extraEnv,\n"
        "  };\n"
        "  const mod = wasmSource instanceof WebAssembly.Module\n"
        "    ? wasmSource\n"
        "    : await WebAssembly.compile(wasmSource);\n"
        "  const inst = await WebAssembly.instantiate(mod, { env });\n"
        "  memory = inst.exports.memory || null;\n"
        "  return { instance: inst, exports: inst.exports, memory };\n"
        "}\n");
    fclose(fp);
}

static void print_usage(void) {
    fprintf(stderr,
        "CFabric — Quad-target (ARM64, x86-64, RISC-V 64 & wasm32) C99 Compiler & Micro-JIT\n"
        "Usage: cfabric [options] <file.c|file.ts|file.s|-> [prog_args...]\n"
        "       cfabric lsp       Start the stdio language server\n"
        "       cfabric [options] -e \"<c_code>\"\n"
        "Options:\n"
        "  --arch=arm64|x64|rv64|wasm  Target ISA (default: %s)\n"
        "  --target=sbpf-solana    Solana sBPF v0 ELF program (--arch=sbpf)\n"
        "  --arch=bpf              Linux eBPF ELF object (--target=bpfel-linux)\n"
        "  --arch=llvm, --llvm     Emit textual LLVM IR to -o file.ll or stdout\n"
        "  --arch=i686|i386          32-bit IA-32 (i686 adds cmov/bswap/fcmov)\n"
        "  --cpu=i686|i386           IA-32 instruction level\n"
        "  --target=x86_64-windows   Cross-compile Windows x64 (PE32+/COFF)\n"
        "  --target=i386-dos         MS-DOS MZ .EXE (direct console or IA-32 protected mode)\n"
        "  --target=<arch>-<os>[-abi] Select a target triple (e.g. aarch64-freebsd)\n"
        "  --os=windows|linux|macos|freebsd|netbsd|openbsd|dragonfly|dos|zos\n"
        "                            Target the named operating system ABI\n"
        "  --print-target            Print the resolved architecture and OS\n"
        "  --target=xtensa-esp32[s2|s3]-none-elf  ESP32 RAM ELF (call0)\n"
        "  --arch=xtensa           Xtensa QEMU sim; requires --bare-metal\n"
        "  --arch=z80              Zilog Z80 (CP/M .COM, ZX Spectrum .SNA, MSX1 .ROM)\n"
        "  --cpc                   Amstrad CPC 464/664 (.SNA snapshot or .DSK disk)\n"
        "  --msx2                  MSX2/V9938 (.ROM cartridge or .DSK MSX-DOS disk)\n"
        "  --arch=6502             MOS 6502 (C64 .prg, Apple II .a2, Apple I .a1/.mon, BBC .ssd, Atari 800 .xex, NES .nes)\n"
        "  --arch=65816            WDC 65C816 (SNES .sfc LoROM cartridge)\n"
        "  --arch=avr              ATmega328P (Intel HEX .hex/.ihex or raw flash .bin)\n"
        "  --arch=6809             Motorola 6809 (Vectrex .vec cartridge)\n"
        "  --arch=8086             Intel 8086 MS-DOS real-mode .COM/.EXE (run in DOSBox)\n"
        "  --cpu=386|8086          MS-DOS instruction level (default: 386)\n"
        "  --arch=pdp11            Digital PDP-11 raw image (DL11 console, 01000)\n"
        "  --arch=arm32            ARM 32-bit (ARMv7-A A32, AAPCS); requires --bare-metal\n"
        "  --arch=loongarch64      LA64 LP64D (QEMU virt ELF64, -c or --target=loongarch64-linux)\n"
        "  --target=esp32c2|esp32c3|esp32c5|esp32c6|esp32c61|bl616  RV32 RAM ELF\n"
        "  --target=riscv32im{c,ac}-unknown-none-elf  Integer ILP32 objects or QEMU virt ELF\n"
        "  --arch=rv32             RISC-V 32-bit (RV32IMAFD, ILP32); requires --bare-metal\n"
        "  --arch=ppc32            PowerPC 32-bit (big-endian ILP32); requires --bare-metal\n"
        "  --arch=mips32           MIPS32 (big-endian O32); requires --bare-metal\n"
        "  --arch=ps1              PlayStation 1 (MIPS R3000A, PS-X EXE); implies --bare-metal\n"
        "  --arch=n64              Nintendo 64 (MIPS R4300i, cartridge ROM); implies --bare-metal\n"
        "  --n64-ipl3=<file>       IPL3 bootcode image embedded in the N64 ROM\n"
        "  --arch=genesis          Sega Genesis / Mega Drive (M68000, cartridge ROM); implies --bare-metal\n"
        "  --arch=saturn           Sega Saturn (SH-2, CD image .iso or ROM cartridge .ss); implies --bare-metal\n"
        "  --saturn-ipbin=<file>   Splice the security and area code blocks from an IP.BIN\n"
        "  --arch=sh2              Hitachi SH-2 ELF (QEMU sh4); implies --bare-metal\n"
        "  --target=mipsel-bare    Little-endian MIPS32 for QEMU malta (PS1 codegen test)\n"
        "  --arch=or1k             OpenRISC 1000 (big-endian); requires --bare-metal\n"
        "  --arch=s390x            Linux s390x ELF64 image, object (-c) or static link (--link)\n"
        "  --target=s390x-zos     Experimental EBCDIC ELF64 objects and static links (--zos)\n"
        "  --jvm                   Emit one CFProgram.class through the typed stack IR\n"
        "  --gpu=gfx1030..gfx1036  Emit native wave32 HSA code for Chapel BF16 batches\n"
        "  --gpu=cuda|hip|metal    Emit PTX, HIP C or MSL kernel source (in-process)\n"
        "  --gpu-dump=<path>       Write GPU source to a file (default: stdout or -o)\n"
        "  --gpu-run               Launch the emitted kernel in-process and print args[255]\n"
        "  --gpu-arg=<int>         Kernel argument (repeatable, up to 16)\n"
        "  --gpu-threads=<N>       Threads per launch or CUDA block (default: 1)\n"
        "  --gpu-blocks=<N>        CUDA blocks per grid (default: 1)\n"
        "  --gpu-persistent-dump   Emit the persistent kernel form (testing)\n"
        "  --gpu-tensor-cores[=packed]  CUDA Chapel projections with rounded inputs and optional tiled weights\n"
        "  --gpu-sm=<arch>         Target CUDA 100a, 110a or 120a (PTX 9.0)\n"
        "  --gpu-inline-args       Pass void CUDA kernel arguments as a by-value slot array\n"
        "  --gpu-auto-loop         Rewrite simple counted loops as per-thread GPU work\n"
#if CF_FRONTEND_CHAPEL
        "  --gpu-async-tiles       Double-buffer packed CUDA tensor weights\n"
        "  --gpu-wmma              Enable RDNA3 wave32 matrix operations on packed HIP inputs\n"
        "  --gpu-token-tile=1|2|4|8  Reuse HIP weights across tokens\n"
        "  --gpu-row-lanes=4|8|16  Select a Chapel CUDA or HIP reduction subgroup\n"
        "  --gpu-schedule=auto|thread|warp  Select a Chapel CUDA or HIP row schedule\n"
        "  --gpu-tune              Benchmark a Chapel CUDA projection (off by default)\n"
        "  --gpu-rows=N --gpu-cols=N  Set the projection shape for --gpu-tune\n"
        "  --gpu-batch=N           Tune a six-argument batched Chapel projection\n"
        "  --gpu-device=N --gpu-repeats=N  Tuning device and launches per trial (0 and 64)\n"
        "  @tune(v1,v2)            CFabric Chapel config param choices for --gpu-tune\n"
        "  --gpu-tune-param=NAME=v1,v2  Search explicit Chapel settings (repeat for more axes)\n"
        "  --gpu-retune            Remeasure even when cached timings exist\n"
        "  --gpu-profile-out=<file>  Save measurements for offline --gpu-profile replay\n"
        "  --gpu-profile=<file>    Apply a measured Chapel CUDA projection schedule\n"
        "  --gpu-cache=<dir>       Reuse Chapel GPU kernel source across compilations\n"
#endif
        "  --gpu-kernel=<name>     Emit only that kernel function (skip host main)\n"
        "  -                      Read source from stdin (default C, --lang=ts for TypeScript)\n"
        "  --lang=objc            Compile Objective-C (.m or .objc) with Clang on macOS\n"
        "  -fobjc-arc             Enable Objective-C automatic reference counting\n"
        "  --objc-compiler=clang|cfabric  Select the macOS compiler (default clang)\n"
        "  --lang=<name>          Select frontend (auto by extension, asm for assembly)\n"
#if CF_FRONTEND_ADA
        "  --lang=chapel          Compile the Chapel subset (.chpl)\n"
        "  --lang=ada             Compile the Ada subset (.adb, .ads, .ada)\n"
#endif
#if CF_FRONTEND_RUBY
        "  --lang=ruby            Compile Ruby (.rb) directly to CFabric IR\n"
#endif
#if CF_FRONTEND_LUA
        "  --lang=lua             Compile Lua (.lua) directly to CFabric IR\n"
#ifdef CF_HOSTED_POSIX
        "  --lua-batch DIR FILE... Build one native executable per Lua file in DIR\n"
#endif
#endif
#if CF_LEGACY_MICRO
        "  --lang=microlua        Use the legacy Lua subset with a main function\n"
#endif
        "  --lang=wrenvm          Run full Wren on the embedded upstream VM (hosted baseline)\n"
        "  --lang=wren-native     Compile the closed-world dynamic Wren slice natively\n"
#if CF_LEGACY_MICRO
        "  -ea / -da              Enable / disable Java assertions (default disabled)\n"
#endif
        "  --pkg <name>           Resolve compiler and linker flags from a .pc package\n"
        "  --version              Print the CFabric version and host ISA\n"
        "  --zbb                  RV64: use Zbb (cpop/ctz) instead of SWAR sequences\n"
        "  --density              Prefer compact encodings (Xtensa .n, RV64 RVC, x86 rel8/imm8)\n"
        "  -g                     Embed DWARF source lines in ELF or Mach-O output (-g0 disables)\n"
        "  --debug-file=PATH      Write DWARF to a separate file instead (implies -g)\n"
        "  --wasm-names           wasm: emit the \"name\" section (debug symbols)\n"
        "  --netlist              Print synthesized FPGA circuit netlist\n"
        "  --timing[=<ns>]        Print static timing (longest/shortest path) per IP core\n"
        "                         --timing also reports Rust phase timings\n"
        "  --disasm               Dump emitted machine-code hex bitstream\n"
        "  --stats                Print compile/run telemetry\n"
        "  --size-report          Rank emitted functions and source files by code size\n"
        "  --rt-list              List the runtime capabilities the compiler can synthesize\n"
        "  --rt=embedded|synth    How a capability is provided: the frontend's own\n"
        "                         runtime, or the C the catalog carries (see --rt-list)\n"
        "  --checked              Verify the restricted C subset before emitting code\n"
        "  --safe                 Compile untrusted source without executing it\n"
        "  --safe-root=<dir>      Allow source reads under <dir> in safe mode (repeatable)\n"
        "  --overflow-checks      Check integer arithmetic and conversions in C, Chapel and TForth\n"
        "  --tforth-unsafe        Allow raw extern declarations in Typed Forth\n"
        "  --tforth-direct        Lower the supported Typed Forth subset directly\n"
        "  --parse-only           Check TypeScript syntax without loading imports or generating code\n"
        "  --check-only           Stop after frontend semantic checking (no lowering/codegen/link)\n"
        "  --stop-after=<stage>   Stop after parse|resolve|check|lower|codegen|emit\n"
        "  --diag-format=<fmt>    Diagnostic format: human (default) or jsonl\n"
        "  --filter-file=<text>   Check only units/files matching substring (frontend-defined)\n"
        "  --filter-unit=<text>   Check only units matching substring\n"
        "  --filter-symbol=<text> Check only symbols matching substring\n"
        "  --recover-check        Collect recoverable semantic errors (Rust opt-in)\n"
        "  --max-errors=<n>       Maximum diagnostics before stopping (default 1)\n"
        "  --trace-unit=<text>    Emit stage trace events for matching units/paths\n"
        "  --probe-unit=<text>    Emit stage probe events for matching units\n"
        "  --probe-file=<text>    Emit stage probe events for matching files\n"
        "  --trace-resolution     Trace method/function resolution and impl activation\n"
        "  --virtual-check        Rust: probe-scoped specialization/validation check only\n"
        "  --probe=<spec>         Rust: probe root for --virtual-check (repeatable)\n"
        "  --virtual-deps=<mode>  Rust virtual-check deps: auto|full (default auto)\n"
        "  --frontend-info        Print enabled frontend stage capabilities as JSONL\n"
        "  -E, --preprocess-only  Write preprocessed text to -o (or stdout) and stop\n"
        "  --build-py-ext         Build a Stable-ABI CPython extension from scalar functions (alias --py-build-ext)\n"
        "  --py-export=a,b        Limit --build-py-ext to the named functions\n"
        "  --emit-only            Compile and emit, then stop before running (native)\n"
        "  --link a.c b.s ...     Compile each file separately and link them (native, Windows or s390x)\n"
        "  --entry=SYMBOL         Set the static ELF linker's entry point\n"
        "  --side-deck=DLL        Write a z/OS IMPORT deck for public definitions\n"
        "  --jobs[=N]             Compile TUs concurrently for hosted links and --link\n"
        "  --no-simd             Disable packed vector instructions and auto-vectorization\n"
        "  --syscalls            Experimental: inline syscalls without setting errno\n"
        "                        Linux (x64, ARM64, RV64, s390x), macOS (x64, ARM64)\n"
        "  --no-free             Omit direct libc free calls for short-lived programs\n"
        "                        Retains allocations until process exit.\n"
        "  --gc-functions        Discard unreachable functions from generated programs\n"
        "  --keep-function=NAME  Keep a function and its dependencies with --gc-functions\n"
        "  --explain-parallel    Explain C loops and report runtime worker counts\n"
        "  --parallel[=N]         Split eligible loops across N threads (default: all CPUs)\n"
        "  --par-unroll[=N]       Force spatial unroll (N lanes, no threads; testing)\n"
        "  --verilog              Emit Verilator-clean Verilog-2001 RTL\n"
        "  --lean                 Emit a checkable Lean model of the compiled IR (combinational subset; -o path or stdout)\n"
        "  --lean-check           With --lean: elaborate the generated file with Lean before publishing it\n"
        "  --lean-force           With --lean: overwrite an existing output without cfabric regions\n"
        "  --bare-metal           Emit bootable bare-metal kernel (-o path)\n"
        "  --exe                  Emit a native executable or Windows x64 PE32+ (default: a.out / a.exe)\n"
        "  -c                     Emit an ELF, Mach-O, or Windows x64 COFF object\n"
        "  -shared                Link a native shared library (default: a.out)\n"
        "  -framework <name>      macOS: Link a framework with the system linker\n"
        "  -dynamiclib            macOS: Alias for -shared\n"
        "  -dynamic               macOS: Use dynamic linking\n"
        "  <object> ...           Link native objects and libraries into an executable\n"
        "  -M [-MT target]       Print C source and header dependencies as a make rule\n"
        "  -fPIC                  Enable the PIC macros for hosted output\n"
        "  -mtls-dialect=desc     Emit TLSDESC TLS accesses (x86-64/AArch64/RV64 ELF)\n"
        "  --grow-buffers         Allow larger sources, headers, and label tables (default: static)\n"
        "  -o <path>              Output path (before source, or after it in an output mode)\n"
        "  -I <dir>               Add #include search directory\n"
        "  -D NAME[=VAL]          Define macro\n",
        HOST_ARCH == ARCH_ARM64 ? "arm64" : (HOST_ARCH == ARCH_RV64 ? "rv64" : "x64"));
    cf_frontend_help_topics();
}

static bool link_option_has_arg(const char *arg) {
#ifdef __APPLE__
    if (!strcmp(arg, "-install_name") || !strcmp(arg, "-framework")) return true;
#endif
    return strcmp(arg, "-L") == 0 || strcmp(arg, "-l") == 0 || strcmp(arg, "-Xlinker") == 0 ||
           strcmp(arg, "-T") == 0 || !strcmp(arg, "--entry");
}

static bool is_link_option(const char *arg) {
#ifdef __APPLE__
    if (!strcmp(arg, "-framework") || !strcmp(arg, "-dynamic") || !strcmp(arg, "-install_name")) return true;
#endif
    return !strncmp(arg, "-l", 2) || !strncmp(arg, "-L", 2) || !strncmp(arg, "-Wl,", 4) ||
           !strncmp(arg, "--defsym=", 9) || !strncmp(arg, "--keep-section=", 15) ||
           !strcmp(arg, "--gc-sections") || !strcmp(arg, "--entry") || !strncmp(arg, "--entry=", 8) ||
           !strncmp(arg, "--side-deck=", 12) ||
           !strcmp(arg, "--no-warn-rwx-segments") || !strcmp(arg, "-T") ||
           !strcmp(arg, "-Xlinker") || !strcmp(arg, "-pthread") || !strcmp(arg, "-rdynamic") ||
           !strcmp(arg, "-nostdlib") || !strcmp(arg, "-nodefaultlibs") || !strcmp(arg, "-pie") ||
           !strcmp(arg, "-no-pie") || !strcmp(arg, "-static") || !strcmp(arg, "-s");
}

static bool is_shared_option(const char *arg) {
#ifdef __APPLE__
    if (strcmp(arg, "-dynamiclib") == 0) return true;
#endif
    return strcmp(arg, "-shared") == 0;
}

static bool is_link_artifact(const char *arg) {
    const char *name = strrchr(arg, '/');
    name = name ? name + 1 : arg;
    const char *suffix = strrchr(name, '.');
    return suffix && (!strcmp(suffix, ".o") || !strcmp(suffix, ".a") || !strcmp(suffix, ".dylib") ||
                      !strcmp(suffix, ".so") || strstr(name, ".so."));
}

static bool source_suffix(const char *path, const char *extension) {
    const char *suffix = strrchr(path, '.');
    return suffix && !strcasecmp(suffix, extension);
}

#if CF_FRONTEND_VALA
static bool uses_vala_source(char *const inputs[], int count) {
    for (int i = 0; i < count; i++) {
        const char *input = inputs[i];
        if (link_option_has_arg(input)) i++;
        else if (input[0] != '-' && !is_link_artifact(input) && input_language(input) == CF_LANG_VALA)
            return true;
    }
    return false;
}
#endif

static void add_define(const char *definition) {
    if (!definition || g_cf.cli_def_count >= 64) return;
    const char *eq = strchr(definition, '=');
    size_t length = eq ? (size_t)(eq - definition) : strlen(definition);
    uint32_t index = g_cf.cli_def_count++;
    if (length >= sizeof(g_cf.cli_defs_name[index])) length = sizeof(g_cf.cli_defs_name[index]) - 1;
    memcpy(g_cf.cli_defs_name[index], definition, length);
    g_cf.cli_defs_name[index][length] = '\0';
    snprintf(g_cf.cli_defs_val[index], sizeof(g_cf.cli_defs_val[index]), "%s", eq ? eq + 1 : "1");
}

static void configure_packages(void) {
    if (!g_cf.packages) return;
    cf_pkg_config_resolve(g_cf.packages);
    size_t count;
    char *const *flags = cf_pkg_config_cflags(g_cf.packages, &count);
    for (size_t i = 0; i < count; i++) {
        const char *flag = flags[i];
        if (!strncmp(flag, "-I", 2) || !strncmp(flag, "-isystem", 8)) {
            const char *dir = flag + (flag[1] == 'I' ? 2 : 8);
            if (!*dir && i + 1 < count) dir = flags[++i];
            if (*dir) cf_add_include_dir(dir);
        } else if (!strncmp(flag, "-D", 2)) {
            const char *definition = flag + 2;
            if (!*definition && i + 1 < count) definition = flags[++i];
            add_define(definition);
        } else if (!strcmp(flag, "-pthread")) {
            add_define("_REENTRANT");
        }
    }
}

/* A trailing argument that names a compilable or linkable file is almost
 * always a second input, not a program argument.  `cfabric --exe -o app a.c
 * b.c` used to fail with the generic "pass program arguments to the generated
 * executable", which hides the actual mistake. */
static bool prog_arg_is_input_file(const char *arg) {
    return is_link_artifact(arg) || source_suffix(arg, ".c") || source_suffix(arg, ".i") ||
           source_suffix(arg, ".vala") || source_suffix(arg, ".v") ||
           source_suffix(arg, ".lisp") || source_suffix(arg, ".s") ||
           source_suffix(arg, ".qasm") || cf_frontend_detect(arg) == CF_LANG_HOLYC;
}

static void die_trailing_args(int argc, char **argv, int start) {
    if (start >= argc) return;
    if (prog_arg_is_input_file(argv[start]))
        cf_die(0, "'%s' looks like another input file: use --link to compile several files",
               argv[start]);
    cf_die(0, "pass program arguments to the generated executable");
}

static bool is_s390x_arch(const char *s, size_t n) {
    return (n == 5 && (!strncmp(s, "s390x", n) || !strncmp(s, "zarch", n))) ||
           (n == 4 && !strncmp(s, "s390", n)) || (n == 7 && !strncmp(s, "systemz", n));
}

#if CF_FRONTEND_CHAPEL
/* Only inspect the command line for ambiguous short options. A standalone
 * -s still belongs to the linker. The link pre-scan and parser must agree
 * on how many arguments the option consumes, even before --lang. */
static bool chapel_input(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!strncmp(arg, "--lang=", 7) && strcmp(arg, "--lang=auto"))
            return cf_frontend_parse(arg + 7) == CF_LANG_CHAPEL;
        if (!strcmp(arg, "--") || !strcmp(arg, "-e")) break;
        if (!strcmp(arg, "-o") || !strcmp(arg, "-I") || !strcmp(arg, "-D")) { i++; continue; }
        if (arg[0] != '-' && cf_frontend_extension(arg) == CF_LANG_CHAPEL) return true;
    }
    return false;
}

#include "frontend/chapel/tune_options.inc"

static int chapel_option(int argc, char **argv, int i, ChapelOptions *options) {
    const char *arg = argv[i];
    if (chapel_tune_option(arg, options ? &ch_tune : NULL)) {
        if (options) { options->argc = argc; options->argv = argv; }
        return 1;
    }
    if (!strncmp(arg, "--gpu-profile=", 14)) {
        if (!arg[14]) cf_die(0, "--gpu-profile requires a profile file");
        if (options) {
            if (options->profile_path) cf_die(0, "select one --gpu-profile");
            options->profile_path = arg + 14;
        }
        return 1;
    }
    if (!strncmp(arg, "--gpu-cache=", 12)) {
        if (!arg[12]) cf_die(0, "--gpu-cache requires a directory");
        if (options) {
            options->cache_dir = arg + 12;
            options->argc = argc;
            options->argv = argv;
        }
        return 1;
    }
    if (!strcmp(arg, "--gpu-async-tiles")) {
        if (options) options->async_tiles = true;
        return 1;
    }
    if (!strcmp(arg, "--gpu-wmma")) {
        if (options) options->wmma = true;
        return 1;
    }
    if (!strncmp(arg, "--gpu-token-tile=", 17)) {
        const char *value = arg + 17;
        if (strcmp(value, "1") && strcmp(value, "2") && strcmp(value, "4") && strcmp(value, "8"))
            cf_die(0, "--gpu-token-tile expects 1, 2, 4 or 8");
        if (options) options->token_tile = (unsigned)atoi(value);
        return 1;
    }
    if (!strncmp(arg, "--gpu-row-lanes=", 16)) {
        const char *value = arg + 16;
        if (strcmp(value, "4") && strcmp(value, "8") && strcmp(value, "16"))
            cf_die(0, "--gpu-row-lanes expects 4, 8 or 16");
        if (options) options->row_lanes = (unsigned)atoi(value);
        return 1;
    }
    if (!strncmp(arg, "--gpu-schedule=", 15)) {
        ChapelSchedule schedule;
        if (!strcmp(arg + 15, "auto")) schedule = CH_SCHEDULE_AUTO;
        else if (!strcmp(arg + 15, "thread")) schedule = CH_SCHEDULE_THREAD;
        else if (!strcmp(arg + 15, "warp")) schedule = CH_SCHEDULE_WARP;
        else cf_die(0, "--gpu-schedule expects auto, thread or warp");
        if (options) options->schedule = schedule;
        return 1;
    }
    if (!strncmp(arg, "-M", 2) && strcmp(arg, "-MT") && strcmp(arg, "-MD") &&
        strcmp(arg, "-MMD") && strcmp(arg, "-MP") && chapel_input(argc, argv)) {
        const char *dir = arg[2] ? arg + 2 : i + 1 < argc ? argv[i + 1] : NULL;
        if (!dir || !*dir || *dir == '-') cf_die(0, "Chapel -M requires a directory");
        if (options) {
            if (options->dir_count == CH_MAX_DIRS) cf_die(0, "too many Chapel module directories");
            options->dirs[options->dir_count++] = dir;
        }
        return arg[2] ? 1 : 2;
    }
    if (strncmp(arg, "-s", 2) || !strncmp(arg, "-std=", 5) ||
        !strcmp(arg, "-shared") || !strcmp(arg, "-static")) return 0;
    if (!arg[2] && (i + 1 == argc || argv[i + 1][0] == '-' || !strchr(argv[i + 1], '='))) return 0;
    if (!chapel_input(argc, argv)) return 0;
    if (options) {
        if (options->count == CH_MAX_SETTINGS) cf_die(0, "too many Chapel settings");
        options->settings[options->count++] = arg[2] ? arg + 2 : argv[i + 1];
    }
    return arg[2] ? 1 : 2;
}
#endif

static bool needs_native_link(int argc, char **argv, bool *compile_only, bool *link_mode) {
    /* The common one-file forms need no link-option or language scan. */
    if (argc == 2 && argv[1][0] != '-') return is_link_artifact(argv[1]);
    if (argc == 4 && !strcmp(argv[1], "-o") && argv[3][0] != '-')
        return is_link_artifact(argv[3]);

    bool output = false, first_artifact = false, artifact = false, link_flag = false, jobs = false;
    bool s390x = false, cf_linker = false;
    bool vala_source = false, v_source = false, c_source = false, ts_source = false, typed_forth_source = false;
    bool possible_objc = false, swift_source = false, asm_source = false, holyc_source = false, gc_functions = false, windows = false;
    int files = 0;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (arg[0] != '-') {
            bool binary = is_link_artifact(arg);
            if (!files) first_artifact = binary;
            artifact |= binary;
            if (!binary) {
                CfLanguage lang = cf_frontend_detect(arg);
                possible_objc |= lang == CF_LANG_MATLAB || lang == CF_LANG_OBJC;
                vala_source |= source_suffix(arg, ".vala");
                v_source |= CF_FRONTEND_V && lang == CF_LANG_V;
                c_source |= source_suffix(arg, ".c") || source_suffix(arg, ".i");
                holyc_source |= CF_FRONTEND_HOLYC && lang == CF_LANG_HOLYC;
                swift_source |= CF_FRONTEND_SWIFT && source_suffix(arg, ".swift");
                asm_source |= source_suffix(arg, ".s");
                ts_source |= CF_FRONTEND_TS && source_suffix(arg, ".ts");
                typed_forth_source |= CF_FRONTEND_TYPED_FORTH && lang == CF_LANG_TYPED_FORTH;
            }
            files++;
            continue;
        }
        if (!strcmp(arg, "--")) break;
#if CF_FRONTEND_CHAPEL
        int consumed = chapel_option(argc, argv, i, NULL);
        if (consumed) { i += consumed - 1; continue; }
#endif
        if (!files && !strcmp(arg, "-M")) return false;
        if (!strcmp(arg, "-MT") || !strcmp(arg, "--pkg") || !strcmp(arg, "--crate-graph") || !strcmp(arg, "--py-pkg-graph") || !strcmp(arg, "--cfg") || !strcmp(arg, "--safe-root") || cf_frontend_option_has_arg(arg)) { i++; continue; }
        if (!strcmp(arg, "-c")) { *compile_only = true; return false; }
        if (!strcmp(arg, "-e")) return false;
        if (!strcmp(arg, "--link")) {
            /* Link options such as --entry can precede --link. */
            if (!files) *link_mode = true;
            return false;
        }
        if (!strcmp(arg, "--linker=cfabric")) cf_linker = true;
        if (!strcmp(arg, "--linker=system")) cf_linker = false;
        if (!strcmp(arg, "--zos")) s390x = true;
        if (!strncmp(arg, "--arch=", 7)) s390x = is_s390x_arch(arg + 7, strlen(arg + 7));
        if (!strncmp(arg, "--target=", 9)) s390x = is_s390x_arch(arg + 9, strcspn(arg + 9, "-"));
        if (is_shared_option(arg) && (!files || output || artifact)) return true;
        if (!strcmp(arg, "--exe")) output = true;
        if (!strcmp(arg, "--gc-functions")) gc_functions = true;
        if (!strcmp(arg, "--windows") || !strcmp(arg, "--os=windows") ||
            !strcmp(arg, "--target=x86_64-windows") || !strcmp(arg, "--target=x64-windows") ||
            !strcmp(arg, "--target=x86_64-pc-windows-msvc")) windows = true;
        else if (!strncmp(arg, "--os=", 5)) windows = false;
        if (!strcmp(arg, "-o")) { output = true; i++; continue; }
        if (!strcmp(arg, "--jobs") || !strncmp(arg, "--jobs=", 7)) {
            jobs = true;
            if (!arg[6]) i++;
            continue;
        }
        if (!strcmp(arg, "-I") || !strcmp(arg, "-D") || !strcmp(arg, "-x")) { i++; continue; }
        if (is_link_option(arg)) {
            if (!files || output) link_flag = true;
            if (link_option_has_arg(arg)) i++;
        }
    }
    if (windows) {
        *link_mode = gc_functions && output && files > 1 && !artifact && !link_flag;
        return false;
    }
    return first_artifact || link_flag || (s390x && cf_linker && files) ||
           (output && (artifact || (possible_objc && files > 1) || ((vala_source || v_source || swift_source) && c_source) ||
                       ((jobs || gc_functions || ts_source || typed_forth_source || holyc_source || asm_source) && files > 1)));
}

#if CF_FRONTEND_RUST
static const char *g_rust_crate_graph = NULL;
static const char *g_rust_cfg_specs[64];
static size_t g_rust_cfg_count = 0;
static int g_rust_core_link = 0;
static int g_rust_part_index = 0;
static int g_rust_part_count = 1;
#define CF_RUST_BATCH_MAX 64
static const char *g_rust_batch_outs[CF_RUST_BATCH_MAX];
static int g_rust_batch_out_count = 0;
#define CF_RUST_CRATE_BATCH_MAX 256
static const char *g_rust_crate_batch_names[CF_RUST_CRATE_BATCH_MAX];
static const char *g_rust_crate_batch_outs[CF_RUST_CRATE_BATCH_MAX];
static int g_rust_crate_batch_count = 0;
static int g_rust_crate_batch_jobs = 0;
#endif
static int g_rust_test_mode = 0;
static int g_py_test_mode = 0;
static int g_py_hybrid_mode = 0;
static int g_py_build_ext = 0;
static const char *g_py_ext_export = NULL;
static const char *g_safe_roots[64];
static int g_safe_root_count = 0;
static bool g_grow_buffers_explicit = false;

#if CF_FRONTEND_PYTHON
static const char *g_py_pkg_graph = NULL;
static int g_py_jit_threshold = 10;
static int g_py_jit_all = 0;
static int g_py_jit_stats = 0;
static int g_py_jit_stats_json = 0;
static const char *g_py_jit_allowlist = NULL;
static const char *g_py_site_packages = NULL;

#if CF_FRONTEND_PYTHON
static int64_t cfabric_py_jit_compile_cb(const char *src, const char *fn_name,
                                         int *out_arity, uint32_t *out_fp_mask, int *out_ret_fp) {
    if (!src || !fn_name) return 0;
    if (cf_fabric_init() != 0) return 0;
    if (!g_cf.jit_slab_cur) g_cf.jit_slab_cur = g_cf.jit_buf;
    uint8_t *slot_buf = g_cf.jit_slab_cur;
    uint32_t saved_flags = g_cf.cli_flags;
    int saved_lib = g_cf.lib_mode;
    uint32_t saved_data0 = g_cf.data_base;
    jmp_buf saved_jmp;
    memcpy(&saved_jmp, &g_cf.err_jmpbuf, sizeof(jmp_buf));

    if (setjmp(g_cf.err_jmpbuf) != 0) {
        g_cf.cli_flags = saved_flags;
        g_cf.lib_mode = saved_lib;
        g_cf.data_base = saved_data0;
        memcpy(&g_cf.err_jmpbuf, &saved_jmp, sizeof(jmp_buf));
        return 0;
    }

    g_cf.jit_buf = slot_buf;
    g_cf.jit_len = 0;
    g_cf.jit_unit_data = NULL;
    g_cf.lib_mode = 1;
    g_cf.data_base = 0;
    g_cf.cli_flags &= ~(CLI_VERILOG | CLI_BARE_METAL | CLI_HOSTED |
                        CLI_EMIT_ONLY | CLI_GPU_DUMP | CLI_GC_FUNCTIONS);

    python_set_jit_mode(1);
    cf_frontend_compile(CF_LANG_PYTHON, src, "<py-autojit>");
    cf_fabric_flush_icache(slot_buf, g_cf.jit_len);

    char sym[160];
    snprintf(sym, sizeof(sym), "__cf_py_%s", fn_name);
    int64_t addr = 0;
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->jit_offset == UINT32_MAX) continue;
        if (!strcmp(core->name, sym)) {
            addr = (int64_t)(uintptr_t)(slot_buf + core->jit_offset);
            if (out_arity) *out_arity = (int)core->num_params;
            if (out_fp_mask) {
                uint32_t mask = 0;
                for (uint32_t p = 0; p < core->num_params && p < 32; p++) {
                    if (core->slots[p].is_fp) mask |= (1u << p);
                }
                *out_fp_mask = mask;
            }
            if (out_ret_fp) *out_ret_fp = (core->ret_type.base == TY_F64) ? 1 : 0;
            break;
        }
    }
    if (addr) {
        uint32_t adv = (g_cf.jit_len + 15u) & ~15u;
        g_cf.jit_slab_cur = slot_buf + adv;
    }

    g_cf.cli_flags = saved_flags;
    g_cf.lib_mode = saved_lib;
    g_cf.data_base = saved_data0;
    memcpy(&g_cf.err_jmpbuf, &saved_jmp, sizeof(jmp_buf));
    return addr;
}
#endif /* CF_FRONTEND_PYTHON (pyhost JIT callback) */
#endif /* CF_FRONTEND_PYTHON */

#if CF_FRONTEND_PYTHON || CF_FRONTEND_C || CF_FRONTEND_VALA || CF_FRONTEND_TS || \
    CF_FRONTEND_TYPED_FORTH || CF_FRONTEND_RUST || CF_FRONTEND_V || CF_FRONTEND_FAB || CF_FRONTEND_HOLYC
#define CF_HAS_PY_EXT_BUILDER 1
/* ---- Python extension module builder (--py-build-ext) ---------------------
 * Emits a standalone Stable-ABI CPython extension from any CFabric frontend
 * that lowers functions to plain scalar C-ABI cores. The wrapper shim is
 * hand-written C using only the CPython stable ABI (no <Python.h>, no
 * libpython); the compiled program object is linked in with it. */
static void py_ext_mod_name(const char *path, char *out, size_t cap) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t n = strlen(base);
    if (n > 3 && !strcmp(base + n - 3, ".py")) n -= 3;
    else if (n > 3 && !strcmp(base + n - 3, ".so")) n -= 3;
    else if (n > 6 && !strcmp(base + n - 6, ".dylib")) n -= 6;
    const char *dot = memchr(base, '.', n);
    if (dot) n = (size_t)(dot - base);
    if (n >= cap) n = cap - 1;
    for (size_t i = 0; i < n; i++) {
        char c = base[i];
        out[i] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_') ? c : '_';
    }
    out[n] = '\0';
    if (!out[0]) snprintf(out, cap, "cf_ext");
}

static int write_standalone_object(const char *path);
static int run_cc(char *const args[], const char *action);
static int write_core_object(const char *source, CfLanguage lang, const char *dir,
                             char *path, size_t capacity);

static char *py_ext_read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return NULL; }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t nr = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[nr] = '\0';
    return buf;
}

static bool py_ext_export_listed(const char *list, const char *name) {
    if (!list) return false;
    size_t n = strlen(name);
    const char *p = list;
    while (*p) {
        while (*p == ',' || *p == ' ' || *p == '\t') p++;
        const char *s = p;
        while (*p && *p != ',') p++;
        const char *e = p;
        while (e > s && (e[-1] == ' ' || e[-1] == '\t')) e--;
        if ((size_t)(e - s) == n && !strncmp(s, name, n)) return true;
    }
    return false;
}

/* C type used to call a core through the C ABI. NULL means not exportable. */
static const char *py_ext_ctype(CType t) {
    if (t.ptr_depth || t.is_array) return NULL;
    switch (t.base) {
    case TY_VOID: return "void";
    case TY_BOOL: return "_Bool";
    case TY_I8:  return "int8_t";
    case TY_U8:  return "uint8_t";
    case TY_I16: return "int16_t";
    case TY_U16: return "uint16_t";
    case TY_I32: return "int32_t";
    case TY_U32: return "uint32_t";
    case TY_I64: return "int64_t";
    case TY_U64: return "uint64_t";
    case TY_F32: return "float";
    case TY_F64: return "double";
    default: return NULL;
    }
}

static bool py_ext_csym(const char *s) {
    if (!s[0] || !((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z') || s[0] == '_'))
        return false;
    for (const char *p = s + 1; *p; p++)
        if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
              (*p >= '0' && *p <= '9') || *p == '_')) return false;
    return true;
}

typedef struct {
    const IPCore *core;
    const char *sym;
    char pyname[128];
    CType ptype[6];
    CType ret;
    uint8_t np;
    bool ret_void;
} PyExtFn;

static int cfabric_py_build_ext(const char *input_path, const char *out_path, CfLanguage lang) {
    char mod_name[128];
    py_ext_mod_name(out_path ? out_path : input_path, mod_name, sizeof(mod_name));
    char final_out[PATH_MAX];
    if (out_path && out_path[0]) snprintf(final_out, sizeof(final_out), "%s", out_path);
    else snprintf(final_out, sizeof(final_out), "%s.so", mod_name);

    char *src = py_ext_read_file(input_path);
    if (!src) {
        fprintf(stderr, "cfabric: cannot read '%s'\n", input_path);
        return 1;
    }

    if (cf_fabric_init() != 0) {
        free(src);
        fprintf(stderr, "cfabric: failed to initialize codegen fabric\n");
        return 1;
    }
    g_cf.lib_mode = 1;
    g_cf.cli_flags |= CLI_HOSTED;
    g_cf.cli_flags &= ~(CLI_VERILOG | CLI_BARE_METAL | CLI_EMIT_ONLY | CLI_GPU_DUMP);
#if CF_FRONTEND_PYTHON
    if (lang == CF_LANG_PYTHON || lang == CF_LANG_MICROPYTHON) python_set_jit_mode(0);
#endif
    cf_frontend_compile(lang, src, input_path);
    free(src);

    char td_tmpl[] = "/tmp/cf_pyext_XXXXXX";
    char *td = mkdtemp(td_tmpl);
    if (!td) {
        fprintf(stderr, "cfabric: mkdtemp failed\n");
        return 1;
    }
    char obj_path[PATH_MAX], shim_path[PATH_MAX];
    snprintf(obj_path, sizeof(obj_path), "%s/mod.o", td);
    snprintf(shim_path, sizeof(shim_path), "%s/shim.c", td);

    if (write_standalone_object(obj_path) != 0) {
        fprintf(stderr, "cfabric: failed to emit object '%s'\n", obj_path);
        unlink(obj_path);
        rmdir(td);
        return 1;
    }

    /* Collect exportable cores. Explicit --py-export names override the
     * per-frontend visibility convention; otherwise public/non-static scalar
     * functions are exported. */
    PyExtFn fns[128];
    int nexp = 0;
    for (uint32_t c = 0; c < g_cf.core_count && nexp < (int)(sizeof(fns) / sizeof(fns[0])); c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->is_asm || core->is_variadic) continue;
        if (core->start_node >= core->end_node) continue;
        const char *sym = core->name;
        const char *py = sym;
        bool py_frontend = false;
        if (!strncmp(sym, "__cf_py_", 8)) { py = sym + 8; py_frontend = true; }
        if (!py_ext_csym(sym)) continue;
        bool listed = py_ext_export_listed(g_py_ext_export, sym) ||
                      (py != sym && py_ext_export_listed(g_py_ext_export, py));
        if (g_py_ext_export && g_py_ext_export[0]) {
            if (!listed) continue;
        } else if (py_frontend) {
            if (!py[0] || py[0] == '_' || !strcmp(py, "main")) continue;
        } else {
            if (lang == CF_LANG_TS || lang == CF_LANG_RUST) {
                if (!core->py_export) continue;
            } else if (core->is_static) continue;
            if (py[0] == '.' || py[0] == '_' || !strcmp(py, "main")) continue;
            if (!strncmp(py, "cf_", 3) || !strncmp(py, "__", 2)) continue;
        }
        if (!py[0] || !py_ext_csym(py)) continue;
        bool py_valid = (py[0] >= 'A' && py[0] <= 'Z') || (py[0] >= 'a' && py[0] <= 'z') || py[0] == '_';
        if (!py_valid) continue;
        if (core->num_params > 6) continue;
        PyExtFn f;
        memset(&f, 0, sizeof(f));
        f.core = core;
        f.sym = core->name;
        snprintf(f.pyname, sizeof(f.pyname), "%s", py);
        f.np = core->num_params;
        bool ok = true;
        for (uint32_t i = 0; i < core->num_params; i++) {
            CType t = g_cf.param_types[core->param_offset + i];
            if (core->slots[i].is_vec) { ok = false; break; }
            if (t.base == TY_VOID && !t.ptr_depth && !t.is_array)
                t = (CType){.base = core->slots[i].is_fp ? TY_F64 : TY_I64};
            if (core->slots[i].is_fp && t.base != TY_F32 && t.base != TY_F64)
                t.base = TY_F64;
            if (!py_ext_ctype(t) || !strcmp(py_ext_ctype(t), "void")) { ok = false; break; }
            f.ptype[i] = t;
        }
        if (!ok) continue;
        f.ret = core->ret_type;
        if (f.ret.ptr_depth || f.ret.is_array) continue;
        if (f.ret.base == TY_VOID) f.ret_void = true;
        else if (!py_ext_ctype(f.ret) || !strcmp(py_ext_ctype(f.ret), "void")) continue;
        bool dup = false;
        for (int i = 0; i < nexp; i++)
            if (!strcmp(fns[i].pyname, f.pyname)) { dup = true; break; }
        if (dup) continue;
        fns[nexp++] = f;
    }

    FILE *fp = fopen(shim_path, "w");
    if (!fp) {
        fprintf(stderr, "cfabric: failed to write shim '%s'\n", shim_path);
        unlink(obj_path);
        rmdir(td);
        return 1;
    }

    fprintf(fp,
        "#include <stdint.h>\n"
        "#include <stddef.h>\n"
        "typedef struct { intptr_t ob_refcnt; void *ob_type; } PyObj;\n"
        "typedef PyObj *(*PyCFunction)(PyObj *, PyObj *const *, intptr_t);\n"
        "typedef struct { const char *ml_name; void *ml_meth; int ml_flags; const char *ml_doc; } PyMethodDef;\n"
        "typedef struct {\n"
        "    intptr_t ob_refcnt; void *ob_type; void *m_init; intptr_t m_index; PyObj *m_copy;\n"
        "} PyModuleDef_Base;\n"
        "typedef struct {\n"
        "    PyModuleDef_Base m_base; const char *m_name; const char *m_doc; intptr_t m_size;\n"
        "    PyMethodDef *m_methods; void *m_slots; void *m_traverse; void *m_clear; void *m_free;\n"
        "} PyModuleDef;\n"
        "#define METH_FASTCALL 0x0080\n"
        "extern void *PyLong_Type;\n"
        "extern void *PyFloat_Type;\n"
        "extern void *PyExc_TypeError;\n"
        "extern void *PyExc_OverflowError;\n"
        "extern long long PyLong_AsLongLong(PyObj *);\n"
        "extern unsigned long long PyLong_AsUnsignedLongLong(PyObj *);\n"
        "extern PyObj *PyLong_FromLongLong(long long);\n"
        "extern PyObj *PyLong_FromUnsignedLongLong(unsigned long long);\n"
        "extern double PyFloat_AsDouble(PyObj *);\n"
        "extern PyObj *PyFloat_FromDouble(double);\n"
        "extern PyObj *PyErr_Occurred(void);\n"
        "extern void PyErr_SetString(void *, const char *);\n"
        "extern PyObj *PyModule_Create2(PyModuleDef *, int);\n"
        "extern PyObj _Py_NoneStruct;\n"
        "static int _cf_i64(PyObj *o, int64_t *out) {\n"
        "    if (o->ob_type != &PyLong_Type) { PyErr_SetString(PyExc_TypeError, \"expected int\"); return 0; }\n"
        "    long long v = PyLong_AsLongLong(o);\n"
        "    if (v == -1 && PyErr_Occurred()) return 0;\n"
        "    *out = (int64_t)v;\n"
        "    return 1;\n"
        "}\n"
        "static int _cf_u64(PyObj *o, uint64_t *out) {\n"
        "    if (o->ob_type != &PyLong_Type) { PyErr_SetString(PyExc_TypeError, \"expected int\"); return 0; }\n"
        "    unsigned long long v = PyLong_AsUnsignedLongLong(o);\n"
        "    if (v == (unsigned long long)-1 && PyErr_Occurred()) return 0;\n"
        "    *out = (uint64_t)v;\n"
        "    return 1;\n"
        "}\n"
        "static int _cf_f64(PyObj *o, double *out) {\n"
        "    if (o->ob_type == &PyFloat_Type) { *out = PyFloat_AsDouble(o); return 1; }\n"
        "    if (o->ob_type == &PyLong_Type) {\n"
        "        long long v = PyLong_AsLongLong(o);\n"
        "        if (v == -1 && PyErr_Occurred()) return 0;\n"
        "        *out = (double)v; return 1;\n"
        "    }\n"
        "    PyErr_SetString(PyExc_TypeError, \"expected float or int\");\n"
        "    return 0;\n"
        "}\n");

    for (int i = 0; i < nexp; i++) {
        const PyExtFn *f = &fns[i];
        const char *rt = f->ret_void ? "void" : py_ext_ctype(f->ret);
        fprintf(fp, "extern %s %s(", rt, f->sym);
        if (f->np == 0) fprintf(fp, "void");
        for (unsigned p = 0; p < f->np; p++)
            fprintf(fp, "%s%s", p ? ", " : "", py_ext_ctype(f->ptype[p]));
        fprintf(fp, ");\n");
        fprintf(fp, "static PyObj *_cfw_%d(PyObj *self, PyObj *const *args, intptr_t nargs) {\n"
                    "    (void)self;\n"
                    "    if (nargs != %u) { PyErr_SetString(PyExc_TypeError, \"wrong argument count\"); return NULL; }\n",
                i, (unsigned)f->np);
        for (unsigned p = 0; p < f->np; p++) {
            unsigned b = f->ptype[p].base;
            if (b == TY_F32 || b == TY_F64)
                fprintf(fp, "    double a%u = 0.0; if (!_cf_f64(args[%u], &a%u)) return NULL;\n", p, p, p);
            else if (ty_is_unsigned(f->ptype[p]))
                fprintf(fp, "    uint64_t a%u = 0; if (!_cf_u64(args[%u], &a%u)) return NULL;\n", p, p, p);
            else
                fprintf(fp, "    int64_t a%u = 0; if (!_cf_i64(args[%u], &a%u)) return NULL;\n", p, p, p);
        }
        char call[1024];
        int off = 0;
        for (unsigned p = 0; p < f->np; p++) {
            const char *ct = py_ext_ctype(f->ptype[p]);
            off += snprintf(call + off, sizeof(call) - (size_t)off, "%s(%s)a%u",
                            p ? ", " : "", ct, p);
        }
        if (f->np == 0) call[0] = '\0';
        if (f->ret_void) {
            fprintf(fp, "    %s(%s);\n", f->sym, call);
            fprintf(fp, "    _Py_NoneStruct.ob_refcnt++; return &_Py_NoneStruct;\n}\n");
        } else if (f->ret.base == TY_F32 || f->ret.base == TY_F64) {
            fprintf(fp, "    double r = (double)%s(%s);\n", f->sym, call);
            fprintf(fp, "    return PyFloat_FromDouble(r);\n}\n");
        } else if (ty_is_unsigned(f->ret)) {
            fprintf(fp, "    unsigned long long r = (unsigned long long)%s(%s);\n", f->sym, call);
            fprintf(fp, "    return PyLong_FromUnsignedLongLong(r);\n}\n");
        } else {
            fprintf(fp, "    long long r = (long long)%s(%s);\n", f->sym, call);
            fprintf(fp, "    return PyLong_FromLongLong(r);\n}\n");
        }
    }

    fprintf(fp, "static PyMethodDef _cf_methods[] = {\n");
    for (int i = 0; i < nexp; i++) {
        fprintf(fp, "    {\"%s\", (void *)_cfw_%d, METH_FASTCALL, \"CFabric AOT native function\"},\n",
                fns[i].pyname, i);
    }
    fprintf(fp,
        "    {NULL, NULL, 0, NULL}\n"
        "};\n"
        "static PyModuleDef _cf_module = {\n"
        "    { 1, NULL, NULL, 0, NULL }, \"%s\", \"CFabric AOT Python extension\", -1, _cf_methods,\n"
        "    NULL, NULL, NULL, NULL\n"
        "};\n"
        "PyObj *PyInit_%s(void) { return PyModule_Create2(&_cf_module, 1013); }\n",
        mod_name, mod_name);
    fclose(fp);

    if (nexp == 0) {
        fprintf(stderr, "cfabric: --py-build-ext: no exportable pure scalar functions found in '%s'\n", input_path);
        unlink(shim_path);
        unlink(obj_path);
        rmdir(td);
        return 1;
    }

    /* Even scalar Rust functions register a panic handler. Link the same
     * runtime object as a standalone Rust program after collecting exports. */
    char core_path[PATH_MAX] = "";
    if (lang == CF_LANG_RUST &&
        write_core_object(NULL, lang, td, core_path, sizeof(core_path)) != 0) {
        if (*core_path) unlink(core_path);
        unlink(shim_path);
        unlink(obj_path);
        rmdir(td);
        return 1;
    }
    char *args[] = {
        "cc", "-O2", "-shared",
#ifdef __APPLE__
        "-undefined", "dynamic_lookup",
#else
        "-fPIC",
#endif
        "-o", final_out, shim_path, obj_path, *core_path ? core_path : NULL, NULL
    };
    int rc = run_cc(args, "link Python extension");
    if (*core_path) unlink(core_path);
    unlink(shim_path);
    unlink(obj_path);
    rmdir(td);
    if (rc != 0) {
        fprintf(stderr, "cfabric: --py-build-ext link failed (rc=%d)\n", rc);
        return 1;
    }
    fprintf(stderr, "[cfabric py-ext] built %s (%d native function%s)\n",
            final_out, nexp, nexp == 1 ? "" : "s");
    return 0;
}
#endif /* extension builder */

static enum {
    OS_SEL_HOST, OS_SEL_LINUX, OS_SEL_MACOS,
    OS_SEL_FREEBSD, OS_SEL_NETBSD, OS_SEL_OPENBSD, OS_SEL_ANDROID, OS_SEL_IOS,
    OS_SEL_DRAGONFLY, OS_SEL_ZOS
} g_os_sel = OS_SEL_HOST;

/* Target triples.  Canonical triples and common vendor spellings accepted by
 * clang (<arch>-<vendor>-<os>[-<abi>]) resolve to CFabric's architecture and
 * operating-system selectors. */
static const char *target_arch_name(int arch) {
    switch (arch) {
    case ARCH_ARM64: return "aarch64";
    case ARCH_X64: return "x86_64";
    case ARCH_X86: return "i386";
    case ARCH_RV64: return "riscv64";
    case ARCH_RV32: return "riscv32";
    case ARCH_ARM32: return "armv7";
    case ARCH_PPC32: return "powerpc";
    case ARCH_MIPS32: return "mips";
    case ARCH_OR1K: return "or1k";
    case ARCH_LOONGARCH64: return "loongarch64";
    case ARCH_S390X: return "s390x";
    case ARCH_WASM: return "wasm32";
    case ARCH_SBPF: return "sbpf";
    case ARCH_BPF: return "bpfel";
    case ARCH_LLVM: return "llvm";
    case ARCH_XTENSA: return "xtensa";
    case ARCH_M68K: return "m68k";
    case ARCH_SH2: return "sh";
    default: return "unknown";
    }
}

static const char *target_os_name(int os) {
    switch (os) {
    case CF_OS_LINUX: return "linux";
    case CF_OS_DARWIN: return "macos";
    case CF_OS_WINDOWS: return "windows";
    case CF_OS_FREEBSD: return "freebsd";
    case CF_OS_NETBSD: return "netbsd";
    case CF_OS_OPENBSD: return "openbsd";
    case CF_OS_DRAGONFLY: return "dragonfly";
    case CF_OS_DOS: return "dos";
    case CF_OS_SOLANA: return "solana";
    case CF_OS_NONE: return "none";
    case CF_OS_ZOS: return "zos";
    default: return "unknown";
    }
}

static bool parse_arch_token(const char *s, int *arch, int *cpu) {
    *cpu = CF_CPU_DEFAULT;
    if (!strcmp(s, "aarch64") || !strcmp(s, "arm64") || !strcmp(s, "arm64e")) {
        *arch = ARCH_ARM64; return true;
    }
    if (!strcmp(s, "x86_64") || !strcmp(s, "x86-64") || !strcmp(s, "amd64") || !strcmp(s, "x64")) {
        *arch = ARCH_X64; return true;
    }
    if (!strcmp(s, "i386") || !strcmp(s, "i486") || !strcmp(s, "i586") || !strcmp(s, "i686") ||
        !strcmp(s, "x86") || !strcmp(s, "ia32")) {
        *arch = ARCH_X86;
        *cpu = (!strcmp(s, "i686")) ? CF_CPU_X86_I686 : CF_CPU_X86_I386;
        return true;
    }
    if (!strcmp(s, "loongarch64") || !strcmp(s, "la64")) {
        *arch = ARCH_LOONGARCH64; return true;
    }
    if (!strcmp(s, "riscv64") || !strcmp(s, "rv64") || !strcmp(s, "riscv")) {
        *arch = ARCH_RV64; return true;
    }
    if (!strcmp(s, "riscv32") || !strcmp(s, "rv32")) {
        *arch = ARCH_RV32; return true;
    }
    if (!strcmp(s, "arm") || !strcmp(s, "armv7") || !strcmp(s, "armv7a") ||
        !strcmp(s, "arm32") || !strcmp(s, "aarch32") || !strcmp(s, "armv6")) {
        *arch = ARCH_ARM32; return true;
    }
    if (!strcmp(s, "powerpc") || !strcmp(s, "powerpc32") || !strcmp(s, "ppc") || !strcmp(s, "ppc32")) {
        *arch = ARCH_PPC32; return true;
    }
    if (!strcmp(s, "mips") || !strcmp(s, "mips32") || !strcmp(s, "mipsel")) {
        *arch = ARCH_MIPS32; return true;
    }
    if (!strcmp(s, "or1k") || !strcmp(s, "openrisc")) {
        *arch = ARCH_OR1K; return true;
    }
    if (!strcmp(s, "sh") || !strcmp(s, "sh2") || !strcmp(s, "superh") ||
        !strcmp(s, "sh-2") || !strcmp(s, "sh4")) {
        *arch = ARCH_SH2; return true;
    }
    if (is_s390x_arch(s, strlen(s))) {
        *arch = ARCH_S390X; return true;
    }
    if (!strcmp(s, "wasm32") || !strcmp(s, "wasm")) {
        *arch = ARCH_WASM; return true;
    }
    return false;
}

/* Returns false when the token is not a target-OS spelling. */
static bool parse_os_token(const char *s, int *os, int *sel) {
    if (!strcmp(s, "linux") || !strcmp(s, "gnu") || !strcmp(s, "musl")) {
        *os = CF_OS_LINUX; *sel = OS_SEL_LINUX; return true;
    }
    if (!strcmp(s, "android")) {
        *os = CF_OS_LINUX; *sel = OS_SEL_ANDROID; return true;
    }
    if (!strcmp(s, "darwin") || !strcmp(s, "macos") || !strcmp(s, "macosx") ||
        !strcmp(s, "apple")) {
        *os = CF_OS_DARWIN; *sel = OS_SEL_MACOS; return true;
    }
    if (!strcmp(s, "ios") || !strcmp(s, "ios-simulator")) {
        *os = CF_OS_DARWIN; *sel = OS_SEL_IOS; return true;
    }
    if (!strcmp(s, "windows") || !strcmp(s, "win32") || !strcmp(s, "mingw") ||
        !strcmp(s, "msvc") || !strcmp(s, "cygwin")) {
        *os = CF_OS_WINDOWS; *sel = OS_SEL_HOST; return true;
    }
    if (!strcmp(s, "freebsd")) {
        *os = CF_OS_FREEBSD; *sel = OS_SEL_FREEBSD; return true;
    }
    if (!strcmp(s, "netbsd")) {
        *os = CF_OS_NETBSD; *sel = OS_SEL_NETBSD; return true;
    }
    if (!strcmp(s, "openbsd")) {
        *os = CF_OS_OPENBSD; *sel = OS_SEL_OPENBSD; return true;
    }
    if (!strcmp(s, "dragonfly") || !strcmp(s, "dragonflybsd")) {
        *os = CF_OS_DRAGONFLY; *sel = OS_SEL_DRAGONFLY; return true;
    }
    if (!strcmp(s, "dos") || !strcmp(s, "msdos")) {
        *os = CF_OS_DOS; *sel = OS_SEL_HOST; return true;
    }
    if (!strcmp(s, "zos") || !strcmp(s, "z/os") || !strcmp(s, "os390")) {
        *os = CF_OS_ZOS; *sel = OS_SEL_ZOS; return true;
    }
    return false;
}

static void select_arch(int arch, int cpu) {
    g_cf.target_arch = arch;
    if (arch == ARCH_MIPS32) { g_cf.mips_le = 0; g_cf.mips1 = 0; g_cf.mips_is_psx = 0; g_cf.mips_is_n64 = 0; }
    if (arch == ARCH_X86)
        g_cf.target_cpu = cpu == CF_CPU_DEFAULT ? CF_CPU_X86_I386 : cpu;
    if (arch == ARCH_OR1K || arch == ARCH_MIPS32 || arch == ARCH_PPC32 ||
        arch == ARCH_RV32 || arch == ARCH_ARM32 || arch == ARCH_S390X ||
        arch == ARCH_SH2 || arch == ARCH_LOONGARCH64)
        g_cf.cli_flags |= CLI_BARE_METAL;
}

static void apply_target_triple(const char *triple) {
    if (!strcmp(triple, "xtensa-esp32-none-elf") ||
        !strcmp(triple, "xtensa-esp32s2-none-elf") ||
        !strcmp(triple, "xtensa-esp32s3-none-elf")) {
        g_cf.target_arch = ARCH_XTENSA;
        g_cf.target_cpu = !strcmp(triple, "xtensa-esp32-none-elf") ? CF_CPU_ESP32 :
                          !strcmp(triple, "xtensa-esp32s2-none-elf") ? CF_CPU_ESP32S2 : CF_CPU_ESP32S3;
        g_cf.target_os = CF_OS_NONE;
        g_cf.cli_flags |= CLI_BARE_METAL;
        return;
    }
    /* RAM probes loaded directly by a debugger. The two IMC parts have
     * separate instruction and data aliases for the same SRAM. */
    static const struct {
        const char *chip;
        uint32_t iram, dram, stack;
        int cpu;
    } rv_boards[] = {
        {"esp32c2",  0x40380000, 0x3fca0000, 0x3fcce000, CF_CPU_RV32IMC},
        {"esp32c3",  0x40380000, 0x3fc80000, 0x3fcce000, CF_CPU_RV32IMC},
        {"esp32c5",  0x40800000, 0x40800000, 0x4085e000, CF_CPU_RV32IMAC},
        {"esp32c6",  0x40800000, 0x40800000, 0x4087e000, CF_CPU_RV32IMAC},
        {"esp32c61", 0x40800000, 0x40800000, 0x4084e000, CF_CPU_RV32IMAC},
        {"bl616",    0x62fc1000, 0x62fc1000, 0x63010000, CF_CPU_RV32IMAC},
    };
    g_cf.rv32_ram_base = g_cf.rv32_dram_base = g_cf.rv32_stack_top = 0;
    for (size_t i = 0; i < sizeof(rv_boards) / sizeof(rv_boards[0]); i++) {
        if (strcmp(triple, rv_boards[i].chip)) continue;
        g_cf.target_arch = ARCH_RV32;
        g_cf.target_cpu = rv_boards[i].cpu;
        g_cf.target_os = CF_OS_NONE;
        g_cf.rv32_ram_base = rv_boards[i].iram;
        g_cf.rv32_dram_base = rv_boards[i].dram;
        g_cf.rv32_stack_top = rv_boards[i].stack;
        g_cf.cli_flags |= CLI_BARE_METAL;
        return;
    }
    if (!strcmp(triple, "riscv32imc-unknown-none-elf") ||
        !strcmp(triple, "riscv32imac-unknown-none-elf")) {
        g_cf.target_arch = ARCH_RV32;
        g_cf.target_cpu = !strcmp(triple, "riscv32imc-unknown-none-elf")
                        ? CF_CPU_RV32IMC : CF_CPU_RV32IMAC;
        g_cf.target_os = CF_OS_NONE;
        g_cf.cli_flags |= CLI_BARE_METAL;
        return;
    }
    char copy[192];
    if (strlen(triple) >= sizeof(copy)) cf_die(0, "target triple is too long");
    strcpy(copy, triple);
    char *parts[8];
    int nparts = 0;
    char *p = copy;
    while (*p && nparts < 8) {
        parts[nparts++] = p;
        char *dash = strchr(p, '-');
        if (!dash) break;
        *dash = '\0';
        p = dash + 1;
    }
    int arch = ARCH_ARM64, cpu = CF_CPU_DEFAULT;
    if (!nparts || !parse_arch_token(parts[0], &arch, &cpu))
        cf_die(0, "unknown architecture in target triple '%s'", triple);
    int os = -1, sel = OS_SEL_HOST;
    for (int i = 1; i < nparts; i++) {
        int candidate_os = 0, candidate_sel = OS_SEL_HOST;
        if (parse_os_token(parts[i], &candidate_os, &candidate_sel)) {
            os = candidate_os;
            sel = candidate_sel;
            break;
        }
    }
    if (os < 0) cf_die(0, "unknown operating system in target triple '%s'", triple);
    if (os == CF_OS_WINDOWS && arch != ARCH_X64 && arch != ARCH_X86 && arch != ARCH_ARM64)
        cf_die(0, "Windows does not support architecture '%s'", target_arch_name(arch));
    if (os == CF_OS_DARWIN && arch != ARCH_ARM64 && arch != ARCH_X64)
        cf_die(0, "macOS does not support architecture '%s'", target_arch_name(arch));
    if (os == CF_OS_DOS && arch != ARCH_X86)
        cf_die(0, "MS-DOS 32-bit target requires IA-32 (use --target=i386-dos)");
    select_arch(arch, cpu);
    g_cf.target_os = os;
    g_os_sel = sel;
    /* The mipsel triple selects the little-endian MIPS flavour (the R3000A
     * subset); --target=mips32-bare stays big-endian. */
    if (arch == ARCH_MIPS32 && !strncmp(triple, "mipsel", 6)) {
        g_cf.mips_le = 1;
        g_cf.mips1 = 1;
    }
}

static bool same_file(const char *input, const char *output) {
#ifdef _WIN32
    /* Windows _stat64 leaves st_ino/st_dev zero for ordinary files, so
     * compare canonical paths case-insensitively instead. */
    char a[PATH_MAX], b[PATH_MAX];
    const char *ra = realpath(input, a);
    const char *rb = realpath(output, b);
    return ra && rb && _stricmp(ra, rb) == 0;
#else
    struct stat src, dst;
    return stat(input, &src) == 0 && stat(output, &dst) == 0 &&
           src.st_dev == dst.st_dev && src.st_ino == dst.st_ino;
#endif
}

#if CF_FRONTEND_CHAPEL
#include "frontend/chapel/profile.inc"
#include "frontend/chapel/tune.inc"
#endif

static void check_debug_output(const char *output) {
    if (!debug_path) return;
    const char *a = strrchr(output, '/'), *b = strrchr(debug_path, '/');
    if (!strcmp(a ? a + 1 : output, b ? b + 1 : debug_path)) {
        char x[PATH_MAX], y[PATH_MAX];
        snprintf(x, sizeof(x), "%.*s.", a ? (int)(a + 1 - output) : 0, output);
        snprintf(y, sizeof(y), "%.*s.", b ? (int)(b + 1 - debug_path) : 0, debug_path);
        if (same_file(x, y)) cf_die(0, "debug output must differ from the program output");
    }
    if (same_file(output, debug_path)) cf_die(0, "debug output must differ from the program output");
}

#ifdef CF_HOSTED_POSIX
static bool uses_macho_objects(void) {
#ifdef __APPLE__
    if (g_os_sel == OS_SEL_HOST) return true;
#endif
    return g_os_sel == OS_SEL_MACOS || g_os_sel == OS_SEL_IOS;
}

static bool self_contained_macho_exe(void) {
    return uses_macho_objects() && g_os_sel != OS_SEL_IOS &&
           g_cf.target_arch == ARCH_ARM64 && !cf_target_windows();
}

static bool self_contained_macho_x64_exe(void) {
    return uses_macho_objects() && g_os_sel != OS_SEL_IOS &&
           g_cf.target_arch == ARCH_X64 && !cf_target_windows();
}

static bool self_contained_elf_target(void) {
    if (uses_macho_objects() || cf_target_windows()) return false;
    if (cf_target_bsd()) return true;
    return g_cf.target_os == CF_OS_LINUX &&
           (g_os_sel == OS_SEL_HOST || g_os_sel == OS_SEL_LINUX);
}

static bool self_contained_elf_arm64_exe(void) {
    return self_contained_elf_target() && g_cf.target_arch == ARCH_ARM64;
}

static bool self_contained_elf_rv64_exe(void) {
    return self_contained_elf_target() && g_cf.target_arch == ARCH_RV64;
}

static bool self_contained_elf_x64_exe(void) {
    return self_contained_elf_target() && g_cf.target_arch == ARCH_X64;
}

static bool self_contained_elf_x86_exe(void) {
    return !uses_macho_objects() && g_cf.target_os == CF_OS_LINUX &&
           (g_os_sel == OS_SEL_HOST || g_os_sel == OS_SEL_LINUX) &&
           g_cf.target_arch == ARCH_X86 && !cf_target_windows();
}

static bool elf32_arch(void) {
    return g_cf.target_arch == ARCH_ARM32 || g_cf.target_arch == ARCH_RV32 ||
           g_cf.target_arch == ARCH_PPC32 || g_cf.target_arch == ARCH_MIPS32 ||
           g_cf.target_arch == ARCH_OR1K;
}

static bool self_contained_elf32_exe(void) {
    if (uses_macho_objects() || cf_target_windows()) return false;
    if (g_cf.target_os != CF_OS_LINUX) return false;
    if (!(g_os_sel == OS_SEL_HOST || g_os_sel == OS_SEL_LINUX)) return false;
    return elf32_arch();
}

static bool native_object_target(void) {
    return g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64 ||
           g_cf.target_arch == ARCH_LOONGARCH64 ||
           g_cf.target_arch == ARCH_X86 || elf32_arch() || g_cf.target_arch == ARCH_S390X ||
           (g_cf.target_arch == ARCH_RV64 && !uses_macho_objects());
}

static bool native_link_target(void) {
    if (cf_target_windows() || !native_object_target() || g_cf.target_arch != HOST_ARCH) return false;
#ifdef __APPLE__
    return g_os_sel == OS_SEL_HOST || g_os_sel == OS_SEL_MACOS;
#else
    return g_os_sel == OS_SEL_HOST || g_os_sel == OS_SEL_LINUX;
#endif
}

static char *native_gc_flag(void) {
    if (!(g_cf.cli_flags & CLI_GC_FUNCTIONS)) return NULL;
#ifdef __APPLE__
    if (uses_macho_objects()) return "-Wl,-dead_strip";
#else
    if (uses_macho_objects()) cf_die(0, "external Mach-O linking with --gc-functions requires a Darwin linker");
#endif
    return "-Wl,--gc-sections";
}

static unsigned native_root_count(void) {
    unsigned count = 0;
    while (cf_function_gc_root(count)) count++;
    return count;
}

static void native_root_flags(char **args, unsigned count) {
    for (unsigned i = 0; i < count; i++) {
        const char *name = cf_function_gc_root(i);
        const char *prefix = uses_macho_objects() ? "-Wl,-u,_" : "-Wl,-u,";
        size_t size = strlen(prefix) + strlen(name) + 1;
        args[i] = malloc(size);
        if (!args[i]) cf_die(0, "cannot allocate linker root");
        snprintf(args[i], size, "%s%s", prefix, name);
    }
}

static int wait_for_tool(pid_t pid, const char *action) {
    if (!cf_wait_child(pid)) {
        fprintf(stderr, "cfabric: could not %s\n", action);
        return 1;
    }
    return 0;
}

static int run_cc(char *const args[], const char *action) {
    cf_safe_check_exec(args[0]);
    pid_t pid;
    int err = posix_spawnp(&pid, args[0], NULL, NULL, args, environ);
    if (err) {
        fprintf(stderr, "cfabric: cannot run %s to %s: %s\n", args[0], action, strerror(err));
        return 1;
    }
    return wait_for_tool(pid, action);
}

#ifdef __APPLE__
typedef struct {
    pid_t pid;
    int filelist;
    FILE *diagnostics;
} NativeLink;

static bool uses_system_cc(void) {
    const char *entry = cf_safe_getenv("PATH");
    if (!entry) return false;
    do {
        const char *end = strchr(entry, ':');
        size_t len = end ? (size_t)(end - entry) : strlen(entry);
        char path[PATH_MAX];
        if (len <= sizeof(path) - sizeof("/cc")) {
            if (len) {
                memcpy(path, entry, len);
                memcpy(path + len, "/cc", sizeof("/cc"));
            } else {
                memcpy(path, "./cc", sizeof("./cc"));
            }
            if (access(path, X_OK) == 0) {
                struct stat st;
                if (stat(path, &st) == 0 && S_ISREG(st.st_mode))
                    return same_file(path, "/usr/bin/cc");
            }
        }
        if (!end) break;
        entry = end + 1;
    } while (true);
    return false;
}

#include "macos_link_plan.inc"

static NativeLink start_native_link(char **args, char **object, const char *source) {
    if (cf_safe_enabled()) return (NativeLink){0};
    if ((g_cf.cli_flags & CLI_DEBUG) || !uses_system_cc() || strpbrk(*object, "\r\n")) return (NativeLink){0};
    FILE *log = tmpfile();
    if (!log) return (NativeLink){0};
    int fd[2];
    if (pipe(fd) != 0) {
        fclose(log);
        return (NativeLink){0};
    }

    /* ld reads this file list at the original position of the object in
     * the link. cc can resolve its SDK and launch ld while we compile. */
    pid_t pid = 0;
    bool usable_pipe = fd[0] > STDERR_FILENO && fd[1] > STDERR_FILENO &&
                       fileno(log) > STDERR_FILENO && fcntl(fd[1], F_SETNOSIGPIPE, 1) == 0;
    char filelist[64];
    snprintf(filelist, sizeof(filelist), "-Wl,-filelist,/dev/fd/%d", fd[0]);
    bool plan = usable_pipe && plan_sdk_aliases(args, source);
    char *path = *object;
    *object = filelist;
    if (plan) {
        pid = fork();
        if (pid == 0) {
            close(fd[1]);
            if (dup2(fileno(log), STDERR_FILENO) < 0) _exit(1);
            close(fileno(log));
            run_planned_link(args, filelist + sizeof("-Wl,-filelist,") - 1);
        }
        if (pid < 0) pid = 0;
    }

    posix_spawn_file_actions_t actions;
    if (!pid && usable_pipe && posix_spawn_file_actions_init(&actions) == 0) {
        if (posix_spawn_file_actions_addclose(&actions, fd[1]) == 0 &&
            posix_spawn_file_actions_adddup2(&actions, fileno(log), STDERR_FILENO) == 0 &&
            posix_spawn_file_actions_addclose(&actions, fileno(log)) == 0) {
            if (posix_spawn(&pid, "/usr/bin/cc", &actions, NULL, args, environ) != 0)
                pid = 0;
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    *object = path;
    close(fd[0]);
    if (pid) return (NativeLink){pid, fd[1], log};
    close(fd[1]);
    fclose(log);
    return (NativeLink){0};
}

static bool wait_native_link(NativeLink link, const char *object, bool compiled) {
    bool sent = false;
    if (compiled) {
        char line[PATH_MAX + 32];
        int n = snprintf(line, sizeof(line), "%s\n", object);
        if (n > 0 && (size_t)n < sizeof(line)) {
            size_t pos = 0;
            while (pos < (size_t)n) {
                ssize_t wrote = write(link.filelist, line + pos, (size_t)n - pos);
                if (wrote < 0 && errno == EINTR) continue;
                if (wrote <= 0) break;
                pos += (size_t)wrote;
            }
            sent = pos == (size_t)n;
        }
    }
    close(link.filelist);
    bool ok = cf_wait_child(link.pid) && sent;
    if (ok) {
        rewind(link.diagnostics);
        char buf[1024];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), link.diagnostics)) != 0)
            fwrite(buf, 1, n, stderr);
    }
    fclose(link.diagnostics);
    return ok;
}
#endif

/* Stage beside the output so the final rename is atomic. */
static void stage_template(const char *output, char temp_dir[PATH_MAX]) {
    const char *slash = strrchr(output, '/');
    size_t dir_len = slash ? (size_t)(slash - output) + 1 : 0;
    if (!output[0] || (slash && !slash[1])) cf_die(0, "expected an output filename");
    if (dir_len >= PATH_MAX ||
        snprintf(temp_dir, PATH_MAX, "%s%.*s.cfabric-XXXXXX",
                 output[0] == '/' ? "" : "./", (int)dir_len, output) >= PATH_MAX) {
        cf_die(0, "output path is too long");
    }
}

static void stage_output(const char *output, char temp_dir[PATH_MAX]) {
    stage_template(output, temp_dir);
    if (!mkdtemp(temp_dir)) cf_die(0, "cannot stage '%s': %s", output, strerror(errno));
}

static int publish_output(int rc, const char *staged, const char *output) {
    if (rc == 0) cf_safe_check_output(output);
    if (rc == 0 && rename(staged, output) != 0) {
        fprintf(stderr, "cfabric: cannot write '%s': %s\n", output, strerror(errno));
        return 1;
    }
    return rc;
}

static int write_par_runtime_c(const char *path, int max_threads) {
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "cfabric: cannot write parallel runtime helper '%s': %s\n",
                path, strerror(errno));
        return 1;
    }
    fprintf(f,
        "#include <stdint.h>\n#include <stdio.h>\n#include <pthread.h>\n"
        "typedef void (*cf_par_fn)(int64_t, int64_t, void *);\n"
        "static int cf_hw_threads(void) { return %d; }\n"
        "static const int cf_par_trace = %d;\n", max_threads, g_cf.explain_parallel);
#define CF_PAR_SOURCE(...) #__VA_ARGS__
    fputs(
#include "parallel_dispatch.inc"
        "\n", f);
#undef CF_PAR_SOURCE
    int err = ferror(f);
    if (fclose(f) != 0 || err) {
        fprintf(stderr, "cfabric: cannot write parallel runtime helper '%s'\n", path);
        return 1;
    }
    return 0;
}

#if CF_FRONTEND_VALA
static int merge_vala_header_bridges(const char *path) {
    char directory[PATH_MAX];
    stage_output(path, directory);
    char source[PATH_MAX + sizeof("/headers.c")], bridge[PATH_MAX + sizeof("/headers.o")];
    char output[PATH_MAX + sizeof("/merged.o")];
    snprintf(source, sizeof(source), "%s/headers.c", directory);
    snprintf(bridge, sizeof(bridge), "%s/headers.o", directory);
    snprintf(output, sizeof(output), "%s/merged.o", directory);
    int result = 1;
    if (vala_compile_header_bridges(source, bridge)) {
        char *args[] = {"cc", "-nostdlib",
#ifndef __APPLE__
                        "-no-pie",
#endif
                        "-Wl,-r", (char *)path, bridge, "-o", output, NULL};
        result = publish_output(run_cc(args, "merge Vala C header bridges"), output, path);
    } else {
        fprintf(stderr, "cfabric: cannot compile Vala C header bridges\n");
    }
    unlink(source);
    unlink(bridge);
    unlink(output);
    rmdir(directory);
    return result;
}
#endif

#if CF_FRONTEND_V
static char *const *v_cflags_for_link(char *const *inputs, size_t count, size_t *flags) {
    for (size_t i = 0; i < count; i++)
        if (inputs[i][0] == '/' && v_is_link_source(inputs[i])) return v_source_cflags(flags);
    *flags = 0;
    return NULL;
}

typedef CF_VEC(char *) NativeLinkArgs;

static void v_link_manifest_path(const char *object, char path[PATH_MAX + 32]) {
    snprintf(path, PATH_MAX + 32, "%s.vlink", object);
}

static bool write_v_link_manifest(const char *object) {
    size_t links, flags;
    char *const *inputs = v_link_artifacts(&links);
    if (!links) return true;
    char *const *cflags = v_cflags_for_link(inputs, links, &flags);
    char path[PATH_MAX + 32];
    v_link_manifest_path(object, path);
    FILE *file = fopen(path, "wb");
    bool ok = file != NULL;
    for (size_t i = 0; ok && i < flags + links; i++) {
        const char *arg = i < flags ? cflags[i] : inputs[i - flags];
        size_t length = strlen(arg) + 1;
        ok = fwrite(arg, 1, length, file) == length;
    }
    if (file && fclose(file) != 0) ok = false;
    if (!ok) fprintf(stderr, "cfabric: cannot stage V linker arguments for '%s'\n", object);
    return ok;
}

static bool read_v_link_manifest(const char *object, NativeLinkArgs *args) {
    char path[PATH_MAX + 32];
    v_link_manifest_path(object, path);
    FILE *file = fopen(path, "rb");
    if (!file && errno == ENOENT) return true;
    bool ok = file != NULL;
    char *arg = NULL;
    size_t capacity = 0;
    for (ssize_t n; ok && (n = getdelim(&arg, &capacity, '\0', file)) >= 0;) {
        if (n < 2 || arg[n - 1]) {
            ok = false;
            break;
        }
        bool seen = false;
        if (arg[0] == '/') {
            for (size_t i = 0; i < args->count; i++)
                if (!strcmp(args->data[i], arg)) { seen = true; break; }
        }
        if (seen) continue;
        char **data = cf_vec_reserve(args->data, &args->capacity, args->count + 1, sizeof(*data));
        if (!data) { ok = false; break; }
        args->data = data;
        data[args->count++] = arg;
        arg = NULL;
        capacity = 0;
    }
    free(arg);
    if (file) {
        ok = ok && feof(file) && !ferror(file);
        if (fclose(file) != 0) ok = false;
    }
    if (!ok) fprintf(stderr, "cfabric: cannot read V linker arguments for '%s'\n", object);
    return ok;
}

static void remove_v_bridges(char **objects, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (!objects[i]) continue;
        unlink(objects[i]);
        free(objects[i]);
    }
}

static int compile_v_bridges(const char *directory, size_t count, char **objects) {
    int result = 0;
    size_t written = 0;
    for (; written < count; written++) {
        char source[PATH_MAX + 32], object[PATH_MAX + 32];
        snprintf(source, sizeof(source), "%s/headers_%zu.c", directory, written);
        snprintf(object, sizeof(object), "%s/headers_%zu.o", directory, written);
        FILE *out = fopen(source, "w");
        bool ok = out && v_write_header_bridges(out, written);
        if (out && fclose(out) != 0) ok = false;
        if (!ok) {
            fprintf(stderr, "cfabric: cannot write V C header bridge '%s'\n", source);
            unlink(source);
            result = 1;
            break;
        }
        objects[written] = strdup(object);
        if (!objects[written]) cf_die(0, "cannot allocate V C header object path");
    }
    /* The bridge units are independent: compile them concurrently. */
    enum { BRIDGE_JOBS = 8 };
    VCCJob jobs[BRIDGE_JOBS];
    size_t active = 0, next = 0;
    while ((!result && next < written) || active) {
        while (!result && next < written && active < BRIDGE_JOBS) {
            char source[PATH_MAX + 32];
            snprintf(source, sizeof(source), "%s/headers_%zu.c", directory, next);
            if (!v_spawn_native_c(source, objects[next], &jobs[active])) result = 1;
            else active++;
            next++;
        }
        if (active) {
            if (!v_finish_cc(&jobs[0])) result = 1;
            memmove(jobs, jobs + 1, (active - 1) * sizeof(*jobs));
            active--;
        }
    }
    for (size_t i = 0; i < written; i++) {
        char source[PATH_MAX + 32];
        snprintf(source, sizeof(source), "%s/headers_%zu.c", directory, i);
        unlink(source);
    }
    if (result) fprintf(stderr, "cfabric: could not compile a V C header bridge\n");
    return result;
}

/* Object output and link workers must deliver one relocatable object.
 * A direct executable link can consume the bridge objects as they are. */
static int merge_v_header_bridges(const char *path, size_t count) {
    char directory[PATH_MAX];
    stage_output(path, directory);
    char output[PATH_MAX + sizeof("/merged.o")];
    snprintf(output, sizeof(output), "%s/merged.o", directory);
    char **args = calloc(count + 10, sizeof(*args));
    if (!args) cf_die(0, "cannot allocate V C header linker arguments");
    size_t argc = 0;
    args[argc++] = v_c_compiler ? "ld" : "cc";
    if (!v_c_compiler) args[argc++] = "-nostdlib";
#ifdef __APPLE__
    if (g_cf.target_arch == ARCH_X64) {
        args[argc++] = "-arch";
        args[argc++] = "x86_64";
    }
#else
    if (!v_c_compiler) args[argc++] = "-no-pie";
#endif
    args[argc++] = v_c_compiler ? "-r" : "-Wl,-r";
    args[argc++] = (char *)path;
    size_t first_object = argc;
    int result = compile_v_bridges(directory, count, args + first_object);
    argc += count;
    if (!result) {
        args[argc++] = "-o";
        args[argc++] = output;
        result = publish_output(run_cc(args, "merge V C header bridges"), output, path);
    }
    remove_v_bridges(args + first_object, count);
    free(args);
    unlink(output);
    rmdir(directory);
    return result;
}
#endif

static int assemble_hosted_object(const char *path) {
    char source[PATH_MAX + 32];
    if (snprintf(source, sizeof(source), "%s.s", path) >= (int)sizeof(source))
        cf_die(0, "temporary assembly path is too long");
    FILE *out = fopen(source, "w");
    if (!out) cf_die(0, "cannot create temporary assembly: %s", strerror(errno));
    bool ok = cf_object_write_asm(out, uses_macho_objects());
    if (fclose(out) != 0) ok = false;
    int rc = 1;
    if (ok) {
        char target[96], *args[12] = {"cc"};
        int argc = 1;
        if (!native_link_target()) {
            const char *arch = g_cf.target_arch == ARCH_RV64 ? "riscv64" : "x86_64";
            const char *os = "unknown-linux-gnu";
            if (uses_macho_objects()) os = g_os_sel == OS_SEL_IOS ? "apple-ios13.0-simulator" : "apple-macos11";
            else if (g_os_sel == OS_SEL_FREEBSD) os = "unknown-freebsd";
            else if (g_os_sel == OS_SEL_NETBSD) os = "unknown-netbsd";
            else if (g_os_sel == OS_SEL_OPENBSD) os = "unknown-openbsd";
            else if (g_os_sel == OS_SEL_ANDROID) os = "linux-android";
            snprintf(target, sizeof(target), "--target=%s-%s", arch, os);
            args[0] = "clang";
            args[argc++] = target;
        } else if (uses_macho_objects() && g_cf.target_arch == ARCH_X64) {
            /* cfabric-x64 can run under Rosetta on an arm64 host where
             * native_link_target() is true, but the host `cc` defaults to
             * arm64.  Force the assembler to emit x86-64. */
            args[argc++] = "-arch";
            args[argc++] = "x86_64";
        }
        const char *assembler = cf_safe_getenv("CF_ASSEMBLER");
        if (assembler && *assembler) args[0] = (char *)assembler;
        if (g_cf.target_arch == ARCH_RV64) {
            args[argc++] = g_cf.cli_flags & CLI_ZBB ? "-march=rv64gc_zbb" : "-march=rv64gc";
            args[argc++] = "-mabi=lp64d";
        }
        args[argc++] = "-c";
        args[argc++] = source;
        args[argc++] = "-o";
        args[argc++] = (char *)path;
        args[argc] = NULL;
        rc = run_cc(args, "assemble native object");
    }
    unlink(source);
    return rc;
}

static int write_arm64_object(const char *path) {
    FILE *out = fopen(path, "wb");
    if (!out) {
        fprintf(stderr, "cfabric: cannot create temporary object: %s\n", strerror(errno));
        return 1;
    }
    bool ok;
    if (uses_macho_objects()) {
        ok = cf_arm64_write_macho_platform(out, g_os_sel == OS_SEL_IOS ? 2u : 1u) && !ferror(out);
    } else {
        uint8_t osabi = 0;
        if (g_os_sel == OS_SEL_FREEBSD) osabi = 9;
        else if (g_os_sel == OS_SEL_NETBSD) osabi = 2;
        else if (g_os_sel == OS_SEL_OPENBSD) osabi = 12;
        ok = cf_arm64_write_elf_osabi(out, osabi) && !ferror(out);
    }
    if (fclose(out) != 0) ok = false;
    if (!ok) fprintf(stderr, "cfabric: cannot write temporary object\n");
    return ok ? 0 : 1;
}

static int write_x86_object(const char *path) {
    FILE *out = fopen(path, "wb");
    if (!out) {
        fprintf(stderr, "cfabric: cannot create IA-32 object '%s': %s\n", path, strerror(errno));
        return 1;
    }
    bool ok = cf_elf32_x86_write(out);
    if (fclose(out) != 0) ok = false;
    if (!ok) fprintf(stderr, "cfabric: cannot write IA-32 object '%s'\n", path);
    return ok ? 0 : 1;
}

static int write_or1k_object(const char *path) {
    FILE *out = fopen(path, "wb");
    if (!out) {
        fprintf(stderr, "cfabric: cannot create OpenRISC object '%s': %s\n", path, strerror(errno));
        return 1;
    }
    bool ok = cf_elf32_or1k_write(out);
    if (fclose(out) != 0) ok = false;
    if (!ok) fprintf(stderr, "cfabric: cannot write OpenRISC object '%s'\n", path);
    return ok ? 0 : 1;
}

static int write_mips32_object(const char *path) {
    FILE *out = fopen(path, "wb");
    if (!out) {
        fprintf(stderr, "cfabric: cannot create MIPS32 object '%s': %s\n", path, strerror(errno));
        return 1;
    }
    bool ok = cf_elf32_mips_write(out);
    if (fclose(out) != 0) ok = false;
    if (!ok) fprintf(stderr, "cfabric: cannot write MIPS32 object '%s'\n", path);
    return ok ? 0 : 1;
}

static int write_ppc32_object(const char *path) {
    FILE *out = fopen(path, "wb");
    if (!out) {
        fprintf(stderr, "cfabric: cannot create PPC32 object '%s': %s\n", path, strerror(errno));
        return 1;
    }
    bool ok = cf_elf32_ppc_write(out);
    if (fclose(out) != 0) ok = false;
    if (!ok) fprintf(stderr, "cfabric: cannot write PPC32 object '%s'\n", path);
    return ok ? 0 : 1;
}

static int write_rv32_object(const char *path) {
    FILE *out = fopen(path, "wb");
    if (!out) {
        fprintf(stderr, "cfabric: cannot create RV32 object '%s': %s\n", path, strerror(errno));
        return 1;
    }
    bool ok = cf_elf32_rv_write(out);
    if (fclose(out) != 0) ok = false;
    if (!ok) fprintf(stderr, "cfabric: cannot write RV32 object '%s'\n", path);
    return ok ? 0 : 1;
}

static int write_arm32_object(const char *path) {
    FILE *out = fopen(path, "wb");
    if (!out) {
        fprintf(stderr, "cfabric: cannot create ARM32 object '%s': %s\n", path, strerror(errno));
        return 1;
    }
    bool ok = cf_elf32_arm_write(out);
    if (fclose(out) != 0) ok = false;
    if (!ok) fprintf(stderr, "cfabric: cannot write ARM32 object '%s'\n", path);
    return ok ? 0 : 1;
}

static int write_hosted_object(const char *path) {
    /* Standalone asm already wrote its ELF directly to this path. */
    if (g_cf.asm_object_done && g_cf.asm_out_path && !strcmp(path, g_cf.asm_out_path))
        return 0;
    /* Named sections are emitted by the x86-64 and IA-32 ELF writers;
     * refuse rather than silently flatten them on other targets. */
    if (!((g_cf.target_arch == ARCH_X64 && !uses_macho_objects()) ||
          g_cf.target_arch == ARCH_X86)) {
        for (uint32_t i = 0; i < g_cf.core_count; i++)
            if (g_cf.cores[i].section && g_cf.cores[i].is_defined)
                cf_die(0, "section attributes require x86-64 or IA-32 ELF object output (not implemented for this target yet): function '%s' in '%s'",
                       g_cf.cores[i].name, g_cf.str_pool + g_cf.cores[i].section - 1);
        for (uint32_t i = 0; i < g_cf.global_count; i++)
            if (g_cf.globals[i].section && !g_cf.globals[i].replacement)
                cf_die(0, "section attributes require x86-64 or IA-32 ELF object output (not implemented for this target yet): variable '%s' in '%s'",
                       g_cf.globals[i].name, g_cf.str_pool + g_cf.globals[i].section - 1);
    }
    int result = g_cf.target_arch == ARCH_ARM64 ? write_arm64_object(path)
               : g_cf.target_arch == ARCH_X64 && uses_macho_objects()
                 ? cf_x64_write_macho_object(path)
               : g_cf.target_arch == ARCH_X64 ? cf_x64_write_elf_object(path)
               : g_cf.target_arch == ARCH_X86 ? write_x86_object(path)
               : g_cf.target_arch == ARCH_ARM32 ? write_arm32_object(path)
               : g_cf.target_arch == ARCH_RV32 ? write_rv32_object(path)
               : g_cf.target_arch == ARCH_PPC32 ? write_ppc32_object(path)
               : g_cf.target_arch == ARCH_MIPS32 ? write_mips32_object(path)
               : g_cf.target_arch == ARCH_OR1K ? write_or1k_object(path)
               : g_cf.target_arch == ARCH_LOONGARCH64 ? cf_la_write_object(path)
               : g_cf.target_arch == ARCH_S390X ? cf_s390x_write_elf_object(path)
               : g_cf.target_arch == ARCH_RV64 && !uses_macho_objects()
                 ? cf_rv64_write_elf_object(path)
               : assemble_hosted_object(path);
#if CF_FRONTEND_VALA
    if (!result && vala_has_header_bridges()) return merge_vala_header_bridges(path);
#endif
    return result;
}

#if CF_FRONTEND_RUST
static void configure_rust_frontend(void) {
    rust_set_crate_graph_path(g_rust_crate_graph);
    rust_set_cfg(g_rust_cfg_specs, g_rust_cfg_count);
    rust_set_test_mode(g_rust_test_mode);
    rust_set_part(g_rust_part_index, g_rust_part_count);
    rust_set_batch_outputs(g_rust_batch_outs, g_rust_batch_out_count,
                           g_rust_crate_batch_names, g_rust_crate_batch_outs,
                           g_rust_crate_batch_count, g_rust_crate_batch_jobs,
                           write_hosted_object);
}
#endif

static int write_standalone_object(const char *path) {
    /* Standalone asm already wrote its ELF directly: deliver those bytes
     * to whatever (possibly staged) path the caller asked for. */
    if (g_cf.asm_object_done && g_cf.asm_out_path && strcmp(path, g_cf.asm_out_path)) {
        unsigned char *data = NULL;
        size_t len = 0;
        FILE *f = fopen(g_cf.asm_out_path, "rb");
        if (!f) return 1;
        if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 1; }
        long sz = ftell(f);
        if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return 1; }
        data = malloc((size_t)sz ? (size_t)sz : 1);
        len = data ? fread(data, 1, (size_t)sz, f) : 0;
        fclose(f);
        if (!data || len != (size_t)sz) { free(data); return 1; }
        int rc = cf_write_file(path, (const char *)data, len) ? 0 : 1;
        free(data);
        return rc;
    }
    if (g_cf.asm_object_done && g_cf.asm_out_path)
        return 0;
    int result = write_hosted_object(path);
#if CF_FRONTEND_V
    size_t bridges = v_header_bridge_units();
    if (!result && bridges) return merge_v_header_bridges(path, bridges);
#endif
    return result;
}

/* During a system link the assembler can split C functions and data into
 * individual ELF sections for --gc-sections. Keep debug ranges together. */
static int write_link_object(const char *path, CfLanguage lang) {
    if (lang == CF_LANG_C && g_cf.target_arch == ARCH_X64 && !uses_macho_objects() &&
        (g_cf.cli_flags & CLI_GC_FUNCTIONS) && !CF_DEBUG)
        return assemble_hosted_object(path);
    return write_hosted_object(path);
}

static void require_native_package(const char *name) {
    if (cf_pkg_config_has(g_cf.packages, name)) return;
    if (!g_cf.packages) g_cf.packages = cf_pkg_config_new();
    cf_pkg_config_add(g_cf.packages, name);
    cf_pkg_config_resolve(g_cf.packages);
}


#include "arch/debug_link.inc"

static int link_hosted(char *const base[], const char *dir) {
    if (g_cf.required_libraries & CF_RUNTIME_GOBJECT) require_native_package("gobject-2.0");
    if (g_cf.required_libraries & CF_RUNTIME_GLIB) require_native_package("glib-2.0");
    size_t count;
    char *const *libs = cf_pkg_config_libs(g_cf.packages, &count);
    size_t artifacts = 0, cflags = 0, bridges = 0;
#if CF_FRONTEND_V
    bridges = v_header_bridge_units();
    char *const *v_inputs = v_link_artifacts(&artifacts);
    char *const *v_flags = v_cflags_for_link(v_inputs, artifacts, &cflags);
#endif
    (void)dir;
    unsigned roots = native_root_count();
    if (!count && !roots && !artifacts && !bridges) return link_program(base, "link executable", dir);
    size_t argc = 0;
    while (base[argc]) argc++;
    char **args = calloc(argc + artifacts + cflags + count + roots + bridges + 2, sizeof(*args));
    if (!args) cf_die(0, "cannot allocate package linker arguments");
    size_t first_lib = 0;
    while (first_lib < argc && strcmp(base[first_lib], "-lm")) first_lib++;
    memcpy(args, base, first_lib * sizeof(*args));
#if CF_FRONTEND_V
    if (cflags) memcpy(args + first_lib, v_flags, cflags * sizeof(*args));
    char **bridge_inputs = args + first_lib + cflags;
    if (bridges && compile_v_bridges(dir, bridges, bridge_inputs)) {
        remove_v_bridges(bridge_inputs, bridges);
        free(args);
        return 1;
    }
    v_wait_link_source_compiles();
    size_t used = bridges;
    for (size_t i = 0; i < artifacts; i++) {
        /* V's math module also requests the driver's default math library. */
        if (first_lib < argc && !strcmp(v_inputs[i], "-lm")) continue;
        const char *object = v_link_source_object(v_inputs[i]);
        if (v_c_compiler && !object && v_is_link_source(v_inputs[i]))
            cf_die(0, "V: CFabric failed to compile link input '%s'", v_inputs[i]);
        args[first_lib + cflags + used++] = (char *)(object ? object : v_inputs[i]);
    }
    artifacts = used;
#endif
    memcpy(args + first_lib + cflags + artifacts, base + first_lib, (argc - first_lib) * sizeof(*args));
    argc += cflags + artifacts;
    native_root_flags(args + argc, roots);
    if (count) memcpy(args + argc + roots, libs, count * sizeof(*args));
    int rc = link_program(args, "link executable", dir);
#if CF_FRONTEND_V
    remove_v_bridges(bridge_inputs, bridges);
    v_cleanup_link_source_compiles();
#endif
    for (unsigned i = 0; i < roots; i++) free(args[argc + i]);
    free(args);
    return rc;
}

/* A host link started before frontend compilation, so the clang driver's SDK
 * resolution and ld overlap parse/opt/codegen instead of running after them.
 * Only the plain single-TU C -> executable case qualifies: package libraries,
 * the parallel runtime, GC roots and the TS runtime all add objects that are
 * not known until after compilation, so those keep the serial path. */
typedef struct {
    bool active;
    /* A CORE capability adds a second object to the link, which the early link
     * below cannot know about; its presence also disables that early start. */
    bool rt_core;
    const char *source;
    CfLanguage lang;
    char temp_dir[PATH_MAX];
    char object_path[PATH_MAX + sizeof("/program.o")];
    char binary[PATH_MAX + sizeof("/program")];
    char *args[8];
    char *gc_flag;
#ifdef __APPLE__
    NativeLink link;
#endif
} HostedPending;

/* The built-in image writers only link against system libraries. A package
 * with just compiler flags can still use them. */
static bool has_package_libs(void) {
    size_t count;
    cf_pkg_config_libs(g_cf.packages, &count);
    return count != 0;
}

/* Lisp has no companion object, even on the LOWERED VM path. Opt in to the
 * smaller ELF64 writer with --density, keeping normal host links PIE. */
static bool hosted_image_language(CfLanguage lang) {
    if (lang == CF_LANG_C || lang == CF_LANG_RUST || lang == CF_LANG_LUA || lang == CF_LANG_RUBY) return !has_package_libs();
    return lang == CF_LANG_LISP && (g_cf.cli_flags & CLI_DENSITY) &&
           !(g_cf.cli_flags & (CLI_PIC | CLI_GC_FUNCTIONS)) &&
           !g_cf.packages && !native_root_count() &&
           (self_contained_elf_x64_exe() || self_contained_elf_arm64_exe());
}

static void hosted_pending_begin(HostedPending *p, const char *input, const char *output,
                                 CfLanguage lang, bool object, bool rt_core) {
    memset(p, 0, sizeof(*p));
    p->rt_core = rt_core;
    p->lang = lang;
    /* Only the self-contained x86-64 executable writers apply image fixups.
     * Programs sent to the host linker need relocatable references instead.
     * Internal x64 CORE links capture image fixups for both the program
     * and its runtime. Object-mode placeholders cannot be patched there. */
    if ((g_cf.cli_flags & CLI_HOSTED_EXE) && !cf_target_windows() &&
        (g_cf.target_arch != ARCH_ARM64 || uses_macho_objects() ||
         (g_cf.cli_flags & CLI_GC_FUNCTIONS) || self_contained_elf_arm64_exe())) {
        bool internal_x64 = rt_core && !g_linker_force_system &&
                            !g_self_contained_shared && !has_package_libs() &&
                            !native_root_count() &&
                            !(g_cf.par_threads > 0 && !g_cf.par_unroll) &&
                            (self_contained_macho_x64_exe() ||
                             self_contained_elf_x64_exe());
        bool self_x64 = (hosted_image_language(lang) && !rt_core && !g_self_contained_shared &&
                         (self_contained_macho_x64_exe() || self_contained_elf_x64_exe()) &&
                         !(g_cf.par_threads > 0 && !g_cf.par_unroll)) ||
                        internal_x64;
        if (!self_x64) {
            g_cf.cli_flags &= ~CLI_HOSTED_EXE;
            g_cf.cli_flags |= CLI_HOSTED_OBJ;
        }
    }
#ifdef __APPLE__
    if (object || !output || lang != CF_LANG_C) return;
    if (rt_core) return;   /* the CORE unit is a second object, unknown here */
    /* --exe is demoted to CLI_HOSTED_OBJ above on Mach-O, so gate on the
     * resolved output kind (object==false) plus CLI_HOSTED instead. */
    if (!(g_cf.cli_flags & CLI_HOSTED) || (g_cf.cli_flags & CLI_EMIT_ONLY)) return;
    if (cf_target_windows()) return;
    if ((self_contained_macho_exe() || self_contained_macho_x64_exe() ||
         self_contained_elf_arm64_exe() || self_contained_elf_x64_exe() ||
         self_contained_elf_rv64_exe() || self_contained_elf32_exe()) &&
        !(g_cf.par_threads > 0 && !g_cf.par_unroll)) return;
    if (g_cf.par_threads > 0 && !g_cf.par_unroll) return;
    if (!(g_cf.cli_flags & CLI_INLINE_CODE) && same_file(input, output)) return;
    if (has_package_libs() || native_root_count() != 0) return;
    stage_output(output, p->temp_dir);
    snprintf(p->object_path, sizeof(p->object_path), "%s/program.o", p->temp_dir);
    snprintf(p->binary, sizeof(p->binary), "%s/program", p->temp_dir);
    p->gc_flag = native_gc_flag();
    p->args[0] = "cc"; p->args[1] = p->object_path; p->args[2] = "-o";
    p->args[3] = p->binary; p->args[4] = "-lm"; p->args[5] = p->gc_flag;
    p->args[6] = NULL;
    p->active = true;
    p->link = start_native_link(p->args, &p->args[1], input);
#else
    (void)input; (void)output; (void)lang; (void)object; (void)rt_core;
#endif
}

/* In-process hosted linking: capture the current frontend image as an opaque
 * object (arm64 Mach-O/ELF object aggregate or x86-64 image snapshot), merge
 * one or more captured objects, and write the final Mach-O/ELF image. */
enum {
    HOST_OBJ_NONE = 0,
    HOST_OBJ_ARM64_MACHO,
    HOST_OBJ_ARM64_ELF,
    HOST_OBJ_X64_MACHO,
    HOST_OBJ_X64_ELF
};

static int internal_host_object_kind(void) {
    if (self_contained_macho_exe()) return HOST_OBJ_ARM64_MACHO;
    if (self_contained_elf_arm64_exe()) return HOST_OBJ_ARM64_ELF;
    if (self_contained_macho_x64_exe()) return HOST_OBJ_X64_MACHO;
    if (self_contained_elf_x64_exe()) return HOST_OBJ_X64_ELF;
    return HOST_OBJ_NONE;
}

static void *internal_host_capture_object(int kind) {
    switch (kind) {
        case HOST_OBJ_ARM64_MACHO:
        case HOST_OBJ_ARM64_ELF:
            return cf_arm64_capture_object();
        case HOST_OBJ_X64_MACHO:
        case HOST_OBJ_X64_ELF:
            return cf_x64_capture_object();
        default:
            return NULL;
    }
}

static void internal_host_release_object(int kind, void *object) {
    if (!object) return;
    switch (kind) {
        case HOST_OBJ_ARM64_MACHO:
        case HOST_OBJ_ARM64_ELF:
            cf_arm64_release_object(object);
            break;
        case HOST_OBJ_X64_MACHO:
        case HOST_OBJ_X64_ELF:
            cf_x64_release_object(object);
            break;
        default:
            break;
    }
}

static int internal_host_link_objects(int kind, void *const *objects, int count,
                                      const char *path, const char *identifier,
                                      bool shared, CfDwarf *dbg) {
    switch (kind) {
        case HOST_OBJ_ARM64_MACHO:
        case HOST_OBJ_ARM64_ELF:
            return cf_arm64_link_objects(objects, count, path, identifier, shared,
                                         kind == HOST_OBJ_ARM64_ELF, dbg);
        case HOST_OBJ_X64_MACHO:
        case HOST_OBJ_X64_ELF:
            return cf_x64_link_objects(objects, count, path, identifier, shared,
                                       kind == HOST_OBJ_X64_ELF, dbg);
        default:
            fprintf(stderr, "cfabric: internal hosted linker does not support this target\n");
            return 1;
    }
}

static uint32_t core_runtime_groups_for_lang(CfLanguage lang) {
    if (lang == CF_LANG_TS) return 1u << CF_RT_GROUP_TS;
#if CF_FRONTEND_PYTHON
    if (lang == CF_LANG_PYTHON) {
        extern uint32_t g_cf_py_core_groups;
        return g_cf_py_core_groups;
    }
#endif
#if CF_LEGACY_MICRO
    if (lang == CF_LANG_WRENNATIVE) {
        extern uint32_t g_cf_wren_core_groups;
        return g_cf_wren_core_groups ? g_cf_wren_core_groups
            : ((1u << CF_RT_GROUP_GC) | (1u << CF_RT_GROUP_FIBER) |
               (1u << CF_RT_GROUP_MAP) | (1u << CF_RT_GROUP_STR) |
               (1u << CF_RT_GROUP_IC) | (1u << CF_RT_GROUP_WREN));
    }
#endif
    return 0;
}

/* Select the CORE source for a frontend-owned runtime group. TypeScript and
 * Wren-native link their runtime groups explicitly; C programs still scan
 * their source for cfrt_* capability mentions. */
static char *rust_core_runtime_text(const char *source) {
    static const char panic_src[] =
        "#define _POSIX_C_SOURCE 200809L\n"
        "#define _DEFAULT_SOURCE 1\n"
        "#include <setjmp.h>\n"
        "#include <stdio.h>\n"
        "#include <stdlib.h>\n"
        "#include <string.h>\n"
        "#include <unistd.h>\n"
        "#include <poll.h>\n"
        "#include <signal.h>\n"
        "#include <dirent.h>\n"
        "#include <sys/stat.h>\n"
        "#include <sys/wait.h>\n"
        "#include <time.h>\n"
        "#if defined(__APPLE__)\n"
        "#include <sys/sysctl.h>\n"
        "#endif\n"
        "#include <errno.h>\n"
        "static void *cf_panic_jbs[256];\n"
        "static int cf_panic_sp;\n"
        "void cf_panic_register(void *jb) { if (cf_panic_sp < 256) cf_panic_jbs[cf_panic_sp++] = jb; }\n"
        "void cf_panic_unregister(void *jb) { while (cf_panic_sp > 0 && cf_panic_jbs[cf_panic_sp - 1] != jb) cf_panic_sp--; if (cf_panic_sp > 0) cf_panic_sp--; }\n"
        "static void cf_rust_panic_finish(int line, const char *kind, const char *msg, size_t len) { if (msg && len) fprintf(stderr, \"%s at line %d: %.*s\\n\", kind, line, (int)len, msg); else if (line > 0) fprintf(stderr, \"%s at line %d\\n\", kind, line); fflush(stderr); if (cf_panic_sp > 0) { void *jb = cf_panic_jbs[--cf_panic_sp]; longjmp(*(jmp_buf *)jb, 1); } fflush(stdout); exit(1); }\n"
        "void cf_rust_panic(int line) { cf_rust_panic_finish(line, \"panicked\", 0, 0); }\n"
        "void cf_rust_panic_msg(int line, const char *msg, size_t len) { cf_rust_panic_finish(line, \"panicked\", msg, len); }\n"
        "void cf_rust_assert_msg(int line, const char *msg, size_t len) { cf_rust_panic_finish(line, \"assertion failed\", msg, len); }\n"
        "void cf_rust_barrier(void *p) { (void)p; }\n"
        "long long cf_rust_now_ns(void) { struct timespec ts; if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0; return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec; }\n"
        "extern char **environ;\n"
        "void cf_vec_push(void *field, size_t elem_size, const void *elem);\n"
        "char *cf_rust_env_strdup(const char *s) { if (!s) return 0; size_t n = strlen(s) + 1; char *p = (char *)malloc(n); if (p) memcpy(p, s, n); return p; }\n"
        "void cf_rust_env_collect(void *field) { if (!field || !environ) return; for (char **ep = environ; *ep; ep++) { const char *eq = strchr(*ep, '='); if (!eq) continue; size_t klen = (size_t)(eq - *ep); const char *vstr = eq + 1; char *key = (char *)malloc(klen + 1); if (!key) continue; memcpy(key, *ep, klen); key[klen] = 0; char *val = cf_rust_env_strdup(vstr); if (!val) { free(key); continue; } struct { const char *ptr; size_t len; } pair[2]; pair[0].ptr = key; pair[0].len = klen; pair[1].ptr = val; pair[1].len = strlen(vstr); cf_vec_push(field, 32, pair); } }\n"
        "int cf_rust_cpu_feature(const char *name) { "
        "if (!name) return 0; "
        "const char *alias = name; "
        "if (!strcmp(name, \"sse3\")) alias = \"pni\"; "
        "else if (!strcmp(name, \"sse4.1\")) alias = \"sse4_1\"; "
        "else if (!strcmp(name, \"sse4.2\")) alias = \"sse4_2\"; "
        "else if (!strcmp(name, \"sha\")) alias = \"sha_ni\"; "
        "FILE *f = fopen(\"/proc/cpuinfo\", \"r\"); "
        "if (!f) return 0; "
        "char *line = 0; size_t cap = 0; ssize_t n; int found = 0; "
        "size_t alen = strlen(alias); "
        "while ((n = getline(&line, &cap, f)) >= 0) { "
        "char *fl = strstr(line, \"flags\"); "
        "if (!fl) fl = strstr(line, \"Features\"); "
        "if (!fl) continue; "
        "char *q = strchr(fl, ':'); "
        "if (!q) continue; "
        "q++; "
        "while (*q) { "
        "while (*q == ' ' || *q == '\\t' || *q == '\\n' || *q == '\\r') q++; "
        "if (!*q) break; "
        "char *st = q; "
        "while (*q && *q != ' ' && *q != '\\t' && *q != '\\n' && *q != '\\r') q++; "
        "if ((size_t)(q - st) == alen && memcmp(st, alias, alen) == 0) { found = 1; break; } "
        "} "
        "if (found) break; "
        "} "
        "free(line); fclose(f); return found; "
        "}\n"
        "typedef struct { unsigned char *data; size_t len; size_t cap; size_t elem_size; } CfRustBufMirrorTxt;\n"
        "void cf_rust_vec_from_bytes(void *field, const char *data, size_t len) { if (!field || !data || !len) return; void **slot = (void **)field; if (!*slot) return; CfRustBufMirrorTxt *buf = (CfRustBufMirrorTxt *)*slot; size_t esz = buf->elem_size ? buf->elem_size : 1; if (buf->len + len > buf->cap) { size_t ncap = buf->cap ? buf->cap : 16; while (ncap < buf->len + len) ncap *= 2u; unsigned char *p = (unsigned char *)realloc(buf->data, ncap * esz); if (!p) return; buf->data = p; buf->cap = ncap; } memcpy(buf->data + buf->len * esz, data, len * esz); buf->len += len; }\n"
        "\n"
        "/* Guest argv access (std::env::args) and process spawning\n"
        " * (std::process::Command). JIT mode: cfabric's main registers the\n"
        " * guest argv[0]=input file + prog_args before entering guest code.\n"
        " * Standalone mode: fall back to the process's own argv. */\n"
        "static int cf_rust_guest_argc_v = 0;\n"
        "static char **cf_rust_guest_argv_v = NULL;\n"
        "\n"
        "void cf_rust_set_guest_args(int argc, char **argv) {\n"
        "    cf_rust_guest_argc_v = argc;\n"
        "    cf_rust_guest_argv_v = argv;\n"
        "}\n"
        "\n"
        "#if defined(__APPLE__)\n"
        "extern int _NSGetArgc(void);\n"
        "extern char ***_NSGetArgv(void);\n"
        "#elif defined(__linux__)\n"
        "static char *cf_rust_proc_cmdline[256];\n"
        "static int cf_rust_proc_cmdline_count = -1;\n"
        "static void cf_rust_load_proc_cmdline(void) {\n"
        "    if (cf_rust_proc_cmdline_count >= 0) return;\n"
        "    cf_rust_proc_cmdline_count = 0;\n"
        "    FILE *f = fopen(\"/proc/self/cmdline\", \"rb\");\n"
        "    if (!f) return;\n"
        "    static char buf[65536];\n"
        "    size_t n = fread(buf, 1, sizeof(buf) - 1, f);\n"
        "    fclose(f);\n"
        "    if (!n) return;\n"
        "    buf[n] = '\\0';\n"
        "    size_t start = 0;\n"
        "    for (size_t i = 0; i <= n && cf_rust_proc_cmdline_count < 256; i++) {\n"
        "        if (i == n || buf[i] == '\\0') {\n"
        "            if (i > start) {\n"
        "                size_t len = i - start + 1;\n"
        "                char *copy = (char *)malloc(len);\n"
        "                if (copy) {\n"
        "                    memcpy(copy, buf + start, len);\n"
        "                    cf_rust_proc_cmdline[cf_rust_proc_cmdline_count++] = copy;\n"
        "                }\n"
        "            }\n"
        "            start = i + 1;\n"
        "        }\n"
        "    }\n"
        "}\n"
        "#endif\n"
        "\n"
        "#if defined(__APPLE__)\n"
        "extern int sysctl(int *, unsigned int, void *, size_t *, void *, size_t);\n"
        "static char *cf_rust_sysctl_argv[256];\n"
        "static int cf_rust_sysctl_argc = -1;\n"
        "static void cf_rust_load_sysctl_args(void) {\n"
        "    if (cf_rust_sysctl_argc >= 0) return;\n"
        "    cf_rust_sysctl_argc = 0;\n"
        "    int mib[3] = { 1 /*CTL_KERN*/, 49 /*KERN_PROCARGS2*/, getpid() };\n"
        "    size_t len = 0;\n"
        "    if (sysctl(mib, 3, NULL, &len, NULL, 0) < 0 || !len) return;\n"
        "    char *buf = (char *)malloc(len);\n"
        "    if (!buf) return;\n"
        "    if (sysctl(mib, 3, buf, &len, NULL, 0) < 0) { free(buf); return; }\n"
        "    int argc = 0;\n"
        "    memcpy(&argc, buf, sizeof(int));\n"
        "    const char *p = buf + sizeof(int);\n"
        "    const char *end = buf + len;\n"
        "    /* Layout: [argc][argv0][padding][exec-path dup][argv1..][env..] */\n"
        "    while (p < end && cf_rust_sysctl_argc < argc &&\n"
        "           cf_rust_sysctl_argc < 256) {\n"
        "        while (p < end && *p == '\\0') p++;\n"
        "        if (p >= end || !*p) break;\n"
        "        size_t sl = strlen(p) + 1;\n"
        "        if (cf_rust_sysctl_argc == 1 && p + sl < end &&\n"
        "            strcmp(p, cf_rust_sysctl_argv[0]) == 0) {\n"
        "            /* duplicated exec-path copy: skip it */\n"
        "            p += sl;\n"
        "            continue;\n"
        "        }\n"
        "        char *copy = (char *)malloc(sl);\n"
        "        if (!copy) break;\n"
        "        memcpy(copy, p, sl);\n"
        "        cf_rust_sysctl_argv[cf_rust_sysctl_argc++] = copy;\n"
        "        p += sl;\n"
        "    }\n"
        "    free(buf);\n"
        "}\n"
        "#endif\n"
        "int cf_rust_guest_argc(void) {\n"
        "    if (cf_rust_guest_argv_v) return cf_rust_guest_argc_v;\n"
        "#if defined(__APPLE__)\n"
        "    cf_rust_load_sysctl_args(); return cf_rust_sysctl_argc;\n"
        "#elif defined(__linux__)\n"
        "    cf_rust_load_proc_cmdline();\n"
        "    return cf_rust_proc_cmdline_count;\n"
        "#else\n"
        "    return 0;\n"
        "#endif\n"
        "}\n"
        "\n"
        "const char *cf_rust_guest_arg(int i) {\n"
        "    if (i < 0 || i >= cf_rust_guest_argc()) return NULL;\n"
        "    if (cf_rust_guest_argv_v) return cf_rust_guest_argv_v[i];\n"
        "#if defined(__APPLE__)\n"
        "    cf_rust_load_sysctl_args(); return (i < cf_rust_sysctl_argc) ? cf_rust_sysctl_argv[i] : NULL;\n"
        "#elif defined(__linux__)\n"
        "    return cf_rust_proc_cmdline[i];\n"
        "#else\n"
        "    return NULL;\n"
        "#endif\n"
        "}\n"
        "\n"
        "typedef struct CfRustCommand {\n"
        "    char *prog;\n"
        "    char **argv;\n"
        "    size_t argc;\n"
        "    size_t cap;\n"
        "} CfRustCommand;\n"
        "\n"
        "static char *cf_rust_dup_range(const char *s, size_t len) {\n"
        "    char *p = (char *)malloc(len + 1);\n"
        "    if (!p) return NULL;\n"
        "    if (s && len) memcpy(p, s, len);\n"
        "    p[len] = '\\0';\n"
        "    return p;\n"
        "}\n"
        "\n"
        "void *cf_rust_command_new(const char *prog, size_t len) {\n"
        "    CfRustCommand *cmd = (CfRustCommand *)calloc(1, sizeof(CfRustCommand));\n"
        "    if (!cmd) return NULL;\n"
        "    cmd->prog = cf_rust_dup_range(prog, len);\n"
        "    cmd->cap = 4;\n"
        "    cmd->argv = (char **)calloc(cmd->cap + 1, sizeof(char *));\n"
        "    if (!cmd->argv || !cmd->prog) return NULL;\n"
        "    cmd->argv[0] = cmd->prog;\n"
        "    cmd->argc = 1;\n"
        "    return cmd;\n"
        "}\n"
        "\n"
        "void cf_rust_command_arg(void *cmdp, const char *arg, size_t len) {\n"
        "    CfRustCommand *cmd = (CfRustCommand *)cmdp;\n"
        "    if (!cmd) return;\n"
        "    if (cmd->argc + 1 >= cmd->cap) {\n"
        "        size_t ncap = cmd->cap ? cmd->cap * 2 : 4;\n"
        "        char **na = (char **)realloc(cmd->argv, (ncap + 1) * sizeof(char *));\n"
        "        if (!na) return;\n"
        "        cmd->argv = na;\n"
        "        cmd->cap = ncap;\n"
        "    }\n"
        "    cmd->argv[cmd->argc] = cf_rust_dup_range(arg, len);\n"
        "    cmd->argc++;\n"
        "    cmd->argv[cmd->argc] = NULL;\n"
        "}\n"
        "\n"
        "static int cf_rust_buf_append(char **buf, size_t *len, size_t *cap,\n"
        "                              const char *data, size_t n) {\n"
        "    if (*len + n > *cap) {\n"
        "        size_t ncap = *cap ? *cap : 256;\n"
        "        while (ncap < *len + n) ncap *= 2;\n"
        "        char *nb = (char *)realloc(*buf, ncap);\n"
        "        if (!nb) return -1;\n"
        "        *buf = nb;\n"
        "        *cap = ncap;\n"
        "    }\n"
        "    memcpy(*buf + *len, data, n);\n"
        "    *len += n;\n"
        "    return 0;\n"
        "}\n"
        "\n"
        "int execvp(const char *path, char *const argv[]);\n"
        "int cf_rust_command_run(void *cmdp, int *status, char **out, size_t *outlen,\n"
        "                        char **err, size_t *errlen, int capture) {\n"
        "    CfRustCommand *cmd = (CfRustCommand *)cmdp;\n"
        "    if (!cmd || !cmd->prog) return -1;\n"
        "    int outpipe[2] = { -1, -1 };\n"
        "    int errpipe[2] = { -1, -1 };\n"
        "    if (capture) {\n"
        "        if (pipe(outpipe) < 0 || pipe(errpipe) < 0) return -1;\n"
        "    }\n"
        "    pid_t pid = fork();\n"
        "    if (pid < 0) return -1;\n"
        "    if (pid == 0) {\n"
        "        if (capture) {\n"
        "            dup2(outpipe[1], 1);\n"
        "            dup2(errpipe[1], 2);\n"
        "            close(outpipe[0]); close(outpipe[1]);\n"
        "            close(errpipe[0]); close(errpipe[1]);\n"
        "        }\n"
        "        execvp(cmd->prog, cmd->argv);\n"
        "        _exit(127);\n"
        "    }\n"
        "    char *obuf = NULL, *ebuf = NULL;\n"
        "    size_t olen = 0, ocap = 0, elen = 0, ecap = 0;\n"
        "    if (capture) {\n"
        "        close(outpipe[1]);\n"
        "        close(errpipe[1]);\n"
        "        int fds[2] = { outpipe[0], errpipe[0] };\n"
        "        int open_count = 2;\n"
        "        while (open_count > 0) {\n"
        "            struct pollfd pf[2];\n"
        "            pf[0].fd = fds[0]; pf[0].events = POLLIN; pf[0].revents = 0;\n"
        "            pf[1].fd = fds[1]; pf[1].events = POLLIN; pf[1].revents = 0;\n"
        "            int r = poll(pf, 2, -1);\n"
        "            if (r < 0) {\n"
        "                if (errno == EINTR) continue;\n"
        "                break;\n"
        "            }\n"
        "            for (int k = 0; k < 2; k++) {\n"
        "                if (pf[k].fd < 0 || !pf[k].revents) continue;\n"
        "                char chunk[8192];\n"
        "                ssize_t n = read(pf[k].fd, chunk, sizeof(chunk));\n"
        "                if (n > 0) {\n"
        "                    if (k == 0)\n"
        "                        cf_rust_buf_append(&obuf, &olen, &ocap, chunk, (size_t)n);\n"
        "                    else\n"
        "                        cf_rust_buf_append(&ebuf, &elen, &ecap, chunk, (size_t)n);\n"
        "                } else {\n"
        "                    close(pf[k].fd);\n"
        "                    fds[k] = -1;\n"
        "                    open_count--;\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    int wst = 0;\n"
        "    while (waitpid(pid, &wst, 0) < 0 && errno == EINTR) { }\n"
        "    if (status) {\n"
        "        if (WIFEXITED(wst)) *status = WEXITSTATUS(wst);\n"
        "        else if (WIFSIGNALED(wst)) *status = 128 + WTERMSIG(wst);\n"
        "        else *status = 1;\n"
        "    }\n"
        "    if (out) { *out = obuf; *outlen = olen; }\n"
        "    if (err) { *err = ebuf; *errlen = elen; }\n"
        "    return 0;\n"
        "}\n"
        "\n"
        "typedef struct CfRustChild {\n"
        "    pid_t pid;\n"
        "    int stdout_fd;\n"
        "    int stderr_fd;\n"
        "    int waited;\n"
        "    int status;\n"
        "} CfRustChild;\n"
        "\n"
        "void *cf_rust_command_spawn(void *cmdp, int *out_fd, int *err_fd) {\n"
        "    CfRustCommand *cmd = (CfRustCommand *)cmdp;\n"
        "    if (!cmd || !cmd->prog) return NULL;\n"
        "    int outp[2] = { -1, -1 }, errp[2] = { -1, -1 };\n"
        "    if (pipe(outp) < 0) return NULL;\n"
        "    if (pipe(errp) < 0) { close(outp[0]); close(outp[1]); return NULL; }\n"
        "    pid_t pid = fork();\n"
        "    if (pid < 0) {\n"
        "        close(outp[0]); close(outp[1]);\n"
        "        close(errp[0]); close(errp[1]);\n"
        "        return NULL;\n"
        "    }\n"
        "    if (pid == 0) {\n"
        "        dup2(outp[1], 1);\n"
        "        dup2(errp[1], 2);\n"
        "        close(outp[0]); close(outp[1]);\n"
        "        close(errp[0]); close(errp[1]);\n"
        "        execvp(cmd->prog, cmd->argv);\n"
        "        _exit(127);\n"
        "    }\n"
        "    close(outp[1]);\n"
        "    close(errp[1]);\n"
        "    CfRustChild *ch = (CfRustChild *)calloc(1, sizeof(CfRustChild));\n"
        "    if (!ch) {\n"
        "        close(outp[0]); close(errp[0]);\n"
        "        return NULL;\n"
        "    }\n"
        "    ch->pid = pid;\n"
        "    ch->stdout_fd = outp[0];\n"
        "    ch->stderr_fd = errp[0];\n"
        "    if (out_fd) *out_fd = outp[0];\n"
        "    if (err_fd) *err_fd = errp[0];\n"
        "    return ch;\n"
        "}\n"
        "\n"
        "int cf_rust_child_wait(void *p) {\n"
        "    CfRustChild *ch = (CfRustChild *)p;\n"
        "    if (!ch) return 1;\n"
        "    if (!ch->waited) {\n"
        "        int st = 0;\n"
        "        while (waitpid(ch->pid, &st, 0) < 0 && errno == EINTR) { }\n"
        "        if (WIFEXITED(st)) ch->status = WEXITSTATUS(st);\n"
        "        else if (WIFSIGNALED(st)) ch->status = 128 + WTERMSIG(st);\n"
        "        else ch->status = 1;\n"
        "        ch->waited = 1;\n"
        "    }\n"
        "    return ch->status;\n"
        "}\n"
        "\n"
        "int cf_rust_child_kill(void *p) {\n"
        "    CfRustChild *ch = (CfRustChild *)p;\n"
        "    if (!ch) return -1;\n"
        "    return kill(ch->pid, SIGKILL);\n"
        "}\n"
        "\n"
        "int cf_rust_fd_isatty(int fd) {\n"
        "    return fd >= 0 && isatty(fd) ? 1 : 0;\n"
        "}\n"
        "long cf_rust_fd_read(int fd, char *buf, size_t len) {\n"
        "    if (fd < 0 || (!buf && len)) return -1;\n"
        "    ssize_t n;\n"
        "    do { n = read(fd, buf, len); } while (n < 0 && errno == EINTR);\n"
        "    return (long)n;\n"
        "}\n"
        "\n"
        "int cf_rust_fd_read_all(int fd, char **out, size_t *outlen) {\n"
        "    if (out) *out = 0;\n"
        "    if (outlen) *outlen = 0;\n"
        "    if (fd < 0) return -1;\n"
        "    char *buf = 0;\n"
        "    size_t len = 0, cap = 0;\n"
        "    for (;;) {\n"
        "        char chunk[4096];\n"
        "        ssize_t n;\n"
        "        do { n = read(fd, chunk, sizeof(chunk)); } while (n < 0 && errno == EINTR);\n"
        "        if (n < 0) { free(buf); return -1; }\n"
        "        if (n == 0) break;\n"
        "        if (cf_rust_buf_append(&buf, &len, &cap, chunk, (size_t)n) < 0) {\n"
        "            free(buf);\n"
        "            return -1;\n"
        "        }\n"
        "    }\n"
        "    if (out) *out = buf;\n"
        "    if (outlen) *outlen = len;\n"
        "    return 0;\n"
        "}\n"
        "\n"
        "int cf_rust_char_encode(uint32_t cp, unsigned char *out) {\n"
        "    if (!out) return 0;\n"
        "    if (cp <= 0x7f) { out[0] = (unsigned char)cp; return 1; }\n"
        "    if (cp <= 0x7ff) { out[0] = (unsigned char)(0xc0 | (cp >> 6)); out[1] = (unsigned char)(0x80 | (cp & 0x3f)); return 2; }\n"
        "    if (cp <= 0xffff) { out[0] = (unsigned char)(0xe0 | (cp >> 12)); out[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f)); out[2] = (unsigned char)(0x80 | (cp & 0x3f)); return 3; }\n"
        "    out[0] = (unsigned char)(0xf0 | (cp >> 18)); out[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3f)); out[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f)); out[3] = (unsigned char)(0x80 | (cp & 0x3f)); return 4;\n"
        "}\n"
        "long cf_rust_fd_write(int fd, const char *ptr, size_t len) {\n"
        "    if (fd == 1) fflush(stdout);\n"
        "    size_t done = 0;\n"
        "    while (done < len) {\n"
        "        ssize_t n = write(fd, ptr + done, len - done);\n"
        "        if (n < 0) {\n"
        "            if (errno == EINTR) continue;\n"
        "            return -1;\n"
        "        }\n"
        "        done += (size_t)n;\n"
        "    }\n"
        "    return (long)done;\n"
        "}\n"
        "int cf_rust_fs_read_file(const char *path, size_t pathlen, char **out, size_t *outlen) {\n"
        "    if (out) *out = 0; if (outlen) *outlen = 0;\n"
        "    if (!path) return -1;\n"
        "    char *p = (char *)malloc(pathlen + 1); if (!p) return -1;\n"
        "    memcpy(p, path, pathlen); p[pathlen] = 0;\n"
        "    FILE *f = fopen(p, \"rb\"); free(p); if (!f) return -1;\n"
        "    size_t cap = 256, len = 0; char *buf = (char *)malloc(cap + 1);\n"
        "    if (!buf) { fclose(f); return -1; }\n"
        "    for (;;) { if (len + 4097 > cap) { size_t ncap = cap * 2; while (ncap < len + 4097) ncap *= 2; char *nb = (char *)realloc(buf, ncap + 1); if (!nb) { free(buf); fclose(f); return -1; } buf = nb; cap = ncap; } size_t n = fread(buf + len, 1, 4096, f); len += n; if (n < 4096) break; }\n"
        "    if (ferror(f)) { free(buf); fclose(f); return -1; } fclose(f);\n"
        "    buf[len] = 0; if (out) *out = buf; if (outlen) *outlen = len; return 0;\n"
        "}\n"
        "void *cf_rust_file_open(const char *path, size_t pathlen, int create) {\n"
        "    if (!path) return NULL; char *p = (char *)malloc(pathlen + 1); if (!p) return NULL; memcpy(p, path, pathlen); p[pathlen] = 0; FILE *f = fopen(p, create ? \"wb\" : \"rb\"); free(p); return (void *)f;\n"
        "}\n"
        "long cf_rust_file_read(void *f, char *buf, size_t len) { if (!f || !buf) return -1; return (long)fread(buf, 1, len, (FILE *)f); }\n"
        "long cf_rust_file_write(void *f, const char *buf, size_t len) { if (!f || (!buf && len)) return -1; return (long)fwrite(buf, 1, len, (FILE *)f); }\n"
        "void cf_rust_file_close(void *f) { if (f) fclose((FILE *)f); }\n"
        "int cf_rust_file_read_all(void *f, char **out, size_t *outlen) {\n"
        "    if (out) *out = 0; if (outlen) *outlen = 0; if (!f) return -1; FILE *fp = (FILE *)f;\n"
        "    size_t cap = 4096, len = 0; char *buf = (char *)malloc(cap + 1); if (!buf) return -1;\n"
        "    for (;;) { if (len + 4097 > cap) { size_t ncap = cap * 2; while (ncap < len + 4097) ncap *= 2; char *nb = (char *)realloc(buf, ncap + 1); if (!nb) { free(buf); return -1; } buf = nb; cap = ncap; }\n"
        "        size_t n = fread(buf + len, 1, 4096, fp); len += n; if (n < 4096) break; }\n"
        "    if (ferror(fp)) { free(buf); return -1; } buf[len] = 0; if (out) *out = buf; if (outlen) *outlen = len; return 0;\n"
        "}\n"
        "typedef struct CfRustMetadata {\n"
        "    uint64_t dev, ino, mode, nlink, uid, gid, size;\n"
        "    int kind;\n"
        "} CfRustMetadata;\n"
        "\n"
        "static int cf_rust_mode_kind(mode_t mode) {\n"
        "    if (S_ISREG(mode)) return 1;\n"
        "    if (S_ISDIR(mode)) return 2;\n"
        "    if (S_ISLNK(mode)) return 3;\n"
        "    if (S_ISFIFO(mode)) return 5;\n"
        "    if (S_ISSOCK(mode)) return 6;\n"
        "    if (S_ISBLK(mode)) return 7;\n"
        "    if (S_ISCHR(mode)) return 8;\n"
        "    return 4;\n"
        "}\n"
        "\n"
        "static CfRustMetadata *cf_rust_metadata_from_stat(const struct stat *st) {\n"
        "    CfRustMetadata *md = (CfRustMetadata *)calloc(1, sizeof(CfRustMetadata));\n"
        "    if (!md) return NULL;\n"
        "    md->dev = (uint64_t)st->st_dev;\n"
        "    md->ino = (uint64_t)st->st_ino;\n"
        "    md->mode = (uint64_t)st->st_mode;\n"
        "    md->nlink = (uint64_t)st->st_nlink;\n"
        "    md->uid = (uint64_t)st->st_uid;\n"
        "    md->gid = (uint64_t)st->st_gid;\n"
        "    md->size = (uint64_t)st->st_size;\n"
        "    md->kind = cf_rust_mode_kind(st->st_mode);\n"
        "    return md;\n"
        "}\n"
        "\n"
        "void *cf_rust_metadata_new(const char *path, size_t len, int follow) {\n"
        "    if (!path) return NULL;\n"
        "    char *p = cf_rust_dup_range(path, len);\n"
        "    if (!p) return NULL;\n"
        "    struct stat st;\n"
        "    int rc = follow ? stat(p, &st) : lstat(p, &st);\n"
        "    free(p);\n"
        "    if (rc != 0) return NULL;\n"
        "    return cf_rust_metadata_from_stat(&st);\n"
        "}\n"
        "\n"
        "void *cf_rust_file_metadata(void *f) {\n"
        "    if (!f) return NULL;\n"
        "    struct stat st;\n"
        "    if (fstat(fileno((FILE *)f), &st) != 0) return NULL;\n"
        "    return cf_rust_metadata_from_stat(&st);\n"
        "}\n"
        "\n"
        "uint64_t cf_rust_metadata_field(void *m, int field) {\n"
        "    CfRustMetadata *md = (CfRustMetadata *)m;\n"
        "    if (!md) return 0;\n"
        "    switch (field) {\n"
        "    case 0: return md->dev;\n"
        "    case 1: return md->ino;\n"
        "    case 2: return md->size;\n"
        "    case 3: return md->mode;\n"
        "    case 4: return md->nlink;\n"
        "    case 5: return md->uid;\n"
        "    case 6: return md->gid;\n"
        "    case 7: return md->size;\n"
        "    default: return 0;\n"
        "    }\n"
        "}\n"
        "\n"
        "int cf_rust_metadata_kind(void *m) {\n"
        "    CfRustMetadata *md = (CfRustMetadata *)m;\n"
        "    return md ? md->kind : 4;\n"
        "}\n"
        "\n"
        "typedef struct CfRustDirEntry {\n"
        "    char *path;\n"
        "    size_t path_len;\n"
        "    size_t name_off;\n"
        "    size_t name_len;\n"
        "    uint64_t ino;\n"
        "    int kind;\n"
        "} CfRustDirEntry;\n"
        "\n"
        "typedef struct CfRustReadDir {\n"
        "    CfRustDirEntry *ents;\n"
        "    size_t count;\n"
        "    size_t cap;\n"
        "    size_t next_pos;\n"
        "} CfRustReadDir;\n"
        "\n"
        "void *cf_rust_fs_read_dir(const char *path, size_t len) {\n"
        "    if (!path) return NULL;\n"
        "    char *p = cf_rust_dup_range(path, len);\n"
        "    if (!p) return NULL;\n"
        "    DIR *dir = opendir(p);\n"
        "    if (!dir) { free(p); return NULL; }\n"
        "    CfRustReadDir *rd = (CfRustReadDir *)calloc(1, sizeof(CfRustReadDir));\n"
        "    if (!rd) { closedir(dir); free(p); return NULL; }\n"
        "    size_t base_len = len;\n"
        "    for (;;) {\n"
        "        struct dirent *de = readdir(dir);\n"
        "        if (!de) break;\n"
        "        const char *nm = de->d_name;\n"
        "        size_t nlen = strlen(nm);\n"
        "        if ((nlen == 1 && nm[0] == '.') ||\n"
        "            (nlen == 2 && nm[0] == '.' && nm[1] == '.'))\n"
        "            continue;\n"
        "        size_t sep = (base_len > 0 && p[base_len - 1] != '/') ? 1 : 0;\n"
        "        size_t plen = base_len + sep + nlen;\n"
        "        char *fp = (char *)malloc(plen + 1);\n"
        "        if (!fp) continue;\n"
        "        if (base_len) memcpy(fp, p, base_len);\n"
        "        if (sep) fp[base_len] = '/';\n"
        "        memcpy(fp + base_len + sep, nm, nlen);\n"
        "        fp[plen] = '\\0';\n"
        "        if (rd->count == rd->cap) {\n"
        "            size_t ncap = rd->cap ? rd->cap * 2 : 16;\n"
        "            CfRustDirEntry *ne = (CfRustDirEntry *)realloc(rd->ents,\n"
        "                                                           ncap * sizeof(*ne));\n"
        "            if (!ne) { free(fp); continue; }\n"
        "            rd->ents = ne;\n"
        "            rd->cap = ncap;\n"
        "        }\n"
        "        CfRustDirEntry *e = &rd->ents[rd->count++];\n"
        "        memset(e, 0, sizeof(*e));\n"
        "        e->path = fp;\n"
        "        e->path_len = plen;\n"
        "        e->name_off = base_len + sep;\n"
        "        e->name_len = nlen;\n"
        "        struct stat st;\n"
        "        if (lstat(fp, &st) == 0) {\n"
        "            e->ino = (uint64_t)st.st_ino;\n"
        "            e->kind = cf_rust_mode_kind(st.st_mode);\n"
        "        } else {\n"
        "            e->ino = (uint64_t)de->d_ino;\n"
        "            e->kind = 4;\n"
        "        }\n"
        "    }\n"
        "    closedir(dir);\n"
        "    free(p);\n"
        "    return rd;\n"
        "}\n"
        "\n"
        "void *cf_rust_readdir_next(void *h) {\n"
        "    CfRustReadDir *rd = (CfRustReadDir *)h;\n"
        "    if (!rd || rd->next_pos >= rd->count) return NULL;\n"
        "    return &rd->ents[rd->next_pos++];\n"
        "}\n"
        "\n"
        "void *cf_rust_readdir_nth(void *h, size_t idx) {\n"
        "    CfRustReadDir *rd = (CfRustReadDir *)h;\n"
        "    if (!rd || idx >= rd->count) return NULL;\n"
        "    return &rd->ents[idx];\n"
        "}\n"
        "\n"
        "size_t cf_rust_readdir_len(void *h) {\n"
        "    CfRustReadDir *rd = (CfRustReadDir *)h;\n"
        "    return rd ? rd->count : 0;\n"
        "}\n"
        "\n"
        "int cf_rust_direntry_kind(void *e) {\n"
        "    CfRustDirEntry *de = (CfRustDirEntry *)e;\n"
        "    return de ? de->kind : 4;\n"
        "}\n"
        "\n"
        "uint64_t cf_rust_direntry_ino(void *e) {\n"
        "    CfRustDirEntry *de = (CfRustDirEntry *)e;\n"
        "    return de ? de->ino : 0;\n"
        "}\n"
        "\n"
        "char *cf_rust_direntry_path(void *e, size_t *out_len) {\n"
        "    CfRustDirEntry *de = (CfRustDirEntry *)e;\n"
        "    if (out_len) *out_len = de ? de->path_len : 0;\n"
        "    return de ? de->path : NULL;\n"
        "}\n"
        "\n"
        "char *cf_rust_direntry_name(void *e, size_t *out_len) {\n"
        "    CfRustDirEntry *de = (CfRustDirEntry *)e;\n"
        "    if (!de) { if (out_len) *out_len = 0; return NULL; }\n"
        "    if (out_len) *out_len = de->name_len;\n"
        "    return de->path + de->name_off;\n"
        "}\n"
        "\n"
        "void *cf_rust_direntry_metadata(void *e, int follow) {\n"
        "    CfRustDirEntry *de = (CfRustDirEntry *)e;\n"
        "    if (!de) return NULL;\n"
        "    return cf_rust_metadata_new(de->path, de->path_len, follow);\n"
        "}\n"
        "\n"
        "char *cf_rust_fs_canonicalize(const char *path, size_t len, size_t *out_len) {\n"
        "    if (out_len) *out_len = 0;\n"
        "    if (!path) return NULL;\n"
        "    char *p = cf_rust_dup_range(path, len);\n"
        "    if (!p) return NULL;\n"
        "    char *rp = realpath(p, NULL);\n"
        "    free(p);\n"
        "    if (!rp) return NULL;\n"
        "    if (out_len) *out_len = strlen(rp);\n"
        "    return rp;\n"
        "}\n"
        "char *cf_rust_str_trim_pat(const char *s, size_t len, const char *pat, size_t plen, int mode, size_t *out_len) {\n"
        "    if (out_len) *out_len = 0; if (!s) len = 0; if (!pat) plen = 0; size_t start = 0, end = len;\n"
        "    if (plen > 0) { if (mode != 2) while (end - start >= plen && memcmp(s + start, pat, plen) == 0) start += plen;\n"
        "        if (mode != 1) while (end - start >= plen && memcmp(s + end - plen, pat, plen) == 0) end -= plen; }\n"
        "    if (out_len) *out_len = end - start; return (char *)(s + start);\n"
        "}\n"        "long long cf_rust_str_find(const char *s, size_t len, const char *needle, size_t nlen, int from_end) {\n"
        "    if (!s) len = 0; if (!needle) nlen = 0; if (nlen == 0) return from_end ? (long long)len : 0; if (nlen > len) return -1;\n"
        "    if (from_end) { for (size_t i = len - nlen + 1; i-- > 0;) if (memcmp(s + i, needle, nlen) == 0) return (long long)i; return -1; }\n"
        "    for (size_t i = 0; i + nlen <= len; i++) if (memcmp(s + i, needle, nlen) == 0) return (long long)i; return -1;\n"
        "}\n"
        "int cf_rust_str_split_next(const char *s, size_t len, const char *sep, size_t seplen, int from_end, size_t *cursor, size_t *phase, int *flags, size_t *out_start, size_t *out_end) {\n"
        "    if (flags && (*flags & 2)) return 0; if (!s) len = 0; if (!sep) seplen = 0;\n"
        "    if (seplen == 0) {\n"
        "        if (!from_end) {\n"
        "            if (!phase || *phase == 0) { if (phase) *phase = 1; if (cursor) *cursor = 0; if (out_start) *out_start = 0; if (out_end) *out_end = 0; return 1; }\n"
        "            size_t cur = cursor ? *cursor : 0;\n"
        "            if (cur < len) { unsigned char c = (unsigned char)s[cur]; size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4; if (cur + n > len) n = len - cur; if (out_start) *out_start = cur; if (out_end) *out_end = cur + n; if (cursor) *cursor = cur + n; return 1; }\n"
        "            if (flags) *flags |= 2; if (out_start) *out_start = len; if (out_end) *out_end = len; return 1;\n"
        "        }\n"
        "        if (!phase || *phase == 0) { if (phase) *phase = 1; if (cursor) *cursor = len; if (out_start) *out_start = len; if (out_end) *out_end = len; return 1; }\n"
        "        { size_t cur = cursor ? *cursor : len;\n"
        "          if (cur > 0) { size_t start = cur - 1; while (start > 0 && (((unsigned char)s[start] & 0xC0u) == 0x80u)) start--; if (out_start) *out_start = start; if (out_end) *out_end = cur; if (cursor) *cursor = start; return 1; }\n"
        "          if (flags) *flags |= 2; if (out_start) *out_start = 0; if (out_end) *out_end = 0; return 1; }\n"
        "    }\n"
        "    if (!from_end) { size_t cur = cursor ? *cursor : 0; if (cur > len) return 0;\n"
        "        for (size_t i = cur; i + seplen <= len; i++) if (memcmp(s + i, sep, seplen) == 0) { if (out_start) *out_start = cur; if (out_end) *out_end = i; if (cursor) *cursor = i + seplen; return 1; }\n"
        "        if (out_start) *out_start = cur; if (out_end) *out_end = len; if (cursor) *cursor = len + 1; if (flags) *flags |= 2; return 1; }\n"
        "    { size_t cur = cursor ? *cursor : len; if (cur > len) return 0; int found = 0; size_t at = 0;\n"
        "      if (cur >= seplen) for (size_t i = cur - seplen + 1; i-- > 0;) if (memcmp(s + i, sep, seplen) == 0) { at = i; found = 1; break; }\n"
        "      if (found) { if (out_start) *out_start = at + seplen; if (out_end) *out_end = cur; if (cursor) *cursor = at; return 1; }\n"
        "      if (out_start) *out_start = 0; if (out_end) *out_end = cur; if (flags) *flags |= 2; return 1; }\n"
        "}\n"
        "int cf_rust_str_matches_at(const char *s, size_t len, const char *needle, size_t nlen, size_t pos) {\n"
        "    if (!s || !needle || pos > len || nlen > len - pos) return 0; return memcmp(s + pos, needle, nlen) == 0;\n"
        "}\n"
        "char *cf_rust_str_replace(const char *s, size_t len, const char *from, size_t flen, const char *to, size_t tlen, size_t *out_len) {\n"
        "    if (out_len) *out_len = 0; if (!s) len = 0; if (!from) flen = 0; if (!to) tlen = 0; size_t cap = len + 1; if (flen && tlen > flen) cap = len + (len / flen + 1) * (tlen - flen) + 1;\n"
        "    char *out = (char *)malloc(cap ? cap : 1); if (!out) return 0; size_t o = 0, i = 0;\n"
        "    if (flen == 0) { memcpy(out, s, len); o = len; }\n"
        "    else while (i < len) { if (i + flen <= len && memcmp(s + i, from, flen) == 0) { if (o + tlen + 1 > cap) { size_t ncap = (o + tlen + 1) * 2; char *nb = (char *)realloc(out, ncap); if (!nb) { free(out); return 0; } out = nb; cap = ncap; } if (tlen) memcpy(out + o, to, tlen); o += tlen; i += flen; }\n"
        "        else { if (o + 2 > cap) { size_t ncap = cap * 2; char *nb = (char *)realloc(out, ncap); if (!nb) { free(out); return 0; } out = nb; cap = ncap; } out[o++] = s[i++]; } }\n"
        "    out[o] = 0; if (out_len) *out_len = o; return out;\n"
        "}\n"
        "char *cf_rust_str_case(const char *s, size_t len, int upper, size_t *out_len) {\n"
        "    if (out_len) *out_len = 0; if (!s) len = 0; char *out = (char *)malloc(len + 1); if (!out) return 0;\n"
        "    for (size_t i = 0; i < len; i++) { unsigned char c = (unsigned char)s[i]; if (upper) { if (c >= 'a' && c <= 'z') c -= 32; } else { if (c >= 'A' && c <= 'Z') c += 32; } out[i] = (char)c; }\n"
        "    out[len] = 0; if (out_len) *out_len = len; return out;\n"
        "}\n"
        "int cf_rust_fs_write(const char *path, size_t pathlen, const char *data, size_t len) {\n"
        "    if (!path) return -1; char *p = (char *)malloc(pathlen + 1); if (!p) return -1; memcpy(p, path, pathlen); p[pathlen] = 0; FILE *f = fopen(p, \"wb\"); free(p); if (!f) return -1;\n"
        "    int ok = 0; if (len && fwrite(data, 1, len, f) != len) ok = -1; if (fclose(f) != 0) ok = -1; return ok;\n"
        "}\n"
        "int cf_rust_fs_remove(const char *path, size_t pathlen) {\n"
        "    if (!path) return -1; char *p = (char *)malloc(pathlen + 1); if (!p) return -1; memcpy(p, path, pathlen); p[pathlen] = 0; int rc = remove(p); free(p); return rc;\n"
        "}\n"
        "int cf_rust_path_exists(const char *path, size_t pathlen, int kind) {\n"
        "    if (!path) return 0; char *p = (char *)malloc(pathlen + 1); if (!p) return 0; memcpy(p, path, pathlen); p[pathlen] = 0; FILE *f = fopen(p, \"rb\"); free(p); if (!f) return 0;\n"
        "    if (kind == 0) { fclose(f); return 1; } (void)fgetc(f); int isdir = ferror(f) ? 1 : 0; fclose(f);\n"
        "    if (kind == 2) return isdir; if (kind == 1) return isdir ? 0 : 1; return 1;\n"
        "}\n"
        "int cf_rust_path_part(const char *s, size_t len, int kind,\n"
        "                       size_t *out_start, size_t *out_end) {\n"
        "    if (!s) len = 0;\n"
        "    if (kind == 0 || kind == 2) {\n"
        "        size_t end = len;\n"
        "        while (end > 0 && s[end - 1] == '/') end--;\n"
        "        if (end == 0) return 0;\n"
        "        size_t start = end;\n"
        "        while (start > 0 && s[start - 1] != '/') start--;\n"
        "        size_t clen = end - start;\n"
        "        if ((clen == 1 && s[start] == '.') ||\n"
        "            (clen == 2 && s[start] == '.' && s[start + 1] == '.'))\n"
        "            return 0;\n"
        "        if (kind == 0) {\n"
        "            if (out_start) *out_start = start;\n"
        "            if (out_end) *out_end = end;\n"
        "            return 1;\n"
        "        }\n"
        "        size_t dot = end;\n"
        "        for (size_t i = end; i > start; i--) {\n"
        "            if (s[i - 1] == '.') { dot = i - 1; break; }\n"
        "        }\n"
        "        if (dot == end || dot == start) return 0;\n"
        "        if (out_start) *out_start = dot + 1;\n"
        "        if (out_end) *out_end = end;\n"
        "        return 1;\n"
        "    }\n"
        "    if (len == 0) return 0;\n"
        "    size_t end = len;\n"
        "    while (end > 0 && s[end - 1] == '/') end--;\n"
        "    if (end == 0) return 0;\n"
        "    size_t start = end;\n"
        "    while (start > 0 && s[start - 1] != '/') start--;\n"
        "    if (start == 0) {\n"
        "        if (out_start) *out_start = 0;\n"
        "        if (out_end) *out_end = 0;\n"
        "        return 1;\n"
        "    }\n"
        "    size_t plen = start;\n"
        "    while (plen > 1 && s[plen - 1] == '/') plen--;\n"
        "    if (out_start) *out_start = 0;\n"
        "    if (out_end) *out_end = plen;\n"
        "    return 1;\n"
        "}\n"
        "char *cf_rust_path_join(const char *a, size_t alen, const char *b,\n"
        "                        size_t blen, size_t *out_len) {\n"
        "    if (out_len) *out_len = 0;\n"
        "    if (!a) alen = 0;\n"
        "    if (!b) blen = 0;\n"
        "    size_t total;\n"
        "    int sep = 0;\n"
        "    if (blen > 0 && b[0] == '/') {\n"
        "        total = blen;\n"
        "    } else if (alen == 0) {\n"
        "        total = blen;\n"
        "    } else {\n"
        "        sep = a[alen - 1] != '/';\n"
        "        total = alen + (size_t)sep + blen;\n"
        "    }\n"
        "    char *out = (char *)malloc(total + 1);\n"
        "    if (!out) return 0;\n"
        "    size_t o = 0;\n"
        "    if (blen > 0 && b[0] == '/') {\n"
        "        memcpy(out, b, blen);\n"
        "        o = blen;\n"
        "    } else if (alen == 0) {\n"
        "        if (blen) memcpy(out, b, blen);\n"
        "        o = blen;\n"
        "    } else {\n"
        "        memcpy(out, a, alen);\n"
        "        o = alen;\n"
        "        if (sep) out[o++] = '/';\n"
        "        if (blen) memcpy(out + o, b, blen);\n"
        "        o += blen;\n"
        "    }\n"
        "    out[o] = 0;\n"
        "    if (out_len) *out_len = o;\n"
        "    return out;\n"
        "}\n"
        "char *cf_rust_path_with_extension(const char *s, size_t len,\n"
        "                                  const char *ext, size_t elen,\n"
        "                                  size_t *out_len, int *ok) {\n"
        "    if (ok) *ok = 0;\n"
        "    if (out_len) *out_len = len;\n"
        "    if (!s) len = 0;\n"
        "    if (!ext) elen = 0;\n"
        "    size_t end = len;\n"
        "    while (end > 0 && s[end - 1] == '/') end--;\n"
        "    int has_name = 0;\n"
        "    size_t start = 0, base_end = len;\n"
        "    if (end > 0) {\n"
        "        start = end;\n"
        "        while (start > 0 && s[start - 1] != '/') start--;\n"
        "        size_t clen = end - start;\n"
        "        if (!((clen == 1 && s[start] == '.') ||\n"
        "              (clen == 2 && s[start] == '.' && s[start + 1] == '.'))) {\n"
        "            has_name = 1;\n"
        "            size_t dot = end;\n"
        "            for (size_t i = end; i > start; i--) {\n"
        "                if (s[i - 1] == '.') { dot = i - 1; break; }\n"
        "            }\n"
        "            base_end = (dot < end && dot > start) ? dot : end;\n"
        "        }\n"
        "    }\n"
        "    size_t newlen = has_name ? base_end + (elen ? elen + 1 : 0) : len;\n"
        "    char *out = (char *)malloc(newlen + 1);\n"
        "    if (!out) return 0;\n"
        "    if (!has_name) {\n"
        "        if (len) memcpy(out, s, len);\n"
        "        out[len] = 0;\n"
        "        if (out_len) *out_len = len;\n"
        "        return out;\n"
        "    }\n"
        "    if (base_end) memcpy(out, s, base_end);\n"
        "    size_t o = base_end;\n"
        "    if (elen) {\n"
        "        out[o++] = '.';\n"
        "        memcpy(out + o, ext, elen);\n"
        "        o += elen;\n"
        "    }\n"
        "    out[o] = 0;\n"
        "    if (out_len) *out_len = o;\n"
        "    if (ok) *ok = 1;\n"
        "    return out;\n"
        "}\n"
        "int cf_rust_path_pop_len(const char *s, size_t len, size_t *out_len) {\n"
        "    if (out_len) *out_len = len;\n"
        "    if (!s || len == 0) return 0;\n"
        "    size_t end = len;\n"
        "    while (end > 0 && s[end - 1] == '/') end--;\n"
        "    if (end == 0) return 0;\n"
        "    size_t start = end;\n"
        "    while (start > 0 && s[start - 1] != '/') start--;\n"
        "    size_t plen = 0;\n"
        "    if (start > 0) {\n"
        "        plen = start;\n"
        "        while (plen > 1 && s[plen - 1] == '/') plen--;\n"
        "    }\n"
        "    if (out_len) *out_len = plen;\n"
        "    return 1;\n"
        "}\n"        "static size_t cf_utf8_step(const unsigned char *s, size_t len, size_t i, int *valid) {\n"
        "    unsigned char c = s[i]; *valid = 1; if (c < 0x80) return 1;\n"
        "    size_t need = 0; unsigned char lo = 0x80, hi = 0xBF;\n"
        "    if (c >= 0xC2 && c <= 0xDF) need = 1;\n"
        "    else if (c == 0xE0) { need = 2; lo = 0xA0; }\n"
        "    else if ((c >= 0xE1 && c <= 0xEC) || (c >= 0xEE && c <= 0xEF)) need = 2;\n"
        "    else if (c == 0xED) { need = 2; hi = 0x9F; }\n"
        "    else if (c == 0xF0) { need = 3; lo = 0x90; }\n"
        "    else if (c >= 0xF1 && c <= 0xF3) need = 3;\n"
        "    else if (c == 0xF4) { need = 3; hi = 0x8F; }\n"
        "    if (!need) { *valid = 0; return 1; }\n"
        "    size_t matched = 0;\n"
        "    if (i + 1 < len) { unsigned char c1 = s[i + 1];\n"
        "        if (c1 >= lo && c1 <= hi) { matched = 1;\n"
        "            while (matched < need) { size_t pos = i + 1 + matched; if (pos >= len) break;\n"
        "                unsigned char cn = s[pos]; if (cn < 0x80 || cn > 0xBF) break; matched++; } } }\n"
        "    if (matched == need) return need + 1; *valid = 0; return 1 + matched;\n"
        "}\n"
        "int cf_rust_utf8_valid(const char *s, size_t len) {\n"
        "    if (!s) return len == 0; const unsigned char *u = (const unsigned char *)s; size_t i = 0;\n"
        "    while (i < len) { int valid = 0; size_t n = cf_utf8_step(u, len, i, &valid); if (!valid) return 0; i += n; }\n"
        "    return 1;\n"
        "}\n"
        "int cf_rust_utf8_check(const char *s, size_t len, size_t *valid_up_to, int *error_len) {\n"
        "    if (valid_up_to) *valid_up_to = 0; if (error_len) *error_len = 0; if (!s) len = 0;\n"
        "    const unsigned char *u = (const unsigned char *)s; size_t i = 0;\n"
        "    while (i < len) { int valid = 0; size_t n = cf_utf8_step(u, len, i, &valid);\n"
        "        if (!valid) { if (valid_up_to) *valid_up_to = i; unsigned char c = u[i];\n"
        "            bool valid_lead = (c >= 0xC2 && c <= 0xDF) || c == 0xE0 || (c >= 0xE1 && c <= 0xEC) || c == 0xED || (c >= 0xEE && c <= 0xEF) || c == 0xF0 || (c >= 0xF1 && c <= 0xF3) || c == 0xF4;\n"
        "            int el = (valid_lead && i + n >= len) ? -1 : (int)n; if (error_len) *error_len = el; return 0; }\n"
        "        i += n; }\n"
        "    if (valid_up_to) *valid_up_to = len; if (error_len) *error_len = -1; return 1;\n"
        "}\n"
        "char *cf_rust_bytes_dup(const char *s, size_t len) {\n"
        "    char *out = (char *)malloc(len + 1); if (!out) return 0;\n"
        "    if (len && s) memcpy(out, s, len); out[len] = 0; return out;\n"
        "}\n"
        "char *cf_rust_utf8_lossy(const char *s, size_t len, size_t *out_len) {\n"
        "    if (out_len) *out_len = 0; if (!s) len = 0; if (len > ((size_t)-1 - 1) / 3) return 0;\n"
        "    char *out = (char *)malloc(len * 3 + 1); if (!out) return 0;\n"
        "    static const unsigned char repl[3] = { 0xEF, 0xBF, 0xBD }; const unsigned char *u = (const unsigned char *)s;\n"
        "    size_t i = 0, o = 0;\n"
        "    while (i < len) { int valid = 0; size_t n = cf_utf8_step(u, len, i, &valid);\n"
        "        if (valid) { memcpy(out + o, s + i, n); o += n; } else { memcpy(out + o, repl, 3); o += 3; } i += n; }\n"
        "    out[o] = 0; if (out_len) *out_len = o; return out;\n"
        "}\n"
        "static size_t cf_utf8_decode_cp(const unsigned char *s, size_t len, size_t i, uint32_t *out) {\n"
        "    if (i >= len) { *out = 0; return 0; } unsigned char c = s[i]; if (c < 0x80) { *out = c; return 1; }\n"
        "    size_t n; uint32_t cp; if ((c & 0xE0) == 0xC0) { n = 2; cp = c & 0x1F; } else if ((c & 0xF0) == 0xE0) { n = 3; cp = c & 0x0F; } else if ((c & 0xF8) == 0xF0) { n = 4; cp = c & 0x07; } else { *out = 0; return 1; }\n"
        "    if (i + n > len) { *out = 0; return 1; } for (size_t k = 1; k < n; k++) { unsigned char b = s[i + k]; if ((b & 0xC0) != 0x80) { *out = 0; return 1; } cp = (cp << 6) | (b & 0x3F); } *out = cp; return n; }\n"
        "static int cf_rust_char_is_ws(uint32_t cp) { return (cp >= 0x09 && cp <= 0x0D) || cp == 0x20 || cp == 0x85 || cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 || cp == 0x2029 || cp == 0x202F || cp == 0x205F || cp == 0x3000; }\n"
        "char *cf_rust_str_trim(const char *s, size_t len, int mode, size_t *out_len) {\n"
        "    if (out_len) *out_len = 0; if (!s) len = 0; const unsigned char *u = (const unsigned char *)s; size_t start = 0, end = len;\n"
        "    if (mode != 2) while (start < end) { uint32_t cp = 0; size_t n = cf_utf8_decode_cp(u, len, start, &cp); if (!n || !cf_rust_char_is_ws(cp)) break; start += n; }\n"
        "    if (mode != 1) while (end > start) { size_t st = end - 1; int guard = 0; while (st > start && guard < 3 && (u[st] & 0xC0) == 0x80) { st--; guard++; } uint32_t cp = 0; size_t n = cf_utf8_decode_cp(u, len, st, &cp); if (!n || st + n != end || !cf_rust_char_is_ws(cp)) break; end = st; }\n"
        "    size_t n = end - start; if (out_len) *out_len = n; return (char *)(s + start);\n"
        "}\n"
        "int cf_rust_str_next_word(const char *s, size_t len, size_t pos, size_t *start, size_t *end) {\n"
        "    if (start) *start = 0; if (end) *end = 0; if (!s) return 0; const unsigned char *u = (const unsigned char *)s;\n"
        "    while (pos < len) { uint32_t cp = 0; size_t n = cf_utf8_decode_cp(u, len, pos, &cp); if (!n) return 0;\n"
        "        if (!cf_rust_char_is_ws(cp)) { size_t st = pos; while (pos < len) { n = cf_utf8_decode_cp(u, len, pos, &cp); if (!n || cf_rust_char_is_ws(cp)) break; pos += n; }\n"
        "            if (start) *start = st; if (end) *end = pos; return 1; } pos += n; }\n"
        "    return 0;\n"
        "}\n"
        "size_t cf_rust_str_count_words(const char *s, size_t len) {\n"
        "    size_t pos = 0, st = 0, en = 0, count = 0; while (cf_rust_str_next_word(s, len, pos, &st, &en)) { count++; pos = en; } return count;\n"
        "}\n"
        "static int cf_rust_debug_cp_printable(uint32_t cp) {\n"
        "    if (cp == 0x20) return 1; if (cp < 0x20 || (cp >= 0x7f && cp <= 0xa0)) return 0;\n"
        "    if (cf_rust_char_is_ws(cp)) return 0; if (cp >= 0xd800 && cp <= 0xdfff) return 0;\n"
        "    if (cp >= 0xe000 && cp <= 0xf8ff) return 0; if ((cp & 0xFFFE) == 0xFFFE) return 0;\n"
        "    if (cp >= 0xf0000 && cp <= 0xffffd) return 0; if (cp >= 0x100000 && cp <= 0x10fffd) return 0;\n"
        "    if (cp == 0xad || cp == 0x61c || (cp >= 0x200b && cp <= 0x200f) || cp == 0xfeff) return 0;\n"
        "    if ((cp >= 0x0300 && cp <= 0x036f) || (cp >= 0xfe00 && cp <= 0xfe0f) || (cp >= 0xe0100 && cp <= 0xe01ef)) return 0;\n"
        "    return 1;\n"
        "}\n"
        "static size_t cf_rust_debug_utf8(uint32_t cp, char *out) {\n"
        "    if (cp < 0x80) { out[0] = (char)cp; return 1; }\n"
        "    if (cp < 0x800) { out[0] = (char)(0xC0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }\n"
        "    if (cp < 0x10000) { out[0] = (char)(0xE0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[2] = (char)(0x80 | (cp & 0x3F)); return 3; }\n"
        "    out[0] = (char)(0xF0 | (cp >> 18)); out[1] = (char)(0x80 | ((cp >> 12) & 0x3F)); out[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[3] = (char)(0x80 | (cp & 0x3F)); return 4;\n"
        "}\n"
        "static size_t cf_rust_debug_u_esc(uint32_t cp, char *out) {\n"
        "    static const char hex[] = \"0123456789abcdef\"; char digits[8]; int n = 0;\n"
        "    if (cp == 0) digits[n++] = '0'; while (cp) { digits[n++] = hex[cp & 0xF]; cp >>= 4; }\n"
        "    size_t o = 0; out[o++] = '\\\\'; out[o++] = 'u'; out[o++] = '{';\n"
        "    while (n) out[o++] = digits[--n]; out[o++] = '}'; return o;\n"
        "}\n"
        "static size_t cf_rust_debug_esc_cp(uint32_t cp, char quote, char *out) {\n"
        "    if (cp == '\\\\') { out[0] = '\\\\'; out[1] = '\\\\'; return 2; }\n"
        "    if (cp == (uint32_t)(unsigned char)quote) { out[0] = '\\\\'; out[1] = quote; return 2; }\n"
        "    if (cp == '\\t') { out[0] = '\\\\'; out[1] = 't'; return 2; }\n"
        "    if (cp == '\\r') { out[0] = '\\\\'; out[1] = 'r'; return 2; }\n"
        "    if (cp == '\\n') { out[0] = '\\\\'; out[1] = 'n'; return 2; }\n"
        "    if (cp == 0) { out[0] = '\\\\'; out[1] = '0'; return 2; }\n"
        "    if (cf_rust_debug_cp_printable(cp)) return cf_rust_debug_utf8(cp, out);\n"
        "    return cf_rust_debug_u_esc(cp, out);\n"
        "}\n"
        "int cf_rust_debug_escape_char(uint32_t cp, char *out) { if (!out) return 0; return (int)cf_rust_debug_esc_cp(cp, '\\'', out); }\n"
        "char *cf_rust_str_debug_escape(const char *s, size_t len, size_t *out_len) {\n"
        "    if (out_len) *out_len = 0; if (!s) len = 0; char *out = (char *)malloc(len * 10 + 1); if (!out) return 0;\n"
        "    const unsigned char *u = (const unsigned char *)s; size_t i = 0, o = 0;\n"
        "    while (i < len) { uint32_t cp = 0; size_t n = cf_utf8_decode_cp(u, len, i, &cp); if (!n) break;\n"
        "        if (n == 1 && u[i] >= 0x80) cp = 0xFFFD; o += cf_rust_debug_esc_cp(cp, '\"', out + o); i += n; }\n"
        "    out[o] = 0; if (out_len) *out_len = o; return out;\n"
        "}\n"
        "long cf_rust_read_line(void *strp) {\n"
        "    if (!strp) return -1; char *line = 0; size_t cap = 0; ssize_t n = getline(&line, &cap, stdin);\n"
        "    if (n < 0) { free(line); return 0; }\n"
        "    char **slot = (char **)strp; size_t *lenp = (size_t *)((char *)strp + 8);\n"
        "    char *old = *slot; size_t oldlen = old ? *lenp : 0;\n"
        "    char *nb = (char *)malloc(oldlen + (size_t)n + 1); if (!nb) { free(line); return -1; }\n"
        "    if (old && oldlen) memcpy(nb, old, oldlen); memcpy(nb + oldlen, line, (size_t)n);\n"
        "    nb[oldlen + (size_t)n] = 0; *slot = nb; *lenp = oldlen + (size_t)n; free(line); return (long)n;\n"
        "}\n"
        "void cf_vec_push_bits(void *field, size_t elem_size, unsigned long long bits);\n"
        "void cf_rust_collect_range(void *field, size_t elem_size, unsigned long long lo, unsigned long long hi, int incl) { unsigned long long v = lo; for (;;) { if (incl ? (v > hi) : (v >= hi)) break; cf_vec_push_bits(field, elem_size, v); if (v == hi) break; v++; } }\n"
        "long cf_rust_fmt_f64(char *buf, double v) { if (v != v) { buf[0]='N'; buf[1]='a'; buf[2]='N'; buf[3]=0; return 3; } return snprintf(buf, 64, \"%g\", v); }\n"
        "long cf_rust_fmt_f32(char *buf, float v) { return cf_rust_fmt_f64(buf, (double)v); }\n";
    char *scanned = source ? cf_rt_core_unit_text(source) : NULL;
    char *buf = cf_rt_core_group_text(CF_RT_GROUP_BUF);
    char *base;
    if (!scanned) {
        base = buf;
    } else if (!buf) {
        base = scanned;
    } else if (strstr(scanned, "cfrt_buf_new")) {
        free(buf);
        base = scanned;
    } else {
        size_t al = strlen(scanned), bl = strlen(buf);
        char *out = malloc(al + bl + 2);
        if (!out) { free(scanned); free(buf); return NULL; }
        memcpy(out, scanned, al);
        out[al] = '\n';
        memcpy(out + al + 1, buf, bl);
        out[al + 1 + bl] = '\0';
        free(scanned);
        free(buf);
        base = out;
    }
    if (!base) {
        base = malloc(sizeof(panic_src));
        if (!base) return NULL;
        memcpy(base, panic_src, sizeof(panic_src));
        return base;
    }
    {
        size_t bl2 = strlen(base), pl = sizeof(panic_src) - 1;
        char *out = malloc(bl2 + pl + 2);
        if (!out) { free(base); return NULL; }
        memcpy(out, base, bl2);
        out[bl2] = '\n';
        memcpy(out + bl2 + 1, panic_src, pl + 1);
        free(base);
        return out;
    }
}

static char *core_runtime_text(const char *input, const char *source_text, CfLanguage lang) {
    if (lang == CF_LANG_TS) {
        uint32_t g = 1u << CF_RT_GROUP_TS;
#if CF_RT_HTTP
        if (source_text && strstr(source_text, "cf_http.")) g |= (1u << CF_RT_GROUP_HTTP);
#endif
        return cf_rt_core_groups_text(g);
    }
    if (lang == CF_LANG_RUST) {
        const char *source = source_text;
        if (!source && !(g_cf.cli_flags & CLI_INLINE_CODE)) source = cf_load_source(input);
        return rust_core_runtime_text(source);
    }
    if (lang == CF_LANG_QASM)
        return cf_rt_core_groups_text(qasm_runtime_groups());
    if (lang == CF_LANG_PYTHON || lang == CF_LANG_WRENNATIVE) {
        uint32_t groups = core_runtime_groups_for_lang(lang);
        return groups ? cf_rt_core_groups_text(groups) : NULL;
    }
    const char *source = source_text;
    if (!source && !(g_cf.cli_flags & CLI_INLINE_CODE)) source = cf_load_source(input);
    if (!source) return NULL;
    return cf_rt_core_unit_text(source);
}

/* Compile the selected language's CORE C unit and capture it as an in-memory
 * hosted object. The caller must have captured the program object first since
 * compiling this unit resets CFabric's frontend state. */
/* Compile a reduced CORE unit containing only the capabilities across
 * `groups` that define or transitively depend on the compiled program's
 * extern symbols. */
static char *core_runtime_symbols_text(uint32_t groups, bool all_externs) {
    if (!groups) return NULL;
    int count = (int)g_cf.extern_count;
    const char **names = count ? calloc((size_t)count, sizeof(*names)) : NULL;
    if (count && !names) cf_die(0, "out of memory collecting runtime symbols");
    int nnames = 0;
    for (int i = 0; i < count; i++) {
        if (all_externs || !strncmp(g_cf.externs[i].name, "cfrt_", 5))
            names[nnames++] = g_cf.externs[i].name;
    }
    char *unit = nnames ? cf_rt_core_symbols_groups_text(groups, names, nnames) : NULL;
    free(names);
    return unit;
}

static char *selected_core_unit(const char *input, const char *source_text, CfLanguage lang) {
    char *unit = NULL;
    uint32_t groups = core_runtime_groups_for_lang(lang);
    if (groups) {
        unit = core_runtime_symbols_text(groups, lang == CF_LANG_TS);
        if (!unit && lang != CF_LANG_PYTHON)
            unit = cf_rt_core_groups_text(groups);
    } else if (lang != CF_LANG_PYTHON) {
        unit = core_runtime_text(input, source_text, lang);
    }
    return unit;
}

static int capture_core_object(const char *input, const char *source_text,
                               CfLanguage lang, int kind, void **out_object) {
    *out_object = NULL;
    if (!g_cf.jit_slab_base && cf_fabric_init_output() != 0) return 1;
    char *unit = selected_core_unit(input, source_text, lang);
    if (!unit) return 1;
    int saved_main = g_cf.main_core_id;
    uint32_t saved_libs = g_cf.required_libraries;
    uint32_t saved_flags = g_cf.cli_flags;
    int saved_par = g_cf.par_threads;
    int saved_unr = g_cf.par_unroll;
    /* x64 captures image snapshots, so emit fixed-up image code; arm64
     * captures relocatable object aggregates instead. */
    bool x64_snapshot = kind == HOST_OBJ_X64_MACHO || kind == HOST_OBJ_X64_ELF;
    if (x64_snapshot) {
        /* The reduced TS runtime includes the shared prelude. Discard its
         * unused static helpers before snapshotting their optional imports. */
        g_cf.cli_flags = (g_cf.cli_flags & ~(CLI_HOSTED_OBJ | CLI_DEBUG)) |
                         CLI_HOSTED_EXE | CLI_GC_FUNCTIONS;
        g_cf.function_gc_keep_exports = true;
    } else {
        g_cf.cli_flags = (g_cf.cli_flags & ~(CLI_HOSTED_EXE | CLI_DEBUG)) | CLI_HOSTED_OBJ;
    }
    g_cf.par_threads = 0;
    g_cf.par_unroll = 0;
    cf_frontend_compile(CF_LANG_C, unit, "<cfrt core>");
    free(unit);
    void *obj = internal_host_capture_object(kind);
    g_cf.function_gc_keep_exports = false;
    g_cf.cli_flags = saved_flags;
    g_cf.par_threads = saved_par;
    g_cf.par_unroll = saved_unr;
    g_cf.main_core_id = saved_main;
    g_cf.required_libraries = saved_libs;
    if (!obj) return 1;
    *out_object = obj;
    return 0;
}

/* A CORE capability is compiled C with no netlist body. For --exe it becomes a
 * second object: bound by the host linker rather than by cf_add_symbol(), which
 * is what --link and the JIT do. Returns 1 on failure and leaves `path` empty
 * when the program names no CORE capability. */
#ifndef _WIN32
static int copy_file_to_fd(const char *src, int fd) {
    FILE *in = fopen(src, "rb");
    if (!in) return -1;
    FILE *out = fdopen(fd, "wb");
    if (!out) { fclose(in); close(fd); return -1; }
    char buf[16384];
    size_t n;
    int err = 0;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { err = 1; break; }
    }
    if (ferror(in)) err = 1;
    fclose(in);
    if (fclose(out) != 0) err = 1;
    return err ? -1 : 0;
}

static int copy_file_bytes(const char *src, const char *dst) {
    int fd = open(dst, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return -1;
    if (copy_file_to_fd(src, fd) != 0) {
        unlink(dst);
        return -1;
    }
    return 0;
}

static int resolve_user_cache_dir(char *out, size_t cap) {
    uid_t uid = getuid();
    const char *xdg = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    if (xdg && xdg[0] == '/') {
        (void)mkdir(xdg, 0700);
        if ((size_t)snprintf(out, cap, "%s/cfabric", xdg) >= cap) return -1;
    } else if (home && home[0] == '/') {
        char base[PATH_MAX];
        if ((size_t)snprintf(base, sizeof(base), "%s/.cache", home) >= sizeof(base))
            return -1;
        (void)mkdir(base, 0700);
        if ((size_t)snprintf(out, cap, "%s/cfabric", base) >= cap) return -1;
    } else {
        const char *tmpdir = getenv("TMPDIR");
        if (!tmpdir || tmpdir[0] != '/') tmpdir = "/tmp";
        if ((size_t)snprintf(out, cap, "%s/cfabric-cache-%lu",
                             tmpdir, (unsigned long)uid) >= cap)
            return -1;
    }
    (void)mkdir(out, 0700);
    struct stat dst;
    if (lstat(out, &dst) != 0 || !S_ISDIR(dst.st_mode) ||
        dst.st_uid != uid || (dst.st_mode & 0022) != 0)
        return -1;
    return 0;
}
#endif

static int write_core_object(const char *source, CfLanguage lang, const char *dir,
                             char *path, size_t capacity) {
#ifndef _WIN32
    char cache_path[PATH_MAX] = "";
    if (lang == CF_LANG_RUST && !source && !cf_safe_enabled() &&
        !getenv("CFABRIC_NO_CORE_CACHE")) {
        struct stat exe_st;
        char cache_dir[PATH_MAX];
        if (stat("/proc/self/exe", &exe_st) == 0 &&
            resolve_user_cache_dir(cache_dir, sizeof(cache_dir)) == 0) {
            unsigned fmask = (unsigned)(g_cf.cli_flags &
                (CLI_PIC | CLI_SHARED | CLI_BARE_METAL | CLI_DENSITY)) |
                (g_cf.no_simd ? 0x80000000u : 0u);
            int cn = snprintf(cache_path, sizeof(cache_path),
                              "%s/rust-core-v1-%d-%d-%u-%llx-%llx.o",
                              cache_dir, (int)g_cf.target_arch, (int)g_cf.target_os,
                              fmask, (unsigned long long)exe_st.st_mtime,
                              (unsigned long long)exe_st.st_size);
            if (cn > 0 && (size_t)cn < sizeof(cache_path)) {
                struct stat cst;
                if (lstat(cache_path, &cst) == 0 && S_ISREG(cst.st_mode) &&
                    cst.st_uid == getuid() && cst.st_size > 0) {
                    snprintf(path, capacity, "%s/cf_rt_core.o", dir);
                    if (link(cache_path, path) == 0 ||
                        copy_file_bytes(cache_path, path) == 0)
                        return 0;
                }
            } else {
                cache_path[0] = '\0';
            }
        }
    }
#endif
    /* The object writer re-emits through the same bitstream, which needs the
     * fabric slab; a multi-input link never initialised it. */
    if (lang == CF_LANG_RUST) {
        if (cf_fabric_init() != 0) return 1;
    } else if (!g_cf.jit_slab_base && cf_fabric_init_output() != 0) {
        return 1;
    }
    char *unit = NULL;
    uint32_t groups = core_runtime_groups_for_lang(lang);
    if (lang == CF_LANG_PYTHON && !groups) return 0;
    if (lang == CF_LANG_RUST) {
        unit = rust_core_runtime_text(source);
    } else if (lang == CF_LANG_QASM) {
        unit = cf_rt_core_groups_text(qasm_runtime_groups());
    } else if (groups) {
        unit = core_runtime_symbols_text(groups, lang == CF_LANG_TS);
        if (!unit && lang != CF_LANG_PYTHON)
            unit = cf_rt_core_groups_text(groups);
    } else {
        /* Reuse the translation unit. A pipe cannot be opened a second time. */
        unit = cf_rt_core_unit_text(source);
    }
    if (!unit) return 0;
    snprintf(path, capacity, "%s/cf_rt_core.o", dir);
    int saved_main = g_cf.main_core_id;
    /* The link below chooses the archive/objects from what the *program* needs,
     * and compiling the unit resets that set. */
    uint32_t saved_libs = g_cf.required_libraries;
    /* Keep object mode through emission. The assembler writer still needs it
     * to select GOT references for preemptible functions in shared libraries. */
    uint32_t saved_flags = g_cf.cli_flags;
    int saved_par = g_cf.par_threads;
    int saved_unr = g_cf.par_unroll;
    g_cf.cli_flags = (g_cf.cli_flags & ~(CLI_HOSTED_EXE | CLI_DEBUG)) | CLI_HOSTED_OBJ;
    g_cf.par_threads = 0;
    g_cf.par_unroll = 0;
    cf_frontend_compile(CF_LANG_C, unit, "<cfrt core>");
    free(unit);
    int rc = write_hosted_object(path);
    g_cf.cli_flags = saved_flags;
    g_cf.par_threads = saved_par;
    g_cf.par_unroll = saved_unr;
    g_cf.main_core_id = saved_main;   /* the program's entry, for anything later */
    g_cf.required_libraries = saved_libs;
#ifndef _WIN32
    if (rc == 0 && cache_path[0]) {
        char tmp_cache[PATH_MAX + 32];
        int tn = snprintf(tmp_cache, sizeof(tmp_cache), "%s.tmp.%ld",
                          cache_path, (long)getpid());
        if (tn > 0 && (size_t)tn < sizeof(tmp_cache)) {
            if (copy_file_bytes(path, tmp_cache) == 0) {
                if (rename(tmp_cache, cache_path) != 0)
                    unlink(tmp_cache);
            }
        }
    }
#endif
    return rc;
}

#if CF_LEGACY_MICRO
/* For x86-64 hosted self-contained images we can avoid a multi-object link by
 * fusing a C-generating frontend with its CORE C unit into one translation
 * unit. The program and CORE definitions share the same IR state, so the
 * direct Mach-O/ELF image writers resolve all calls and data references
 * internally without an object model or external assembler/linker. */
static int compile_core_fused(const char *input, const char *source_text, CfLanguage lang) {
    const char *source = source_text;
    if (!source && !(g_cf.cli_flags & CLI_INLINE_CODE)) source = cf_load_source(input);
    if (!source) return 1;
    if (!g_cf.jit_slab_base && cf_fabric_init_output() != 0) return 1;
    MicroBuf generated;
    mb_init(&generated);
    const char *body = source;
    size_t body_len = strlen(source);
    if (lang == CF_LANG_WRENNATIVE) {
        micro_wren_native_to_c(source, (g_cf.cli_flags & CLI_INLINE_CODE) ? NULL : input,
                               &generated);
        body = generated.data ? generated.data : "";
        body_len = generated.len;
    } else if (lang != CF_LANG_C) {
        mb_free(&generated);
        return 1;
    }
    char *core = core_runtime_text(input, source, lang);
    if (!core) {
        mb_free(&generated);
        return 1;
    }
    static const char basic_types[] =
        "#include <stdint.h>\n#include <stddef.h>\n#include <stdbool.h>\n"
        "#define CF_RT_BASIC_TYPES 1\n";
    size_t total = sizeof(basic_types) - 1 + body_len + 1 + strlen(core) + 1;
    char *combined = (char *)malloc(total);
    if (!combined) cf_die(0, "cannot allocate fused C source");
    size_t at = 0;
    memcpy(combined + at, basic_types, sizeof(basic_types) - 1);
    at += sizeof(basic_types) - 1;
    if (body_len) memcpy(combined + at, body, body_len);
    at += body_len;
    combined[at++] = '\n';
    size_t core_len = strlen(core);
    memcpy(combined + at, core, core_len);
    at += core_len;
    combined[at] = '\0';
    bool saved_growth = g_cf.allow_buffer_growth;
    if (lang == CF_LANG_WRENNATIVE) g_cf.allow_buffer_growth = true;
    cf_frontend_compile(CF_LANG_C, combined, "<core fused>");
    g_cf.allow_buffer_growth = saved_growth;
    free(combined);
    free(core);
    mb_free(&generated);
    return 0;
}
#endif

#if CF_FRONTEND_V && defined(__APPLE__) && defined(__aarch64__)
/* V discovers C inputs during lowering. Decide only once the final set is
 * known. The ARM64 image writer binds all imports to libSystem, so leave
 * unknown symbols to the system linker for its normal diagnostics. */
static bool v_macho_executable(void) {
    if (g_linker_force_system || g_cf.main_core_id < 0 ||
        (g_cf.cli_flags & (CLI_SHARED | CLI_DEBUG | CLI_GC_FUNCTIONS)) ||
        native_root_count() || has_package_libs() || v_header_bridge_units()) return false;
    size_t count;
    char *const *inputs = v_link_artifacts(&count);
    for (size_t i = 0; i < count; i++)
        if (strcmp(inputs[i], "-lm")) return false;
    cf_safe_check_load("libSystem");
    void *lib = dlopen("/usr/lib/libSystem.B.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return false;
    bool used[MAX_EXTERNS];
    cf_arm64_referenced_externs(used);
    bool ok = true;
    for (uint32_t i = 0; ok && i < g_cf.extern_count; i++)
        if (used[i]) ok = dlsym(lib, g_cf.externs[i].name) != NULL;
    dlclose(lib);
    return ok;
}
#endif

static int write_hosted(const char *input, const char *output, bool object,
                        HostedPending *pending) {
    check_debug_output(output);
    bool pre = (pending && pending->active && !object);
    int internal_kind = internal_host_object_kind();
    size_t internal_pkg_n = 0;
    (void)cf_pkg_config_libs(g_cf.packages, &internal_pkg_n);
    CfLanguage host_lang = pending ? pending->lang
        : ((g_cf.cli_flags & CLI_INLINE_CODE) ? g_language : input_language(input));
    bool self_lang_c = (g_cf.cli_flags & CLI_INLINE_CODE)
        ? (g_language == CF_LANG_AUTO || g_language == CF_LANG_C)
        : input_language(input) == CF_LANG_C;
    bool self_lang_supported = self_lang_c ||
        (host_lang != CF_LANG_VALA && host_lang != CF_LANG_V &&
         host_lang != CF_LANG_ASM && host_lang != CF_LANG_WRENVM &&
         host_lang != CF_LANG_AUTO);
    bool internal_core = !object && !pre && !g_linker_force_system &&
                         !g_self_contained_shared && internal_kind != HOST_OBJ_NONE &&
                         pending && pending->rt_core && self_lang_supported &&
                         !(g_cf.cli_flags & CLI_EMIT_ONLY) &&
                         !(g_cf.par_threads > 0 && !g_cf.par_unroll) &&
                         internal_pkg_n == 0 && native_root_count() == 0;
    bool self_ok = pending && hosted_image_language(pending->lang) && !pending->rt_core;
    /* The browser guest has no external assembler or linker. All frontends
     * emitting ordinary relocatable IR can use the RISC-V ELF writers. */
    bool riscv = self_contained_elf_rv64_exe() ||
                 (self_contained_elf32_exe() && g_cf.target_arch == ARCH_RV32);
    if (riscv && pending && !object && !g_linker_force_system && !has_package_libs() &&
        !native_root_count() && !(g_self_contained_shared && pending->rt_core)) {
        self_ok = true;
#if CF_FRONTEND_V
        if (host_lang == CF_LANG_V) {
            size_t count;
            v_link_artifacts(&count);
            self_ok = !count && !v_header_bridge_units();
        }
#endif
    }
#if CF_FRONTEND_V && defined(__APPLE__) && defined(__aarch64__)
    if (!object && pending && pending->lang == CF_LANG_V && self_contained_macho_exe())
        self_ok = v_macho_executable();
#endif
    bool shared_image = !object && self_ok && self_contained_macho_exe() && g_self_contained_shared;
    bool x64_shared_image = !object && self_ok && self_contained_macho_x64_exe() &&
                            g_self_contained_shared;
    bool elf_shared = !object && self_ok && self_contained_elf_arm64_exe() && g_self_contained_shared;
    bool elf_x64_shared = !object && self_ok && self_contained_elf_x64_exe() && g_self_contained_shared;
    bool elf_rv64_shared = !object && self_ok && self_contained_elf_rv64_exe() &&
                           g_self_contained_shared;
    bool elf_rv64 = !object && self_ok && self_contained_elf_rv64_exe() &&
                    !elf_rv64_shared && !(g_cf.par_threads > 0 && !g_cf.par_unroll);
    bool elf_x86 = !object && self_ok && self_contained_elf_x86_exe() && !g_self_contained_shared &&
                   !(g_cf.par_threads > 0 && !g_cf.par_unroll);
    bool elf_x86_shared = !object && self_ok && self_contained_elf_x86_exe() &&
                          g_self_contained_shared;
    bool elf32_image = !object && self_ok && self_contained_elf32_exe() &&
                       !g_self_contained_shared &&
                       !(g_cf.par_threads > 0 && !g_cf.par_unroll);
    bool elf32_shared = !object && self_ok && self_contained_elf32_exe() &&
                        g_self_contained_shared;
    bool elf_image = !object && self_ok && self_contained_elf_arm64_exe() && !shared_image && !elf_shared &&
                     !(g_cf.par_threads > 0 && !g_cf.par_unroll);
    /* Match the fixup mode selected by hosted_pending_begin. */
    bool x64_image = !object && !internal_core && (g_cf.cli_flags & CLI_HOSTED_EXE) &&
                     self_contained_macho_x64_exe();
    bool elf_x64 = !object && !internal_core && (g_cf.cli_flags & CLI_HOSTED_EXE) &&
                   self_contained_elf_x64_exe();
    bool macho_image = !object && self_ok && self_contained_macho_exe() &&
                       !(g_cf.par_threads > 0 && !g_cf.par_unroll);
    if (!object && !shared_image && !x64_shared_image && !x64_image && !elf_image &&
        !elf_x64 && !elf_rv64 && !elf_rv64_shared &&
        !elf_x86 && !elf_x86_shared && !elf32_image && !elf32_shared &&
        !elf_shared && !elf_x64_shared && !macho_image) {
        g_cf.main_core_id = -1;
        for (uint32_t i = 0; i < g_cf.core_count; i++) {
            const IPCore *core = &g_cf.cores[i];
            const char *entry = core->is_asm && uses_macho_objects() ? "_main" : "main";
            if (core->is_asm && (core->is_static || core->jit_offset >= g_cf.jit_len)) continue;
            if (core->is_defined && strcmp(core->name, entry) == 0) {
                g_cf.main_core_id = (int32_t)i;
                break;
            }
        }
        if (g_cf.main_core_id < 0) {
            if (pre) {
                unlink(pending->object_path);
#ifdef __APPLE__
                if (pending->link.pid)
                    (void)wait_native_link(pending->link, pending->object_path, false);
#endif
                rmdir(pending->temp_dir);
            }
            cf_die(0, "--exe requires main()");
        }
    }

    if (!(g_cf.cli_flags & CLI_INLINE_CODE) && same_file(input, output)) {
        cf_die(0, "output '%s' is the input source file", output);
    }
    if (macho_image && !shared_image && !pre && !CF_DEBUG) {
        char staged[PATH_MAX];
        stage_template(output, staged);
        const char *slash = strrchr(output, '/');
        if (!cf_arm64_stage_macho_executable(output, slash ? slash + 1 : output, staged))
            return 1;
        int rc = publish_output(0, staged, output);
        if (rc) unlink(staged);
        return rc;
    }
    char temp_dir[PATH_MAX];
    if (pre) snprintf(temp_dir, sizeof(temp_dir), "%s", pending->temp_dir);
    else stage_output(output, temp_dir);

    char binary[PATH_MAX + sizeof("/program")];
    if (pre) snprintf(binary, sizeof(binary), "%s", pending->binary);
    else snprintf(binary, sizeof(binary), "%s/program", temp_dir);

    char *runtime = NULL;
    if ((elf_rv64 || elf32_image) && pending->rt_core) {
        runtime = selected_core_unit(input, pending->source, host_lang);
        if (!runtime) cf_die(0, "cannot assemble the RISC-V runtime unit");
    }
    int rc;
    if (elf_x64_shared) {
        rc = cf_x64_write_elf_shared(binary, output);
        if (rc == 0) chmod(binary, 0755);
        if (CF_DEBUG) cf_debug_end();
    } else if (elf_rv64_shared) {
        rc = cf_rv64_write_elf_shared(binary, output);
        if (rc == 0) chmod(binary, 0755);
        if (CF_DEBUG) cf_debug_end();
    } else if (elf_rv64) {
        rc = cf_rv64_write_elf_executable(binary, runtime);
        if (rc == 0) chmod(binary, 0755);
        if (CF_DEBUG) cf_debug_end();
    } else if (elf_shared) {
        rc = cf_arm64_write_elf_shared(binary, output);
        if (rc == 0) chmod(binary, 0755);
        if (CF_DEBUG) cf_debug_end();
    } else if (elf_x86_shared) {
        rc = cf_x86_write_elf_shared(binary, output);
        if (rc == 0) chmod(binary, 0755);
        if (CF_DEBUG) cf_debug_end();
    } else if (elf_x86) {
        rc = cf_x86_write_elf_executable(binary);
        if (rc == 0) chmod(binary, 0755);
        if (CF_DEBUG) cf_debug_end();
    } else if (elf32_shared) {
        rc = cf_elf32_hosted_write_shared(binary, output);
        if (rc == 0) chmod(binary, 0755);
        if (CF_DEBUG) cf_debug_end();
    } else if (elf32_image) {
        rc = cf_elf32_hosted_write(binary, runtime);
        if (rc == 0) chmod(binary, 0755);
        if (CF_DEBUG) cf_debug_end();
    } else if (elf_image) {
        rc = cf_arm64_write_elf_executable(binary);
        if (rc == 0) chmod(binary, 0755);
        if (CF_DEBUG) cf_debug_end();
    } else if (x64_shared_image) {
        const char *ident = strrchr(output, '/');
        ident = ident ? ident + 1 : output;
        if (!ident[0]) ident = "a.out";
        rc = cf_x64_write_macho_dylib(binary, ident, output);
        if (rc == 0) chmod(binary, 0755);
        if (CF_DEBUG) cf_debug_end();
    } else if (elf_x64 || x64_image) {
        const char *ident = strrchr(output, '/');
        ident = ident ? ident + 1 : output;
        if (!ident[0]) ident = "a.out";
        CfDwarf dw;
        CfDwarf *debug = CF_DEBUG ? &dw : NULL;
        if (debug) cf_dwarf_build(debug, 0);
        rc = elf_x64 ? cf_x64_write_elf_executable(binary, debug)
                     : cf_macho_x64_write(binary, ident, debug);
        if (debug) cf_dwarf_free(debug);
        if (rc == 0) chmod(binary, 0755);
        if (CF_DEBUG) cf_debug_end();
    } else if (macho_image || shared_image) {
        const char *ident = strrchr(output, '/');
        ident = ident ? ident + 1 : output;
        if (!ident[0]) ident = "a.out";
        rc = shared_image ? (cf_arm64_write_macho_dylib(binary, ident, output) ? 0 : 1)
                          : (cf_arm64_write_macho_executable(binary, ident) ? 0 : 1);
        if (rc == 0) chmod(binary, 0755);
        if (CF_DEBUG) cf_debug_end();
    } else if (object) {
        rc = 0;
        if (debug_path) {
            /* Preserve the relocatable file's section and symbol layout for
             * consumers that need to relocate the companion independently. */
            char dir[PATH_MAX], companion[PATH_MAX + 16];
            stage_output(debug_path, dir);
            snprintf(companion, sizeof(companion), "%s/debug.o", dir);
            rc = write_standalone_object(companion);
            cf_debug_end();
            if (!rc) rc = write_standalone_object(binary);
            rc = publish_output(rc, companion, debug_path);
            unlink(companion);
            rmdir(dir);
        } else {
            rc = write_standalone_object(binary);
            if (CF_DEBUG) cf_debug_end();
        }
    } else if (internal_core) {
        rc = 0;
        /* x86-64 Wren/C links fuse the CORE C unit into the program translation
         * unit and write the image directly; TypeScript and arm64 links capture
         * program and CORE as separate in-memory objects and merge them here. */
        if ((internal_kind == HOST_OBJ_X64_MACHO || internal_kind == HOST_OBJ_X64_ELF) &&
            (host_lang == CF_LANG_WRENNATIVE || host_lang == CF_LANG_C)) {
#if CF_LEGACY_MICRO
            uint32_t saved_flags = g_cf.cli_flags;
            g_cf.cli_flags = (g_cf.cli_flags & ~(CLI_HOSTED_OBJ | CLI_DEBUG | CLI_GC_FUNCTIONS)) |
                             CLI_HOSTED_EXE;
            rc = compile_core_fused(input, pending ? pending->source : NULL, host_lang);
            if (rc == 0) {
                if (internal_kind == HOST_OBJ_X64_MACHO) {
                    const char *ident = strrchr(output, '/');
                    ident = ident ? ident + 1 : output;
                    if (!ident[0]) ident = "a.out";
                    rc = cf_macho_x64_write(binary, ident, NULL);
                } else {
                    rc = cf_x64_write_elf_executable(binary, NULL);
                }
                if (rc == 0) chmod(binary, 0755);
            }
            g_cf.cli_flags = saved_flags;
#else
            rc = 1;
#endif
        } else {
            void *objects[2];
            int nobj = 0;
            objects[nobj] = internal_host_capture_object(internal_kind);
            if (!objects[nobj]) rc = 1;
            else nobj++;
            /* Snapshot the program's line table before compiling the CORE
             * runtime, whose compilation reuses CF_DEBUG and g_cf.cores. */
            CfDwarf program_dbg;
            cf_dwarf_init(&program_dbg);
            bool program_debug = rc == 0 && CF_DEBUG;
            if (program_debug) {
                cf_dwarf_build(&program_dbg, 0);
                cf_debug_end();
            }
            void *core_obj = NULL;
            if (rc == 0 &&
                capture_core_object(input, pending ? pending->source : NULL, host_lang,
                                    internal_kind, &core_obj) != 0)
                rc = 1;
            if (rc == 0) objects[nobj++] = core_obj;
            if (rc == 0) {
                const char *ident = strrchr(output, '/');
                ident = ident ? ident + 1 : output;
                if (!ident[0]) ident = "a.out";
                rc = internal_host_link_objects(internal_kind, objects, nobj, binary,
                                                ident, false,
                                                program_debug ? &program_dbg : NULL);
            }
            if (program_debug) cf_dwarf_free(&program_dbg);
            for (int i = 0; i < nobj; i++)
                internal_host_release_object(internal_kind, objects[i]);
        }
    } else {
#ifdef __APPLE__
        if (g_os_sel == OS_SEL_LINUX) cf_die(0, "--os=linux only supports -c (object emission) on macOS");
#endif
        char object_buf[PATH_MAX + sizeof("/program.o")];
        char par_rt_path[PATH_MAX + sizeof("/cf_par_rt.c")];
        char *object_path;
        if (pre) {
            object_path = pending->object_path;
        } else {
            snprintf(object_buf, sizeof(object_buf), "%s/program.o", temp_dir);
            object_path = object_buf;
        }
        par_rt_path[0] = '\0';
        char *gc_flag = pre ? pending->gc_flag : native_gc_flag();
        bool want_par = !pre && g_cf.par_threads > 0 && !g_cf.par_unroll;
#ifdef __APPLE__
        bool link_done = false;
#endif
        rc = write_link_object(object_path, pending ? pending->lang : CF_LANG_AUTO);
        if (CF_DEBUG) cf_debug_end();
        char core_object[PATH_MAX + sizeof("/cf_rt_core.o")] = "";
        if (rc == 0 && pending && pending->rt_core)
            rc = write_core_object(pending->source, pending->lang, temp_dir,
                                   core_object, sizeof core_object);
        if (rc == 0 && want_par) {
            snprintf(par_rt_path, sizeof(par_rt_path), "%s/cf_par_rt.c", temp_dir);
            rc = write_par_runtime_c(par_rt_path, g_cf.par_threads);
        }
        if (rc == 0) {
#ifdef __APPLE__
            if (pre) {
                /* The link was started before compilation; feed it the object
                 * path now and wait for it. A CORE unit adds a second object,
                 * so hosted_pending_begin() refuses to start the early link
                 * when one is in play and this branch cannot see core_object. */
                if (pending->link.pid) {
                    rc = wait_native_link(pending->link, object_path, true) ? 0 : 1;
                    link_done = true;
                }
                if (!link_done) rc = link_hosted(pending->args, temp_dir);
            } else
#endif
            {
                char *args[16];
                int n = 0;
                args[n++] = "cc";
                if (par_rt_path[0]) args[n++] = "-O2";
#ifndef __APPLE__
                args[n++] = "-pie";
#endif
                args[n++] = object_path;
#ifdef __APPLE__
                if (host_lang == CF_LANG_SWIFT) {
                    for (unsigned i = 0; i < g_cf.extern_count; i++) {
                        if (strncmp(g_cf.externs[i].name, "objc_", 5)) continue;
                        args[n++] = "-lobjc";
                        args[n++] = "-framework";
                        args[n++] = "Foundation";
                        break;
                    }
                }
#endif
                if (par_rt_path[0]) args[n++] = par_rt_path;
                if (core_object[0]) args[n++] = core_object;
                args[n++] = "-o";
                args[n++] = binary;
                args[n++] = "-lm";
#ifndef __APPLE__
                args[n++] = "-ldl";
#endif
                if (par_rt_path[0]) args[n++] = "-lpthread";
                args[n++] = gc_flag;
                args[n] = NULL;
                rc = link_hosted(args, temp_dir);
            }
        }
#ifdef __APPLE__
        if (pre && pending->link.pid && !link_done)
            (void)wait_native_link(pending->link, object_path, false);
#endif
        if (par_rt_path[0]) unlink(par_rt_path);
        if (core_object[0]) unlink(core_object);
        unlink(object_path);
    }
    free(runtime);
    rc = publish_output(rc, binary, output);
    unlink(binary);
    rmdir(temp_dir);
    return rc;
}

static int link_native(char *const inputs[], int count, const char *output, bool shared, int jobs);

static int run_hosted_file(const char *input, int argc, char **argv, int prog_arg_start) {
    char directory[] = "/tmp/cfabric-run.XXXXXX";
    if (!mkdtemp(directory)) cf_die(0, "cannot create executable staging directory: %s", strerror(errno));
    char binary[sizeof(directory) + sizeof("/program")];
    snprintf(binary, sizeof(binary), "%s/program", directory);
    char *source = (char *)input;
    int result = input_language(input) == CF_LANG_OBJC
        ? link_native(&source, 1, binary, false, 1)
        : write_hosted(input, binary, false, NULL);
    if (!result) {
        size_t count = (size_t)(argc - prog_arg_start);
        char **args = calloc(count + 2, sizeof(*args));
        if (!args) cf_die(0, "cannot allocate program arguments");
        args[0] = (char *)input;
        memcpy(args + 1, argv + prog_arg_start, count * sizeof(*args));
        cf_safe_check_exec(binary);
        pid_t pid;
        int error = posix_spawn(&pid, binary, NULL, NULL, args, environ);
        free(args);
        result = 1;
        if (error) {
            fprintf(stderr, "cfabric: cannot run the linked program: %s\n", strerror(error));
        } else {
            int status;
            pid_t waited;
            do {
                waited = waitpid(pid, &status, 0);
            } while (waited < 0 && errno == EINTR);
            if (waited == pid) {
                if (WIFEXITED(status)) result = WEXITSTATUS(status);
                else if (WIFSIGNALED(status)) result = 128 + WTERMSIG(status);
            }
        }
    }
    unlink(binary);
    rmdir(directory);
    return result;
}

static int compile_objc(const char *source, const char *object) {
#ifndef __APPLE__
    (void)source;
    (void)object;
    cf_die(0, "Objective-C requires a macOS host");
    return 1;
#else
    if (g_cf.target_os != HOST_OS || g_cf.target_arch != HOST_ARCH)
        cf_die(0, "Objective-C requires the native macOS target");
#if CF_FRONTEND_C
    if (g_native_objc) {
        g_cf.cli_flags |= CLI_HOSTED_OBJ;
        if (cf_fabric_init() != 0) cf_die(0, "cannot initialize Objective-C frontend");
        const char *text = cf_load_source(source);
        if (!text) cf_die(0, "%s", g_cf.last_err);
        g_cf.objc_mode = true;
        unsigned saved_defs = g_cf.cli_def_count;
        if (g_objc_arc) add_define("__CF_OBJC_ARC__");
        cf_compile_pipeline(text);
        g_cf.cli_def_count = saved_defs;
        g_cf.objc_mode = false;
        return object ? write_hosted_object(object) : 0;
    }
#else
    if (g_native_objc) cf_die(0, "native Objective-C requires the C frontend");
#endif
    char defs[64][192];
    char **args = calloc(12 + 2 * (g_cf.inc_dir_count + g_cf.cli_def_count), sizeof(*args));
    if (!args) cf_die(0, "cannot allocate Objective-C compiler arguments");
    unsigned n = 0;
    args[n++] = "clang";
    args[n++] = "-x";
    args[n++] = "objective-c";
    if (g_objc_arc) args[n++] = "-fobjc-arc";
    if (g_cf.no_simd) {
        args[n++] = "-fno-vectorize";
        args[n++] = "-fno-slp-vectorize";
    }
    if (g_cf.cli_flags & CLI_DEBUG) args[n++] = "-g";
    for (unsigned i = 0; i < g_cf.inc_dir_count; i++) {
        args[n++] = "-I";
        args[n++] = g_cf.inc_dirs[i];
    }
    for (unsigned i = 0; i < g_cf.cli_def_count; i++) {
        snprintf(defs[i], sizeof(defs[i]), "%s=%s", g_cf.cli_defs_name[i], g_cf.cli_defs_val[i]);
        args[n++] = "-D";
        args[n++] = defs[i];
    }
    if (object) {
        args[n++] = "-c";
        args[n++] = "-o";
        args[n++] = (char *)object;
    } else args[n++] = "-fsyntax-only";
    args[n++] = "--";
    args[n++] = (char *)source;
    int rc = run_cc(args, "compile Objective-C");
    free(args);
    return rc;
#endif
}

static int compile_link_input(const char *source, const char *object, bool parallel,
                              const char *const *group_paths, int group_count) {
    CfLanguage language = input_language(source);
    if (language == CF_LANG_OBJC) return compile_objc(source, object);
    /* A multi-TU build already has a pool. Keep per-object parallelism available
     * when the caller provides an explicit CF_OBJECT_JOBS setting. */
    if (parallel && setenv("CF_OBJECT_JOBS", "1", 0) != 0)
        cf_die(0, "could not configure native link worker");
    g_cf.cli_flags |= CLI_HOSTED_OBJ;
    if (cf_fabric_init() != 0) cf_die(0, "failed to initialize JIT fabric");
    if (g_cf.cli_flags & CLI_DEBUG) cf_debug_begin(source);
#if CF_FRONTEND_VALA
    if (language == CF_LANG_VALA && group_count > 1) {
        vala_compile_files(group_paths, group_count);
        return write_hosted_object(object);
    }
#else
    (void)group_paths;
    (void)group_count;
#endif
#if CF_FRONTEND_SWIFT
    if (language == CF_LANG_SWIFT && group_count > 1) {
        swift_compile_files(group_paths, group_count);
        return write_hosted_object(object);
    }
#endif
#if CF_FRONTEND_V
    if (language == CF_LANG_V) v_set_output_path(object, false, true);
#endif
    const char *text = language == CF_LANG_V ? NULL : cf_load_source(source);
    if (!text && language != CF_LANG_V) {
        fprintf(stderr, "%s\n", g_cf.last_err);
        return 1;
    }
#if CF_FRONTEND_RUST
    configure_rust_frontend();
#endif
#if CF_FRONTEND_PYTHON
    python_set_pkg_graph_path(g_py_pkg_graph);
    python_set_test_mode(g_py_test_mode);
#endif
    cf_frontend_compile(language, text, source);
#if CF_FRONTEND_V
    if (language == CF_LANG_V) {
        if (!write_v_link_manifest(object)) return 1;
        return write_standalone_object(object);
    }
#endif
    return write_link_object(object, language);
}

static pid_t start_link_input(const char *source, const char *object, bool parallel,
                              const char *const *group_paths, int group_count) {
    /* A failed translation unit exits in cf_die. Keep it in a child so the
     * driver can still remove all the staged files. */
    pid_t worker = fork();
    if (worker < 0) {
        fprintf(stderr, "cfabric: cannot start compiler: %s\n", strerror(errno));
        return -1;
    }
    if (worker) return worker;

    _exit(compile_link_input(source, object, parallel, group_paths, group_count));
}

static int link_native(char *const inputs[], int count, const char *output, bool shared, int jobs) {
    check_debug_output(output);
    /* Each worker compiling a shared library input must emit PIC. */
    if (shared) g_cf.cli_flags |= CLI_PIC | CLI_SHARED;
    bool has_input = false;
    for (int i = 0; i < count; i++) {
        if (strncmp(inputs[i], "-l", 2) == 0) has_input = true;
        if (link_option_has_arg(inputs[i])) i++;
        else if (inputs[i][0] != '-') {
            has_input = true;
            if (same_file(inputs[i], output)) cf_die(0, "output '%s' is an input file", output);
        }
    }
    if (!has_input) cf_die(0, "native linking requires an input file");
#if CF_FRONTEND_VALA
    if (g_cf.vala_profile == CF_VALA_PROFILE_GOBJECT && uses_vala_source(inputs, count))
        require_native_package("gobject-2.0");
#endif

    size_t pkg_count;
    char *const *pkg_libs = cf_pkg_config_libs(g_cf.packages, &pkg_count);
    unsigned roots = native_root_count();
    char **args = calloc((size_t)count + pkg_count + roots + 16, sizeof(*args));
    if (!args) cf_die(0, "cannot allocate linker arguments");
    char temp_dir[PATH_MAX], binary[PATH_MAX + 16];
#if CF_FRONTEND_VALA
    const char *destinations[VALA_OUTPUT_COUNT];
    char stages[VALA_OUTPUT_COUNT][PATH_MAX] = {{0}};
    char staged[VALA_OUTPUT_COUNT][PATH_MAX + 16];
    memcpy(destinations, vala_cli.api_output, sizeof(destinations));
    for (unsigned i = 0; i < VALA_OUTPUT_COUNT; i++) {
        if (!destinations[i]) continue;
        if (same_file(output, destinations[i]))
            cf_die(0, "Vala metadata output '%s' conflicts with the library output", destinations[i]);
        for (unsigned j = 0; j < i; j++)
            if (destinations[j] && same_file(destinations[i], destinations[j]))
                cf_die(0, "duplicate Vala metadata output '%s'", destinations[i]);
        for (int j = 0; j < count; j++) {
            if (link_option_has_arg(inputs[j])) { j++; continue; }
            if (inputs[j][0] != '-' && same_file(destinations[i], inputs[j]))
                cf_die(0, "Vala metadata output '%s' is an input file", destinations[i]);
        }
    }
#endif
    stage_output(output, temp_dir);
    snprintf(binary, sizeof(binary), "%s/output", temp_dir);
#if CF_FRONTEND_VALA
    for (unsigned i = 0; i < VALA_OUTPUT_COUNT; i++) {
        if (!destinations[i]) continue;
        stage_output(destinations[i], stages[i]);
        snprintf(staged[i], sizeof(staged[i]), "%.*s/output", PATH_MAX - 1, stages[i]);
        vala_cli.api_output[i] = staged[i];
    }
    vala_cli.library_file = strrchr(output, '/');
    vala_cli.library_file = vala_cli.library_file ? vala_cli.library_file + 1 : output;

#endif
    int first = 0;
    args[first++] = "cc";
    char *gc_flag = native_gc_flag();
    if (gc_flag) args[first++] = gc_flag;
    int root_start = first;
    native_root_flags(args + first, roots);
    first += roots;
    if (shared) {
#ifdef __APPLE__
        args[first++] = "-dynamiclib";
        /* Use the published path for the default dylib install name. */
        args[first++] = "-Xlinker";
        args[first++] = "-final_output";
        args[first++] = "-Xlinker";
        args[first++] = (char *)output;
#else
        args[first++] = "-shared";
#endif
    }
    char par_rt_path[PATH_MAX + sizeof("/cf_par_rt.c")];
    par_rt_path[0] = '\0';
    int rc = 0;
    if (g_cf.par_threads > 0 && !g_cf.par_unroll) {
        snprintf(par_rt_path, sizeof(par_rt_path), "%s/cf_par_rt.c", temp_dir);
        rc = write_par_runtime_c(par_rt_path, g_cf.par_threads);
        if (rc == 0) {
            args[first++] = par_rt_path;
            args[first++] = "-lpthread";
        }
    }
    memcpy(args + first, inputs, (size_t)count * sizeof(*args));
    int arg_end = count + first;
    args[arg_end++] = "-o";
    args[arg_end++] = binary;
    if (pkg_count) memcpy(args + arg_end, pkg_libs, pkg_count * sizeof(*args));
    int link_arg_count = arg_end + (int)pkg_count;
    int source_count = 0, vala_count = 0, first_vala = -1;
    int swift_count = 0, first_swift = -1;
    const char **swift_paths = calloc((size_t)count, sizeof(*swift_paths));
    if (!swift_paths) cf_die(0, "cannot allocate Swift linker inputs");
    bool objc_input = false, ts_input = false;
    bool has_objc = false, has_foundation = false;
    const char **vala_paths = calloc((size_t)count, sizeof(*vala_paths));
    if (!vala_paths) cf_die(0, "cannot allocate Vala linker inputs");
#ifdef __APPLE__
    int source_index = 0;
    bool can_overlap = pkg_count == 0 && g_cf.target_arch != ARCH_S390X;
#endif
    for (int i = 0; i < count && rc == 0; i++) {
#ifdef __APPLE__
        /* Arbitrary pass-through flags can write separate outputs during
         * linking. Leave them to the normal serial path. */
        const char *arg = inputs[i];
        const char stack_flag[] = "-Wl,-stack_size,";
        if (!strcmp(arg, "-Xlinker") ||
            (!strncmp(arg, "-Wl,", 4) &&
             (strncmp(arg, stack_flag, sizeof(stack_flag) - 1) ||
              strchr(arg + sizeof(stack_flag) - 1, ','))))
            can_overlap = false;
#endif
        if (!strcmp(inputs[i], "-lobjc")) has_objc = true;
        if (!strcmp(inputs[i], "-framework") && i + 1 < count && !strcmp(inputs[i + 1], "Foundation"))
            has_foundation = true;
        if (link_option_has_arg(inputs[i])) { i++; continue; }
        if (inputs[i][0] == '-' || is_link_artifact(inputs[i]) ||
            (g_cf.target_os == CF_OS_ZOS && cf_link_is_side_deck(inputs[i]))) continue;
        /* Leave unrecognized linker inputs to the host linker. */
        if (g_language == CF_LANG_AUTO && cf_frontend_extension(inputs[i]) == CF_LANG_AUTO
#if CF_FRONTEND_V
            && !v_is_source_directory(inputs[i])
#endif
        ) continue;
        CfLanguage language = input_language(inputs[i]);
        if (language == CF_LANG_OBJC) objc_input = true;
        if (language == CF_LANG_TS) ts_input = true;
#if defined(__APPLE__) && CF_FRONTEND_V
        if (language == CF_LANG_V) can_overlap = false;
#endif
        if (language == CF_LANG_SWIFT) {
            swift_paths[swift_count++] = inputs[i];
            if (first_swift >= 0) {
                args[i + first] = NULL;
                continue;
            }
            first_swift = i;
        }
        if (language == CF_LANG_VALA) {
            vala_paths[vala_count++] = inputs[i];
            if (first_vala >= 0) {
                args[i + first] = NULL;
                continue;
            }
            first_vala = i;
        }
        char path[PATH_MAX + 32];
        snprintf(path, sizeof(path), "%s/input-%d.o", temp_dir, i);
        char *object = strdup(path);
        if (!object) {
            fprintf(stderr, "cfabric: cannot allocate a temporary object path\n");
            rc = 1;
            break;
        }
        args[i + first] = object;
        source_count++;
#ifdef __APPLE__
        source_index = i + first;
#endif
    }
    /* Mixed Swift builds compile in child processes. Their imports are
     * unknown here, including when a bridge is supplied as a prebuilt .o. */
    if (objc_input || (swift_count && cf_target_darwin())) {
        if (!has_objc) args[link_arg_count++] = "-lobjc";
        if (!has_foundation) {
            args[link_arg_count++] = "-framework";
            args[link_arg_count++] = "Foundation";
        }
    }
    char core_object[PATH_MAX + sizeof("/cf_rt_core.o")] = "";
#if CF_FRONTEND_RUST
    if (rc == 0 && !ts_input && (g_rust_core_link || g_rust_test_mode)) {
        rc = write_core_object(NULL, CF_LANG_RUST, temp_dir, core_object, sizeof core_object);
        if (rc == 0 && core_object[0])
            args[link_arg_count++] = core_object;
    }
#endif
#ifdef __APPLE__
    NativeLink link = {0};
    if (rc == 0 && can_overlap && vala_count <= 1 && swift_count <= 1 && source_count == 1 && !ts_input &&
        !(g_cf.par_threads > 0 && !g_cf.par_unroll))
        link = start_native_link(args, &args[source_index], inputs[source_index - first]);
#endif
    if (jobs < 1) jobs = 1;
    if (jobs > 32) jobs = 32;
    if (jobs > source_count) jobs = source_count;
    const char *action = "compile native link input";
    int active = 0;
    for (int i = 0; i < count && rc == 0; i++) {
        if (!args[i + first] || args[i + first] == inputs[i]) continue;
        const char *const *group = i == first_swift ? swift_paths : vala_paths;
        int n = i == first_swift ? swift_count : i == first_vala ? vala_count : 0;
        if (cf_safe_enabled()) {
            rc = compile_link_input(inputs[i], args[i + first], false, group, n);
            continue;
        }
        pid_t pid = start_link_input(inputs[i], args[i + first], jobs > 1, group, n);
        if (pid < 0) {
            rc = 1;
            break;
        }
        if (++active == jobs) {
            /* A single-input macOS build can also have a linker child. */
            rc = wait_for_tool(jobs == 1 ? pid : -1, action);
            active--;
        }
    }
    while (active-- > 0) rc |= wait_for_tool(-1, action);
    /* Build the TS runtime after the workers finish. Its output-only
     * slab must not be inherited by workers that initialize a JIT slab. */
    if (rc == 0 && ts_input) {
        rc = write_core_object(NULL, CF_LANG_TS, temp_dir, core_object, sizeof core_object);
        if (rc == 0 && core_object[0]) {
            args[link_arg_count++] = core_object;
            args[link_arg_count++] = "-lm";  /* fmod and pow in the TS runtime */
        }
    }
    size_t v_arg_count = 0;
#if CF_FRONTEND_V
    NativeLinkArgs v_args = {0};
    for (int i = 0; i < count && rc == 0; i++) {
        if (!args[i + first] || args[i + first] == inputs[i]) continue;
        if (!read_v_link_manifest(args[i + first], &v_args)) rc = 1;
    }
    v_arg_count = v_args.count;
#endif
    bool linked = false;
#ifdef __APPLE__
    if (link.pid) linked = wait_native_link(link, args[source_index], rc == 0);
#endif
    if (rc == 0 && g_cf.target_arch == ARCH_S390X) {
        rc = cf_link_objects_cli(args + first, count, binary);
    } else if (rc == 0 && !linked && vala_count <= 1 && swift_count <= 1 && !v_arg_count) {
        rc = link_program(args, shared ? "link shared library" : "link executable", temp_dir);
    } else if (rc == 0 && !linked) {
        char **link_args = calloc((size_t)link_arg_count + v_arg_count + 1, sizeof(*link_args));
        if (!link_args) {
            fprintf(stderr, "cfabric: cannot allocate native linker arguments\n");
            rc = 1;
        } else {
            size_t used = 0;
            for (int i = 0; i < arg_end; i++)
                if (args[i]) link_args[used++] = args[i];
#if CF_FRONTEND_V
            if (v_arg_count) memcpy(link_args + used, v_args.data, v_arg_count * sizeof(*link_args));
            used += v_arg_count;
#endif
            for (int i = arg_end; i < link_arg_count; i++)
                if (args[i]) link_args[used++] = args[i];
            rc = link_program(link_args, shared ? "link shared library" : "link executable", temp_dir);
            free(link_args);
        }
    }
    rc = publish_output(rc, binary, output);
#if CF_FRONTEND_VALA
    for (unsigned i = 0; i < VALA_OUTPUT_COUNT; i++) {
        if (!destinations[i]) continue;
        rc = publish_output(rc, staged[i], destinations[i]);
        unlink(staged[i]);
        rmdir(stages[i]);
        vala_cli.api_output[i] = destinations[i];
    }
#endif
    for (int i = 0; i < count; i++) {
        if (!args[i + first] || args[i + first] == inputs[i]) continue;
#if CF_FRONTEND_V
        char manifest[PATH_MAX + 32];
        v_link_manifest_path(args[i + first], manifest);
        unlink(manifest);
#endif
        unlink(args[i + first]);
        free(args[i + first]);
    }
#if CF_FRONTEND_V
    for (size_t i = 0; i < v_args.count; i++) free(v_args.data[i]);
    free(v_args.data);
#endif
    free(swift_paths);
    free(vala_paths);
    unlink(binary);
    if (core_object[0]) unlink(core_object);
    if (par_rt_path[0]) unlink(par_rt_path);
    rmdir(temp_dir);
    for (unsigned i = 0; i < roots; i++) free(args[root_start + i]);
    free(args);
    return rc;
}
#endif

/* Separate compilation: every input is compiled on its own and appended to
 * the JIT slab / data arena, then the recorded cross-TU references are
 * resolved and patched.  This is what turns 80 Doom TUs into one program. */
static int run_link(char **inputs, int n_inputs, int argc, char **argv, int prog_start,
                    const char *out_path, bool shared) {
    int64_t t0 = cf_now_ns();

    if (g_cf.target_os == CF_OS_WINDOWS) {
        if (g_cf.target_arch != ARCH_X64 && g_cf.target_arch != ARCH_ARM64 &&
            g_cf.target_arch != ARCH_X86) {
            fprintf(stderr, "cfabric: Windows supports x86-64, ARM64 and IA-32\n");
            return 1;
        }
    } else if (g_cf.target_os != HOST_OS || g_cf.target_arch != HOST_ARCH ||
               (HOST_ARCH != ARCH_ARM64 && HOST_ARCH != ARCH_X64 && HOST_ARCH != ARCH_RV64)) {
        fprintf(stderr, "cfabric: --link requires a native ARM64, x86-64 or RV64 target\n");
        return 1;
    }
    if (g_cf.cli_flags & (CLI_BARE_METAL | CLI_VERILOG)) {
        fprintf(stderr, "cfabric: --link cannot be combined with --bare-metal/--verilog\n");
        return 1;
    }

    /* Hand the CLI's -I/-D state to the library entry point. */
    char defbuf[64][192];
    const char *defp[64];
    uint32_t n_def = g_cf.cli_def_count;
    for (uint32_t i = 0; i < n_def; i++) {
        snprintf(defbuf[i], sizeof(defbuf[i]), "%s=%s",
                 g_cf.cli_defs_name[i], g_cf.cli_defs_val[i]);
        defp[i] = defbuf[i];
    }

    int emit_only = (g_cf.cli_flags & CLI_EMIT_ONLY) != 0;
    if (cf_link_sources(g_language, (const char *const *)inputs, n_inputs,
                      (const char *const *)g_cf.inc_dirs, (int)g_cf.inc_dir_count,
                      defp, (int)n_def, emit_only) != 0) {
        if (g_cf.last_err[0]) fprintf(stderr, "%s\n", g_cf.last_err);
        return 1;
    }
    g_cf.lib_mode = 0;

    if (cf_safe_getenv("CF_LINK_DUMP")) {
        FILE *df = fopen(cf_safe_getenv("CF_LINK_DUMP"), "wb");
        if (df) { fwrite(g_cf.jit_buf, 1, g_cf.jit_len, df); fclose(df); }
    }
    if (cf_safe_getenv("CF_LINK_TRACE")) {
        fprintf(stderr, "jit_buf=%p data_arena=%p len=%u data=%u\n",
                (void *)g_cf.jit_buf, (void *)g_cf.data_arena,
                g_cf.jit_len, cf_link_data_end());
    }

    int64_t t1 = cf_now_ns();
    if (g_cf.cli_flags & CLI_DUMP_STATS) {
        fprintf(stderr, "[CFabric link] %d TUs | code=%u B | data=%u B | relocs=%u | compile=%.1f us\n",
                n_inputs, cf_link_code_size(), cf_link_data_size(),
                cf_link_relocation_count(), (double)(t1 - t0) / 1000.0);
    }
    if (emit_only) return 0;

    if (g_cf.target_os == CF_OS_WINDOWS)
        return shared ? cf_pe_x64_write_dll(out_path, true)
                      : cf_pe_x64_write(out_path, true);

    void *entry = cf_link_entry();
    if (!entry) {
        fprintf(stderr, "cfabric: linked program has no main()\n");
        return 1;
    }

    char *p_argv[64];
    int pi = 0;
    p_argv[pi++] = (char *)inputs[0];
    for (int i = prog_start; i < argc && pi < 63; i++) p_argv[pi++] = argv[i];
    p_argv[pi] = NULL;

    int (*entry_fn)(int, char **) = (int (*)(int, char **))entry;
    return entry_fn(pi, p_argv);
}

typedef int (*FileLinker)(const char *const *, int, const char *, bool);

static FileLinker select_file_linker(void) {
    if (cf_target_windows()) return NULL;
    if (g_cf.cli_flags & CLI_GC_FUNCTIONS) {
        if (uses_macho_objects())
            cf_die(0, "Mach-O --link does not support --gc-functions; use --exe for a single source");
        return NULL;
    }
    if (g_cf.par_threads > 0 && !g_cf.par_unroll) return NULL;
    if (self_contained_macho_exe()) return cf_arm64_link_files;
    if (self_contained_macho_x64_exe()) return cf_x64_link_macho_files;
    if (self_contained_elf_arm64_exe()) return cf_arm64_link_elf_files;
    if (self_contained_elf_x64_exe()) return cf_x64_link_elf_files;
    if (self_contained_elf_rv64_exe()) return cf_rv64_link_files;
    if (g_cf.target_os == CF_OS_LINUX && g_cf.target_arch == ARCH_X86) return cf_x86_link_elf_files;
    if (self_contained_elf32_exe()) return cf_elf32_hosted_link_files;
    return NULL;
}


int cf_synth_only_pipeline(const char *src);
void cf_batch_apply_define(const char *spec);
void cf_batch_snapshot_all(void);

/* --batch-template (with a dummy/empty TU input): the joined source at
 * the hijack point is the forced-include prefix.  Lex+synth it once
 * (no codegen), snapshot lexer/synth counters, then serve job lines
 * from stdin (TSV: <src> TAB <out> TAB <define...> where each define is
 * NAME or NAME=VAL), forking a child per job.  Children inherit the
 * template state by COW: their TU text/tokens append after the
 * template's, registries are kept (batch_child paths in the lexer and
 * synth reset), and objects must be byte-identical to standalone
 * compiles (the identity gate for this mode). */
static int cf_batch_template_loop(const char *joined_src) {
    if (!g_cf.allow_buffer_growth) {
        fprintf(stderr, "cfabric: --batch-template requires --grow-buffers\n");
        return 1;
    }
    cf_batch_reserve_pp();
    cf_synth_only_pipeline(joined_src);
    cf_batch_snapshot_all();
    /* Read job lines from stdin with raw read() (no stdio FILE held
     * across forks). */
    char *buf = NULL;
    size_t buf_len = 0, buf_cap = 0;
    int failures = 0, jobs = 0;
    for (;;) {
        /* Extract one line. */
        char *nl = buf ? memchr(buf, '\n', buf_len) : NULL;
        if (!nl) {
            char chunk[8192];
            ssize_t got = read(0, chunk, sizeof(chunk));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) break;
            if (buf_len + (size_t)got > buf_cap) {
                size_t nc = (buf_len + (size_t)got) * 2 + 8192;
                char *na = realloc(buf, nc);
                if (!na) { free(buf); return 1; }
                buf = na;
                buf_cap = nc;
            }
            memcpy(buf + buf_len, chunk, (size_t)got);
            buf_len += (size_t)got;
            continue;
        }
        size_t linelen = (size_t)(nl - buf);
        char *line = malloc(linelen + 1);
        if (!line) { free(buf); return 1; }
        memcpy(line, buf, linelen);
        line[linelen] = '\0';
        memmove(buf, nl + 1, buf_len - linelen - 1);
        buf_len -= linelen + 1;
        while (linelen > 0 && (line[linelen - 1] == '\r')) line[--linelen] = '\0';
        if (!linelen) { free(line); continue; }
        char *fields[512];
        int nfields = 0;
        fields[nfields++] = line;
        bool bad = false;
        for (char *q = line; *q; q++) {
            if (*q == '\t') {
                *q = '\0';
                if (nfields >= (int)(sizeof(fields) / sizeof(*fields))) { bad = true; break; }
                fields[nfields++] = q + 1;
            }
        }
        if (bad || nfields < 2) {
            fprintf(stderr, "cfabric: malformed batch-template job line\n");
            failures++;
            free(line);
            continue;
        }
        const char *src = fields[0];
        const char *out = fields[1];
        pid_t pid = fork();
        if (pid < 0) {
            fprintf(stderr, "cfabric: fork failed: %s\n", strerror(errno));
            failures++;
            free(line);
            continue;
        }
        if (pid == 0) {
            close(0);
            g_cf.batch_child = true;
            for (int i = 2; i < nfields; i++)
                cf_batch_apply_define(fields[i]);
            const char *text = cf_load_source(src);
            if (!text) _exit(1);
            /* Fresh compiles count the forced-include lines in TU line
             * numbers (__LINE__, BUG tables); replicate by padding. */
            if (g_cf.batch_forced_lines) {
                size_t tl = strlen(text);
                char *padded = malloc(tl + g_cf.batch_forced_lines + 1);
                if (!padded) _exit(1);
                memset(padded, '\n', g_cf.batch_forced_lines);
                memcpy(padded + g_cf.batch_forced_lines, text, tl + 1);
                text = padded;
            }
            cf_frontend_compile(CF_LANG_C, text, src);
            if (!cf_batch_pp_base_ok()) {
                fprintf(stderr, "cfabric: batch child pp buffer reallocated for %s\n", src);
                _exit(3);
            }
            int rc = write_link_object(out, CF_LANG_C);
            fflush(NULL);
            _exit(rc ? 1 : 0);
        }
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        jobs++;
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fprintf(stderr, "cfabric: batch-template job failed: %s\n", src);
            failures++;
        }
        free(line);
    }
    free(buf);
    fprintf(stderr, "cfabric: batch-template: %d jobs, %d failures\n", jobs, failures);
    return failures ? 1 : 0;
}

static int emit_or_run(const char *input_arg, const char *out_path,
                       int argc, char **argv, int prog_arg_start);

#if CF_FRONTEND_LUA && defined(CF_HOSTED_POSIX)
typedef struct {
    dev_t dev;
    ino_t ino;
} LuaFileId;

static int lua_file_order(const void *a, const void *b) {
    const LuaFileId *x = a, *y = b;
    if (x->dev != y->dev) return x->dev < y->dev ? -1 : 1;
    return (x->ino > y->ino) - (x->ino < y->ino);
}

static int lua_name_order(const void *a, const void *b) {
    return strcasecmp(*(char *const *)a, *(char *const *)b);
}

/* Independent native executables share compiler initialization and scratch
 * space, but each chunk gets its own frontend, IR and link state. */
static int lua_batch(const char *dir, int count, char **paths) {
    struct stat st;
    if (count < 1 || stat(dir, &st) || !S_ISDIR(st.st_mode))
        cf_die(0, "usage: cfabric --lua-batch <existing-directory> <source.lua> ...");
    if (cf_safe_enabled())
        cf_die(0, "--lua-batch does not accept additional options");
    char **outputs = calloc(count, sizeof(*outputs));
    LuaFileId *inputs = calloc(count, sizeof(*inputs));
    char **names = calloc(count, sizeof(*names));
    if (!outputs || !inputs || !names) cf_die(0, "out of memory");
    size_t dir_len = strlen(dir);
    /* Validate names before publishing the first image. An output must
     * never be another input, including a name such as a.lua.lua. */
    for (int i = 0; i < count; i++) {
        const char *name = strrchr(paths[i], '/');
        name = name ? name + 1 : paths[i];
        const char *suffix = strrchr(name, '.');
        if (!suffix || suffix == name || cf_frontend_extension(name) != CF_LANG_LUA)
            cf_die(0, "expected a Lua file, got '%s'", paths[i]);
        if (stat(paths[i], &st) != 0 || !S_ISREG(st.st_mode))
            cf_die(0, "expected a regular file, got '%s'", paths[i]);
        inputs[i] = (LuaFileId){st.st_dev, st.st_ino};
        int len = (int)(suffix - name);
        size_t size = dir_len + len + 2;
        if (size > PATH_MAX) cf_die(0, "output path is too long");
        outputs[i] = malloc(size);
        if (!outputs[i]) cf_die(0, "out of memory");
        snprintf(outputs[i], size, "%s/%.*s", dir, len, name);
        if (cf_frontend_extension(outputs[i]) == CF_LANG_LUA ||
            (len == 1 && name[0] == '.') || (len == 2 && !strncmp(name, "..", 2)))
            cf_die(0, "invalid Lua output name '%s'", outputs[i]);
        names[i] = outputs[i] + dir_len + 1;
    }
    /* Sort only basenames, keeping paths and outputs in command-line order. */
    qsort(names, count, sizeof(*names), lua_name_order);
    for (int i = 1; i < count; i++)
        if (!strcasecmp(names[i - 1], names[i]))
            cf_die(0, "duplicate Lua output '%s/%s'", dir, names[i]);
    free(names);
    qsort(inputs, count, sizeof(*inputs), lua_file_order);
    for (int i = 0; i < count; i++) {
        if (stat(outputs[i], &st)) continue;
        LuaFileId id = {st.st_dev, st.st_ino};
        if (bsearch(&id, inputs, count, sizeof(*inputs), lua_file_order))
            cf_die(0, "output '%s' is an input file", outputs[i]);
    }
    free(inputs);
    if (cf_fabric_init_output() != 0) cf_die(0, "failed to allocate output buffers");
    int rc = 0;
    for (int i = 0; i < count && !rc; i++) {
        g_cf.cli_flags = CLI_HOSTED_EXE;
        const char *source = cf_load_source(paths[i]);
        if (!source) {
            fprintf(stderr, "%s\n", g_cf.last_err);
            rc = 1;
            break;
        }
        HostedPending pending;
        hosted_pending_begin(&pending, paths[i], outputs[i], CF_LANG_LUA, false, false);
        pending.source = source;
        cf_frontend_compile(CF_LANG_LUA, source, paths[i]);
        rc = write_hosted(paths[i], outputs[i], false, &pending);
    }
    for (int i = 0; i < count; i++) free(outputs[i]);
    free(outputs);
    return rc;
}
#endif

static int run_cli(int argc, char **argv);
static int cf_batch_jobs(const char *path, const char *prog);
int cf_synth_only_pipeline(const char *src);
void cf_batch_apply_define(const char *spec);
void cf_batch_snapshot_all(void);

/* Kernel Kbuild identifies the compiler from the first --version line.
 * CFABRIC_GCC_VERSION lets a wrapper script present a GCC-style identity
 * (e.g. "14.2.0") so scripts/cc-version.sh accepts CFabric as GCC. */
static void print_compiler_version(void) {
    const char *fake = cf_safe_getenv("CFABRIC_GCC_VERSION");
    if (fake && *fake)
        printf("gcc (CFabric %s) %s\n", CFABRIC_VERSION, fake);
    else
        printf("cfabric %s (%s)\n", CFABRIC_VERSION, arch_label(HOST_ARCH));
}

extern void cf_rust_set_guest_args(int argc, char **argv);

static int cf_rustc_compat_mode(int argc, char **argv) {
    int print_cfg = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--version") || !strcmp(argv[i], "-V")) {
            printf("rustc 1.96.0 (cfabric %s)\n",
                   CFABRIC_VERSION);
            return 0;
        }
        if (!strcmp(argv[i], "--print") && i + 1 < argc &&
            !strcmp(argv[i + 1], "cfg"))
            print_cfg = 1;
        if (!strcmp(argv[i], "--print=cfg")) print_cfg = 1;
    }
    if (print_cfg) {
#if defined(_WIN32)
        const char *os = "windows", *fam = "windows", *env = "msvc",
                   *vendor = "pc";
#elif defined(__APPLE__)
        const char *os = "macos", *fam = "unix", *env = "", *vendor = "apple";
#else
        const char *os = "linux", *fam = "unix", *env = "gnu",
                   *vendor = "unknown";
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
        const char *arch = "aarch64";
#else
        const char *arch = "x86_64";
#endif
        printf("debug_assertions\npanic=\"unwind\"\ntarget_abi=\"\"\n"
               "target_arch=\"%s\"\ntarget_endian=\"little\"\n"
               "target_env=\"%s\"\ntarget_family=\"%s\"\n"
               "target_os=\"%s\"\ntarget_pointer_width=\"64\"\n"
               "target_vendor=\"%s\"\n%s\n",
               arch, env, fam, os, vendor,
               strcmp(fam, "unix") == 0 ? "unix" : "windows");
        return 0;
    }
    return 1;
}

int main(int argc, char **argv) {
    if (getenv("CFABRIC_AS_RUSTC")) return cf_rustc_compat_mode(argc, argv);
    if (argc >= 3 && !strcmp(argv[1], "--batch-jobs"))
        return cf_batch_jobs(argv[2], argv[0]);
    if (argc == 2) {
        if (!strcmp(argv[1], "lsp")) return cf_lsp_run(argv[0]);
        if (!strcmp(argv[1], "--version")) {
            print_compiler_version();
            return 0;
        }
        if (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
            print_usage();
            return 0;
        }
    }
    return run_cli(argc, argv);
}

static int run_cli(int argc, char **argv) {
    /* Diagnostics are issued per warning (thousands per kernel TU);
     * buffer stderr to avoid a write syscall per line.  Fatal errors
     * still flush via exit(). */
    setvbuf(stderr, NULL, _IOFBF, 65536);
    /* The CLI starts with zero-initialized static state. Avoid faulting in
     * unrelated pages just to clear empty definitions and paths. */
    g_cf.target_arch = HOST_ARCH;
    g_cf.target_os = HOST_OS;
    /* Safety flags must take effect even after the program operand. */
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (arg[0] == '-' && arg[1] == '-' &&
            (!strcmp(arg, "--safe") || !strcmp(arg, "--safe-root") || !strncmp(arg, "--safe-root=", 12))) {
            g_cf.safe_mode = true;
            break;
        }
    }
    g_cf.no_simd = cf_safe_getenv("CF_NO_SIMD") != NULL;
    const char *grow_env = cf_safe_getenv("CF_GROW_BUFFERS");
    if (grow_env && grow_env[0] && strcmp(grow_env, "0") != 0)
        g_cf.allow_buffer_growth = true;

#if CF_FRONTEND_LUA && defined(CF_HOSTED_POSIX)
    if (argc > 1 && !strcmp(argv[1], "--lua-batch")) {
        if (argc < 4) cf_die(0, "usage: cfabric --lua-batch DIR FILE.lua ...");
        return lua_batch(argv[2], argc - 3, argv + 3);
    }
#endif

    uint64_t gpu_args[256];
    int      gpu_nargs = 0;
    unsigned gpu_threads = 1, gpu_blocks = 1;
    const char *input_arg = NULL;
    CfLanguage stdin_language = CF_LANG_AUTO;
    const char *out_path  = NULL;
    int prog_arg_start    = argc;
    enum { MAX_LINK_INPUTS = 512 };
    char *link_inputs[MAX_LINK_INPUTS];
    const char **group_inputs = NULL;
    int group_count = 0;
    char **native_inputs = NULL;
    int   native_count = 0;
    const char *dependency_target = NULL;
    const char *depfile_path = NULL;    /* -Wp,-MMD,<file>: write deps after compiling */
    const char *depfile_target = NULL;  /* -Wp,-MT,<target> */
    const char *forced_includes[16];    /* -include/-imacros files, prepended to the source */
    unsigned forced_include_count = 0;
    /* --batch-template-include files: extra template-prefix headers
     * (stage 2c common-leading-include sharing).  Prepended like forced
     * includes for the template parent, but NOT counted in
     * batch_forced_lines: a fresh compile has no such lines, so TU
     * __LINE__ values must not shift. */
    const char *batch_extra_includes[16];
    unsigned batch_extra_include_count = 0;
    bool batch_template = false;        /* --batch-template: synth prefix, fork per TU */
    bool  dependency_scan = false;
    bool  parse_only = false;
    bool  preprocess_only = false; /* -E/--preprocess-only: write pp text, stop */
    bool  shared = false;
    bool  compile_only = false;
    bool link_mode = false;
    bool print_target = false;
    const char *target_triple = NULL;
    bool cf_linker = false;   /* --linker=cfabric: link native inputs in-process */
    if (needs_native_link(argc, argv, &compile_only, &link_mode)) {
        native_inputs = malloc((size_t)argc * sizeof(*native_inputs));
        if (!native_inputs) cf_die(0, "cannot allocate linker inputs");
    }
    if (compile_only) g_cf.cli_flags |= CLI_HOSTED_OBJ;
    int   link_count = 0;
    int   link_jobs  = 0;   /* 0 = pick a default at link time */
#if CF_FRONTEND_VALA
    bool  posix_package = false;
#endif

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        /* After a TS entry file, options belong to process.argv. */
        if (input_arg && !(g_cf.cli_flags & (CLI_INLINE_CODE | CLI_HOSTED_OBJ)) &&
            input_language(input_arg) == CF_LANG_TS) {
            prog_arg_start = i;
            break;
        }
        if (strcmp(a, "--version") == 0) {
            print_compiler_version();
            return 0;
        }
        if (strcmp(a, "-dumpmachine") == 0) {
            puts(g_cf.target_arch == ARCH_ARM64 ? "aarch64-linux-gnu"
                 : g_cf.target_arch == ARCH_RV64 ? "riscv64-linux-gnu"
                 : "x86_64-linux-gnu");
            return 0;
        }
        if (strcmp(a, "-dumpversion") == 0) {
            puts(CFABRIC_VERSION);
            return 0;
        }
        if (strcmp(a, "--frontend-info") == 0) {
            cf_driver_print_frontend_info(stdout);
            return 0;
        }
        if (cf_driver_parse_option(argc, argv, &i))
            continue;
        if (!strncmp(a, "-print-file-name=", 17) || !strncmp(a, "-print-prog-name=", 17)) {
            /* Nothing is installed under this name; like GCC, echo the
             * requested name back when it cannot be found. */
            puts(a + 17);
            return 0;
        }
        if (strncmp(a, "--rt=", 5) == 0) {
            if (strcmp(a + 5, "synth") == 0) {
                g_cf.cli_flags |= CLI_RT_SYNTH;
                g_cf.cli_flags &= ~CLI_RT_EMBEDDED;
            } else if (strcmp(a + 5, "embedded") == 0) {
                g_cf.cli_flags |= CLI_RT_EMBEDDED;
                g_cf.cli_flags &= ~CLI_RT_SYNTH;
            } else {
                cf_die(0, "--rt expects 'synth' or 'embedded' (got '%s')", a + 5);
            }
            continue;
        }
        if (strcmp(a, "--rt-list") == 0) {
            cf_rt_cap_list(stdout);
            return 0;
        }
        if (link_mode && strcmp(a, "--") == 0) { prog_arg_start = i + 1; break; }
        if (link_mode && (a[0] != '-' || !strcmp(a, "--gc-sections") ||
                          !strncmp(a, "--side-deck=", 12) ||
                          !strncmp(a, "--keep-section=", 15) || !strncmp(a, "--defsym=", 9) ||
                          !strcmp(a, "-nostdlib") || !strncmp(a, "--entry=", 8) || !strcmp(a, "--entry"))) {
            if (link_count >= MAX_LINK_INPUTS) {
                fprintf(stderr, "cfabric: too many input files (max %d)\n", MAX_LINK_INPUTS);
                return 1;
            }
            link_inputs[link_count++] = argv[i];
            if (!strcmp(a, "--entry")) {
                if (i + 1 >= argc || link_count == MAX_LINK_INPUTS) cf_die(0, "--entry requires a symbol");
                link_inputs[link_count++] = argv[++i];
            }
            continue;
        }
        if (input_arg && !(g_cf.cli_flags & CLI_INLINE_CODE) &&
            a[0] != '-' &&
            ((input_language(input_arg) == CF_LANG_VALA && source_suffix(a, ".vala")) ||
             (CF_FRONTEND_SWIFT && input_language(input_arg) == CF_LANG_SWIFT &&
              source_suffix(a, ".swift")))) {
            if (!group_count) {
                group_inputs = calloc((size_t)argc, sizeof(*group_inputs));
                if (!group_inputs) cf_die(0, "cannot allocate source inputs");
                group_inputs[group_count++] = input_arg;
            }
            if (group_count == 256 && input_language(input_arg) == CF_LANG_VALA)
                cf_die(0, "too many source inputs (max 256)");
            group_inputs[group_count++] = a;
            continue;
        }
        if (!strcmp(a, "-o") && (group_count ||
            (input_arg && !(g_cf.cli_flags & CLI_INLINE_CODE) && input_language(input_arg) == CF_LANG_OBJC))) {
            if (i + 1 >= argc) cf_die(0, "-o requires an output path");
            out_path = argv[++i];
            continue;
        }
        if (input_arg != NULL && !(g_cf.cli_flags & CLI_HOSTED_OBJ)) {
            bool group_separator = !(g_cf.cli_flags & CLI_INLINE_CODE) &&
                (input_language(input_arg) == CF_LANG_VALA || input_language(input_arg) == CF_LANG_SWIFT ||
                 input_language(input_arg) == CF_LANG_OBJC) &&
                !strcmp(a, "--");
            prog_arg_start = i + group_separator;
            break;
        }
        /* A source path is never a frontend option. Preserve the program
         * argument boundary and multi-input handling above. */
        if (a[0] != '-') {
            if (native_inputs) native_inputs[native_count++] = argv[i];
            else if (input_arg) cf_die(0, "-c expects a single input");
            else input_arg = a;
            continue;
        }
        if (strcmp(a, "-o") == 0) {
            if (i + 1 >= argc) cf_die(0, "-o requires an output path");
            out_path = argv[++i];
            continue;
        }
        if (strcmp(a, "-e") == 0 && i + 1 < argc) {
            if (input_arg) cf_die(0, "-c expects a single input");
            g_cf.cli_flags |= CLI_INLINE_CODE;
            input_arg = argv[++i];
            continue;
        }
        /* V and checked C honor -O0. Other frontends accept it for compatibility. */
        if (strcmp(a, "-O0") == 0) { g_cf.cli_no_opt = true; continue; }
        if (strcmp(a, "--no-simd") == 0) { g_cf.no_simd = true; continue; }
        if (strcmp(a, "--syscalls") == 0) { g_cf.inline_syscalls = true; continue; }
        if (!strcmp(a, "--no-free") || !strcmp(a, "--nofree")) { g_cf.no_free = true; continue; }
        if (strcmp(a, "--gc-functions") == 0) { g_cf.cli_flags |= CLI_GC_FUNCTIONS; continue; }
        if (strncmp(a, "--keep-function=", 16) == 0) {
            cf_function_gc_add_root(a + 16);
            continue;
        }
        if (strcmp(a, "-O1") == 0 || strcmp(a, "-O2") == 0 || strcmp(a, "-O3") == 0 ||
            strcmp(a, "-Os") == 0 || strcmp(a, "-Og") == 0) {
            g_cf.cli_no_opt = false;
            g_cf.opt_size = strcmp(a, "-Os") == 0;
            continue;
        }
        if (!strcmp(a, "-g")) { g_cf.cli_flags |= CLI_DEBUG; continue; }
        if (!strcmp(a, "-g0")) { g_cf.cli_flags &= ~CLI_DEBUG; debug_path = NULL; cf_debug_set_file_path(NULL); continue; }
        if (!strncmp(a, "--debug-file=", 13)) {
            debug_path = a + 13;
            cf_debug_set_file_path(debug_path);
            if (!*debug_path) cf_die(0, "--debug-file requires a path");
            g_cf.cli_flags |= CLI_DEBUG;
            continue;
        }
        /* Kernel-build driver contract (Kbuild): -ffreestanding/-nostdinc
         * builds compile against the project's own headers only, and
         * -mcmodel=kernel objects are non-PIC relocatables the kernel
         * linker script places at its fixed virtual address. */
        if (strcmp(a, "--batch-template") == 0) { batch_template = true; continue; }
        if (strcmp(a, "--batch-template-include") == 0) {
            if (i + 1 >= argc) cf_die(0, "%s requires a file argument", a);
            if (batch_extra_include_count >= sizeof(batch_extra_includes) / sizeof(batch_extra_includes[0]))
                cf_die(0, "too many --batch-template-include files");
            batch_extra_includes[batch_extra_include_count++] = argv[++i];
            continue;
        }
        if (!strncmp(a, "--batch-template-include=", 25) && a[25]) {
            if (batch_extra_include_count >= sizeof(batch_extra_includes) / sizeof(batch_extra_includes[0]))
                cf_die(0, "too many --batch-template-include files");
            batch_extra_includes[batch_extra_include_count++] = a + 25;
            continue;
        }
        if (strcmp(a, "-nostdinc") == 0) { g_cf.no_stdinc = true; continue; }
        if (strcmp(a, "-funsigned-char") == 0) { g_cf.char_signedness = 1; continue; }
        if (strcmp(a, "-fsigned-char") == 0) { g_cf.char_signedness = -1; continue; }
        if (strcmp(a, "-include") == 0 || strcmp(a, "-imacros") == 0) {
            if (i + 1 >= argc) cf_die(0, "%s requires a file argument", a);
            if (forced_include_count >= sizeof(forced_includes) / sizeof(forced_includes[0]))
                cf_die(0, "too many -include files");
            forced_includes[forced_include_count++] = argv[++i];
            continue;
        }
        if (!strncmp(a, "-include", 8) && a[8]) {
            if (forced_include_count >= sizeof(forced_includes) / sizeof(forced_includes[0]))
                cf_die(0, "too many -include files");
            forced_includes[forced_include_count++] = a + 8;
            continue;
        }
        if (!strncmp(a, "-imacros", 8) && a[8]) {
            if (forced_include_count >= sizeof(forced_includes) / sizeof(forced_includes[0]))
                cf_die(0, "too many -include files");
            forced_includes[forced_include_count++] = a + 8;
            continue;
        }
        if (!strncmp(a, "-mcmodel=", 9)) {
            const char *model = a + 9;
            if (strcmp(model, "kernel") == 0) {
                g_cf.kernel_model = true;
                g_cf.cli_flags &= ~CLI_PIC;
            } else if (strcmp(model, "small") == 0 || strcmp(model, "medium") == 0) {
                /* CFabric's object relocations already assume the small model. */
            } else {
                cf_die(0, "unsupported -mcmodel=%s (only kernel/small/medium)", model);
            }
            continue;
        }
        if (strcmp(a, "-mno-sse") == 0 || strcmp(a, "-mno-sse2") == 0 ||
            strcmp(a, "-mno-mmx") == 0 || !strncmp(a, "-mno-avx", 8)) {
            g_cf.no_sse = true;
            continue;
        }
        if (!strncmp(a, "-mregparm=", 10)) {
            int n = atoi(a + 10);
            if (n < 0 || n > 3) cf_die(0, "unsupported -mregparm=%s (0..3)", a + 10);
            g_cf.regparm = n;
            continue;
        }
        if (!strcmp(a, "-m16")) {
            g_cf.code16gcc = true;
            if (g_cf.target_arch == ARCH_X64) g_cf.target_arch = ARCH_X86;
            continue;
        }
        if (!strncmp(a, "-fstack-protector", 17)) {
            /* No stack-protector codegen exists. Failing here lets Kbuild's
             * cc-option probes drop the flag instead of silently building
             * without the protection the kernel config asked for. */
            cf_die(0, "%s is not implemented (build with CONFIG_CC_STACKPROTECTOR off)", a);
        }
        if (!strncmp(a, "-Wp,", 4)) {
            /* Preprocessor dependency flags (Kbuild): -MMD/-MD name the
             * depfile, -MT the target, -MP adds phony targets (accepted;
             * fixdep supplies its own). Anything else is rejected below
             * as an unsupported option rather than silently dropped. */
            const char *w = a + 4;
            if (!strncmp(w, "-MMD,", 5)) depfile_path = w + 5;
            else if (!strncmp(w, "-MD,", 4)) depfile_path = w + 4;
            else if (!strncmp(w, "-MT,", 4)) depfile_target = w + 4;
            else if (!strcmp(w, "-MP")) { /* phony header targets: fixdep-owned */ }
            else cf_die(0, "unsupported option '%s'", a);
            continue;
        }
        if (is_ignored_option(a)) continue;
#if CF_FRONTEND_CHAPEL
        int consumed = chapel_option(argc, argv, i, &chapel_options);
        if (consumed) { i += consumed - 1; continue; }
#endif
        if (strcmp(a, "-M") == 0) {
            dependency_scan = true;
            g_cf.cli_flags |= CLI_HOSTED_OBJ;
            continue;
        }
        if (strcmp(a, "-MT") == 0) {
            if (i + 1 >= argc) cf_die(0, "-MT requires a dependency target");
            dependency_target = argv[++i];
            continue;
        }
        if (strcmp(a, "--grow-buffers") == 0) { g_cf.allow_buffer_growth = true; g_grow_buffers_explicit = true; continue; }
        if (strncmp(a, "-x", 2) == 0) {
            if (!a[2]) {
                if (i + 1 >= argc || argv[i + 1][0] == '-') cf_die(0, "-x requires a language");
                i++;
            }
            /* Keep extension detection for files. A stream has no suffix. */
            stdin_language = cf_frontend_parse(a[2] ? a + 2 : argv[i]);
            continue;
        }
        if ((compile_only || dependency_scan) && !native_inputs && is_link_option(a)) {
            if (link_option_has_arg(a) && ++i >= argc) cf_die(0, "%s requires an argument", a);
            continue;
        }
        if (strcmp(a, "--link") == 0) { link_mode = true; continue; }
        if (strcmp(a, "--linker=cfabric") == 0) {
            cf_linker = true; g_linker_force_system = false; continue;
        }
        if (strcmp(a, "--linker=system")  == 0) {
            cf_linker = false; g_linker_force_system = true; continue;
        }
        if (strcmp(a, "--jobs") == 0) {
            if (i + 1 >= argc) cf_die(0, "--jobs requires a worker count");
            link_jobs = atoi(argv[++i]);
            continue;
        }
        if (strncmp(a, "--jobs=", 7) == 0) {
            link_jobs = atoi(a + 7);
            continue;
        }
        if (strcmp(a, "--netlist") == 0)    { g_cf.cli_flags |= CLI_DUMP_NETLIST; continue; }
        if (strcmp(a, "--heatmap") == 0)    { g_cf.cli_flags |= CLI_HEATMAP;      continue; }
        if (strncmp(a, "--timing=", 9) == 0) {
            cf_set_timing_unit(atof(a + 9));
            g_cf.cli_flags |= CLI_TIMING;
            continue;
        }
        if (strncmp(a, "--profile-gen=", 14) == 0) {
            snprintf(g_cf_pgo_gen_path, sizeof(g_cf_pgo_gen_path), "%s", a + 14);
            continue;
        }
        if (strncmp(a, "--profile-use=", 14) == 0) {
            snprintf(g_cf_pgo_use_path, sizeof(g_cf_pgo_use_path), "%s", a + 14);
            continue;
        }
        if (strcmp(a, "--disasm") == 0)     { g_cf.cli_flags |= CLI_DUMP_DISASM;  continue; }
        if (strcmp(a, "--stats") == 0)      { g_cf.cli_flags |= CLI_DUMP_STATS;   continue; }
        if (strcmp(a, "--size-report") == 0) { g_cf.size_report = true;           continue; }
        if (strcmp(a, "--checked") == 0)    { g_cf.cli_flags |= CLI_CHECKED;      continue; }
        if (strcmp(a, "--safe") == 0)       { g_cf.safe_mode = true;              continue; }
        if (!strcmp(a, "--safe-root") || !strncmp(a, "--safe-root=", 12)) {
            const char *root = a[11] == '=' ? a + 12 : ((i + 1 < argc) ? argv[++i] : NULL);
            if (!root || !*root) cf_die(0, "--safe-root requires a directory");
            if (g_safe_root_count >= 64) cf_die(0, "too many --safe-root directories (max 64)");
            g_safe_roots[g_safe_root_count++] = root;
            continue;
        }
        if (strcmp(a, "--overflow-checks") == 0) { g_cf.cli_flags |= CLI_OVERFLOW; continue; }
        if (strcmp(a, "--tforth-unsafe") == 0) { g_cf.cli_flags |= CLI_TFORTH_UNSAFE; continue; }
        if (strcmp(a, "--tforth-direct") == 0) { g_cf.cli_flags |= CLI_TFORTH_DIRECT; continue; }
        if (strcmp(a, "--opt-bin") == 0 && i + 1 < argc) {
            if (cf_safe_enabled()) cf_die(0, "--safe: --opt-bin is unavailable");
            const char *in_bin = argv[++i];
            const char *out_bin = in_bin;
            for (int j = i + 1; j + 1 < argc; j++) {
                if (strcmp(argv[j], "-o") == 0) { out_bin = argv[j + 1]; break; }
            }
            return cf_binopt_file(in_bin, out_bin, 1, NULL);
        }
        if (!strcmp(a, "--parse-only")) { parse_only = true; continue; }
        if (!strcmp(a, "--preprocess-only") || !strcmp(a, "-E")) {
            preprocess_only = true;
            continue;
        }
        /* gcc -E presentation flags: cfabric's pp output carries no line
         * markers and keeps comments stripped, so -P/-C are accepted for
         * driver compatibility (kernel lds.S preprocessing passes both). */
        if (!strcmp(a, "-P") || !strcmp(a, "-C")) continue;
        if (!strcmp(a, "-U") && i + 1 < argc) {
            if (g_cf.cli_undef_count < 64) {
                snprintf(g_cf.cli_undefs[g_cf.cli_undef_count],
                         sizeof(g_cf.cli_undefs[0]), "%s", argv[++i]);
                g_cf.cli_undef_count++;
            } else
                i++;
            continue;
        }
        if (!strncmp(a, "-U", 2) && a[2]) {
            if (g_cf.cli_undef_count < 64) {
                snprintf(g_cf.cli_undefs[g_cf.cli_undef_count],
                         sizeof(g_cf.cli_undefs[0]), "%s", a + 2);
                g_cf.cli_undef_count++;
            }
            continue;
        }
        if (strcmp(a, "--emit-only") == 0)  { g_cf.cli_flags |= CLI_EMIT_ONLY;    continue; }
        if (!strcmp(a, "--pkg") || !strncmp(a, "--pkg=", 6)) {
            if (cf_safe_enabled()) cf_die(0, "--safe: --pkg is unavailable");
            const char *name = a[5] == '=' ? a + 6 : (i + 1 < argc ? argv[++i] : "");
#if CF_FRONTEND_VALA
            if (!strcmp(name, "posix")) {
                posix_package = true;
                continue;
            }
#endif
            if (!g_cf.packages) g_cf.packages = cf_pkg_config_new();
            cf_pkg_config_add(g_cf.packages, name);
            continue;
        }
        if (!strcmp(a, "--build-py-ext") || !strcmp(a, "--py-build-ext")) {
            g_py_build_ext = 1;
            continue;
        }
        if (!strcmp(a, "--py-export") || !strncmp(a, "--py-export=", 12)) {
            const char *value = a[11] == '=' ? a + 12 : (i + 1 < argc ? argv[++i] : "");
            if (!*value) cf_die(0, "--py-export requires a comma-separated function list");
            g_py_ext_export = value;
            continue;
        }
#if CF_FRONTEND_RUST
        if (!strcmp(a, "--crate-graph") || !strncmp(a, "--crate-graph=", 14)) {
            const char *value = a[13] == '=' ? a + 14 : (i + 1 < argc ? argv[++i] : "");
            if (!*value) cf_die(0, "--crate-graph requires a path");
            g_rust_crate_graph = value;
            continue;
        }
        if (!strcmp(a, "--cfg") || !strncmp(a, "--cfg=", 6)) {
            const char *value = a[5] == '=' ? a + 6 : (i + 1 < argc ? argv[++i] : "");
            if (!*value) cf_die(0, "--cfg requires a name[=value]");
            if (g_rust_cfg_count < sizeof(g_rust_cfg_specs) / sizeof(g_rust_cfg_specs[0]))
                g_rust_cfg_specs[g_rust_cfg_count++] = value;
            continue;
        }
        if (!strcmp(a, "--rust-test")) {
            g_rust_test_mode = 1;
            continue;
        }
        if (!strcmp(a, "--rust-core")) {
            g_rust_core_link = 1;
            continue;
        }
        if (!strcmp(a, "--rust-part") || !strncmp(a, "--rust-part=", 12)) {
            const char *value = a[11] == '=' ? a + 12 : (i + 1 < argc ? argv[++i] : "");
            int index = 0, count = 0;
            if (sscanf(value, "%d/%d", &index, &count) != 2 ||
                count < 1 || index < 0 || index >= count)
                cf_die(0, "--rust-part requires INDEX/COUNT with 0 <= INDEX < COUNT");
            g_rust_part_index = index;
            g_rust_part_count = count;
            continue;
        }
        if (!strcmp(a, "--rust-part-out") ||
            !strncmp(a, "--rust-part-out=", 16)) {
            const char *value = a[15] == '='
                                    ? a + 16
                                    : (i + 1 < argc ? argv[++i] : "");
            if (!*value)
                cf_die(0, "--rust-part-out requires a path");
            if (g_rust_batch_out_count >= CF_RUST_BATCH_MAX)
                cf_die(0, "too many --rust-part-out paths");
            g_rust_batch_outs[g_rust_batch_out_count++] = value;
            continue;
        }
        if (!strcmp(a, "--rust-crate-out") ||
            !strncmp(a, "--rust-crate-out=", 17)) {
            const char *value = a[16] == '='
                                    ? a + 17
                                    : (i + 1 < argc ? argv[++i] : "");
            const char *eq = strchr(value, '=');
            if (!eq || eq == value || !eq[1])
                cf_die(0, "--rust-crate-out requires CRATE=PATH");
            if (g_rust_crate_batch_count >= CF_RUST_CRATE_BATCH_MAX)
                cf_die(0, "too many --rust-crate-out entries");
            size_t clen = (size_t)(eq - value);
            char *cname = (char *)malloc(clen + 1);
            if (!cname) cf_die(0, "out of memory");
            memcpy(cname, value, clen);
            cname[clen] = '\0';
            g_rust_crate_batch_names[g_rust_crate_batch_count] = cname;
            g_rust_crate_batch_outs[g_rust_crate_batch_count] = eq + 1;
            g_rust_crate_batch_count++;
            continue;
        }
        if (!strcmp(a, "--rust-jobs") || !strncmp(a, "--rust-jobs=", 12)) {
            const char *value = a[11] == '=' ? a + 12 : (i + 1 < argc ? argv[++i] : "");
            g_rust_crate_batch_jobs = atoi(value);
            continue;
        }
#endif
#if CF_FRONTEND_PYTHON
        if (!strcmp(a, "--py-pkg-graph") || !strncmp(a, "--py-pkg-graph=", 15)) {
            const char *value = a[14] == '=' ? a + 15 : (i + 1 < argc ? argv[++i] : "");
            if (!*value) cf_die(0, "--py-pkg-graph requires a path");
            g_py_pkg_graph = value;
            continue;
        }
        if (!strcmp(a, "--py-test")) {
            g_py_test_mode = 1;
            continue;
        }
        if (!strcmp(a, "--py-hybrid")) {
            g_py_hybrid_mode = 1;
            continue;
        }
        if (!strcmp(a, "--py-jit-all")) {
            g_py_jit_all = 1;
            continue;
        }
        if (!strcmp(a, "--py-jit-stats")) {
            g_py_jit_stats = 1;
            continue;
        }
        if (!strcmp(a, "--py-jit-stats-json")) {
            g_py_jit_stats = 1;
            g_py_jit_stats_json = 1;
            continue;
        }
        if (!strcmp(a, "--py-jit-allowlist") || !strncmp(a, "--py-jit-allowlist=", 19)) {
            const char *value = a[18] == '=' ? a + 19 : (i + 1 < argc ? argv[++i] : "");
            if (!*value) cf_die(0, "--py-jit-allowlist requires a comma-separated module list");
            g_py_jit_allowlist = value;
            continue;
        }
        if (!strcmp(a, "--py-site-packages") || !strncmp(a, "--py-site-packages=", 19)) {
            const char *value = a[18] == '=' ? a + 19 : (i + 1 < argc ? argv[++i] : "");
            if (!*value) cf_die(0, "--py-site-packages requires a directory");
            g_py_site_packages = value;
            continue;
        }
        if (!strcmp(a, "--py-jit-threshold") || !strncmp(a, "--py-jit-threshold=", 19)) {
            const char *value = a[18] == '=' ? a + 19 : (i + 1 < argc ? argv[++i] : "");
            if (!*value) cf_die(0, "--py-jit-threshold requires an integer");
            g_py_jit_threshold = atoi(value);
            continue;
        }
#endif
        CfFrontendOption frontend_option = cf_frontend_option(argc, argv, &i);
        if (frontend_option == CF_FRONTEND_EXIT) {
            free(native_inputs);
            return 0;
        }
        if (frontend_option == CF_FRONTEND_HANDLED) continue;
        if (!strcmp(a, "-fobjc-arc") || !strcmp(a, "-fno-objc-arc")) {
            g_objc_arc = !strcmp(a, "-fobjc-arc");
            continue;
        }
        if (!strncmp(a, "--objc-compiler=", 16)) {
            if (!strcmp(a + 16, "cfabric")) g_native_objc = true;
            else if (!strcmp(a + 16, "clang")) g_native_objc = false;
            else cf_die(0, "expected --objc-compiler=clang or cfabric");
            continue;
        }
        if (strncmp(a, "--lang=", 7) == 0) {
            g_language = cf_frontend_parse(a + 7);
            if (g_language == CF_LANG_AUTO && strcmp(a + 7, "auto") != 0)
                cf_die(0, "unknown --lang=%s", a + 7);
            continue;
        }
#if CF_LEGACY_MICRO
        if (!strcmp(a, "-ea") || !strcmp(a, "-enableassertions")) { g_cf.java_assertions = true; continue; }
        if (!strcmp(a, "-da") || !strcmp(a, "-disableassertions")) { g_cf.java_assertions = false; continue; }
#endif
        if (strcmp(a, "--verilog") == 0)          { g_cf.cli_flags |= CLI_VERILOG;          continue; }
        if (strcmp(a, "--verilog-comb-div") == 0) { g_cf.cli_flags |= CLI_VERILOG_COMB_DIV; continue; }
        if (strcmp(a, "--verilog-stream") == 0)   { g_cf.cli_flags |= CLI_VERILOG_STREAM;   continue; }
        if (strcmp(a, "--tb") == 0)               { g_verilog_tb = true;                    continue; }
        if (strcmp(a, "--lean") == 0)             { g_cf.lean_output = true;                continue; }
        if (strcmp(a, "--lean-check") == 0)       { g_cf.lean_check = true; g_cf.lean_output = true; continue; }
        if (strcmp(a, "--lean-force") == 0)       { g_cf.lean_force = true;                 continue; }
        if (strcmp(a, "--bare-metal") == 0) { g_cf.cli_flags |= CLI_BARE_METAL;   continue; }
        if (strcmp(a, "--exe") == 0)        { g_cf.cli_flags |= CLI_HOSTED_EXE;  continue; }
        if (strcmp(a, "-c") == 0)           { g_cf.cli_flags |= CLI_HOSTED_OBJ;  continue; }
        if (strcmp(a, "-fPIC") == 0 || strcmp(a, "-fpic") == 0 ||
            strcmp(a, "-fPIE") == 0 || strcmp(a, "-fpie") == 0) {
            g_cf.cli_flags |= CLI_PIC; /* PIE and PIC share the object model */
            continue;
        }
        if (strcmp(a, "-mtls-dialect=desc") == 0) { g_cf.tls_desc = true; continue; }
        if (strcmp(a, "-mtls-dialect=gnu") == 0)  { g_cf.tls_desc = false; continue; }
        if (strcmp(a, "-mtls-dialect=gnu2") == 0) { g_cf.tls_desc = true; continue; }
        if (strncmp(a, "-std=", 5) == 0) {
            const char *s = a + 5;
            if (strcmp(s, "gnu89") == 0) {
                /* Kernel boot code asks for gnu89; CFabric's GNU extensions
                 * are always on, so the C99 dialect is the closest match. */
                g_cf.c_std = 99;
            } else if (strcmp(s, "c99") == 0 || strcmp(s, "gnu99") == 0 || strcmp(s, "iso9899:1999") == 0) {
                g_cf.c_std = 99;
            } else if (strcmp(s, "c11") == 0 || strcmp(s, "gnu11") == 0 || strcmp(s, "iso9899:2011") == 0) {
                g_cf.c_std = 11;
            } else if (strcmp(s, "c17") == 0 || strcmp(s, "c18") == 0 ||
                       strcmp(s, "gnu17") == 0 || strcmp(s, "gnu18") == 0 ||
                       strcmp(s, "iso9899:2017") == 0 || strcmp(s, "iso9899:2018") == 0) {
                g_cf.c_std = 17;
            } else if (strcmp(s, "c23") == 0 || strcmp(s, "c2x") == 0 ||
                       strcmp(s, "gnu23") == 0 || strcmp(s, "gnu2x") == 0 ||
                       strcmp(s, "iso9899:2024") == 0) {
                g_cf.c_std = 23;
            } else {
                cf_die(0, "unsupported C standard '%s'", a);
            }
            continue;
        }
        if (is_shared_option(a)) {
            shared = true;
            if (!link_mode) {
                if (!native_inputs) native_inputs = malloc((size_t)argc * sizeof(*native_inputs));
                if (!native_inputs) cf_die(0, "cannot allocate linker inputs");
            }
            continue;
        }
        if (strcmp(a, "--print-target") == 0) { print_target = true; continue; }
        if (strcmp(a, "--arch=arm64") == 0 || strcmp(a, "--arch=aarch64") == 0) {
            g_cf.target_arch = ARCH_ARM64; continue;
        }
        if (strcmp(a, "--arch=x64") == 0 || strcmp(a, "--arch=x86_64") == 0 || strcmp(a, "--arch=x86-64") == 0) {
            g_cf.target_arch = ARCH_X64; continue;
        }
        if (strcmp(a, "--arch=i686") == 0 || strcmp(a, "--arch=i386") == 0 ||
            strcmp(a, "--arch=x86") == 0 || strcmp(a, "--arch=ia32") == 0) {
            g_cf.target_arch = ARCH_X86;
            if (g_cf.target_cpu == CF_CPU_DEFAULT)
                g_cf.target_cpu = strcmp(a, "--arch=i686") == 0 ? CF_CPU_X86_I686 : CF_CPU_X86_I386;
            continue;
        }
        if (strcmp(a, "--cpu=386") == 0 || strcmp(a, "--cpu=80386") == 0) {
            g_cf.target_cpu = CF_CPU_DOS_386; continue;
        }
        if (strcmp(a, "--cpu=8086") == 0 || strcmp(a, "--cpu=i8086") == 0) {
            g_cf.target_cpu = CF_CPU_DOS_8086; continue;
        }
        if (strcmp(a, "--cpu=i686") == 0 || strcmp(a, "--cpu=pentiumpro") == 0) {
            g_cf.target_arch = ARCH_X86; g_cf.target_cpu = CF_CPU_X86_I686; continue;
        }
        if (strncmp(a, "-march=", 7) == 0) {
            const char *m = a + 7;
            if (!strcmp(m, "i386") || !strcmp(m, "i486") || !strcmp(m, "i586")) {
                g_cf.target_arch = ARCH_X86; g_cf.target_cpu = CF_CPU_X86_I386;
            } else if (!strcmp(m, "i686") || !strcmp(m, "pentiumpro")) {
                g_cf.target_arch = ARCH_X86; g_cf.target_cpu = CF_CPU_X86_I686;
            }
            continue;
        }
        if (strcmp(a, "--cpu=i386") == 0) {
            g_cf.target_arch = ARCH_X86; g_cf.target_cpu = CF_CPU_X86_I386; continue;
        }
        if (strcmp(a, "--target=x86_64-windows") == 0 ||
            strcmp(a, "--target=x64-windows") == 0 ||
            strcmp(a, "--target=x86_64-pc-windows-msvc") == 0) {
            g_cf.target_arch = ARCH_X64;
            g_cf.target_os   = CF_OS_WINDOWS;
            continue;
        }
        if (strcmp(a, "--os=windows") == 0 || strcmp(a, "--windows") == 0) {
            g_cf.target_os = CF_OS_WINDOWS; continue;
        }
        if (strcmp(a, "--os=dos") == 0 || strcmp(a, "--os=msdos") == 0) {
            g_cf.target_os = CF_OS_DOS;
            if (g_cf.target_arch != ARCH_X86) g_cf.target_arch = ARCH_X86;
            continue;
        }
        if (strcmp(a, "--arch=i686-dos") == 0 || strcmp(a, "--arch=i386-dos") == 0 ||
            strcmp(a, "--target=i386-dos") == 0 || strcmp(a, "--target=i686-dos") == 0) {
            g_cf.target_arch = ARCH_X86;
            g_cf.target_os = CF_OS_DOS;
            if (g_cf.target_cpu == CF_CPU_DEFAULT)
                g_cf.target_cpu = strcmp(a, "--target=i686-dos") == 0 ||
                                  strcmp(a, "--arch=i686-dos") == 0 ? CF_CPU_X86_I686 : CF_CPU_X86_I386;
            continue;
        }
        if (strcmp(a, "--os=host") == 0) {
            g_cf.target_os = HOST_OS; g_os_sel = OS_SEL_HOST; continue;
        }
        if (strcmp(a, "--os=linux") == 0) {
            g_cf.target_os = CF_OS_LINUX; g_os_sel = OS_SEL_LINUX; continue;
        }
        if (strcmp(a, "--os=macos") == 0) {
            g_cf.target_os = CF_OS_DARWIN; g_os_sel = OS_SEL_MACOS; continue;
        }
        if (strcmp(a, "--os=ios") == 0) {
            g_cf.target_os = CF_OS_DARWIN; g_os_sel = OS_SEL_IOS; continue;
        }
        if (strcmp(a, "--os=freebsd") == 0) {
            g_cf.target_os = CF_OS_FREEBSD; g_os_sel = OS_SEL_FREEBSD; continue;
        }
        if (strcmp(a, "--os=netbsd") == 0) {
            g_cf.target_os = CF_OS_NETBSD; g_os_sel = OS_SEL_NETBSD; continue;
        }
        if (strcmp(a, "--os=openbsd") == 0) {
            g_cf.target_os = CF_OS_OPENBSD; g_os_sel = OS_SEL_OPENBSD; continue;
        }
        if (strcmp(a, "--os=dragonfly") == 0) {
            g_cf.target_os = CF_OS_DRAGONFLY; g_os_sel = OS_SEL_DRAGONFLY; continue;
        }
        if (strcmp(a, "--os=android") == 0) {
            g_cf.target_os = CF_OS_LINUX; g_os_sel = OS_SEL_ANDROID; continue;
        }
        if (!strcmp(a, "--zos")) { apply_target_triple("s390x-zos"); continue; }
        if (!strcmp(a, "--os=zos")) {
            g_cf.target_os = CF_OS_ZOS; g_os_sel = OS_SEL_ZOS; continue;
        }
        if (!strcmp(a, "--arch=loongarch64") || !strcmp(a, "--arch=la64") ||
            !strcmp(a, "--target=loongarch64-bare")) {
            select_arch(ARCH_LOONGARCH64, CF_CPU_DEFAULT);
            if (g_os_sel == OS_SEL_HOST) g_cf.target_os = CF_OS_LINUX;
            continue;
        }
        if (!strncmp(a, "--arch=", 7) && is_s390x_arch(a + 7, strlen(a + 7))) {
            select_arch(ARCH_S390X, CF_CPU_DEFAULT);
            if (g_os_sel == OS_SEL_HOST) {
                g_cf.target_os = CF_OS_LINUX;
                g_os_sel = OS_SEL_LINUX;
            }
            continue;
        }
        if (strcmp(a, "--arch=or1k") == 0 || strcmp(a, "--arch=openrisc") == 0 ||
            strcmp(a, "--target=or1k-bare") == 0) {
            g_cf.target_arch = ARCH_OR1K;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=mips32") == 0 || strcmp(a, "--arch=mips") == 0 ||
            strcmp(a, "--target=mips32-bare") == 0) {
            g_cf.target_arch = ARCH_MIPS32;
            g_cf.mips_le = 0; g_cf.mips1 = 0; g_cf.mips_is_psx = 0; g_cf.mips_is_n64 = 0;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        /* Little-endian MIPS on QEMU's malta board: the CPU test vehicle for
         * the PS1 flavour (same codegen, different image and console). */
        if (strcmp(a, "--target=mipsel-bare") == 0 || strcmp(a, "--arch=mipsel") == 0) {
            g_cf.target_arch = ARCH_MIPS32;
            g_cf.mips_le = 1; g_cf.mips1 = 1; g_cf.mips_is_psx = 0; g_cf.mips_is_n64 = 0;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=ps1") == 0 || strcmp(a, "--arch=psx") == 0 ||
            strcmp(a, "--target=mips-psx") == 0 || strcmp(a, "--target=ps1") == 0) {
            g_cf.target_arch = ARCH_MIPS32;
            g_cf.mips_le = 1; g_cf.mips1 = 1; g_cf.mips_is_psx = 1; g_cf.mips_is_n64 = 0;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=n64") == 0 || strcmp(a, "--target=n64") == 0 ||
            strcmp(a, "--target=mips-n64") == 0) {
            g_cf.target_arch = ARCH_MIPS32;
            g_cf.mips_le = 0; g_cf.mips1 = 1; g_cf.mips_is_psx = 0;
            g_cf.mips_is_n64 = 1;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strncmp(a, "--saturn-ipbin=", 15) == 0) {
            g_cf.saturn_ipbin = a + 15;
            continue;
        }
        if (strncmp(a, "--n64-ipl3=", 11) == 0) {
            g_cf.n64_ipl3 = a + 11;
            continue;
        }
        if (strcmp(a, "--arch=ppc32") == 0 || strcmp(a, "--arch=powerpc") == 0 ||
            strcmp(a, "--arch=powerpc32") == 0 || strcmp(a, "--arch=ppc") == 0 ||
            strcmp(a, "--target=ppc32-bare") == 0) {
            g_cf.target_arch = ARCH_PPC32;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=rv32") == 0 || strcmp(a, "--arch=riscv32") == 0 ||
            strcmp(a, "--target=rv32-bare") == 0) {
            g_cf.target_arch = ARCH_RV32;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=rv64") == 0 || strcmp(a, "--arch=riscv64") == 0 || strcmp(a, "--arch=riscv") == 0) {
            g_cf.target_arch = ARCH_RV64; continue;
        }
        if (strcmp(a, "--arch=xtensa") == 0 || strcmp(a, "--arch=esp32") == 0 ||
            strcmp(a, "--arch=esp32s2") == 0 || strcmp(a, "--arch=esp32s3") == 0) {
            g_cf.target_arch = ARCH_XTENSA; continue;
        }
        if (strcmp(a, "--arch=z80") == 0) {
            g_cf.target_arch = ARCH_Z80;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=gb") == 0 || strcmp(a, "--arch=sm83") == 0) {
            g_cf.target_arch = ARCH_Z80;
            g_cf.z80_is_gb = 1u;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--cpc") == 0 || strcmp(a, "--arch=cpc") == 0 ||
            strcmp(a, "--target=cpc") == 0 ||
            strcmp(a, "--target=cpc464") == 0 || strcmp(a, "--target=cpc664") == 0) {
            g_cf.target_arch = ARCH_Z80;
            g_cf.z80_machine = CF_Z80_MACHINE_CPC;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--msx2") == 0 || strcmp(a, "--arch=msx2") == 0 ||
            strcmp(a, "--target=msx2") == 0) {
            g_cf.target_arch = ARCH_Z80;
            g_cf.z80_machine = CF_Z80_MACHINE_MSX2;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=6502") == 0) {
            g_cf.target_arch = ARCH_6502;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=65816") == 0 || strcmp(a, "--arch=snes") == 0) {
            g_cf.target_arch = ARCH_65816;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=avr") == 0 || strcmp(a, "--target=atmega328p") == 0) {
            g_cf.target_arch = ARCH_AVR;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=6809") == 0 || strcmp(a, "--arch=vectrex") == 0 ||
            strcmp(a, "--target=vectrex") == 0) {
            g_cf.target_arch = ARCH_6809;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=68000") == 0 || strcmp(a, "--arch=m68k") == 0) {
            g_cf.target_arch = ARCH_M68K;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=genesis") == 0 || strcmp(a, "--arch=megadrive") == 0 ||
            strcmp(a, "--target=genesis") == 0 || strcmp(a, "--target=m68k-genesis") == 0) {
            g_cf.target_arch = ARCH_M68K;
            g_cf.m68k_genesis = 1;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=saturn") == 0 || strcmp(a, "--target=saturn") == 0 ||
            strcmp(a, "--target=sh2-saturn") == 0) {
            g_cf.target_arch = ARCH_SH2;
            g_cf.sh2_target = 4;   /* Sega Saturn CD image */
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=sh2") == 0 || strcmp(a, "--arch=sh") == 0 ||
            strcmp(a, "--arch=superh") == 0 || strcmp(a, "--target=sh2-elf") == 0) {
            g_cf.target_arch = ARCH_SH2;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=8086") == 0 || strcmp(a, "--arch=i8086") == 0 ||
            strcmp(a, "--arch=msdos") == 0 || strcmp(a, "--arch=dos16") == 0 ||
            strcmp(a, "--target=i8086-msdos") == 0 || strcmp(a, "--target=msdos") == 0) {
            g_cf.target_arch = ARCH_I8086;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=pdp11") == 0 || strcmp(a, "--arch=pdp") == 0 ||
            strcmp(a, "--arch=pdp-11") == 0 || strcmp(a, "--target=pdp11") == 0 ||
            strcmp(a, "--target=pdp11-bare") == 0) {
            g_cf.target_arch = ARCH_PDP11;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--arch=arm32") == 0 || strcmp(a, "--arch=arm") == 0 ||
            strcmp(a, "--arch=armv7") == 0 || strcmp(a, "--arch=aarch32") == 0 ||
            strcmp(a, "--target=arm32-bare") == 0) {
            g_cf.target_arch = ARCH_ARM32;
            g_cf.cli_flags |= CLI_BARE_METAL;
            continue;
        }
        if (strcmp(a, "--target=wasm") == 0 || strcmp(a, "--target=wasm32") == 0) {
            g_cf.target_arch = ARCH_WASM;
            continue;
        }
        if (strcmp(a, "--target=wasm32-wasi") == 0) {
            g_cf.target_arch = ARCH_WASM;
            g_wasm_wasi = 1;
            continue;
        }
        if (!strcmp(a, "--arch=sbpf") || !strcmp(a, "--target=sbpf-solana")) {
            g_cf.target_arch = ARCH_SBPF;
            g_cf.target_os = CF_OS_SOLANA;
            g_os_sel = OS_SEL_HOST;
            continue;
        }
        if (!strcmp(a, "--arch=bpf") || !strcmp(a, "--arch=ebpf") ||
            !strcmp(a, "--arch=bpfel") || !strcmp(a, "--target=bpfel-linux") ||
            !strcmp(a, "--target=bpf-linux")) {
            g_cf.target_arch = ARCH_BPF;
            g_cf.target_os = CF_OS_LINUX;
            g_os_sel = OS_SEL_LINUX;
            continue;
        }
        if (strncmp(a, "--target=", 9) == 0) {
            target_triple = a + 9;
            apply_target_triple(target_triple);
            continue;
        }
        if (!strcmp(a, "--arch=llvm") || !strcmp(a, "--llvm")) {
            g_cf.target_arch = ARCH_LLVM; continue;
        }
        if (strcmp(a, "--arch=wasm") == 0 || strcmp(a, "--wasm") == 0) {
            g_cf.target_arch = ARCH_WASM; continue;
        }
        if (strcmp(a, "--wasm-wasi") == 0) {
            g_cf.target_arch = ARCH_WASM;
            g_wasm_wasi = 1;
            continue;
        }
        if (strcmp(a, "--wasm-js") == 0) {
            g_wasm_js = 1;
            continue;
        }
        if (strcmp(a, "--jvm") == 0 || strcmp(a, "--arch=jvm") == 0) {
            g_cf.target_arch = ARCH_JVM; continue;
        }
        if (strcmp(a, "--gpu=cuda") == 0 || strcmp(a, "--arch=cuda") == 0) {
            g_cf.target_arch = ARCH_CUDA; continue;
        }
        if (!strncmp(a, "--gpu=gfx103", 12) && a[12] >= '0' && a[12] <= '6' && !a[13]) {
            g_cf.target_arch = ARCH_HIP;
            g_cf.gpu_gfx103x = (uint8_t)(a[12] - '0' + 1);
            continue;
        }
        if (strcmp(a, "--gpu=hip") == 0 || strcmp(a, "--arch=hip") == 0) {
            g_cf.target_arch = ARCH_HIP; continue;
        }
        if (strcmp(a, "--gpu=metal") == 0 || strcmp(a, "--arch=metal") == 0) {
            g_cf.target_arch = ARCH_METAL; continue;
        }
        if (strncmp(a, "--gpu-dump=", 11) == 0) {
            out_path = a + 11;
            g_cf.cli_flags |= CLI_GPU_DUMP;
            continue;
        }
        if (strcmp(a, "--gpu-run") == 0) { g_cf.cli_flags |= CLI_GPU_RUN; continue; }
        if (strcmp(a, "--gpu-persistent-dump") == 0) { g_cf.cli_flags |= CLI_GPU_PERSIST; continue; }
        if (!strcmp(a, "--gpu-tensor-cores") || !strcmp(a, "--gpu-tensor-cores=packed")) {
            g_cf.gpu_tensor_cores = true;
            g_cf.gpu_packed_mma = strchr(a, '=') != NULL;
            continue;
        }
        if (!strncmp(a, "--gpu-sm=", 9)) {
            if (!strcmp(a + 9, "100a")) g_cf.gpu_sm = 100;
            else if (!strcmp(a + 9, "110a")) g_cf.gpu_sm = 110;
            else if (!strcmp(a + 9, "120a")) g_cf.gpu_sm = 120;
            else cf_die(0, "--gpu-sm expects 100a, 110a or 120a");
            continue;
        }
        if (strcmp(a, "--gpu-inline-args") == 0) { g_cf.gpu_inline_args = true; continue; }
        if (strcmp(a, "--gpu-auto-loop") == 0) { g_cf.cli_flags |= CLI_GPU_AUTOLOOP; continue; }
        if (strncmp(a, "--gpu-kernel=", 13) == 0) {
            g_cf.cli_flags |= CLI_GPU_KERNEL;
            cf_gpu_set_kernel_filter(a + 13);
            continue;
        }
        if (strncmp(a, "--gpu-blocks=", 13) == 0) {
            char *end;
            unsigned long count = strtoul(a + 13, &end, 0);
            if (*end || !count || count > 2147483647UL)
                cf_die(0, "invalid --gpu-blocks count");
            gpu_blocks = (unsigned)count;
            continue;
        }
        if (strncmp(a, "--gpu-threads=", 14) == 0) {
            gpu_threads = (unsigned)strtoul(a + 14, NULL, 0);
            if (!gpu_threads) gpu_threads = 1;
            continue;
        }
        if (strncmp(a, "--gpu-arg=", 10) == 0) {
            if (gpu_nargs >= 16) cf_die(0, "at most 16 --gpu-arg values");
            gpu_args[gpu_nargs++] = (uint64_t)strtoll(a + 10, NULL, 0);
            continue;
        }
        if (strcmp(a, "--wasm-names") == 0) {
            g_cf.target_arch = ARCH_WASM;
            g_cf.cli_flags |= CLI_WASM_NAMES;
            continue;
        }
        if (strcmp(a, "--explain-parallel") == 0) {
            g_cf.explain_parallel = true;
            if (!g_cf.par_threads) g_cf.par_threads = cf_hw_threads();
            continue;
        }
        if (strcmp(a, "--parallel") == 0) {
            g_cf.par_threads = cf_hw_threads(); continue;
        }
        if (strncmp(a, "--parallel=", 11) == 0) {
            int n = atoi(a + 11);
            g_cf.par_threads = (n > 0) ? n : 0;
            continue;
        }
        if (strncmp(a, "--par-unroll=", 13) == 0) {
            int n = atoi(a + 13);
            g_cf.par_threads = (n > 0) ? n : 0;
            g_cf.par_unroll  = 1;
            continue;
        }
        if (strcmp(a, "--zbb") == 0 || strcmp(a, "--arch=rv64_zbb") == 0 ||
            strcmp(a, "--arch=rv64-zbb") == 0) {
            g_cf.target_arch = ARCH_RV64;
            g_cf.cli_flags |= CLI_ZBB;
            continue;
        }
        if (strcmp(a, "--density") == 0) {
            g_cf.cli_flags |= CLI_DENSITY;
            continue;
        }
        if (strncmp(a, "-I", 2) == 0) {
            const char *dir = (a[2] != '\0') ? (a + 2) : ((i + 1 < argc) ? argv[++i] : NULL);
            if (dir) cf_add_include_dir(dir);
            continue;
        }
        if (strncmp(a, "-D", 2) == 0) {
            const char *def = (a[2] != '\0') ? (a + 2) : ((i + 1 < argc) ? argv[++i] : NULL);
            add_define(def);
            continue;
        }
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            print_usage();
            free(native_inputs);
            return 0;
        }
        if (native_inputs) {
            if (a[0] == '-' && !is_link_option(a)) cf_die(0, "unsupported link option '%s'", a);
            native_inputs[native_count++] = argv[i];
            if (link_option_has_arg(a)) {
                if (i + 1 >= argc) cf_die(0, "%s requires an argument", a);
                native_inputs[native_count++] = argv[++i];
            }
            continue;
        }
        if ((g_cf.cli_flags & CLI_HOSTED_OBJ) && a[0] == '-' && a[1]) cf_die(0, "unsupported option '%s'", a);
        if (input_arg) cf_die(0, "-c expects a single input");
        input_arg = a;
    }

    {
        CfStage stop_stage;
        if (cf_driver_effective_stop_stage(&stop_stage) &&
            stop_stage != CF_STAGE_EMIT)
            g_cf.cli_flags |= CLI_EMIT_ONLY;
    }
    /* The triple parser stops at the first OS token, including "apple"
     * in apple-ios and "linux" in linux-android. */
    if (g_os_sel == OS_SEL_ANDROID || g_os_sel == OS_SEL_IOS ||
        (target_triple && (strstr(target_triple, "-android") || strstr(target_triple, "-ios") ||
                           strstr(target_triple, "x32") || strstr(target_triple, "ilp32"))))
        g_cf.inline_syscalls = false;
#if (!defined(__linux__) || defined(__ANDROID__)) && !defined(__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__)
    if (g_os_sel == OS_SEL_HOST) g_cf.inline_syscalls = false;
#endif
#if CF_FRONTEND_V
    static const char *const platform_names[] = {
        [OS_SEL_LINUX] = "linux", [OS_SEL_MACOS] = "macos", [OS_SEL_IOS] = "ios",
        [OS_SEL_FREEBSD] = "freebsd", [OS_SEL_NETBSD] = "netbsd", [OS_SEL_OPENBSD] = "openbsd",
        [OS_SEL_ANDROID] = "android", [OS_SEL_DRAGONFLY] = "dragonfly",
        [OS_SEL_ZOS] = "zos",
    };
    g_cf.target_platform = cf_target_dos32() ? "msdos" :
                           cf_target_windows() ? "windows" : platform_names[g_os_sel];
#endif
    if (g_cf.target_os == CF_OS_DOS && g_cf.target_arch != ARCH_X86)
        cf_die(0, "MS-DOS 32-bit target requires IA-32 (use --target=i386-dos)");
    if (g_cf.target_os == CF_OS_ZOS && g_cf.target_arch != ARCH_S390X)
        cf_die(0, "z/OS requires s390x (use --target=s390x-zos)");
    if (g_cf.target_arch == ARCH_LOONGARCH64) {
        if (g_cf.target_os != CF_OS_LINUX || link_mode || native_inputs || shared ||
            g_cf.par_threads || (g_cf.cli_flags & (CLI_PIC | CLI_DEBUG)) ||
            (g_cf.cli_flags & CLI_HOSTED) == CLI_HOSTED)
            cf_die(0, "LoongArch64 accepts one source for bare-metal, Linux or -c ELF output");
        g_cf.la_linux = g_os_sel == OS_SEL_LINUX || (g_cf.cli_flags & CLI_HOSTED);
        /* Both executable formats use the direct image writer. */
        if (g_cf.cli_flags & CLI_HOSTED_OBJ) g_cf.cli_flags &= ~CLI_BARE_METAL;
        else g_cf.cli_flags = (g_cf.cli_flags & ~CLI_HOSTED_EXE) | CLI_BARE_METAL;
    }
    if (g_cf.target_arch == ARCH_S390X &&
        !((g_cf.target_os == CF_OS_LINUX && g_os_sel == OS_SEL_LINUX) ||
          (g_cf.target_os == CF_OS_ZOS && g_os_sel == OS_SEL_ZOS)))
        cf_die(0, "s390x supports Linux and experimental z/OS ELF output");
    bool solana = g_cf.target_arch == ARCH_SBPF;
    bool bpf = solana || g_cf.target_arch == ARCH_BPF;
    if (bpf) {
        if (g_cf.target_os != (solana ? CF_OS_SOLANA : CF_OS_LINUX) || link_mode || native_inputs || shared ||
            g_cf.par_threads || g_cf.par_unroll || g_cf.lean_output ||
            (g_cf.cli_flags & (CLI_HOSTED_EXE | CLI_BARE_METAL | CLI_VERILOG | CLI_DUMP_DISASM | CLI_DEBUG)))
            cf_die(0, "bpf: expected one freestanding source and ELF object output");
        if (solana && (g_cf.cli_flags & CLI_HOSTED_OBJ))
            cf_die(0, "sbpf: emits a complete program, omit -c");
        g_cf.cli_flags &= ~CLI_HOSTED_OBJ;
    }
    if (print_target) {
        if (target_triple && g_cf.target_os == CF_OS_NONE) printf("target=%s\n", target_triple);
        else printf("target=%s-%s\n", cf_mips_le() ? "mipsel" : target_arch_name(g_cf.target_arch),
               g_cf.target_arch == ARCH_LOONGARCH64 && !g_cf.la_linux ? "bare" : target_os_name(g_cf.target_os));
        free(native_inputs);
        return 0;
    }
    /* A redirected regular file or a pipe can supply the sole translation
     * unit. An interactive invocation still shows usage unless given '-'. */
    if (!input_arg && !native_inputs && !link_mode) {
        struct stat st;
        if (fstat(STDIN_FILENO, &st) == 0 && (S_ISFIFO(st.st_mode) || S_ISREG(st.st_mode)))
            input_arg = "-";
    }
    bool stdin_source = input_arg && !(g_cf.cli_flags & CLI_INLINE_CODE) && !strcmp(input_arg, "-");
    if (stdin_source && g_language == CF_LANG_AUTO) g_language = stdin_language;
    if (g_cf.gpu_gfx103x && (g_cf.target_arch != ARCH_HIP ||
        (g_cf.cli_flags & (CLI_GPU_RUN | CLI_GPU_PERSIST | CLI_OVERFLOW)) ||
        !(g_cf.cli_flags & CLI_GPU_AUTOLOOP)))
        cf_die(0, "native gfx103x requires standalone --gpu-auto-loop without overflow instrumentation");
    if (g_cf.gpu_sm && g_cf.target_arch != ARCH_CUDA)
        cf_die(0, "--gpu-sm requires --gpu=cuda");
    if (g_cf.gpu_inline_args && (g_cf.target_arch != ARCH_CUDA ||
        (g_cf.cli_flags & (CLI_GPU_RUN | CLI_GPU_PERSIST))))
        cf_die(0, "--gpu-inline-args requires standalone --gpu=cuda source emission");
    if (gpu_blocks != 1 && g_cf.target_arch != ARCH_CUDA)
        cf_die(0, "--gpu-blocks requires --gpu=cuda");
    bool gpu_mode = (g_cf.target_arch == ARCH_CUDA || g_cf.target_arch == ARCH_HIP ||
                     g_cf.target_arch == ARCH_METAL);
    if (g_cf.safe_mode) {
        if (g_grow_buffers_explicit)
            cf_die(0, "--safe: --grow-buffers is not available in safe mode");
        g_cf.allow_buffer_growth = false;   /* env opt-in is ignored too */
        if (g_linker_force_system)
            cf_die(0, "--safe: --linker=system is not available in safe mode");
        if (g_py_build_ext)
            cf_die(0, "--safe: --build-py-ext needs a host compiler and is not available in safe mode");
        if (g_py_hybrid_mode || g_py_test_mode || g_rust_test_mode)
            cf_die(0, "--safe: hybrid/test execution modes are not available in safe mode");
        if (g_cf.lean_check)
            cf_die(0, "--safe: --lean-check runs a host tool and is not available in safe mode");
        if (g_cf.cli_flags & CLI_GPU_RUN)
            cf_die(0, "--safe: --gpu-run executes on the host and is not available in safe mode");
        if (g_cf.cli_flags & CLI_TFORTH_UNSAFE)
            cf_die(0, "--safe: --tforth-unsafe is not available in safe mode");
        if (g_cf.packages)
            cf_die(0, "--safe: --pkg loads package libraries and is not available in safe mode");
#if CF_FRONTEND_VALA
        if (posix_package)
            cf_die(0, "--safe: --pkg posix is not available in safe mode");
        if (vala_cli.c_header_count)
            cf_die(0, "--safe: --vala-c-header needs a host compiler and is not available in safe mode");
#endif
        if (native_inputs)
            cf_die(0, "--safe: linking prebuilt objects is not supported; compile sources instead");
        if (input_arg && input_language(input_arg) == CF_LANG_WRENVM)
            cf_die(0, "--safe: --lang=wrenvm runs on the host VM and is not available in safe mode");
        bool emitted = out_path || (g_cf.cli_flags & CLI_HOSTED) ||
                       (g_cf.cli_flags & CLI_EMIT_ONLY) ||
                       (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL)) ||
                       shared || g_cf.lean_output || dependency_scan || gpu_mode ||
                       g_cf.target_arch == ARCH_LLVM || g_cf.target_arch == ARCH_WASM ||
                       g_cf.target_arch == ARCH_JVM;
        if (!emitted)
            cf_die(0, "--safe: refusing to run the compiled program; "
                      "pass -o, -c, --emit-only, --verilog or another output mode");
        if (link_mode && !out_path && !(g_cf.cli_flags & CLI_EMIT_ONLY))
            cf_die(0, "--safe: --link needs -o or --emit-only so nothing is executed");
        bool trailing_rtl_path = (g_cf.cli_flags & CLI_VERILOG) && !out_path &&
                                 prog_arg_start == argc - 2 && prog_arg_start >= 0 &&
                                 !strcmp(argv[prog_arg_start], "-o");
        if (trailing_rtl_path) out_path = argv[prog_arg_start + 1];
        if (prog_arg_start < argc && !trailing_rtl_path)
            cf_die(0, "--safe: program arguments are not accepted; safe mode never runs the program");
        for (int r = 0; r < g_safe_root_count; r++) cf_safe_add_root(g_safe_roots[r]);
        if (input_arg && !(g_cf.cli_flags & CLI_INLINE_CODE)) cf_safe_add_input(input_arg);
        for (int i = 0; i < link_count; i++) cf_safe_add_input(link_inputs[i]);
        for (int i = 0; i < group_count; i++) cf_safe_add_input(group_inputs[i]);
        for (uint32_t i = 0; i < g_cf.inc_dir_count; i++) cf_safe_add_root(g_cf.inc_dirs[i]);
#if CF_FRONTEND_CHAPEL
        for (int i = 0; i < chapel_options.dir_count; i++) cf_safe_add_root(chapel_options.dirs[i]);
        if (chapel_options.profile_path) cf_safe_add_input(chapel_options.profile_path);
#endif
#if CF_FRONTEND_VALA
        for (unsigned i = 0; i < vala_cli.vapidir_count; i++) cf_safe_add_root(vala_cli.vapidir[i]);
        for (unsigned i = 0; i < VALA_OUTPUT_COUNT; i++)
            if (vala_cli.api_output[i]) cf_safe_check_output(vala_cli.api_output[i]);
#endif
#if CF_FRONTEND_PYTHON
        if (g_py_site_packages) cf_safe_add_root(g_py_site_packages);
        if (g_py_pkg_graph) cf_safe_add_input(g_py_pkg_graph);
#endif
#if CF_FRONTEND_RUST
        if (g_rust_crate_graph) cf_safe_add_input(g_rust_crate_graph);
#endif
        if (g_cf_pgo_use_path[0]) cf_safe_add_input(g_cf_pgo_use_path);
        if (g_cf.n64_ipl3) cf_safe_add_input(g_cf.n64_ipl3);
        if (g_cf.saturn_ipbin) cf_safe_add_input(g_cf.saturn_ipbin);
        if (g_cf.dos_preload[0]) cf_safe_add_input(g_cf.dos_preload);
        if (out_path) cf_safe_check_output(out_path);
        if (debug_path) cf_safe_check_output(debug_path);
    }
#if CF_FRONTEND_VALA
    vala_cli_prepare_api(shared && uses_vala_source(native_inputs, native_count));
#endif
    if ((g_cf.cli_flags & CLI_OVERFLOW) && !cf_target_checks_overflow())
        cf_die(0, "--overflow-checks requires ARM64, x86-64, RV64 or wasm");
    if (g_cf.cli_flags & CLI_CHECKED) {
        if (!CF_FRONTEND_CHECKED_C) cf_die(0, "checked C was disabled at build time");
        g_cf.no_opt = g_cf.cli_no_opt;
        bool native_arch = g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64;
        bool trailing_rtl_path = (g_cf.cli_flags & CLI_VERILOG) && !out_path &&
                                 prog_arg_start == argc - 2 && prog_arg_start >= 0 &&
                                 !strcmp(argv[prog_arg_start], "-o");
        if (dependency_scan || link_mode || native_inputs || g_cf.par_threads || g_cf.par_unroll ||
            (g_cf.cli_flags & (CLI_HOSTED_EXE | CLI_BARE_METAL)) || !native_arch ||
            g_cf.target_os != HOST_OS ||
            (prog_arg_start < argc && !trailing_rtl_path) ||
            (!(g_cf.cli_flags & (CLI_VERILOG | CLI_HOSTED_OBJ)) &&
             (!(g_cf.cli_flags & CLI_EMIT_ONLY) || out_path)))
            cf_die(0, "--checked requires --emit-only, native ARM64 -c, or --verilog on a single C input");
    }
    if (g_cf.target_os == CF_OS_WINDOWS) {
        if (g_cf.target_arch != ARCH_X64 && g_cf.target_arch != ARCH_ARM64 &&
            g_cf.target_arch != ARCH_X86)
            cf_die(0, "Windows supports x86-64, ARM64 and IA-32");
        if (g_cf.par_threads > 0)
            cf_die(0, "--parallel is not available for the Windows target yet");
        bool win_dll_src = shared && native_inputs && native_count == 1 && !link_mode &&
                           !(g_cf.cli_flags & (CLI_HOSTED_OBJ | CLI_INLINE_CODE | CLI_EMIT_ONLY)) &&
                           input_language(native_inputs[0]) == CF_LANG_C;
        if (!preprocess_only && (shared || native_inputs) && !win_dll_src &&
            !(link_mode && shared))
            cf_die(0, "Windows DLL/shared-library output requires one C source or --link");
        if (g_cf.cli_flags & (CLI_BARE_METAL | CLI_VERILOG) ||
            g_cf.target_arch == ARCH_WASM || g_cf.target_arch == ARCH_CUDA ||
            g_cf.target_arch == ARCH_HIP || g_cf.target_arch == ARCH_METAL ||
            g_cf.target_arch == ARCH_XTENSA)
            cf_die(0, "Windows x64 is a hosted PE/COFF target; --bare-metal/--verilog/--wasm/GPU are not available");
    }
    if (gpu_mode) {
        if (link_mode || native_inputs)
            cf_die(0, "GPU targets cannot be combined with native linking or --link");
        if (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL | CLI_HOSTED))
            cf_die(0, "GPU targets cannot be combined with --verilog, --bare-metal, -c or --exe");
        if (g_cf.par_threads > 0)
            cf_die(0, "GPU targets replace --parallel; remove it");
        if (out_path) g_cf.cli_flags |= CLI_GPU_DUMP;
    }
    if (g_cf.lean_output) {
        if (link_mode || native_inputs || gpu_mode || shared ||
            (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL | CLI_HOSTED | CLI_SHARED)))
            cf_die(0, "--lean cannot be combined with --link, --verilog, GPU, -c/--exe, --bare-metal or shared output");
        if (g_cf.target_arch != HOST_ARCH)
            cf_die(0, "--lean currently requires the host target");
    }

    /* ARM32 and RV32 default to bare-metal from --arch=...; -c asks for an
     * object. */
    if ((elf32_arch() || g_cf.target_arch == ARCH_S390X) &&
        ((g_cf.cli_flags & CLI_HOSTED) || shared))
        g_cf.cli_flags &= ~CLI_BARE_METAL;
    /* The PS1 and N64 have exactly one output format each: a bare-metal
     * PS-X EXE and a cartridge ROM. */
    if ((cf_target_psx() || cf_target_n64() || cf_target_genesis()) &&
        !(g_cf.cli_flags & CLI_BARE_METAL))
        cf_die(0, "%s output is a bare-metal image; -c, --exe, --link and shared output are not supported",
               cf_target_psx() ? "PlayStation 1 (PS-X EXE)" :
               cf_target_n64() ? "Nintendo 64 (cartridge ROM)" : "Sega Genesis (cartridge ROM)");
    if (g_cf.target_os == CF_OS_DOS) {
        if (g_cf.target_arch != ARCH_X86)
            cf_die(0, "MS-DOS target requires --arch=i686 (IA-32 protected mode)");
        g_cf.cli_flags |= CLI_BARE_METAL;
    }
    bool s390x_link = g_cf.target_arch == ARCH_S390X && (link_mode || native_inputs);
    if (s390x_link) {
        if (g_cf.cli_flags & CLI_DEBUG)
            cf_die(0, "s390x static linking does not support -g");
        if (g_linker_force_system || shared || g_cf.par_threads || (g_cf.cli_flags &
            (CLI_HOSTED_OBJ | CLI_VERILOG | CLI_INLINE_CODE | CLI_EMIT_ONLY)))
            cf_die(0, "s390x linking requires static ELF output with the built-in linker");
        g_cf.cli_flags &= ~CLI_BARE_METAL;
    } else if (g_cf.target_os == CF_OS_ZOS && !(g_cf.cli_flags & CLI_HOSTED_OBJ) && !parse_only)
        cf_die(0, "use -c for a z/OS ELF object or --link for an experimental static ELF image");
    bool special_output = bpf || gpu_mode || g_cf.target_arch == ARCH_WASM ||
                          g_cf.target_arch == ARCH_LLVM ||
                          g_cf.target_arch == ARCH_JVM || g_cf.lean_output ||
                          (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL));
    if (parse_only) {
#if CF_FRONTEND_TS
        bool inlined = (g_cf.cli_flags & CLI_INLINE_CODE) != 0;
        if (!input_arg || link_mode || native_inputs || special_output || out_path || group_count ||
            (g_cf.cli_flags & (CLI_HOSTED | CLI_EMIT_ONLY)) || (inlined && prog_arg_start < argc))
            cf_die(0, "--parse-only expects TypeScript inputs without output or link options");
        /* Ordinarily everything after the first input goes to the program.
         * Here each argument is an independent translation unit. */
        const char *input = input_arg;
        for (;;) {
            if (input_language(input) != CF_LANG_TS || (!inlined && input[0] == '-' && input[1]))
                cf_die(0, "--parse-only requires TypeScript input");
            const char *text = inlined ? input : cf_load_source(input);
            if (!text) {
                fprintf(stderr, "%s\n", g_cf.last_err);
                return 1;
            }
            ts_parse_file(text, inlined ? NULL : !strcmp(input, "-") ? "<stdin>" : input);
            if (prog_arg_start == argc) break;
            input = argv[prog_arg_start++];
        }
        return 0;
#else
        cf_die(0, "--parse-only requires the TypeScript frontend");
#endif
    }
    if (preprocess_only) {
        /* Intercept before hosted/link dispatch (a .lds.S input would
         * otherwise be routed to the assembler/link path). */
        bool inlined_pp = (g_cf.cli_flags & CLI_INLINE_CODE) != 0;
        g_cf.allow_buffer_growth = !cf_safe_enabled();
        /* A lone .S/.lds.S input is classified as a native link input, so
         * it lands in native_inputs[] rather than input_arg. */
        const char *pp_input = input_arg;
        if (!pp_input && native_inputs && native_count == 1) pp_input = native_inputs[0];
        if (!pp_input ||
            (inlined_pp && prog_arg_start < argc) ||
            (!inlined_pp && prog_arg_start < argc && argv[prog_arg_start][0] != '-'))
            cf_die(0, "--preprocess-only expects a single input file");
        /* gcc defines __ASSEMBLER__ when preprocessing assembly inputs;
         * kernel headers guard C-only content on it. */
        {
            size_t pl = strlen(pp_input);
            if (pl >= 2 && pp_input[pl - 1] == 'S') add_define("__ASSEMBLER__");
            else if (pl >= 2 && pp_input[pl - 1] == 's' && pl >= 2 &&
                     pp_input[pl - 2] == '.')
                add_define("__ASSEMBLER__");
        }
        const char *pp_source = inlined_pp ? pp_input : cf_load_source(pp_input);
        if (!pp_source) {
            fprintf(stderr, "%s\n", g_cf.last_err);
            return 1;
        }
        if (forced_include_count) {
            size_t cap = strlen(pp_source) + 1;
            for (unsigned i = 0; i < forced_include_count; i++)
                cap += strlen(forced_includes[i]) + 16;
            char *joined = malloc(cap);
            if (!joined) cf_die(0, "out of memory");
            joined[0] = '\0';
            for (unsigned i = 0; i < forced_include_count; i++) {
                strcat(joined, "#include \"");
                strcat(joined, forced_includes[i]);
                strcat(joined, "\"\n");
            }
            strcat(joined, pp_source);
            pp_source = joined;
        }
        g_cf.pp_only_no_tokens = true;
        cf_lex_and_preprocess(pp_source, true);
        const char *text = g_cf.pp_buf ? g_cf.pp_buf : "";
        if (out_path) {
            FILE *of = fopen(out_path, "wb");
            if (!of) cf_die(0, "cannot open '%s' for writing", out_path);
            fputs(text, of);
            if (fclose(of) != 0) cf_die(0, "cannot write '%s'", out_path);
        } else {
            fputs(text, stdout);
        }
        return 0;
    }
    if (g_cf.target_arch == ARCH_LLVM &&
        (link_mode || native_inputs || g_cf.par_threads || g_cf.par_unroll ||
         (g_cf.cli_flags & (CLI_HOSTED | CLI_BARE_METAL | CLI_VERILOG | CLI_DUMP_DISASM))))
        cf_die(0, "--arch=llvm emits a single .ll module and cannot be combined with "
                  "--link, -c, --exe, --bare-metal, --verilog, --parallel or --disasm");
    if (g_cf.target_arch == ARCH_JVM &&
        (link_mode || native_inputs ||
         (g_cf.cli_flags & (CLI_HOSTED | CLI_BARE_METAL | CLI_VERILOG))))
        cf_die(0, "--jvm emits a single class file; it cannot be combined with "
                  "--link, -c, --exe, --bare-metal or --verilog");
#if CF_FRONTEND_VALA
    size_t checked_packages;
    char *const *checked_requests = cf_pkg_config_requests(g_cf.packages, &checked_packages);
    bool checked_package_set = !checked_packages ||
        (checked_packages == 1 && !strcmp(checked_requests[0], "gio-2.0"));
    if ((g_cf.cli_flags & CLI_CHECKED_VIEWS) &&
        (dependency_scan || link_mode || native_inputs || group_count || special_output || !checked_package_set ||
         g_cf.par_threads || g_cf.par_unroll || g_cf.target_os != HOST_OS ||
         (g_cf.target_arch != HOST_ARCH && !(g_cf.cli_flags & CLI_EMIT_ONLY)) ||
         (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64) ||
         (g_cf.cli_flags & (CLI_CHECKED | CLI_HOSTED)) || out_path))
        cf_die(0, "--checked-views requires a single Vala source in native JIT or --emit-only mode");
#endif
    if ((g_cf.cli_flags & CLI_DENSITY) && (gpu_mode || (g_cf.cli_flags & CLI_VERILOG) || g_cf.lean_output))
        cf_die(0, "--density is not meaningful for GPU, Verilog or Lean output");
    /* The Xtensa backend currently emits a bare-metal image only; there is no
     * hosted/object path and no in-process execution on a non-Xtensa host. */
    if (g_cf.target_arch == ARCH_XTENSA && (g_cf.cli_flags & CLI_HOSTED_OBJ))
        cf_die(0, "Xtensa supports whole-program ELF builds only");
    if (g_cf.target_arch == ARCH_XTENSA && !(g_cf.cli_flags & CLI_BARE_METAL))
        cf_die(0, "Xtensa requires --bare-metal -o <output.elf> (ESP32 image)");
    if (elf32_arch() && !(g_cf.cli_flags & (CLI_BARE_METAL | CLI_HOSTED_OBJ)) &&
        !(g_cf.target_os == CF_OS_LINUX && ((g_cf.cli_flags & CLI_HOSTED_EXE) || link_mode || shared)))
        cf_die(0, "%s requires --bare-metal -o <output.elf>, --exe, or -c -o <output.o>",
               arch_label(g_cf.target_arch));
    /* IA-32 is available as a bare-metal Multiboot image or (-c) as an
     * ELF32 relocatable object; there is no in-process IA-32 JIT. */
    if (g_cf.target_arch == ARCH_X86 && !cf_linker && !cf_target_windows() && !link_mode &&
        !(g_cf.cli_flags & (CLI_BARE_METAL | CLI_HOSTED_OBJ | CLI_HOSTED_EXE)) &&
        !(g_cf.target_os == CF_OS_LINUX))
        cf_die(0, "IA-32 requires --bare-metal -o <output.elf>, --exe, or -c -o <output.o>");
    /* 8086 is a real-mode MS-DOS .COM target; there is no hosted path. */
    if (g_cf.target_arch == ARCH_I8086 && !(g_cf.cli_flags & CLI_BARE_METAL))
        cf_die(0, "8086 requires -o <output.com> (MS-DOS real-mode image)");
    if (g_cf.target_arch == ARCH_I8086 && g_cf.par_threads > 0)
        cf_die(0, "--parallel is not available for the 8086 target");
    if (g_cf.target_arch == ARCH_AVR &&
        (!(g_cf.cli_flags & CLI_BARE_METAL) || (g_cf.cli_flags & CLI_HOSTED) ||
         g_cf.par_threads > 0))
        cf_die(0, "AVR requires single-threaded bare-metal output");
    if (g_cf.target_arch == ARCH_PDP11 && g_cf.par_threads > 0)
        cf_die(0, "--parallel is not available for the PDP-11 target");
    if (g_cf.target_arch == ARCH_PDP11 && !out_path)
        cf_die(0, "PDP-11 requires -o <output.bin|output.lda|output.sav>");
    if (g_cf.target_arch == ARCH_PDP11)
        g_cf.pdp11_rt11 = (out_path != NULL &&
                           (path_ends_with(out_path, ".sav") ||
                            path_ends_with(out_path, ".SAV"))) ? 1u : 0u;
    if (g_cf.target_arch == ARCH_6502) {
        g_cf.m6502_target = 0u;
        g_cf.m6502_code_base = 0x0810u;
        g_cf.m6502_stack_top = 0x9FFFu;
        if (out_path) {
            size_t olen = strlen(out_path);
            if (olen >= 4 && strcmp(out_path + olen - 4, ".prg") == 0) {
                g_cf.m6502_target = 1u;
                g_cf.m6502_code_base = 0x081Du;
                g_cf.m6502_stack_top = 0x9FFFu;
            } else if (olen >= 3 && strcmp(out_path + olen - 3, ".a2") == 0) {
                g_cf.m6502_target = 2u;
                g_cf.m6502_code_base = 0x0810u;
                g_cf.m6502_stack_top = 0x95FFu;
            } else if ((olen >= 3 && strcmp(out_path + olen - 3, ".a1") == 0) ||
                       (olen >= 4 && strcmp(out_path + olen - 4, ".mon") == 0)) {
                g_cf.m6502_target = 3u;
                g_cf.m6502_code_base = 0x0310u;
                g_cf.m6502_stack_top = 0x7FFFu;
            } else if (olen >= 4 && strcmp(out_path + olen - 4, ".ssd") == 0) {
                /* BBC Micro: 64-byte startup stub at $1900, code at $1940,
                 * stack below the Mode 5 screen at $5800. */
                g_cf.m6502_target = 4u;
                g_cf.m6502_code_base = 0x19A0u; /* 160-byte stub at 0x1900 */
                g_cf.m6502_stack_top = 0x57FFu;
            } else if (olen >= 4 && strcmp(out_path + olen - 4, ".xex") == 0) {
                /* Atari 800: 32-byte startup stub, code at $2000, stack at the
                 * top of 48K RAM (OS ROM starts at $D800). */
                g_cf.m6502_target = 5u;
                g_cf.m6502_code_base = 0x2000u; /* 32-byte stub at 0x1FE0 */
                g_cf.m6502_stack_top = 0xCFFFu;
            } else if (olen >= 4 && strcmp(out_path + olen - 4, ".nes") == 0) {
                /* NES: 32-byte stub at $8000, code at $8020, software stack at
                 * the top of the 2K CPU RAM. */
                g_cf.m6502_target = 6u;
                g_cf.m6502_code_base = 0x8020u;
                g_cf.m6502_stack_top = 0x07FFu;
            }
        }
    }
    if (g_cf.target_arch == ARCH_65816) {
        /* SNES: 32-byte stub at $8000, code at $8020, software stack at the
         * top of the 8K WRAM mirror. */
        g_cf.m6502_target = 0u;
        g_cf.m6502_code_base = 0x8020u;
        g_cf.m6502_stack_top = 0x1FFFu;
        if (out_path && path_ends_with(out_path, ".sfc")) g_cf.m6502_target = 7u;
    }
    if (g_cf.target_arch == ARCH_SH2) {
        if (out_path && path_ends_with(out_path, ".ss")) g_cf.sh2_target = 3u;
        if (out_path && path_ends_with(out_path, ".iso")) g_cf.sh2_target = 4u;
        if (out_path && path_ends_with(out_path, ".elf")) g_cf.sh2_target = 0u;
        if (g_cf.sh2_target == 3u) {
            /* ROM cartridge: the IP is loaded at 0x06010000 and its AIP at
             * 0x06011000 is the program. */
            g_cf.sh2_code_base = 0x06011000u + CF_SH2_SATURN_STUB_LEN;
        } else if (g_cf.sh2_target == 4u) {
            /* Disc: the program runs from the AIP at 0x06003000; the first
             * ISO file is a stub that jumps back to it. */
            g_cf.sh2_code_base = 0x06003000u + CF_SH2_SATURN_STUB_LEN;
        } else {
            g_cf.sh2_code_base = 0x00010000u + CF_SH2_ELF_STUB_LEN;  /* QEMU sh4 */
        }
    }
    if (g_cf.target_arch == ARCH_M68K) {
        g_cf.m68k_target = 0u;
        g_cf.m68k_code_base = 0x00001000u;
        if (g_cf.m68k_genesis) {
            /* Sega Genesis: the image is copied into 64 KB of work RAM. */
            g_cf.m68k_target = 3u;
            g_cf.m68k_code_base = 0x00FF0000u;
        } else if (out_path) {
            size_t olen = strlen(out_path);
            if ((olen >= 4 && strcmp(out_path + olen - 4, ".prg") == 0) ||
                (olen >= 4 && strcmp(out_path + olen - 4, ".tos") == 0)) {
                g_cf.m68k_target = 1u;
                g_cf.m68k_code_base = 0x00000000u; /* relocatable / PC-relative GEMDOS TEXT */
            } else if (olen >= 4 && strcmp(out_path + olen - 4, ".adf") == 0) {
                g_cf.m68k_target = 2u;
                g_cf.m68k_code_base = 0x00020000u; /* Chip RAM load address */
            } else if ((olen >= 3 && strcmp(out_path + olen - 3, ".md") == 0) ||
                       (olen >= 4 && strcmp(out_path + olen - 4, ".gen") == 0)) {
                g_cf.m68k_target = 3u;
                g_cf.m68k_genesis = 1u;
                g_cf.m68k_code_base = 0x00FF0000u;
            }
        }
    }
#if CF_FRONTEND_VALA
    bool vala_source = (input_arg && input_language(input_arg) == CF_LANG_VALA) ||
        ((g_cf.cli_flags & CLI_INLINE_CODE) && g_language == CF_LANG_VALA) ||
        uses_vala_source(native_inputs, native_count) || uses_vala_source(link_inputs, link_count);
    if (vala_source) {
        vala_prepare_bindings(posix_package);
    } else if (posix_package) {
        if (!g_cf.packages) g_cf.packages = cf_pkg_config_new();
        cf_pkg_config_add(g_cf.packages, "posix");
    }
#endif
    configure_packages();
    if (dependency_scan && (g_cf.cli_flags & CLI_GC_FUNCTIONS))
        cf_die(0, "--gc-functions requires code generation");
    if (cf_function_gc_root(0) && !(g_cf.cli_flags & CLI_GC_FUNCTIONS))
        cf_die(0, "--keep-function requires --gc-functions");
    if (g_cf.packages && (special_output || g_cf.target_os != HOST_OS || g_cf.target_arch != HOST_ARCH))
        cf_die(0, "--pkg currently requires the native hosted target");
    if (dependency_target && !dependency_scan) cf_die(0, "-MT requires -M");
    if (dependency_scan) {
        if (!input_arg || native_inputs || link_mode || special_output || out_path ||
            (g_cf.cli_flags & (CLI_HOSTED_EXE | CLI_INLINE_CODE | CLI_EMIT_ONLY)))
            cf_die(0, "-M expects a C source and writes dependencies to standard output");
        const char *source = cf_load_source(input_arg);
        if (!source) {
            fprintf(stderr, "%s\n", g_cf.last_err);
            return 1;
        }
#if CF_FRONTEND_C
        if (input_language(input_arg) == CF_LANG_C) {
            if (!cf_write_dependencies(stdout, source, input_arg, dependency_target))
                cf_die(0, "cannot write dependencies");
            return 0;
        }
#endif
        (void)source;
        (void)dependency_target;
        cf_die(0, "-M requires the C frontend");
    }
    if (g_cf.cli_flags & CLI_DEBUG) {
        if (g_cf.cli_flags & CLI_BARE_METAL) {
            switch (g_cf.target_arch) {
            case ARCH_ARM64:
                if (!debug_path) cf_die(0, "raw arm64 kernels require --debug-file=PATH");
                break;
            case ARCH_X64: case ARCH_X86: case ARCH_RV64: case ARCH_RV32: case ARCH_ARM32:
            case ARCH_MIPS32: case ARCH_OR1K: case ARCH_PPC32: case ARCH_XTENSA:
                break;
            default: cf_die(0, "this bare-metal format does not support ELF debug output");
            }
        }
        if (cf_target_windows() ||
            (link_mode && !(self_contained_macho_exe() || self_contained_macho_x64_exe() ||
                            self_contained_elf_arm64_exe() ||
                            self_contained_elf_rv64_exe())) ||
            (cf_linker && native_inputs) ||
            (g_cf.cli_flags & (CLI_VERILOG | CLI_EMIT_ONLY)) ||
            (special_output && !(g_cf.cli_flags & CLI_BARE_METAL)) ||
            (!native_inputs && !out_path && !(g_cf.cli_flags & CLI_HOSTED)))
            cf_die(0, "-g requires ELF or Mach-O file output (-c, --exe, -shared or bare-metal ELF)");
        if (debug_path) {
            if (input_arg && !(g_cf.cli_flags & CLI_INLINE_CODE) && same_file(input_arg, debug_path))
                cf_die(0, "debug output is the input source file");
            for (int i = 0; i < native_count; i++)
                if (same_file(native_inputs[i], debug_path)) cf_die(0, "debug output is a link input");
            for (int i = 0; i < group_count; i++)
                if (same_file(group_inputs[i], debug_path)) cf_die(0, "debug output is a source input");
        }
    }
    /* CF_OBJECT_JOBS also opts x86-64 into serial object-IR batching. */
    if (cf_safe_getenv("CF_OBJECT_JOBS")) g_cf.object_batching = true;
    if (shared && cf_target_windows() &&
        (g_cf.target_arch == ARCH_X64 || g_cf.target_arch == ARCH_ARM64 ||
         g_cf.target_arch == ARCH_X86) &&
        native_inputs && native_count == 1 && !link_mode &&
        !(g_cf.cli_flags & (CLI_HOSTED_OBJ | CLI_INLINE_CODE | CLI_EMIT_ONLY)) &&
        input_language(native_inputs[0]) == CF_LANG_C) {
        input_arg = native_inputs[0];
        free(native_inputs);
        native_inputs = NULL;
        native_count = 0;
        g_windows_dll = true;
        if (!out_path) out_path = "a.dll";
    }
    if (shared && (self_contained_macho_exe() || self_contained_macho_x64_exe() ||
                   self_contained_elf_arm64_exe() || self_contained_elf_x64_exe() ||
                   self_contained_elf_rv64_exe() ||
                   self_contained_elf_x86_exe() || self_contained_elf32_exe()) &&
        native_inputs && native_count == 1 && !is_link_artifact(native_inputs[0]) &&
        !link_mode && !(g_cf.cli_flags & (CLI_HOSTED_OBJ | CLI_INLINE_CODE | CLI_EMIT_ONLY)) &&
        input_language(native_inputs[0]) == CF_LANG_C && !has_package_libs()) {
        input_arg = native_inputs[0];
        free(native_inputs);
        native_inputs = NULL;
        native_count = 0;
        g_self_contained_shared = true;
        g_cf.cli_flags |= CLI_PIC | CLI_SHARED;
        if (!out_path) out_path = "a.out";
    }
    if (s390x_link) {
#ifdef CF_HOSTED_POSIX
        int rc = link_native(link_mode ? link_inputs : native_inputs,
                             link_mode ? link_count : native_count,
                             out_path ? out_path : "a.out", false, link_jobs);
        free(native_inputs);
        return rc;
#else
        cf_die(0, "s390x linking requires a Linux or macOS build host");
#endif
    }
    if (native_inputs) {
        if (link_mode || special_output || (g_cf.cli_flags & (CLI_HOSTED_OBJ | CLI_INLINE_CODE | CLI_EMIT_ONLY)) ||
            (shared && (g_cf.cli_flags & CLI_HOSTED_EXE)))
            cf_die(0, "native linking cannot be combined with another output mode");
        if (cf_linker) {
            int rc = cf_link_objects_cli(native_inputs, native_count, out_path ? out_path : "a.out");
            free(native_inputs);
            return rc;
        }
#ifdef CF_HOSTED_POSIX
        if (!native_link_target()) cf_die(0, "native linking requires the host architecture and object format");
        int rc = link_native(native_inputs, native_count, out_path ? out_path : "a.out", shared, link_jobs);
        free(native_inputs);
        return rc;
#else
        cf_die(0, "native linking is available on Linux and macOS");
#endif
    }
    /* A trailing -o belongs to the program unless an output mode was selected. */
    if (input_arg && !out_path && (special_output || (g_cf.cli_flags & CLI_HOSTED_EXE)) &&
        prog_arg_start == argc - 2 && strcmp(argv[prog_arg_start], "-o") == 0) {
        out_path = argv[prog_arg_start + 1];
        prog_arg_start = argc;
        if (gpu_mode) g_cf.cli_flags |= CLI_GPU_DUMP;
    }
    if (g_cf.target_arch == ARCH_Z80) {
        g_cf.z80_code_base = 0u;
        if (!out_path && g_cf.z80_machine == CF_Z80_MACHINE_CPC) out_path = "a.sna";
        if (!out_path && g_cf.z80_machine == CF_Z80_MACHINE_MSX2) out_path = "a.rom";
        if (out_path) {
            size_t olen = strlen(out_path);
            bool sna_out = olen >= 4 && strcmp(out_path + olen - 4, ".sna") == 0;
            bool dsk_out = olen >= 4 && strcmp(out_path + olen - 4, ".dsk") == 0;
            bool rom_out = olen >= 4 && strcmp(out_path + olen - 4, ".rom") == 0;
            if (sna_out) {
                if (g_cf.z80_machine == CF_Z80_MACHINE_MSX2)
                    cf_die(0, "--msx2 does not produce .sna snapshots; use .rom or .dsk");
                /* A .sna is a ZX Spectrum snapshot unless --cpc selected. */
                g_cf.z80_code_base = (g_cf.z80_machine == CF_Z80_MACHINE_CPC) ? 0x4010u : 0x8000u;
            } else if (dsk_out) {
                if (g_cf.z80_machine == CF_Z80_MACHINE_MSX2) {
                    g_cf.z80_code_base = 0u;       /* MSX-DOS .COM at 0x0100 */
                } else {
                    g_cf.z80_machine = CF_Z80_MACHINE_CPC;
                    g_cf.z80_code_base = 0x4010u;
                }
            } else if (rom_out) {
                g_cf.z80_code_base = 0x4012u;
                if (g_cf.z80_machine == CF_Z80_MACHINE_GENERIC)
                    g_cf.z80_machine = CF_Z80_MACHINE_MSX1;
            } else if (olen >= 3 && strcmp(out_path + olen - 3, ".gb") == 0) {
                g_cf.z80_is_gb = 1u;
            }
        }
        if (g_cf.z80_is_gb) g_cf.z80_code_base = 0x015Du;
    }
    if (cf_target_8086()) g_cf.i8086_exe = i8086_exe_path(out_path);
    if (cf_target_dos32() && !out_path) out_path = "a.exe";
    if (bpf && !out_path && !preprocess_only) out_path = solana ? "a.so" : "a.o";
    if (bpf && prog_arg_start < argc) cf_die(0, "bpf: expected one source file");
    if (g_cf.target_arch == ARCH_LLVM && prog_arg_start < argc)
        cf_die(0, "--arch=llvm accepts one input and no program arguments");
    if ((bpf || g_cf.target_arch == ARCH_LLVM || cf_target_dos32()) && out_path && input_arg &&
        !(g_cf.cli_flags & CLI_INLINE_CODE) && same_file(input_arg, out_path))
        cf_die(0, "output '%s' is the input source file", out_path);
    cf_safe_check_output(out_path);
    CfLanguage rt_lang = (g_cf.cli_flags & CLI_INLINE_CODE) ? g_language
                       : (input_arg ? input_language(input_arg) : CF_LANG_AUTO);
#if CF_FRONTEND_C && defined(CF_HOSTED_POSIX)
    /* Native single-file builds can use the C target pipeline directly.
     * JIT and mixed-language linking retain their host-specific paths. */
    if (rt_lang == CF_LANG_OBJC && g_native_objc && !link_mode && !special_output &&
        !g_linker_force_system &&
        (out_path || (g_cf.cli_flags & CLI_HOSTED)) && !shared && !has_package_libs() &&
        (self_contained_macho_exe() || self_contained_macho_x64_exe())) {
        g_cf.objc_mode = true;
        if (g_objc_arc) add_define("__CF_OBJC_ARC__");
        rt_lang = CF_LANG_C;
    }
#endif
    /* The TypeScript runtime has one form now: the catalog's. */
    if (rt_lang == CF_LANG_TS && (g_cf.cli_flags & CLI_RT_EMBEDDED))
        cf_die(0, "this build has no embedded TypeScript runtime: it is compiled "
                  "from the catalog (see docs/rt-runtime.md)");
    if (link_mode && g_cf.target_os == CF_OS_WINDOWS)
        g_cf.cli_flags &= ~CLI_HOSTED_EXE;
    if (link_mode && (g_cf.cli_flags & CLI_HOSTED)) {
        cf_die(0, "--link does not write an object or executable in this mode");
    }
    FileLinker file_linker = link_mode && out_path ? select_file_linker() : NULL;
    if (link_mode && out_path && g_cf.target_os != CF_OS_WINDOWS && !file_linker)
        cf_die(0, "--link does not write an output file");
    if (link_mode && g_cf.target_os == CF_OS_WINDOWS && !out_path)
        out_path = shared ? "a.dll" : "a.exe";
    if (out_path && !link_mode && !special_output && !(g_cf.cli_flags & CLI_HOSTED_OBJ))
        g_cf.cli_flags |= CLI_HOSTED_EXE;
#if CF_FRONTEND_VALA
    if (vala_cli.c_header_count) {
#ifdef CF_HOSTED_POSIX
        if (!(g_cf.cli_flags & CLI_HOSTED) || !native_link_target())
#endif
            cf_die(0, "--vala-c-header requires native hosted -c or executable output");
    }
#endif
    if ((g_cf.cli_flags & CLI_PIC) && !(g_cf.cli_flags & CLI_HOSTED)) cf_die(0, "-fPIC requires -c or executable output");
    bool object = (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0;
    const char *hosted_mode = object ? "-c" : "--exe";
    char default_object[PATH_MAX];
    if (g_cf.cli_flags & CLI_HOSTED) {
        if ((g_cf.cli_flags & CLI_HOSTED) == CLI_HOSTED) cf_die(0, "-c and --exe are mutually exclusive");
        if (special_output) cf_die(0, "%s cannot be combined with --wasm, --jvm, --verilog or --bare-metal", hosted_mode);
        if (g_cf.target_os == CF_OS_WINDOWS) {
            if (g_cf.target_arch != ARCH_X64 && g_cf.target_arch != ARCH_ARM64 &&
                g_cf.target_arch != ARCH_X86)
                cf_die(0, "Windows supports x86-64, ARM64 and IA-32");
            die_trailing_args(argc, argv, prog_arg_start);
            if (!out_path && input_arg && object) {
                const char *source_name = (stdin_source || (g_cf.cli_flags & CLI_INLINE_CODE)) ? "a" : input_arg;
                const char *slash = strrchr(source_name, '/');
                const char *name = slash ? slash + 1 : source_name;
                const char *suffix = strrchr(name, '.');
                size_t len = suffix && suffix != name ? (size_t)(suffix - name) : strlen(name);
                if (len + sizeof(".obj") > sizeof(default_object)) cf_die(0, "output path is too long");
                snprintf(default_object, sizeof(default_object), "%.*s.obj", (int)len, name);
                out_path = default_object;
            }
            if (!out_path && !object) out_path = "a.exe";
        } else {
#ifdef CF_HOSTED_POSIX
        if (object ? !native_object_target() :
            !(native_link_target() || (!(g_cf.par_threads > 0 && !g_cf.par_unroll) &&
                                      (self_contained_macho_exe() || self_contained_macho_x64_exe() ||
                                       self_contained_elf_arm64_exe() || self_contained_elf_x64_exe() ||
                                       self_contained_elf_rv64_exe() ||
                                       self_contained_elf_x86_exe() || self_contained_elf32_exe()))))
            cf_die(0, "%s is unavailable for this architecture and object format", hosted_mode);
        die_trailing_args(argc, argv, prog_arg_start);
        if (!out_path && input_arg && object) {
            const char *source_name = (stdin_source || (g_cf.cli_flags & CLI_INLINE_CODE)) ? "a" : input_arg;
            const char *slash = strrchr(source_name, '/');
            const char *name = slash ? slash + 1 : source_name;
            const char *suffix = strrchr(name, '.');
            size_t len = suffix && suffix != name ? (size_t)(suffix - name) : strlen(name);
            if (len + sizeof(".o") > sizeof(default_object)) cf_die(0, "output path is too long");
            snprintf(default_object, sizeof(default_object), "%.*s.o", (int)len, name);
            out_path = default_object;
        }
        if (!out_path && !object) out_path = "a.out";
#else
        cf_die(0, "%s is available on Linux and macOS", hosted_mode);
#endif
        }
    }

    cf_safe_check_output(out_path);
#ifdef CF_HOSTED_POSIX
#if defined(__APPLE__) && CF_FRONTEND_C
    if (rt_lang == CF_LANG_OBJC && g_native_objc && !link_mode && !special_output &&
        !out_path && !(g_cf.cli_flags & CLI_HOSTED) && g_cf.target_arch == HOST_ARCH &&
        g_cf.target_os == HOST_OS) {
        /* Use the same JIT path as C, including inline source and argv. */
        g_cf.objc_mode = true;
        if (g_objc_arc) add_define("__CF_OBJC_ARC__");
        rt_lang = CF_LANG_C;
    }
#endif
    if (rt_lang == CF_LANG_OBJC && !link_mode) {
        if (!input_arg || stdin_source || special_output || (g_cf.cli_flags & CLI_INLINE_CODE) || cf_linker)
            cf_die(0, "Objective-C requires a source file and the native system linker");
        if (out_path && same_file(input_arg, out_path)) cf_die(0, "output is the input source file");
        if (object || parse_only || (g_cf.cli_flags & CLI_EMIT_ONLY))
            return compile_objc(input_arg, object ? out_path : NULL);
        if (!out_path) return run_hosted_file(input_arg, argc, argv, prog_arg_start);
        char *source = (char *)input_arg;
        return link_native(&source, 1, out_path, false, link_jobs);
    }
#endif
    if (link_jobs != 0 && !link_mode) {
        /* --jobs means "compile these TUs concurrently"; without --link there
         * is exactly one TU, so accepting it would silently do nothing. */
        cf_die(0, "--jobs requires --link or a hosted link");
    }
    /* --link without -o uses the JIT. For file output, loading a package
     * into the compiler cannot supply the generated program's dependencies. */
    if (link_mode && out_path && link_count && has_package_libs())
        return link_native(link_inputs, link_count, out_path, shared, link_jobs);
    if (!(g_cf.cli_flags & CLI_HOSTED)) cf_pkg_config_load(g_cf.packages);
    if (link_mode && link_count > 0) {
        /* Source checks should reject the same unknown suffixes as file links. */
        if (g_language == CF_LANG_AUTO && (g_cf.cli_flags & CLI_EMIT_ONLY))
            for (int i = 0; i < link_count; i++)
                cf_link_source_language(link_inputs[i]);
        /* The parallel linker needs MAP_SHARED slab/arena mappings, which can
         * only be chosen before the fabric is initialised.  Default to a small
         * worker pool only when there is enough work to pay for the forks. */
        int jobs = link_jobs;
        if (jobs <= 0) {
            const char *env = cf_safe_getenv("CF_LINK_JOBS");
            jobs = env ? atoi(env) : 0;
        }
        if (jobs <= 0) {
            /* Default to parallel only when the link is big enough for the
             * forks to disappear in the compile work.  An explicit --jobs is
             * honoured as given. */
            struct stat st;
            long long src_bytes = 0;
            for (int i = 0; i < link_count; i++)
                if (stat(link_inputs[i], &st) == 0) src_bytes += st.st_size;
            /* Scale the worker pool to the host instead of a fixed 4: an
             * 82-TU Doom link drops from ~120 ms to ~94 ms at 8 workers on an
             * 8-core M1.  Cap at 8 to bound the shared slab/arena footprint. */
            long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
            if (ncpu < 1) ncpu = 4;
            if (ncpu > 8) ncpu = 8;
            if (ncpu > link_count) ncpu = link_count;
            jobs = (link_count >= 8 && src_bytes >= 512 * 1024) ? (int)ncpu : 1;
        }
        if (jobs > 32) jobs = 32;
        if (g_cf.target_os == CF_OS_WINDOWS) jobs = 1;
        if (cf_safe_enabled()) jobs = 1;
        cf_link_plan_set(link_count, jobs);
        if (cf_fabric_init() != 0) {
            fprintf(stderr, "cfabric: failed to initialize JIT fabric\n");
            return 1;
        }
        if (file_linker)
            return file_linker((const char *const *)link_inputs, link_count, out_path, shared);
        if (cf_target_windows() && g_cf.target_arch != ARCH_X64) {
            if (g_cf.par_threads > 0 && !g_cf.par_unroll)
                cf_die(0, "parallel Windows links require x86-64");
            if (g_cf.target_arch == ARCH_ARM64)
                return cf_arm64_link_pe_files((const char *const *)link_inputs, link_count,
                                              out_path, shared);
            if (g_cf.target_arch == ARCH_X86)
                return cf_x86_link_pe_files((const char *const *)link_inputs, link_count,
                                            out_path, shared);
        }
        return run_link(link_inputs, link_count, argc, argv,
                        prog_arg_start < argc ? prog_arg_start : argc, out_path, shared);
    }
    if (!input_arg) {
        if (object) cf_die(0, "-c requires an input file");
        print_usage();
        return 1;
    }

    if (g_py_build_ext) {
#ifdef CF_HAS_PY_EXT_BUILDER
        return cfabric_py_build_ext(input_arg, out_path, input_language(input_arg));
#else
        cf_die(0, "--build-py-ext requires a frontend with scalar exports");
#endif
    }
#if CF_FRONTEND_PYTHON
    if (g_py_hybrid_mode) {
        const char *env_jit = cf_safe_getenv("CFABRIC_PY_JIT");
        int jit_enabled = !(env_jit && strcmp(env_jit, "0") == 0);
        if (jit_enabled && cf_fabric_init() != 0)
            cf_die(0, "failed to initialize JIT fabric for hybrid Python");
        if (cf_py_init(NULL, g_py_site_packages) != 0)
            return 1;
        if (jit_enabled) {
            cf_py_set_allowlist(g_py_jit_allowlist);
            cf_py_set_stats_json(g_py_jit_stats_json);
            if (cf_py_install_autojit(cfabric_py_jit_compile_cb, g_py_jit_threshold,
                                        g_py_jit_all, g_py_jit_stats) != 0) {
                cf_py_finalize();
                return 1;
            }
        }
        int py_argc = (prog_arg_start < argc) ? (argc - prog_arg_start) : 0;
        const char **py_argv = (prog_arg_start < argc) ? (const char **)(argv + prog_arg_start) : NULL;
        int rc = cf_py_exec_file(input_arg, py_argc, py_argv);
        cf_py_finalize();
        return rc == 0 ? 0 : 1;
    }
#endif

#ifdef CF_HOSTED_POSIX
    /* The TS program and its catalog runtime are linked as separate objects.
     * Let the host linker keep only the runtime code the executable reaches.
     * For an x86-64 internal hosted link we keep the direct image mode instead
     * (the in-memory merger links the two image snapshots itself). */
    bool ts_x64_internal = rt_lang == CF_LANG_TS && !g_linker_force_system &&
        (self_contained_macho_x64_exe() || self_contained_elf_x64_exe()) &&
        !g_self_contained_shared &&
        !(g_cf.par_threads > 0 && !g_cf.par_unroll);
    if (rt_lang == CF_LANG_TS && (g_cf.cli_flags & CLI_HOSTED_EXE) &&
        !cf_target_windows() && !ts_x64_internal)
        g_cf.cli_flags |= CLI_GC_FUNCTIONS;
#endif

    bool jit_output = !special_output && !(g_cf.cli_flags & CLI_HOSTED);
    bool native_jit = jit_output && g_cf.target_arch == HOST_ARCH && g_cf.target_os == HOST_OS;
    /* ARM64 and x64 also resolve externs when emitting a netlist without
     * running it. Hosted and freestanding images bind their own runtime. */
    bool ts_jit = rt_lang == CF_LANG_TS && (native_jit ||
                  (jit_output && (g_cf.cli_flags & CLI_EMIT_ONLY) &&
                   (g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64)));
    if (ts_jit) g_cf.jit_slab_size = 4u * JIT_BUF_SIZE;
    bool py_jit = (rt_lang == CF_LANG_PYTHON || rt_lang == CF_LANG_MICROPYTHON) && native_jit;
    if (py_jit) g_cf.jit_slab_size = 4u * JIT_BUF_SIZE;
    /* Only opt in frontends whose hosted builds never execute generated
     * code. HolyC #exe and embedded runtime paths still need a JIT slab. */
    bool output_only = (g_cf.cli_flags & CLI_HOSTED) && out_path &&
        (rt_lang == CF_LANG_LUA || rt_lang == CF_LANG_RUBY || rt_lang == CF_LANG_C || rt_lang == CF_LANG_TS ||
         rt_lang == CF_LANG_V || rt_lang == CF_LANG_VALA || rt_lang == CF_LANG_SWIFT);
    if ((output_only ? cf_fabric_init_output() : cf_fabric_init()) != 0) {
        fprintf(stderr, "cfabric: failed to initialize JIT fabric\n");
        return 1;
    }

    CfLanguage lang = rt_lang == CF_LANG_AUTO ? input_language(input_arg) : rt_lang;
#if CF_FRONTEND_PYTHON
    /* Both spellings use the direct Python frontend and its runtime. */
    if (lang == CF_LANG_MICROPYTHON) lang = CF_LANG_PYTHON;
#endif
    if (lang == CF_LANG_WRENNATIVE) {
        g_cf.allow_buffer_growth = !cf_safe_enabled();
        g_cf.cli_flags |= CLI_GC_FUNCTIONS;
    }
    const char *source = input_arg;
    if (lang == CF_LANG_V && !(g_cf.cli_flags & CLI_INLINE_CODE)) {
        source = NULL; /* The V loader owns its files and accepts directories. */
    } else if (!(g_cf.cli_flags & CLI_INLINE_CODE) && !group_count) {
        source = cf_load_source(input_arg);
        if (!source) {
            fprintf(stderr, "%s\n", g_cf.last_err);
            return 1;
        }
    }
    if ((forced_include_count || batch_extra_include_count) && source &&
        (lang == CF_LANG_C || preprocess_only)) {
        /* -include <file>: GCC processes the file first, exactly as if
         * #include "<file>" led the source.  Batch-template extra prefix
         * includes (stage 2c) follow the forced ones for the template
         * parent only. */
        size_t cap = strlen(source) + 1;
        for (unsigned i = 0; i < forced_include_count; i++)
            cap += strlen(forced_includes[i]) + 16;
        for (unsigned i = 0; i < batch_extra_include_count; i++)
            cap += strlen(batch_extra_includes[i]) + 16;
        char *joined = malloc(cap);
        if (!joined) cf_die(0, "out of memory");
        joined[0] = '\0';
        for (unsigned i = 0; i < forced_include_count; i++) {
            strcat(joined, "#include \"");
            strcat(joined, forced_includes[i]);
            strcat(joined, "\"\n");
        }
        for (unsigned i = 0; i < batch_extra_include_count; i++) {
            strcat(joined, "#include \"");
            strcat(joined, batch_extra_includes[i]);
            strcat(joined, "\"\n");
        }
        strcat(joined, source);
        source = joined;
    }
    if (preprocess_only) {
        if (!source || link_mode || group_count)
            cf_die(0, "--preprocess-only expects a single input file");
        g_cf.pp_only_no_tokens = true;
        cf_lex_and_preprocess(source, true);
        const char *text = g_cf.pp_buf ? g_cf.pp_buf : "";
        if (out_path) {
            FILE *of = fopen(out_path, "wb");
            if (!of) cf_die(0, "cannot open '%s' for writing", out_path);
            fputs(text, of);
            if (fclose(of) != 0) cf_die(0, "cannot write '%s'", out_path);
        } else {
            fputs(text, stdout);
        }
        return 0;
    }
    {
        CfStage stop_stage;
        if (cf_driver_effective_stop_stage(&stop_stage) &&
            stop_stage != CF_STAGE_EMIT) {
            if (!source) cf_die(0, "--check-only requires a source file");
            if (link_mode || native_inputs || group_count)
                cf_die(0, "--check-only/--stop-after does not support multi-input link mode");
            if (!cf_frontend_supports_stage(lang, stop_stage))
                cf_die(0, "frontend '%s' does not support stopping after stage '%s'",
                       cf_frontend_name(lang),
                       cf_driver_stage_name(stop_stage));
#if CF_FRONTEND_RUST
            if (lang == CF_LANG_RUST) {
                configure_rust_frontend();
            }
#endif
#if CF_FRONTEND_PYTHON
            python_set_jit_mode(py_jit);
            python_set_pkg_graph_path(g_py_pkg_graph);
            python_set_test_mode(g_py_test_mode);
#endif
            const char *source_path = (g_cf.cli_flags & CLI_INLINE_CODE)
                ? NULL : stdin_source ? "<stdin>" : input_arg;
            cf_frontend_compile(lang, source, source_path);
            cf_diag_clear_context();
            return 0;
        }
    }
    if (batch_template && source && lang == CF_LANG_C) {
        g_cf.batch_forced_lines = forced_include_count;
        return cf_batch_template_loop(source);
    }
#if CF_LEGACY_MICRO
    if (lang == CF_LANG_WRENNATIVE && special_output)
        cf_die(0, "--lang=wren-native emits hosted native code only; "
                  "use --lang=wren for the static MicroWren HLS profile");
#endif
#if CF_LEGACY_MICRO
    if (lang == CF_LANG_WRENVM) {
        if (g_cf.cli_flags & CLI_INLINE_CODE)
            cf_die(0, "--lang=wrenvm expects a .wren file, not inline -e source");
        if (out_path || object || special_output || (g_cf.cli_flags & CLI_EMIT_ONLY))
            cf_die(0, "--lang=wrenvm is the hosted baseline runner and runs directly; "
                      "native/object/Verilog output is not implemented yet "
                      "(use --lang=wren for the static MicroWren profile)");
        if (g_cf.target_arch != HOST_ARCH || g_cf.target_os != HOST_OS)
            cf_die(0, "--lang=wrenvm currently runs on the host target only");
        return cf_wrenvm_run(input_arg, source);
    }
#endif
#if CF_FRONTEND_CHAPEL
    ChapelProfile profile = {0};
    bool hip_grid = g_cf.target_arch == ARCH_HIP && !g_cf.gpu_gfx103x;
    if (chapel_options.async_tiles && (!g_cf.gpu_packed_mma || ch_tune.requested || chapel_options.profile_path))
        cf_die(0, "--gpu-async-tiles requires standalone --gpu-tensor-cores=packed");
    if (chapel_options.wmma && (!hip_grid || lang != CF_LANG_CHAPEL || !(g_cf.cli_flags & CLI_GPU_AUTOLOOP) ||
        chapel_options.row_lanes || chapel_options.token_tile || chapel_options.schedule))
        cf_die(0, "--gpu-wmma requires a standalone HIP grid without other schedules");
    if (chapel_options.token_tile && (!hip_grid || lang != CF_LANG_CHAPEL || !(g_cf.cli_flags & CLI_GPU_AUTOLOOP)))
        cf_die(0, "--gpu-token-tile requires Chapel --gpu=hip --gpu-auto-loop");
    if (chapel_options.row_lanes && (lang != CF_LANG_CHAPEL || (!hip_grid && g_cf.target_arch != ARCH_CUDA) ||
        !(g_cf.cli_flags & CLI_GPU_AUTOLOOP) || ch_tune.requested || chapel_options.profile_path ||
        chapel_options.schedule || g_cf.gpu_tensor_cores || (g_cf.cli_flags & CLI_GPU_PERSIST)))
        cf_die(0, "--gpu-row-lanes requires a standalone Chapel CUDA or HIP grid without other schedules");
    if (ch_tune.requested) {
        if (!ch_tune.enabled) cf_die(0, "GPU tuning options require --gpu-tune");
        if (cf_safe_enabled()) cf_die(0, "--safe: --gpu-tune executes GPU code and is unavailable");
        if (lang != CF_LANG_CHAPEL || g_cf.target_arch != ARCH_CUDA ||
            !(g_cf.cli_flags & CLI_GPU_AUTOLOOP))
            cf_die(0, "--gpu-tune requires Chapel --gpu=cuda --gpu-auto-loop");
        if (chapel_options.profile_path) cf_die(0, "--gpu-tune conflicts with --gpu-profile");
        if (gpu_blocks != 1 || gpu_threads != 1 || gpu_nargs)
            cf_die(0, "--gpu-tune selects the launch geometry and supplies the arguments");
        if ((!g_cf.gpu_tensor_cores && g_cf.gpu_inline_args) || (g_cf.cli_flags & (CLI_GPU_RUN | CLI_GPU_PERSIST)))
            cf_die(0, "--gpu-tune requires the standard vector or batch projection ABI");
        chapel_tune_validate(&ch_tune, &chapel_options, input_arg, out_path);
    }
    if (chapel_options.profile_path) {
        if (lang != CF_LANG_CHAPEL || g_cf.target_arch != ARCH_CUDA ||
            !(g_cf.cli_flags & CLI_GPU_AUTOLOOP))
            cf_die(0, "--gpu-profile requires Chapel --gpu=cuda --gpu-auto-loop");
        if (chapel_options.schedule || g_cf.gpu_tensor_cores || g_cf.gpu_inline_args)
            cf_die(0, "--gpu-profile selects the schedule and requires the standard vector or batch projection ABI");
        if (out_path && same_file(chapel_options.profile_path, out_path))
            cf_die(0, "--gpu-profile input and output must be different files");
        chapel_read_profile(&chapel_options, &profile);
    }
    if (chapel_options.cache_dir && (lang != CF_LANG_CHAPEL || !gpu_mode ||
        !(g_cf.cli_flags & CLI_GPU_AUTOLOOP)))
        cf_die(0, "--gpu-cache requires a Chapel GPU target with --gpu-auto-loop");
    if (chapel_options.schedule && (lang != CF_LANG_CHAPEL || (!hip_grid && g_cf.target_arch != ARCH_CUDA) ||
        !(g_cf.cli_flags & CLI_GPU_AUTOLOOP)))
        cf_die(0, "--gpu-schedule requires Chapel CUDA or HIP with --gpu-auto-loop");
    if (chapel_options.schedule == CH_SCHEDULE_THREAD && g_cf.gpu_tensor_cores)
        cf_die(0, "--gpu-schedule=thread is incompatible with --gpu-tensor-cores");
#endif
    if (g_cf.gpu_tensor_cores && (lang != CF_LANG_CHAPEL || g_cf.target_arch != ARCH_CUDA ||
        !(g_cf.cli_flags & CLI_GPU_AUTOLOOP)))
        cf_die(0, "--gpu-tensor-cores requires Chapel --gpu=cuda --gpu-auto-loop");
    if ((g_cf.cli_flags & CLI_GPU_AUTOLOOP) && lang == CF_LANG_C) {
        const char *rewritten = cf_gpu_autoloop(source);
        if (rewritten == source && g_cf.target_arch == ARCH_METAL)
            g_cf.cli_flags |= CLI_GPU_SERIAL_LOOP;
        source = rewritten;
    }

    if (g_cf_pgo_use_path[0]) cf_pgo_load(g_cf_pgo_use_path);
    if (g_cf_pgo_gen_path[0]) {
        memset(g_cf_pgo_core_counts, 0, sizeof(g_cf_pgo_core_counts));
        memset(g_cf_pgo_lbl_counts,  0, sizeof(g_cf_pgo_lbl_counts));
    }
    if (g_cf.cli_flags & CLI_DEBUG) cf_debug_begin((g_cf.cli_flags & CLI_INLINE_CODE) ? NULL : input_arg);
    HostedPending pending;
    /* The Rust frontend lowers Vec/Box/String methods to CORE runtime
     * helpers, so hosted Rust always carries the buffer runtime even when the
     * source never mentions a cfrt_ capability by name. Python and TS
     * decide which helpers they need during lowering, after x64 has
     * already selected its fixup mode. */
    bool rt_core_used = !object && (g_cf.cli_flags & CLI_HOSTED) &&
                        (lang == CF_LANG_RUST || lang == CF_LANG_PYTHON ||
                         lang == CF_LANG_QASM ||
                         (lang == CF_LANG_C && source && cf_rt_core_used(source)) ||
                         lang == CF_LANG_TS || lang == CF_LANG_WRENNATIVE);
    hosted_pending_begin(&pending, input_arg, out_path, lang, object, rt_core_used);
    pending.source = source;
    /* A HolyC #exe block can print during compilation. Keep stdout a valid
     * LLVM module when piping it to a file or another tool. */
    int llvm_stdout = -1;
    if (g_cf.target_arch == ARCH_LLVM && (!out_path || !strcmp(out_path, "-"))) {
        llvm_stdout = dup(STDOUT_FILENO);
        if (llvm_stdout < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0)
            cf_die(0, "cannot reserve stdout for LLVM IR: %s", strerror(errno));
    }
#if CF_FRONTEND_V
    if (lang == CF_LANG_V) {
        v_set_output_path(out_path, object, false);
        atexit(v_cleanup_link_source_compiles);
    }
#endif
#if CF_FRONTEND_VALA || CF_FRONTEND_SWIFT
    if (group_count) {
#ifdef CF_HOSTED_POSIX
        if (out_path) {
            for (int i = 0; i < group_count; i++)
                if (same_file(group_inputs[i], out_path)) cf_die(0, "output '%s' is an input file", out_path);
        }
#endif
#if CF_FRONTEND_SWIFT
        if (lang == CF_LANG_SWIFT) {
            swift_compile_files(group_inputs, group_count);
        } else
#endif
#if CF_FRONTEND_VALA
            vala_compile_files(group_inputs, group_count);
#else
            cf_die(0, "Vala frontend is disabled");
#endif
        free(group_inputs);
    } else
#endif
    {
#if CF_FRONTEND_C
        /* Executables bind a second object, while the JIT binds by address. */
        cf_rt_core_set_supported(!object || lang == CF_LANG_WRENNATIVE);
        if (lang == CF_LANG_RUST && native_jit && !(g_cf.cli_flags & CLI_EMIT_ONLY))
            cf_rt_core_prepare_group(CF_RT_GROUP_BUF, "<rust runtime>");
        else if (lang == CF_LANG_QASM && !(g_cf.cli_flags & CLI_HOSTED)) {
            uint32_t qg = (uint32_t)qasm_runtime_groups();
            int g;
            for (g = 0; g < CF_RT_GROUP_COUNT; g++)
                if (qg & (1u << g)) cf_rt_core_prepare_group(g, "<qasm runtime>");
        }
        else if ((lang == CF_LANG_C || lang == CF_LANG_RUST) && !(g_cf.cli_flags & CLI_HOSTED))
            cf_rt_core_prepare(source, (g_cf.cli_flags & CLI_INLINE_CODE) ? "<inline>" : input_arg);
#endif
#if CF_FRONTEND_TS
        if (ts_jit) {
            cf_rt_core_prepare_group(CF_RT_GROUP_TS, "<ts runtime>");
#if CF_RT_HTTP
            if (source && strstr(source, "cf_http."))
                cf_rt_core_prepare_group(CF_RT_GROUP_HTTP, "<http runtime>");
#endif
        }
#endif
#if CF_FRONTEND_RUST
        configure_rust_frontend();
#endif
#if CF_FRONTEND_PYTHON
        python_set_jit_mode(py_jit);
        python_set_pkg_graph_path(g_py_pkg_graph);
        python_set_test_mode(g_py_test_mode);
#endif
        g_cf.asm_out_path = ((g_cf.cli_flags & CLI_HOSTED_OBJ) && out_path) ? out_path : NULL;
        g_cf.asm_object_done = false;
        const char *source_path = (g_cf.cli_flags & CLI_INLINE_CODE) ? NULL : stdin_source ? "<stdin>" : input_arg;
#if CF_FRONTEND_RUST
        if (lang == CF_LANG_RUST && object && out_path) {
            size_t ml = strlen(out_path) + 16;
            char *meta_path = (char *)malloc(ml);
            if (meta_path) {
                snprintf(meta_path, ml, "%s.cfrmeta", out_path);
                setenv("CF_RUST_META_OUT", meta_path, 1);
                free(meta_path);
            }
        }
#endif
#if CF_FRONTEND_CHAPEL
        if (lang == CF_LANG_CHAPEL && g_cf.target_arch == ARCH_CUDA &&
            (g_cf.cli_flags & CLI_GPU_RUN) && (g_cf.cli_flags & CLI_GPU_AUTOLOOP)) {
            if (gpu_blocks != 1 || gpu_threads != 1 || gpu_nargs || out_path ||
                g_cf.gpu_inline_args || g_cf.gpu_tensor_cores || (g_cf.cli_flags & CLI_GPU_PERSIST) ||
                *cf_gpu_kernel_filter() || chapel_options.profile_path || chapel_options.cache_dir ||
                chapel_options.schedule)
                cf_die(0, "Chapel GPU locale runs supply their own kernels, buffers and launch sizes");
            return chapel_run_resident(source, source_path, &chapel_options);
        }
        if (ch_tune.enabled) chapel_tune(&ch_tune, &chapel_options, source, source_path);
        else
#endif
        cf_frontend_compile(lang, source, source_path);
#if CF_FRONTEND_RUST
        if (lang == CF_LANG_RUST && rust_batch_requested())
            return rust_batch_result();
#endif
    }
    /* A typed TS unit can lower entirely to native operations. Only the
     * runtime helpers registered during lowering require a second object. */
    if (lang == CF_LANG_PYTHON && (g_cf.cli_flags & CLI_HOSTED)) {
        pending.rt_core = false;
        for (uint32_t i = 0; i < g_cf.extern_count; i++) {
            if (!strncmp(g_cf.externs[i].name, "cfrt_", 5)) {
                pending.rt_core = true;
                break;
            }
        }
    }
    if (lang == CF_LANG_TS && (g_cf.cli_flags & CLI_HOSTED)) {
        pending.rt_core = false;
        for (uint32_t i = 0; i < g_cf.extern_count; i++) {
            const char *name = g_cf.externs[i].name;
            if (strncmp(name, "__cf_ts_", 8)) continue;
            if (object && g_cf.target_arch != ARCH_RV64 && g_cf.target_arch != ARCH_RV32)
                cf_die(0, "TypeScript needs two objects for '%s' (the program and its compiled "
                          "runtime); use --exe rather than -c", name);
            pending.rt_core = true;
            break;
        }
    }
    cf_par_trace = g_cf.explain_parallel;
    cf_set_par_threads(g_cf.par_threads);

    bool batched_object = g_cf.object_ir_batched;
    if ((g_cf.cli_flags & CLI_DUMP_NETLIST) && !batched_object) cf_netlist_dump(stderr, NULL);
    if ((g_cf.cli_flags & CLI_HEATMAP) && !batched_object) cf_dump_heatmap();
    if ((g_cf.cli_flags & CLI_TIMING) && !batched_object) cf_dump_timing();
    if (bpf) {
        cf_bpf_write(out_path);
        return 0;
    }
    if (g_cf.target_arch == ARCH_LLVM) {
        int64_t before = cf_now_ns();
        size_t length;
        char *text = cf_llvm_ir(&length);
        g_cf.codegen_ns = cf_now_ns() - before;
        g_cf.compile_ns += g_cf.codegen_ns;
        if (llvm_stdout >= 0) {
            if (fflush(stdout) || dup2(llvm_stdout, STDOUT_FILENO) < 0)
                cf_die(0, "cannot restore stdout for LLVM IR: %s", strerror(errno));
            close(llvm_stdout);
            if (fwrite(text, 1, length, stdout) != length || fflush(stdout))
                cf_die(0, "cannot write LLVM IR to stdout");
        } else if (!cf_write_file(out_path, text, length)) {
            cf_die(0, "cannot write '%s': %s", out_path, strerror(errno));
        }
        free(text);
        if (g_cf.cli_flags & CLI_DUMP_STATS)
            fprintf(stderr, "[CFabric LLVM] compile=%.1f us | module=%zu B\n",
                    (double)g_cf.compile_ns / 1000.0, length);
        return 0;
    }
    if ((g_cf.cli_flags & CLI_DUMP_DISASM) && !(g_cf.cli_flags & CLI_VERILOG) &&
        g_cf.target_arch != ARCH_WASM) dump_disasm();
    if (g_cf.size_report && !(g_cf.cli_flags & CLI_VERILOG) && !gpu_mode &&
        g_cf.target_arch != ARCH_WASM && g_cf.target_arch != ARCH_JVM) dump_size_report();

    if (g_cf.target_os == CF_OS_WINDOWS && (g_cf.cli_flags & CLI_HOSTED)) {
        if (g_cf.cli_flags & CLI_EMIT_ONLY) return 0;
        if (lang == CF_LANG_ASM && !(g_cf.cli_flags & CLI_INLINE_CODE) && same_file(input_arg, out_path))
            cf_die(0, "output '%s' is the input source file", out_path);
        if (object) {
            for (uint32_t i = 0; i < g_cf.global_count; i++)
                if (g_cf.globals[i].thread_local && !g_cf.globals[i].replacement)
                    cf_die(0, "TLS is not supported in Windows COFF objects");
        }
        int rc;
        if (g_cf.target_arch == ARCH_ARM64)
            rc = object ? (int)cf_coff_arm64_write(out_path) :
                 g_windows_dll ? cf_pe_arm64_write_dll(out_path, false) :
                 cf_pe_arm64_write(out_path, false);
        else if (g_cf.target_arch == ARCH_X86)
            rc = object ? cf_coff_x86_write(out_path) :
                 g_windows_dll ? cf_pe_x86_write_dll(out_path, false) :
                 cf_pe_x86_write(out_path, false);
        else
            rc = object ? cf_coff_x64_write(out_path) :
                 g_windows_dll ? cf_pe_x64_write_dll(out_path, false) :
                 cf_pe_x64_write(out_path, false);
        if (rc == 0 && (g_cf.cli_flags & CLI_DUMP_STATS))
            fprintf(stderr, "[CFabric Windows x64 %s] compile=%.1f us | code=%u B | out=%s\n",
                    object ? "object" : "executable",
                    (double)g_cf.compile_ns / 1000.0, g_cf.jit_len, out_path);
        return rc;
    }
#ifdef CF_HOSTED_POSIX
#if CF_FRONTEND_V
    if (lang == CF_LANG_V && (g_cf.cli_flags & CLI_HOSTED) && !out_path) {
        if (g_cf.cli_flags & CLI_EMIT_ONLY) return 0;
        return run_hosted_file(input_arg, argc, argv, prog_arg_start);
    }
#endif
    if (g_cf.cli_flags & CLI_HOSTED) {
        int rc = write_hosted(input_arg, out_path, object, &pending);
        if (rc == 0 && depfile_path && lang == CF_LANG_C && source && !stdin_source &&
            !(g_cf.cli_flags & CLI_INLINE_CODE)) {
            FILE *df = fopen(depfile_path, "w");
            if (!df) cf_die(0, "cannot open dependency file '%s': %s", depfile_path, strerror(errno));
            bool dok = cf_write_dependencies(df, source, input_arg,
                                             depfile_target ? depfile_target : out_path);
            if (fclose(df) != 0) dok = false;
            if (!dok) cf_die(0, "cannot write dependency file '%s'", depfile_path);
        }
        if (rc == 0 && (g_cf.cli_flags & CLI_DUMP_STATS))
            fprintf(stderr, "[CFabric %s] compile=%.1f us (parse=%.1f ir=%.1f opt=%.1f codegen=%.1f) | code=%u B | out=%s\n",
                    object ? "object" : "executable",
                    (double)(g_cf.compile_ns + cf_rt_core_ns()) / 1000.0,
                    (double)g_cf.parse_ns / 1000.0, (double)g_cf.ir_gen_ns / 1000.0,
                    (double)g_cf.opt_ns / 1000.0, (double)g_cf.codegen_ns / 1000.0,
                    g_cf.jit_len, out_path);
        return rc;
    }
#endif

    /* GPU source emission (PTX or HIP C): no in-process JIT slab is used. */
    if (gpu_mode) {
        if (g_cf.cli_flags & CLI_GPU_PERSIST) cf_gpu_emit_persistent();
        const char *text = cf_gpu_source();
        size_t len = cf_gpu_source_len();
#if CF_FRONTEND_CHAPEL
        if (chapel_options.profile_path) chapel_report_profile(&profile, chapel_options.schedule);
#endif
        if (out_path) {
            if (!cf_write_file(out_path, text, len))
                cf_die(0, "cannot write GPU source file '%s': %s", out_path, strerror(errno));
        } else if (!(g_cf.cli_flags & CLI_GPU_RUN) && len && fwrite(text, 1, len, stdout) != len) {
            cf_die(0, "short write of GPU source");
        }
        if (g_cf.cli_flags & CLI_GPU_RUN) {
            memset(gpu_args + gpu_nargs, 0, sizeof(gpu_args) - gpu_nargs * sizeof(*gpu_args));
            if (cf_gpu_launch(text, gpu_args, 256,
                              g_cf.target_arch != ARCH_METAL && g_cf.data_used ? g_cf.data_arena : NULL,
                              g_cf.target_arch == ARCH_CUDA ? g_cf.data_used : cf_gpu_device_extra_bytes(gpu_threads),
                              gpu_blocks, gpu_threads) != 0) {
                fprintf(stderr, "cfabric: %s\n", g_cf.last_err);
                return 1;
            }
            printf("result=%llu\n", (unsigned long long)gpu_args[255]);
        }
        return 0;
    }

    return emit_or_run(input_arg, out_path, argc, argv, prog_arg_start);
}

/* --batch-jobs <file>: compile many translation units in one invocation.
 * Job file format (TSV, one job per line):
 *   <src> TAB <out> TAB <flag> TAB <flag> ...
 * Each job is compiled in a forked child that runs the full CLI parser
 * with argv = [prog, flags..., "-c", "-o", out, src].  The parent never
 * compiles, so every child starts from pristine startup state and its
 * output is identical to a standalone invocation by construction; this
 * is the plumbing stage for later template-state sharing (see
 * docs/linux-kernel-boot.md).  Flags must not contain tabs or newlines.
 * Exit status is nonzero if any job failed. */
static int cf_batch_jobs(const char *path, const char *prog) {
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "cfabric: cannot open batch jobs '%s': %s\n", path, strerror(errno));
        return 1;
    }
    /* Read all jobs up front and close the file before forking: children
     * inherit the open file description (shared offset), and a child's
     * exit() flush would seek it back by the unread buffered amount,
     * making the parent re-read jobs endlessly. */
    char **lines = NULL;
    size_t nlines = 0, lines_cap = 0;
    char *line = NULL;
    size_t line_cap = 0;
    ssize_t len;
    while ((len = getline(&line, &line_cap, f)) >= 0) {
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (!len) continue;
        if (nlines == lines_cap) {
            size_t nc = lines_cap ? lines_cap * 2 : 64;
            char **na = realloc(lines, nc * sizeof(*na));
            if (!na) { free(line); fclose(f); return 1; }
            lines = na;
            lines_cap = nc;
        }
        lines[nlines++] = strdup(line);
    }
    free(line);
    fclose(f);
    int failures = 0, jobs = 0;
    for (size_t li = 0; li < nlines; li++) {
        char *text = lines[li];
        /* Split into fields in place. */
        char *fields[512];
        int nfields = 0;
        fields[nfields++] = text;
        bool bad = false;
        for (char *q = text; *q; q++) {
            if (*q == '\t') {
                *q = '\0';
                if (nfields >= (int)(sizeof(fields) / sizeof(*fields)) - 4) {
                    fprintf(stderr, "cfabric: batch job line too long in '%s'\n", path);
                    failures++;
                    bad = true;
                    break;
                }
                fields[nfields++] = q + 1;
            }
        }
        if (bad) continue;
        if (nfields < 2) {
            fprintf(stderr, "cfabric: malformed batch job line in '%s'\n", path);
            failures++;
            continue;
        }
        const char *src = fields[0];
        const char *out = fields[1];
        pid_t pid = fork();
        if (pid < 0) {
            fprintf(stderr, "cfabric: fork failed: %s\n", strerror(errno));
            failures++;
            continue;
        }
        if (pid == 0) {
            char *cargv[520];
            int ca = 0;
            cargv[ca++] = (char *)prog;
            for (int i = 2; i < nfields; i++) cargv[ca++] = fields[i];
            cargv[ca++] = "-c";
            cargv[ca++] = "-o";
            cargv[ca++] = (char *)out;
            cargv[ca++] = (char *)src;
            cargv[ca] = NULL;
            int rc = run_cli(ca, cargv);
            fflush(NULL);
            _exit(rc ? 1 : 0);
        }
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        jobs++;
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fprintf(stderr, "cfabric: batch job failed: %s\n", src);
            failures++;
        }
    }
    for (size_t i = 0; i < nlines; i++) free(lines[i]);
    free(lines);
    fprintf(stderr, "cfabric: batch: %d jobs, %d failures\n", jobs, failures);
    return failures ? 1 : 0;
}

static int emit_or_run(const char *input_arg, const char *out_path,
                       int argc, char **argv, int prog_arg_start) {
    /* Mode 0: Lean model emission (--lean; --lean-check verifies before publishing) */
    if (g_cf.lean_output) {
        char errbuf[2048];
        char *human = NULL;
        size_t human_len = 0;
        const char *source_name =
            (g_cf.cli_flags & CLI_INLINE_CODE) ? "<inline>" : (input_arg ? input_arg : "<unknown>");
        char dir[PATH_MAX];
        char staged[PATH_MAX];
        int fd;
        if (!cf_lean_precheck(errbuf, sizeof(errbuf)))
            cf_die(0, "%s", errbuf);
        if (out_path) {
            int st = cf_lean_existing_state(out_path, &human, &human_len, errbuf, sizeof(errbuf));
            if (st == 2 && !g_cf.lean_force)
                cf_die(0, "--lean refuses to overwrite '%s' (no cfabric regions; use --lean-force)", out_path);
            if (st < 0)
                cf_die(0, "%s", errbuf);
            stage_output(out_path, dir);
        } else {
            snprintf(dir, sizeof(dir), "./.cfabric-lean-XXXXXX");
            if (!mkdtemp(dir))
                cf_die(0, "cannot stage Lean output: %s", strerror(errno));
        }
        if (snprintf(staged, sizeof(staged), "%s/out.lean", dir) >= (int)sizeof(staged))
            cf_die(0, "Lean output path is too long");
        fd = open(staged, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0)
            cf_die(0, "cannot create Lean file '%s': %s", staged, strerror(errno));
        cf_lean_emit(fd, source_name, human, human_len);
        close(fd);
        free(human);
        if (g_cf.lean_check) {
            char version[64];
            int crc = cf_lean_check_file(staged, version, sizeof(version), errbuf, sizeof(errbuf));
            if (crc != 0) {
                unlink(staged);
                rmdir(dir);
                cf_die(0, "%s", errbuf);
            }
            cf_lean_mark_checked(staged, version);
        }
        if (out_path) {
            int rc = publish_output(0, staged, out_path);
            unlink(staged);
            rmdir(dir);
            if (rc) return rc;
        } else {
            FILE *f = fopen(staged, "rb");
            if (!f)
                cf_die(0, "cannot read staged Lean file '%s': %s", staged, strerror(errno));
            for (;;) {
                char chunk[8192];
                size_t got = fread(chunk, 1, sizeof(chunk), f);
                if (got == 0) break;
                fwrite(chunk, 1, got, stdout);
            }
            fclose(f);
            unlink(staged);
            rmdir(dir);
        }
        if (g_cf.cli_flags & CLI_DUMP_STATS) {
            fprintf(stderr, "[CFabric Lean] compile=%.1f us | nodes=%u live=%u\n",
                    (double)g_cf.compile_ns / 1000.0, g_cf.node_count, g_cf.stat_nodes_live);
        }
        return 0;
    }

    /* Mode 1: Verilog-2001 HLS RTL emission */
    if (g_cf.cli_flags & CLI_VERILOG) {
        int out_fd = STDOUT_FILENO;
        if (out_path) {
            out_fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (out_fd < 0) cf_die(0, "cannot create Verilog file '%s'", out_path);
        }
        cf_verilog_emit(out_fd);
        if (g_verilog_tb) cf_verilog_emit_tb(out_fd);
        if (out_path) close(out_fd);
        if (g_cf.cli_flags & CLI_DUMP_STATS) {
            fprintf(stderr, "[CFabric Verilog] compile=%.1f us | nodes=%u live=%u mux=%u dsp=%u\n",
                    (double)g_cf.compile_ns / 1000.0, g_cf.node_count, g_cf.stat_nodes_live,
                    g_cf.stat_mux_gates, g_cf.stat_dsp_fusions);
        }
        return 0;
    }

    /* Mode 2: JVM classfile emission (typed stack IR -> class v49) */
    if (g_cf.target_arch == ARCH_JVM) {
        char err[256];
        err[0] = 0;
        cf_jvm_stat_ins = cf_jvm_stat_locals = cf_jvm_stat_methods = cf_jvm_stat_fused = 0;
        if (!cf_jvm_emit(err, sizeof(err))) cf_die(0, "%s", err[0] ? err : "JVM emission failed");
        if (!out_path) out_path = "CFProgram.class";
        cf_safe_check_output(out_path);
        if (!cf_jvm_write(out_path, err, sizeof(err))) cf_die(0, "%s", err);
        if (g_cf.cli_flags & CLI_DUMP_STATS) {
            fprintf(stderr, "[CFabric JVM] compile=%.1f us | methods=%u ir=%u locals=%u "
                    "fused=%u | out=%s\n",
                    (double)g_cf.compile_ns / 1000.0, cf_jvm_stat_methods,
                    cf_jvm_stat_ins, cf_jvm_stat_locals, cf_jvm_stat_fused, out_path);
        }
        cf_jvm_dispose();
        return 0;
    }

    /* Mode 2: WebAssembly module emission */
    if (g_cf.target_arch == ARCH_WASM) {
        if (!out_path) cf_die(0, "--wasm requires -o <output.wasm>");
        if (!cf_write_file(out_path, g_cf.jit_buf, g_cf.jit_len))
            cf_die(0, "cannot write '%s': %s", out_path, strerror(errno));
        if (g_wasm_js)
            write_wasm_js_glue(out_path);
        if (g_cf.cli_flags & CLI_DUMP_STATS) {
            fprintf(stderr, "[CFabric WASM] compile=%.1f us | module=%u B | out=%s\n",
                    (double)g_cf.compile_ns / 1000.0, g_cf.jit_len, out_path);
        }
        return 0;
    }

    /* Mode 2: Bare-Metal Kernel Emission (ARM64 EL1, x86-64 Long Mode, or RISC-V 64 M-Mode) */
    if (g_cf.cli_flags & CLI_BARE_METAL) {
        if (!out_path) cf_die(0, "--bare-metal requires -o <output_path>");
        check_debug_output(out_path);
        bool console_disk = g_cf.console_code_len && cf_target_cpm() && path_ends_with(out_path, ".dsk");
        if (console_disk) {
            /* The optimized MSX-DOS COM already includes its strings. */
            cf_bm_z80_write_com(out_path, g_cf.jit_buf, g_cf.jit_len, 0, 0, false, NULL, 0, 0);
        } else if (g_cf.console_code_len) {
            cf_write_console_program(out_path);
        } else if (g_cf.target_arch == ARCH_AVR &&
                   (path_ends_with(out_path, ".hex") || path_ends_with(out_path, ".HEX") ||
                    path_ends_with(out_path, ".ihex") || path_ends_with(out_path, ".IHEX"))) {
            cf_bm_avr_write_hex(out_path, g_cf.jit_buf, g_cf.jit_len);
        } else if (g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_AVR) {
            if (!cf_write_file(out_path, g_cf.jit_buf, g_cf.jit_len))
                cf_die(0, "cannot write '%s': %s", out_path, strerror(errno));
        } else if (g_cf.target_arch == ARCH_RV64) {
            if (g_cf.main_core_id < 0) cf_die(0, "--bare-metal requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_rv64_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                 g_cf.cores[g_cf.main_core_id].jit_offset,
                                 init_off, g_cf.init_core_id >= 0,
                                 (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_XTENSA) {
            if (g_cf.main_core_id < 0) cf_die(0, "--bare-metal requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_xtensa_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                   g_cf.cores[g_cf.main_core_id].jit_offset,
                                   init_off, g_cf.init_core_id >= 0,
                                   (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_Z80) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=z80 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_z80_write_com(out_path, g_cf.jit_buf, g_cf.jit_len,
                                g_cf.cores[g_cf.main_core_id].jit_offset,
                                init_off, g_cf.init_core_id >= 0,
                                (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_6502) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=6502 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_6502_write(out_path, g_cf.jit_buf, g_cf.jit_len,
                             g_cf.cores[g_cf.main_core_id].jit_offset,
                             init_off, g_cf.init_core_id >= 0,
                             (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_65816) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=65816 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_65816_write(out_path, g_cf.jit_buf, g_cf.jit_len,
                              g_cf.cores[g_cf.main_core_id].jit_offset,
                              init_off, g_cf.init_core_id >= 0,
                              (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_M68K) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=68000 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_68k_write(out_path, g_cf.jit_buf, g_cf.jit_len,
                            g_cf.cores[g_cf.main_core_id].jit_offset,
                            init_off, g_cf.init_core_id >= 0,
                            (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_SH2) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=sh2 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_sh2_write(out_path, g_cf.jit_buf, g_cf.jit_len,
                            g_cf.cores[g_cf.main_core_id].jit_offset,
                            init_off, g_cf.init_core_id >= 0,
                            (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_I8086) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=8086 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            if (i8086_exe_path(out_path))
                cf_bm_i8086_write_exe(out_path, g_cf.jit_buf, g_cf.jit_len,
                                      g_cf.cores[g_cf.main_core_id].jit_offset,
                                      init_off, g_cf.init_core_id >= 0,
                                      (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
            else
                cf_bm_i8086_write_com(out_path, g_cf.jit_buf, g_cf.jit_len,
                                      g_cf.cores[g_cf.main_core_id].jit_offset,
                                      init_off, g_cf.init_core_id >= 0,
                                      (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_PDP11) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=pdp11 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_pdp11_write(out_path, g_cf.jit_buf, g_cf.jit_len,
                              g_cf.cores[g_cf.main_core_id].jit_offset,
                              init_off, g_cf.init_core_id >= 0,
                              (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_6809) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=6809 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_6809_write(out_path, g_cf.jit_buf, g_cf.jit_len,
                             g_cf.cores[g_cf.main_core_id].jit_offset,
                             init_off, g_cf.init_core_id >= 0,
                             (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_ARM32) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=arm32 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_arm32_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                  g_cf.cores[g_cf.main_core_id].jit_offset,
                                  init_off, g_cf.init_core_id >= 0,
                                  (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_LOONGARCH64) {
            cf_la_write_image(out_path);
        } else if (g_cf.target_arch == ARCH_S390X) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=s390x requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_s390x_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                  g_cf.cores[g_cf.main_core_id].jit_offset,
                                  init_off, g_cf.init_core_id >= 0,
                                  (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_OR1K) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=or1k requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_or1k_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                 g_cf.cores[g_cf.main_core_id].jit_offset,
                                 init_off, g_cf.init_core_id >= 0,
                                 (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_MIPS32) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=mips32 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            if (cf_target_psx())
                cf_bm_psx_write_exe(out_path, g_cf.jit_buf, g_cf.jit_len,
                                    g_cf.cores[g_cf.main_core_id].jit_offset,
                                    init_off, g_cf.init_core_id >= 0,
                                    (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
            else if (cf_target_n64())
                cf_bm_n64_write_rom(out_path, g_cf.jit_buf, g_cf.jit_len,
                                    g_cf.cores[g_cf.main_core_id].jit_offset,
                                    init_off, g_cf.init_core_id >= 0,
                                    (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
            else
                cf_bm_mips32_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                       g_cf.cores[g_cf.main_core_id].jit_offset,
                                       init_off, g_cf.init_core_id >= 0,
                                       (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_PPC32) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=ppc32 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_ppc32_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                 g_cf.cores[g_cf.main_core_id].jit_offset,
                                 init_off, g_cf.init_core_id >= 0,
                                 (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_RV32) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=rv32 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_rv32_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                 g_cf.cores[g_cf.main_core_id].jit_offset,
                                 init_off, g_cf.init_core_id >= 0,
                                 (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else if (g_cf.target_arch == ARCH_X86) {
            if (g_cf.main_core_id < 0) cf_die(0, "--arch=i686 requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            if (g_cf.target_os == CF_OS_DOS)
                cf_bm_x86_dos32_write(out_path, g_cf.jit_buf, g_cf.jit_len,
                                      g_cf.cores[g_cf.main_core_id].jit_offset,
                                      init_off, g_cf.init_core_id >= 0,
                                      (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
            else
                cf_bm_x86_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                    g_cf.cores[g_cf.main_core_id].jit_offset,
                                    init_off, g_cf.init_core_id >= 0,
                                    (const uint8_t *)g_cf.str_pool, g_cf.str_used, g_cf.data_used);
        } else {
            if (g_cf.main_core_id < 0) cf_die(0, "--bare-metal requires main() or kmain()");
            uint32_t init_off = (g_cf.init_core_id >= 0) ? g_cf.cores[g_cf.init_core_id].jit_offset : 0u;
            cf_bm_x64_write_elf(out_path, g_cf.jit_buf, g_cf.jit_len,
                                g_cf.cores[g_cf.main_core_id].jit_offset, init_off, g_cf.init_core_id >= 0,
                                (const uint8_t *)g_cf.str_pool, g_cf.str_used);
        }
        if (CF_DEBUG) {
#ifdef CF_HOSTED_POSIX
            if (debug_path) {
                char dir[PATH_MAX], companion[PATH_MAX + 16];
                stage_output(debug_path, dir);
                snprintf(companion, sizeof(companion), "%s/debug.elf", dir);
                cf_dwarf_image(out_path, companion);
                int rc = publish_output(0, companion, debug_path);
                unlink(companion);
                rmdir(dir);
                if (rc) return rc;
            } else
#endif
                cf_dwarf_image(out_path, debug_path);
            cf_debug_end();
        }
        if ((g_cf.cli_flags & CLI_DUMP_STATS) && g_cf.console_code_len && !console_disk) {
            unsigned header = (cf_target_dos32() || g_cf.i8086_exe) ? 32 : 0;
            fprintf(stderr, "[CFabric %s] compile=%.1f us | code=%u B | text=%u B | header=%u B | file=%u B | out=%s\n",
                    arch_label(g_cf.target_arch), (double)g_cf.compile_ns / 1000.0, g_cf.console_code_len,
                    g_cf.jit_len - g_cf.console_code_len, header, g_cf.jit_len + header, out_path);
        } else if (g_cf.cli_flags & CLI_DUMP_STATS) {
            fprintf(stderr, "[CFabric Bare-Metal %s] compile=%.1f us | code=%u B | cores=%u | out=%s\n",
                    arch_label(g_cf.target_arch),
                    (double)g_cf.compile_ns / 1000.0, g_cf.jit_len, g_cf.core_count, out_path);
        }
        return 0;
    }

    /* Mode 3: Direct JIT Execution (requires target_arch == HOST_ARCH) */
    if (g_cf.target_arch != HOST_ARCH || g_cf.target_os != HOST_OS) {
        if (g_cf.cli_flags & CLI_DUMP_STATS) {
            fprintf(stderr, "[CFabric Cross-%s] compile=%.1f us | code=%u B | live=%u mux=%u dsp=%u\n",
                    arch_label(g_cf.target_arch),
                    (double)g_cf.compile_ns / 1000.0, g_cf.jit_len,
                    g_cf.stat_nodes_live, g_cf.stat_mux_gates, g_cf.stat_dsp_fusions);
        }
        return 0;
    }

    if (g_cf.cli_flags & CLI_EMIT_ONLY) {
        /* Native emission succeeded (every extern resolved); stop before the
         * entry point so tools can check "does this compile?" without running. */
        if (g_cf.cli_flags & CLI_DUMP_STATS) {
            fprintf(stderr,
                    "[CFabric %s] compile=%.1f us | code=%u B | nodes=%u live=%u\n",
                    arch_label(g_cf.target_arch),
                    (double)g_cf.compile_ns / 1000.0, g_cf.jit_len,
                    g_cf.node_count, g_cf.stat_nodes_live);
        }
        return 0;
    }

    if (g_cf.main_core_id < 0) {
        cf_die(0, "no main() function found");
    }

    /* Build prog_argc / prog_argv for C main(int argc, char **argv) */
    char  *p_argv_buf[64];
    p_argv_buf[0] = (char *)input_arg;
    int pi = 1;
    for (int i = prog_arg_start; i < argc && pi < 63; i++) {
        p_argv_buf[pi++] = argv[i];
    }
    p_argv_buf[pi] = NULL;

    int64_t t0 = cf_now_ns();
    if (g_cf.init_core_id >= 0) {
        void (*init_fn)(void) = (void (*)(void))(void *)(g_cf.jit_buf + g_cf.cores[g_cf.init_core_id].jit_offset);
        init_fn();
    }
    int (*entry)(int, char **) = (int (*)(int, char **))(void *)(g_cf.jit_buf + g_cf.cores[g_cf.main_core_id].jit_offset);
    cf_rust_set_guest_args(pi, p_argv_buf);
        int rc = entry(pi, p_argv_buf);
    int64_t t1 = cf_now_ns();
    g_cf.exec_ns = t1 - t0;
    if (g_cf_pgo_gen_path[0]) cf_pgo_save(g_cf_pgo_gen_path);

    if (g_cf.cli_flags & CLI_DUMP_STATS) {
        fprintf(stderr,
                "[CFabric %s] compile=%.1f us (parse=%.1f ir=%.1f opt=%.1f codegen=%.1f) | exec=%.3f ms | code=%u B | "
                "nodes=%u live=%u dead=%u fold=%u dsp=%u mux=%u tail=%u\n",
                arch_label(g_cf.target_arch),
                (double)(g_cf.compile_ns + cf_rt_core_ns()) / 1000.0,
                (double)g_cf.parse_ns / 1000.0,
                (double)g_cf.ir_gen_ns / 1000.0,
                (double)g_cf.opt_ns / 1000.0,
                (double)g_cf.codegen_ns / 1000.0,
                (double)g_cf.exec_ns / 1000000.0,
                g_cf.jit_len, g_cf.node_count, g_cf.stat_nodes_live, g_cf.stat_dead_pruned,
                g_cf.stat_const_fold, g_cf.stat_dsp_fusions, g_cf.stat_mux_gates, g_cf.stat_tail_calls);
    }

    return rc;
}

# CFabric — quad-target (ARM64, x86-64, RV64 & wasm32) FPGA-HLS C99 Compiler & Micro-JIT
# Zero external dependencies. Supports macOS (ARM64 & x86-64/Rosetta) & Linux (ARM64, x86-64 & RV64).

UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)

CC      := cc
CFABRIC_VERSION := $(shell cat VERSION 2>/dev/null || echo unknown)
CF_RT_HTTP ?= 1
CFLAGS  := -O2 -Wall -Wextra -std=c99 -DCF_RT_HTTP=$(CF_RT_HTTP) -Isrc -Isrc/ir -Isrc/frontend -Isrc/arch -Isrc/gpu -Isrc/fpga -Isrc/micro -Isrc/link -Iinclude -MMD -MP

FRONTENDS ?= c chapel fab vala v ts lua ruby tforth lisp swift rust python holyc cfperl cpp ada qasm
override FRONTENDS := $(patsubst miniperl,cfperl,$(FRONTENDS))
LEGACY_MICRO ?= $(if $(filter c,$(FRONTENDS)),1,0)
CHECKED_C ?= $(if $(filter c,$(FRONTENDS)),1,0)

ifeq ($(strip $(FRONTENDS)),)
    $(error FRONTENDS must select at least one of c, chapel, fab, vala, v, ts, lua, ruby, tforth, lisp, swift, rust, python, holyc, cfperl, cpp, ada, qasm)
endif
ifneq ($(filter-out c chapel fab vala v ts lua ruby tforth lisp swift rust python holyc cfperl cpp ada qasm,$(FRONTENDS)),)
    $(error unknown frontend in FRONTENDS=$(FRONTENDS))
endif
ifeq ($(filter c,$(FRONTENDS)),)
    ifneq ($(filter chapel fab tforth lisp swift ada,$(FRONTENDS))$(filter 1,$(LEGACY_MICRO) $(CHECKED_C)),)
        $(error Ada, Chapel, Fab, Typed Forth, Lisp, Swift, the legacy micro-languages, and checked C require the C frontend)
    endif
endif

FRONTEND_FLAGS := -DCF_FRONTEND_ADA=$(if $(filter ada,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_C=$(if $(filter c,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_CHAPEL=$(if $(filter chapel,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_FAB=$(if $(filter fab,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_VALA=$(if $(filter vala,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_V=$(if $(filter v,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_RUBY=$(if $(filter ruby,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_LUA=$(if $(filter lua,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_TS=$(if $(filter ts,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_TYPED_FORTH=$(if $(filter tforth,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_LISP=$(if $(filter lisp,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_HOLYC=$(if $(filter holyc,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_SWIFT=$(if $(filter swift,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_CFPERL=$(if $(filter cfperl,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_RUST=$(if $(filter rust,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_PYTHON=$(if $(filter python,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_CPP=$(if $(filter cpp,$(FRONTENDS)),1,0) \
                  -DCF_FRONTEND_QASM=$(if $(filter qasm,$(FRONTENDS)),1,0) \
                  -DCF_LEGACY_MICRO=$(if $(filter 1,$(LEGACY_MICRO)),1,0) \
                  -DCF_FRONTEND_CHECKED_C=$(if $(filter 1,$(CHECKED_C)),1,0)
# ts_json.c is the input of tools/gen_ts_json_unit.py: JSON reaches programs as
# catalog text, not as a linked object.
FRONTEND_SRCS := src/frontend/frontend.c src/frontend/assembly.c src/frontend/diag.c \
                 src/frontend/module_path.c src/frontend/analysis.c \
                 $(foreach lang,$(sort $(FRONTENDS)),$(wildcard src/frontend/$(lang)/*.c)) \
                 $(if $(filter 1,$(LEGACY_MICRO)),$(wildcard src/micro/micro_*.c))
FRONTEND_SRCS := $(filter-out src/frontend/ts/ts_json.c,$(FRONTEND_SRCS))
ifeq ($(LEGACY_MICRO),1)
# Hosted Wren baseline: pinned upstream VM (see third_party/wren/README.cfabric.md).
WREN_SRCS := src/frontend/wrenvm/wrenvm.c \
             $(wildcard third_party/wren/src/vm/*.c) \
             $(wildcard third_party/wren/src/optional/*.c)
WREN_CFLAGS := -Ithird_party/wren/src/include -Ithird_party/wren/src/vm \
               -Ithird_party/wren/src/optional \
               -Wno-unused-parameter -Wno-unused-variable
CFLAGS += $(WREN_CFLAGS)
FRONTEND_SRCS += $(WREN_SRCS)
endif
ifneq ($(CHECKED_C),1)
    FRONTEND_SRCS := $(filter-out src/frontend/c/c_checked.c,$(FRONTEND_SRCS))
endif

CORE_SRCS := src/policy.c src/runtime.c src/util.c src/host_win32.c src/link_api.c src/pkgconfig/pkgconfig.c $(FRONTEND_SRCS) \
             src/link/link_core.c src/link/link_elf.c src/link/link_image.c src/link/link_targets.c \
             src/link/link_s390x.c src/link/link_zos.c \
             src/ir/builder.c src/ir/codegen.c src/ir/debug_lines.c src/arch/dwarf.c src/ir/function_gc.c src/ir/types.c \
             src/ir/rt_caps.c src/rt_core.c \
             src/runtime/pyhost/pyhost_core.c \
             $(if $(filter 1,$(CHECKED_C)),src/ir/checked.c) \
             src/ir/opt.c \
             src/ir/timing.c \
             src/ir/pnr.c \
             src/arch/bitstream_arm64.c \
             src/arch/bitstream_x64.c \
             src/arch/bitstream_x86.c \
             src/arch/elf32_x86.c \
             src/arch/bitstream_rv64.c \
             src/arch/rv64_enc.c \
             src/arch/bitstream_rv32.c \
             src/arch/bm_rv32.c \
             src/arch/bitstream_ppc32.c \
             src/arch/bm_ppc32.c \
             src/arch/elf32_ppc.c \
             src/arch/bitstream_mips32.c \
             src/arch/bm_mips32.c \
             src/arch/elf32_mips.c \
             src/arch/bitstream_or1k.c \
             src/arch/bm_or1k.c \
             src/arch/elf32_or1k.c \
             src/arch/elf64_loongarch64.c \
             src/arch/bitstream_loongarch64.c \
             src/arch/bitstream_s390x.c \
             src/arch/s390x_enc.c \
             src/arch/elf64_s390x.c \
             src/arch/elf32_riscv.c \
             src/arch/bitstream_xtensa.c \
             src/arch/xtensa_enc.c \
             src/arch/bitstream_z80.c \
             src/arch/z80_enc.c \
             src/arch/bitstream_6502.c \
             src/arch/m6502_enc.c \
             src/arch/bitstream_65816.c \
             src/arch/w65816_enc.c \
             src/arch/bitstream_68k.c \
             src/arch/m68k_enc.c \
             src/arch/bitstream_sh2.c \
             src/arch/sh2_enc.c \
             src/arch/bm_sh2.c \
             src/arch/bitstream_8086.c \
             src/arch/i8086_enc.c \
             src/arch/bitstream_pdp11.c \
             src/arch/pdp11_enc.c \
             src/arch/bitstream_avr.c \
             src/arch/bitstream_6809.c \
             src/arch/m6809_enc.c \
             src/arch/bitstream_arm32.c \
             src/arch/arm32_enc.c \
             src/arch/arm32_thumb_enc.c \
             src/arch/bitstream_arm32_thumb.c \
             src/arch/elf32_arm.c \
             src/arch/bitstream_bpf.c \
             src/arch/bitstream_llvm.c \
             src/arch/bitstream_wasm.c \
             src/arch/jvm_classfile.c \
             src/arch/object.c \
             src/arch/lean_emit.c \
             src/arch/coff_x64.c \
             src/arch/pe_x64.c \
             src/arch/pe_x86.c \
             src/arch/x64_object.c \
             src/arch/elf32_hosted.c \
             src/arch/rv64_object.c \
             src/arch/macho_x64.c \
             src/arch/elf_x64.c \
             src/gpu/gpu_emitter.c \
             src/gpu/gpu_runtime.c \
             src/gpu/gpu_metal.c \
             src/gpu/gpu_autoloop.c \
             src/arch/bm_arm64.c \
             src/arch/bm_x64.c \
             src/arch/console.c \
             src/arch/bm_x86.c \
             src/arch/bm_rv64.c \
             src/arch/bm_xtensa.c \
             src/arch/bm_z80.c \
             src/arch/bm_6502.c \
             src/arch/bm_65816.c \
             src/arch/bm_68k.c \
             src/arch/bm_8086.c \
             src/arch/bm_pdp11.c \
             src/arch/bm_avr.c \
             src/arch/bm_6809.c \
             src/arch/bm_arm32.c \
             src/fpga/verilog.c \
             src/ir/netlist_dump.c \
             src/ir/stack_verify.c \
             src/ir/stack_lower.c \
             src/binopt/arm64_dec.c \
             src/binopt/binopt_arm64.c

CLI_SRCS := src/main.c src/lsp/server.c src/lsp/json.c src/index/index.c $(CORE_SRCS)
LIB_SRCS := src/api.c  $(CORE_SRCS)

# Object mapping for both in-tree src/ sources and vendored third_party/ C.
wren_obj_path = $(patsubst third_party/%.c,build/third_party/%.o,$(patsubst src/%.c,build/%.o,$(1)))
wren_obj_path_x64 = $(patsubst third_party/%.c,build_x64/third_party/%.o,$(patsubst src/%.c,build_x64/%.o,$(1)))
CLI_OBJS := $(call wren_obj_path,$(CLI_SRCS))
LIB_OBJS := $(call wren_obj_path,$(LIB_SRCS))

TARGET   := cfabric

# cfpkg is a standalone zero-dependency package/build tool. It does not link
# against the compiler or depend on which FRONTENDS were selected.
CFPKG_TARGET    := cfpkg
CFPKG_CFLAGS    ?= -O2 -Wall -Wextra -Werror -std=c99 -Itools/cfpkg
CFPKG_SRCS      := tools/cfpkg/native.c tools/cfpkg/graph.c tools/cfpkg/features.c \
                   tools/cfpkg/fmt.c tools/cfpkg/fmt_config.c tools/cfpkg/fmt_c.c tools/cfpkg/fmt_lang.c \
                   tools/cfpkg/main.c tools/cfpkg/commands.c \
                   tools/cfpkg/manifest.c tools/cfpkg/source.c \
                   tools/cfpkg/archive.c \
                   tools/cfpkg/util.c tools/cfpkg/sha256.c tools/cfpkg/toml.c \
                   tools/cfpkg/provider.c tools/cfpkg/provider_rust.c \
                   tools/cfpkg/provider_python.c tools/cfpkg/provider_generic.c \
                   tools/cfpkg/import_cargo.c tools/cfpkg/import_pyproject.c \
                   tools/cfpkg/import_requirements.c tools/cfpkg/import_swiftpm.c tools/cfpkg/import_module.c tools/cfpkg/kernel.c tools/cfpkg/kernel_microkernel.c src/lsp/json.c
CFPKG_HEADERS   := tools/cfpkg/native.h tools/cfpkg/graph.h tools/cfpkg/feature_query.h \
                   tools/cfpkg/fmt.h \
                   tools/cfpkg/cfpkg.h tools/cfpkg/commands.h \
                   tools/cfpkg/manifest.h tools/cfpkg/source.h \
                   tools/cfpkg/archive.h \
                   tools/cfpkg/util.h tools/cfpkg/sha256.h tools/cfpkg/toml.h \
                   tools/cfpkg/provider.h tools/cfpkg/provider_rust.h \
                   tools/cfpkg/provider_python.h tools/cfpkg/languages.def \
                   tools/cfpkg/import_cargo.h tools/cfpkg/import_pyproject.h \
                   tools/cfpkg/import_requirements.h tools/cfpkg/kernel.h src/lsp/json.h
CFPKG_SELFTEST  := build/cfpkg_selftest
# Windows-hosted C/x86 kernel toolchain: cross-compile the compiler and cfpkg
# with CFabric itself, then run them under Wine on Windows.  Other frontends
# and checked C remain host-only for now.
WIN_HOST_EXCLUDE := src/frontend/ada/% src/frontend/cpp/% src/frontend/chapel/% \
                    src/frontend/fab/% src/frontend/vala/% src/frontend/v/% src/frontend/ts/% \
                    src/frontend/qasm/% \
                    src/frontend/ruby/% src/frontend/lua/% src/frontend/tforth/% \
                    src/frontend/lisp/% src/frontend/swift/% src/frontend/rust/% \
                    src/frontend/python/% src/frontend/holyc/% src/frontend/cfperl/% \
                    src/frontend/c/c_checked.c src/ir/checked.c src/micro/% \
                    src/frontend/wrenvm/% third_party/%
WIN_HOST_SRCS := $(filter-out $(WIN_HOST_EXCLUDE),$(CLI_SRCS))
WIN_HOST_CFLAGS := -DCF_RT_HTTP=$(CF_RT_HTTP) --arch=x64 --target=x86_64-windows \
                   --grow-buffers -std=c99 -Isrc -Isrc/ir -Isrc/frontend -Isrc/arch \
                   -Isrc/gpu -Isrc/fpga -Isrc/micro -Isrc/link -Iinclude \
                   -DCF_WIN_HOST_MSVCRT=1 \
                   -DCF_FRONTEND_ADA=0 -DCF_FRONTEND_C=1 -DCF_FRONTEND_CHAPEL=0 \
                   -DCF_FRONTEND_FAB=0 -DCF_FRONTEND_VALA=0 -DCF_FRONTEND_V=0 \
                   -DCF_FRONTEND_RUBY=0 -DCF_FRONTEND_LUA=0 -DCF_FRONTEND_TS=0 \
                   -DCF_FRONTEND_TYPED_FORTH=0 -DCF_FRONTEND_LISP=0 -DCF_FRONTEND_HOLYC=0 \
                   -DCF_FRONTEND_SWIFT=0 -DCF_FRONTEND_CFPERL=0 -DCF_FRONTEND_RUST=0 \
                   -DCF_FRONTEND_PYTHON=0 -DCF_FRONTEND_CPP=0 -DCF_FRONTEND_QASM=0 \
                   -DCF_LEGACY_MICRO=0 -DCF_FRONTEND_CHECKED_C=0
WIN_CFPKG_FLAGS := --arch=x64 --target=x86_64-windows --grow-buffers \
                   -DCF_RT_HTTP=$(CF_RT_HTTP) -std=c99 -Itools/cfpkg -Itools/cfpkg/.. \
                   -Isrc -Isrc/lsp
WINDOWS_HOST_DIR ?= build/windows-host
WIN_HOST_CFABRIC := $(WINDOWS_HOST_DIR)/cfabric.exe
WIN_HOST_CFPKG := $(WINDOWS_HOST_DIR)/cfpkg.exe


# Keep the loader ABI independent of the release patch and minor version.
# Match [lib].soversion in cfabric.toml.
LIB_SOVERSION := 1
LIB_VERSION := $(firstword $(subst +, ,$(subst -, ,$(CFABRIC_VERSION))))
ifeq ($(UNAME_S),Darwin)
    LIB_REAL       := libcfabric.$(LIB_VERSION).dylib
    LIB_ABI        := libcfabric.$(LIB_SOVERSION).dylib
    DYLIB_VERSIONS := -compatibility_version $(LIB_SOVERSION) -current_version $(LIB_VERSION)
    LIB_TARGET     := libcfabric.dylib
    LDFLAGS        :=
    LIB_LDFLAGS    := -dynamiclib -install_name @rpath/$(LIB_ABI) $(DYLIB_VERSIONS)
    # On Apple Silicon, also support building an x86-64 slice testable under Rosetta 2
    X64_CFLAGS     := $(CFLAGS) -arch x86_64
    X64_CLI_OBJS   := $(call wren_obj_path_x64,$(CLI_SRCS))
    X64_LIB_OBJS   := $(call wren_obj_path_x64,$(LIB_SRCS))
    X64_TARGET     := cfabric-x64
    X64_LIB_TARGET := libcfabric-x64.dylib
    X64_LIB_REAL   := libcfabric-x64.$(LIB_VERSION).dylib
    X64_LIB_ABI    := libcfabric-x64.$(LIB_SOVERSION).dylib
else
    LIB_TARGET     := libcfabric.so
    LIB_REAL       := $(LIB_TARGET).$(LIB_VERSION)
    LIB_ABI        := $(LIB_TARGET).$(LIB_SOVERSION)
    CFLAGS         += -fPIC -D_GNU_SOURCE
    ifneq ($(filter riscv64%,$(shell $(CC) -dumpmachine 2>/dev/null)),)
        # Avoid R_RISCV_PCREL_HI20 relocation overflow against .LANCHOR0
        # in large frontends (e.g. src/frontend/v/v.c) on riscv64 GCC.
        CFLAGS     += -fno-section-anchors
    endif
    # Keep libm/libdl as NEEDED even though the compiler itself only reaches
    # them through dlsym: with GNU ld's default --as-needed they were dropped,
    # so a gcc-built cfabric could not resolve sin/cos/... at JIT time.
    LDFLAGS        := -Wl,--no-as-needed -ldl -lm
    LIB_LDFLAGS    := -shared -Wl,-soname,$(LIB_ABI) -Wl,-Bsymbolic -Wl,--no-as-needed -ldl -lm
endif

.PHONY: all lib x64 clean test test-rust test-rust-spec fetch-rust-spec fetch-ctrs test-ctrs test-ctrs-run-pass test-gpu test-par test-portable test-c-testsuite test-compiler-test-suite test-compiler-test-suite-cpp test-cpp test-cpp-matrix test-vala test-v test-v-upstream test-ts test-tforth test-qasm test-qasm-oracle test-qasm-itsubaki test-py-ext test-checked check asan size fuzz install uninstall test-jvm test-llvm test-jvm-diff bench-jvm test-fifo test-sched test-fpga-hls test-microkernel test-lisp test-lean test-cfperl test-holyc test-holyc-upstream test-swift test-swift-rtl test-swift-synth test-swift-all test-micro-q2 test-dynamo test-micro-malformed test-rtl-budgets test-cfpkg \
        bench-gpu-objects \
        test-xtensa-enc test-xtensa-qemu test-rv64-enc test-oracles density-report \
        test-arm32 test-arm32-enc test-arm32-thumb-enc test-arm32-qemu test-arm32-object \
        test-rv32-qemu test-rv32-object test-ppc32-qemu test-ppc32-object \
        test-mips32-qemu test-mips32-object test-or1k-qemu \
        test-ps1 ps1-mandelbrot ps1-mandelbrot-run \
        test-n64 n64-ipl3 n64-mandelbrot n64-mandelbrot-run \
        test-genesis genesis-mandelbrot genesis-mandelbrot-run \
        test-sh2-qemu test-saturn saturn-mandelbrot saturn-mandelbrot-run \
        test-loongarch64 test-s390x test-s390x-enc test-s390x-image test-s390x-object test-s390x-link \
        test-coverage test-coverage-run test-selfhost \
        test-pdp11 test-pdp11-enc test-pdp11-emu test-pdp11-sav test-pdp11-simh test-wren test-wrenvm test-wren-native bench-wren \
        test-avr test-6809 test-6809-enc test-6809-emu 6809-mandelbrot \
        pdp11-example pdp11-mandelbrot pdp11-screenshot \
        test-windows test-macho test-elf-vm test-bsd-vm clean-bsd-vm clean-elf-vm test-sqlite test-8086 test-8086-emu test-8086-dosbox 8086-example \
        test-dos32 test-dos32-dosbox test-console-images gb-dos dos32-mandelbrot dos32-mandelbrot-run \
        golden golden-check bench bench-rv64 bench-wasm bench-wasm-cfabric \
        bench-examples bench-c-rust bench-compile bench-ts bench-par bench-doom bench-gpu bench-gpu-examples bench-gpu-batch bench-gpu-compile profile-gpu-compile specialize-gpu-compile bench-cpu-gpu-parallel bench-cpu-gpu-parallel-hip bench-gpu-kernels bench-gpu-all-kernels bench-cpu-gpu-matrix bench-pi-digits \
        demo-tigr demo-tigr-window demo-tigr-cocoa demo-tigr-pong \
        demo-juggler demo-juggler-ham demo-gameboy demo-gameboy-wasm \
        demo-gameboy-web demo-gameboy-web-serve fpga-mosaic netlist-graph \
        doom-progress doom-link doom-graph doom-run doom-play doom-wad

all: $(TARGET) $(LIB_TARGET) $(CFPKG_TARGET) cfdoc

lib: $(LIB_TARGET)

.PHONY: dist distcheck
dist: $(CFPKG_TARGET)
	./$(CFPKG_TARGET) dist

distcheck: $(CFPKG_TARGET)
	./$(CFPKG_TARGET) distcheck -j --test

# Distinct files give each loader instance private compiler scratch.
# Replace by rename so a running host can keep using its existing mappings.
SESSION_WORKERS := $(foreach i,1 2 3,build/workers/$(i)/$(LIB_TARGET))
.PHONY: session-workers test-session-workers
session-workers: $(SESSION_WORKERS)

test-session-workers: session-workers
	python3 tests/integration/test_session_workers.py

$(SESSION_WORKERS): $(LIB_TARGET)
	@mkdir -p $(dir $@)
	cp $< $@.tmp
	mv $@.tmp $@

$(CFPKG_TARGET): $(CFPKG_SRCS) $(CFPKG_HEADERS)
	$(CC) $(CFPKG_CFLAGS) -o $@ $(CFPKG_SRCS)

$(WINDOWS_HOST_DIR):
	mkdir -p $@

$(WIN_HOST_CFABRIC): $(TARGET) $(WIN_HOST_SRCS) | $(WINDOWS_HOST_DIR)
	CF_WIN_MSVCRT=1 ./$(TARGET) $(WIN_HOST_CFLAGS) --link -o $@ $(WIN_HOST_SRCS)

$(WIN_HOST_CFPKG): $(TARGET) $(CFPKG_SRCS) $(CFPKG_HEADERS) | $(WINDOWS_HOST_DIR)
	CF_WIN_MSVCRT=1 ./$(TARGET) $(WIN_CFPKG_FLAGS) --link -o $@ $(CFPKG_SRCS)

.PHONY: windows-host
windows-host: $(WIN_HOST_CFABRIC) $(WIN_HOST_CFPKG)

$(CFPKG_SELFTEST): tests/cfpkg/selftest.c tools/cfpkg/toml.c tools/cfpkg/provider.c tools/cfpkg/manifest.c tools/cfpkg/sha256.c tools/cfpkg/util.c tools/cfpkg/import_requirements.c $(CFPKG_HEADERS) | build
	$(CC) $(CFPKG_CFLAGS) -o $@ tests/cfpkg/selftest.c tools/cfpkg/toml.c tools/cfpkg/provider.c tools/cfpkg/manifest.c tools/cfpkg/sha256.c tools/cfpkg/util.c tools/cfpkg/import_requirements.c

build:
	mkdir -p build

# Standalone deployment library. No compiler objects or CUDA SDK required.
CUDA_PACKAGE_SRCS := runtime/cuda/package.c runtime/cuda/launch.c src/lsp/json.c tools/cfpkg/sha256.c
CUDA_PACKAGE_OBJS := $(CUDA_PACKAGE_SRCS:%.c=build/cuda-package/%.o)
.PHONY: cuda-package
cuda-package: build/libcf_cuda_package.a

build/libcf_cuda_package.a: $(CUDA_PACKAGE_OBJS)
	$(AR) rcs $@ $^

build/chapel_cuda_native: bench/chapel_cuda_native.c build/libcf_cuda_package.a include/cf_cuda_package.h
	$(CC) $(CPPFLAGS) -std=c99 -O2 -Wall -Wextra -Iinclude -o $@ $< build/libcf_cuda_package.a -ldl

build/cuda-package/%.o: %.c | build
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) -std=c99 -O2 -Wall -Wextra -fPIC -MMD -MP -Iinclude -Isrc -Itools/cfpkg -c -o $@ $<

-include $(CUDA_PACKAGE_OBJS:.o=.d)

# Rebuild objects when the compile flags change.  `make check`, `make asan` and
# `make size` each rebuild with a different CFLAGS; without this stamp the next
# plain `make` would happily link those objects with the default flags -- an
# ASan object linked without -fsanitize fails at link time.  The stamp is only
# rewritten when its contents actually change, so an ordinary build stays a
# no-op.
.PHONY: FORCE
FORCE:
build/.cflags: FORCE | build
	@printf '%s\n' '$(CPPFLAGS) $(FRONTEND_FLAGS) $(CFLAGS)' > $@.tmp
	@if ! cmp -s $@.tmp $@ 2>/dev/null; then mv $@.tmp $@; else rm -f $@.tmp; fi

# Embed the HolyC prelude so installed compilers need no source tree.
build/holyc_prelude.inc build_x64/holyc_prelude.inc: src/frontend/holyc/prelude.hc
build/holyc_extensions.inc build_x64/holyc_extensions.inc: src/frontend/holyc/extensions.hc
build/holyc_exe.inc build_x64/holyc_exe.inc: src/frontend/holyc/exe.hc
HOLYC_INCLUDES = holyc_prelude.inc holyc_extensions.inc holyc_exe.inc
$(addprefix build/,$(HOLYC_INCLUDES)) $(addprefix build_x64/,$(HOLYC_INCLUDES)):
	@mkdir -p $(dir $@)
	@sed 's/\\/\\\\/g; s/"/\\"/g; s/^/"/; s/$$/\\n"/' $< > $@
build/frontend/holyc/holyc.o: build/holyc_prelude.inc build/holyc_extensions.inc
build/frontend/holyc/exe.o: build/holyc_exe.inc
build_x64/frontend/holyc/holyc.o: build_x64/holyc_prelude.inc build_x64/holyc_extensions.inc
build_x64/frontend/holyc/exe.o: build_x64/holyc_exe.inc

build/%.o: src/%.c src/ir/cfabric_ir.h include/cfabric.h build/.cflags | build
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(FRONTEND_FLAGS) $(CFLAGS) -Ibuild -c -o $@ $<

ifeq ($(LEGACY_MICRO),1)
build/third_party/wren/%.o: third_party/wren/%.c src/ir/cfabric_ir.h include/cfabric.h build/.cflags | build
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(FRONTEND_FLAGS) $(CFLAGS) -Ibuild -c -o $@ $<
endif


# -MMD -MP (see CFLAGS) keeps a .d beside every .o, so a header edit rebuilds
# whatever includes it -- including headers added later, which the previous
# hand-written two-header prerequisite list would have silently missed.
-include $(CLI_OBJS:.o=.d) $(LIB_OBJS:.o=.d) $(X64_CLI_OBJS:.o=.d) $(X64_LIB_OBJS:.o=.d)

CFDOC_OBJS := build/doc/main.o build/doc/render.o build/index/catalog.o $(filter-out build/main.o build/lsp/server.o,$(CLI_OBJS))
-include build/doc/main.d build/doc/render.d build/index/catalog.d
cfdoc: $(CFDOC_OBJS) | $(CFPKG_TARGET)
	$(CC) $(CFLAGS) -o $@ $(CFDOC_OBJS) $(LDFLAGS)

.PHONY: docs
docs: cfdoc
	git ls-files -z -- include src tools bench benchmarks examples tests > build/cfdoc-files
	python3 tools/cfdoc_pack.py build/cfdoc < build/cfdoc-files

build/doc/render.o: build/doc/view.inc
build/doc/view.inc: src/doc/reader.js src/doc/view.js
	@mkdir -p $(@D)
	@sed 's/\\/\\\\/g; s/"/\\"/g; s/^/"/; s/$$/\\n"/' $^ > $@

$(TARGET): $(CLI_OBJS)
	$(CC) $(CFLAGS) -o $@ $(CLI_OBJS) $(LDFLAGS)

$(LIB_TARGET): $(LIB_ABI)
	ln -sfn $(LIB_ABI) $@

$(LIB_ABI): $(LIB_REAL)
	ln -sfn $(LIB_REAL) $@

$(LIB_REAL): $(LIB_OBJS) VERSION Makefile
	$(CC) $(CFLAGS) $(LIB_LDFLAGS) -o $@ $(LIB_OBJS)

ifeq ($(UNAME_S),Darwin)
build_x64:
	mkdir -p build_x64

build_x64/.cflags: FORCE | build_x64
	@printf '%s\n' '$(CPPFLAGS) $(FRONTEND_FLAGS) $(X64_CFLAGS)' > $@.tmp
	@if ! cmp -s $@.tmp $@ 2>/dev/null; then mv $@.tmp $@; else rm -f $@.tmp; fi

build_x64/%.o: src/%.c src/ir/cfabric_ir.h include/cfabric.h build_x64/.cflags | build_x64
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(FRONTEND_FLAGS) $(X64_CFLAGS) -Ibuild_x64 -c -o $@ $<

ifeq ($(LEGACY_MICRO),1)
build_x64/third_party/wren/%.o: third_party/wren/%.c src/ir/cfabric_ir.h include/cfabric.h build_x64/.cflags | build_x64
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(FRONTEND_FLAGS) $(X64_CFLAGS) -Ibuild_x64 -c -o $@ $<
endif

$(X64_TARGET): $(X64_CLI_OBJS)
	$(CC) $(X64_CFLAGS) -o $@ $(X64_CLI_OBJS) $(LDFLAGS)

$(X64_LIB_TARGET): $(X64_LIB_ABI)
	ln -sfn $(X64_LIB_ABI) $@

$(X64_LIB_ABI): $(X64_LIB_REAL)
	ln -sfn $(X64_LIB_REAL) $@

$(X64_LIB_REAL): $(X64_LIB_OBJS) VERSION Makefile
	$(CC) $(X64_CFLAGS) -dynamiclib -install_name @rpath/$(X64_LIB_ABI) $(DYLIB_VERSIONS) -o $@ $(X64_LIB_OBJS)

x64: $(X64_TARGET) $(X64_LIB_TARGET)
else
x64: all
endif

# x64 is part of the test matrix on Apple Silicon; build it so the x86-64 slice
# under Rosetta never runs stale code.
test: all x64
	$(if $(filter ada,$(FRONTENDS)),python3 tests/frontends/ada/test_ada.py)
	$(if $(and $(filter swift,$(FRONTENDS)),$(filter 1,$(LEGACY_MICRO))),sh tests/frontends/objc/test_objc.sh,@:)
	python3 tests/backends/test_syscalls.py
	python3 tests/backends/gpu/test_gpu_targets.py
	python3 tests/differential/run_tests.py --wasm
	python3 tests/backends/test_llvm.py $(FRONTENDS)
	python3 tests/integration/test_libcfabric.py
	python3 tests/integration/test_api_lifetime.py
	$(MAKE) test-session-workers
	$(MAKE) test-checked
	$(MAKE) test-cfpkg
	$(MAKE) test-lsp
	$(MAKE) test-cfdoc
	python3 tests/frontends/vala/test_vala.py
	$(if $(filter chapel,$(FRONTENDS)),python3 tests/frontends/chapel/test_chapel.py)
	$(if $(filter v,$(FRONTENDS)),python3 tests/frontends/v/test_v.py)
	$(if $(filter rust,$(FRONTENDS)),python3 tests/frontends/micro/test_microrust.py)
	python3 tests/frontends/ts/test_ts.py
	$(if $(filter swift,$(FRONTENDS)),python3 tests/frontends/swift/test_swift.py --tier fast,@:)
	$(if $(filter 1,$(LEGACY_MICRO)),python3 tests/frontends/micro/test_micro_java.py)
	$(if $(filter 1,$(LEGACY_MICRO)),python3 tests/frontends/micro/test_micro_dynamo.py)
	$(if $(filter 1,$(LEGACY_MICRO)),python3 tests/frontends/micro/test_micro_wren.py)
	$(if $(filter 1,$(LEGACY_MICRO)),python3 tests/frontends/wren/test_wrenvm.py)
	$(if $(filter 1,$(LEGACY_MICRO)),python3 tests/frontends/wren/test_wren_native.py)
	$(if $(filter tforth,$(FRONTENDS)),python3 tests/frontends/tforth/test_tforth.py)
	$(if $(filter qasm,$(FRONTENDS)),python3 tests/frontends/qasm/test_qasm.py)
	$(if $(filter lua,$(FRONTENDS)),python3 tests/frontends/lua/test_lua.py)
	$(if $(filter lua,$(FRONTENDS)),python3 tests/frontends/lua/test_native.py)
	$(if $(filter ruby,$(FRONTENDS)),python3 tests/frontends/ruby/test_ruby.py)
	$(if $(filter lisp,$(FRONTENDS)),python3 tests/frontends/lisp/test_lisp.py)
	$(if $(and $(filter c,$(FRONTENDS)),$(filter vala,$(FRONTENDS))),python3 tests/frontends/lean/test_lean_output.py)
	$(if $(filter cfperl,$(FRONTENDS)),python3 tests/frontends/cfperl/test_cfperl.py)
	$(if $(filter holyc,$(FRONTENDS)),python3 tests/frontends/holyc/test_holyc.py)
	$(if $(filter swift,$(FRONTENDS)),python3 tests/frontends/swift/test_swift.py --tier fast,@:)
	python3 tests/integration/test_pkgconfig.py
	python3 tests/backends/fpga/test_verilog_and_bm.py
	python3 tests/backends/rv64/test_rv64_qemu.py
	python3 tests/integration/test_tigr.py
	python3 tests/integration/test_juggler.py
	python3 tests/frontends/c/test_2d_arrays.py
	python3 tests/frontends/c/test_complex.py
	python3 tests/integration/test_ffi_surface.py
	python3 tests/backends/test_wasm.py
	python3 tests/backends/test_browser_targets.py $(FRONTENDS)
	python3 tests/integration/gameboy/test_gameboy.py
	python3 tests/integration/gameboy/test_gameboy_web.py
	python3 tests/frontends/c/test_include_limits.py
	python3 tests/frontends/c/test_pp_lines.py
	python3 tests/frontends/c/test_many_locals.py
	python3 tests/integration/test_hosted.py
	python3 tests/frontends/c/test_boundaries.py
	python3 tests/core/test_correctness_fixes.py
	python3 tests/core/test_sroa_objects.py
	python3 tests/core/test_timing.py
	python3 tests/frontends/c/test_redeclarations.py
	python3 tests/core/test_switch_dispatch.py
	python3 tests/core/test_safe_mode.py
	python3 tests/integration/test_tooling.py
	python3 tests/integration/test_dwarf.py
	$(MAKE) test-memory-analysis
	python3 tests/core/test_parallel.py
	python3 tests/linker/test_varargs.py
	python3 tests/linker/test_link.py
	python3 tests/linker/test_link_parallel.py
	python3 tests/fuzz/fuzz_diff.py --cases 6 --seed 20261129 --targets native,wasm

# Same suites as `test`, but independent ones run concurrently.  Every suite
# uses its own temp directory; this is the fast local gate.
.PHONY: test-memory-analysis
test-memory-analysis: | build
	$(CC) $(CPPFLAGS) $(FRONTEND_FLAGS) $(CFLAGS) -o build/test_memory_analysis tests/core/test_memory_analysis.c
	./build/test_memory_analysis

test-par: all x64
	python3 tools/run_suites.py

# Golden-output regression: freeze generated code for the whole corpus, then
# check it after a compiler change.  `--disasm` is deliberately not included
# (it embeds the randomised JIT slab address).
golden:
	python3 tools/golden.py --write .golden.txt

golden-check:
	python3 tools/golden.py --check .golden.txt

# Xtensa encoder round-trip against the Espressif assembler (the first
# milestone of the ESP32/S3 backend).  The Espressif toolchain is not a build
# dependency: without it the test skips (exit 77).  Point XTENSA_TOOLCHAIN at an
# install of `xtensa-esp-elf` to run it.
test-xtensa-enc:
	@python3 tests/backends/xtensa/test_xtensa_enc.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-z80-enc:
	@python3 tests/backends/z80/test_z80_enc.py

test-z80-cpc: $(TARGET)
	@python3 tests/backends/z80/test_z80_cpc.py

test-z80-msx2: $(TARGET)
	@python3 tests/backends/z80/test_z80_msx2.py

z80-mandelbrot: $(TARGET)
	@mkdir -p build/z80
	./$(TARGET) --arch=z80 -o build/z80/mandel_cpm.com examples/mandelbrot_z80.c
	./$(TARGET) --arch=z80 -o build/z80/mandel_spectrum.sna examples/mandelbrot_spectrum.c
	./$(TARGET) --arch=z80 -o build/z80/mandel_msx.rom examples/mandelbrot_msx.c

cpc-mandelbrot: $(TARGET)
	@mkdir -p build/cpc
	./$(TARGET) --cpc -o build/cpc/mandel_cpc.dsk examples/mandelbrot_cpc.c
	./$(TARGET) --cpc -o build/cpc/mandel_cpc.sna examples/mandelbrot_cpc.c

gb-mandelbrot: $(TARGET)
	@mkdir -p build/gb
	./$(TARGET) --arch=gb -o build/gb/mandel_gb.gb examples/mandelbrot_gb.c
	$(CC) -O2 -std=c99 examples/c/gameboy/gb_cli.c -o build/gb/gb_cli

test-6502-enc:
	@python3 tests/backends/6502/test_6502_enc.py

test-6502-bbc: $(TARGET)
	@python3 tests/backends/6502/test_6502_bbc.py

test-6502-atari: $(TARGET)
	@python3 tests/backends/6502/test_6502_atari.py

test-6502-nes: $(TARGET)
	@python3 tests/backends/6502/test_6502_nes.py

test-65816-emu:
	@python3 tests/backends/65816/test_65816_emu.py

test-65816-snes: $(TARGET)
	@python3 tests/backends/65816/test_65816_snes.py

test-6502-emu: $(TARGET)
	@python3 tests/backends/6502/test_6502_emu.py

6502-mandelbrot: $(TARGET)
	@mkdir -p build/6502
	./$(TARGET) --arch=6502 -o build/6502/mandel_c64.prg examples/mandelbrot_6502_c64.c
	./$(TARGET) --arch=6502 -o build/6502/mandel_apple2.a2 examples/mandelbrot_6502_apple2.c
	./$(TARGET) --arch=6502 -o build/6502/mandel_apple1.a1 examples/mandelbrot_6502_apple1.c
	./$(TARGET) --arch=6502 -o build/6502/mandel_apple1.mon examples/mandelbrot_6502_apple1.c

bbc-mandelbrot: $(TARGET)
	@mkdir -p build/bbc
	./$(TARGET) --arch=6502 -o build/bbc/mandel_bbc.ssd examples/mandelbrot_6502_bbc.c

atari-mandelbrot: $(TARGET)
	@mkdir -p build/atari
	./$(TARGET) --arch=6502 -o build/atari/mandel_atari.xex examples/mandelbrot_6502_atari800.c

nes-mandelbrot: $(TARGET)
	@mkdir -p build/nes
	./$(TARGET) --arch=6502 -o build/nes/mandel_nes.nes examples/mandelbrot_6502_nes.c

snes-mandelbrot: $(TARGET)
	@mkdir -p build/snes
	./$(TARGET) --arch=65816 -o build/snes/mandel_snes.sfc examples/mandelbrot_65816_snes.c

test-68k-enc:
	@python3 tests/backends/68k/test_68k_enc.py

test-68k-emu: $(TARGET)
	@python3 tests/backends/68k/test_68k_emu.py

# ARM32 (AArch32 ARMv7-A): A32 encoder diff against clang's assembler and the
# bare-metal differential probe under qemu-system-arm.  Missing tools skip (77).
test-arm32-enc:
	@python3 tests/test_arm32_enc.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-arm32-thumb-enc:
	@python3 tests/test_arm32_thumb_enc.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-arm32-qemu: $(TARGET)
	@python3 tests/test_arm32_qemu.py

test-rv32-qemu: $(TARGET)
	@python3 tests/test_rv32_qemu.py

# Bare-metal microkernel test OS under examples/microkernel, built and booted
# by `cfpkg kernel microkernel test` across rv64/rv32/arm32/x64 (missing QEMU
# binaries are reported as skipped).
test-microkernel: $(TARGET) $(CFPKG_TARGET)
	./$(CFPKG_TARGET) kernel microkernel test -j4

test-rv32-object: $(TARGET)
	@python3 tests/test_rv32_object.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-ppc32-qemu: $(TARGET)
	@python3 tests/test_ppc32_qemu.py

test-ppc32-object: $(TARGET)
	@python3 tests/test_ppc32_object.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-mips32-qemu: $(TARGET)
	@python3 tests/test_mips32_qemu.py

test-ps1: $(TARGET)
	@python3 tests/test_ps1.py

ps1-mandelbrot: $(TARGET)
	@mkdir -p build/ps1
	./$(TARGET) --arch=ps1 -o build/ps1/mandel.exe examples/mandelbrot_ps1.c

# Load the PS-X EXE in PCSX-Redux (override PCSX for another emulator).
PCSX ?= pcsx-redux
ps1-mandelbrot-run: ps1-mandelbrot
	$(PCSX) -exe build/ps1/mandel.exe -run

test-n64: $(TARGET)
	@python3 tests/test_n64.py

# libdragon's open-source IPL3 bootcode (prebuilt signed binaries live in
# boot/bin).  Cloned into build/ so no third-party bootcode is committed.
N64_IPL3 := build/n64/libdragon/boot/bin/ipl3_prod.z64
n64-ipl3:
	@mkdir -p build/n64
	@test -f $(N64_IPL3) || git clone --depth 1 https://github.com/n64brew/libdragon build/n64/libdragon

n64-mandelbrot: $(TARGET) n64-ipl3
	@mkdir -p build/n64
	./$(TARGET) --arch=n64 --n64-ipl3=$(N64_IPL3) -o build/n64/mandel.z64 examples/mandelbrot_n64.c

# Load the ROM in an N64 emulator (override N64_EMU for your emulator).
N64_EMU ?= mupen64plus
n64-mandelbrot-run: n64-mandelbrot
	$(N64_EMU) build/n64/mandel.z64

test-genesis: $(TARGET)
	@python3 tests/test_genesis.py

test-sh2-qemu: $(TARGET)
	@python3 tests/test_sh2_qemu.py

test-saturn: $(TARGET) test-sh2-qemu
	@python3 tests/test_saturn.py

saturn-mandelbrot: $(TARGET)
	@mkdir -p build/saturn
	./$(TARGET) --arch=saturn -o build/saturn/mandel.iso examples/mandelbrot_saturn.c
	./$(TARGET) --arch=saturn -o build/saturn/mandel.ss examples/mandelbrot_saturn.c

# Load the disc image in a Saturn emulator (override SATURN_EMU for your emulator).
SATURN_EMU ?= ymir
saturn-mandelbrot-run: saturn-mandelbrot
	$(SATURN_EMU) build/saturn/mandel.iso

genesis-mandelbrot: $(TARGET)
	@mkdir -p build/genesis
	./$(TARGET) --arch=genesis -o build/genesis/mandel.md examples/mandelbrot_genesis.c

# Load the ROM in a Genesis emulator (override GENESIS_EMU for your emulator).
GENESIS_EMU ?= blastem
genesis-mandelbrot-run: genesis-mandelbrot
	$(GENESIS_EMU) build/genesis/mandel.md

test-mips32-object: $(TARGET)
	@python3 tests/test_mips32_object.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-or1k-qemu: $(TARGET)
	@python3 tests/test_or1k_qemu.py

test-or1k-object: $(TARGET)
	@python3 tests/test_or1k_object.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-arm32-object: $(TARGET)
	@python3 tests/test_arm32_object.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-arm32: test-arm32-enc test-arm32-thumb-enc test-arm32-qemu test-arm32-object

test-loongarch64: $(TARGET)
	@mkdir -p build/loongarch64
	$(CC) -Isrc/arch tests/backends/loongarch64/enc.c -o build/loongarch64/enc
	@build/loongarch64/enc
	@python3 tests/backends/loongarch64/test_loongarch64.py

# s390x: encoder diff against llvm-mc, ELF64 object structure, and image runs
# under the in-tree interpreter (no qemu-s390x user mode on macOS).
test-s390x-enc: $(TARGET)
	@python3 tests/test_s390x_enc.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-s390x-object: $(TARGET)
	@python3 tests/test_s390x_object.py
	@python3 tests/test_s390x_literals.py

test-s390x-image: $(TARGET)
	@python3 tests/test_s390x_image.py

test-s390x-link: $(TARGET)
	@python3 tests/test_s390x_link.py

test-s390x: test-s390x-enc test-s390x-object test-s390x-image test-s390x-link

# Cross-target coverage matrix (tests/coverage/target_matrix.py): compile every
# tests/programs program on every 32-bit target, or run them under QEMU with
# the bare-metal runtime.
test-coverage: $(TARGET)
	@python3 tests/coverage/target_matrix.py

test-coverage-run: $(TARGET)
	@python3 tests/coverage/target_matrix.py --run

# Digital PDP-11: encoder golden vectors plus the integer C subset running in
# the in-tree interpreter (no external emulator required).
test-pdp11-enc:
	@python3 tests/backends/pdp11/test_pdp11_enc.py

test-pdp11-emu: $(TARGET)
	@python3 tests/backends/pdp11/test_pdp11_emu.py

# RT-11 memory images (`-o *.sav`): the container, the RT-11 stub and the
# EMT 340/341/350 console calls, run in the in-tree interpreter.
test-pdp11-sav: $(TARGET)
	@python3 tests/backends/pdp11/test_pdp11_sav.py

# The same images on SIMH's pdp11, an independent implementation.  SIMH is not
# a build dependency: skips (77) when `pdp11` is not installed.  Point
# SIMH_PDP11 at a build outside PATH.
test-pdp11-simh: $(TARGET)
	@python3 tests/backends/pdp11/test_pdp11_simh.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-pdp11: test-pdp11-enc test-pdp11-emu test-pdp11-sav test-pdp11-simh

pdp11-example: $(TARGET)
	@mkdir -p build/pdp11
	./$(TARGET) --arch=pdp11 -o build/pdp11/hello.bin examples/hello_pdp11.c
	./$(TARGET) --arch=pdp11 -o build/pdp11/hello.lda examples/hello_pdp11.c
	./$(TARGET) --arch=pdp11 -o build/pdp11/hello.sav examples/hello_pdp11.c

pdp11-mandelbrot: $(TARGET)
	@mkdir -p build/pdp11
	./$(TARGET) --arch=pdp11 -o build/pdp11/mandel.bin examples/mandelbrot_pdp11.c
	./$(TARGET) --arch=pdp11 -o build/pdp11/mandel.sav examples/mandelbrot_pdp11.c

# Render the demo's real terminal output to docs/img/mandel_pdp11.png.
# Needs Pillow (`python3 -m pip install pillow`).
pdp11-screenshot:
	@python3 tools/pdp11_screenshot.py

test-avr: $(TARGET)
	@python3 tests/backends/avr/test_avr.py

# Motorola 6809 / Vectrex: encoder golden vectors and the integer C subset
# running on the in-tree Vectrex interpreter (BIOS vector calls stubbed).
test-6809-enc:
	@python3 tests/backends/6809/test_6809_enc.py

test-6809-emu: $(TARGET)
	@python3 tests/backends/6809/test_6809_emu.py

test-6809: test-6809-enc test-6809-emu

6809-mandelbrot: $(TARGET)
	@mkdir -p build/6809
	./$(TARGET) --arch=6809 -o build/6809/mandel.vec examples/mandelbrot_6809_vectrex.c

# Intel 8086 / MS-DOS real-mode .COM images, executed in QEMU's real mode via
# a boot shim with a minimal INT 21h.  Needs nasm + qemu-system-i386; skips
# (77) without them.
test-8086-emu: $(TARGET)
	@python3 tests/backends/8086/test_8086_emu.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

# The same .COM images under DOSBox with real MS-DOS INT 21h.  Skips (77)
# when dosbox is not installed.
test-8086-dosbox: $(TARGET)
	@python3 tests/backends/8086/test_8086_dosbox.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-8086: test-8086-emu test-8086-dosbox

# MS-DOS 32-bit protected-mode MZ target (.EXE, direct GDT/CR0 switch, no
# DPMI host).  Skips (77) when dosbox is not installed.
test-dos32-dosbox: $(TARGET)
	@python3 tests/backends/dos32/test_dos32_dosbox.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

test-console-images: $(TARGET)
	@python3 tests/backends/dos32/test_console_images.py

test-dos32: test-console-images test-dos32-dosbox

gb-dos: $(TARGET)
	@mkdir -p build/gb
	./$(TARGET) --target=i386-dos -o build/gb/GBDOS.EXE examples/c/gameboy/gb_dos.c

dos32-mandelbrot: $(TARGET)
	@mkdir -p build/dos32
	./$(TARGET) --target=i386-dos -o build/dos32/MANDEL.EXE examples/mandelbrot_dos32.c

dos32-mandelbrot-run: dos32-mandelbrot
	dosbox -c "mount c $(CURDIR)/build/dos32" -c "c:" \
	       -c "MANDEL.EXE hold" -c "exit" -exit

8086-example: $(TARGET)
	@mkdir -p build/8086
	./$(TARGET) --arch=8086 -o build/8086/hello.com examples/hello_8086.c
	./$(TARGET) --arch=8086 -o build/8086/hello.exe examples/hello_8086.c

68k-mandelbrot: $(TARGET)
	@mkdir -p build/68k
	./$(TARGET) --arch=68000 -o build/68k/mandel_atari.tos examples/mandelbrot_68k_atari.c
	./$(TARGET) --arch=68000 -o build/68k/mandel_amiga.adf examples/mandelbrot_68k_amiga.c

# End-to-end ESP32/Xtensa images under QEMU's `sim` machine.  QEMU is not a
# build dependency; without it (or before building) the test skips (77).
test-xtensa-qemu: all
	@python3 tests/backends/xtensa/test_xtensa_qemu.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

# Before/after code size for every target that honours --density.
density-report: all
	@python3 tools/density_report.py

# RV64 Linux user-mode under qemu-riscv64.  Needs a riscv64 build of cfabric
# (make CC=riscv64-linux-gnu-gcc) and qemu-user, so it skips (77) elsewhere.
test-rv64-linux:
	@python3 tests/backends/rv64/test_rv64_linux.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

# RV64C encoders vs LLVM's assembler (skips 77 without llvm-mc).
test-rv64-enc:
	@python3 tests/backends/rv64/test_rv64_enc.py; rc=$$?; \
	if [ $$rc -ne 0 ] && [ $$rc -ne 77 ]; then exit $$rc; fi

# Every optional-tool oracle in one target: both encoder oracles and both
# bare-metal QEMU suites.  A missing toolchain/QEMU skips with 77 and does not
# fail the aggregate; a real mismatch does.  The density report runs last so
# every compact-encoding target is exercised too.
test-oracles: all
	@rc=0; \
	for t in tests/backends/xtensa/test_xtensa_enc.py tests/backends/rv64/test_rv64_enc.py \
	         tests/backends/rv64/test_rv64_qemu.py tests/backends/xtensa/test_xtensa_qemu.py \
	         tests/backends/8086/test_8086_emu.py \
	         tests/test_arm32_enc.py tests/test_arm32_qemu.py; do \
	    python3 $$t; r=$$?; \
	    if [ $$r -ne 0 ] && [ $$r -ne 77 ]; then rc=$$r; break; fi; \
	done; \
	if [ $$rc -ne 0 ]; then exit $$rc; fi
	@python3 tools/density_report.py >/dev/null
	@echo "oracle suites passed (optional tools may have skipped)"

test-gpu: all
	python3 tests/backends/gpu/test_cuda_tiles.py
	python3 tests/backends/gpu/test_ptx.py
	python3 tests/backends/gpu/test_gpu_targets.py

bench-gpu: all
	python3 bench/gpu_vs_cpu.py

bench-chapel-metal: all
	python3 bench/chapel_metal.py

bench-cpu-gpu-matrix: all
	python3 bench/cpu_gpu_matrix.py

bench-pi-digits: all
	python3 bench/pi_digits.py

bench-gpu-examples: all
	python3 bench/gpu_examples.py

bench-gpu-batch: all
	python3 bench/gpu_batch.py

GPU_COMPILE_CASES ?= 32:32 1024:8 1024:64 4096:64
GPU_COMPILE_PROFILE_CASES ?= 32:32 1024:8 1024:64 4096:64 65536:8
GPU_COMPILE_SPECIALIZE_CASES ?= 1024:8 1024:64 4096:64 65536:8
GPU_COMPILE_SAMPLES ?= 21
GPU_COMPILE_WORKERS ?= 8
GPU_OBJECT_ARGS ?=
NVCC ?= nvcc
GPU_COMPILE_CUDA_FLAGS ?= -arch=native

GPU_COMPILE_INPUTS := bench/gpu_compile_demo.c bench/gpu_compile_fold.h \
                      bench/gpu_compile_specialize.inc bench/gpu_compile_cuda.h $(LIB_TARGET)

ifeq ($(UNAME_S)-$(UNAME_M),Darwin-arm64)
GPU_COMPILE_DEMO := build/gpu_compile_demo
build/gpu_compile_demo: $(GPU_COMPILE_INPUTS) | build
	$(CC) $(CFLAGS) -o $@ $< -L. -lcfabric -Wl,-rpath,@loader_path/..
else ifeq ($(UNAME_S),Linux)
GPU_COMPILE_BACKEND ?= $(if $(shell command -v $(NVCC) 2>/dev/null),cuda,cpu)
GPU_COMPILE_DEMO := build/gpu_compile_$(GPU_COMPILE_BACKEND)

build/gpu_compile_cpu: $(GPU_COMPILE_INPUTS) | build
	$(CC) $(CFLAGS) -o $@ $< -pthread -L. -lcfabric -Wl,-rpath,'$$ORIGIN/..'

build/gpu_compile_cuda_host.o: $(GPU_COMPILE_INPUTS) | build
	$(CC) $(CFLAGS) -DCF_BENCH_CUDA -o $@ -c $< -pthread

build/gpu_compile_cuda_device.o: bench/gpu_compile_cuda.cu bench/gpu_compile_cuda.h bench/gpu_compile_fold.h | build
	$(NVCC) -O3 $(GPU_COMPILE_CUDA_FLAGS) -o $@ -c $<

build/gpu_compile_cuda: build/gpu_compile_cuda_host.o build/gpu_compile_cuda_device.o $(LIB_TARGET)
	$(NVCC) -o $@ $(filter %.o,$^) -Xcompiler=-pthread -L. -lcfabric -Xlinker=-rpath -Xlinker='$$ORIGIN/..'
endif

ifdef GPU_COMPILE_DEMO
bench-gpu-compile: $(GPU_COMPILE_DEMO)
	@for workload in $(GPU_COMPILE_CASES); do \
		GPU_COMPILE_WORKERS=$(GPU_COMPILE_WORKERS) ./$(GPU_COMPILE_DEMO) "$${workload%:*}" "$${workload#*:}" "$(GPU_COMPILE_SAMPLES)" || exit; \
	done

ifneq ($(GPU_COMPILE_BACKEND),cpu)
profile-gpu-compile: $(GPU_COMPILE_DEMO)
	@for workload in $(GPU_COMPILE_PROFILE_CASES); do \
		GPU_COMPILE_WORKERS=$(GPU_COMPILE_WORKERS) ./$(GPU_COMPILE_DEMO) "$${workload%:*}" "$${workload#*:}" "$(GPU_COMPILE_SAMPLES)" --profile || exit; \
	done
else
profile-gpu-compile:
	@printf '%s\n' 'SKIP: CUDA profiling requires nvcc and a CUDA GPU'
endif
else
bench-gpu-compile profile-gpu-compile:
	@printf '%s\n' 'SKIP: the GPU compiler-pass experiment requires Linux or Apple Silicon macOS'
endif

ifneq ($(filter Darwin-arm64 Linux-aarch64 Linux-arm64,$(UNAME_S)-$(UNAME_M)),)
bench-gpu-objects: $(GPU_COMPILE_DEMO) $(TARGET)
	python3 bench/gpu_compile_objects.py --runner $(GPU_COMPILE_DEMO) --driver ./$(TARGET) \
		$(if $(filter cpu,$(GPU_COMPILE_BACKEND)),,--gpu) $(GPU_OBJECT_ARGS)
else
bench-gpu-objects:
	@printf '%s\n' 'SKIP: object generation requires Linux or macOS ARM64'
endif

ifeq ($(UNAME_S)-$(UNAME_M),Darwin-arm64)
specialize-gpu-compile: build/gpu_compile_demo
	@for workload in $(GPU_COMPILE_SPECIALIZE_CASES); do \
		GPU_COMPILE_WORKERS=$(GPU_COMPILE_WORKERS) ./build/gpu_compile_demo "$${workload%:*}" "$${workload#*:}" "$(GPU_COMPILE_SAMPLES)" --specialize || exit; \
	done
else
specialize-gpu-compile:
	@printf '%s\n' 'SKIP: specialization profiling requires Apple Silicon macOS'
endif

bench-cpu-gpu-parallel: all
	python3 bench/cpu_gpu_parallel.py

bench-cpu-gpu-parallel-hip: all
	python3 bench/cpu_gpu_parallel.py --target hip

bench-gpu-kernels: all
	python3 bench/gpu_kernels.py

bench-gpu-all-kernels: all
	python3 bench/gpu_all_kernels.py

# Portable subset: the native differential suite plus every script that runs
# without macOS-only hosts or optional tools (QEMU, Verilator, Chromium, SDL2).
# This is the Linux CI gate; `make test` is the full macOS matrix.
test-vala: all
	python3 tests/frontends/vala/test_vala.py

test-v: all
	python3 tests/frontends/v/test_v.py

V_TEST_JOBS ?= 1
V_TEST_TIMEOUT ?= 15
V_TEST_REPORT ?= build/v-upstream.jsonl
V_TEST_REPORT_ONLY ?= 0
test-v-upstream: $(TARGET)
	$(if $(filter v,$(FRONTENDS)),,$(error test-v-upstream requires the V frontend in FRONTENDS))
	$(if $(strip $(VROOT)),,$(error set VROOT to a V source checkout))
	python3 tests/frontends/v/run_upstream.py --compiler "./$(TARGET)" --vroot "$(VROOT)" \
		$(if $(filter 1,$(V_TEST_REPORT_ONLY)),--report-only) \
		--jobs "$(V_TEST_JOBS)" --timeout "$(V_TEST_TIMEOUT)" --report "$(V_TEST_REPORT)"

test-ts: all
	python3 tests/frontends/ts/test_ts.py

# Stable-ABI CPython extension builder (--build-py-ext) across native frontends.
test-py-ext: all
	python3 tests/frontends/python/test_py_ext_multilang.py

# Synthesized runtime capabilities (src/ir/rt_caps.c): catalog, native JIT, and
# the same nodes through Verilator when it is installed.
test-rt: all
	python3 tests/rt/test_rt_caps.py

# Phase D: a channel between two FSMDs (port capability + cf_fifo module).
test-fifo: all
	python3 tests/backends/fpga/test_fifo.py

# Phase G: the scheduler's decision over three queues, four native threads and RTL.
test-sched: all
	python3 tests/backends/fpga/test_sched.py

# Kernel-level HLS: C through --verilog and Verilator, plus synthesis numbers.
test-fpga-hls: all
	python3 tests/backends/fpga/test_fpga_hls.py

test-tforth: all
	python3 tests/frontends/tforth/test_tforth.py

test-qasm: all
	$(if $(filter qasm,$(FRONTENDS)),,$(error test-qasm requires the qasm frontend in FRONTENDS))
	python3 tests/frontends/qasm/test_qasm.py

# Cross-check amplitudes against itsubaki/qasm (optional Go oracle):
#   git clone --depth 1 https://github.com/itsubaki/qasm && (cd qasm && go build -o /tmp/qasm-go .)
#   make test-qasm-oracle QASM_ORACLE=/tmp/qasm-go
test-qasm-oracle: all
	@test -n "$(QASM_ORACLE)" || { echo "set QASM_ORACLE to a built itsubaki/qasm binary" >&2; exit 1; }
	QASM_ORACLE="$(QASM_ORACLE)" python3 tests/frontends/qasm/oracle_itsubaki.py

# Run the unmodified upstream itsubaki testdata/svg files (optional checkout):
#   make test-qasm-itsubaki QASM_ORACLE=/tmp/qasm-go ITSIBAKI_DIR=/tmp/qasm-src
test-qasm-itsubaki: all
	@test -n "$(QASM_ORACLE)" || { echo "set QASM_ORACLE to a built itsubaki/qasm binary" >&2; exit 1; }
	@test -n "$(ITSUBAKI_DIR)" || { echo "set ITSUBAKI_DIR to an itsubaki/qasm checkout" >&2; exit 1; }
	QASM_ORACLE="$(QASM_ORACLE)" python3 tests/frontends/qasm/oracle_itsubaki.py --itsubaki-dir "$(ITSUBAKI_DIR)"

test-holyc: all
	$(if $(filter holyc,$(FRONTENDS)),,$(error test-holyc requires the HolyC frontend in FRONTENDS))
	python3 tests/frontends/holyc/test_holyc.py

AHOLYC_ROOT ?= ../aholyc
test-holyc-upstream: $(TARGET)
	$(if $(filter holyc,$(FRONTENDS)),,$(error test-holyc-upstream requires the HolyC frontend in FRONTENDS))
	python3 tests/frontends/holyc/run_upstream.py "$(AHOLYC_ROOT)" $(if $(filter c,$(FRONTENDS)),--with-c)

HOLYC_LANG_ROOT ?= ../holyc-lang
.PHONY: test-holyc-lang
test-holyc-lang: $(TARGET)
	$(if $(filter holyc,$(FRONTENDS)),,$(error test-holyc-lang requires the HolyC frontend in FRONTENDS))
	python3 tests/frontends/holyc/run_holyc_lang.py "$(HOLYC_LANG_ROOT)"

# Lisp source through the compiler: compile-time reader, native JIT, Verilog HLS.
test-lisp: all
	python3 tests/frontends/lisp/test_lisp.py

test-lean: all
	python3 tests/frontends/lean/test_lean_output.py

# CFPerl frontend and runtime tests.
.PHONY: test-miniperl
test-miniperl: test-cfperl
test-cfperl: all
	python3 tests/frontends/cfperl/test_benchmark_readme.py
	python3 tests/frontends/cfperl/test_cfperl.py

.PHONY: test-objc
test-objc: cfabric
	sh tests/frontends/objc/test_objc.sh

.PHONY: test-ada
test-ada: $(TARGET)
	python3 tests/frontends/ada/test_ada.py

# Swift source through the compiler: direct IR lowering, native checksums.
# Verilator and Yosys run in separate tiers (parallel/content-addressed cache).
SWIFT_TEST_JOBS ?= 4
# CFabric compiles the Swift sources and the C bridge. The system linker
# is needed only for a caller, which shares the Swift compilation unit.
PMAI_DIR ?= ../pmai
MAICORE_SOURCES = $(PMAI_DIR)/MaiCore/Sources
.PHONY: maicore
maicore: $(TARGET)
	@mkdir -p build
	./$(TARGET) -I "$(MAICORE_SOURCES)/CMaiWinHTTP/include" -c -o build/mai_winhttp.o "$(MAICORE_SOURCES)/CMaiWinHTTP/mai_winhttp.c"
ifeq ($(strip $(MAICORE_MAIN)),)
	./$(TARGET) --grow-buffers -I "$(MAICORE_SOURCES)" -c -o build/MaiCore.o "$(MAICORE_SOURCES)"/MaiCore/*.swift
else
	./$(TARGET) --grow-buffers -I "$(MAICORE_SOURCES)" -c -o build/MaiCore-main.o "$(MAICORE_SOURCES)"/MaiCore/*.swift "$(MAICORE_MAIN)"
	$(CC) build/MaiCore-main.o build/mai_winhttp.o -framework Foundation -framework CoreFoundation -lobjc -o build/maicore-main
endif

# Compile the actual pmai entry point and follow its Swift source imports.
# Only source trees are read from the dependency checkout directory.
PMAI_CHECKOUTS ?= $(PMAI_DIR)/MaiCore/.build/checkouts
# Swift Crypto's source implementation avoids importing a binary CryptoKit module.
PMAI_SWIFT_FLAGS ?= -DCRYPTO_IN_SWIFTPM -DCRYPTO_IN_SWIFTPM_FORCE_BUILD_API
PMAI_SWIFT_PACKAGES = swift-crypto swift-nio swift-qrcode-generator swift-asn1
.PHONY: pmai-cli-object
pmai-cli-object: $(TARGET)
	@mkdir -p build
	@set -e; for bridge in process terminal windows_terminal; do \
		./$(TARGET) -I "$(MAICORE_SOURCES)/CMaiTerminal/include" -c \
			-o "build/mai_$$bridge.o" "$(MAICORE_SOURCES)/CMaiTerminal/$$bridge.c"; \
	done
	./$(TARGET) -I "$(MAICORE_SOURCES)/CMaiWinHTTP/include" -c -o build/mai_winhttp.o "$(MAICORE_SOURCES)/CMaiWinHTTP/mai_winhttp.c"
	./$(TARGET) --grow-buffers -I "$(MAICORE_SOURCES)" \
		$(PMAI_SWIFT_FLAGS) $(foreach package,$(PMAI_SWIFT_PACKAGES),-I "$(PMAI_CHECKOUTS)/$(package)/Sources") \
		-I "$(PMAI_CHECKOUTS)/swift-crypto/Sources/CXKCP/include" \
		-I "$(PMAI_CHECKOUTS)/swift-crypto/Sources/CCryptoBoringSSL/include" \
		-c -o build/MaiCommand.o "$(MAICORE_SOURCES)/MaiCommand/Main.swift"

test-swift: all
	python3 tests/frontends/swift/test_swift.py --tier fast
test-swift-rtl: all
	python3 tests/frontends/swift/test_swift.py --tier rtl --jobs $(SWIFT_TEST_JOBS)
test-swift-synth: all
	python3 tests/frontends/swift/test_swift.py --tier synth --jobs $(SWIFT_TEST_JOBS)
	python3 tests/performance/rtl_budgets.py
test-swift-all: all
	python3 tests/frontends/swift/test_swift.py --tier all --jobs $(SWIFT_TEST_JOBS)
test-rust: all
	python3 tests/frontends/micro/test_microrust.py
	python3 tests/frontends/rust/test_book.py
.PHONY: test-rust-book
test-rust-book: $(TARGET)
	python3 tests/frontends/rust/test_book.py

.PHONY: test-cfdoc
test-cfdoc: cfdoc
	python3 tests/integration/test_cfdoc.py "$(filter c,$(FRONTENDS))"

# Protocol tests use the ordinary CLI, and exercise C and TypeScript when enabled.
.PHONY: test-lsp
test-lsp: $(TARGET) $(CFPKG_TARGET)
	python3 tests/integration/test_lsp.py "$(filter c ts,$(FRONTENDS))"

# Rust specification conformance (https://github.com/lccc-project/rust-spec-conformance).
# The pinned suite is cloned into build/rust-spec-conformance and driven
# through cfpkg; see tests/frontends/rust/run_spec.py.
fetch-rust-spec:
	python3 tests/frontends/rust/run_spec.py --fetch-only

test-rust-spec: $(TARGET) $(CFPKG_TARGET)
	python3 tests/frontends/rust/run_spec.py

# ctrs conformance corpus (https://github.com/brson/ctrs): 2015-era Rust
# tests grouped by version and source.  Much larger than the spec suite, so
# runs are subset by group and capped; see tests/frontends/rust/run_ctrs.py.
CTRS_LIMIT ?= 1270
# Sampled triage runs by default: always-run regression files plus
# this many random files from the pool. CTRS_SAMPLE=0 runs the
# whole pool; CTRS_SEED pins the random selection.
CTRS_SAMPLE ?= 50
CTRS_SEED   ?=
CTRS_JOBS   ?= 4
CTRS_ARGS  ?=
fetch-ctrs:
	python3 tests/frontends/rust/run_ctrs.py --fetch-only

# Full corpus (thousands of files, hours) when run unfiltered.
# Sampled by default like test-ctrs-run-pass (CTRS_SAMPLE random
# files + always-run list); pass --sample 0 via CTRS_ARGS for a
# complete run, e.g. CTRS_ARGS="--sample 0".
test-ctrs: $(TARGET) $(CFPKG_TARGET)
	python3 tests/frontends/rust/run_ctrs.py --sample $(CTRS_SAMPLE) \
		--always-file tests/frontends/rust/ctrs_always.txt \
		$(if $(CTRS_SEED),--seed $(CTRS_SEED),) --jobs $(CTRS_JOBS) $(CTRS_ARGS)

# The triage default: always-run regression files (full pool, so
# late-alphabet guards count) plus a random sample (CTRS_SAMPLE).
# For a full run: make test-ctrs-run-pass CTRS_SAMPLE=0
test-ctrs-run-pass: $(TARGET) $(CFPKG_TARGET)
	python3 tests/frontends/rust/run_ctrs.py --version 1.1.0 --group run-pass \
		--limit $(CTRS_LIMIT) --sample $(CTRS_SAMPLE) \
		--always-file tests/frontends/rust/ctrs_always.txt \
		$(if $(CTRS_SEED),--seed $(CTRS_SEED),) --jobs $(CTRS_JOBS) $(CTRS_ARGS)

test-cfpkg: $(CFPKG_TARGET) $(CFPKG_SELFTEST)
	python3 tests/cfpkg/test_cfpkg.py
	python3 tests/cfpkg/native.py
	python3 tests/cfpkg/fmt.py

# Self-hosting gate: compile every translation unit of the compiler with the
# compiler itself (tests/selfhost/test_selfhost.py).  The flags mirror the ones
# the C toolchain gets above, because a unit that only compiles with a different
# set of -D/-I is not self-hosted.  A `--link` compile never sets CLI_HOSTED, so
# the preprocessor's hosted block leaves __APPLE__/__MACH__ to the toolchain;
# pass them here or src/main.c drops its whole POSIX half.
SELFHOST_FLAGS := $(FRONTEND_FLAGS) -D_GNU_SOURCE --grow-buffers \
                  -Isrc -Isrc/ir -Isrc/frontend -Isrc/arch -Isrc/gpu -Isrc/fpga \
                  -Isrc/micro -Isrc/link -Iinclude -Ibuild
ifeq ($(LEGACY_MICRO),1)
    SELFHOST_FLAGS += -Ithird_party/wren/src/include -Ithird_party/wren/src/vm \
                      -Ithird_party/wren/src/optional
endif
ifeq ($(UNAME_S),Darwin)
    SELFHOST_FLAGS += -D__APPLE__=1 -D__MACH__=1
endif
ifeq ($(UNAME_M),x86_64)
    # Large compiler sources exceed one IR pool. On x86-64, serial object
    # batching is opt-in. The self-host harness already parallelizes files.
    test-selfhost: export CF_OBJECT_JOBS ?= 1
endif
test-selfhost: $(TARGET)
	python3 tests/selfhost/test_selfhost.py --cc ./$(TARGET) \
	    --cflags '$(SELFHOST_FLAGS)' --smoke tests/programs/01_arith_and_unsigned.c \
	    $(CLI_SRCS)

.PHONY: bench-ruby
bench-ruby: $(TARGET) $(LIB_TARGET)
	python3 bench/ruby/compare.py

.PHONY: test-ruby
test-ruby: $(TARGET) $(LIB_TARGET)
	python3 tests/frontends/ruby/test_ruby.py

.PHONY: test-lua
test-lua: $(TARGET) $(LIB_TARGET)
	python3 tests/frontends/lua/test_lua.py
	python3 tests/frontends/lua/test_native.py

test-micro-q2: all
	python3 tests/frontends/micro/test_micro_q2.py
test-dynamo: all
	python3 tests/frontends/micro/test_micro_dynamo.py
test-micro-malformed: all
	python3 tests/fuzz/fuzz_micro.py --cases 120
test-rtl-budgets: all
	python3 tests/performance/rtl_budgets.py

CHECKED_TEST_OBJS := $(if $(filter 1,$(CHECKED_C)),,build/ir/checked.o)
build/test_checked_ir build/test_checked_cleanup build/test_checked_borrows build/test_checked_heap: build/%: tests/core/checked/%.c $(CHECKED_TEST_OBJS) $(LIB_TARGET)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $< $(CHECKED_TEST_OBJS) ./$(LIB_TARGET) -Wl,-rpath,'$(CURDIR)'

test-checked: build/test_checked_ir build/test_checked_cleanup build/test_checked_borrows build/test_checked_heap $(TARGET)
	python3 tests/core/checked/test_checked_ir.py build/test_checked_ir --cleanup-fixture build/test_checked_cleanup --heap-fixture build/test_checked_heap --compiler ./$(TARGET) $(if $(filter 1,$(CHECKED_C)),,--disabled)
	env -u CF_NO_OPT ./build/test_checked_borrows
	CF_NO_OPT=1 ./build/test_checked_borrows

.PHONY: test-bpf
test-bpf: $(TARGET)
	python3 tests/backends/test_bpf.py

test-llvm: $(TARGET)
	python3 tests/backends/test_llvm.py $(FRONTENDS)

.PHONY: test-llvm-diff test-llvm-holyc-upstream
test-llvm-diff: $(TARGET)
	$(if $(filter c,$(FRONTENDS)),,$(error test-llvm-diff requires the C frontend in FRONTENDS))
	python3 tests/differential/run_tests.py --llvm

test-llvm-holyc-upstream: $(TARGET)
	$(if $(filter holyc,$(FRONTENDS)),,$(error test-llvm-holyc-upstream requires the HolyC frontend in FRONTENDS))
	python3 tests/frontends/holyc/run_upstream.py "$(AHOLYC_ROOT)" --llvm --with-c

test-jvm: all
	python3 tests/test_jvm_target.py

# The differential corpus through --jvm vs clang.  Prints the supported count
# and groups the unsupported programs by the feature they need.  The same
# corpus then runs again through the method splitter at a tiny budget, which
# is the only way the state-array trampoline sees every construct.
test-jvm-diff: all
	python3 tests/jvm_diff.py
	python3 tests/jvm_diff.py --split=64

# JVM target benchmark: CFabric --jvm vs javac vs the native JIT vs clang.
# Needs a JDK (JAVA_HOME or a Homebrew openjdk); see bench/jvm/run.py.
bench-jvm: all
	python3 bench/jvm/run.py

test-wren: all
	python3 tests/frontends/micro/test_micro_wren.py

test-wrenvm: all
	python3 tests/frontends/wren/test_wrenvm.py

test-wren-native: all
	python3 tests/frontends/wren/test_wren_native.py

bench-wren: all
	python3 bench/benchmark_wren.py --runs 7

# Optional external C conformance suite (clones c-testsuite into build/ on first run):
test-c-testsuite: all
	python3 tests/external/c-testsuite/run.py

# Optional external C compatibility suite (clones compiler-test-suite into build/ on first run):
test-compiler-test-suite: all
	python3 tests/external/compiler-test-suite/run.py

# Optional external C++ compatibility suite (Manual-subset direct-IR frontend):
test-compiler-test-suite-cpp: all
	python3 tests/external/compiler-test-suite-cpp/run.py

test-cpp: all
	python3 tests/frontends/cpp/test_cpp.py

test-cpp-matrix: all
	python3 tests/frontends/cpp/test_cpp_matrix.py

test-portable: all
	python3 tests/backends/test_syscalls.py
	python3 tests/core/test_target_triples.py
	python3 tests/linker/test_elf_selfcontained.py
	python3 tests/linker/test_bsd_elf.py
	python3 tests/linker/test_bsd_vm_helpers.py
	python3 tests/linker/test_macho_selfcontained.py
	python3 tests/linker/test_hosted_internal.py
	$(MAKE) test-checked
	$(MAKE) test-rt
	$(MAKE) test-sched
	$(MAKE) test-cfpkg
	$(MAKE) test-lsp
	$(MAKE) test-cfdoc
	python3 tests/test_jvm_target.py
	python3 tests/jvm_diff.py
	python3 tests/frontends/vala/test_vala.py
	$(if $(filter cpp,$(FRONTENDS)),python3 tests/frontends/cpp/test_cpp.py)
	$(if $(filter chapel,$(FRONTENDS)),python3 tests/frontends/chapel/test_chapel.py)
	$(if $(filter v,$(FRONTENDS)),python3 tests/frontends/v/test_v.py)
	$(if $(filter rust,$(FRONTENDS)),python3 tests/frontends/micro/test_microrust.py)
	python3 tests/frontends/ts/test_ts.py
	python3 tests/frontends/python/test_py_ext_multilang.py
	$(if $(filter 1,$(LEGACY_MICRO)),python3 tests/frontends/micro/test_micro_java.py)
	$(if $(filter 1,$(LEGACY_MICRO)),python3 tests/frontends/micro/test_micro_dynamo.py)
	$(if $(filter tforth,$(FRONTENDS)),python3 tests/frontends/tforth/test_tforth.py)
	$(if $(filter qasm,$(FRONTENDS)),python3 tests/frontends/qasm/test_qasm.py)
	$(if $(filter lua,$(FRONTENDS)),python3 tests/frontends/lua/test_lua.py)
	$(if $(filter lua,$(FRONTENDS)),python3 tests/frontends/lua/test_native.py)
	$(if $(filter ruby,$(FRONTENDS)),python3 tests/frontends/ruby/test_ruby.py)
	$(if $(filter lisp,$(FRONTENDS)),python3 tests/frontends/lisp/test_lisp.py)
	$(if $(and $(filter c,$(FRONTENDS)),$(filter vala,$(FRONTENDS))),python3 tests/frontends/lean/test_lean_output.py)
	$(if $(filter cfperl,$(FRONTENDS)),python3 tests/frontends/cfperl/test_cfperl.py)
	$(if $(filter holyc,$(FRONTENDS)),python3 tests/frontends/holyc/test_holyc.py)
	python3 tests/integration/test_pkgconfig.py
	python3 tests/backends/gpu/test_gpu_targets.py
	python3 tests/differential/run_tests.py
	python3 tests/frontends/c/test_boundaries.py
	python3 tests/core/test_correctness_fixes.py
	python3 tests/core/test_sroa_objects.py
	python3 tests/core/test_timing.py
	python3 tests/frontends/c/test_redeclarations.py
	python3 tests/core/test_switch_dispatch.py
	python3 tests/core/test_safe_mode.py
	python3 tests/frontends/c/test_2d_arrays.py
	python3 tests/frontends/c/test_complex.py
	python3 tests/integration/test_ffi_surface.py
	python3 tests/frontends/c/test_include_limits.py
	python3 tests/frontends/c/test_pp_lines.py
	python3 tests/frontends/c/test_many_locals.py
	python3 tests/core/test_parallel.py
	python3 tests/integration/gameboy/test_gameboy.py
	python3 tests/integration/test_juggler.py
	python3 tests/integration/test_tooling.py
	python3 tests/integration/test_dwarf.py
	python3 tests/linker/test_link.py
	python3 tests/linker/test_link_parallel.py

# Windows x64 cross-target: PE32+/COFF generation, Win64 ABI probes and, when
# Wine is installed, native execution of the generated executables.
test-windows: all
	python3 tests/linker/test_windows_target.py
	python3 tests/linker/test_windows_other_targets.py

# Windows-hosted compiler/cfpkg smoke test, including self-hosted relink under
# Wine or (when Wine is absent) WSL interop.  Set
# CF_WIN_KERNEL_SRC=/path/to/configured/linux (or the older
# CF_WINE_KERNEL_SRC) to also run the full kernel build from the Windows-hosted
# cfpkg.
test-windows-host: windows-host
	python3 tests/windows_host/test_windows_host.py \
	    --cfabric $(WIN_HOST_CFABRIC) --cfpkg $(WIN_HOST_CFPKG) \
	    --sources '$(WIN_HOST_SRCS)' --flags '$(WIN_HOST_CFLAGS)'

test-macho: all
	python3 tests/linker/test_macho_selfcontained.py

test-elf-vm: all
	CF_ELF_VM=1 python3 tests/linker/test_elf_runtime.py

# Remove extracted Linux rootfs directories and generated initramfs images
# while keeping the downloaded kernels and rootfs archives in build/elfvm/.
clean-elf-vm:
	rm -rf build/elfvm/*/rootfs build/elfvm/*/initramfs.cpio.gz

test-bsd-vm: all
	CF_BSD_VM=1 python3 tests/linker/test_bsd_vm.py

# Remove decompressed BSD VM images and generated seed ISOs while keeping the
# downloaded archives and extracted OpenBSD libc/ld.so libraries.  The BSD VM
# runtime suite re-creates the working images on demand.
clean-bsd-vm:
	rm -f build/bsdvm/freebsd/freebsd.qcow2 build/bsdvm/freebsd/seed.iso \
	      build/bsdvm/freebsd-arm64/freebsd.qcow2 build/bsdvm/freebsd-arm64/seed.iso \
	      build/bsdvm/freebsd-riscv64/freebsd.qcow2 build/bsdvm/freebsd-riscv64/seed.iso \
	      build/bsdvm/netbsd/live.img build/bsdvm/netbsd/seed.iso \
	      build/bsdvm/netbsd-arm64/install.img build/bsdvm/netbsd-arm64/seed.iso \
	      build/bsdvm/openbsd-riscv64/seed-fat.img \
	      build/bsdvm/riscv64-fw/u-boot-qemu.deb \
	      build/bsdvm/dragonfly/dfly.img build/bsdvm/dragonfly/seed.iso
	rm -rf build/bsdvm/openbsd/seed build/bsdvm/openbsd-arm64/seed build/bsdvm/openbsd-riscv64/seed

# Opt-in: build the upstream SQLite amalgamation with CFabric and run a
# differential smoke test.  Downloads a pinned zip into build/sqlite/ on first
# use; exit 77 (no network) is reported as a skip.
test-sqlite: all
	@python3 tests/integration/sqlite/test_sqlite.py; rc=$$?; \
	if [ $$rc -eq 77 ]; then echo "test-sqlite: skipped (no network)"; exit 0; fi; exit $$rc

# Random differential fuzzing (UB-free generated C, clang as the oracle).
#   make fuzz                                  # 16 cases, native + wasm
#   make fuzz FUZZ_CASES=200 FUZZ_SEED=7 FUZZ_TARGETS=native,wasm,x64
FUZZ_CASES   ?= 16
FUZZ_SEED    ?= 1
FUZZ_TARGETS ?= native,wasm
fuzz: all x64
	python3 tests/fuzz/fuzz_diff.py --cases $(FUZZ_CASES) --seed $(FUZZ_SEED) \
	                           --targets $(FUZZ_TARGETS)

bench: all
	python3 bench/benchmark_vs_clang.py

# How much of a real legacy codebase the frontend accepts.  Needs a Doom
# checkout; see docs/doom.md.  Not part of `make test` (external dependency).
#   make doom-progress DOOM_SRC=/path/to/doomgeneric
doom-progress: all
	@test -n "$(DOOM_SRC)" || { echo "set DOOM_SRC=/path/to/doomgeneric"; exit 1; }
	python3 tools/doom_triage.py --doom "$(DOOM_SRC)"

# Separate compilation: link the whole engine (M2).  DOOM_LINK_RUN=1 also runs
# it, which without an IWAD executes the startup sequence and stops at the
# missing WAD.  See docs/doom.md.
doom-link: all
	@test -n "$(DOOM_SRC)" || { echo "set DOOM_SRC=/path/to/doomgeneric"; exit 1; }
	python3 tools/doom_link.py --doom "$(DOOM_SRC)" $(if $(DOOM_LINK_RUN),--run,)

# The linked program as a graph: every node, every wire.  Needs the linker's
# per-TU netlist hook (CF_LINK_NETLIST) and a temp copy of the tree for the two
# constructs the frontend does not accept; see tools/doom_graph.py.
doom-graph: all
	@test -n "$(DOOM_SRC)" || { echo "set DOOM_SRC=/path/to/doomgeneric"; exit 1; }
	python3 tools/doom_graph.py --doom "$(DOOM_SRC)"

# Run the linked engine against a WAD.  wads/doom1.wad is the freely
# redistributable shareware IWAD, fetched with `make doom-wad`; it is ignored
# by git.  The headless port captures one frame and exits.
#   make doom-run DOOM_SRC=/path                     # title/demo frame 90
#   make doom-run DOOM_SRC=/path DOOM_FRAME=200      # capture a later frame
#   make doom-run DOOM_SRC=/path DOOM_ARGS="-warp 1 1"   # start E1M1
DOOM_WAD   ?= wads/doom1.wad
DOOM_FRAME ?= 90
DOOM_ARGS  ?=
doom-run: all
	@test -n "$(DOOM_SRC)" || { echo "set DOOM_SRC=/path/to/doomgeneric"; exit 1; }
	@test -f "$(DOOM_WAD)" || { echo "no WAD at $(DOOM_WAD) (try: make doom-wad)"; exit 1; }
	python3 tools/doom_link.py --doom "$(DOOM_SRC)" --run --iwad "$(DOOM_WAD)" \
	    --frame "$(DOOM_FRAME)" \
	    $(if $(DOOM_ARGS),--args "$(DOOM_ARGS)",) \
	    --port examples/c/doom/port_headless.c --driver examples/c/doom/driver.c

# Play it in a native Cocoa window: the engine is JIT-linked by libcfabric and
# calls the six DG_* hooks as host functions -- no SDL, no third-party deps.
#   make doom-play DOOM_SRC=/path
#   make doom-play DOOM_SRC=/path DOOM_ARGS="-warp 1 1"
doom-play: all
	@test -n "$(DOOM_SRC)" || { echo "set DOOM_SRC=/path/to/doomgeneric"; exit 1; }
	@test -f "$(DOOM_WAD)" || { echo "no WAD at $(DOOM_WAD) (try: make doom-wad)"; exit 1; }
	$(CC) -O2 -fobjc-arc -DNORMALUNIX -DLINUX -Iinclude -I"$(DOOM_SRC)" \
	      -o doom_mac examples/c/doom/doom_mac.m examples/c/doom/doom_audio.m \
	      -L$(CURDIR) -lcfabric -framework Cocoa -framework AudioToolbox \
	      -Wl,-rpath,$(CURDIR)
	./doom_mac --doom "$(DOOM_SRC)" --iwad "$(DOOM_WAD)" $(DOOM_ARGS)

# The shareware IWAD is redistributable; fetch it from a public mirror.
doom-wad:
	@mkdir -p wads
	curl -sSL --fail -o wads/doom1.wad \
	    https://raw.githubusercontent.com/Akbar30Bill/DOOM_wads/master/doom1.wad
	@test "$$(head -c4 wads/doom1.wad)" = "IWAD" || { echo "not an IWAD"; rm -f wads/doom1.wad; exit 1; }
	@ls -l wads/doom1.wad

# CFabric --parallel vs gcc -fopenmp on the shared benchmark kernels.
#   make bench-par            # 5 reps, all CPUs
#   make bench-par REPS=10
REPS ?= 5
bench-par: all
	python3 bench/benchmark_parallel.py --reps $(REPS)

.PHONY: bench-cfperl-readme bench-cfperl-render
bench-cfperl-readme: $(TARGET)
	python3 bench/cfperl_readme.py

bench-cfperl-render:
	python3 bench/cfperl_readme.py --render

bench-rv64: all
	python3 bench/rv64/benchmark_rv64.py

bench-wasm:
	python3 bench/benchmark_wasm.py

bench-wasm-cfabric:
	python3 bench/benchmark_cfabric_wasm.py

bench-examples: all
	python3 bench/examples_matrix.py

# Four-way flagship example matrix: the five examples/c programs and their
# bench/rust ports through CFabric C, Clang -O3 C, CFabric Rust and rustc -O.
bench-c-rust: all
	python3 bench/bench_c_vs_rust.py

bench-compile: all
	python3 bench/compile_matrix.py

bench-ts: all
	python3 bench/ts/matrix.py --out bench/ts/results.txt

# Doom (82 TUs) compile-time / code-size row.  Needs a doomgeneric checkout.
#   make bench-doom DOOM_SRC=/path/to/doomgeneric
bench-doom: all
	@test -n "$(DOOM_SRC)" || { echo "set DOOM_SRC=/path/to/doomgeneric"; exit 1; }
	python3 bench/doom_matrix.py --doom "$(DOOM_SRC)"

# --- TIGR demo (real 2D rasteriser, see examples/c/tigr/README.md) ---
TIGR_DIR  := $(CURDIR)/examples/c/tigr
SDL2_DIR  := $(shell brew --prefix sdl2 2>/dev/null || echo /opt/homebrew)

demo-tigr: all
	./cfabric examples/c/tigr/tigr_demo.c
	@echo "wrote tigr_demo.ppm  (open tigr_demo.ppm)"

demo-tigr-window: all
	$(CC) -O2 -Iinclude -Iexamples/c/tigr -I$(SDL2_DIR)/include/SDL2 \
	      -DTIGR_DIR='"$(TIGR_DIR)"' -o tigr_sdl examples/c/tigr/tigr_sdl.c \
	      -L$(CURDIR) -lcfabric -L$(SDL2_DIR)/lib -lSDL2 \
	      -Wl,-rpath,$(CURDIR) -Wl,-rpath,$(SDL2_DIR)/lib
	@echo "running tigr_sdl (ESC to quit)..."
	./tigr_sdl

# Same cart, native Cocoa window: no SDL, no GL — AppKit + CoreGraphics only.
demo-tigr-cocoa: all
	$(CC) -O2 -fobjc-arc -Iinclude -Iexamples/c/tigr \
	      -DTIGR_DIR='"$(TIGR_DIR)"' -o tigr_cocoa examples/c/tigr/tigr_cocoa.m \
	      -L$(CURDIR) -lcfabric -framework Cocoa -framework ImageIO -framework AudioToolbox \
	      -Wl,-rpath,$(CURDIR)
	@echo "running tigr_cocoa (ESC to quit)..."
	./tigr_cocoa

# Same host, auto-playing Pong cart
demo-tigr-pong: all
	$(CC) -O2 -fobjc-arc -Iinclude -Iexamples/c/tigr \
	      -DTIGR_DIR='"$(TIGR_DIR)"' -o tigr_cocoa examples/c/tigr/tigr_cocoa.m \
	      -L$(CURDIR) -lcfabric -framework Cocoa -framework ImageIO -framework AudioToolbox \
	      -Wl,-rpath,$(CURDIR)
	@echo "running Pong (ESC to quit)..."
	./tigr_cocoa --cart tigr_pong.c

# --- The Juggler: Eric Graham's 1987 raytracer + scene, realtime (Cocoa only) ---
# The cart is four translation units that the host inlines into one JIT input;
# see examples/c/tigr/tigr_host.h and examples/c/juggler/README.md.
JUGGLER_PARTS := --include examples/c/juggler/graham_rt1.c \
                 --include examples/c/juggler/bvh.c \
                 --include examples/c/juggler/scene.c \
                 --include examples/c/juggler/juggler_core.c

# Depends on $(LIB_TARGET): the host links -lcfabric, so a rebuilt library has
# to relink this binary or it keeps running stale code (an rpath baked in by an
# older build is what made `make test` fail on a moved checkout).
tigr_cocoa: $(LIB_TARGET) examples/c/tigr/tigr_cocoa.m examples/c/tigr/tigr_host.h
	$(CC) -O2 -fobjc-arc -Iinclude -Iexamples/c/tigr \
	      -DTIGR_DIR='"$(TIGR_DIR)"' -o tigr_cocoa examples/c/tigr/tigr_cocoa.m \
	      -L$(CURDIR) -lcfabric -framework Cocoa -framework ImageIO -framework AudioToolbox \
	      -Wl,-rpath,$(CURDIR)

demo-juggler: tigr_cocoa
	@echo "running the Juggler (ESC to quit)..."
	./tigr_cocoa $(JUGGLER_PARTS) --cart examples/c/juggler/juggler_cart.c

demo-gameboy-web: all
	@mkdir -p build
	./cfabric --wasm -o build/gb_core.wasm examples/c/gameboy/gb_core.c
	@echo ""
	@echo "Game Boy WebAssembly demo ready (build/gb_core.wasm)."
	@echo "Serve the repo root, then open the page:"
	@echo "  make demo-gameboy-web-serve          # or: python3 examples/c/gameboy/web/serve.py"
	@echo "  open http://localhost:8000/examples/c/gameboy/web/"

# Builds the module, then serves the repo root so the page can fetch
# build/gb_core.wasm and the vendored ROMs. Ctrl-C to stop.
# Override the port with:      make demo-gameboy-web-serve PORT=8080
# Expose to phone/LAN with:    make demo-gameboy-web-serve BIND=0.0.0.0
PORT ?= 8000
BIND ?= 127.0.0.1
demo-gameboy-web-serve: demo-gameboy-web
	@echo ""
	@python3 examples/c/gameboy/web/serve.py --port $(PORT) --bind $(BIND) --root .

demo-gameboy-wasm: all
	@echo "building the Game Boy core to WebAssembly and running Libbet for 600 frames..."
	@mkdir -p build
	./cfabric --wasm -o build/gb_core.wasm examples/c/gameboy/gb_core.c
	node examples/c/gameboy/gb_wasm.js build/gb_core.wasm examples/c/gameboy/roms/libbet.gb 600

demo-gameboy: tigr_cocoa
	@echo "running the Game Boy -- Libbet (arrows/X/Z/Return/Shift, ESC to quit, sound on)..."
	./tigr_cocoa --include examples/c/gameboy/gb_core.c --cart examples/c/gameboy/gb_cart.c

# The generated code, drawn: the Game Boy core's netlist tiled by node kind,
# aggregated by RTL role, and attributed to the biggest IP cores. Regenerate
# after codegen changes; the figure is derived, never hand-edited.
fpga-mosaic: all
	@python3 tools/netlist_svg.py examples/c/gameboy/gb_core.c -o docs/img/gb_netlist.svg

# The wiring, not just the composition: every node and every edge of the core,
# as a poster plus a self-contained pan/zoom viewer, plus one labelled core.
netlist-graph: all
	@python3 tools/netlist_graph.py examples/c/gameboy/gb_core.c \
		--poster docs/img/gb_netlist_graph.svg \
		--viewer docs/netlist/gb_netlist.html \
		--core gb_render_line --core-svg docs/img/gb_netlist_core.svg

# The same render, quantised to 15 levels per channel with a 2x2 ordered dither,
# i.e. roughly what a 4-bit-per-channel HAM-6 display could show.
demo-juggler-ham: tigr_cocoa
	@echo "running the Juggler, HAM-6 style (ESC to quit)..."
	./tigr_cocoa --define JUGGLER_HAM=1 $(JUGGLER_PARTS) --cart examples/c/juggler/juggler_cart.c

clean:
	rm -rf build build_x64 $(TARGET) $(LIB_TARGET) $(CFPKG_TARGET) cfdoc cfabric-x64 libcfabric-x64.dylib \
	       $(LIB_REAL) $(LIB_ABI) $(X64_LIB_REAL) $(X64_LIB_ABI) \
	       tigr_sdl tigr_cocoa doom_mac \
	       tigr_demo.ppm juggler.ppm prog.wasm doom_frame.ppm cf_hosted_surface.tmp

# Rebuild everything with warnings as errors.  The default build uses -Wall
# -Wextra but does not fail on them, so this is the gate that makes a new
# warning visible.
check:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(CFLAGS) -Werror" all

# Sanitizer build (opt-in: `make asan`, then `make test`).
#   make asan                       # AddressSanitizer + UBSan
#   make asan SAN=undefined         # UBSan alone
# Note the JIT slab is mmap'd and mprotect'd by design, so ASan reports about
# that region are expected; see docs/architecture.md.
SAN ?= address,undefined
asan:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(CFLAGS) -fsanitize=$(SAN) -fno-omit-frame-pointer -g" \
	           LDFLAGS="$(LDFLAGS) -fsanitize=$(SAN)" \
	           LIB_LDFLAGS="$(LIB_LDFLAGS) -fsanitize=$(SAN)" all

# Profile-guided build of the compiler itself (compile speed is a headline
# metric, and clang's PGO is worth several percent on the synthetic pipeline).
# Requires clang and llvm-profdata (Xcode ships both; `xcrun llvm-profdata`).
#   make pgo            # instrument -> run the corpus -> rebuild guided
#   make pgo-bench      # also print the pipeline-time geomean vs the plain build
PGO_PROFRAW ?= pgodata/cfabric.profraw
PGO_PROFILE ?= pgodata/cfabric.profdata
PGO_CFLAGS  := -O3 -flto=thin -Wno-profile-instr-unprofiled -fprofile-use=$(PGO_PROFILE)

pgo:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(CFLAGS) -O3 -flto=thin -fprofile-instr-generate=$(PGO_PROFRAW)" all
	@mkdir -p $(dir $(PGO_PROFILE))
	@rm -f $(PGO_PROFRAW) $(PGO_PROFILE)
	@LLVM_PROFILE_FILE=$(PGO_PROFRAW) python3 tools/pgo_run.py
	@xcrun llvm-profdata merge -output=$(PGO_PROFILE) $(PGO_PROFRAW)
	$(MAKE) clean
	$(MAKE) CFLAGS="$(CFLAGS) $(PGO_CFLAGS)" all
	@rm -f $(PGO_PROFRAW) $(PGO_PROFILE)

pgo-bench: pgo
	python3 bench/compile_stages.py 2>/dev/null || true

# Reproduce the binary-size claim in README.md (302 KB Linux ELF / 391 KB
# macOS Mach-O, stripped -Os).  Rebuilds with -Os first, because the default
# build is -O2.
size:
	$(MAKE) clean
	$(MAKE) CFLAGS="$(subst -O2,-Os,$(CFLAGS))" all
	@cp $(TARGET) /tmp/cfabric-size && strip /tmp/cfabric-size && \
	  printf 'stripped -Os: %s bytes (%s KB)\n' \
	  "$$(wc -c < /tmp/cfabric-size | tr -d ' ')" \
	  "$$(( $$(wc -c < /tmp/cfabric-size) / 1024 ))"; \
	  rm -f /tmp/cfabric-size

PREFIX  ?= /usr/local
DESTDIR ?=
INSTALL ?= install

# Install the CLI, the public header, the library and a pkg-config file.
#   sudo make install                 # /usr/local
#   make install PREFIX=$HOME/.local  # per-user
.PHONY: install-cfdoc
install-cfdoc: cfdoc
	$(INSTALL) -d $(DESTDIR)$(PREFIX)/bin
	$(INSTALL) -m 755 cfdoc $(DESTDIR)$(PREFIX)/bin/cfdoc

symstall:
	mkdir -p $(HOME)/.local/bin
	ln -fs $(shell pwd)/cfabric $(HOME)/.local/bin
	ln -fs $(shell pwd)/cfpkg $(HOME)/.local/bin

unsymstall:
	rm -f $(HOME)/.local/bin/cfabric
	rm -f $(HOME)/.local/bin/cfpkg

install: all install-cfdoc
	$(INSTALL) -d $(DESTDIR)$(PREFIX)/bin
	$(INSTALL) -d $(DESTDIR)$(PREFIX)/include
	$(INSTALL) -d $(DESTDIR)$(PREFIX)/lib/pkgconfig
	$(INSTALL) -m 755 $(TARGET) $(DESTDIR)$(PREFIX)/bin/$(TARGET)
	$(INSTALL) -m 755 $(CFPKG_TARGET) $(DESTDIR)$(PREFIX)/bin/$(CFPKG_TARGET)
	$(INSTALL) -m 644 include/cfabric.h $(DESTDIR)$(PREFIX)/include/cfabric.h
	$(INSTALL) -m 644 include/cf_cuda.h $(DESTDIR)$(PREFIX)/include/cf_cuda.h
	$(INSTALL) -m 644 include/cf_cuda_route.h $(DESTDIR)$(PREFIX)/include/cf_cuda_route.h
	$(INSTALL) -m 644 include/cfabric-ts.h $(DESTDIR)$(PREFIX)/include/cfabric-ts.h
	$(INSTALL) -m 644 include/cfabric-native.d.ts $(DESTDIR)$(PREFIX)/include/cfabric-native.d.ts
	$(INSTALL) -m 644 $(LIB_REAL) $(DESTDIR)$(PREFIX)/lib/$(LIB_REAL)
	ln -sfn $(LIB_REAL) $(DESTDIR)$(PREFIX)/lib/$(LIB_ABI)
	ln -sfn $(LIB_ABI) $(DESTDIR)$(PREFIX)/lib/$(LIB_TARGET)
ifneq ($(TS_RUNTIME),)
endif
	@printf 'prefix=%s\nexec_prefix=$${prefix}\nlibdir=$${exec_prefix}/lib\nincludedir=$${prefix}/include\n\nName: cfabric\nDescription: CFabric C99 compiler and embeddable micro-JIT\nVersion: %s\nLibs: -L$${libdir} -lcfabric\nCflags: -I$${includedir}\n' \
	  '$(PREFIX)' '$(CFABRIC_VERSION)' > $(DESTDIR)$(PREFIX)/lib/pkgconfig/cfabric.pc

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(TARGET) \
	      $(DESTDIR)$(PREFIX)/bin/cfdoc \
	      $(DESTDIR)$(PREFIX)/bin/$(CFPKG_TARGET) \
	      $(DESTDIR)$(PREFIX)/include/cfabric.h \
	      $(DESTDIR)$(PREFIX)/include/cf_cuda.h \
	      $(DESTDIR)$(PREFIX)/include/cf_cuda_route.h \
	      $(DESTDIR)$(PREFIX)/include/cfabric-ts.h \
	      $(DESTDIR)$(PREFIX)/include/cfabric-native.d.ts \
	      $(DESTDIR)$(PREFIX)/lib/$(LIB_TARGET) \
	      $(DESTDIR)$(PREFIX)/lib/$(LIB_ABI) \
	      $(DESTDIR)$(PREFIX)/lib/$(LIB_REAL) \
	      $(DESTDIR)$(PREFIX)/lib/pkgconfig/cfabric.pc

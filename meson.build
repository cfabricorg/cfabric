project('cfabric', 'c',
  version: run_command(find_program('python3', 'python'), '-c',
      'import sys; print(open(sys.argv[1]).read().strip())',
      files('VERSION'), check: true).stdout().strip(),
  meson_version: '>=1.3.0',
  default_options: [
    'c_std=c99,c11',
    'warning_level=2',
    # Keep recursive parser frames small on 256 KiB embedder stacks.
    'optimization=1',
  ],
)

# The embeddable image library: the C frontend, the IR and optimizer, and the
# arm64 and x86-64 backends, compiled to position-independent images that the
# embedder maps into memory it owns (include/cf_image.h).  The CLI, the other
# frontends, the GPU/FPGA/bare-metal targets and the JIT runtime are not part
# of this build.

cc = meson.get_compiler('c')

host_cpu = host_machine.cpu_family()
host_os = host_machine.system()

if host_cpu not in ['aarch64', 'x86_64']
  error('cfabric: unsupported host CPU family: ' + host_cpu)
endif
if host_os not in ['windows', 'darwin', 'linux', 'android']
  error('cfabric: unsupported host system: ' + host_os)
endif

config_header = meson.current_source_dir() / 'src' / 'embed' / 'cf_embed_config.h'

if cc.get_argument_syntax() == 'msvc'
  c_args = ['/FI' + config_header, '-D_CRT_SECURE_NO_WARNINGS']
else
  c_args = ['-include', config_header]
endif
c_args += [
  '-DCF_FRONTEND_C=1',
  '-DCF_FRONTEND_ADA=0',
  '-DCF_FRONTEND_CPP=0',
  '-DCF_FRONTEND_FAB=0',
  '-DCF_FRONTEND_VALA=0',
  '-DCF_FRONTEND_V=0',
  '-DCF_FRONTEND_TS=0',
  '-DCF_FRONTEND_TYPED_FORTH=0',
  '-DCF_FRONTEND_LISP=0',
  '-DCF_FRONTEND_LUA=0',
  '-DCF_FRONTEND_RUBY=0',
  '-DCF_FRONTEND_SWIFT=0',
  '-DCF_FRONTEND_CFPERL=0',
  '-DCF_FRONTEND_RUST=0',
  '-DCF_FRONTEND_PYTHON=0',
  '-DCF_FRONTEND_HOLYC=0',
  '-DCF_LEGACY_MICRO=0',
  '-DCF_FRONTEND_CHECKED_C=0',
]
if host_os in ['linux', 'android']
  c_args += '-D_GNU_SOURCE'
endif
c_args += cc.get_supported_arguments(
  '-Wno-format-truncation',
  '-Wno-stringop-truncation',
)

sources = files(
  'src/embed/abi.c',
  'src/embed/embed_runtime.c',
  'src/embed/image.c',
  'src/frontend/frontend.c',
  'src/frontend/assembly.c',
  'src/frontend/diag.c',
  'src/frontend/driver.c',
  'src/frontend/module_path.c',
  'src/frontend/analysis.c',
  'src/frontend/c/c_decl.c',
  'src/frontend/c/c_lexer.c',
  'src/frontend/c/c_pipeline.c',
  'src/frontend/c/c_synth.c',
  'src/frontend/c/c_virtual_headers.c',
  'src/ir/builder.c',
  'src/ir/codegen.c',
  'src/ir/function_gc.c',
  'src/ir/types.c',
  'src/ir/rt_caps.c',
  'src/rt_core.c',
  'src/ir/opt.c',
  'src/ir/timing.c',
  'src/ir/pnr.c',
  'src/ir/netlist_dump.c',
  'src/arch/bitstream_arm64.c',
  'src/arch/bitstream_x64.c',
  'src/arch/object.c',
)

incdirs = include_directories(
  'include',
  cc.get_argument_syntax() == 'msvc' ? 'src/embed/msvc' : 'include',
  'src',
  'src/ir',
  'src/frontend',
  'src/arch',
)

libm = cc.find_library('m', required: false)

library_kwargs = {}
if host_os == 'windows'
  library_kwargs += {'vs_module_defs': 'src/embed/cfabric.def'}
endif

cfabric = library('cfabric', sources,
  kwargs: library_kwargs,
  c_args: c_args,
  include_directories: incdirs,
  dependencies: [libm],
  install: true,
)

install_headers('include/cf_image.h')

cfabric_dep = declare_dependency(
  link_with: cfabric,
  include_directories: include_directories('include'),
)

pkg = import('pkgconfig')
pkg.generate(cfabric,
  name: 'libcfabric',
  filebase: 'libcfabric',
  description: 'CFabric C compiler, embeddable image library',
  url: 'https://github.com/lasarux/cfabric',
)

meson.override_dependency('libcfabric', cfabric_dep)

if get_option('tests').allowed() and not meson.is_subproject()
  narrow_host = static_library('narrow-host', 'tests/integration/embed/narrow_host.c', 'tests/integration/embed/types_host.c',
    'tests/integration/embed/conversions_host.c',
    override_options: ['optimization=2'],
  )
  test_image = executable('test-image', 'tests/integration/embed/test_image.c',
    include_directories: include_directories('include', 'tests/integration/embed'),
    link_with: [cfabric, narrow_host],
    dependencies: [dependency('threads'), libm],
  )
  test('image', test_image, args: [meson.current_source_dir() / 'tests/integration/embed'], timeout: 120)
endif

if get_option('cli') and not meson.is_subproject()
  win32_compat = meson.current_source_dir() / 'src' / 'win32_compat.h'

  if cc.get_argument_syntax() == 'msvc'
    cli_c_args = ['/FI' + win32_compat, '-D_CRT_SECURE_NO_WARNINGS']
  else
    cli_c_args = []
  endif
  cli_c_args += [
    '-DCF_RT_HTTP=0',
    '-DCF_FRONTEND_ADA=0',
    '-DCF_FRONTEND_C=1',
    '-DCF_FRONTEND_CHAPEL=0',
    '-DCF_FRONTEND_FAB=0',
    '-DCF_FRONTEND_VALA=0',
    '-DCF_FRONTEND_V=0',
    '-DCF_FRONTEND_RUBY=0',
    '-DCF_FRONTEND_LUA=0',
    '-DCF_FRONTEND_TS=0',
    '-DCF_FRONTEND_TYPED_FORTH=0',
    '-DCF_FRONTEND_LISP=0',
    '-DCF_FRONTEND_HOLYC=0',
    '-DCF_FRONTEND_SWIFT=0',
    '-DCF_FRONTEND_CFPERL=0',
    '-DCF_FRONTEND_RUST=0',
    '-DCF_FRONTEND_PYTHON=0',
    '-DCF_FRONTEND_CPP=0',
    '-DCF_FRONTEND_QASM=0',
    '-DCF_LEGACY_MICRO=0',
    '-DCF_FRONTEND_CHECKED_C=0',
  ]
  if host_os in ['linux', 'android']
    cli_c_args += '-D_GNU_SOURCE'
  endif
  cli_c_args += cc.get_supported_arguments(
    '-Wno-format-truncation',
    '-Wno-stringop-truncation',
  )

  cli_incdirs = include_directories(
    'include',
    cc.get_argument_syntax() == 'msvc' ? 'src/win32_msvc' : 'include',
    cc.get_argument_syntax() == 'msvc' ? 'src/embed/msvc' : 'include',
    'src',
    'src/ir',
    'src/frontend',
    'src/arch',
    'src/gpu',
    'src/fpga',
    'src/micro',
    'src/link',
  )

  cli_core_sources = files(
    'src/policy.c',
    'src/runtime.c',
    'src/util.c',
    'src/host_win32.c',
    'src/link_api.c',
    'src/pkgconfig/pkgconfig.c',
    'src/frontend/frontend.c',
    'src/frontend/assembly.c',
    'src/frontend/diag.c',
    'src/frontend/driver.c',
    'src/frontend/module_path.c',
    'src/frontend/analysis.c',
    'src/frontend/c/c_decl.c',
    'src/frontend/c/c_lexer.c',
    'src/frontend/c/c_pipeline.c',
    'src/frontend/c/c_synth.c',
    'src/frontend/c/c_virtual_headers.c',
    'src/link/link_core.c',
    'src/link/link_elf.c',
    'src/link/link_image.c',
    'src/link/link_targets.c',
    'src/link/link_s390x.c',
    'src/link/link_zos.c',
    'src/ir/builder.c',
    'src/ir/codegen.c',
    'src/ir/debug_lines.c',
    'src/arch/dwarf.c',
    'src/ir/function_gc.c',
    'src/ir/types.c',
    'src/ir/rt_caps.c',
    'src/rt_core.c',
    'src/runtime/pyhost/pyhost_core.c',
    'src/ir/opt.c',
    'src/ir/timing.c',
    'src/ir/pnr.c',
    'src/arch/bitstream_arm64.c',
    'src/arch/bitstream_x64.c',
    'src/arch/bitstream_x86.c',
    'src/arch/elf32_x86.c',
    'src/arch/bitstream_rv64.c',
    'src/arch/rv64_enc.c',
    'src/arch/bitstream_rv32.c',
    'src/arch/bm_rv32.c',
    'src/arch/bitstream_ppc32.c',
    'src/arch/bm_ppc32.c',
    'src/arch/elf32_ppc.c',
    'src/arch/bitstream_mips32.c',
    'src/arch/bm_mips32.c',
    'src/arch/elf32_mips.c',
    'src/arch/bitstream_or1k.c',
    'src/arch/bm_or1k.c',
    'src/arch/elf32_or1k.c',
    'src/arch/elf64_loongarch64.c',
    'src/arch/bitstream_loongarch64.c',
    'src/arch/bitstream_s390x.c',
    'src/arch/s390x_enc.c',
    'src/arch/elf64_s390x.c',
    'src/arch/elf32_riscv.c',
    'src/arch/bitstream_xtensa.c',
    'src/arch/xtensa_enc.c',
    'src/arch/bitstream_z80.c',
    'src/arch/z80_enc.c',
    'src/arch/bitstream_6502.c',
    'src/arch/m6502_enc.c',
    'src/arch/bitstream_65816.c',
    'src/arch/w65816_enc.c',
    'src/arch/bitstream_68k.c',
    'src/arch/m68k_enc.c',
    'src/arch/bitstream_sh2.c',
    'src/arch/sh2_enc.c',
    'src/arch/bm_sh2.c',
    'src/arch/bitstream_8086.c',
    'src/arch/i8086_enc.c',
    'src/arch/bitstream_pdp11.c',
    'src/arch/pdp11_enc.c',
    'src/arch/bitstream_avr.c',
    'src/arch/bitstream_6809.c',
    'src/arch/m6809_enc.c',
    'src/arch/bitstream_arm32.c',
    'src/arch/arm32_enc.c',
    'src/arch/arm32_thumb_enc.c',
    'src/arch/bitstream_arm32_thumb.c',
    'src/arch/elf32_arm.c',
    'src/arch/bitstream_bpf.c',
    'src/arch/bitstream_llvm.c',
    'src/arch/bitstream_wasm.c',
    'src/arch/jvm_classfile.c',
    'src/arch/object.c',
    'src/arch/lean_emit.c',
    'src/arch/coff_x64.c',
    'src/arch/pe_x64.c',
    'src/arch/pe_x86.c',
    'src/arch/x64_object.c',
    'src/arch/elf32_hosted.c',
    'src/arch/rv64_object.c',
    'src/arch/macho_x64.c',
    'src/arch/elf_x64.c',
    'src/gpu/gpu_emitter.c',
    'src/gpu/gpu_runtime.c',
    'src/gpu/gpu_metal.c',
    'src/gpu/gpu_autoloop.c',
    'src/arch/bm_arm64.c',
    'src/arch/bm_x64.c',
    'src/arch/console.c',
    'src/arch/bm_x86.c',
    'src/arch/bm_rv64.c',
    'src/arch/bm_xtensa.c',
    'src/arch/bm_z80.c',
    'src/arch/bm_6502.c',
    'src/arch/bm_65816.c',
    'src/arch/bm_68k.c',
    'src/arch/bm_8086.c',
    'src/arch/bm_pdp11.c',
    'src/arch/bm_avr.c',
    'src/arch/bm_6809.c',
    'src/arch/bm_arm32.c',
    'src/fpga/verilog.c',
    'src/ir/netlist_dump.c',
    'src/ir/stack_verify.c',
    'src/ir/stack_lower.c',
    'src/binopt/arm64_dec.c',
    'src/binopt/binopt_arm64.c',
  )

  cli_deps = [libm]
  if host_os != 'windows'
    cli_deps += [dependency('threads'), cc.find_library('dl', required: false)]
  endif

  cfabric_cli = executable('cfabric',
    ['src/main.c', 'src/lsp/server.c', 'src/lsp/json.c', 'src/index/index.c', cli_core_sources],
    c_args: cli_c_args,
    include_directories: cli_incdirs,
    dependencies: cli_deps,
    install: true,
  )

  jit_kwargs = {}
  if host_os == 'windows'
    jit_kwargs += {'vs_module_defs': 'src/cfabric_jit.def'}
  endif

  cfabric_jit = library('cfabric_jit', ['src/api.c', cli_core_sources],
    kwargs: jit_kwargs,
    c_args: cli_c_args,
    include_directories: cli_incdirs,
    dependencies: cli_deps,
    install: true,
  )

  install_headers('include/cfabric.h')
endif

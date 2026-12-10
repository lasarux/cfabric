project('cfabric', 'c',
  version: run_command(find_program('python3', 'python'), '-c',
      'import sys; print(open(sys.argv[1]).read().strip())',
      files('VERSION'), check: true).stdout().strip(),
  meson_version: '>=1.3.0',
  default_options: [
    'c_std=c99,c11',
    'warning_level=1',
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
  '-DCF_FRONTEND_FAB=0',
  '-DCF_FRONTEND_VALA=0',
  '-DCF_FRONTEND_V=0',
  '-DCF_FRONTEND_TS=0',
  '-DCF_FRONTEND_TYPED_FORTH=0',
  '-DCF_LEGACY_MICRO=0',
  '-DCF_FRONTEND_CHECKED_C=0',
]
if host_os in ['linux', 'android']
  c_args += '-D_GNU_SOURCE'
endif
c_args += cc.get_supported_arguments(
  '-Wno-unused-parameter',
  '-Wno-sign-compare',
  '-Wno-unused-but-set-variable',
  '-Wno-unused-value',
  '-Wno-format-truncation',
  '-Wno-stringop-truncation',
)

sources = files(
  'src/embed/abi.c',
  'src/embed/embed_runtime.c',
  'src/embed/image.c',
  'src/frontend/frontend.c',
  'src/frontend/assembly.c',
  'src/frontend/c/c_decl.c',
  'src/frontend/c/c_lexer.c',
  'src/frontend/c/c_pipeline.c',
  'src/frontend/c/c_synth.c',
  'src/frontend/c/c_virtual_headers.c',
  'src/ir/builder.c',
  'src/ir/codegen.c',
  'src/ir/function_gc.c',
  'src/ir/types.c',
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
  narrow_host = static_library('narrow-host', 'tests/embed/narrow_host.c', 'tests/embed/types_host.c',
    'tests/embed/conversions_host.c',
    override_options: ['optimization=2'],
  )
  test_image = executable('test-image', 'tests/embed/test_image.c',
    include_directories: include_directories('include', 'tests/embed'),
    link_with: [cfabric, narrow_host],
    dependencies: [dependency('threads'), libm],
  )
  test('image', test_image, args: [meson.current_source_dir() / 'tests/embed'], timeout: 120)
endif

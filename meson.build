project('nix-tarmac', 'cpp',
  meson_version: '>=1.1',
  default_options: [
    'cpp_std=c++23',
    'optimization=3',
    'debug=true',
    'warning_level=2',
    'unity=on',
    'unity_size=16',
  ])

add_project_arguments(
  '-fvisibility=hidden',
  '-fvisibility-inlines-hidden',
  '-D_GNU_SOURCE',
  '-D_GLIBCXX_ASSERTIONS',
  '-fstack-protector-strong',
  '-Wshadow',
  '-Wnon-virtual-dtor',
  language: 'cpp')

lmdb = dependency('lmdb')
blake3 = dependency('libblake3')
archive = dependency('libarchive')
ssl = dependency('openssl')
lz4 = dependency('liblz4')

core_deps = [lmdb, blake3, archive, ssl, lz4]
fuzzing = get_option('fuzzer').enabled()
# instrument core too, otherwise libFuzzer only sees edges in the harness
san_args = fuzzing ? ['-fsanitize=fuzzer-no-link,address,undefined'] : []
san_link_args = fuzzing ? ['-fsanitize=address,undefined'] : []

core = static_library('core', 'src/pack_cas.cpp', 'src/tree.cpp',
  cpp_args: san_args,
  dependencies: core_deps)
core_dep = declare_dependency(link_with: core, include_directories: 'src',
  compile_args: san_args, link_args: san_link_args,
  dependencies: core_deps)

executable('bench', 'bench/bench.cpp', dependencies: core_dep)
executable('gc_bench', 'bench/gc_bench.cpp', dependencies: core_dep)

foreach t : ['model_test', 'corrupt_test', 'nar_test', 'crash_test', 'gc_test',
             'tar_semantics_test']
  test(t, executable(t, 'tests' / t + '.cpp', dependencies: core_dep),
    timeout: 300)
endforeach

# `meson test` runs every test under tests/watchdog.cpp, which fails it
# after 3400 s of running time; a Nix build turns the timeouts off.
watchdog = executable('watchdog', 'tests/watchdog.cpp')
add_test_setup('watchdog', exe_wrapper: [watchdog.full_path(), '3400'],
  is_default: true)
watchdog_test = executable('watchdog_test', 'tests/watchdog_test.cpp')
test('watchdog_test', watchdog_test, args: [watchdog], timeout: 300)
# must fail: a test that a signal killed has not passed
test('signal_probe', watchdog_test, args: ['--child', 'kill'],
  should_fail: true)

if fuzzing
  executable('fuzz_ingest', 'fuzz/fuzz_ingest.cc',
    link_args: ['-fsanitize=fuzzer'],
    dependencies: core_dep)
endif

nix_fetchers = dependency('nix-fetchers', required: get_option('plugin'))
nix_store = dependency('nix-store', required: get_option('plugin'))
nix_util = dependency('nix-util', required: get_option('plugin'))
if nix_fetchers.found() and nix_store.found() and nix_util.found()
  nix_ver = nix_fetchers.version().split('.')
  # plugin/loader.cc cuts nix::nixVersion the same way.
  nix_soversion = nix_store.version().split('+')[0].split('pre')[0]
  compat_args = [
    '-DNIX_COMPAT_VERSION_MAJOR=' + nix_ver[0],
    '-DNIX_COMPAT_VERSION_MINOR=' + nix_ver[1].split('pre')[0],
  ]
  module_suffix = host_machine.system() == 'darwin' ? 'dylib' : 'so'

  # Headers only. The symbols come from the running Nix, linking would load a
  # second copy of its libraries.
  nix_headers = []
  foreach dep : [nix_fetchers, nix_store, nix_util]
    nix_headers += dep.partial_dependency(compile_args: true, includes: true)
  endforeach

  shared_module('nix-tarmac', 'plugin/tarmac.cc', 'plugin/store.cc',
    include_directories: 'src',
    link_with: core,
    cpp_args: compat_args,
    dependencies: nix_headers + core_deps,
    name_prefix: '',
    name_suffix: module_suffix,
    install: true,
    install_dir: get_option('libdir') / 'nix' / 'nix-tarmac-versions' / nix_soversion)

  shared_module('nix-tarmac-loader', 'plugin/loader.cc',
    cpp_args: ['-DTARMAC_MODULE_SUFFIX="' + module_suffix + '"'],
    name_prefix: '',
    name_suffix: module_suffix,
    install: true,
    install_dir: get_option('libdir') / 'nix' / 'plugins')
endif

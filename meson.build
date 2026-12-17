project('jaco', ['cpp', 'c'],
  version: '0.1.0',
  default_options: ['cpp_std=c++17', 'warning_level=2'])

Fs = import('fs')

JacoIncludes = [include_directories('include')]

JacoRuntimeSources = files(
  'src/Common.cpp',
  'src/Lexer.cpp',  'src/BytecodeIO.cpp',
  'src/Diagnostics.cpp',
  'src/Parser.cpp',
  'src/Compiler.cpp',
  'src/Value.cpp',
  'src/Gc.cpp',
  'src/Json.cpp',
  'src/Lsp.cpp',
  'src/Vm.cpp',
  'src/Builtins.cpp',
  'src/Ffi.cpp',
  'src/ExternSignature.cpp',
  'src/Project.cpp',
  'src/Toml.cpp',
  'src/Formatter.cpp',
  'src/LlvmBackend.cpp',
  'src/Embed.cpp',
)

JacoArguments = []
JacoDependencies = []
JacoLinkArguments = []

# LLVM is found through llvm-config rather than Meson's llvm dependency:
# that module only accepts released version strings, and a source build
# reports something like "24.0.0git". Use a clang/clang++ toolchain with it,
# because the LLVM libraries use the MSVC C++ ABI on Windows.
LlvmOption = get_option('llvm')
LlvmConfigTool = find_program('llvm-config', required: LlvmOption)
if LlvmConfigTool.found()
  llvm_cflags = run_command(LlvmConfigTool, '--cflags', check: true).stdout().strip().split()
  llvm_libs = run_command(LlvmConfigTool, '--libs', check: true).stdout().strip().split()
  llvm_system_libs = run_command(LlvmConfigTool, '--system-libs', check: true).stdout().strip().split()
  JacoArguments += llvm_cflags + ['-DJACO_ENABLE_LLVM']
  JacoLinkArguments += llvm_libs + llvm_system_libs
elif LlvmOption.enabled()
  error('the llvm feature is enabled but llvm-config was not found on PATH')
endif

# libffi is used for the dynamic FFI calls when it is available. Only its
# headers are vendored (vendor/ffi/include) so the include path of a package
# manager cannot shadow the standard C headers.
FfiDependency = dependency('libffi', required: get_option('ffi'))
FfiLinkArguments = []
if FfiDependency.found()
  FfiLibraryDir = FfiDependency.get_variable(pkgconfig: 'libdir', default_value: '')
  foreach ffi_name : ['libffi.dll.a', 'ffi.lib', 'libffi.a', 'libffi.so', 'libffi.dylib']
    if FfiLibraryDir != '' and Fs.exists(FfiLibraryDir / ffi_name)
      FfiLinkArguments = [FfiLibraryDir / ffi_name]
      break
    endif
  endforeach
  if FfiLinkArguments.length() > 0
    JacoArguments += '-DJACO_ENABLE_LIBFFI'
    JacoIncludes += include_directories('vendor/ffi/include')
  else
    warning('libffi was found but no linkable library file was located; FFI stays in the fallback mode')
  endif
endif

JacoRuntime = static_library('jaco_runtime', JacoRuntimeSources,
  include_directories: JacoIncludes,
  cpp_args: JacoArguments,
  dependencies: JacoDependencies)

JacoExecutable = executable('jaco', 'src/Main.cpp',
  include_directories: JacoIncludes,
  cpp_args: JacoArguments,
  link_args: FfiLinkArguments + JacoLinkArguments,
  link_with: JacoRuntime)

JacoLspExecutable = executable('jaco-lsp', 'src/LspMain.cpp',
  include_directories: JacoIncludes,
  cpp_args: JacoArguments,
  link_args: FfiLinkArguments + JacoLinkArguments,
  link_with: JacoRuntime)

Python = import('python').find_installation(required: false)
if Python.found()
  test('jaco-tests', Python,
    args: [files('tests/run_tests.py'), JacoExecutable],
    timeout: 300)
  test('jaco-error-tests', Python,
    args: [files('tests/run_error_tests.py'), JacoExecutable],
    timeout: 120)
  test('jaco-lsp', Python,
    args: [files('tests/lsp_test.py'), JacoExecutable],
    timeout: 120)
  test('jaco-docs', Python,
    args: [files('tests/docs_test.py'), JacoExecutable],
    timeout: 120)
  test('jaco-project', Python,
    args: [files('tests/project_test.py'), JacoExecutable],
    timeout: 120)
  test('jaco-fmt', Python,
    args: [files('tests/fmt_test.py'), JacoExecutable],
    timeout: 120)
endif

Clang = find_program('clang', required: false)
if Python.found() and Clang.found() and LlvmConfigTool.found()
  test('jaco-differential', Python,
    args: [files('tests/differential.py'), JacoExecutable],
    timeout: 900)
  test('jaco-library', Python,
    args: [files('tests/library_test.py'), JacoExecutable],
    timeout: 300)
endif

# `meson compile -C build package` collects the compiler, the language server,
# the libffi runtime and std/ into dist/ (the same layout on every OS). It also
# runs as part of a normal build so dist/ is always current - but only for an
# LLVM-enabled build: dist/ is what users put on PATH, and a build without the
# native backend must never replace it.
if Python.found() and LlvmConfigTool.found()
  custom_target('package',
    input: [JacoExecutable, JacoLspExecutable],
    output: 'package.stamp',
    command: [Python, files('tools/package.py'),
      '--build-dir', meson.current_build_dir(),
      '--output', meson.current_source_dir() / 'dist',
      '--stamp', '@OUTPUT@'],
    build_by_default: true,
    build_always_stale: true)
endif

EmbedTest = executable('embed_test', 'tests/embed_test.cpp',
  include_directories: JacoIncludes,
  link_args: FfiLinkArguments + JacoLinkArguments,
  link_with: JacoRuntime)

test('jaco-embed', EmbedTest)

BytecodeTest = executable('bytecode_test', 'tests/bytecode_test.cpp',
  include_directories: JacoIncludes,
  link_args: FfiLinkArguments + JacoLinkArguments,
  link_with: JacoRuntime)

test('jaco-bytecode', BytecodeTest)

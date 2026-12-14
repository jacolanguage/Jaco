project('jaco', 'cpp',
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
  'src/AsmBackend.cpp',
  'src/LlvmBackend.cpp',
  'src/Embed.cpp',
)

LlvmDependency = dependency('llvm', required: get_option('llvm'))
JacoArguments = []
JacoDependencies = []
JacoLinkArguments = []

if LlvmDependency.found()
  JacoArguments += '-DJACO_ENABLE_LLVM'
  JacoDependencies += LlvmDependency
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
  link_args: FfiLinkArguments,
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
  test('jaco-embedded', Python,
    args: [files('tests/embedded_test.py'), JacoExecutable],
    timeout: 300)
endif

Clang = find_program('clang', required: false)
if Python.found() and Clang.found()
  test('jaco-differential', Python,
    args: [files('tests/differential.py'), JacoExecutable],
    timeout: 900)
endif

EmbedTest = executable('embed_test', 'tests/embed_test.cpp',
  include_directories: JacoIncludes,
  link_args: FfiLinkArguments,
  link_with: JacoRuntime)

test('jaco-embed', EmbedTest)

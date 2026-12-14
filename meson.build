project('jaco', 'cpp',
  version: '0.1.0',
  default_options: ['cpp_std=c++17', 'warning_level=2'])

JacoInclude = include_directories('include')

JacoRuntimeSources = files(
  'src/Common.cpp',
  'src/Lexer.cpp',  'src/BytecodeIO.cpp',
  'src/Diagnostics.cpp',
  'src/Parser.cpp',
  'src/Compiler.cpp',
  'src/Value.cpp',
  'src/Gc.cpp',
  'src/Vm.cpp',
  'src/Builtins.cpp',
  'src/Ffi.cpp',
  'src/Project.cpp',
  'src/AsmBackend.cpp',
  'src/LlvmBackend.cpp',
  'src/Embed.cpp',
)

LlvmDependency = dependency('llvm', required: get_option('llvm'))
JacoArguments = []
JacoDependencies = []

if LlvmDependency.found()
  JacoArguments += '-DJACO_ENABLE_LLVM'
  JacoDependencies += LlvmDependency
endif

JacoRuntime = static_library('jaco_runtime', JacoRuntimeSources,
  include_directories: JacoInclude,
  cpp_args: JacoArguments,
  dependencies: JacoDependencies)

JacoExecutable = executable('jaco', 'src/Main.cpp',
  include_directories: JacoInclude,
  link_with: JacoRuntime)

Python = import('python').find_installation(required: false)
if Python.found()
  test('jaco-tests', Python,
    args: [files('tests/run_tests.py'), JacoExecutable],
    timeout: 300)
  test('jaco-error-tests', Python,
    args: [files('tests/run_error_tests.py'), JacoExecutable],
    timeout: 120)
endif

Clang = find_program('clang', required: false)
if Python.found() and Clang.found()
  test('jaco-differential', Python,
    args: [files('tests/differential.py'), JacoExecutable],
    timeout: 900)
endif

EmbedTest = executable('embed_test', 'tests/embed_test.cpp',
  include_directories: JacoInclude,
  link_with: JacoRuntime)

test('jaco-embed', EmbedTest)

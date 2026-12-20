# Jaco

**Jaco** is a fast, lenient systems language in the C / C++ / Rust family, with
a reference compiler and bytecode VM written in C++17.

- `.ja` source files, single-file modules, no header files
- C-like syntax; parentheses around `if` / `for` / `while` conditions are optional
- mandatory type annotations on parameters, variables and return types
- integer types from `i4`/`u4` up to `i128`/`u128`, with `bool` as the boolean type and `i1`/`u1` as 1-bit integers
- structs, classes, single inheritance, constructors, methods, `super`
- generics / templates (erased at runtime), namespaces, typedefs, `#define` macros
- enums, `switch` with fallthrough, `match` with ranges, wildcards and
  match expressions
- closures, first-class functions, default and variadic parameters
- four cast forms: `(i32)Value`, `static_cast<i32>(Value)`, `dynamic_cast<T>(Value)`, `bit_cast<T>(Value)`
- member access through `.` or `->`; inside methods fields require `this->Field`
- bytecode VM reference backend, serialized `.jbc`, LLVM native backend
- embeddable VM C API (`include/jaco/Embed.hpp`)
- the standard library is written in Jaco itself, under `std/`

New to the language? Start with [GETTING_STARTED.md](GETTING_STARTED.md), then
[LANGUAGE.md](LANGUAGE.md) for the full reference.

## Requirements

- A C++17 compiler (clang++, g++, MSVC)
- Meson + Ninja (primary build) or CMake (backup)
- LLVM is optional; without it the compiler has no native backend (the VM still runs everything)
- libffi is optional and enables full FFI calls (floats, structs, varargs)

## Build

Meson is the primary build system:

```powershell
meson setup build
meson compile -C build

# smaller compiler binary (no code changes involved):
meson setup build-release --buildtype=release -Db_lto=true
meson compile -C build-release
llvm-strip build-release/jaco.exe     # ~2.1 MB debug -> ~0.9 MB release+strip
```

CMake works too:

```powershell
cmake -S . -B build-cmake -G Ninja
cmake --build build-cmake
```

The optional LLVM backend needs LLVM headers and libraries: configure with
`-Dllvm=enabled` (Meson) or `-DJACO_ENABLE_LLVM=ON` (CMake) when `llvm-config`
is on PATH. LLVM can be built from `vendor/llvm` with
`-DLLVM_TARGETS_TO_BUILD=X86 -DBUILD_SHARED_LIBS=OFF` and tools/tests disabled.
LLVM is the only native backend: with it, `-o app.exe` compiles the native
subset through LLVM IR; without it, only the VM is available.

Both produce `jaco` (`jaco.exe` on Windows). Run the tests with
`meson test -C build` or `ctest --test-dir build-cmake`.

A Meson build also fills `dist/` automatically (`jaco`, `jaco-lsp`, the libffi
runtime and `std/`) so the compiler is always packaged; the
`meson compile -C build package` target does it on demand.

## Quick start

```powershell
jaco examples/hello.ja
jaco run examples/tour.ja
jaco init MyApp
cd MyApp
jaco build --run
```

A minimal program:

```ja
import std/io

fn main(i32 argc, i8** argv) -> i32 {
    std::io::println("Hello, Jaco!")
    return 0
}
```

Types are mandatory:

```ja
i64 total = 0
fn add(i64 a, i64 b) -> i64 { return a + b }
const i32 limit = 10
auto inferred = 5
```

## CLI

| Command | Description |
| --- | --- |
| `jaco <file.ja> [args...]` | run a program (shorthand for `run`) |
| `jaco run <file.ja> [args...]` | compile to bytecode and execute on the VM |
| `jaco <file.ja> -o app.exe [--run]` | build a native executable through LLVM |
| `jaco compile <file.ja> [-o out.jbc] [--disasm]` | save bytecode, optionally print a listing |
| `jaco runbc <file.jbc> [args...]` | run saved bytecode |
| `jaco disasm <file.ja\|file.jbc>` | print a bytecode listing |
| `jaco check <file.ja>` | parse, resolve and compile only |
| `jaco build [jaco.toml] [--backend vm\|llvm] [--run] [-- args...]` | build a project |
| `jaco fetch [jaco.toml]` | fetch git dependencies into `deps/` |
| `jaco add <name> --path <dir>` / `--git <url> [--tag t]` | add a dependency |
| `jaco publish [jaco.toml] [--git url] [--tag t] [--dry-run]` | write the package's entry into the registry index (a git index is committed locally) |
| `jaco lsp` | run the language server over stdio (used by editors) |
| `jaco init [directory]` | create `jaco.toml` and `source/main.ja` |
| `jaco fmt <file.ja> [--check]` | re-indent and clean up whitespace (never reflows code) |
| `jaco version` | print the version |

Any command accepts `--json` (before a `--`): diagnostics become one JSON
object per line on stderr, e.g.
`{"severity":"error","message":"undefined name 'x'","file":"app.ja","line":3}`.
`-Dname[=value]` (also before `--`) defines a preprocessor macro for every
compiled file: `#ifdef name` sees it and `name` expands to the value (1 when no
value is given). `jaco build` includes the defines in its rebuild fingerprint.

`jaco fmt` reads `.jaformat` from the file's directory (or the nearest parent),
like `.clang-format`: a small TOML file with `indent_width`, `max_blank_lines`
and `use_tabs`. The language server offers the same formatting
(`textDocument/formatting`), so editors can format on save.

## Project files

`jaco.toml` is the project manifest, TOML like Cargo's. `jaco init` writes one:

```toml
[package]
name = "HelloApp"
version = "0.1.0"
main = "source/main.ja"
sources = ["source"]              # directories on the import search path
bin_output = "build/dist"         # executables
obj_output = "build/obj"          # object files
bc_output = "build/bc"            # bytecode
targets = ["llvm", "bytecode"]     # everything listed is built

[dependencies]
util = { path = "../util" }
# shapes = { git = "https://github.com/you/shapes", tag = "v1.0" }
```

`sources` is where `import foo` looks for `foo.ja` in this project (each
dependency's directory and `src/` are added on top). `targets` builds every
listed backend - `jaco build --no_llvm` or `--no_bytecode` skips one, and
`--backend llvm|vm` builds only that one. With `llvm`, the object goes to
`obj_output` and the executable to `bin_output` (the defaults are
`<output>/obj` and `<output>/dist` when these keys are absent); `jaco build
--run` runs it without printing the paths. The older `output` and `target`
keys are still read when the newer ones are absent.

A build is incremental: it is skipped when the manifest and every source file
are unchanged (`--force` rebuilds anyway). Extra tables configure more:

```toml
[hooks]
pre_build = "python tools/gen.py"     # runs only when something is rebuilt
post_build = "echo done"

[profiles.release]                   # jaco build --release / --profile release
optimization = "3"
targets = ["llvm"]
bin_output = "build/release"

[workspace]
members = ["packages/core", "packages/app"]   # each is built too

[package]
test_dir = "tests"                   # jaco test
install_dir = "build/bin"            # jaco install
```

A workspace root's `output`, `bin_output`, `obj_output` and `bc_output` apply
to every member (resolved against the root), so one build directory can
collect the artifacts of the whole workspace; a member's own settings for
those keys are overridden.

`jaco test` runs every `*.ja` under the test directory on the VM (a test
passes when it exits 0), and `jaco install` copies the built executable into
the install directory (`~/.jaco/bin` by default). `jaco fetch` writes a
`jaco.lock` with the resolved dependency revisions and checks them out again
on later fetches.

Dependencies put their directory and `src/` on the import search path, so with
the manifest above `import util` finds `../util/src/util.ja`. `jaco fetch`
clones git dependencies into `deps/<name>` next to the manifest, and
`jaco add <name> --path <dir>` (or `--git <url> [--tag t] [--branch b]`) edits
the manifest for you. The old JSON `Project.japroj` is still read when there is
no `jaco.toml`.

Packages can also come from a registry index - a directory (or git URL) of one
`<name>.toml` per package holding `repository` (plus optional `tag`/`branch`).
Point at it with `JACO_INDEX` or a `[registry] index = "..."` table:

```toml
[registry]
index = "https://github.com/you/jaco-packages"

[dependencies]
shapes = { version = "1.0.0" }
```

`jaco add shapes` then writes the git dependency from the index entry, and
`jaco fetch` resolves version-only dependencies the same way. A git index needs
no server: any GitHub/GitLab repository of TOML files works. `jaco publish`
writes the current package's entry into the index (`repository` from
`[package]` or `--git`, plus `--tag`/`--description`) and commits it when the
index is a git checkout - pushing it is up to you.

## Standard library

The library lives in `std/` and is written in Jaco, on top of a tiny native
core (`__write`, `__input`, `__read_file`, `__os`, `__pow`, ... installed by the VM):

| Module | Contents |
| --- | --- |
| `std/io` | `io::println`, `io::print`, `io::eprintln`, `io::input`, `io::read_line`, `io::printfmt`, `io::printlnfmt` |
| `std/math` | `math::sqrt`, `abs`, `pow`, `floor`, `ceil`, `round`, `min`, `max`, `clamp`, `sign`, `sin`, `cos`, `tan`, `log`, `exp`, `random`, `pi` |
| `std/string` | `string::upper`, `lower`, `trim`, `split`, `join`, `replace`, `contains`, `find`, `starts_with`, `ends_with`, `repeat`, `chars`, `parse_int`, `parse_float`, `format` (with `{:x}`, `{X}`, `{b}`, `{o}`, `{#010x}`-style specs), `to_hex`, `to_bin`, `to_oct`, `type_name`, `to_text` |
| `std/array` | `array::range`, `sum`, `map`, `filter`, `each`, `reverse`, `contains` |
| `std/map` | `map` class: `set`, `get`, `has`, `remove`, `clear`, `length`, `is_empty`, `all_keys`, `all_values` |
| `std/set` | `set` class: `add`, `remove`, `has`, `clear`, `length`, `is_empty`, `all_items` |
| `std/testing` | `testing::assert`, `assert_equal`, `assert_not_equal` (a failure throws with a message) |
| `std/json` | `json::parse`, `json::stringify`, `json::pretty` (objects are `map`, arrays `any[]`) |
| `std/time` | `time::millis`, `time::seconds`, `time::sleep`, `time::elapsed` |
| `std/regex` | `regex::matches`, `find`, `replace`, `split`; `pattern` class: compile once, `matches`, `find`, `find_span`, `text` (`\d`, `\w`, `\s` classes, groups, alternation, anchors) |
| `std/thread` | `thread` class (`join`), `mutex` class (`lock`, `unlock`, `try_lock`), `atomic` class (`load`, `store`, `add`, `exchange`, `compare_exchange`), `channel<T>` class (`send`, `receive`, `try_receive`, `close`, `is_closed`, `length`) - worker threads run on their own VM |
| `std/vector` | `vector` class: growable `push`, `get`, `set`, `pop`, `length`, `capacity`, `clear`, `to_array` |
| `std/functional` | `functional::map`, `filter`, `reduce`, `each`, `any_match`, `all_match`, `none_match`, `find`, `count`, `zip`, `enumerate`, `take`, `drop`, `flatten`, `compose`, `identity` |
| `std/algorithm` | `algorithm::sort`, `sort_by`, `is_sorted`, `reverse`, `min`, `max`, `min_element`, `max_element`, `binary_search`, `count_if`, `find_if`, `any_of`, `all_of`, `none_of` |
| `std/pair` | `pair<T, U>` class with `first`, `second`, `swap` |
| `std/optional` | `optional<T>` class: `has_value`, `value`, `value_or`, `reset` |
| `std/result` | `result<T>` class: `is_ok`, `is_error`, `error`, `value`, `value_or` |
| `std/queue` | `queue<T>` class: FIFO `push`, `pop`, `peek`, `length`, `is_empty`, `clear`, `to_array` |
| `std/stack` | `stack<T>` class: LIFO `push`, `pop`, `peek`, `length`, `is_empty`, `clear` |
| `std/char` | `character::is_digit`, `is_alpha`, `is_alnum`, `is_space`, `is_upper`, `is_lower`, `to_upper`, `to_lower`, `code`, `from_code` |
| `std/hash` | `hash::string_hash`, `combine`, `index` |
| `std/random` | `random` class: `next`, `below`, `between`, `fraction`, `chance`, `choice` |
| `std/fs` | `fs::read_file`, `fs::write_file`, `fs::exists` |
| `std/os` | `os::name`, `os::is_windows`, `os::is_linux`, `os::is_macos` |
| `std/windows` | Win32 API bindings: shared types and buffer helpers in `std/windows/core.ja`; one module per DLL under `std/windows/` - `kernel32`, `user32`, `gdi32`, `advapi32`, `ntdll`, `shell32`, `comctl32`, `comdlg32`, `ole32`, `oleaut32`, `crt` (the UCRT streams), `ws2_32`, `winmm`, `shlwapi`, `version`, `psapi`, `dwmapi`, `uxtheme`, `wininet`, `pe` (PE image helpers); `std/windows.ja` globs the directory, so `import std/windows` is everything, and `using namespace std::windows;` gives unqualified names |

Imports are file-based: `import std/io` pulls in `std/io.ja`, and
`import lib/util` pulls in `lib/util.ja` relative to the importing file (or a
source directory). Everything in an imported module becomes available in the
importing program.

A regex compiles once into a `pattern` and can then test many texts:

```ja
import std/regex

fn main() -> i32 {
    pattern words = regex::pattern("[a-z]+");
    __writeln(words.matches("hello 123"))          // true
    __writeln(regex::find("b+", "abbbc"))          // 1
    __writeln(regex::replace("a1b22c", "[0-9]+", "#"))  // a#b#c
    string[] pieces = regex::split("a, b,c", ",\\s*");
    __writeln(pieces.Length)                      // 3
    return 0
}
```

### Native core

Identifiers starting with `__` are the VM's native primitives. They are not
meant to be called directly by user code; the standard library wraps them.
For example `__os()` reports the host platform and `__read_file(path)` opens a
file. This keeps the language-level library in Jaco while the VM provides only
the operations that need host access (console, filesystem, OS detection, libm).
String handling, parsing, array helpers, sqrt and the other pure math helpers
are implemented in `std/` itself.

## Embedding the VM

The VM is also built as the static library `jaco_runtime` with a C API:

```cpp
#include "jaco/Embed.hpp"

JacoVmHandle* machine = jaco_vm_create();
int code = jaco_vm_run_source(machine, source, "embedded", 0, nullptr);
if (code != 0) {
    std::printf("%s\n", jaco_vm_last_error(machine));
}
jaco_vm_destroy(machine);
```

Available entry points: `jaco_vm_run_source`, `jaco_vm_run_file`,
`jaco_vm_run_bytecode_file`, `jaco_vm_last_exit_code`, `jaco_vm_last_error`.
See `tests/embed_test.cpp` for a working example.

## Architecture

```
source .ja
   │  preprocess (#define) + lexer
   ▼
  AST  ── parser (annotations enforced) ──
   │
   ▼
 bytecode compiler (Compiler.cpp)
   │  one FunctionProto per function, slot-resolved locals,
   │  classes/closures/enums lowered to stack instructions
   ▼
 bytecode (Chunk) ── save/load ── .jbc
   │
   ├── VM (Vm.cpp)                 reference backend
   └── LLVM backend                LlvmBackend.cpp
```

- `include/jaco/` – public headers
- `src/` – lexer, parser, compiler, VM, value model, native core, CLI
- `std/` – the standard library, written in Jaco
- `tests/cases/` – golden tests, run with `python tests/run_tests.py`
- `tests/diff/` – VM vs native differential corpus, run with `python tests/differential.py` (`tests/fuzz_diff.py` fuzzes the same comparison)

Code style in the compiler: `snake_case` for functions, variables, parameters
and members; `PascalCase` for structs, classes, enums and namespaces; lowercase
comments, kept short.

The VM is a stack machine with heap frames, so closures capture variables by
reference. Heap objects are owned by `std::shared_ptr`; a mark-sweep cycle
collector (`src/Gc.cpp`) breaks unreachable object/closure/frame cycles at safe
points between instructions.

## Status and roadmap

The reference VM backend is complete and tested. The LLVM backend is the only
native backend: it covers a numeric subset (integer arithmetic, control flow,
direct calls, printing, arrays, externs and `main`'s argc/argv/envp), producing
an object file that links with clang. It is compiled when LLVM is available
(`-Dllvm=enabled` with Meson, `-DJACO_ENABLE_LLVM=ON` with CMake). Its behavior
is checked against the VM by `tests/differential.py` (run as part of the test
suite when clang and LLVM are available): every program in `tests/diff/` must
produce the same stdout and exit code on both backends, and constructs the
backend cannot support are rejected at compile time with an error instead of
being miscompiled. `tests/fuzz_diff.py` does the same for generated programs.
Type annotations are required and type names are validated; the full static
type checker is the next milestone.

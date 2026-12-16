# PRIORITY - handoff for the next agent

Everything below is the state of the Jaco repository (`C:\Users\side_\Documents\GitHub\Jaco`)
and what to do next. `NEXT_TASKS.md` is the long-lived working brief with a
decision log; this file is the short handoff.

## 1. Tree state (read first)

`master` has all work committed except **one uncommitted batch**: native object
model stage 1 (struct/class *values* in the LLVM backend). It is in the working
tree, not committed:

- `include/jaco/Bytecode.hpp` - `ClassInfo` now has `field_types`,
  `has_constructor`, `has_field_defaults`
- `src/BytecodeIO.cpp` - bytecode **format version 5** serializes them
- `src/Compiler.cpp` - fills them in `compile_class`
- `src/LlvmBackend.cpp` - the object model itself: `Kind::Class`/`Kind::Object`,
  `Meta::class_name`, class tokens for `GetGlobal`, `NewInstance`, `GetField`/
  `SetField` by layout index, positional construction, class-aware params,
  returns, array elements, `dynamic_cast`, `.Class` and object printing
- `tests/bytecode_test.cpp` - updated for version 5 and the new fields
- `tests/diff/objects_native.ja` - new parity case (no `.native_error`)

The code builds and `jaco run tests\diff\objects_native.ja -o x.exe --backend llvm`
prints the same output as the VM. **The only red is `jaco-differential`**: four
`.native_error` expectations are stale because classes now get further
natively. Run them and update or delete the files:

- `tests/diff/casts_class.native_error` - the program now *compiles*; if its
  native output matches the VM, delete the file
- `tests/diff/generics.native_error` - now likely fails on Holder's constructor
- `tests/diff/method_call.native_error` - now fails on a method access
- `tests/diff/objects.native_error` - now fails on a constructor

Commit the batch once `meson test -C build-llvm` is green.

## 2. Build and test

`llvm-config` lives in `build\llvm-static\bin`, so put it on PATH for Meson:

```powershell
$env:PATH = "C:\Users\side_\Documents\GitHub\Jaco\build\llvm-static\bin;" + $env:PATH
meson compile -C build-llvm
meson test -C build-llvm            # 9 suites: unit, lsp, fmt, project, errors, docs, golden, differential
meson test -C build-nollvm         # the build without the LLVM backend
cmake --build build-cmake; ctest --test-dir build-cmake
```

Python harnesses take the jaco path explicitly, e.g.
`python tests\differential.py build-llvm\jaco.exe`.

Refreshing `dist\` (the jaco on the user's PATH): a running `jaco` process (the
Zed language server) locks `dist\jaco.exe`, so stop it first, then
`meson compile -C build-llvm package`.

## 3. What is done (this session)

- Bytecode format: versioned little-endian, 128-bit exact, class/enum tables,
  parameter/return types, field types (versions 2-5)
- Native parity: `foreach`, ranges, string indexing/params/returns,
  `bit_cast`, `char` casts, `Dup2`, float arguments to user functions
- Docs-as-tests (`tests/docs_test.py` also runs `examples/*.ja`), fmt
  (`jaco fmt`, `.jaformat`, LSP formatting)
- Type checks: visibility, const methods, unknown members (warning),
  `auto` inference, generic arity/scoping
- Diagnostics: warnings, `--json`, multi-error per statement, better
  suggestions and caret ranges
- Stdlib: `map`, `set`, `json`, `time`, `testing`, `functional`,
  `algorithm`, `pair`, `optional`, `result`, `queue`, `stack`, `char`,
  `hash`, `random`
- Package manager: `jaco.toml` (TOML), path/git dependencies,
  `jaco fetch`, `jaco add`
- Operator overloading (`fn operator+(...)`), `++`/`--` on members/indexes
- Executable builds never fail: native when the subset supports it, otherwise
  the VM + bytecode is embedded in the exe
- LSP: go-to-definition, formatting, warning diagnostics, tight ranges
- Zed extension (`editor/zed-jaco`): prefers `jaco-lsp`, cleaned config,
  better highlights; `.clang-format`, `.clang-tidy`, `.editorconfig`,
  `.gitattributes` added

## 4. Roadmap, in priority order

1. **Finish the native object model** (`NEXT_TASKS.md` has the staged list):
   stage 1 is the uncommitted batch above. Then struct-by-value extern calls,
   global initialization (class objects, enum constants, global variables),
   and finally methods/constructors/closures/variadic functions/string
   concatenation/128-bit integers. Only after all of that does a program like
   the user's `Vec3` example compile natively. Keep the rule: the VM is the
   semantic reference and the native backend must **reject** what it cannot do
   rather than diverge. Any program it cannot compile still builds a working
   exe through the embedded-VM fallback.
2. **Type story leftovers**: deeper inference (members, indexing), generics
   beyond arity/scoping.
3. **Diagnostics leftovers**: error codes, recovery *inside* one function or
   class for more than the first statement error.
4. **Threading** (planned in `NEXT_TASKS.md`): make the heap registry/GC and
   globals thread-safe, then `__thread_spawn`/`__thread_join`, a `Channel`
   (mutex + condition variable), later `Mutex`/`Atomic`. C++ `std::thread`
   already covers Windows and POSIX, so no platform code is needed.
5. **Package registry**: path/git dependencies work today. Next is a git-based
   index (one TOML per package with name/description/repository/tags, hosted
   on GitHub/GitLab) so `jaco add <name>` can look a package up; tarball
   hosting later; a real registry server only when publishing needs it.
6. Smaller items: `constexpr`, `volatile`, a `set`-style remaining stdlib
   (time exists), cross-platform native backends (SysV, ARM64), deeper LSP,
   docs site/playground.

## 5. Rules the next agent must keep

- Read `README.md`, `LANGUAGE.md`, `GETTING_STARTED.md`, `NEXT_TASKS.md`
  (especially the decision log) before changing behavior.
- Never delete user files: `tests/proj/` and `std/raylib/` contain the user's
  own uncommitted work. Do not touch `C:\Users\side_\Documents\GitHub\Union`.
- Every language change gets a positive test and every rejection a negative
  test with the expected message; docs examples must run (`tests/docs_test.py`).
- Every non-obvious decision goes into the `NEXT_TASKS.md` decision log.
- Rebuild and run all suites after each feature; commit at logical checkpoints.

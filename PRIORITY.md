# PRIORITY - handoff for the next agent

Everything below is the state of the Jaco repository (`C:\Users\side_\Documents\GitHub\Jaco`)
and what to do next. `NEXT_TASKS.md` is the long-lived working brief with a
decision log; this file is the short handoff.

## 1. Tree state (read first)

`master` is clean for everything the agents own. The only uncommitted files
are the user's own work: `tests/proj/` (a new TOML project layout) and
`std/raylib/` (rebuilt raylib binaries) plus `examples/snake.ja`. Do not commit
or delete them.

Since the last handoff the following landed (each with green suites):

- native object model stage 1: class/struct values, fields, positional
  construction, `dynamic_cast`, `.Class`, object printing
- stage 2: struct-by-value extern calls, with explicit MS x64 ABI coercion
- stage 3: global initialization (module init before main: enum constants,
  global variables, array/string/object globals)
- stage 4 (partial): methods (instance and static), constructors, field
  defaults, string and array concatenation, variadic functions, runtime
  `-> string` casts
- registry index (client side) for `jaco add` and version-only dependencies
- VM fix: static method access binds the class value as `this`, so
  `C::method(arg)` no longer shifts arguments into the `this` slot
- constructor metadata: `fn constructor(...)` now sets `ClassInfo::
  has_constructor` too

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

## 3. What is done

Everything in the previous handoff, plus the native object model above. The
native backend now covers: scalars, arrays, strings, control flow, direct
calls, externs (including struct-by-value), classes/structs with fields,
methods, static methods, constructors, inheritance + `super`, field defaults,
`dynamic_cast`, variadics, string and array concatenation, globals and enum
constants, and tagged `any` values with dynamic dispatch (`__type`, dynamic
method lookup and calls, dynamic text conversion).

Executable builds are native only now (user decision): the automatic
VM-embedded fallback was removed, so a program the backend cannot compile
fails with its error instead of silently shipping the VM.

## 4. What remains, in priority order

1. **Native backend, last gaps** (both need a value-model change, so they are
   the hard ones):
   - closures: frames are stack allocas today; capture-by-reference needs
     heap frames (a frame pointer passed between calls) and indirect call
     dispatch
   - 128-bit integers: every slot is i64 today
   - check `tests/diff/*.native_error`: only `closures.ja` and `wide_int.ja`
     should still be rejected (plus whatever the corpus gains later)
2. **Type story leftovers**: `expression_type` already infers members,
   indexing, casts and call results. Remaining: generics beyond arity/scoping
   (constraints on `T`), and richer inference where the static type is lost.
3. **Diagnostics leftovers**: error codes, more `--json` coverage.
4. **Threading** (planned in `NEXT_TASKS.md`): make the heap registry/GC and
   globals thread-safe, then `__thread_spawn`/`__thread_join`, a `Channel`
   (mutex + condition variable), later `Mutex`/`Atomic`. C++ `std::thread`
   already covers Windows and POSIX.
5. **Package registry**: the client side exists (index lookup). Next: publish
   an official index repository, tarball hosting, then a server only when
   publishing needs one.
6. Smaller items: `constexpr`, `volatile`, cross-platform native backends
   (SysV, ARM64), deeper LSP, docs site/playground.

## 5. Rules the next agent must keep

- Read `README.md`, `LANGUAGE.md`, `GETTING_STARTED.md`, `NEXT_TASKS.md`
  (especially the decision log) before changing behavior.
- Never delete user files: `tests/proj/` and `std/raylib/` contain the user's
  own uncommitted work. Do not touch `C:\Users\side_\Documents\GitHub\Union`.
- Every language change gets a positive test and every rejection a negative
  test with the expected message; docs examples must run (`tests/docs_test.py`).
- Every non-obvious decision goes into the `NEXT_TASKS.md` decision log.
- Rebuild and run all suites after each feature; commit at logical checkpoints.

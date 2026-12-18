## Priority list (the one to follow)

Deploy rule: after any change to the compiler, run
`meson compile -C build-llvm package` so `dist/jaco.exe` - the jaco on PATH,
the one the user actually runs - is current. Stop a running `jaco`/`jaco-lsp`
first (Zed's language server locks the file).

Keep these, in order:
1. ~~Closures in the native backend (the last common VM-only feature).~~ Done.
2. References and pointers: `T&` parameters and `&x`/`*p` operators. **Done for
   locals**: the VM has a Reference value `{frame, slot}`, `T&` params and
   reference locals auto-load/store, and the native backend uses the slot
   address. Remaining: addressable globals and fields, `&arr[i]`, reference
   returns (rejected for now), and arrays of references.
3. Concurrency: thread-safe heap registry/globals (the process-wide registry now
   takes a mutex; a stop-the-world scheme is still open), `__thread_spawn` /
   `__thread_join`, `std/thread.ja` with Thread and Channel (mutex +
   condition variable). **Done except stop-the-world**: the primitives are in
   (`__thread_spawn`/`__thread_join`, `__mutex_*`, `__cond_*`) and std/thread.ja
   has `thread`, `mutex` and `channel<T>`; automatic GC is skipped while
   several VMs are alive.
4. Recoverable errors: decide exceptions or Result-only and document it.
   **Decided: Result-only** (no exceptions; `error()` is an uncatchable abort,
   recoverable failures are `result<T>` / `optional<T>`) - documented in
   `LANGUAGE.md` under "Runtime errors".
5. Interfaces/traits. **Done**: `interface Name { fn m() -> T; }` (alias
   `trait`), a class implements it by naming it as its parent, missing methods
   are a compile error, and an interface works as a type, a parameter type and a
   `dynamic_cast` target (it is a real field-less class at runtime). The native
   backend rejects calls through an interface (no static implementation).

After those: LSP depth (rename, references) - **done**: `textDocument/references`
and `textDocument/rename` resolve the word under the cursor and every same-file
occurrence that resolves to the same declaration (invalid new names are an
error). Then docs site, official package index plus `jaco publish`.

Defer: 128-bit integers in the native backend (the VM is exact), exact C++
copy/move semantics (it fights the GC model - document Jaco's model instead),
constexpr/volatile, error codes, SysV/ARM64 backends, a registry server and a
playground.
# Handoff - next steps for Jaco

This file is the working brief for the next agent. Work autonomously: make
reasonable decisions, keep the build green, run the tests, and update this file
with progress. The user does not want to be asked questions - when something is
ambiguous, choose the option that keeps existing programs working and record the
decision under "Decision log" at the bottom.

## Where to work

- Repository: `C:\Users\side_\Documents\GitHub\Jaco` (git repo; `vendor/libffi`
  and `vendor/llvm` are submodule entries).
- Read first: `README.md`, `LANGUAGE.md`, `GETTING_STARTED.md`, this file.
- Do not touch `C:\Users\side_\Documents\GitHub\Union` - it is an older,
  unrelated implementation.

## Repo map

| Path | Responsibility |
| --- | --- |
| `src/Lexer.cpp` | preprocessor (`#define`, `#ifdef`, `#elif`, OS macros), tokens, `f` float suffix |
| `src/Parser.cpp` | lenient C-like grammar -> AST, declarations, classes, match/switch, casts, `using namespace` |
| `src/Compiler.cpp` | name resolution, scopes, slots, bytecode emission, classes/enums/closures, width casts, return checks |
| `src/Vm.cpp` | stack VM, frames, calls, objects/classes, casts, arithmetic |
| `src/Value.cpp` | tagged `Value`, conversion, printing, equality |
| `src/Ffi.cpp` | `extern "C" from ...` library loading and call marshalling (libffi) |
| `src/LlvmBackend.cpp` | native backend (LLVM IR -> object file); the only native backend |
| `src/Builtins.cpp` | native core primitives (`__write`, `__os`, `__pow`, `error`, `syscall`, ...) |
| `src/Gc.cpp` | mark-sweep cycle collector over the `shared_ptr` heap |
| `src/Project.cpp` | `Project.japroj`, import loader, module search |
| `src/Lsp.cpp` | language server (shared by `jaco lsp` and `jaco-lsp`) |
| `src/Main.cpp` | CLI (`run`, `compile`, `build`, `init`, `tokens`, `ast`, ...) |
| `src/LspMain.cpp` | the standalone `jaco-lsp` executable |
| `tools/package.py` | `meson compile -C build package` -> `dist/` |
| `std/` | standard library written in Jaco (`namespace std`) |
| `tests/cases/` | golden tests (`.ja` + `.expected`), runner `tests/run_tests.py` |

## Architecture in one minute

```
source .ja -> preprocess -> lex -> parse -> AST
AST -> Compiler -> Chunk (functions of stack instructions, constants, locals)
Chunk -> Vm::run          (reference backend, runs everything)
Chunk -> LlvmBackend      (only native backend, optional at build time)
std/*.ja runs on top of a small native core (`__`-prefixed globals).
```

- `Value` is a tagged struct: null, bool, int (128-bit + width/signedness),
  float, string, array, object, class, function, native.
- A call creates a heap `Frame` (`shared_ptr`) with numbered slots; closures
  capture the defining frame, so variables are captured by reference.
- Classes hold methods/default fields/parent; instances hold fields + class.
- The compiler resolves every name to `(depth, slot)` or a global path.

## Build, test, style

```powershell
meson setup build
meson compile -C build
meson test -C build

cmake -S . -B build-cmake -G Ninja
cmake --build build-cmake
ctest --test-dir build-cmake

python tests\run_tests.py            # golden tests
python tests\run_tests.py --update   # regenerate .expected after reviewing output
python tests\docs_test.py           # run every ```ja example in the docs
python tests\differential.py        # VM vs the LLVM native backend
python tests\fuzz_diff.py           # fuzz the same comparison
python tools\package.py             # package a Meson build into dist/
meson compile -C build package      # same, through Meson
```

- The native backend needs an LLVM-enabled build (`-Dllvm=enabled` when
  `llvm-config` is on PATH); a build without LLVM still runs everything on the VM.
- A running Jaco game can lock `build\jaco.exe`; close it or use another build dir.
- Style: `snake_case` functions/variables/parameters/members, `PascalCase`
  structs/classes/enums/namespaces, lowercase comments only where useful.

## Ground rules

1. Rebuild and run golden tests + `meson test` + `ctest` after every feature.
   Never report something as done without evidence.
2. Keep the tree releasable: no half-migrated state. If a change is too large
   for one pass, finish the smallest complete slice and write the rest here.
3. Every language change gets a positive test, and every rejection a negative
   test with the expected message.
4. Update `README.md` / `LANGUAGE.md` when syntax or semantics change.
5. Preserve user files; never delete things you did not create.
6. Commit at logical checkpoints with clear messages.
7. Record every non-obvious design decision in the Decision log.

---

# Remaining work

## Priority 0 - the foundation

These are the things that decide whether everything else stays fixable. Do
these before polishing features:

1. **One language, one semantics.** The VM and the native backend are two
   implementations of one language and they already drifted (null printing,
   unsigned printing, main arguments, struct returns). The VM is the semantic
   reference. `tests/differential.py` and `tests/fuzz_diff.py` are the gate:
   every language feature lands with corpus cases in the same commit (positive
   cases, and a `.native_error` for anything the native backend rejects), and
   every known VM/native divergence is listed here instead of discovered by
   users. Never let a backend silently miscompile - rejection is always
   acceptable, divergence is not.
2. **A sound type story.** "Statically shaped, dynamically typed" only works
   if it is principled: annotations are enforced at destinations, member
   access is checked for known types (visibility, constness, existence) and
   `auto` now infers from its initializer. Still open: generics checking and
   deeper inference (members, indexing), and keeping the lenient runtime
   semantics for the dynamic cases.
3. **Diagnostics you can act on.** One error at a time with a plain message was
   the state; now warnings (unused variable, unreachable code, unknown member,
   shadowing) are reported, `--json` output exists and a compile reports every
   error of independent top-level items (up to 20). Still open: error codes,
   recovery *inside* one function or class, and more `--json` coverage.

## Phase 6 continuation

The rest of the polish list:

- Native backend: full language support. It is a scalar-only backend today:
  classes/objects, structs, methods, variadic functions, string
  concatenation and 128-bit integers are VM-only (rejected loudly), and
  native arithmetic is 64-bit two's complement while the VM is 128-bit exact.
  The proper fix is to give the native backend the language's object model,
  in stages (the class/enum metadata already ships in the `Chunk`):

  1. Struct/object values: `NewInstance` allocates a layout-sized block,
     `SetField`/`GetField` become GEP + store/load, object literals and
     positional constructors work, and slot metadata records the class name
     (so `.Length` and `.field` are distinguishable). No GC - the native
     subset can leak and say so. **Done.**
  2. Struct-by-value extern calls: build LLVM struct types from the layout,
     pack objects into aggregates for arguments and unpack aggregate returns
     into fresh objects; LLVM implements the platform ABI (registers, sret).
     **Done, with an explicit MS x64 coercion** (LLVM's own aggregate
     lowering does not follow the Microsoft rules; see the decision log).
  3. Global initialization: compile the module init function and call it
     before `main`, so enum constants (`Color::Red`), library globals and
     global variables exist natively.
  4. Then methods, variadic functions, string concatenation and 128-bit
     integers for full parity. Closures are done (heap frames with a parent
     chain, thunks carrying the captured frame).

  Until those stages exist, programs that need the dynamic runtime run on
  the VM.
- Threading (cross-platform): the OS part is already solved by C++ -
  `std::thread`, `std::mutex` and `std::atomic` map to `CreateThread` /
  `CRITICAL_SECTION` on Windows and pthreads elsewhere, so the VM needs no
  platform-specific code. The work is in the runtime: (1) the heap registry /
  GC and the global map are process-wide and unsynchronized today (the
  documented single-threaded limitation), so they need a mutex first - a
  stop-the-world scheme can come later; (2) native-core primitives
  `__thread_spawn(fn)` and `__thread_join(handle)` where each thread owns its
  own `Vm` and frame stack and shares only the immutable `Chunk` and values
  passed explicitly; (3) `std/thread.ja` with `Thread` and a `Channel<T>`
  (mutex + condition variable) for message passing; (4) later `Mutex` and
  `Atomic` classes for shared memory. Start with isolated workers plus
  channels (no data races); shared-memory threads are the risky second step.
  The native backend rejects thread primitives like it rejects `__time_ms`.
  **Done except stop-the-world**: (1) the registries take a mutex, (2)-(3) are
  `__thread_spawn`/`__thread_join` (plus `__mutex_*`, `__cond_*` and
  `__atomic_*`) with `std/thread.ja`'s `thread`, `mutex`, `atomic` and
  `channel<T>`; a worker gets its own `Vm`, a globals snapshot and its return
  value through `join`. Still open: a stop-the-world collector.
- `constexpr` with real compile-time evaluation, meaningful `volatile`,
  `static` field/method semantics.
- `++`/`--` on field and index targets (only plain variables work today).
- Tooling: `jaco fmt` formatter (conservative: re-indents and cleans
  whitespace, never reflows; configured by `.jaformat` and also served by the
  LSP), deeper LSP (go-to-definition exists), package manager (jaco.toml +
  `fetch`/`add` exist; a registry does not), docs site, playground.
- Cross-platform native backends: x86-64 SysV (Linux/macOS), ARM64.
- Self-hosting experiments: write a non-trivial tool in Jaco (JSON parser,
  calculator, static site generator) and fix the pain points it reveals.

## Working autonomously

- Pick the first open task, do it end to end, test it, update this file.
- If blocked by a missing dependency (e.g. an LLVM build), do the next
  independent task instead and leave a note.
- Commit after each completed item.

## Progress

Done so far (details in the git history and the decision log below):
Phases 1-5 - strict bit sizes, runtime errors with stack traces, garbage
collection, libffi FFI with raylib headers, and native/VM parity work. Since
then: `match` expressions with enum patterns and exhaustiveness checks,
return checks for non-void functions, `main`'s third `envp` parameter, the asm
backend removed (LLVM is the only native backend and the default), packaging
(`jaco-lsp` executable plus `dist/` with libffi and `std/`), and dynamic-CRT
linking so native executables are ~9 KB instead of ~120 KB. The `.jbc` format
is now versioned, explicitly little-endian and 128-bit exact, pinned by
`tests/bytecode_test.cpp`. The documentation examples are checked: every
`ja` block in `LANGUAGE.md`, `GETTING_STARTED.md` and `README.md` is compiled
and run by `tests/docs_test.py` (blocks tagged `ja fragment` are the only
ones skipped), which already caught and fixed real drift (a struct method
the language rejects, `string::upper` without its namespace, a macro that
collided with a function name). Class-member visibility is enforced: private
fields, methods and static members are only reachable from inside their own
class. The standard library is reachable without its prefix (`io::println`
after `import std/io`), with `std` searched last so nothing existing changes.
The bytecode now carries a class table (fields in order, parent, struct flag)
and an enum table (member values when constant) for the native backend.

## Decision log

- Phase 1: class field types and parent links are registered in
  `collect_globals` under both the unqualified and namespace-qualified class
  name, before any function compiles, so field lookups are independent of
  declaration order and follow inheritance (`class_fields`, `class_parents`).
- Phase 1: `this` gets a slot type (the qualified class name) so `this->field`
  writes are cast like any other field write, including constructor macros
  (`set_all` / `zero_all`).
- Phase 1: `bool` stays a distinct value kind; `i1` sign-extends and `u1` is
  0/1 - covered by the cast to the declared type, never conflated.
- Phase 1: generic element writes (`Vector<i8>`) cannot be cast reliably:
  generics are erased, `T` has no width at compile time, and arrays store
  untyped `Value`s. `T[]` element writes are cast when the container's
  declared type is known; a single-argument generic class with an `items`
  field is treated as element type `T` for direct indexing.
- Phase 1: numeric class field defaults are cast too, so an uninitialized
  numeric field is `0` (`false` for `bool`) rather than `null`, matching what
  `i8 x` without an initializer already did for locals.
- Phase 1: positional constructor field filling (`Box(300)` with no
  user constructor) still bypasses the cast because the VM fills fields by
  position with no type information; a written constructor casts its
  parameters through normal parameter binding.
- Out of scope, recorded: arithmetic does not propagate `int_bits` /
  `int_signed`, so mixed-signedness comparisons and division use the signed
  128-bit value (`u128 x = (u128)-1; x > 0` is false). Width is enforced at
  destinations, which is what Phase 1 asks for.
- Phase 5: the native backend reconciles the simulated evaluation stack at
  every jump target (depth and value shape); a target reached with two
  different depths is a compile error. This fixed the `input_probe` hang and
  the `&&` / `||` miscompile.
- Phase 5: the native backend tracks value kinds (int, float, string, bool,
  null) through locals and expressions. Printing now matches the VM:
  `%lld` / `%llu` for signed / unsigned, `%.15g` for floats (with the Windows
  varargs duplicate in `%rdx`), `true` / `false`, `null`, `%s` for strings.
  String comparisons call `strcmp`.
- Phase 5: external calls follow the Windows x64 ABI: integer and float
  arguments in their own register classes (`%rcx/%rdx/%r8/%r9`, `%xmm0-3`),
  the 5th+ integer argument at `32(%rsp)`, bool returns normalized with
  `movzbq`, float returns read from `%xmm0`.
- Phase 5: unsupported operand combinations fail loudly at compile time
  (string arithmetic, string-to-number casts, 128-bit casts, printing or
  branching on function values, float arguments to user functions, `main`
  with an argument vector).
- Phase 5: known native-subset limits, documented rather than silently
  miscompiled: arithmetic is 64-bit two's complement while the VM is 128-bit
  exact (overflow past i64, and `u64` values above i64 during arithmetic,
  differ); parameters now carry their declared type (see the function
  metadata entry below) but array elements still carry no static kind, so
  printing a non-integer value read from an array is assumed integer;
  division by zero and out-of-range indexes produce `0` natively where the
  VM produces `null` (an out-of-range string index gives `""` instead of
  `null`); shift counts >= 64 wrap at 64 bits.
- FFI `bool` returns are now real `Bool` values in the VM (they were raw
  integers), matching the declared type and the native backend.
- Phase 2: `Instruction::line` is the line of the innermost statement or
  expression being compiled (`Compiler::current_line`), so saved bytecode and
  disassembly carry useful locations too.
- Phase 2: a `RuntimeError` thrown while an instruction executes is annotated
  by the VM with the instruction line and a trace of every live call frame
  (innermost first) plus the operand stack depth. The CLI renders it with the
  existing clang-style reporter. Per-frame source files are not tracked in the
  AST yet, so the trace shows the function name and line while the `-->` path
  is the file given on the command line.
- Phase 2: `error(message)` is a native-core intrinsic. Lenient semantics are
  unchanged (missing field/index/key and division by zero still give `null`);
  FFI load/symbol failures, `error()`, and null pointers passed to
  `__cstr`/`__peek_*`/`__poke_*` are hard errors. `tests/errors/*.expected`
  compares stderr; a `@platform <name>` first line marks platform-specific
  cases.
- Phase 3: ownership stays with `std::shared_ptr`; the collector is a cycle
  breaker. A process-wide registry of weak references tracks frames,
  function objects, instances, arrays and classes, and a mark pass from every
  VM root set finds the unreachable ones, whose outgoing references are then
  cleared so their refcounts reach zero. This keeps `Value`, the bytecode and
  the embedding API unchanged (the arena/mark-sweep option in this brief would
  have changed all of them).
- Phase 3: roots are the operand stack, live call frames, globals and VM
  temporaries; each `Vm` registers a root provider on construction and removes
  it on destruction. The C API only returns exit codes and error text (no
  `Value` escapes), so the `Vm` itself is the host root - no handle table is
  needed.
- Phase 3: collection runs only at instruction boundaries, triggered every
  4096 tracked allocations or by `__gc_collect()`; `__gc_objects()` reports
  live tracked objects and is what `tests/cases/gc.ja` asserts on.
- Phase 3: known limits: the heap registry is process-wide and unsynchronised
  (the VM was already single-threaded), and native function captures
  (`std::function`) are not traced, so a native closure must not capture
  `Value`s (none of the current ones do). Strings, native functions and
  function prototypes are not tracked because they cannot form cycles.
- Phase 4: the extern signature grammar (`ExternSignature.hpp`) is shared by
  the VM FFI and the native backend and encodes exact integer widths, floats,
  structs with field names/layout and a variadic marker. Old single-letter
  signatures still parse.
- Phase 4: extern symbols and libraries now resolve lazily on the first call
  instead of at module init, so a binding file can declare a whole library
  without one missing symbol breaking the program.
- Phase 4: libffi is optional. Only its headers are vendored
  (`vendor/ffi/include`) so a package manager include directory cannot shadow
  the standard C headers; on Windows the MSYS2 `libffi.dll.a` import library is
  linked and `libffi-8.dll` must be available at runtime. Without libffi the
  old fixed-signature path stays for integers and pointers.
- Phase 4: raylib types are translated from `vendor/raylib/*.h` by
  `tools/translate_raylib.py`: color constants become namespace globals
  because macros do not cross import boundaries, function-pointer fields
  become opaque pointers, fixed-size array fields are expanded into separate
  fields to keep the C layout, and header-only helpers are only bound when the
  DLL actually exports them.
- Native `main(i32 argc, i8** argv)` is supported: the entry wrapper turns the
  OS argv into a VM-style array of strings, so `argc`, `argv[i]` and string
  comparisons agree with the VM. Struct-by-value raylib calls stay VM-only in
  the native subset.
- LLVM: the monorepo is cloned sparse and shallow into `vendor/llvm`
  (`llvm/`, `cmake/`, and `libc/` which LLVM's build now requires) and built
  with `-DLLVM_TARGETS_TO_BUILD=X86 -DBUILD_SHARED_LIBS=OFF` and no tools,
  tests, examples or docs. The `llvm` Meson option enables
  `src/LlvmBackend.cpp`; `--backend llvm` emits an object file and links it
  with clang. The LLVM backend lowers the same scalar subset as the asm
  backend (integers, floats, control flow, direct calls, printing, externs)
  with real typed IR and LLVM's O2 pipeline instead of hand-written asm.
  Current coverage: arrays, `.Length`, string comparisons, casts, `**`, the
  native-core math/alloc helpers and `__new_array` are in as well, and 28 of
  the 36 differential programs match the VM exactly. Not covered yet: the
  argv array for `main`, float arguments to user functions (no interprocedural
  kind info), classes/closures (the dynamic runtime), `null` printing,
  `syscall`, and unsigned printing. Unsupported constructs fail loudly.
- Direction (user decision): the LLVM backend replaces the asm backend.
  Once LLVM covers the differential corpus, `AsmBackend.cpp` is deleted and
  LLVM becomes the only native backend. `asm` stays the default until then so
  existing programs keep compiling.
- Executable output (`.exe`) now defaults to an embedded-VM executable: a copy
  of the jaco binary with the bytecode appended (`[exe][payload][length]
  [magic]`) that runs the payload at startup. This gives executables the whole
  language and standard library. `--backend asm` still produces real machine
  code for the native subset, which is checked against the VM by
  `tests/differential.py`.
- The native backend now lowers `std.io.println`/`print` (any argument count),
  `.Length` on arrays and strings, and `**`; these are the last non-OOP pieces
  it was missing. Full stdlib parity for the asm backend would need runtime
  type tags in every value, which is a separate runtime rewrite - the embedded
  VM executable covers that need meanwhile.
- Embedded executables were removed: executable output is native only (the
  asm/LLVM backend). The VM is only available through the `jaco_runtime`
  embedding library (`include/jaco/Embed.hpp`), which runs bytecode from disk
  or memory for host programs that link it.
- Binary size: nothing needs to change in the code. `--buildtype=release`
  removes debug info (2.13 MB -> 1.62 MB), `-Db_lto=true` removes dead code
  (-> 1.45 MB) and stripping the symbol table finishes it (-> ~0.89 MB). The
  remaining big item is `<iostream>` (~85 KB in a minimal program); replacing
  it with `<cstdio>` is a later cleanup.
- Direct device access: `syscall(number, ...)` is a portable table
  (read/write/open/close/seek/remove/exists/getcwd/exit) implemented by the VM
  in C++ per platform and by the native backend as real `syscall`
  instructions on Linux and CRT calls on Windows (Windows has no stable
  syscall ABI). `std/io` wraps it as `device_*` plus
  `open_read/open_write/open_append`, and `input`/`read_line` now run on it.
  The open flags are the platform's own, which is why `std/io` picks them
  with `#ifdef JACO_OS_*`. The native backend needs a constant syscall number.
- `__cstr` of an already-string value is the identity now (it used to go
  through `to_int` and fail), matching the native backend.
- Phase 6: `match` is an expression when it appears in expression position
  (`MatchExpr`). Each arm leaves exactly one value and jumps past a `null`
  fallback, so an unmatched subject is `null`. At statement start it is still
  the statement form, whose arm values are discarded - `return match (...)`
  or an assignment is needed to keep the value.
- Phase 6: a match expression must be exhaustive. A `_` arm always satisfies
  it; otherwise the subject's declared type (or, failing that, the arm
  patterns themselves) must name a known enum and every member must be
  covered. The error lists the missing members. Statement matches are not
  checked because they have no value. Enum coverage accepts both
  `Color::Red` and `Ns::Color::Red` spellings.
- Phase 6: a block arm of a match expression yields its last expression
  statement (`null` when it does not end with one), because the language has
  no general block-value semantics and `if` is a statement. Documented in
  `LANGUAGE.md`.
- Phase 6: return checks are errors, not warnings. The all-paths analysis is
  deliberately conservative: `if` needs both branches, `match` needs every arm
  returning plus `_`, `switch` is walked backwards so clause fallthrough into
  a returning clause counts (a `break` never counts as returning) and needs a
  `default`, blocks stop at the first terminating statement. Loops are never
  assumed to terminate, so a function ending in `while (true)` needs an
  explicit `return` (or a `return` inside).
- Native `main` now supports the third `envp` parameter: the entry wrapper
  builds the same `[count][capacity][strings...]` array as `argv` from the
  CRT's `%r8`, which is saved before the first `malloc` because it is
  caller-saved. `main`'s `argv`/`envp` slots are `SlotKind::StringArray`
  (not `String`): `.Length` reads the array count, indexing yields string
  elements. Saved registers also moved out of the 32-byte call shadow space.
- The asm backend is gone (user decision carried out): `src/AsmBackend.cpp`,
  its header, the `jaco asm` command, `--emit-asm` and `--backend asm` were
  removed, and `-o app.exe` now defaults to LLVM. A build without the `llvm`
  feature has no native backend and says so; the VM still runs everything.
  `tests/differential.py` and `tests/fuzz_diff.py` now check LLVM.
- LLVM closed the gaps the differential corpus exposed: `main`'s argv/envp
  arrays (same `[count][capacity][pointers]` layout as the VM), `syscall`
  (libc/CRT calls on every platform - no raw syscalls needed), `null`
  printing and `null` equality (`null` only equals `null`), unsigned
  printing (`%llu` when the slot is known unsigned), and a `StringArray`
  kind so `.Length` and indexing of argv/envp work. Float arguments to user
  functions are rejected loudly (the callee has no static kind for its
  parameters), matching what asm did.
- `JACO_DUMP_IR=1` writes the unoptimized LLVM IR next to the object file;
  it is the quickest way to debug a native miscompile.
- Packaging: `tools/package.py` (run as `meson compile -C build package`)
  copies `jaco`, `jaco-lsp`, the libffi shared library and `std/` into `dist/`;
  Meson builds are preferred when no build directory is given. `std/` has to
  ship because imports are resolved next to the executable. The libffi file
  keeps its SONAME name (`libffi-8.dll`, `libffi.so.8`): the executable's
  import table records that exact name, so renaming it breaks loading (a
  static libffi was tried and needs mingw runtime symbols that do not link
  cleanly here).
- `jaco-lsp` is a second executable (`src/LspMain.cpp`) sharing
  `jaco_runtime`, so editors can launch the language server directly instead
  of `jaco lsp`.
- Extern library paths resolve at compile time relative to the `.ja` file that
  declares them (walking up from it, like the runtime search), so
  `std/raylib/raylib.ja` can keep `raylib.dll` / `raylibdll.lib` beside itself
  and programs importing it work from any directory. The resolved path is
  baked into the bytecode; if it is stale at run time, `load_library` retries
  with the bare file name through the normal search.
- A Meson build now packages automatically: `tools/package.py` runs as a
  default custom target (with `--stamp`) after `jaco`/`jaco-lsp` link, so
  `dist/` is always current. `meson compile -C build package` still runs it on
  demand. The std copy skips dangling symlinks (a broken `libraylib.so` link
  used to abort packaging).
- On ELF platforms (`libraylib.so`) there is no separate import library: the
  shared object (or a static `.a`) is what the linker takes. The `.a` links
  raylib statically into the executable, while a `.so` leaves it as a runtime
  dependency that must sit next to the program.
- `-O0..-O3` now select the LLVM optimization pipeline (`-O` before this only
  drove the bytecode constant folder, so every native build used O2). Without
  a flag the native backend still uses O2. Measured on this machine: debug
  compiler 13.4 MB, release+LTO 1.35 MB, stripped 0.77 MB.
- Native executables are no longer huge: on MSVC-based Windows toolchains the
  link uses the dynamic CRT (`/NODEFAULTLIB:libcmt`, `/DEFAULTLIB:msvcrt`,
  `/DEFAULTLIB:legacy_stdio_definitions`) when `clang -dumpmachine` reports a
  `*-msvc` target. The static CRT was ~110 KB of every exe. Measured: empty
  main 118.8 KB -> 8.7 KB, snake + raylib 123.9 KB -> 12.8 KB. Nothing is
  compressed or packed; the exe imports the CRT that ships with Windows, and
  the object is still optimized normally.
- Native externs now keep two things the asm removal had dropped: the real C
  symbol name (a Jaco global may be namespaced, e.g. `raylib.InitWindow` is
  the symbol `InitWindow`) and the link/runtime libraries from
  `extern "C" from "lib" using "import.lib" { ... }`. `emit_llvm_object`
  returns them as `NativeLinkInfo`; the CLI adds the import libraries to the
  clang command and copies the runtime DLLs next to the executable (this is
  what makes `std/raylib` programs link and run natively again - the asm
  backend used to pass them through `# jaco-link:` comments).
- Native parity round: `foreach` and `for i in a..b` now run natively
  (`OpCode::Length` and `OpCode::MakeRange` are lowered; a range counts down
  when the start is larger, matching the VM). `bit_cast` reinterprets the
  register pattern instead of converting, and `(char)n` builds the
  one-character string. Casting a non-string runtime value to `string` is
  rejected loudly (it used to be a silent miscompile); the VM still does it.
  The differential corpus grew to 52 programs covering foreach, ranges,
  match expressions, namespaces, compound assignment, enums, classes,
  structs, closures, variadics, generics, globals, skiparg and the cast
  forms; every rejected program has a `.native_error`.
- Bytecode format version 2: the header is the 6-byte magic `JACOBC` plus a
  little-endian `u16` version (the old files were `JACOBC01`, so they are
  recognized and rejected with "recompile it from source"). Every numeric
  field is fixed-width little-endian - `i32`, `u64`, `f64` as its `u64` bit
  pattern, and a 128-bit integer as two `u64` halves (low, then high), which
  is exact two's complement on any host. Counts are validated (non-negative,
  capped) and string lengths are checked against the remaining bytes before
  allocating, so a corrupt file is a clean `CompileError`, never a bad
  allocation or a misread. Bump `format_version` in `src/BytecodeIO.cpp`
  whenever the layout changes; `tests/bytecode_test.cpp` pins the header,
  the exact 128-bit/float bytes, the full round-trip (memory and file) and
  the version/magic/truncation errors.
- Bytecode format version 3 adds the class and enum tables: per class its
  qualified name, parent, `is_struct` and instance fields in declaration
  order; per enum its members and their values when they are known at
  compile time (a non-literal member makes the following auto values
  unknown). The compiler fills them from what it already resolves, and
  `jaco disasm` prints them. This is the metadata the native backend will
  read for object layouts instead of reverse-engineering `MakeClass`.
- Bytecode format version 4 adds function metadata: `FunctionProto` now has
  `param_types` (parallel to `params`) and `return_type`. The native backend
  seeds a parameter slot's value shape from its declared type (string/char ->
  String, floats -> Float, bool -> Bool, arrays/pointers stay Int) and gives a
  call result its callee's return shape. This fixed three silent
  miscompiles: string parameters were treated as arrays (`.Length` and
  indexing read the char buffer as `[count][capacity][...]`), returned strings
  printed as pointers, and `GetIndex` on any string used the array layout.
  String indexing now loads the byte and builds a one-character string, and
  `SetIndex` into a string is ignored like the VM (strings are immutable)
  instead of writing through the pointer. Float arguments to user functions
  are no longer rejected: the caller converts an int argument to float (and
  back) exactly as the VM's parameter binding would. `examples/brainfuck.ja`
  (a Brainfuck interpreter) runs on both backends and exposed the bugs.
- Docs examples are a test: `tests/docs_test.py` extracts every fenced `ja`
  block from `LANGUAGE.md`, `GETTING_STARTED.md` and `README.md`, runs it on
  the VM and requires exit code 0; it also runs every `examples/*.ja` except
  the windowed raylib demo. A block that is only a sketch is tagged
  `ja fragment` and skipped. The examples were rewritten where they did not
  run (undefined names, `...` placeholders, a struct method, wrong stdlib
  names), so the docs now show code a user can actually paste.
- Visibility enforcement (the first slice of the type checker): `private`
  fields, methods and static members are recorded per qualified class and
  checked on reads, writes, `Class::member` paths and `super->member`. The
  rule is C++-like: only the declaring class itself may access a private
  member, never a subclass. A separate `class_context` (not `current_class`)
  is used because field initializers are compiled before `current_class` is
  set but are still class code. The check needs a known static type, so a
  receiver of unknown type (`auto`, a call result) is still unchecked, and
  constructors are not enforced yet - both recorded for the full checker.
- Const correctness: a const method cannot write a non-mutable field (it
  could already) and cannot call a non-const method on `this` or `super`;
  calling a non-const method on another instance is allowed, as in C++.
  Instance methods and their constness are recorded per class and looked up
  through the parent chain (an override shadows the parent's method); static
  methods are exempt because they have no receiver. There is no const
  qualifier on variables or parameters yet, so "const" only constrains the
  method's own `this`.
- Namespacing ergonomics, decided: keep explicit namespacing, but make `std`
  an implicit last-resort namespace. `import std/io` now gives `io::println`
  without a `using` directive. It is searched after locals, class members,
  explicit `using` directives and the current namespace, so every name that
  resolved before resolves to the same thing (a name that used to be an
  error can now find a std name). An alias syntax (`import ... as ...`) was
  rejected as unnecessary for now; `using namespace std;` still works and
  takes priority. `tests/cases/implicit_std.ja` and `std_shadowing.ja` pin
  the behavior and the precedence.
- Warnings: `compile_source` takes an optional warning sink, the compiler
  records plain "line N: message" strings and the CLI renders them through the
  same clang-style reporter as errors (`warning:` in yellow). Two warnings
  exist: unused local (a slot is marked read whenever a `GetLocal` for it is
  emitted, including reads from closures at any depth; parameters, `this` and
  `$`-prefixed hidden names are excluded) and unreachable code (a statement
  after `return`/`break`/`continue` in the same statement list; `if` branches
  are deliberately not analyzed to avoid false positives). Tests live in
  `tests/warnings` and share `run_error_tests.py` with the error cases
  (warnings expect exit code 0).
- Unknown-member warning: reading `instance.member` when the instance's type
  is a known class and the member is neither a field nor a method (static
  methods included, since they are attached to the class too) warns. Writes
  are exempt because the VM creates fields on assignment, and `.Class` is a
  built-in. It is a warning rather than an error because unknown members are
  documented lenient (`null`) behavior; the warning catches typos without
  breaking dynamic programs.
- `--json` diagnostics: a tool flag stripped from the command line before the
  first `--` (so program arguments after `--` are never touched). It switches
  the shared reporter to one JSON object per line on stderr
  (`severity`, `message`, `file`, `line`), for errors and warnings alike.
  The error-test runner reads leading `@args` / `@platform` directives from an
  `.expected` file, so the JSON case is tested with `@args --json`.
- The language server publishes compiler warnings as severity-2 diagnostics
  (the error, when there is one, replaces them). `lsp_test.py` checks that an
  unused local produces exactly one warning diagnostic on the right line.
- The LSP supports go-to-definition (`textDocument/definition`) for locals,
  globals (functions, classes, enum members, variables), class members and
  namespaced paths, resolving the receiver through local types and `using`
  directives. The document index now records a declaration line for every
  entry (it used to keep names only), and the range points at the name on the
  declaration line. Keywords and unresolvable names return null.
- Writing `std/json.ja` as the self-hosting exercise found two things.
  `dynamic_cast<T>` compared the raw type name against the runtime class name,
  which is qualified, so it never matched a namespaced class; the compiler now
  resolves the cast type like any other class name (so `dynamic_cast<Map>`
  works from outside `std`). And `arr[arr.Length] = x` silently does nothing
  (the VM ignores out-of-range writes) even though `GETTING_STARTED.md`
  advertised it as append; the docs now show `arr = arr + [x]`. Whether an
  index equal to Length should append is an open language decision (it would
  need the same behavior in the native backend).
- `__type(value)` is a new native-core primitive returning "null", "bool",
  "int", "float", "string", "array", "object", "class", "function" or
  "native"; `std/string` exposes it as `string::type_name`. It exists because
  a JSON stringifier given an `any` must tell a string from an array (both
  index and have `.Length`) and there was no way to do that in the language.
  The native backend does not lower it, so it rejects such programs loudly.
- `std/map.ja` is an insertion-ordered `Map` (linear scan over parallel key and
  value arrays - arrays are the only container the VM has) and `std/json.ja`
  builds on it: `json::parse`, `json::stringify`, `json::pretty`. JSON objects
  are `Map`, arrays `any[]`, numbers `i64` unless they have a fraction or
  exponent (`f64`), plus `string`, `bool` and `null`. `\u` escapes become
  UTF-8 bytes (surrogate pairs combined), malformed input is a runtime error
  with the offset. The docs table lists both modules.
- `std/set.ja` is a `Set` backed by `Map` (values map to `true`), and
  `std/testing.ja` has `assert`, `assert_equal` and `assert_not_equal` that
  throw a runtime error with the message on failure - a test program stops at
  the first failure with a trace. Both are covered by the `set.ja` golden
  case.
- `std/time.ja` wraps two new native-core primitives: `__time_ms` (system
  clock, milliseconds since the Unix epoch) and `__sleep_ms` (thread sleep),
  exposed as `time::millis`, `seconds`, `sleep` and `elapsed`. The native
  backend does not lower them and rejects such programs. Its golden case only
  asserts tolerant properties (the epoch is past 2020, a 20ms sleep spends
  at least 15ms) so it cannot flake.
- The project manifest is `jaco.toml` (TOML, Cargo-flavoured): `[package]`
  holds name/version/main/sources/output/target and `[dependencies]` entries
  are either `name = { path = "..." }` or `name = { git = "...", tag/branch }`.
  `src/Toml.cpp` is a subset parser (comments, `[tables]`, basic and literal
  strings, integers, booleans, arrays, inline tables - no arrays of tables,
  dates or multiline strings). The legacy JSON `Project.japroj` is still read
  when no jaco.toml exists, so existing projects keep working (`jaco build`
  looks for jaco.toml, then Project.japroj, then jaco.json).
- Mini package manager: a dependency puts its directory and `src/` on the
  import search path (`import util` finds `../util/src/util.ja`), `jaco fetch`
  clones git dependencies into `deps/<name>` (and checks out the tag/branch),
  `jaco add` inserts an entry into `[dependencies]` textually (comments are
  kept) and `jaco init` writes jaco.toml. A version-only dependency is a clear
  error until there is a registry. `tests/project_test.py` covers a path
  dependency build, init, add, a missing dependency and malformed TOML.
- More stdlib in one batch: `functional` (map/filter/reduce/each/any/all/
  find/count/zip/enumerate/take/drop/flatten/compose), `algorithm` (in-place
  insertion sort with a comparator function, is_sorted, reverse, min/max,
  min/max_element, binary_search, count_if/find_if/any_of/all_of/none_of),
  `pair`, `optional`, `result`, `queue`, `stack`, `char`, `hash` and
  `random`. Function values already worked as arguments, so none of this
  needed a language change. Design choices: `Optional(null)` is empty (a
  dynamic language has no separate empty state), `Result` carries an error
  message (ok when empty), `Queue` pops by advancing a head index, `Stack`
  reuses popped slots, `Random` is a deterministic xorshift64 (same seed,
  same sequence) and `character::code` returns the first UTF-8 byte through
  the new native-core `__byte_at` (casting a string to an integer parses
  digits, it does not give bytes). Tests: `std_functional.ja`,
  `std_containers.ja`, `std_misc.ja`.
- Writing those modules hit another gap: `this->field++` was rejected
  ("++/-- currently supports variables only"). It is supported now (see the
  inc/dec entry below); the std modules still use explicit assignment where
  it reads more clearly.
- `++`/`--` now accept member (`box.value++`, `Counter::created++`,
  `this->field++`) and index (`items[i]++`) targets, prefix and postfix. Two
  VM details shape the code: `SetLocal`/`SetGlobal` only peek the stack (the
  value stays), while `SetField`/`SetIndex` pop their operands and push the
  result. The postfix member/index form therefore keeps the old value in a
  hidden local slot - the object and the new value must be adjacent for
  `SetField`. Const methods still reject writes through `check_mutation`
  (mutable fields are allowed) and the LLVM backend gained the `Dup2`
  opcode. Tests: `inc_dec_targets` (member, static member, index, mutable
  field in a const method, i8 wrap) and the native `inc_dec` diff case.
- Operator overloading is a compiler rewrite, not a VM feature: the parser
  accepts `fn operator+(...)` (one of `+ - * / % == != < <= > >=`) as a method
  name, and `compile_binary` turns `a + b` into `a.operator+(b)` when `a`'s
  static type declares that operator. It therefore inherits visibility and
  const-method rules, needs no new opcode, and the native backend is
  unaffected (classes are VM-only there). `expression_type` now knows method
  return types and the result of a rewritten binary, so `a + b + c` chains.
  Not supported yet: unary operators, `[]`/`()`, and rewriting `+=` (it stays
  numeric). Without a matching operator the old lenient behavior is
  unchanged, and `Vec3(...) + Vec3(...)` works because a constructor call has
  the class type (`operator_overload` golden test, `operator_bad` error
  test, documented in LANGUAGE.md).
- Error recovery is now per statement, not just per top-level item:
  `compile_statements` catches a `CompileError`, records it (up to 20),
  restores the function state (scope stack, loops, slot types, plus namespace/
  using/class context) and keeps compiling the rest of the block. The return
  check is skipped for a function that had an error, to avoid a cascade. The
  emitted code of a broken item is never run - the compile throws
  `CompileErrors` at the end. `multi_error_class` now reports both broken
  methods.
- Name suggestions were noisy: every candidate (including generic type
  parameters like `T`) was considered for every typo, and one-letter names
  always "matched". Candidates are now searched innermost-scope first, type
  names only in type contexts, and names shorter than three characters need
  an exact (case-folded) match. The undefined-member message names the whole
  expression but quotes the missing part first (`undefined name 'p' (used in
  'p.x')`), and the CLI/LSP underline the first quoted name that actually
  occurs in the line as a whole word (so a warning about `'Circle' has no
  member 'diameter'` underlines `diameter`, not column 0).
- `to_string` convention: a class method `fn to_string() -> string` is used by
  `std::string::to_text`, which `std::io`'s `join` (print/println) and
  `std::string::format` (printf) call. The raw `__writeln` primitive does not
  consult it because that would need a VM re-entrant call; documenting the
  convention was cheaper and covers the std paths users actually print
  through. A `plain` object without it still prints as `<Object Name>`.
- `jaco fmt` is deliberately conservative: it re-indents by delimiter depth
  (counting `{ ( [`, so multi-line calls and literals indent naturally),
  strips trailing whitespace, collapses blank-line runs, keeps preprocessor
  lines at column 0 and never touches anything inside a string or comment.
  It cannot reflow code because the lexer drops comments - a real
  AST-and-comments formatter is a separate project. Tabs in indentation
  become four spaces per level. `--check` reports instead of writing.
  `tests/fmt_test.py` pins exact output, idempotency and `--check`.
- Generic parameters are scoped: `T` is a valid type only inside the class or
  function that declares it (a set saved/restored while compiling that
  declaration) instead of being inserted into the global type names, so a
  leaked `T` outside its generic declaration is now an unknown type. A
  generic type used with arguments is checked against its declared arity
  (`Box<i64, f64>` and `i64<f64>` are errors); zero arguments stay allowed
  because generics are erased (`Vector v = Vector()`).
- Registry plan (no hosting server needed at first): path and git
  dependencies work today. The next step is an *index* - a git repository of
  one TOML file per package (`name`, `description`, `repository`, `tags`) that
  can live on GitHub/GitLab for free - so `jaco add <name>` can look a package
  up and write a git dependency; `jaco fetch` already clones tags. Tarball
  hosting (GitHub Releases or any static host) comes next for reproducible
  downloads, and a real registry server (upload API, auth, versions) only
  when publishing needs it. The git index stays compatible with all of them.
- Multi-error reporting: `Compiler::compile` catches a `CompileError` per
  top-level item, restores the module state (function stack and its scopes,
  namespace/using stacks, class context, mutable fields) and keeps going, up
  to 20 errors. At the end it throws `CompileErrors`, a `CompileError` that
  carries every message (`what()` stays the first one, so the embed API and
  old handlers keep working); the CLI and the LSP report each message. The
  granularity is one error per top-level item: a second error inside the same
  function body is not reported, which avoids cascading errors. Covered by
  `multi_error` (two functions) and `multi_error_class` (a broken class
  followed by valid code, with no spurious errors from stale compiler state).
- Shadowing warning: a `LetStmt` whose name is still visible in any live scope
  (of this or an enclosing function) warns. It is checked at the declaration
  instead of in `add_local` so the line is exact, and parameters are not
  warned about. `for` initializers live in the enclosing scope in this
  language, so reusing `i` in a later loop warns - that is a true positive,
  and making `for` init its own scope would change where the variable is
  visible, so it is left alone.
- `auto` inference: a `LetStmt` declared `auto` takes the type of its
  initializer when `expression_type` knows it - literals through their
  declared type, casts and object literals from the node, and calls: a
  constructor call gets the class type and a function call gets its declared
  return type (`function_return_types`, collected with the globals). The
  initializer itself is still cast to the declared type (a no-op for auto), so
  the emitted code for the declaration does not change; later assignments use
  the inferred type, which is how `auto narrow = (i8)100; narrow = 200` now
  wraps to -56 as documented. Unknown initializers leave the variable
  dynamically typed.

- Editor and formatting conventions: `.jaformat` (TOML, searched upward from
  the file like `.clang-format`) configures `jaco fmt` and the LSP's
  `textDocument/formatting` with `indent_width`, `max_blank_lines` and
  `use_tabs`. The Zed extension prefers `jaco-lsp`, falls back to
  `jaco lsp`, drops a copied `tailwindcss` opt-in, sets a 4-space tab size
  and highlights the syntax the grammar actually knows (namespaces, import
  paths, constructors, the match wildcard, the newer keywords). The C++ side
  gets `.clang-format`, `.clang-tidy`, `.editorconfig` and `.gitattributes`
  as conventions (nothing reformats the tree automatically).
- Executable output falls back to an embedded VM: when the native backend
  rejects a program (or LLVM is not built in), `jaco build --backend llvm`
  and `jaco run -o app.exe --backend llvm` write a copy of the jaco binary
  with the bytecode appended (`[exe][payload][length u64][magic]`) that runs
  the payload at startup, instead of failing. The native path is tried first
  (a scalar program stays a ~10 KB native exe) and the fallback is announced.
  This reverses the earlier native-only decision because the user asked for
  builds that never fail on an unsupported feature; the exe is the size of
  jaco (~1.4 MB release) but runs the whole language with argv support.

- Native object model stage 1: instance values are malloc'd blocks of i64
  field slots laid out by the bytecode class table (ancestors first).
  `NewInstance`, positional construction and `GetField`/`SetField` index that
  layout, `.Class` and object printing work, `dynamic_cast` checks the parent
  chain, and parameters, returns and array elements carry their class name.
  No GC - native objects leak, which the documented subset accepts.
- Native object model stage 2 (struct-by-value externs): the extern signature
  already carries the C struct layout, so the backend builds one LLVM
  aggregate per struct, packs object fields into it by name and unpacks
  aggregate returns into a fresh object. The Microsoft x64 ABI is coerced
  explicitly because LLVM's IR-level aggregate lowering does not follow it:
  structs of 8 bytes or less travel as one integer register (even all-float
  ones, which LLVM would split across xmm registers), larger ones by
  reference (the caller's copy), and returns of more than 8 bytes use the
  hidden sret pointer in the first argument register. SysV builds keep LLVM's
  native classification, which is correct there. Verified with msvcrt `div`
  and raylib `Fade` / `CheckCollisionPointRec` (VM and native agree;
  `tests/diff/extern_structs.ja`).

- Native object model stage 3 (global initialization): the module init
  function is compiled like any other function and called at the start of the
  C entry wrapper, before main. Global variables and enum members are plain
  internal i64 globals (sanitized, numbered symbols) that init writes and
  every function reads; GetGlobal falls back to a global slot when the name
  is not a function, class or extern (an unknown name stays null, like the
  VM). Class construction in the init (MakeClass/Inherit/Method/ClassField/
  MarkStruct/Closure) keeps the VM's stack effects but only builds
  compile-time tokens, and `__bind_extern` calls are no-ops because externs
  resolve at compile time. The init is compiled first so later functions see
  the value shapes of the globals it defines. Covered by
  tests/diff/module_init.ja (enum constants, int/float/string/array/struct
  globals, global mutation); enum_match, globals and skiparg now run natively.

- Registry index (client side): `jaco add <name>` without --path/--git and a
  version-only dependency in `jaco fetch` resolve through an index of
  `<name>.toml` entries (`repository`, optional `tag`/`branch`). The index is
  a directory or a git URL (cloned once into `deps/.index`), configured by
  `JACO_INDEX` or `[registry] index` in jaco.toml - no default until an
  official index exists, and no server is needed: a GitHub/GitLab repo of TOML
  files is the whole registry. `ProjectConfig::registry_index` is parsed by
  the same TOML subset. Tested in tests/project_test.py against a local index
  and a local git package repository.

- `__type` in the native backend: lowered when the value's kind is static
  (string, float, bool, null, array, object, class, function, and plain int),
  rejected with a clear message when the slot is dynamically typed. A new
  `Meta::dynamic` flag marks values whose static kind is not trusted - `any`
  parameters and bare generic `T` - and it is sticky through merges, so
  `__type(value)` in std.string.to_text now says exactly what it cannot do
  instead of being misreported as an "indirect call". Array elements still
  carry no element kind (the documented limitation), so an `any[]` element is
  assumed int.

- Dynamic values in the native backend: a value that flows through `any` is
  a tagged box - a heap pair [tag, payload], with 0 for null. The tag names
  the kind; object tags are 100 + class id (every instance stores its runtime
  class id in a hidden slot after its fields, so inherited overrides dispatch
  right) and a bound method is 10000 + proto index. Arguments to `any`
  parameters and `any...` packs are boxed at the call site with their static
  kind; `__type`, method lookup (`value.to_string`), calling the result and
  `(string)value` dispatch on the tag at run time. `any` returns are boxed at
  `Return`, printing a box dispatches to text, and arithmetic on a box reads
  its integer payload. An `any[]` is only trusted for the variadic pack
  (`<any>` marker); other arrays passed to `any[]` are a documented limit.
  Formatted text is heap-allocated (a stack buffer would dangle once the
  callee returned - that was a real bug found by the Vec3 example).
- Executable builds are native again (user decision): when the LLVM backend
  rejects a program, `jaco build`/`jaco run -o` now reports the backend's
  error and fails, instead of writing a VM-embedded exe. This reverses the
  earlier "builds never fail" decision - the native backend is expected to
  cover the language, and a silent VM fallback hid the gaps. The embed writer
  stays available internally for anyone who wants it on purpose, and old
  embedded exes still run.

- Project output layout: `jaco build` writes objects to `<output>/obj` and
  executables to `<output>/dist` (so a default manifest gives
  build/obj/Name.o and build/dist/Name.exe); `--run` prints neither path,
  only the program's own output. Single-file mode keeps `-o` exactly as
  given, and its default object goes to build/obj.
- Packaging only runs for an LLVM-enabled build: dist/ is what users put on
  PATH, and rebuilding a -Dllvm=disabled tree used to overwrite it with a
  compiler that has no native backend (reported by the user). The no-LLVM
  build still runs the VM and its tests, it just never touches dist/.

- Manifest layout and targets: `[package]` now takes `bin_output`,
  `obj_output`, `bc_output` and `targets = ["llvm", "bytecode"]` - every
  listed backend is built (objects in obj_output, executables in
  bin_output, bytecode in bc_output). `--no_llvm` / `--no_bytecode` skip one
  (`--no-llvm` / `--no-bytecode` are accepted too), `--backend` builds only
  that one, and `--run` runs the native executable when one was built, the
  VM otherwise. The older `output` and `target` keys still work: their
  defaults place artifacts in `<output>/obj` and `<output>/dist` and build
  the single `target`. `jaco init` writes the new layout with `source/`
  (instead of `src/`) and names the package after the directory.

- Build system depth (one batch): incremental builds (a fingerprint of the
  manifest plus every .ja under the source directories; `--force` rebuilds),
  `[hooks]` pre_build/post_build shell commands (skipped when up to date),
  `[profiles.<name>]` overrides (`--release` / `--profile`, currently
  optimization, targets and the three output directories),
  `[workspace] members` (each member is built from its own directory),
  `jaco test` (every *.ja under test_dir passes when it exits 0),
  `jaco install` (copies the executable to install_dir, default
  ~/.jaco/bin) and `jaco.lock` (fetch pins the resolved revisions and
  re-checks them out). `jaco publish` is done against the configured index
  (GitHub-style, no server: it writes `<name>.toml` with the repository and
  commits a git checkout; pushing needs the user's credentials), so the
  registry upload endpoint is only needed for a real hosted registry.
  Command-line defines (`-Dname[=value]`, in the rebuild fingerprint) are in
  too. Still open from the build wishlist: a build script with real logic.

- Stdlib classes are snake_case now (user decision), matching the
  functions around them: map, set, vector, optional, pair, result, queue,
  stack, random and json's parser. The raylib bindings keep the C names
  (Vector2, Color, ...) because they mirror the library headers.
- `let`/`var` declarations: the initializer is compiled before the new name
  enters scope, so `queue q = queue()` calls the class constructor instead
  of the half-declared local (which used to shadow it and give null). This is
  what makes the snake_case names usable as both type and constructor.
- Zed extension fix: the grammar was pinned to an old commit whose compiled
  parser lacked the `volatile` token the highlights query references, so Zed
  refused to load the language ("Invalid node type volatile" in its log).
  The rev now points at the current commit and the stale grammar cache
  (editor/zed-jaco/grammars) was cleared so Zed recompiles it.

- Zed extension, deeper cause: tree-sitter compiles `src/parser.c`, and the
  checked-in parser was generated from an older grammar.js - so `volatile`
  (an unused `extras` entry) and let/var/new/sizeof were never lexed as
  tokens while the highlights query referenced them. The parser is
  regenerated with `npx tree-sitter-cli generate` (and the highlights query
  only lists tokens the grammar actually produces; validated against
  parser.c). The stale jaco.wasm caches were removed so Zed recompiles.

- Function types: `fn(i64, f64) -> bool` is a type now (TypeRef with
  parameters and a result). It is accepted anywhere a type is, printed back
  verbatim by to_string, and a call through a value of that type checks the
  argument count at compile time ("'fn(any) -> any' expects 1 argument(s),
  got 2"). The VM stays dynamic underneath - the type is enforced only where
  the callee's static type is known (a parameter or local) - and the native
  backend treats it as an integer slot like `any`. Tests:
  tests/cases/function_type.ja, tests/errors/function_type_arity.ja.

- `skiparg` is `default` now (user decision): the argument marker that keeps a
  parameter's default value in the middle of a call is spelled `default`,
  matching the `default` keyword it shares a token with (so it is highlighted
  by the same rule). The tree-sitter grammar rule is `default_arg`, the marker
  global is `default`, and the parser needed a declared self-conflict for
  `case_clause` because `default` can now start a statement inside a switch.
- Function values as arguments in the native backend: a function passed to a
  `fn(...)` parameter is boxed with a tag naming its proto and a pointer to a
  generated thunk with one uniform signature (i64 x 8, i64 argc) -> i64. The
  call site loads the thunk and calls it, so no per-function branches are
  generated (an earlier arity-filtered candidate list pulled the whole std
  library into compilation). The thunk forwards to the real function with its
  own signature; variadic functions and methods are not thunked yet.
- Not implemented, recorded: reference types (`i64&`) and pointer
  dereference/address-of do not exist in Jaco, and copy/move semantics are
  the VM's shared_ptr model (objects share, scalars copy) rather than
  C/C++'s. Making them exactly C++ is a language redesign (Value would need
  lvalue references, explicit copy/move, and the VM and native backend would
  both grow addressable slots); it is tracked here for a future session.
- Parse errors report line and column now (--> file:line:column), the caret sits on the exact token, and --json includes column when known: tokens carry a column from the lexer. Compiler errors still only have a line (AST nodes store no column), so their caret keeps the quoted-name heuristic.
- Closures in the native backend: every function that creates a closure keeps its locals in a heap block `[parent][slots...]` (frames are never freed - the documented no-GC subset), and a proto reached through `OpCode::Closure` from another function takes the captured frame as a hidden parameter after `argc`. `GetLocal`/`SetLocal` with a depth walk the parent chain with null checks (a missing frame reads as null, like the VM). A function value is a box whose tag is `10000 + proto` and whose payload is a record `[thunk, frame]`; the uniform thunk signature is now `(i64 x 8, i64 argc, i64 frame)`, so plain function references pass frame 0 and closures pass their frame. The call result takes the callee's declared shape when the closure proto is known statically (a `Meta::closure_proto` travels with the value through slots); otherwise it stays integer-shaped as before. `merge_meta` keeps a slot boxed across null/box and box/box merges (the proto is dropped when it disagrees) so `any f = null; f = lambda...` and reassignment between closures still call. Known limits, rejected or documented: a closure created at module scope (the entry frame is not a runtime frame), closures stored in arrays (element shapes are lost), variadic closures and methods as values, and return shapes through a call whose closure proto is unknown. Corpus: `closures.ja` plus `closure_depth/capture/this/param/recursive/default/reassign.ja`.
- References and pointers: `ValueKind::Reference` holds `{shared_ptr<Frame>, slot}` (the frame stays alive through the reference), `GetRef`/`LoadRef`/`StoreRef` are the three opcodes, and `TypeRef::is_reference` marks `T&`. A `T&` parameter or local auto-loads on reads and auto-stores on writes (plain assignment, compound assignment and `++`/`--`); passing to another `T&` reuses the reference, and `&x` on a reference gives the same reference back. Reference arguments must be lvalues (`x` or `*p`). `&x` only works on locals (parameters and captured variables included) - a global or field is a compile error - and reference return types are rejected. The native backend lowers `GetRef` to the slot address (a GEP for captured frames), `LoadRef`/`StoreRef` to a null-checked load/store, and carries the pointee's shape in `Meta` so a `string&` still prints as a string. Because the grammar ignores newlines, a line starting with `*` or `&` after an expression continues it (like `-`); use `;` or parentheses. A `fn(...)`-typed parameter carries its reference-ness into calls (so `fn(i64&) -> i64 op` passes `op(orig)` the reference), and passing a reference-taking function where a value-taking one is expected is a compile error instead of a VM/native divergence. Tests: `pointers`/`references` golden cases, `pointers`/`references` differential cases, `address_of_global` and `reference_needs_lvalue` error cases.
- Heap registry thread-safety (the first slice of concurrency): every access to the process-wide registries and root providers takes one mutex (heap_mutex() in Gc.cpp), so several VMs (one per thread) can allocate, register roots and collect without corrupting the registry. It does not make heap objects thread-safe - two threads touching the same object is still a data race - which is why the stop-the-world scheme and the thread primitives are the next slice.
- Recoverable errors are Result-only (user-facing decision, documented in LANGUAGE.md): there are no exceptions and error(...) aborts uncatchably; a fallible function returns 
esult<T> (value or message) or optional<T> and the caller decides.
- Library projects (user request): [package] kind is exe (default), static or shared. A library has no program entry (main is not required); every top-level function whose name is a plain identifier gets a C-ABI wrapper with the same symbol name (no argc parameter, C types: iN/uN integers, bool as a byte, f64/f32, string/char as char*, pointers and T& references as pointers), and the internal fn_N functions are given internal linkage so an app object and a static library object cannot collide on their per-compilation names. dll_main, if defined, is called from a generated constructor when the library loads (a DLL attach or a .so/.dylib constructor), so it works on every platform. Artifacts: static is Name.lib on Windows and libName.a elsewhere; shared is Name.dll plus Name.lib (import library) on Windows, libName.so on Linux and libName.dylib on macOS, built with clang -shared and PIC. A dependency with a library manifest is built first (a recursion guard protects against cycles and repeats) and its import/static library is added to the program's link line while its shared library is copied next to the executable (Linux also gets -Wl,-rpath,''). Extern library path resolution now requires a regular file, so a same-named directory is never mistaken for a library. Covered by tests/library_test.py (shared and static, exports, dll_main, DLL copy, unsupported export type) which project_test.py runs; note that a .ja project with a library dependency keeps its sources on the import path, so a program can still import declarations.
- Windows library entry (user request): a Windows shared library must define dll_main, and the backend generates a real BOOL DllMain(HINSTANCE, DWORD, LPVOID) that forwards (hinstance, reason, reserved) to it by parameter position (the declared count sets argc, extra values are zero), returning TRUE. On every other platform (and for static libraries) the load-time constructor calls it once with reason 1. std/windows.ja starts our own windows.h: core typedefs (HANDLE, HINSTANCE, HMODULE, HWND, LPVOID, LPARAM, LRESULT, DWORD, BOOL, UINT, WPARAM, LPCSTR), the DLL reason constants (DLL_PROCESS_ATTACH...), and kernel32 externs (GetCurrentProcessId, GetModuleHandleA, GetTickCount64, Sleep) plus user32 GetSystemMetrics behind #ifdef JACO_OS_WINDOWS with using "user32.lib" - kernel32 links through the toolchain defaults, user32 needs its import library named and the linker finds it in the SDK while the VM loads the DLL through the FFI.
- Packaged platform libraries (user request): 	ools/package.py writes dist/bin/<platform>/ (win, linux or darwin) with dlls/ (shared libraries from std bindings, e.g. raylib.dll, libraylib.so) and libs/ (import/static libraries, e.g. raylibdll.lib, libraylib.a). The compiler searches those directories when it resolves extern libraries (NativeOptions::library_directories), so a program built from an installed dist finds the shipped import libraries and copies the matching DLL next to its executable. libffi stays next to jaco.exe because its import table needs it at startup.
- Packaged libraries, extended (user request): the platform directory is darwin (not macos) and every platform's directory is written by one package (std libraries are sorted by extension: .dll/.lib to win, .so to linux, .dylib to darwin, .a to linux and darwin), while the compiler only searches the host platform's directories. On Windows the packaging also copies every import library from the installed Windows SDK (um\x64, ~104 MB of .lib) into bin/win/dlls/libs - unchanged files are skipped so packaging stays incremental - so any rom "user32" resolves; without an SDK it warns by doing nothing. jaco init --shared (or --dll) and --static write a library project: the kind in the manifest and a starter source with an exported function and a dll_main.
- Explicit library exports (user request): export fn name(...) marks a function as part of a library's C API - only exported protos get a wrapper now (previously every plain top-level function did). The flag travels in the bytecode (FunctionProto::is_exported, format version 6). A method, a variadic function or an unsupported parameter type is still skipped or rejected. jaco init --shared/--static writes the annotation in its starter source.
- The Windows DLL entry now only forwards process-level events (DLL_PROCESS_ATTACH / DLL_PROCESS_DETACH) to dll_main; thread attach/detach are dropped because calling into arbitrary code for every thread under the loader lock is the risky part.
- std/windows.ja gained MessageBoxA (user32) with MB_OK / MB_ICONINFORMATION for interactive testing.
- Windows modules (user request, in progress): std/windows.ja is the core types and constants, and the API is split by DLL like windows.h is by header - std/windows/kernel32.ja, user32.ja, shell32.ja, with std/windows/mod.ja importing everything. Ported so far is the commonly used subset (process/thread ids, files, module loading, handles, windows and message boxes, shell execute); tlhelp32 and psapi need fixed-size char arrays in structs (PROCESSENTRY32's szExeFile[260]) which the FFI does not model yet - expand them with the raylib translator approach or add array fields to ExternType before porting those headers. Every module is compiled by the windows_modules golden case, and kernel32/user32 calls were verified on both backends.
- Windows modules, fuller kernel32/user32: kernel32 now covers process/thread ids and handles, exit codes, thread creation, wait objects, mutexes/events/semaphores, console handles, file open/read/write/seek/delete/copy/move/directory operations, pipes, heap and virtual memory, the environment and command line, plus the matching constants (FILE_*, MEM_*, WAIT_*, PROCESS_*, ...). user32 adds foreground/desktop windows, ShowWindow, window text and MessageBeep (the console functions moved to kernel32 where they live). Verified on both backends (process/thread ids, command line, VirtualAlloc/VirtualFree, mutex, tick count). A string-returning C function should be declared string, not the raw LPCSTR typedef, or .Length differs between the VM (an int pointer) and the native backend.
- Windows modules, full port: std/windows.ja now holds the shared Win32 types (DWORD/UINT are u32, WPARAM is u64 - it was i32, which made MSG four bytes short), the shared structs (POINT, RECT, FILETIME, SYSTEMTIME, GUID, SECURITY_ATTRIBUTES), the buffer helpers (alloc/free/zero/peek_*/poke_*/wide) and every constant several modules need (so nothing is defined twice). Per-DLL modules: kernel32, user32, gdi32, advapi32, shell32, comctl32, comdlg32, ole32, oleaut32, ws2_32, winmm, shlwapi, version, psapi, dwmapi, uxtheme, wininet; mod.ja imports all of them. Every struct layout was checked against the C sizeof/offsetof (a C probe) - e.g. MSG 48, WNDCLASSEXA 80, PAINTSTRUCT 72, STARTUPINFOA 104, WIN32_FIND_DATAA 320, OPENFILENAMEA 152 - and each is accompanied by a _SIZE constant because Jaco has no sizeof. WIN32_FIND_DATAA (inline char arrays) is a raw buffer with offset constants and find_data_* helpers. GetUserNameA moved from kernel32 to advapi32 (where it lives). tests/cases/windows_api.ja verifies a hidden window created from a predefined class with a PostMessage/PeekMessage round trip (MSG fields read back), a memory-DC DIB filled and read back pixel-exactly, and lstrlenA with a string, an address and null.
- FFI char* arguments (found while porting the Windows modules): the VM converted every String-kind argument with to_string, so an integer passed to a char* parameter became its decimal text ("12345"), null became the literal string "null", and a Jaco string was the only usable value. write_extern_value now mirrors C and the native backend: a String passes its text, an integer passes as a raw address, null passes as nullptr. This is what lets a char* parameter be both an input string and an output buffer. i8*/LPVOID parameters still take addresses only (passing a string there would let the callee write past the string's length). Also recorded: &local cannot be passed to an extern pointer parameter - the VM has Reference values, not C addresses, so the callee receives null (the native backend would pass a real address; the Windows bindings avoid it with allocated buffers). Pinned by tests/cases/windows_api.ja (lstrlenA with a string, an address and null).
- Format specifiers (user request): std::string::format_array now parses the text between braces instead of matching the literal "{}": an optional ':' then '#' (0x/0X/0o/0b prefix), '0' (zero padding), a width and one of x X b o d. {08x}, {:#010x}, {b} and {d} all work, {} is unchanged, and anything that is not a valid spec ({name}, { } or text with no value left) stays literal so existing templates keep their text. Negative integers format as their 64-bit two's complement pattern (masked to 64 bits), matching C's %llx - a handle is what is being printed, not a 128-bit number. std::string also gained to_hex/to_bin/to_oct for plain conversion. tests/cases/format_specifiers.ja pins every form (including (u64)-1 and a non-spec brace) and std::io::printf inherits it since io delegates to string::format_array.
- Format specs, backend portability: the first implementation used __byte_at and unsigned division, which the LLVM backend rejects (an indirect call to a native primitive) or miscomputes (64-bit signed division of a masked u64). Digit extraction is now shift-and-mask based - the same 64-bit pattern on the 128-bit VM and the 64-bit native backend - and width digits come from find_char; base 10 formats through the value's own text. Verified with the packaged LLVM build: tests/proj/lib builds (the reported failure), and tests/differential.py passes 71/71.
- Console output from a DLL (user request): a shared library loaded into a process that has no console loses printf/io.printf output, because the CRT caches its std handles at startup. The recipe is AttachConsole(ATTACH_PARENT_PROCESS) (or AllocConsole when there is no parent console) and then reconnecting the streams: std/windows/crt.ja binds the UCRT stream functions (__acrt_iob_func, freopen, _fileno, _dup2, _open_osfhandle, _get_osfhandle, _close) and offers connect_console_streams(), which freopens CONOUT$/CONIN$ over the std streams. Verified on both backends that __acrt_iob_func(1)/(2) are the stdout/stderr FILEs (_fileno 1 and 2) and that io.printf follows a freopen; the built DLL imports the UCRT (api-ms-win-crt-*), not msvcrt, which is why the ucrtbase symbols are the right ones. Doing this in DllMain is against the loader-lock guidance - prefer the first exported call or a worker thread.
- References, generalized: a ReferenceObject now names one of four targets - a frame slot (the old case), a global by name, an object field (container value + name) or an array element (container value + index) - and LoadRef/StoreRef dispatch on it. The new opcodes are GetGlobalRef, GetFieldRef and GetIndexRef (additive, so the bytecode format version stays 6). The container value is held by the reference, so the object/array stays alive; in the native backend a reference is still an i64 address (global slot address, field GEP, bounds-checked element GEP). Reference equality stays frame+slot for the old case and identity for the generalized ones (they have no stable address).
- References, type encoding: `T&[]` (an array whose elements are references) is `is_reference` on an array type; a reference *to* an array is not supported, and the parser now accepts `&` and `[]` in any order so a printed type parses back. `auto` strips a reference from its deduced type, like C++. A `T&` field cannot be rebound by assignment (assigning stores through it, C++-like); a reference must be bound when it is created, and a `T*` is the right tool for a rebindable field. Reference returns are supported: the call is an lvalue (assignable, bindable to `T&`, passable to a `T&` parameter) and a read of it loads the referent - `compile_reference` suppresses that load for the call it compiles.
- Threading model: `__thread_spawn(fn, args...)` starts a `std::thread` that constructs its own `Vm` and invokes the function with the extra arguments; the worker gets a *snapshot* of the spawner's globals (functions and classes are shared values, later writes stay in the worker), because without it a worker cannot even call the standard library, and sharing the live map would be a data race. `__thread_join(handle)` waits and returns the worker's return value (written to a shared cell, read after join). Handles are ids in a process-wide registry that is intentionally leaked (threads may outlive static destruction); the registry lock is released before joining so a finishing worker can never deadlock. `__mutex_*` and `__cond_*` wrap `std::mutex` / `std::condition_variable` behind ids; `__cond_wait` adopts the already-locked mutex like `pthread_cond_wait`. std/thread.ja builds `thread`, `mutex` and `channel<T>` on top. Known limits, documented: captured locals are shared by reference (use a factory function or a channel), heap objects are only safe to share through a channel/mutex, and the cycle collector is still single-threaded - automatic collection is skipped while more than one VM is alive, and a stop-the-world scheme is the next slice.
- Interfaces/traits: `interface Name { fn m() -> T; }` (the keyword alias `trait` parses the same) is a field-less class at runtime; a class implements it by naming it as its parent (`class Circle : Shape`), reusing the existing inheritance slot, so no new runtime concept was needed: `dynamic_cast<Shape>` works through the parent chain and method calls dispatch on the real object. The compiler enforces that every declared method is provided by the class or a non-interface ancestor (an interface's own declaration never counts), rejects constructing an interface, and checks a known class value stored into an interface-typed destination. Interface methods are skipped when emitting `Method` instructions (there is no body), which is why the native backend rejects calls through an interface type - a static type has no single implementation there; the differential case pins that rejection. Interfaces cannot be generic or extend another interface yet.
- LSP references and rename: `textDocument/references` and
  `textDocument/rename` share one matcher - resolve the word under the cursor to
  its declaration, then keep every whole-word occurrence in the document that
  resolves to the same declaration when its own line is the cursor (a copy of
  the index with only `cursor_line` changed). The light index is per document,
  so the answer is same-file; a dynamically typed receiver or two same-named
  methods in different classes (the index keys a method declaration by name)
  can make it miss or over-match. An invalid new name is a JSON-RPC error
  instead of an edit. `tests/lsp_test.py` covers local and function references,
  a rename, and the invalid-name error.
- Windows modules, encoding/sync/process batch: kernel32 gained `MultiByteToWideChar`/`WideCharToMultiByte`/`GetACP`/`GetOEMCP`/`GetCPInfo`, `FormatMessageA` and the `lstr*` text helpers, critical sections (`InitializeCriticalSection` -> `DeleteCriticalSection`), `GetFileSizeEx`/`SetFilePointerEx`/`GetFileType`, environment-block and startup-info access, process/system times, `QueryFullProcessImageNameA`, `IsWow64Process`, `GetModuleHandleExA`, `SetErrorMode`, `VirtualQuery` and toolhelp process snapshots (`CreateToolhelp32Snapshot`, `Process32First/Next`) with `PROCESSENTRY32` as a raw buffer (304 bytes; offsets and `process_entry_*` helpers, since the struct has an inline char array); user32 gained `GetClassNameA`, `MapVirtualKeyA`, `GetKeyNameTextA`, accelerator loading/translation, monitor queries (`MonitorFromWindow`/`MonitorFromPoint`/`GetMonitorInfoA`), scrollbar info, the missing menu helpers, `SendMessageTimeoutA`, `PostThreadMessageA`, `GetMessagePos`, `DrawTextExA` and class-long access; gdi32 gained `SetTextAlign`, `GetTextMetricsA`, `CreatePatternBrush`, `Arc`, `Chord`, `FloodFill` and region clipping. `Interlocked*` is deliberately not bound: on x64 it is a compiler intrinsic, not a kernel32 export (`llvm-readobj --coff-exports` confirms).
- The native backend now lowers `__peek_*`/`__poke_*` (a GEP load/store with the same float bit-cast representation as the rest of the backend), so the `std/windows` buffer helpers (`zero`, `peek_*`, `poke_*`) work in native programs too - before this any helper-based struct out-parameter was an indirect call. `tests/cases/windows_api_extra.ja` runs identically on the VM and natively (encoding round trip, `FormatMessageA`, critical section, registry write/read/delete, monitor info, environment block, toolhelp snapshot containing the current process, `VirtualQuery` state and `MapVirtualKeyA`).
- comctl32 control helpers: the C headers express `ListView_InsertColumn`, `TreeView_InsertItem`, `TabCtrl_InsertItem`, `StatusBar_SetText` and friends as macros over `SendMessageA`, so they are Jaco functions now (`list_view_*`, `tree_view_*`, `tab_ctrl_*`, `status_bar_*`, `progress_bar_*`) plus the missing `TCITEMA`/`TVINSERTSTRUCTA` layouts and `TCM_*` constants. A struct field needs a real C address, so text arguments are copied into a temporary buffer with `poke_string` (a Jaco string is not an address - poking `__cstr(text)` stored 0). `TVI_ROOT`/`TVI_FIRST`/`TVI_LAST`/`TVI_SORT` were wrong (`0x10000`-style u32 values); they are sign-extended handles (`-65536`, ...), verified with a C probe. The native backend also lowers `__byte_at` (a bounds-checked byte load), so the helpers run in native programs too; `tests/cases/windows_controls.ja` exercises a list view (columns, items, text round trip), tree view, tab control, status bar and progress bar on both backends.
- `jaco publish` targets the configured index instead of a registry server: it writes `<name>.toml` (`name`, `description`, `repository` from `[package]` or `--git`, optional `tag`, `version`) and, when the index is a git checkout, commits it (pushing is the user's call, since that needs credentials). A name must be a plain identifier so the entry can never escape the index directory, an existing entry needs `--force`, and `--dry-run` prints the entry without writing. `[package]` gained `repository`, `description` and `license` fields. Tested in tests/project_test.py (write, commit, refuse-overwrite, missing repository, and the entry resolving through `jaco add`).
- Command-line defines: `-Dname[=value]` before a `--` is stripped like `--json` and registered with the preprocessor (a process-wide list that every `preprocess` call seeds into its macro map; a bare name is 1). They are part of the build fingerprint, so changing a define rebuilds. Tested in tests/project_test.py (`#ifdef`, the fallback branch and a value expansion).
- `windows::zero` wrote 4-byte words while the index was below the byte count, so a non-multiple-of-4 count wrote up to 3 bytes past the allocation - a real heap overflow that release builds hid. The Debug CRT heap in the CMake build caught it ("HEAP CORRUPTION DETECTED") while the list-view helper hung on a dialog; `zero` now writes full words only and clears the last 1-3 bytes with a masked read-modify-write. This is why ctest (a Debug build) is a gate, not just the release Meson tests.
- Windows modules, disk/file/window information batch: kernel32 gained `GetDiskFreeSpaceExA`, `GetDriveTypeA`, `GetLogicalDrives`, `GetVolumeInformationA`, `GetFinalPathNameByHandleA` and `GetFileInformationByHandle` (with `BY_HANDLE_FILE_INFORMATION` as a 52-byte buffer, offsets and `file_info_*` helpers) plus the `DRIVE_*` and `VOLUME_NAME_*` constants; user32 gained `GetWindowInfo` (60-byte `WINDOWINFO`, offsets and size), `GetAncestor`, `GetTopWindow`, `GetWindow`, `SetWindowRgn`, `FlashWindowEx` (32-byte buffer), `GetUpdateRect`, `ValidateRect`, the scrollbar functions and their constants. Every layout came from a C probe (`sizeof`/`offsetof`). `tests/cases/windows_system.ja` checks the system drive (fixed, free <= total, NTFS name), file identity and final path of README.md, window info, the ancestor chain and scrollbar/region calls, on both backends.
- Full tlhelp32: kernel32 now has `Thread32First/Next`, `Module32First/Next`, `Heap32ListFirst/Next`, `Heap32First/Next`, `Toolhelp32ReadProcessMemory` and `ReadProcessMemory`/`WriteProcessMemory`, with every entry struct as a raw buffer (offsets probed from C: THREADENTRY32 28, MODULEENTRY32 568, HEAPLIST32 32, HEAPENTRY32 56) and `*_entry_new`/field helpers, matching the C++ `dwSize`-first pattern. `tests/cases/windows_toolhelp.ja` walks all four snapshots and does a memory round trip by handle and by pid, on both backends.
- `get_pid(string program_name) -> DWORD` is a kernel32 helper: it walks a process snapshot and returns the first process whose exe name matches case-insensitively (`lstrcmpiA`, like the file system), or 0. It is a moment-in-time answer (the process can exit right after), so callers that need the process should OpenProcess from the pid immediately. Demonstrated by starting a uniquely named copy of PING.EXE, comparing the pid from PROCESS_INFORMATION with the one found by name, and deleting the copy after join; the golden case also looks up its own exe name and an absent one.
- `std/regex.ja` is the regex engine as a standard library module: `pattern` (compile once: `matches`, `find`, `find_span`, `text`) plus `regex::matches`, `find`, `replace` and `split`. Names follow the stdlib convention (`node`, `parser`, `pattern`, an internal `node_kind` enum), escapes gained the common classes (`\d`, `\w`, `\s` and their negations), and `\s` made the documented `split("a, b,c", ",\\s*")` example true. Matching is backtracking (documented: a pathological pattern can be slow). `tests/cases/std_regex.ja` pins 42 checks, the README table and an example (run by docs_test) document it, and `tests/proj/regex/grep.ja` is a grep tool built on it.
- Float arguments to generic parameters are rejected by the native backend (reported from a collision demo where boxes fell through the floor natively but not on the VM): a bare `T` has no static type, so the argument was truncated to an integer and `min<T>`/`max<T>` compared the wrong bits and returned a float-shaped garbage value. Rejection (in the direct-call path and in `marshal_args`) is the honest subset answer until generics are specialized; `std::math` gained explicitly typed `fmin`/`fmax` and `clamp` no longer calls the generic helpers, so float code has a working spelling on both backends. The same probe found that the native `__writeln`/`__write` printed every argument while the VM prints only the first - the native lowering now matches the VM (std.io.print/println still join all arguments). `tests/diff/collision.ja` pins the collision math (rect/circle hits, a box falling onto the floor) on both backends.

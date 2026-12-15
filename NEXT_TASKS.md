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
| `src/Lexer.cpp` | preprocessor (`#define`, `#ifdef`, OS macros), tokens, `f` float suffix |
| `src/Parser.cpp` | lenient C-like grammar -> AST, declarations, classes, match/switch, casts, `using namespace` |
| `src/Compiler.cpp` | name resolution, scopes, slots, bytecode emission, classes/enums/closures |
| `src/Vm.cpp` | stack VM, frames, calls, objects/classes, casts, arithmetic |
| `src/Value.cpp` | tagged `Value`, conversion, printing, equality |
| `src/Ffi.cpp` | `extern "C" from ...` library loading and call marshalling |
| `src/LlvmBackend.cpp` | native backend (LLVM IR -> object file), the only native backend |
| `src/Builtins.cpp` | native core primitives (`__write`, `__os`, `__pow`, ...) |
| `src/Project.cpp` | `Project.japroj`, import loader, module search |
| `src/Main.cpp` | CLI (`run`, `compile`, `build`, `init`, `tokens`, `ast`, ...) |
| `std/` | standard library written in Jaco (`namespace std`) |
| `tests/cases/` | golden tests (`.ja` + `.expected`), runner `tests/run_tests.py` |
| `test_ports/` | raylib bindings and binaries (`raylib.dll`, `raylib.lib`, `raylibdll.lib`) |

## Architecture in one minute

```
source .ja -> preprocess -> lex -> parse -> AST
AST -> Compiler -> Chunk (functions of stack instructions, constants, locals)
Chunk -> Vm::run          (reference backend)
Chunk -> LlvmBackend      (only native backend; optional at build time)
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
```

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

# Phase 1 - Strict bit sizes

**Problem:** annotations are required and type names validated, but widths are
only applied at some sites. `i8 x = 300` currently stores 300 unless the source
writes `(i8)300`.

**Design:**
- Track `TypeRef` per local slot (`FunctionState::slot_types`), per global
  (`Compiler::global_types`) and per class field.
- Insert `OpCode::Cast` (mode 0) after the value is produced, before it is
  stored or returned, for: initialization, `=`, compound assignment, `++`/`--`,
  parameter binding, `return`, field writes, `SetIndex` when the container type
  is known (`T[]` / `Vector<T>.set`).
- VM `cast_value` already masks with `mask_integer` and sets `int_bits` /
  `int_signed`; do not duplicate the masking in the compiler, emit the cast.
- `bool` is the boolean type (distinct `ValueKind::Bool`). `i1`/`u1` are 1-bit
  integers: `i1` sign-extends (1 -> -1), `u1` is 0/1. Do not conflate them.
- Apply the *declared* type of the destination, not the source expression type.

**Tests (`tests/cases/widths.ja`):** `i8 127 + 1 -> -128`, `u8 255 + 1 -> 0`,
`i16`, `u32`, `i64`, `i128` exactness, `u128` printing, field write wrapping,
parameter wrapping, return wrapping, `Vector<i8>`-style element writes if
feasible.

**Acceptance:** all of the above pass, golden suite unchanged otherwise.

# Phase 2 - Runtime errors and stack traces

**Problem:** `Instruction::line` is always 1 (`Compiler::emit`), there is no
stack trace, and most runtime problems silently return `null`.

**Design:**
- Give `Compiler` a `current_line` updated by `compile_statement` and
  `compile_expression`; `emit()` stores it in `Instruction::line`.
- Track call frames with `FunctionProto::name`; on a `RuntimeError` build a
  trace of `name (file:line)` entries, innermost first, plus the VM stack depth.
- Print using the existing clang-style renderer in `src/Diagnostics.cpp`:
  `error: message`, `--> file:line`, the source line, caret, then the trace.
- Keep the documented lenient semantics (`null` for missing fields/indexes,
  division by zero) unless the user says otherwise, but FFI failures, invalid
  native pointers, and explicit VM errors must be clean errors with traces.
- Add an intrinsic `error(message)` that throws a Jaco runtime error.

**Acceptance:** `tests/errors/` negative tests comparing stderr, e.g. calling a
missing DLL symbol, `error("boom")`, deep call chain showing every frame.

# Phase 3 - Garbage collection

**Problem:** `std::shared_ptr` frees acyclic data but leaks cycles
(object <-> closure <-> frame), and frames of finished calls can be kept alive.

**Design options:**
- Preferred: VM-owned heap arena of `GcObject`s + mark-sweep. Roots: value
  stack, all live frames and their slots (frames themselves are GC objects),
  globals, class/method tables, host handles from the C API. Collect at
  allocation thresholds.
- Alternative: keep `shared_ptr` but use `weak_ptr` for back-edges where the
  cycle is known (closures -> captured frame is the main one). Fragile.
- Keep the embedding API valid across collections: `JacoVmHandle` owns a VM and
  every Value it returns must be rooted (handle table or GC-visible root list).

**Acceptance:** stress test creating cyclic closures/objects in a loop stays at
flat memory; all golden tests pass; the embed test passes; a long-running VM
session does not grow without bound.

# Phase 4 - Full FFI (libffi) and raylib headers

**Current state:** `extern "C" from "lib" using "import.lib" { ... }` works on
the VM for scalar int/pointer/string signatures, and natively for the same with
the linker. `vendor/libffi` is vendored but not built.

**libffi integration:**
1. Build libffi (MSYS2 autotools or its MSVC build) and link it in Meson/CMake.
2. In `src/Ffi.cpp`, replace the fixed `call_int`/`call_void` switch with
   `ffi_prep_cif` + `ffi_call`, building `ffi_type` descriptors from `TypeRef`:
   integers -> `ffi_type_[u]int8/16/32/64`, floats -> `ffi_type_float/double`,
   pointers/strings -> `ffi_type_pointer`, structs -> `ffi_type_struct` from the
   class field layout, `void` -> `ffi_type_void`.
3. Marshal `Value`s into a byte buffer per `ffi_type` and copy results back.
   Support varargs for `printf`-style externs if cheap; otherwise reject with a
   clear error.

**Raylib header translation (big task):**
- Fetch from https://github.com/raysan5/raylib/tree/master/src: `raylib.h`,
  `raymath.h`, `rlgl.h`, `rcamera.h`, `rgestures.h`, `reasings.h`,
  `raudio.h`, plus `config.h` where needed.
- Create `std/raylib/raylib.ja`, `raymath.ja`, `rlgl.ja`, `rcamera.ja`,
  `rgestures.ja`, `reasings.ja`, `raudio.ja` and a `std/raylib/mod.ja` that
  imports them all.
- Order inside each file: `#define` constants, enums (exact numeric values),
  data-only structs with **exact field order and types** (remember structs have
  no methods), then `extern "C" from RAYLIB_LIBRARY using ...` declarations.
- Colors: `Color { u8 r, g, b, a; }` is 4 bytes; many functions take it by value -
  libffi handles it if the struct layout is right. `Vector2 { f32 x, y; }` is 8
  bytes. `Camera2D` is 24 bytes.
- Pointers (`LoadTexture` returns `Texture2D` by value, `GetMousePosition`
  returns `Vector2`) need struct returns, which libffi supports.
- Keep the existing integer-friendly `test_ports/raylib.ja` working meanwhile.
- Acceptance: a demo using `Vector2`, `Color`, `Rectangle`, `LoadTexture` and
  input runs on the VM and as a native exe.

# Phase 5 - asm backend must match the VM subset exactly

**Known bug:** `tests/proj/input_proba.ja` prints `0` and exits on the VM, but
the native exe hangs. Reproduce:

```powershell
jaco tests\proj\input_probe.ja                 # vm: prints 0, exits
jaco tests\proj\input_probe.ja -o probe.exe    # native
.\probe.exe                                   # hangs
```

**Method:**
1. Bisect: remove the `__writeln(IsKeyPressed(32))` from the loop; replace the
   `while (!WindowShouldClose() && frames < 60)` with `while (frames < 60)`;
   inspect emitted jumps in `probe.asm` (`jaco asm ... -o probe.asm`).
2. Suspects: extern bool returns, `&&` lowering, `%r10` argc slot clobbering,
   eval-depth bookkeeping in the print special case.
3. Build a differential harness `tests/differential.py`: run a list of
   programs on the VM and natively, compare stdout and exit code.
4. Cover every supported opcode: ints, floats, comparisons, casts, arrays
   (`MakeArray`/`GetIndex`/`SetIndex`/`__new_array`), extern calls, defaults,
   switch/match, loops, nested calls, recursion.
5. Fuzz small generated programs once the harness is stable.
6. ABI checklist: Windows x64 register order, 32-byte shadow space, 5th+
   arguments on the stack, 16-byte stack alignment before `call`, float args
   in xmm0-3, float returns in xmm0, bool returns normalized with `movzbq`.

**Rule:** the native backend may support a subset, but for every opcode it
supports it must behave exactly like the VM. Unsupported opcodes must fail
loudly at compile time - never miscompile silently.

# Phase 6 - Toward "perfect"

- Full static type checker: inference, generics, field/method existence,
  return checks, const-correctness for `const` methods and `mutable` fields,
  visibility enforcement (`private`/`public`).
- `constexpr` with real compile-time evaluation, `volatile` (meaningful in the
  native backend), `static` fields/methods semantics.
- `match` as an expression and enum-variant patterns; exhaustive checks.
- Error codes, multi-error reporting, warnings (unused variables, shadowing,
  unreachable code), `--json` diagnostics.
- Formatter (`jaco fmt`), LSP, package manager, docs site, playground.
- Portable bytecode: explicit little-endian encoding, fixed 128-bit format.
- More stdlib: map/set, JSON, time, filesystem, testing module.
- Cross-platform native backends: x86-64 SysV (Linux/macOS), ARM64.
- Self-hosting experiments: write a non-trivial tool in Jaco (JSON parser,
  calculator, static site generator) and fix the pain points it reveals.

# Working autonomously

- Pick the first unchecked task, do it end to end, test it, update this file.
- If blocked by a missing dependency (e.g. libffi build), do the next
  independent task instead and leave a note.
- Keep a "Progress" section at the bottom: done / in progress / blocked.
- Commit after each completed phase item.

## Progress

- [x] Phase 1 - strict bit sizes (casts now applied at init, assignment,
      compound assignment, ++/--, parameter binding, returns, field writes,
      class field defaults and `T[]` element writes; `tests/cases/widths.ja`)
- [x] Phase 2 - runtime errors and stack traces
      (`Instruction::line` is populated by the compiler; runtime errors
      render clang-style with the source line and a frame trace; `error(msg)`
      intrinsic; FFI and null-pointer failures are clean errors;
      `tests/errors/` + `tests/run_error_tests.py`)
- [x] Phase 3 - garbage collection (`src/Gc.cpp`: weak heap registry +
      mark-sweep cycle collector rooted at the VM; `tests/cases/gc.ja`;
      200k stress iterations peak at ~13 MB)
- [x] Phase 4 - libffi + raylib headers
      libffi integration is done (`src/Ffi.cpp` + `src/ExternSignature.cpp`,
      enabled when libffi is found; MSYS2 libffi works on Windows). raylib.h,
      raymath.h, rlgl.h and rcamera.h are translated by
      `tools/translate_raylib.py` into `std/raylib/`; `rgestures.ja` is hand
      written for the exported subset. `reasings.h` and `raudio.h` no longer
      exist at the upstream paths, so they were not fetched.
- [x] Phase 5 - asm parity and differential tests (`tests/differential.py`,
      `tests/fuzz_diff.py`, corpus in `tests/diff/`; the `input_probe` hang and
      the `&&`/`||` depth miscompile are fixed)
- [ ] Phase 6 - polish list
      Started: `jaco lsp` (diagnostics and completion over stdio,
      `tests/lsp_test.py`), `editor/tree-sitter-jaco` and `editor/zed-jaco`
      (Zed extension with highlighting and the LSP adapter), `#elif` in the
      preprocessor. The native backend gained `std.io.println`, `.Length` and
      `**`, and a release+LTO+strip build cuts the compiler
      binary from ~2.1 MB to ~0.9 MB.
      Done since: `match` works as an expression (enum patterns included) and
      match expressions are checked for exhaustiveness
      (`tests/cases/match_expr.ja`, `tests/errors/match_not_exhaustive.ja`).
      Non-void functions are now checked for a return on every path (and
      reject a bare `return`), `tests/cases/returns.ja` plus
      `tests/errors/missing_return.ja` / `bare_return.ja`. The native `main`
      wrapper supports `envp` as a third parameter (`tests/diff/main_envp.ja`).
      The native backend is now LLVM only: `AsmBackend` is deleted, LLVM is
      the default for `-o`, and all 37 differential programs pass on it
      (`python tests/differential.py`).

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
  differ); array elements and parameters carry no static kind, so printing a
  non-integer value read from an array or a float / string parameter is
  assumed integer; division by zero and out-of-range indexes produce `0`
  natively where the VM produces `null`; shift counts >= 64 wrap at 64 bits.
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

# The Jaco Language

Jaco is a C-like language with Rust-flavoured conveniences. It is statically
shaped (every declaration is annotated) and runs on a bytecode VM.

## Program structure

A program is one or more `.ja` files. The entry point is a global function
named `main`:

```ja
fn main() -> i32 { return 0 }
fn main(i32 argc, i8** argv) -> i32 { return 0 }
fn main(i32 argc, i8** argv, i8** envp) -> i32 { return 0 }
```

`main` may take zero, one, two or three parameters: the argument count, the
argument vector as an array of strings (index 0 is the program path) and the
environment vector as an array of `NAME=value` strings. Its return value
becomes the process exit code.

Imports merge another file into the program:

```ja fragment
import std/io
import lib/util
from std import { io, string, math }
import std/*
```

`from path import { a, b }` loads `path/a.ja` and `path/b.ja`;
`import path/*` loads every `.ja` file in that directory. Imported names are
still accessed through their namespace (`std::io::println`). The standard
library is also found without its `std` prefix - after `import std/io`,
`io::println` works - but `std` is searched last, so a local, class member,
`using` directive or same-named namespace always wins. A using directive
drops the prefix for a whole file:

```ja
import std/io
using namespace std;

io::println("hi")      // same as std::io::println
```

## External libraries (FFI)

```ja
extern "C" from "mylib.dll" {
    i32 add(i32 a, i32 b);
    string version();
}
```

The declaration becomes a real function backed by the shared library. The VM
loads it at runtime (`LoadLibrary` on Windows, `dlopen` elsewhere) and resolves
each symbol lazily on the first call, so a single declaration works with
`mylib.dll`, `mylib.so` or `mylib.dylib` - the platform extension is selected
automatically. When libffi is available (`-Dffi=enabled` with Meson or an
installed libffi) arguments and returns support integers of every width,
floats, pointers, strings, structs passed by value, and variadic calls
(`printf`-style); without it only 64-bit integers and pointers are supported.
`std/raylib/` contains bindings generated from the raylib headers by
`tools/translate_raylib.py`.

A `char*` parameter takes a Jaco string (its text is passed), an integer (a raw
address, such as an output buffer from `__alloc`) or `null` (a null pointer);
`i8*` and the other pointer types take an address only. A struct parameter is
passed field by field in declaration order, so its layout must match the C
struct. Structs that Windows fills through a pointer cannot be Jaco locals (a
local has no C address), so the `std/windows/` bindings pass an allocated
buffer and read the fields back with `windows::peek_*`:

```ja
import std/windows
using namespace std::windows;

i64 buffer = alloc(8);
poke_i32(buffer, 0, 7);
__writeln(peek_i32(buffer, 0));
free(buffer);
```

`GetSystemInfo(buffer)` with a `SYSTEM_INFO_SIZE` buffer is the same pattern
with a real API.

`std/windows/` binds the Win32 API: the shared types, constants and buffer
helpers are in `std/windows/core.ja`, and each DLL has its own module under
`std/windows/` (`kernel32`, `user32`, `gdi32`, `advapi32`, `ntdll`,
`shell32`, `comctl32`, `comdlg32`, `ole32`, `oleaut32`, `ws2_32`, `winmm`,
`shlwapi`, `version`, `psapi`, `dwmapi`, `uxtheme`, `wininet`, plus `pe` for
PE image headers). `std/windows.ja` globs the whole directory
(`import std/windows/*`), so `import std/windows` pulls in all of them.


## Comments

```ja
// line comment
/* block comment */
```

`#define` is handled by the preprocessor, not as a comment.

## Literals

```ja
42
0xFF
1.5
1.5f
"text"
true
false
null
```

Integers are decimal or `0x` hexadecimal. A floating literal ending in `f` is
rounded to `f32`, otherwise it is `f64`. Strings support the escapes
`\n \t \r \0 \\ \" \'` and `\xNN` (two hex digits); an unknown escape keeps the
escaped character. `null`, `nullptr` and `nullref` are the same null value,
and any of them also works as a type name (`nullptr p = nullptr`).

## Variables and types

Declarations are C-style:

```ja
i32 counter = 0
const i32 limit = 10
auto inferred = 5
f32 ratio = 1.5f
f64 precise = 1.5
string name = "jaco"
i64[] values = [1, 2, 3]
```

`auto` infers from the initializer when its type is known - literals, casts,
object literals, constructor calls and calls to functions with a declared
return type - and otherwise stays dynamically typed. `const` marks a value
constant by convention. The older `let name: Type = value` form is still
accepted for compatibility, but the C-style form is the language's style.

Primitive types:

- integers: `i1 i2 i4 i8 i16 i32 i64 i128`, unsigned `u1 u2 u4 u8 u16 u32 u64 u128`
- `bool` is the boolean type; `i1` / `u1` are 1-bit integers
- floats: `f16 f32 f64` (a floating literal ending in `f` is rounded to `f32`)
- `char`, `string`, `void`, `any`, `auto`
- user types (structs, classes, enums, typedefs) and generic parameters
- pointer and array shapes: `i8*`, `i8**`, `string[]`, `Box<i32>`, and the
  reference parameter form `i64&`

The VM stores integers in a 128-bit cell. `(u32)-1` is `4294967295` and
`(i128)1 << 100` is exact; a cast sets the value's width and signedness.
Declarations also enforce their annotated width: initializers, assignments,
compound assignments, `++`/`--`, parameter binding, returns, field writes and
element writes of a known `T[]` wrap to the destination type, so
`i8 small = 127 + 1` is `-128` and `u8 tiny = 255 + 1` is `0`.

Booleans are a distinct VM value kind (`ValueKind::Bool`, a one-byte
flag), not an integer used for truthiness.

## Casts

Four forms:

```ja
class Dog { }
class Cat { }
Dog device = Dog()
i32 a = (i32)64                 // C-style
i32 b = static_cast<i32>(64)
Dog d = dynamic_cast<Dog>(device)  // checks the runtime class chain
i64 bits = bit_cast<i64>(1.5)
f64 f = bit_cast<f64>(bits)        // reinterprets the raw bits
u8 e = 300 as u8                 // `as` behaves like a C-style cast
```

Numeric casts truncate and wrap to the target width and sign. Casting to
`string` produces the value's text; casting to `char` produces a
one-character string. `sizeof(Type)` is a constant expression giving the
type's size in bytes.

## Operators

From highest to lowest precedence:

```
postfix  () [] . -> :: ++ --
unary    ! - + ~ & * ++ -- ** (right)
cast     as  static_cast<>()  dynamic_cast<>()  bit_cast<>()  (Type)
binary   * / %
         + -
         << >>
         ..
         < > <= >=
         == !=
         &
         ^
         |
         &&
         ||
ternary  ? :
assign   = += -= *= /= %= &= |= ^= <<= >>=
```

Integers use integer semantics; mixing in a float promotes to float. Integer
division truncates. Division by zero yields `null` (lenient). Strings
concatenate with `+`, arrays concatenate with `+`. `a..b` builds a range
value, used by `for` loops and `match` patterns.

`? :` is the ternary conditional: only the chosen arm is evaluated, and it
associates to the right (`a ? b : c ? d : e` is `a ? b : (c ? d : e)`).

```ja
i64 left = 3
i64 right = 7
i64 bigger = left > right ? left : right      // 7
string label = left == 1 ? "one" : "many"     // "many"
```

## Control flow

Parentheses around conditions are optional.

```ja
i64 x = 3
i64[] items = [1, 2, 3]
if x > 0 { x = 1 } else if x == 0 { x = 2 } else { x = 3 }
while (x < 10) { x++ }
do { x-- } while (x > 0)
for (i64 i = 0; i < 10; i++) { x = x + i }
for i in 0..10 { x = x + i }
foreach (item in items) { x = x + item }
foreach (index, item in items) { x = x + index + item }
switch (x) { case 1: x = 1 break; default: x = 2 }
match (x) { 1..5 => x = 1, 6 => x = 2, _ => x = 3 }
```

- `switch` is C-style with fallthrough; `break` exits.
- `match` has no fallthrough; arms accept literals, ranges, enum members and `_`.
- `break` / `continue` work in loops; `continue` in a `switch` targets the
  enclosing loop.

## Functions

```ja
fn add(i64 a, i64 b) -> i64 { return a + b }
fn identity<T>(T value) -> T { return value }
fn defaults(i64 a, i64 b = 10) -> i64 { return a + b }
fn variadic(any... values) -> any { return values.Length }
any square = lambda (i64 x) -> i64 => x * x
any block = fn (i64 x) -> i64 => { return x + 1 }
```

Parameters and return types are mandatory (constructors have no return type).
Default parameter expressions may reference earlier parameters. A variadic
parameter (`Type... name`) receives the remaining arguments as an array.

A parameter that takes a function is declared with a function type - the
signature it must have - and calling it through that name checks the argument
count:

```ja
fn apply(fn(i64) -> i64 operation, i64 value) -> i64 { return operation(value) }
fn double(i64 x) -> i64 { return x * 2 }
// apply(double, 21) is 42; apply(double, 1, 2) is a compile error
```

The C-style form is also accepted: the return type may lead
(`i32 add(i32 a, i32 b) { ... }`), and a trailing `-> Type` wins when both are
written (`string greet(string name) -> string`).

A non-void function must return a value on every path: reaching the end of a
function with a non-void return type, or a bare `return` inside one, is a
compile error. The check understands `if`/`else`, block fallthrough, `switch`
clauses (with fallthrough and a `default`) and `match` arms (with `_`); loops
are never assumed to terminate.

Missing arguments are `null` unless a default exists. Use `default` to use the
default for one position in the middle of a call:

```ja
fn combine(i32 a = 1, i32 b = 2, i32 c = 3) -> i32 { return a * 100 + b * 10 + c }
combine(7, default, 9)   // 729
```

## Pointers and references

`&x` is the address of a local variable and `*p` reads or writes the slot it
points at. A pointer is an ordinary value, so it can be stored in a `T*`
variable or passed to a function:

```ja
fn swap(i64* left, i64* right) -> void {
    i64 saved = *left;
    *left = *right;
    *right = saved;
}

fn main() -> i32 {
    i64 a = 1;
    i64 b = 2;
    swap(&a, &b)      // a is 2, b is 1
    i64* p = &a;
    *p = 10           // same as a = 10
    __writeln(*p)     // 10
    return 0
}
```

A parameter declared `T&` is a reference: it aliases the caller's variable, so
assignments inside the function change it, and no `&` or `*` is written at the
call site or in the body:

```ja
fn bump(i64& value) -> void { value = value + 1 }

fn main() -> i32 {
    i64 n = 1;
    bump(n)           // n is 2
    i64& alias = n;   // a reference local
    alias = 5;        // n is 5
    __writeln(n)      // 5
    return 0
}
```

A reference argument must be an lvalue: a variable, `*p`, a field, an array
element or a global. `&` on a reference gives the same reference back.
References that point at something other than a plain local slot (a global, an
object field, an array element) keep the target alive for as long as the
reference exists. A `T&[]` is an array whose elements are references: reading
`refs[i]` loads the referent and assigning to it stores through the reference.
A function may return a reference (`fn pick(i64[] items, i64 index) -> i64&`),
and its call is then an lvalue: it can be read, assigned to, passed to a `T&`
parameter or bound to a `T&` local. Because the grammar ignores newlines, a
statement that starts with `*` or `&` after a line ending in an expression
needs a `;` (or parentheses) - the same rule that already applies to lines
starting with `-` or `+`.

## Member access and `this`

Both `.` and `->` access members. Inside a method, fields must be accessed
through `this->`:

```ja
class Counter {
    i64 count;

    fn bump() -> i64 {
        this->count = this->count + 1
        return this->count
    }
}
```

A bare field name (`count = 4`) is a compile error. Use `this->count`.

Namespaces use `::`:

```ja
import std/io

namespace Geometry {
    namespace Detail {
        fn double(i64 x) -> i64 { return x * 2 }
    }
}

enum Color { Red }

fn main() -> i32 {
    std::io::println("hi")
    Geometry::Detail::double(4)
    Color::Red
    return 0
}
```

## Arrays and objects

```ja
i64[] items = [1, 2, 3]
items[0] = 10
i64 last = items[-1]
i64 count = items.Length

struct Point { i64 x; i64 y; }
Point p = Point { x: 1, y: 2 }
Point q { .x = 3, .y = 4 }        // C-style designated initializer
Point r = { .y = 5 }              // unmentioned fields keep their defaults
```

Out-of-range indexing returns `null`.

## Structs and classes

```ja
struct Point {
    i64 x;
    i64 y;
}

class Animal {
    string name;
    constructor(string given) { this->name = given }
    fn speak() -> string { return "..." }
}

class Dog : Animal {
    fn speak() -> string { return this->name + " says woof" }
    fn parent() -> string { return super->speak() }
}

fn main() -> i32 {
    Point point = Point { x: 1, y: 2 }
    Dog dog = Dog("Rex")
    __writeln(point.x)
    __writeln(dog.speak())
    __writeln(dog.parent())
    return 0
}
```

- Fields are inherited; methods are looked up through the class chain.
- `this` is the receiver; `super->method(...)` calls a parent method.
- Constructors are called with `ClassName(args)`; `new Point(1, 2)` also works.
- Without a constructor, positional arguments fill fields in declaration order.
- `static` fields and methods belong to the class:
  `static i32 created = 0;` with `Counter::created` and `static fn total() -> i32`.
- A method declared `fn get() const -> i32` is a const method: it cannot
  modify fields unless they are marked `mutable i32 reads;`, and it cannot
  call a non-const method on `this` or `super` (calling one on another
  instance is fine).

Visibility and constructor macros:

```ja
class Player {
private:
    string name;
    i128 health;

public:
    constructor(string, i128) set_all {}

    private fn clamp() -> void {
        if (this->health < 0) { this->health = 0 }
    }
}
```

- `private:` / `public:` set the visibility of everything that follows.
- `private fn clamp() ...` and `public i32 score;` apply visibility to a single declaration.
- A private field or method can only be used inside its own class: reading, writing,
  `Class::member` and `super->member` from anywhere else (including a subclass) is
  a compile error. The check needs a known static type, so an untyped receiver is
  not checked. Constructors are not checked yet.
- `constructor(T1, T2) set_all {}` assigns the parameters to the class fields in declaration order. Parameters may be written as types only (`string, i128`).
- `constructor(...) zero_all {}` sets every field to `null`.
- Structs are data-only: methods, constructors and inheritance are rejected. Use a class for behavior.
- A method named `to_string` returning a string is used when a value is printed through `std::io` (`print`, `println`, `printf`) or formatted with `std::string::format`; the raw `__writeln` primitive does not consult it.
- `std::string::format` (and `std::io`'s print helpers) fill `{}` placeholders in order. An optional printf-like spec chooses the output: `{:x}` or `{x}` hex, `{X}` upper hex, `{b}` binary, `{o}` octal, `{d}` decimal, with `#` for a prefix and a width (`{08x}` zero-pads, `{8d}` space-pads, `{:#010x}` is `0x000000ff`). Negative integers format as their 64-bit pattern like C's `%llx`. Braces that are not a placeholder (`{name}`, `{ }`) stay literal text, and `string::to_hex`, `to_bin` and `to_oct` convert a number without a template.

### Operator overloading

A class can define methods named `operator+`, `operator-`, `operator*`,
`operator/`, `operator%`, `operator==`, `operator!=`, `operator<`,
`operator<=`, `operator>` or `operator>=`. When the left operand's type is
known at compile time and declares that operator, `a + b` compiles to
`a.operator+(b)` - a normal method call, so it inherits visibility and
constness rules. Without a matching operator the built-in numeric, string
and array behavior stays as before.

```ja
class Vec3 {
    i64 x;
    i64 y;
    i64 z;
    constructor(i64 a, i64 b, i64 c) { this->x = a; this->y = b; this->z = c }
    fn operator+(Vec3 other) -> Vec3 {
        return Vec3(this->x + other.x, this->y + other.y, this->z + other.z)
    }
}

Vec3 sum = Vec3(0, 0, 0) + Vec3(10, 5, 1)
__writeln(sum.x)
```

## Interfaces

An `interface` (alias `trait`) declares methods that a class must provide. A
class implements it by naming it as its parent:

```ja
interface Shape {
    fn area() -> i64;
    fn describe() -> string;
}

class Circle : Shape {
    i64 radius;

    Circle(i64 radius) { this->radius = radius }

    fn area() -> i64 { return 3 * this->radius * this->radius }
    fn describe() -> string { return "circle" }
}

fn twice(Shape shape) -> i64 { return shape.area() + shape.area() }

Shape shape = Circle(2);
__writeln(twice(shape))   // 24
__writeln(shape.describe())
```

- Every method the interface declares must exist on the class (its own or
  inherited from a class ancestor); the error names the missing ones.
- An interface is a real class at runtime with no fields, so it works as a
  type annotation, as a parameter type, and with `dynamic_cast<Shape>(value)`
  (the implementing class inherits from it). It cannot be constructed.
- A method call through an interface-typed value dispatches on the actual
  object, so each implementation runs.
- Interfaces cannot be generic or extend another interface, and the native
  backend rejects calls through an interface (a static type has no single
  implementation there).
- Storing a known class value into an interface-typed destination checks that
  the class implements it; dynamically typed values stay lenient.

## Enums, typedefs, namespaces

```ja
enum Color { Red, Green = 5, Blue }        // Blue == 6
typedef i64 Count;

namespace Geometry {
    fn area(i64 w, i64 h) -> i64 { return w * h }
    namespace Detail {
        fn double(i64 x) -> i64 { return x * 2 }
    }
}
```

Namespaced declarations are referenced with `::`:
`Geometry::area(2, 3)`, `Geometry::Detail::double(4)`.

## Macros and platform selection

A small C-style preprocessor supports object-like and function-like macros,
plus platform conditionals:

```ja
#define PI 3.14159
#define SQUARE(x) ((x) * (x))

#ifdef JACO_OS_WINDOWS
    string platform = "windows"
#else
    string platform = "other"
#endif

string runtime_platform = JACO_OS   // "windows", "linux" or "macos"
```

Predefined macros: `JACO_OS` (a string literal) and exactly one of
`JACO_OS_WINDOWS`, `JACO_OS_LINUX`, `JACO_OS_MACOS` (value `1`). `#if`,
`#elif`, `#ifdef`, `#ifndef`, `#else` and `#endif` are supported. At runtime,
`std/os.ja` exposes `os::name()`, `os::is_windows()` and friends backed by the
`__os()` VM primitive.

## Generics

```ja
fn identity<T>(T value) -> T { return value }
struct Box<T> { T value; }
class Holder<T> { T content; }
```

Generics are erased in the reference VM: generic parameters are accepted as
types and documented in the signature, but no runtime specialization is
created. Explicit instantiation at call sites is not required - and not
supported: `Box<i64>(9)` parses as comparisons, so write `Box(9)` (the type
is taken from the declaration, `Box<i64> box = Box(9)`).

## `switch` and `match`

```ja
import std/io

i64 value = 2
switch (value) {
    case 1:
        std::io::println("one")
        break
    case 2:
    case 3:
        std::io::println("two or three")
        break
    default:
        std::io::println("other")
}

match (value) {
    0 => std::io::println("zero")
    1..10 => std::io::println("small")
    _ => std::io::println("other")
}
```

`match` is also an expression, so an arm can produce a value:

```ja
enum Color { Red }

fn main() -> i32 {
    i64 value = 12
    string label = match (value) {
        0 => "zero"
        1..10 => "small"
        Color::Red => "red"
        _ => {
            i64 rest = value - 10
            "other (" + (string)rest + ")"
        }
    }
    __writeln(label)
    return 0
}
```

- The value of the chosen arm is the value of the match; when no arm
  matches it is `null`.
- An arm is an expression or a block; a block arm yields its last expression
  statement, or `null` when it does not end with one.
- Enum members (`Color::Red`) work as patterns.
- A match expression must be exhaustive: it needs a `_` arm unless the
  subject is an enum and every member is covered (a compile error names the
  missing members).
- A `match` at statement position stays a statement: arm values are
  discarded (use `return match (...)` or assign it to keep the value).

## Standard library

```ja
import std/io
import std/string

std::io::println("hello", 42)
std::io::println(std::string::upper("jaco"))
```

See the module table in `README.md`. The native core (`__`-prefixed names) is
internal: console I/O, file I/O, OS detection and libm primitives. Everything
else lives in `std/` as Jaco code.

### Direct device access

`syscall(number, ...)` is a small portable system interface implemented by both
backends, with these numbers:

| number | meaning |
| --- | --- |
| 0 | `read(fd, buffer, count)` |
| 1 | `write(fd, buffer, count)` |
| 2 | `open(path, flags)` - platform flags (`open(2)` / the CRT) |
| 3 | `close(fd)` |
| 4 | `seek(fd, offset, whence)` |
| 5 | `remove(path)` |
| 6 | `exists(path)` - 0 when the path exists |
| 7 | `getcwd(buffer, size)` |
| 8 | `exit(code)` |

Buffers are strings (their characters) or integer addresses from `__alloc`.
`std/io` wraps it as `device_write`, `device_read`, `device_open`,
`device_close`, `device_seek`, `device_remove`, `device_exists` plus
`open_read`/`open_write`/`open_append`, and `std::io::input`/`std::io::read_line` are
built on top. The VM implements the numbers in C++ for the host platform; the
native backend emits real `syscall` instructions on Linux and calls the
equivalent CRT functions on Windows (which has no stable syscall ABI). The
native backend requires the syscall number to be a compile-time constant.

## Threads

`std/thread` exposes worker threads, mutexes and channels on top of the VM's
concurrency primitives:

```ja
import std/thread

fn worker(channel<i64> out, i64 value) -> fn() -> any {
    return lambda() -> any => {
        out.send(value * value)
        return value
    }
}

fn main() -> i32 {
    channel<i64> results = channel()
    thread[] workers = []
    for (i64 index = 1; index <= 3; index++) {
        workers = workers + [thread(worker(results, index))]
    }
    i64 sum = 0
    for (i64 count = 0; count < 3; count++) {
        sum = sum + results.receive()
    }
    for (i64 index = 0; index < workers.Length; index++) {
        workers[index].join()
    }
    __writeln(sum)   // 1 + 4 + 9 = 14
    return 0
}
```

A spawned function runs on its own VM: a fresh frame stack and a snapshot of
the globals, so global writes stay inside that worker. Values move between
threads through a `channel<T>` (`send` / `receive` / `try_receive` / `close`),
a `mutex` guards shared memory and an `atomic` is a shared integer whose
operations are single atomic steps. Closures capture variables by reference,
so a captured local is shared, not copied - pass per-call arguments through a
factory function (as above) or a channel instead of mutating a captured loop
variable. The native backend rejects the thread primitives, like `__time_ms`,
and the cycle collector still assumes one executing VM (automatic collection is
skipped while several are alive).

## Warnings

Warnings are non-fatal: they go to stderr and compilation continues.

```text
warning: unused variable 'x'
warning: unreachable code
warning: class 'Circle' has no member 'diameter'
warning: declaration of 'x' shadows an earlier declaration
```

- `unused variable` - a local is declared but never read (parameters and
  hidden compiler names are not reported).
- `unreachable code` - a statement follows a `return`, `break` or `continue`
  in the same block.
- `class has no member` - a read of a member the class does not declare.
  Writing creates the field at runtime, so writes are not reported, and
  `.Class` is always valid.
- `shadows` - a local declaration reuses a name that is still visible (a
  `for` initializer lives in the enclosing scope, so a second loop reusing `i`
  warns).

## Runtime errors

Some failures stop the program with an error, the source line and a trace of
the call stack instead of continuing:

```ja fragment
error("boom")      // throw a runtime error with a message
```

`error(...)`, a shared library that cannot be loaded, a missing FFI symbol,
and passing `null` where a native pointer is required (`__cstr`, `__peek_*`,
`__poke_*`) are hard errors. The CLI renders them clang-style (`error:
message`, `--> file:line`, the source line, then the frame trace). Everything
in the next section is lenient instead and keeps the program running.

Jaco has no exceptions, by design: `error(...)` aborts the program and cannot
be caught. Recoverable failures are ordinary values - `std/result`'s
`result<T>` (a value or an error message) or `std/optional`'s `optional<T>` (a
value or empty). A function that can fail returns one of those and the caller
decides what to do; `error(...)` is reserved for bugs and unrecoverable
runtime failures.

## Lenient semantics

- unknown fields / indexes / keys -> `null`
- calling a non-function -> `null`
- division or modulo by zero -> `null`
- truthiness: `null`, `false`, `0`, `0.0`, `""`, `[]` are false
- extra call arguments are ignored
- missing call arguments are `null` unless a default exists

# Getting Started with Jaco

Jaco is a small, C-like language that runs on a bytecode VM (and can compile a
numeric subset to native x86-64 assembly). Files use the `.ja` extension.

## 1. Build the compiler

From the Jaco project directory:

```powershell
meson setup build
meson compile -C build
```

or with CMake:

```powershell
cmake -S . -B build-cmake -G Ninja
cmake --build build-cmake
```

The binary is `build/jaco.exe` (Windows) or `build/jaco`. Put it on your `PATH`
if you want to run `jaco` from anywhere.

## 2. Hello, world

`hello.ja`:

```ja
import std/io

fn main() -> i32 {
    std::io::println("Hello, world!")
    return 0
}
```

```powershell
jaco hello.ja
# or
jaco run hello.ja
```

`fn main` is the entry point. Its `i32` return value is the process exit code.
`import std/io` pulls in `std/io.ja`; `::` is the namespace separator, so
`std::io::println` reaches into `namespace std { namespace io { ... } }`.
Add `using namespace std;` if you prefer the shorter `std::io::println`.

## 3. Running and compiling

```powershell
jaco hello.ja                    # run on the bytecode VM
jaco hello.ja -O3                # same, with IR constant folding
jaco hello.ja -o hello.jbc        # save bytecode
jaco runbc hello.jbc             # run saved bytecode
jaco hello.ja -o hello.exe -O2    # native exe (LLVM backend + clang)
jaco disasm hello.ja             # inspect bytecode
jaco check hello.ja              # compile only
```

The native executable path uses the LLVM backend, which now covers most of
the language (scalars, arrays, strings, control flow, externs including
struct-by-value, classes and structs with fields and methods, constructors,
inheritance, `any` values with dynamic dispatch). A program the backend
cannot compile fails with the backend's message naming the construct -
executables are always native, never a VM stub. A scalar program stays a
small native binary. Programs can also run on the VM path (`jaco hello.ja`);
hosts that want to run bytecode themselves can link the `jaco_runtime`
library (`include/jaco/Embed.hpp`). The backend rejects unsupported
constructs at compile time instead of miscompiling them.

## 4. Variables and types

```ja
i32 count = 3
i64 big = 9000000000
f32 ratio = 1.5f          // f suffix = 32-bit float
f64 precise = 1.5
string name = "Jaco"
bool ready = true
auto inferred = 42
const i32 limit = 10
i64[] numbers = [1, 2, 3]
```

Integer types: `i1 i2 i4 i8 i16 i32 i64 i128` and unsigned `u1 ... u128`.
`i1`/`u1`/`bool` are booleans. The VM stores integers in a 128-bit cell.

## 5. Expressions and casts

```ja
class Dog { }
Dog device = Dog()
i32 a = (i32)64
i32 b = static_cast<i32>(64)
f64 f = bit_cast<f64>(bit_cast<i64>(1.5))
Dog d = dynamic_cast<Dog>(device)
u8 small = 300 as u8           // 44
```

Operators follow C precedence: `* / %`, `+ -`, `<< >>`, `< > <= >=`, `== !=`,
`& ^ |`, `&& ||`, `?:`, assignment.

## 6. Control flow

```ja
i64 x = 3
i64[] items = [1, 2, 3]
if x > 0 { x = 1 } else if x == 0 { x = 2 } else { x = 3 }
while (x < 10) { x++ }
do { x-- } while (x > 0)
for (i64 i = 0; i < 10; i++) { x = x + i }
for item in items { x = x + item }
foreach (index, item in items) { x = x + index + item }
switch (x) { case 1: x = 1 break; default: x = 2 }
match (x) { 1..5 => x = 1, 6 => x = 2, _ => x = 3 }
```

Parentheses around conditions are optional; semicolons are optional.

## 7. Functions

```ja
fn add(i64 a, i64 b) -> i64 { return a + b }
fn greet(string name, string greeting = "hi") -> string { return greeting + " " + name }
fn sum(any... values) -> any { return values.Length }
fn identity<T>(T value) -> T { return value }
any square = lambda (i64 x) -> i64 => x * x
```

Parameter and return types are required. Variadic parameters collect the rest
into an array.

## 8. Structs, classes, enums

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
}

enum Color { Red, Green = 5, Blue }

Point p = Point { x: 3, y: 4 }
Dog d = Dog("Rex")
Color c = Color::Blue
```

Inside methods, fields must be accessed through `this->`. Bare field names are
compile errors.

## 9. Imports and projects

```ja fragment
import std/io
import lib/util

std::io::println(util::triple(14))
```

`import lib/util` loads `lib/util.ja` relative to your file or a source
directory. Create a project with:

```powershell
jaco init MyApp
cd MyApp
jaco build --run
```

`jaco.toml` (the manifest `jaco init` writes):

```toml
[package]
name = "HelloApp"
version = "0.1.0"
main = "src/Main.ja"
sources = ["src"]
output = "build"
target = "vm"

[dependencies]
# util = { path = "../util" }
# shapes = { git = "https://github.com/you/shapes", tag = "v1.0" }
```

`jaco fetch` downloads git dependencies into `deps/`, and `jaco add` edits
this file. `target` (or `--backend`) picks the backend: `vm` or `llvm`.

### Building a library

`kind` turns a project into a library instead of a program: `static` writes an
archive (`Name.lib` on Windows, `libName.a` elsewhere) and `shared` writes a
DLL with an import library on Windows, or a `.so` / `.dylib`:

```toml
[package]
name = "mathlib"
kind = "shared"        # exe (default), static or shared
main = "source/mathlib.ja"
sources = ["source"]
targets = ["llvm"]
```

Every top-level function becomes a C-callable export with its Jaco name, using
a C ABI (`i64`/`i32`/... integers, `bool`, `f64`/`f32`, `string` as `char*`,
`T*` and `T&` as pointers). `dll_main`, if defined, runs when the library
loads (a DLL process attach / a `.so` constructor). A program that depends on a
library project links it automatically and gets its DLL copied next to its
executable:

```toml
[dependencies]
mathlib = { path = "../mathlib" }
```

```ja fragment
extern "C" from "mathlib" {
    i64 add(i64 a, i64 b);
}

fn main() -> i32 {
    __writeln(add(2, 3))
    return 0
}
```

### Using the standard library

Functions are values, so the library's higher-order helpers take lambdas or
named functions:

```ja
import std/functional
import std/io

fn main() -> i32 {
    i64[] numbers = [1, 2, 3, 4, 5]
    any[] odds = std::functional::filter(numbers, lambda (any n) -> bool => n % 2 == 1)
    any[] doubled = std::functional::map(odds, lambda (any n) -> any => n * 2)
    std::functional::each(doubled, lambda (any n) -> void => std::io::println(n))
    return 0
}
```

JSON parses into ordinary dynamic values - `map` for objects, arrays for
arrays, plus strings, integers, floats, booleans and `null`:

```ja
import std/json
import std/map

fn main() -> i32 {
    map user = std::json::parse("{\"name\": \"jaco\", \"tags\": [\"fast\", \"small\"]}")
    __writeln(user.get("name"))
    __writeln(std::json::pretty(user))
    return 0
}
```

`README.md` lists every module and what it contains.

## 10. C / C++ to Jaco

### Hello world

```c
// C
#include <stdio.h>
int main(void) { printf("Hello\n"); return 0; }
```

```cpp
// C++
#include <iostream>
int main() { std::cout << "Hello\n"; return 0; }
```

```ja
// Jaco
import std/io

fn main() -> i32 {
    std::io::println("Hello")
    return 0
}
```

### Variables

```c
int count = 3;
const int limit = 10;
unsigned char small = 300;
```

```ja
i32 count = 3
const i32 limit = 10
u8 small = (u8)300
```

### Functions

```cpp
int add(int a, int b) { return a + b; }
template <typename T> T id(T v) { return v; }
```

```ja
fn add(i32 a, i32 b) -> i32 { return a + b }
fn id<T>(T v) -> T { return v }
```

### Loops

```c
for (int i = 0; i < 10; i++) { ... }
int n = 0;
while (n < 5) { n++; }
```

```ja
for (i32 i = 0; i < 10; i++) { __writeln(i) }
i32 n = 0
while n < 5 { n++ }
```

### Arrays

```cpp
std::vector<int> v = {1, 2, 3};
v.push_back(4);
```

```ja
i64[] v = [1, 2, 3]
v = v + [4]            // append (arrays concatenate with +)
```

### Structs and classes

```cpp
struct Point { int x, y; };
class Animal {
public:
    std::string name;
    Animal(std::string n) : name(n) {}
    virtual std::string speak() { return "..."; }
};
class Dog : public Animal {
public:
    std::string speak() override { return name + " woof"; }
};
```

```ja
struct Point { i64 x; i64 y; }

class Animal {
    string name;
    constructor(string n) { this->name = n }
    fn speak() -> string { return "..." }
}

class Dog : Animal {
    fn speak() -> string { return this->name + " woof" }
}
```

### Switch and match

```c
switch (x) { case 1: puts("one"); break; default: puts("other"); }
```

```ja
import std/io

i64 x = 1
switch (x) { case 1: std::io::println("one") break default: std::io::println("other") }
match (x) {
    1 => std::io::println("one")
    2..10 => std::io::println("some")
    _ => std::io::println("other")
}
```

### Macros and namespaces

```cpp
#define SQUARE(x) ((x) * (x))
namespace Math { int square(int x) { return x * x; } }
```

```ja
#define SQUARE(x) ((x) * (x))

namespace Math {
    fn square(i32 x) -> i32 { return x * x }
}
// use: Math::square(5)
```

### Casts

```cpp
int a = (int)3.9;
int b = static_cast<int>(3.9);
```

```ja
i32 a = (i32)3.9
i32 b = static_cast<i32>(3.9)
```

### Things C/C++ have that Jaco does not (yet)

- raw pointers and pointer arithmetic (`i8**` is accepted as a type but values
  are ordinary arrays/strings at runtime)
- headers, templates with real monomorphization, RAII, operator overloading
- a full static type checker (annotations are required and validated by name,
  but the VM is dynamically typed)
- `#include` (use `import`)

## 11. Where to go next

- Read `LANGUAGE.md` for the full reference.
- Look at `examples/` for runnable programs.
- `tests/cases/` shows the features under test.
- Build your own project with `jaco init`, then `jaco build --run`.

"""End-to-end library checks: a shared / static library project, its exported
C ABI, and a program that links it as a dependency.

    python tests/library_test.py [jaco-path]
"""
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build" / "library-test"
WINDOWS = platform.system().lower().startswith("win")
MACOS = platform.system().lower() == "darwin"


def find_jaco():
    candidates = [
        ROOT / "build-meson" / "jaco.exe",
        ROOT / "build" / "jaco.exe",
        ROOT / "build-meson" / "jaco",
        ROOT / "build" / "jaco",
    ]
    if len(sys.argv) > 1:
        candidates.insert(0, Path(sys.argv[1]))
    for candidate in candidates:
        if candidate.exists():
            return str(candidate)
    raise SystemExit("cannot find the jaco executable; build it first or pass its path")


def run(command, cwd):
    return subprocess.run(command, cwd=cwd, capture_output=True, text=True, timeout=240)


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def remove_tree(path):
    path = Path(path)
    if not path.exists():
        return
    for item in path.rglob("*"):
        try:
            os.chmod(item, 0o700)
        except OSError:
            pass
    shutil.rmtree(path, ignore_errors=True)


def shared_library_name(name):
    if WINDOWS:
        return name + ".dll"
    if MACOS:
        return "lib" + name + ".dylib"
    return "lib" + name + ".so"


def static_library_name(name):
    if WINDOWS:
        return name + ".lib"
    return "lib" + name + ".a"


def main():
    jaco = find_jaco()
    remove_tree(BUILD)
    failures = 0

    def check(condition, label, detail=""):
        nonlocal failures
        if not condition:
            print(f"FAIL {label}")
            if detail:
                print(detail)
            failures += 1

    def manifest(name, kind, main):
        return (f"[package]\nname = \"{name}\"\nkind = \"{kind}\"\n"
                f"main = \"source/{main}.ja\"\nsources = [\"source\"]\n"
                "targets = [\"llvm\"]\n")

    library = BUILD / "mathlib"
    write(library / "source" / "mathlib.ja",
          "import std/windows\n\n"
          "export fn add(i64 a, i64 b) -> i64 { return a + b }\n"
          "export fn mul(i64 a, i64 b) -> i64 { return a * b }\n"
          "export fn bump(i64& value) -> void { value = value + 1 }\n"
          "fn dll_main(HINSTANCE instance, DWORD reason, LPVOID reserved) -> void {\n"
          "    if (reason == windows::DLL_PROCESS_ATTACH) { __writeln(\"mathlib loaded\") }\n"
          "}\n")

    app = BUILD / "app"
    write(app / "source" / "main.ja",
          "extern \"C\" from \"mathlib\" {\n"
          "    i64 add(i64 a, i64 b);\n"
          "    i64 mul(i64 a, i64 b);\n"
          "    void bump(i64* value);\n"
          "}\n\n"
          "fn main() -> i32 {\n"
          "    __writeln(add(2, 3))\n"
          "    __writeln(mul(4, 5))\n"
          "    i64 value = 9;\n"
          "    bump(&value);\n"
          "    __writeln(value)\n"
          "    return 0\n"
          "}\n")
    write(app / "jaco.toml",
          "[package]\nname = \"app\"\nmain = \"source/main.ja\"\nsources = [\"source\"]\n"
          "targets = [\"llvm\"]\n\n[dependencies]\nmathlib = { path = \"../mathlib\" }\n")

    # a shared library: the DLL / .so plus (on Windows) its import library
    write(library / "jaco.toml", manifest("mathlib", "shared", "mathlib"))
    result = run([jaco, "build"], library)
    detail = result.stdout + result.stderr
    if "LLVM support was not compiled in" in detail:
        print("note: this build has no LLVM backend; skipping library checks")
        return 0
    check(result.returncode == 0, "a shared library builds", detail)
    shared = library / "build" / "dist" / shared_library_name("mathlib")
    check(shared.exists(), "the shared library is in dist/", detail)
    if WINDOWS:
        check((library / "build" / "dist" / "mathlib.lib").exists(),
              "the Windows import library is written", detail)

    result = run([jaco, "build", "--run"], app)
    detail = result.stdout + result.stderr
    check(result.returncode == 0 and "5" in result.stdout and "20" in result.stdout
          and "10" in result.stdout,
          "the program links and calls the shared library", detail)
    check("mathlib loaded" in result.stdout, "dll_main runs when the library loads", detail)
    check((app / "build" / "dist" / shared_library_name("mathlib")).exists(),
          "the shared library is copied next to the program", detail)

    # a static library: the archive is linked in and nothing is copied
    write(library / "jaco.toml", manifest("mathlib", "static", "mathlib"))
    result = run([jaco, "build"], library)
    detail = result.stdout + result.stderr
    check(result.returncode == 0, "a static library builds", detail)
    archive = library / "build" / "dist" / static_library_name("mathlib")
    check(archive.exists(), "the archive is in dist/", detail)
    remove_tree(app / "build")
    result = run([jaco, "build", "--run"], app)
    detail = result.stdout + result.stderr
    check(result.returncode == 0 and "5" in result.stdout and "20" in result.stdout
          and "10" in result.stdout,
          "the program links and calls the static library", detail)
    check(not (app / "build" / "dist" / shared_library_name("mathlib")).exists(),
          "no shared library is copied for a static dependency", detail)

    # an unsupported export type is a clear error, not a broken object
    broken = BUILD / "broken"
    write(broken / "source" / "broken.ja",
          "export fn take_any(any value) -> i64 { return 1 }\n")
    write(broken / "jaco.toml", manifest("broken", "shared", "broken"))
    result = run([jaco, "build"], broken)
    detail = result.stdout + result.stderr
    check(result.returncode != 0 and "cannot export 'take_any'" in detail,
          "an unsupported export type is reported", detail)

    # a Windows DLL needs its entry point
    if WINDOWS:
        noentry = BUILD / "noentry"
        write(noentry / "source" / "noentry.ja", "fn value() -> i64 { return 1 }\n")
        write(noentry / "jaco.toml", manifest("noentry", "shared", "noentry"))
        result = run([jaco, "build"], noentry)
        detail = result.stdout + result.stderr
        check(result.returncode != 0 and "dll_main" in detail,
              "a Windows DLL without dll_main is rejected", detail)

    if failures:
        print(f"{failures} failure(s)")
        return 1
    print("all library checks pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())



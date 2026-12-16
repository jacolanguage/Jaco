"""End-to-end project checks: jaco.toml parsing, path dependencies, build,
init and add.

    python tests/project_test.py [jaco-path]
"""
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build" / "project-test"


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
    return subprocess.run(command, cwd=cwd, capture_output=True, text=True, timeout=120)


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def main():
    jaco = find_jaco()
    shutil.rmtree(BUILD, ignore_errors=True)
    failures = 0

    def check(condition, label, detail=""):
        nonlocal failures
        if not condition:
            print(f"FAIL {label}")
            if detail:
                print(detail)
            failures += 1

    # a library with a manifest, used as a path dependency
    library = BUILD / "util"
    write(library / "jaco.toml",
          "[package]\nname = \"util\"\nversion = \"1.0.0\"\nmain = \"src/util.ja\"\n"
          "sources = [\"src\"]\n")
    write(library / "src" / "util.ja",
          "namespace util {\n    fn triple(i64 value) -> i64 { return value * 3 }\n}\n")

    # an application depending on it
    app = BUILD / "app"
    write(app / "jaco.toml",
          "[package]\nname = \"app\"\nversion = \"0.1.0\"\nmain = \"src/Main.ja\"\n"
          "sources = [\"src\"]\noutput = \"out\"\ntarget = \"vm\"\n\n"
          "[dependencies]\nutil = { path = \"../util\" }\n")
    write(app / "src" / "Main.ja",
          "import std/io\nimport util\n\nfn main() -> i32 {\n"
          "    std::io::println(\"triple:\", util::triple(14))\n    return 0\n}\n")
    result = run([jaco, "build", "--run"], app)
    check(result.returncode == 0 and "triple: 42" in result.stdout,
          "build with a path dependency", result.stdout + result.stderr)

    # jaco init creates a TOML manifest
    fresh = BUILD / "fresh"
    result = run([jaco, "init", "fresh"], BUILD)
    manifest = fresh / "jaco.toml"
    check(result.returncode == 0 and manifest.exists(), "init creates jaco.toml",
          result.stdout + result.stderr)

    # jaco add edits [dependencies]
    result = run([jaco, "add", "shapes", "--path", "../util"], fresh)
    text = manifest.read_text(encoding="utf-8")
    check(result.returncode == 0 and "shapes = { path = \"../util\" }" in text,
          "add writes the dependency", text)

    # a missing dependency is a clear error
    write(manifest,
          "[package]\nname = \"fresh\"\nmain = \"src/Main.ja\"\nsources = [\"src\"]\n\n"
          "[dependencies]\nmissing = { path = \"../nowhere\" }\n")
    result = run([jaco, "build"], fresh)
    check(result.returncode != 0 and "is not at" in (result.stdout + result.stderr),
          "missing dependency path is reported", result.stdout + result.stderr)

    # an llvm build always produces a runnable executable: native code when
    # the backend supports the program, an embedded VM when it does not
    result = run([jaco, "build", "--backend", "llvm"], app)
    check(result.returncode == 0, "llvm build succeeds", result.stdout + result.stderr)
    executable = app / "out" / "app.exe"
    if not executable.exists():
        executable = app / "out" / "app"
    check(executable.exists(), "llvm build produces an executable",
          result.stdout + result.stderr)
    if executable.exists():
        executed = run([str(executable)], app)
        check("triple: 42" in executed.stdout, "the executable runs",
              executed.stdout + executed.stderr)

    # malformed TOML is a clear error
    write(manifest, "[package\nname = \"broken\"\n")
    result = run([jaco, "build"], fresh)
    check(result.returncode != 0 and "invalid TOML" in (result.stdout + result.stderr),
          "invalid TOML is reported", result.stdout + result.stderr)

    if failures:
        print(f"{failures} failure(s)")
        return 1
    print("all project checks pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())

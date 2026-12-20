"""End-to-end project checks: jaco.toml parsing, path dependencies, build,
init and add.

    python tests/project_test.py [jaco-path]
"""
import os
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


def remove_tree(path):
    # git clone leaves read-only files that rmtree cannot delete on Windows
    path = Path(path)
    if not path.exists():
        return
    for item in path.rglob("*"):
        try:
            os.chmod(item, 0o700)
        except OSError:
            pass
    shutil.rmtree(path, ignore_errors=True)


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

    # a workspace root's build directories apply to every member, even when a
    # member sets its own
    workspace = BUILD / "workspace"
    write(workspace / "jaco.toml",
          "[workspace]\nmembers = [\"one\", \"two\"]\n\n[package]\n"
          "name = \"ws\"\nversion = \"0.1.0\"\n"
          "output = \"out\"\nbin_output = \"out/bin\"\nobj_output = \"out/obj\"\n")
    write(workspace / "one" / "jaco.toml",
          "[package]\nname = \"one\"\nmain = \"source/main.ja\"\nsources = [\"source\"]\n"
          "targets = [\"llvm\"]\nbin_output = \"member-bin\"\n")
    write(workspace / "one" / "source" / "main.ja", "fn main() -> i32 { return 0 }\n")
    write(workspace / "two" / "jaco.toml",
          "[package]\nname = \"two\"\nmain = \"source/main.ja\"\nsources = [\"source\"]\n"
          "targets = [\"llvm\"]\n")
    write(workspace / "two" / "source" / "main.ja", "fn main() -> i32 { return 0 }\n")
    result = run([jaco, "build"], workspace)
    detail = result.stdout + result.stderr
    if "LLVM support was not compiled in" not in detail:
        exe_suffix = ".exe" if os.name == "nt" else ""
        check(result.returncode == 0
              and (workspace / "out" / "bin" / ("one" + exe_suffix)).exists()
              and (workspace / "out" / "bin" / ("two" + exe_suffix)).exists()
              and not (workspace / "one" / "member-bin").exists(),
              "workspace members follow the root's build directories", detail)

    # jaco init creates a TOML manifest
    fresh = BUILD / "fresh"
    result = run([jaco, "init", "fresh"], BUILD)
    manifest = fresh / "jaco.toml"
    check(result.returncode == 0 and manifest.exists(), "init creates jaco.toml",
          result.stdout + result.stderr)

    # jaco init --shared writes a library project
    result = run([jaco, "init", "shlib", "--shared"], BUILD)
    shared_manifest = BUILD / "shlib" / "jaco.toml"
    shared_source = BUILD / "shlib" / "source" / "main.ja"
    check(result.returncode == 0 and shared_manifest.exists()
          and 'kind = "shared"' in shared_manifest.read_text(encoding="utf-8")
          and "dll_main" in shared_source.read_text(encoding="utf-8"),
          "init --shared writes a library project", result.stdout + result.stderr)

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

    # an llvm build produces a native executable; a build without the LLVM
    # backend cannot produce one at all (the VM still runs programs)
    result = run([jaco, "build", "--backend", "llvm"], app)
    if "LLVM support was not compiled in" in (result.stdout + result.stderr):
        print("note: this build has no LLVM backend; skipping native executable checks")
    else:
        check(result.returncode == 0, "llvm build succeeds", result.stdout + result.stderr)
        executable = app / "out" / "dist" / "app.exe"
        if not executable.exists():
            executable = app / "out" / "dist" / "app"
        check(executable.exists(), "llvm build produces an executable",
              result.stdout + result.stderr)
        check((app / "out" / "obj" / "app.o").exists(), "the object goes to obj/",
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

    # the registry index: a directory of <name>.toml entries that jaco add
    # and a version-only dependency resolve through
    package_repo = BUILD / "shapes-repo"
    write(package_repo / "src" / "shapes.ja",
          "namespace shapes {\n    fn square(i64 value) -> i64 { return value * value }\n}\n")
    run(["git", "init"], package_repo)
    run(["git", "add", "."], package_repo)
    run(["git", "-c", "user.name=test", "-c", "user.email=test@test", "commit", "-m", "v1"],
        package_repo)
    run(["git", "tag", "v1"], package_repo)
    index = BUILD / "index"
    write(index / "shapes.toml",
          "name = \"shapes\"\ndescription = \"geometry helpers\"\n"
          f"repository = \"{package_repo.as_posix()}\"\ntag = \"v1\"\n")
    write(fresh / "jaco.toml",
          "[package]\nname = \"fresh\"\nmain = \"src/Main.ja\"\nsources = [\"src\"]\n\n"
          "[registry]\nindex = \"" + index.as_posix() + "\"\n")
    result = run([jaco, "add", "shapes"], fresh)
    text = (fresh / "jaco.toml").read_text(encoding="utf-8")
    check(result.returncode == 0 and f"git = \"{package_repo.as_posix()}\"" in text
          and "tag = \"v1\"" in text,
          "add resolves a package through the index", text + result.stderr)
    result = run([jaco, "fetch"], fresh)
    check(result.returncode == 0 and (fresh / "deps" / "shapes" / "src" / "shapes.ja").exists(),
          "fetch clones an index dependency", result.stdout + result.stderr)
    lock = fresh / "jaco.lock"
    check(lock.exists() and "shapes" in lock.read_text(encoding="utf-8"),
          "fetch writes jaco.lock", result.stdout + result.stderr)
    # a version-only dependency resolves through the same index
    write(fresh / "jaco.toml",
          "[package]\nname = \"fresh\"\nmain = \"src/Main.ja\"\nsources = [\"src\"]\n\n"
          "[registry]\nindex = \"" + index.as_posix() + "\"\n\n"
          "[dependencies]\nother = { version = \"1.0.0\" }\n")
    result = run([jaco, "fetch"], fresh)
    check(result.returncode != 0 and "not in the index" in (result.stdout + result.stderr),
          "an unknown package is reported", result.stdout + result.stderr)

    # jaco publish writes a package's index entry (and commits it in a git index)
    publish_index = BUILD / "publish-index"
    publish_index.mkdir(parents=True, exist_ok=True)
    run(["git", "init"], publish_index)
    run(["git", "config", "user.name", "test"], publish_index)
    run(["git", "config", "user.email", "test@test"], publish_index)
    package = BUILD / "publisher"
    write(package / "jaco.toml",
          "[package]\nname = \"published\"\nversion = \"2.0.0\"\nmain = \"src/main.ja\"\n"
          "sources = [\"src\"]\n"
          f"repository = \"{package_repo.as_posix()}\"\n"
          "description = \"a test package\"\n\n"
          f"[registry]\nindex = \"{publish_index.as_posix()}\"\n")
    write(package / "src" / "main.ja", "fn main() -> i32 { return 0 }\n")
    result = run([jaco, "publish", "--tag", "v1"], package)
    entry = publish_index / "published.toml"
    entry_text = entry.read_text(encoding="utf-8") if entry.exists() else ""
    check(result.returncode == 0
          and f"repository = \"{package_repo.as_posix()}\"" in entry_text
          and 'tag = "v1"' in entry_text,
          "publish writes the index entry", result.stdout + result.stderr + entry_text)
    log = run(["git", "log", "--oneline"], publish_index)
    check(log.returncode == 0 and "publish published" in log.stdout,
          "publish commits in a git index", log.stdout + log.stderr)
    result = run([jaco, "publish"], package)
    check(result.returncode != 0 and "already exists" in (result.stdout + result.stderr),
          "publish refuses to overwrite", result.stdout + result.stderr)
    write(package / "jaco.toml",
          "[package]\nname = \"published\"\nmain = \"src/main.ja\"\nsources = [\"src\"]\n\n"
          f"[registry]\nindex = \"{publish_index.as_posix()}\"\n")
    result = run([jaco, "publish"], package)
    check(result.returncode != 0 and "repository" in (result.stdout + result.stderr),
          "publish needs a repository", result.stdout + result.stderr)
    consumer = BUILD / "consumer"
    write(consumer / "jaco.toml",
          "[package]\nname = \"consumer\"\nmain = \"src/main.ja\"\nsources = [\"src\"]\n\n"
          f"[registry]\nindex = \"{publish_index.as_posix()}\"\n")
    write(consumer / "src" / "main.ja", "fn main() -> i32 { return 0 }\n")
    result = run([jaco, "add", "published"], consumer)
    text = (consumer / "jaco.toml").read_text(encoding="utf-8")
    check(result.returncode == 0 and "published = { git =" in text,
          "a published package resolves through add", text + result.stderr)

    # targets: every listed backend is built, --no_* skips one
    dual = BUILD / "dual"
    write(dual / "jaco.toml",
          "[package]\nname = \"dual\"\nmain = \"source/main.ja\"\nsources = [\"source\"]\n"
          "bin_output = \"build/dist\"\nobj_output = \"build/obj\"\nbc_output = \"build/bc\"\n"
          "targets = [\"llvm\", \"bytecode\"]\n")
    write(dual / "source" / "main.ja", "fn main() -> i32 { return 0 }\n")
    result = run([jaco, "build", "--no_llvm"], dual)
    check(result.returncode == 0 and (dual / "build" / "bc" / "dual.jbc").exists(),
          "no_llvm still builds the bytecode", result.stdout + result.stderr)
    check(not (dual / "build" / "dist").exists() or
          not any((dual / "build" / "dist").iterdir()),
          "no_llvm skips the executable", result.stdout + result.stderr)
    result = run([jaco, "build"], dual)
    if "LLVM support was not compiled in" not in (result.stdout + result.stderr):
        executable = dual / "build" / "dist" / "dual.exe"
        if not executable.exists():
            executable = dual / "build" / "dist" / "dual"
        check(result.returncode == 0 and executable.exists()
              and (dual / "build" / "obj" / "dual.o").exists(),
              "both targets build", result.stdout + result.stderr)

    # command-line defines reach the preprocessor (and a value is expanded)
    defines = BUILD / "defines"
    write(defines / "main.ja",
          "#ifdef FLAG\n"
          "fn main() -> i32 { __writeln(\"on\"); return 0 }\n"
          "#else\n"
          "fn main() -> i32 { __writeln(\"off\"); return 0 }\n"
          "#endif\n")
    result = run([jaco, "run", "main.ja", "-DFLAG"], defines)
    check(result.returncode == 0 and "on" in result.stdout,
          "a command-line define reaches the preprocessor", result.stdout + result.stderr)
    result = run([jaco, "run", "main.ja"], defines)
    check(result.returncode == 0 and "off" in result.stdout,
          "without the define the other branch is compiled", result.stdout + result.stderr)
    write(defines / "value.ja", "fn main() -> i32 {\n    __writeln(VALUE)\n    return 0\n}\n")
    result = run([jaco, "run", "value.ja", "-DVALUE=7"], defines)
    check(result.returncode == 0 and "7" in result.stdout,
          "a define value is expanded", result.stdout + result.stderr)

    # the library project checks live in their own script, sharing this jaco
    library_script = ROOT / "tests" / "library_test.py"
    result = run([sys.executable, str(library_script), str(Path(jaco).resolve())], ROOT)
    if result.stdout.strip():
        print(result.stdout.strip())
    if result.returncode != 0:
        failures += 1
        if result.stderr:
            print(result.stderr)

    if failures:
        print(f"{failures} failure(s)")
        return 1
    print("all project checks pass")
    return 0

if __name__ == "__main__":
    sys.exit(main())

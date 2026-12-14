"""Runs tests/errors/*.ja and compares stderr with the matching .expected file.

An expected file may start with a `@platform <name>` line (for example
`@platform windows`) to mark the case as platform specific; the check then only
runs on that platform.

    python tests/run_error_tests.py [jaco-path]
"""
import platform
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ERRORS = ROOT / "tests" / "errors"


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


def platform_name():
    system = platform.system().lower()
    if system.startswith("win"):
        return "windows"
    if system == "darwin":
        return "macos"
    return "linux"


def normalize(text):
    text = text.replace("\r\n", "\n").replace("\r", "\n")
    lines = [line.rstrip() for line in text.split("\n")]
    while lines and lines[-1] == "":
        lines.pop()
    return "\n".join(lines)


def main():
    jaco = find_jaco()
    failures = 0
    skipped = 0
    passed = 0
    for case in sorted(ERRORS.glob("*.ja")):
        expected_path = case.with_suffix(".expected")
        if not expected_path.exists():
            print(f"FAIL {case.name}: no .expected file")
            failures += 1
            continue
        expected = expected_path.read_text(encoding="utf-8")
        only_on = None
        if expected.startswith("@platform "):
            first, _, rest = expected.partition("\n")
            only_on = first.split(None, 1)[1].strip()
            expected = rest
        if only_on and only_on != platform_name():
            skipped += 1
            continue
        relative = case.relative_to(ROOT).as_posix()
        result = subprocess.run([jaco, "run", relative], cwd=ROOT, capture_output=True, text=True)
        actual = normalize(result.stderr)
        if actual != normalize(expected):
            print(f"FAIL {case.name}: stderr mismatch (exit {result.returncode})")
            print("  --- expected")
            for line in normalize(expected).split("\n"):
                print("  " + line)
            print("  --- actual")
            for line in actual.split("\n"):
                print("  " + line)
            failures += 1
            continue
        if result.returncode != 1:
            print(f"FAIL {case.name}: expected exit code 1, got {result.returncode}")
            failures += 1
            continue
        passed += 1
    print(f"\n{passed} passed, {failures} failed, {skipped} skipped")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

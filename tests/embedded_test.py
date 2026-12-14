"""Builds embedded-VM executables (`jaco run case.ja -o app.exe --backend vm`)
and checks they run standalone with the same output as the VM golden files.

    python tests/embedded_test.py [jaco-path]
"""
import platform
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CASES = ROOT / "tests" / "cases"
BUILD = ROOT / "build" / "embedded"
CASES_TO_EMBED = ["classes.ja", "control.ja", "ffi.ja", "gc.ja", "features.ja", "stdlib.ja"]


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
    BUILD.mkdir(parents=True, exist_ok=True)
    failures = 0
    checked = 0
    for name in CASES_TO_EMBED:
        case = CASES / name
        if not case.exists():
            continue
        expected_path = case.with_suffix(".expected")
        expected = expected_path.read_text(encoding="utf-8").strip() if expected_path.exists() else None
        if expected is not None and expected.startswith("@platform "):
            first, _, rest = expected.partition("\n")
            if first.split(None, 1)[1].strip() != platform_name():
                continue
            expected = rest.strip()
        if expected is None:
            continue
        exe = BUILD / (case.stem + ".exe")
        built = subprocess.run([jaco, "run", str(case), "-o", str(exe), "--backend", "vm"],
                               cwd=ROOT, capture_output=True, text=True)
        if built.returncode != 0:
            print(f"FAIL {name}: build failed")
            print(built.stdout + built.stderr)
            failures += 1
            continue
        result = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=120)
        if normalize(result.stdout) != expected:
            print(f"FAIL {name}: embedded executable output differs")
            print(f"  expected {expected!r}")
            print(f"  actual   {normalize(result.stdout)!r}")
            failures += 1
            continue
        checked += 1
    if failures:
        print(f"{failures} failure(s)")
        return 1
    print(f"all {checked} embedded executables match the VM output")
    return 0


if __name__ == "__main__":
    sys.exit(main())

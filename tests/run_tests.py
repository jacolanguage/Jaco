"""Jaco test runner.

Runs every tests/cases/*.ja through the bytecode VM, then compiles the same
program to a .jbc file and runs the saved bytecode, comparing both against
tests/cases/*.expected.

    python tests/run_tests.py            # run
    python tests/run_tests.py --update   # regenerate golden files
"""
import os
import platform
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CASES = ROOT / "tests" / "cases"
BUILD = ROOT / "build" / "test-bytecode"


def find_jaco():
    candidates = [
        ROOT / "build-meson" / "jaco.exe",
        ROOT / "build" / "jaco.exe",
        ROOT / "build-meson" / "jaco",
        ROOT / "build" / "jaco",
    ]
    if len(sys.argv) > 1 and sys.argv[1] not in ("--update",):
        candidates.insert(0, Path(sys.argv[1]))
    for candidate in candidates:
        if candidate.exists():
            return str(candidate)
    raise SystemExit("cannot find the jaco executable; build it first or pass its path")


def normalize(text):
    text = text.replace("\r\n", "\n").replace("\r", "\n")
    lines = [line.rstrip() for line in text.split("\n")]
    while lines and lines[-1] == "":
        lines.pop()
    return "\n".join(lines)


def run(command, cwd=ROOT):
    return subprocess.run(command, cwd=cwd, capture_output=True, text=True)


def platform_name():
    system = platform.system().lower()
    if system.startswith("win"):
        return "windows"
    if system == "darwin":
        return "macos"
    return "linux"


def main():
    update = "--update" in sys.argv
    jaco = find_jaco()
    BUILD.mkdir(parents=True, exist_ok=True)
    cases = sorted(CASES.glob("*.ja"))
    failures = 0
    skipped = 0
    for case in cases:
        expected_path = case.with_suffix(".expected")
        expected = expected_path.read_text(encoding="utf-8").strip() if expected_path.exists() else None
        only_on = None
        if expected is not None and expected.startswith("@platform "):
            first, _, rest = expected.partition("\n")
            only_on = first.split(None, 1)[1].strip()
            expected = rest.strip()
        if only_on is not None and only_on != platform_name():
            skipped += 1
            continue
        result = run([jaco, "run", str(case)])
        if result.returncode != 0:
            print(f"FAIL {case.name}: run exited {result.returncode}")
            print(result.stdout + result.stderr)
            failures += 1
            continue
        output = normalize(result.stdout)
        if update:
            expected_path.write_text(output + "\n", encoding="utf-8")
        if expected is None:
            print(f"MISSING expected file for {case.name} (use --update)")
            failures += 1
            continue
        if output != expected:
            print(f"FAIL {case.name}: output mismatch")
            import difflib
            for line in difflib.unified_diff(expected.splitlines(), output.splitlines(),
                                            fromfile="expected", tofile="actual", lineterm=""):
                print(line)
            failures += 1
            continue

        bytecode = BUILD / (case.stem + ".jbc")
        compiled = run([jaco, "compile", str(case), "-o", str(bytecode)])
        if compiled.returncode != 0:
            print(f"FAIL {case.name}: compile to bytecode failed")
            print(compiled.stdout + compiled.stderr)
            failures += 1
            continue
        rerun = run([jaco, "runbc", str(bytecode)])
        if rerun.returncode != 0 or normalize(rerun.stdout) != expected:
            print(f"FAIL {case.name}: bytecode round-trip mismatch")
            print(rerun.stdout + rerun.stderr)
            failures += 1
            continue
        print(f"ok {case.name}")

    print()
    if failures:
        print(f"{failures} failure(s)")
        return 1
    if skipped:
        print(f"all {len(cases) - skipped} cases pass (source and saved bytecode), {skipped} skipped")
        return 0
    print(f"all {len(cases)} cases pass (source and saved bytecode)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

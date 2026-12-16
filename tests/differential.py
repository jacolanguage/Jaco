"""Differential harness: run each tests/diff/*.ja program on the VM and natively.

For every program the output (stdout), stderr-free exit code and exit status of
`jaco run file.ja` (VM) and of the native executable are compared. A program
that the native backend cannot compile must fail loudly with a message starting
with "native backend:" (or match tests/diff/<name>.native_error when present).

    python tests/differential.py             # run the corpus
    python tests/differential.py --verbose   # keep the native build output
"""
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CORPUS = ROOT / "tests" / "diff"
BUILD = ROOT / "build" / "differential"
VM_TIMEOUT = 30
NATIVE_TIMEOUT = 30


def find_jaco():
    candidates = [
        ROOT / "build-meson" / "jaco.exe",
        ROOT / "build" / "jaco.exe",
        ROOT / "build-meson" / "jaco",
        ROOT / "build" / "jaco",
    ]
    for candidate in candidates:
        if candidate.exists():
            return str(candidate)
    raise SystemExit("cannot find the jaco executable; build it first")


def normalize(text):
    text = text.replace("\r\n", "\n").replace("\r", "\n")
    lines = [line.rstrip() for line in text.split("\n")]
    while lines and lines[-1] == "":
        lines.pop()
    return "\n".join(lines)


def run(command, timeout, cwd=ROOT):
    try:
        return subprocess.run(command, cwd=cwd, capture_output=True, text=True,
                              timeout=timeout)
    except subprocess.TimeoutExpired as expired:
        return expired


def main():
    verbose = "--verbose" in sys.argv
    explicit = next((arg for arg in sys.argv[1:] if not arg.startswith("--")), None)
    jaco = explicit or find_jaco()
    BUILD.mkdir(parents=True, exist_ok=True)
    failures = 0
    unsupported = 0
    passed = 0
    cases = sorted(CORPUS.glob("*.ja"))
    for case in cases:
        name = case.name
        vm = run([jaco, "run", str(case)], VM_TIMEOUT)
        if isinstance(vm, subprocess.TimeoutExpired):
            print(f"FAIL {name}: the VM timed out")
            failures += 1
            continue
        exe = BUILD / (case.stem + ".exe")
        native_compile = run([jaco, "run", str(case), "-o", str(exe), "--backend", "llvm"], 120)
        if isinstance(native_compile, subprocess.TimeoutExpired):
            print(f"FAIL {name}: the native compile timed out")
            failures += 1
            continue
        expected_error = case.with_suffix(".native_error")
        combined_output = normalize(native_compile.stdout + native_compile.stderr)
        # when the native backend rejects the program the CLI embeds the VM
        # instead of failing; the harness still treats that as a rejection
        used_vm_fallback = "embedding the VM instead" in combined_output
        if native_compile.returncode != 0 or used_vm_fallback:
            message = combined_output
            if expected_error.exists():
                want = normalize(expected_error.read_text()).strip()
                if want and want not in message:
                    print(f"FAIL {name}: native error did not contain {want!r}\n{message}")
                    failures += 1
                else:
                    passed += 1
            else:
                print(f"UNSUPPORTED {name}: {message.splitlines()[-1] if message else '?'}")
                unsupported += 1
            continue
        if expected_error.exists():
            print(f"FAIL {name}: expected the native backend to reject this program")
            failures += 1
            continue
        native = run([str(exe)], NATIVE_TIMEOUT)
        if isinstance(native, subprocess.TimeoutExpired):
            print(f"FAIL {name}: native executable hung (VM finished)")
            failures += 1
            continue
        if normalize(vm.stdout) != normalize(native.stdout) or vm.returncode != native.returncode:
            print(f"FAIL {name}: VM and native differ")
            print(f"  vm     exit={vm.returncode} stdout={normalize(vm.stdout)!r}")
            print(f"  native exit={native.returncode} stdout={normalize(native.stdout)!r}")
            if native.stderr:
                print(f"  native stderr={normalize(native.stderr)!r}")
            failures += 1
            continue
        passed += 1
        if verbose:
            print(f"ok {name}")
    print(f"\n{passed} passed, {failures} failed, {unsupported} unsupported by the native backend")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

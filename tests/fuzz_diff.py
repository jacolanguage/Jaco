"""Fuzz small generated Jaco programs against the VM and the native backend.

The generator only uses operations where the two backends must agree exactly:
64-bit-safe integer arithmetic, comparisons, casts to integer widths and
printing. It deliberately avoids division by a runtime value, shifts by a
runtime amount and 128-bit integers, which are documented native-subset
limits (division by zero yields null on the VM, and the native backend wraps
at 64 bits).

    python tests/fuzz_diff.py [iterations] [seed]
"""
import random
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build" / "fuzz"

INT_TYPES = ["i8", "u8", "i16", "u16", "i32", "u32", "i64"]
BINARY = ["+", "-", "*", "&", "|", "^", "<", ">", "<=", ">=", "==", "!="]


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


def gen_expr(rng, depth, variables):
    if depth <= 0 or rng.random() < 0.35:
        if variables and rng.random() < 0.5:
            return rng.choice(variables)
        return str(rng.randint(-1000, 1000))
    choice = rng.random()
    if choice < 0.15:
        return f"(({rng.choice(INT_TYPES)}){gen_expr(rng, depth - 1, variables)})"
    if choice < 0.25:
        return f"({gen_expr(rng, depth - 1, variables)} / {rng.randint(1, 9)})"
    if choice < 0.35:
        return f"({gen_expr(rng, depth - 1, variables)} % {rng.randint(1, 9)})"
    if choice < 0.45:
        return f"(-({gen_expr(rng, depth - 1, variables)}))"
    op = rng.choice(BINARY)
    left = gen_expr(rng, depth - 1, variables)
    right = gen_expr(rng, depth - 1, variables)
    return f"({left} {op} {right})"


def gen_program(rng):
    lines = ["fn main() -> i32 {"]
    variables = []
    for index in range(rng.randint(1, 4)):
        name = f"v{index}"
        declared = rng.choice(INT_TYPES)
        lines.append(f"    {declared} {name} = {gen_expr(rng, 1, variables)}")
        variables.append(name)
    for _ in range(rng.randint(1, 5)):
        lines.append(f"    __writeln({gen_expr(rng, 2, variables)})")
    lines.append("    return 0")
    lines.append("}")
    return "\n".join(lines) + "\n"


def normalize(text):
    text = text.replace("\r\n", "\n").replace("\r", "\n")
    lines = [line.rstrip() for line in text.split("\n")]
    while lines and lines[-1] == "":
        lines.pop()
    return "\n".join(lines)


def main():
    arguments = sys.argv[1:]
    explicit = None
    if "--jaco" in arguments:
        index = arguments.index("--jaco")
        explicit = arguments[index + 1]
        del arguments[index:index + 2]
    iterations = int(arguments[0]) if len(arguments) > 0 else 20
    seed = int(arguments[1]) if len(arguments) > 1 else 1
    rng = random.Random(seed)
    jaco = explicit or find_jaco()
    BUILD.mkdir(parents=True, exist_ok=True)
    failures = 0
    for iteration in range(iterations):
        program = gen_program(rng)
        source = BUILD / f"fuzz_{iteration}.ja"
        source.write_text(program)
        vm = subprocess.run([jaco, "run", str(source)], cwd=ROOT, capture_output=True, text=True,
                            timeout=60)
        exe = BUILD / f"fuzz_{iteration}.exe"
        native_compile = subprocess.run([jaco, "run", str(source), "-o", str(exe)], cwd=ROOT,
                                        capture_output=True, text=True, timeout=120)
        if "embedding the VM instead" in (native_compile.stdout + native_compile.stderr):
            print(f"FAIL {source.name}: the native backend fell back to the VM")
            failures += 1
            continue
        if native_compile.returncode != 0:
            print(f"FAIL {source.name}: native compile failed")
            print(program)
            print(normalize(native_compile.stdout + native_compile.stderr))
            failures += 1
            continue
        native = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=60)
        if normalize(vm.stdout) != normalize(native.stdout) or vm.returncode != native.returncode:
            print(f"FAIL {source.name}: VM and native differ")
            print(program)
            print(f"  vm     exit={vm.returncode} {normalize(vm.stdout)!r}")
            print(f"  native exit={native.returncode} {normalize(native.stdout)!r}")
            failures += 1
    print(f"\n{iterations - failures}/{iterations} fuzz programs agree (seed {seed})")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

"""Check that the examples in the documentation actually run.

Every fenced ```ja block in the checked markdown files is compiled and run
with the VM and must exit successfully. A block tagged ```ja fragment is
illustrative only (a syntax sketch, a fragment that needs context, or code
that is meant to fail) and is skipped. Every examples/*.ja program is run the
same way, except the ones that open a window.

    python tests/docs_test.py [jaco executable]
"""
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build" / "docs"
DOCUMENTS = ["LANGUAGE.md", "GETTING_STARTED.md", "README.md"]
# examples that open a window or wait for input cannot run unattended
EXAMPLE_WINDOW_IMPORTS = ("raylib",)
TIMEOUT = 30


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


def extract_blocks(text):
    """Yield (line number, info string, code) for each fenced block."""
    lines = text.splitlines()
    index = 0
    while index < len(lines):
        opener = re.match(r"^```(.*)$", lines[index])
        if not opener:
            index += 1
            continue
        info = opener.group(1).strip()
        start = index + 1
        body = []
        index += 1
        while index < len(lines) and not lines[index].startswith("```"):
            body.append(lines[index])
            index += 1
        yield start, info, "\n".join(body)
        index += 1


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
    skipped = 0
    for document in DOCUMENTS:
        path = ROOT / document
        if not path.exists():
            continue
        for number, (line, info, code) in enumerate(extract_blocks(path.read_text(encoding="utf-8"))):
            if info.split()[:1] != ["ja"]:
                continue
            if "fragment" in info.split()[1:]:
                skipped += 1
                continue
            source = BUILD / f"{path.stem}_{number}.ja"
            source.write_text(code + "\n", encoding="utf-8")
            try:
                result = subprocess.run([jaco, "run", str(source)], cwd=ROOT,
                                        capture_output=True, text=True, timeout=TIMEOUT)
            except subprocess.TimeoutExpired:
                print(f"FAIL {document}:{line}: the example timed out")
                failures += 1
                continue
            checked += 1
            if result.returncode != 0:
                print(f"FAIL {document}:{line}: exit {result.returncode}")
                print(code)
                print(normalize(result.stdout + result.stderr))
                failures += 1
    for path in sorted((ROOT / "examples").glob("*.ja")):
        example_source = path.read_text(encoding="utf-8", errors="replace")
        if any(module in example_source for module in EXAMPLE_WINDOW_IMPORTS):
            skipped += 1
            continue
        relative = path.relative_to(ROOT).as_posix()
        try:
            result = subprocess.run([jaco, "run", relative], cwd=ROOT,
                                    capture_output=True, text=True, timeout=TIMEOUT)
        except subprocess.TimeoutExpired:
            print(f"FAIL {relative}: the example timed out")
            failures += 1
            continue
        checked += 1
        if result.returncode != 0:
            print(f"FAIL {relative}: exit {result.returncode}")
            print(normalize(result.stdout + result.stderr))
            failures += 1
    print(f"\n{checked} example(s) run, {skipped} fragment(s) skipped, {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

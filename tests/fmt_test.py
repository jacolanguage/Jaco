"""Formatter checks: exact output, idempotency and `jaco fmt --check`.

    python tests/fmt_test.py [jaco-path]
"""
import difflib
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WORK = ROOT / "build" / "fmt-test"

INPUT = """namespace demo {


  class   Point{
        i64 x;
  i64 y;
    fn sum() -> i64 {
return this->x + this->y;
    }
  }

    fn main() -> i32 {
  Point p = Point {
     x: 1,
       y: 2
  };
  #define INNER 1
    string text = "brace { inside } a string"
        return p.sum()
  }
}
"""

EXPECTED = """namespace demo {

    class   Point{
        i64 x;
        i64 y;
        fn sum() -> i64 {
            return this->x + this->y;
        }
    }

    fn main() -> i32 {
        Point p = Point {
            x: 1,
            y: 2
        };
#define INNER 1
        string text = "brace { inside } a string"
        return p.sum()
    }
}
"""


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


def main():
    jaco = find_jaco()
    WORK.mkdir(parents=True, exist_ok=True)
    path = WORK / "case.ja"
    failures = 0

    path.write_text(INPUT, encoding="utf-8")
    result = subprocess.run([jaco, "fmt", str(path)], capture_output=True, text=True)
    actual = path.read_text(encoding="utf-8").replace("\r\n", "\n")
    if result.returncode != 0:
        print(f"FAIL fmt exited {result.returncode}: {result.stdout}{result.stderr}")
        failures += 1
    elif actual != EXPECTED:
        print("FAIL fmt output differs")
        for line in difflib.unified_diff(EXPECTED.splitlines(), actual.splitlines(),
                                        fromfile="expected", tofile="actual", lineterm=""):
            print(line)
        failures += 1

    result = subprocess.run([jaco, "fmt", "--check", str(path)], capture_output=True, text=True)
    if result.returncode != 0:
        print("FAIL a formatted file should pass --check")
        failures += 1

    path.write_text(INPUT, encoding="utf-8")
    result = subprocess.run([jaco, "fmt", "--check", str(path)], capture_output=True, text=True)
    if result.returncode != 1:
        print("FAIL an unformatted file should fail --check")
        failures += 1

    # the nearest .jaformat wins over the repository one
    config = WORK / ".jaformat"
    config.write_text("indent_width = 2\nmax_blank_lines = 0\nuse_tabs = true\n",
                      encoding="utf-8")
    path.write_text(INPUT, encoding="utf-8")
    subprocess.run([jaco, "fmt", str(path)], capture_output=True, text=True)
    actual = path.read_text(encoding="utf-8").replace("\r\n", "\n")
    config.unlink()
    if "\n\tclass   Point{" not in actual or "\n\n" in actual:
        print("FAIL .jaformat options were not applied")
        print(actual)
        failures += 1

    if failures:
        print(f"{failures} failure(s)")
        return 1
    print("all formatter checks pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())

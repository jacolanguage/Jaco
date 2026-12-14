"""Exercises `jaco lsp` over stdio: initialize, diagnostics on open/change,
clean diagnostics for a valid document, and shutdown/exit.

    python tests/lsp_test.py [jaco-path]
"""
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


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


class Client:
    def __init__(self, jaco):
        self.process = subprocess.Popen([jaco, "lsp"], cwd=ROOT,
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE)

    def send(self, message):
        body = json.dumps(message).encode()
        self.process.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.process.stdin.flush()

    def receive(self):
        headers = {}
        while True:
            line = self.process.stdout.readline().decode().strip()
            if not line:
                break
            key, _, value = line.partition(":")
            headers[key.strip().lower()] = value.strip()
        length = int(headers["content-length"])
        return json.loads(self.process.stdout.read(length))

    def diagnostics(self, uri, text, version):
        self.send({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
            "textDocument": {"uri": uri, "version": version},
            "contentChanges": [{"text": text}],
        }})
        message = self.receive()
        assert message["method"] == "textDocument/publishDiagnostics", message
        return message["params"]["diagnostics"]

    def shutdown(self):
        self.send({"jsonrpc": "2.0", "id": 99, "method": "shutdown"})
        self.receive()
        self.send({"jsonrpc": "2.0", "method": "exit"})
        return self.process.wait(timeout=10)


def main():
    jaco = find_jaco()
    client = Client(jaco)
    failures = 0

    client.send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
    response = client.receive()
    if response.get("result", {}).get("capabilities", {}).get("textDocumentSync") != 1:
        print("FAIL initialize capabilities", response)
        failures += 1
    client.send({"jsonrpc": "2.0", "method": "initialized", "params": {}})

    uri = (ROOT / "tests" / "lsp_fixture.ja").as_uri()
    good = "fn main() -> i32 {\n    return 0\n}\n"
    client.send({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
        "textDocument": {"uri": uri, "languageId": "jaco", "version": 1, "text": good}}})
    diagnostics = client.receive()["params"]["diagnostics"]
    if diagnostics:
        print("FAIL valid document produced diagnostics", diagnostics)
        failures += 1

    syntax_error = "fn main() -> i32 {\n    i64 x = )\n    return 0\n}\n"
    diagnostics = client.diagnostics(uri, syntax_error, 2)
    if len(diagnostics) != 1 or diagnostics[0]["range"]["start"]["line"] != 1:
        print("FAIL syntax error diagnostics", diagnostics)
        failures += 1

    undefined_name = "fn main() -> i32 {\n    missing_name()\n    return 0\n}\n"
    diagnostics = client.diagnostics(uri, undefined_name, 3)
    if len(diagnostics) != 1 or diagnostics[0]["range"]["start"]["line"] != 1 or \
            "missing_name" not in diagnostics[0]["message"]:
        print("FAIL compile error diagnostics", diagnostics)
        failures += 1

    with_import = "import std/io\n\nfn main() -> i32 {\n    std::io::println(\"ok\")\n    return 0\n}\n"
    diagnostics = client.diagnostics(uri, with_import, 4)
    if diagnostics:
        print("FAIL imported names produced diagnostics", diagnostics)
        failures += 1

    if client.shutdown() != 0:
        print("FAIL the language server did not exit cleanly")
        failures += 1

    if failures:
        print(f"{failures} failure(s)")
        return 1
    print("all language server checks pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())

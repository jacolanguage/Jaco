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

    def request(self, request_id, method, params):
        self.send({"jsonrpc": "2.0", "id": request_id, "method": method, "params": params})
        while True:
            message = self.receive()
            if message.get("id") == request_id:
                return message

    def definition(self, uri, line, character):
        response = self.request(300 + line, "textDocument/definition", {
            "textDocument": {"uri": uri},
            "position": {"line": line, "character": character},
        })
        return response["result"]

    def hover(self, uri, line, character):
        response = self.request(500 + line, "textDocument/hover", {
            "textDocument": {"uri": uri},
            "position": {"line": line, "character": character},
        })
        return response["result"]

    def references(self, uri, line, character):
        response = self.request(600 + line, "textDocument/references", {
            "textDocument": {"uri": uri},
            "position": {"line": line, "character": character},
            "context": {"includeDeclaration": True},
        })
        return response["result"]

    def rename(self, uri, line, character, new_name):
        return self.request(700 + line, "textDocument/rename", {
            "textDocument": {"uri": uri},
            "position": {"line": line, "character": character},
            "newName": new_name,
        })

    def items(self, uri, line, character):
        response = self.request(100 + line, "textDocument/completion", {
            "textDocument": {"uri": uri},
            "position": {"line": line, "character": character},
        })
        return response["result"]

    def complete(self, uri, line, character):
        return [item["label"] for item in self.items(uri, line, character)]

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
            diagnostics[0]["range"]["start"]["character"] != 4 or \
            diagnostics[0]["range"]["end"]["character"] != 16 or \
            "missing_name" not in diagnostics[0]["message"]:
        print("FAIL compile error diagnostics", diagnostics)
        failures += 1

    operator_document = (
        "class Vec3 {\n"
        "    i64 x;\n"
        "    fn operator+(Vec3 other) -> Vec3 { return Vec3(this->x + other.x) }\n"
        "}\n"
        "fn main() -> i32 { return 0 }\n"
    )
    diagnostics = client.diagnostics(uri, operator_document, 42)
    if diagnostics:
        print("FAIL operator methods produced diagnostics", diagnostics)
        failures += 1

    unformatted = "fn main() -> i32 {\nreturn 0\n}\n"
    client.diagnostics(uri, unformatted, 43)
    response = client.request(400, "textDocument/formatting", {
        "textDocument": {"uri": uri},
        "options": {"tabSize": 4, "insertSpaces": True},
    })
    edits = response["result"]
    if len(edits) != 1 or edits[0]["newText"] != "fn main() -> i32 {\n    return 0\n}\n":
        print("FAIL formatting", edits)
        failures += 1

    with_import = "import std/io\n\nfn main() -> i32 {\n    std::io::println(\"ok\")\n    return 0\n}\n"
    diagnostics = client.diagnostics(uri, with_import, 4)
    if diagnostics:
        print("FAIL imported names produced diagnostics", diagnostics)
        failures += 1

    with_warning = "fn main() -> i32 {\n    i64 unused = 5\n    return 0\n}\n"
    diagnostics = client.diagnostics(uri, with_warning, 41)
    if (len(diagnostics) != 1 or diagnostics[0]["severity"] != 2 or
            "unused" not in diagnostics[0]["message"] or
            diagnostics[0]["range"]["start"]["line"] != 1):
        print("FAIL warning diagnostics", diagnostics)
        failures += 1

    document = (
        "struct Point { i64 x; i64 y; }\n"
        "fn hello(string who) -> void { }\n"
        "fn main() -> i32 {\n"
        "    Point point = Point()\n"
        "    i64 counter = 0\n"
        "    point.\n"
        "    cou\n"
        "    whi\n"
        "    hel\n"
        "    return 0\n"
        "}\n"
    )
    client.diagnostics(uri, document, 5)
    members = client.complete(uri, 5, 10)
    if "x" not in members or "y" not in members:
        print("FAIL member completion", members)
        failures += 1
    visible = client.complete(uri, 6, 7)
    if "counter" not in visible:
        print("FAIL local completion", visible)
        failures += 1
    keywords = client.complete(uri, 7, 7)
    if "while" not in keywords:
        print("FAIL keyword completion", keywords)
        failures += 1
    snippet_items = client.items(uri, 8, 7)
    hello = next((item for item in snippet_items if item["label"] == "hello"), None)
    if (hello is None or hello.get("insertTextFormat") != 2 or
            "${1:who}" not in hello.get("textEdit", {}).get("newText", "")):
        print("FAIL function snippet completion", hello)
        failures += 1

    namespaced = (
        "import std/io\n"
        "using namespace std\n"
        "fn main() -> i32 {\n"
        "    io.\n"
        "    return 0\n"
        "}\n"
    )
    client.diagnostics(uri, namespaced, 6)
    io_members = client.complete(uri, 3, 7)
    if "println" not in io_members:
        print("FAIL using-namespace completion", io_members)
        failures += 1

    definition_document = (
        "struct Point { i64 x; i64 y; }\n"
        "fn helper(i64 value) -> i64 {\n"
        "    return value\n"
        "}\n"
        "fn main() -> i32 {\n"
        "    Point point = Point()\n"
        "    point.x = helper(3)\n"
        "    return 0\n"
        "}\n"
    )
    client.diagnostics(uri, definition_document, 7)
    local = client.definition(uri, 6, 6)
    if local is None or local["range"]["start"]["line"] != 5:
        print("FAIL local definition", local)
        failures += 1
    member = client.definition(uri, 6, 10)
    if member is None or member["range"]["start"]["line"] != 0:
        print("FAIL member definition", member)
        failures += 1
    function = client.definition(uri, 6, 15)
    if function is None or function["range"]["start"]["line"] != 1:
        print("FAIL function definition", function)
        failures += 1
    missing = client.definition(uri, 7, 4)
    if missing is not None:
        print("FAIL expected no definition", missing)
        failures += 1

    hovered = client.hover(uri, 6, 10)
    if hovered is None or "struct Point" not in hovered["contents"]["value"]:
        print("FAIL member hover", hovered)
        failures += 1
    hovered = client.hover(uri, 6, 15)
    if hovered is None or "fn helper" not in hovered["contents"]["value"]:
        print("FAIL function hover", hovered)
        failures += 1
    hovered = client.hover(uri, 7, 4)
    if hovered is not None:
        print("FAIL expected no hover", hovered)
        failures += 1

    found = client.references(uri, 6, 6)   # the local `point`
    if found is None or len(found) != 2 or \
            any(location["range"]["start"]["line"] not in (5, 6) for location in found):
        print("FAIL local references", found)
        failures += 1
    found = client.references(uri, 6, 15)  # the function `helper`
    if found is None or len(found) != 2 or \
            sorted(location["range"]["start"]["line"] for location in found) != [1, 6]:
        print("FAIL function references", found)
        failures += 1
    edit = client.rename(uri, 6, 15, "assist")
    edits = edit.get("result", {}).get("changes", {}).get(uri, [])
    if len(edits) != 2 or sorted(item["range"]["start"]["line"] for item in edits) != [1, 6] or \
            any(item["newText"] != "assist" for item in edits):
        print("FAIL rename", edit)
        failures += 1
    bad = client.rename(uri, 6, 15, "not a name")
    if "error" not in bad:
        print("FAIL expected a rename error for an invalid name", bad)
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

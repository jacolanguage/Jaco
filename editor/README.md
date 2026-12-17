# Editor support

- `tree-sitter-jaco/` - the tree-sitter grammar for Jaco. The parser in
  `src/parser.c` is generated with `npx --package=tree-sitter-cli tree-sitter generate`;
  highlighting queries live in `queries/highlights.scm`.
- `zed-jaco/` - the [Zed](https://zed.dev) extension: language configuration,
  highlighting and bracket queries, and the language-server adapter that runs
  `jaco lsp`.

## Using the Zed extension

1. Build `jaco` from the repository root and put it on `PATH` (on Windows also
   keep `libffi-8.dll` reachable, e.g. `C:\msys64\mingw64\bin` on `PATH`).
2. In Zed open `zed: extensions` and choose **Install Dev Extension**, then
   pick `zed-jaco/`.

For local development `extension.toml` points the grammar at this checkout
with a `file://` URL and a `path` (`editor/tree-sitter-jaco`). The `rev` must be
a commit that contains the grammar; after changing the grammar, commit it and
update `rev`. When the grammar is published, replace the URL with the real
repository and drop `path`.

### Colouring `null`, `export` and custom types

`null`, `nullptr` and `nullref` are captured as `@constant.null`, and `export`
as `@keyword.modifier`, so a theme can colour them apart from other constants
and keywords (they fall back to `constant.builtin` / `keyword` when the theme
does not name them). User-defined type names (`HINSTANCE`, `Vector`, a class)
are `@type` - if the theme has no `type` colour they look like ordinary text.
In a theme's `style.syntax` block:

```json
"type": { "color": "#e5c07b" },
"type.builtin": { "color": "#56b6c2" },
"type.parameter": { "color": "#e5c07b" },
"constant.null": { "color": "#d19a66" },
"keyword.modifier": { "color": "#c678dd" }
```

## The language server

`jaco lsp` speaks the Language Server Protocol over stdio (JSON-RPC); the
standalone `jaco-lsp` executable is the same server, and the Zed extension
prefers it when both are on PATH. It supports full document sync, publishes
diagnostics from the parser and the compiler (with imports resolved from disk
next to the file), offers completion for keywords, locals in scope,
globals/namespaces, and members after `.`, `->` or `::`, answers go-to
definition, and formats documents with the same formatter as `jaco fmt`
(honoring `.jaformat`). Requests for unsupported methods are answered with an
error instead of being ignored, so editors show what is missing.

# Editor support

- `tree-sitter-jaco/` - the tree-sitter grammar for Jaco. The parser in
  `src/parser.c` is generated with `npx --package=tree-sitter-cli tree-sitter generate`;
  highlighting queries live in `queries/highlights.scm`.
- `zed-jaco/` - the [Zed](https://zed.dev) extension: language configuration,
  highlighting and bracket queries, and the language-server adapter that runs
  `jaco lsp`.

## Using the Zed extension

1. Build `jaco` from the repository root and put it on `PATH`.
2. Push `tree-sitter-jaco/` to a git repository and set its URL and a revision
   in `zed-jaco/extension.toml` under `[grammars.jaco]`. Zed clones grammars
   from git; it cannot point at a local directory.
3. In Zed open `zed: extensions` and choose **Install Dev Extension**, then
   pick `zed-jaco/`.

## The language server

`jaco lsp` speaks the Language Server Protocol over stdio (JSON-RPC). It
currently supports full document sync and publishes diagnostics from the
parser and the compiler (with imports resolved from disk next to the file).
Requests for unsupported methods are answered with an error instead of being
ignored, so editors show what is missing.

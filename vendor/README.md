# vendor

Third-party sources live here as git submodules (see `../.gitmodules`).

- `llvm/` - LLVM, used only when the LLVM backend is enabled:
  `git submodule update --init vendor/llvm`
- `libffi/` - foreign-function interface support, used by the FFI backend:
  `git submodule update --init vendor/libffi`

// Standalone language server: the same server as `jaco lsp`, packaged as
// its own executable so editors can launch it directly.
#include "jaco/Lsp.hpp"

int main() {
    return Jaco::run_language_server();
}

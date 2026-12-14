#pragma once

namespace Jaco {

// Language Server Protocol over stdio (JSON-RPC). Currently publishes
// diagnostics from the parser and compiler and supports full document sync.
int run_language_server();

}

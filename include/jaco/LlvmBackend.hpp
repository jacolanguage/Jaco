#pragma once

#include <string>
#include <vector>

#include "jaco/Bytecode.hpp"

namespace Jaco {

// What the native backend found while lowering extern declarations: the
// import libraries the linker needs and the shared libraries the executable
// needs next to it at run time.
struct NativeLinkInfo {
    std::vector<std::string> link_libraries;
    std::vector<std::string> runtime_libraries;
};

bool emit_llvm_object(const Chunk& program, const std::string& path, std::string& error,
                      NativeLinkInfo* link_info = nullptr, int optimization_level = 2);

}

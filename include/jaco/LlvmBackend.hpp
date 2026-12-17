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

// How the object is used. A library has no `main`; a shared library exports
// its top-level functions with a C ABI (a DLL on Windows, a .so / .dylib
// elsewhere).
struct NativeOptions {
    int optimization_level = 2;
    bool library = false;
    bool shared = false;
    // extra places to resolve extern libraries in (the packaged dist's
    // bin/<platform>/libs and dlls directories)
    std::vector<std::string> library_directories;
};

bool emit_llvm_object(const Chunk& program, const std::string& path, std::string& error,
                      NativeLinkInfo* link_info = nullptr,
                      const NativeOptions& options = NativeOptions{});

}

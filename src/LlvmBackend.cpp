#include "jaco/LlvmBackend.hpp"

namespace Jaco {

bool emit_llvm_object(const Chunk& program, const std::string& path, std::string& error) {
    (void)program;
    (void)path;
    error = "LLVM support was not compiled in (enable the llvm feature and provide LLVM)";
    return false;
}

}

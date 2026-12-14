#pragma once

#include <string>

#include "jaco/Bytecode.hpp"

namespace Jaco {

bool emit_llvm_object(const Chunk& program, const std::string& path, std::string& error);

}

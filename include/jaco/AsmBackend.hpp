#pragma once

#include <string>

#include "jaco/Bytecode.hpp"

namespace Jaco {

bool emit_native_assembly(const Chunk& program, const std::string& path, std::string& error);

}

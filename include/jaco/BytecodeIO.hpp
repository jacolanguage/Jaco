#pragma once

#include <string>

#include "jaco/Bytecode.hpp"

namespace Jaco {

void save_chunk(const Chunk& program, const std::string& path);
Chunk load_chunk(const std::string& path);
std::string disassemble_chunk(const Chunk& program);

}

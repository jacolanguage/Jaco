#pragma once

#include <string>

#include "jaco/Value.hpp"

namespace Jaco {

Value bind_extern(const std::string& library, const std::string& symbol, const std::string& signature);
void install_ffi(class Vm& machine);

}

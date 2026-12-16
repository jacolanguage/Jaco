#pragma once

#include <string>

namespace Jaco {

// Conservative source formatting: re-indents block structure, expands tabs in
// the indentation, strips trailing whitespace, collapses blank-line runs and
// ends the file with one newline. It never reflows code, changes tokens or
// moves comments - lines that continue a previous expression keep their
// indentation, and preprocessor lines stay at column 0.
std::string format_source(const std::string& source);

}

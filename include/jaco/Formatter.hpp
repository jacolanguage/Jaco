#pragma once

#include <string>

namespace Jaco {

// Settings for format_source, read from a .jaformat file when one is found.
struct FormatOptions {
    int indent_width = 4;
    int max_blank_lines = 1;
    bool use_tabs = false;
};

// Conservative source formatting: re-indents block structure, expands tabs in
// the indentation, strips trailing whitespace, collapses blank-line runs and
// ends the file with one newline. It never reflows code, changes tokens or
// moves comments - lines that continue a previous expression keep their
// indentation, and preprocessor lines stay at column 0.
std::string format_source(const std::string& source, const FormatOptions& options = FormatOptions());

// Reads .jaformat (TOML: indent_width, max_blank_lines, use_tabs) from the
// directory of `path`, then its parents; defaults when there is none.
FormatOptions load_format_options(const std::string& path);

}

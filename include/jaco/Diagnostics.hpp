#pragma once

#include <string>

namespace Jaco {

void enable_console_colors();
bool console_colors_enabled();
void set_json_diagnostics(bool enabled);
bool json_diagnostics_enabled();
std::string styled(const std::string& style, const std::string& text);
// The first quoted name in `message` that occurs in `line` as a whole word,
// with its column (-1 when none): used to underline the offending name.
struct QuotedName {
    int column = -1;
    std::string name;
};
QuotedName find_quoted_name(const std::string& line, const std::string& message);

void report_error(const std::string& source_path, const std::string& message);
void report_warning(const std::string& source_path, const std::string& message);
void dump_tokens(const std::string& source_path);
void dump_ast(const std::string& source_path);

}

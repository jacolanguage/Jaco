#include "jaco/Formatter.hpp"

#include <algorithm>
#include <filesystem>
#include <vector>

#include "jaco/Common.hpp"
#include "jaco/Toml.hpp"

namespace Jaco {

namespace {

constexpr int default_indent_width = 4;

struct LineScan {
    std::string code;       // the line with strings and comments blanked
    int depth_delta = 0;    // net change of { ( [ over the line
};

LineScan scan_line(const std::string& line, bool& in_block_comment) {
    LineScan scan;
    bool in_string = false;
    bool in_line_comment = false;
    std::string code;
    for (size_t index = 0; index < line.size(); index++) {
        char character = line[index];
        if (in_block_comment) {
            if (character == '*' && index + 1 < line.size() && line[index + 1] == '/') {
                in_block_comment = false;
                index++;
            }
            continue;
        }
        if (in_line_comment) {
            continue;
        }
        if (in_string) {
            if (character == '\\') {
                code += "  ";
                index++;
                continue;
            }
            if (character == '"') {
                in_string = false;
            }
            code += ' ';
            continue;
        }
        if (character == '"') {
            in_string = true;
            code += ' ';
            continue;
        }
        if (character == '/' && index + 1 < line.size() && line[index + 1] == '/') {
            in_line_comment = true;
            index++;
            continue;
        }
        if (character == '/' && index + 1 < line.size() && line[index + 1] == '*') {
            in_block_comment = true;
            index++;
            continue;
        }
        if (character == '{' || character == '(' || character == '[') scan.depth_delta++;
        if (character == '}' || character == ')' || character == ']') scan.depth_delta--;
        code += character;
    }
    scan.code = code;
    return scan;
}

void strip_leading_whitespace(std::string& line) {
    size_t start = 0;
    while (start < line.size() && (line[start] == ' ' || line[start] == '\t')) {
        start++;
    }
    line = line.substr(start);
}

char first_code_character(const LineScan& scan) {
    for (char character : scan.code) {
        if (character != ' ' && character != '\t') {
            return character;
        }
    }
    return '\0';
}

std::string indent_for(int depth, const FormatOptions& options) {
    if (depth <= 0) {
        return "";
    }
    if (options.use_tabs) {
        return std::string(static_cast<size_t>(depth), '\t');
    }
    return std::string(static_cast<size_t>(depth) * static_cast<size_t>(
        options.indent_width > 0 ? options.indent_width : default_indent_width), ' ');
}

}

std::string format_source(const std::string& source, const FormatOptions& options) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= source.size()) {
        size_t end = source.find('\n', start);
        if (end == std::string::npos) {
            lines.push_back(source.substr(start));
            break;
        }
        lines.push_back(source.substr(start, end - start));
        start = end + 1;
    }

    std::vector<std::string> result;
    int depth = 0;
    bool in_block_comment = false;
    int pending_blanks = 0;
    for (std::string line : lines) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        strip_leading_whitespace(line);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        if (line.empty()) {
            if (!result.empty()) {
                pending_blanks++;
            }
            continue;
        }
        LineScan scan = scan_line(line, in_block_comment);
        int kept_blanks = std::min(pending_blanks,
                                   std::max(options.max_blank_lines, 0));
        for (int blank = 0; blank < kept_blanks; blank++) {
            result.push_back("");
        }
        pending_blanks = 0;
        if (line[0] == '#') {
            // preprocessor directives stay at column 0 and do not change depth
            result.push_back(line);
            continue;
        }
        int line_depth = depth;
        char first = first_code_character(scan);
        if (first == '}' || first == ')' || first == ']') {
            line_depth = depth > 0 ? depth - 1 : 0;
        }
        result.push_back(indent_for(line_depth, options) + line);
        depth += scan.depth_delta;
        if (depth < 0) {
            depth = 0;
        }
    }
    std::string formatted;
    for (const std::string& line : result) {
        formatted += line + "\n";
    }
    return formatted;
}

FormatOptions load_format_options(const std::string& path) {
    FormatOptions options;
    std::error_code probe_error;
    std::filesystem::path current =
        std::filesystem::absolute(path, probe_error).parent_path();
    while (!current.empty()) {
        std::filesystem::path candidate = current / ".jaformat";
        if (std::filesystem::exists(candidate, probe_error)) {
            TomlValue document = parse_toml(read_text_file(candidate.string()));
            const TomlValue* width = document.find("indent_width");
            if (width && width->kind == TomlValue::Kind::Integer &&
                width->int_data >= 1 && width->int_data <= 16) {
                options.indent_width = static_cast<int>(width->int_data);
            }
            const TomlValue* blanks = document.find("max_blank_lines");
            if (blanks && blanks->kind == TomlValue::Kind::Integer &&
                blanks->int_data >= 0 && blanks->int_data <= 9) {
                options.max_blank_lines = static_cast<int>(blanks->int_data);
            }
            const TomlValue* tabs = document.find("use_tabs");
            if (tabs && tabs->kind == TomlValue::Kind::Boolean) {
                options.use_tabs = tabs->bool_data;
            }
            return options;
        }
        if (!current.has_parent_path() || current.parent_path() == current) {
            break;
        }
        current = current.parent_path();
    }
    return options;
}

}

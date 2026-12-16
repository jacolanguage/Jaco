#include "jaco/Formatter.hpp"

#include <vector>

namespace Jaco {

namespace {

constexpr int indent_width = 4;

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

}

std::string format_source(const std::string& source) {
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
    bool pending_blank = false;
    for (std::string line : lines) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        strip_leading_whitespace(line);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        if (line.empty()) {
            pending_blank = !result.empty();
            continue;
        }
        LineScan scan = scan_line(line, in_block_comment);
        if (pending_blank) {
            result.push_back("");
            pending_blank = false;
        }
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
        result.push_back(std::string(static_cast<size_t>(line_depth) * indent_width, ' ') + line);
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

}

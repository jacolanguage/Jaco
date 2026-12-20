#include "jaco/Diagnostics.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <sstream>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#endif

#include "jaco/Ast.hpp"
#include "jaco/Common.hpp"
#include "jaco/Json.hpp"
#include "jaco/Lexer.hpp"
#include "jaco/Parser.hpp"
#include "jaco/Value.hpp"

namespace Jaco {

namespace {

bool ColorsEnabled = false;
bool JsonDiagnostics = false;

const char* ansi_code(const std::string& style) {
    if (style == "red") return "31";
    if (style == "bold-red") return "1;31";
    if (style == "yellow") return "33";
    if (style == "bold-yellow") return "1;33";
    if (style == "green") return "32";
    if (style == "bold-green") return "1;32";
    if (style == "cyan") return "36";
    if (style == "magenta") return "35";
    if (style == "blue") return "34";
    if (style == "bold") return "1";
    if (style == "dim") return "2";
    return "0";
}

std::string trim(const std::string& text) {
    size_t start = 0;
    size_t end = text.size();
    while (start < end && std::isspace(static_cast<unsigned char>(text[start]))) start++;
    while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1]))) end--;
    return text.substr(start, end - start);
}

std::string node_kind_name(NodeKind kind) {
    switch (kind) {
        case NodeKind::Program: return "Program";
        case NodeKind::Import: return "Import";
        case NodeKind::Namespace: return "Namespace";
        case NodeKind::FnDecl: return "FnDecl";
        case NodeKind::StructDecl: return "StructDecl";
        case NodeKind::ClassDecl: return "ClassDecl";
        case NodeKind::EnumDecl: return "EnumDecl";
        case NodeKind::TypedefDecl: return "TypedefDecl";
        case NodeKind::GlobalVar: return "GlobalVar";
        case NodeKind::Field: return "Field";
        case NodeKind::EnumMember: return "EnumMember";
        case NodeKind::Constructor: return "Constructor";
        case NodeKind::Block: return "Block";
        case NodeKind::LetStmt: return "LetStmt";
        case NodeKind::ExprStmt: return "ExprStmt";
        case NodeKind::IfStmt: return "IfStmt";
        case NodeKind::WhileStmt: return "WhileStmt";
        case NodeKind::DoWhileStmt: return "DoWhileStmt";
        case NodeKind::ForStmt: return "ForStmt";
        case NodeKind::ForeachStmt: return "ForeachStmt";
        case NodeKind::SwitchStmt: return "SwitchStmt";
        case NodeKind::CaseClause: return "CaseClause";
        case NodeKind::MatchStmt: return "MatchStmt";
        case NodeKind::MatchExpr: return "MatchExpr";
        case NodeKind::MatchArm: return "MatchArm";
        case NodeKind::ReturnStmt: return "ReturnStmt";
        case NodeKind::BreakStmt: return "BreakStmt";
        case NodeKind::ContinueStmt: return "ContinueStmt";
        case NodeKind::UsingDirective: return "UsingDirective";
        case NodeKind::IntLit: return "IntLit";
        case NodeKind::FloatLit: return "FloatLit";
        case NodeKind::StringLit: return "StringLit";
        case NodeKind::BoolLit: return "BoolLit";
        case NodeKind::NullLit: return "NullLit";
        case NodeKind::Ident: return "Ident";
        case NodeKind::ArrayLit: return "ArrayLit";
        case NodeKind::ObjectLit: return "ObjectLit";
        case NodeKind::Call: return "Call";
        case NodeKind::Member: return "Member";
        case NodeKind::Index: return "Index";
        case NodeKind::Unary: return "Unary";
        case NodeKind::Binary: return "Binary";
        case NodeKind::Assign: return "Assign";
        case NodeKind::Ternary: return "Ternary";
        case NodeKind::Lambda: return "Lambda";
        case NodeKind::Cast: return "Cast";
        case NodeKind::Range: return "Range";
        case NodeKind::IncDec: return "IncDec";
    }
    return "Unknown";
}

void dump_node(const NodePtr& node, int indent) {
    if (!node) {
        return;
    }
    std::string pad(static_cast<size_t>(indent) * 2, ' ');
    std::cout << pad << styled("magenta", node_kind_name(node->kind));
    if (!node->name.empty()) std::cout << " " << styled("bold-yellow", node->name);
    if (!node->text.empty()) std::cout << " " << styled("yellow", "'" + node->text + "'");
    if (!node->type.name.empty()) std::cout << " " << styled("cyan", node->type.to_string());
    if (node->kind == NodeKind::IntLit) std::cout << " " << styled("green", wide_to_string(node->int_value));
    if (node->kind == NodeKind::FloatLit) std::cout << " " << styled("green", std::to_string(node->float_value));
    if (node->kind == NodeKind::BoolLit) std::cout << " " << styled("green", node->flag ? "true" : "false");
    std::cout << styled("dim", " @" + std::to_string(node->line)) << "\n";
    for (const NodePtr& child : node->children) dump_node(child, indent + 1);
    for (const NodePtr& child : node->body) dump_node(child, indent + 1);
}

}

void enable_console_colors() {
#ifdef _WIN32
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (output != INVALID_HANDLE_VALUE && GetConsoleMode(output, &mode)) {
        SetConsoleMode(output, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        ColorsEnabled = _isatty(_fileno(stdout)) != 0;
    }
#else
    ColorsEnabled = isatty(fileno(stdout)) != 0;
#endif
    if (std::getenv("NO_COLOR")) {
        ColorsEnabled = false;
    }
}

bool console_colors_enabled() {
    return ColorsEnabled;
}

void set_json_diagnostics(bool enabled) {
    JsonDiagnostics = enabled;
}

bool json_diagnostics_enabled() {
    return JsonDiagnostics;
}

std::string styled(const std::string& style, const std::string& text) {
    if (!ColorsEnabled) {
        return text;
    }
    return std::string("\x1b[") + ansi_code(style) + "m" + text + "\x1b[0m";
}

int find_name_column(const std::string& line, const std::string& name) {
    if (name.empty()) {
        return -1;
    }
    auto is_word = [](char character) {
        return std::isalnum(static_cast<unsigned char>(character)) || character == '_';
    };
    size_t position = 0;
    while ((position = line.find(name, position)) != std::string::npos) {
        bool left_ok = position == 0 || !is_word(line[position - 1]);
        size_t after = position + name.size();
        bool right_ok = after >= line.size() || !is_word(line[after]);
        if (left_ok && right_ok) {
            return static_cast<int>(position);
        }
        position++;
    }
    return -1;
}

QuotedName find_quoted_name(const std::string& line, const std::string& message) {
    QuotedName result;
    size_t position = 0;
    while ((position = message.find('\'', position)) != std::string::npos) {
        size_t close = message.find('\'', position + 1);
        if (close == std::string::npos) {
            break;
        }
        std::string needle = message.substr(position + 1, close - position - 1);
        int column = find_name_column(line, needle);
        if (column >= 0) {
            result.column = column;
            result.name = needle;
            return result;
        }
        position = close + 1;
    }
    return result;
}

void report_diagnostic(const std::string& source_path, const std::string& message,
                       const std::string& label, const std::string& label_style,
                       const std::string& caret_style) {
    int line_number = 0;
    int column_number = -1;
    std::string display = message;
    size_t marker = message.find("line ");
    if (marker == 0) {
        size_t index = marker + 5;
        size_t digits = index;
        while (digits < message.size() && std::isdigit(static_cast<unsigned char>(message[digits]))) digits++;
        if (digits > index) {
            line_number = std::atoi(message.substr(index, digits - index).c_str());
            size_t next = digits;
            if (message.compare(next, 9, ", column ") == 0) {
                size_t start = next + 9;
                size_t end = start;
                while (end < message.size() &&
                       std::isdigit(static_cast<unsigned char>(message[end]))) {
                    end++;
                }
                if (end > start) {
                    column_number = std::atoi(message.substr(start, end - start).c_str());
                }
                next = end;
            }
            if (next < message.size() && message[next] == ':') {
                display = trim(message.substr(next + 1));
            }
        }
    }
    if (JsonDiagnostics) {
        std::cerr << "{\"severity\":\"" << label << "\",\"message\":\"" << json_escape(display)
                  << "\",\"file\":\"" << json_escape(source_path) << "\",\"line\":" << line_number;
        if (column_number > 0) {
            std::cerr << ",\"column\":" << column_number;
        }
        std::cerr << "}\n";
        return;
    }
    std::cerr << styled(label_style, label) << styled("bold", ": ") << display << "\n";
    if (!source_path.empty()) {
        std::cerr << styled("dim", "  --> ") << source_path;
        if (line_number > 0) std::cerr << ":" << line_number;
        if (column_number > 0) std::cerr << ":" << column_number;
        std::cerr << "\n";
    } else if (line_number > 0) {
        std::cerr << styled("dim", "  --> ") << "line " << line_number;
        if (column_number > 0) std::cerr << ", column " << column_number;
        std::cerr << "\n";
    }
    if (line_number <= 0 || source_path.empty()) {
        return;
    }
    std::string source;
    try {
        source = read_text_file(source_path);
    } catch (...) {
        return;
    }
    std::istringstream stream(source);
    std::string current;
    int index = 1;
    while (std::getline(stream, current)) {
        if (index == line_number) {
            int column = 0;
            while (column < static_cast<int>(current.size()) && std::isspace(static_cast<unsigned char>(current[column]))) column++;
            if (column_number > 0) {
                // the exact token column
                column = column_number - 1;
                if (column > static_cast<int>(current.size())) {
                    column = static_cast<int>(current.size());
                }
            } else {
                QuotedName quoted = find_quoted_name(current, display);
                if (quoted.column >= 0) {
                    column = quoted.column;
                }
            }
            std::string number = std::to_string(line_number);
            std::string gutter(number.size(), ' ');
            std::cerr << styled("dim", gutter + " |") << "\n";
            std::cerr << styled("dim", number + " | ") << current << "\n";
            std::cerr << styled("dim", gutter + " | ") << std::string(static_cast<size_t>(column), ' ')
                      << styled(caret_style, "^") << "\n";
            break;
        }
        index++;
    }
}

void report_error(const std::string& source_path, const std::string& message) {
    report_diagnostic(source_path, message, "error", "bold-red", "bold-red");
}

void report_warning(const std::string& source_path, const std::string& message) {
    report_diagnostic(source_path, message, "warning", "bold-yellow", "bold-yellow");
}

void dump_tokens(const std::string& source_path) {
    std::string source = read_text_file(source_path);
    std::string expanded = preprocess(source);
    for (const Token& token : tokenize(expanded)) {
        std::string kind;
        std::string style;
        switch (token.kind) {
            case TokenKind::Identifier: kind = "identifier"; style = "bold"; break;
            case TokenKind::Int: kind = "int"; style = "cyan"; break;
            case TokenKind::Float: kind = "float"; style = "cyan"; break;
            case TokenKind::String: kind = "string"; style = "green"; break;
            case TokenKind::Symbol: kind = "symbol"; style = "yellow"; break;
            case TokenKind::Eof: kind = "eof"; style = "dim"; break;
        }
        std::cout << styled("dim", std::to_string(token.line) + ": ")
                  << styled(style, kind) << " " << token.text << "\n";
    }
}

void dump_ast(const std::string& source_path) {
    std::string source = read_text_file(source_path);
    NodePtr program = parse_source(source);
    dump_node(program, 0);
}

}

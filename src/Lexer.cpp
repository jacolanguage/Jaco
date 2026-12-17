#include "jaco/Lexer.hpp"

#include <cctype>
#include <cstdlib>
#include <map>
#include <sstream>

namespace Jaco {

namespace {

// `-Dname[=value]` from the command line, shared by every preprocess call
std::vector<std::pair<std::string, std::string>>& command_line_defines() {
    static std::vector<std::pair<std::string, std::string>> defines;
    return defines;
}

struct MacroDef {
    bool has_params = false;
    std::vector<std::string> params;
    std::string body;
};

bool is_ident_start(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
}

bool is_ident_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

std::string trim(const std::string& text) {
    size_t start = 0;
    size_t end = text.size();
    while (start < end && std::isspace(static_cast<unsigned char>(text[start]))) {
        start++;
    }
    while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        end--;
    }
    return text.substr(start, end - start);
}

bool parse_macro_args(const std::string& text, size_t& position, std::vector<std::string>& args) {
    if (position >= text.size() || text[position] != '(') {
        return false;
    }
    size_t index = position + 1;
    int depth = 1;
    std::string current;
    bool any = false;
    while (index < text.size() && depth > 0) {
        char c = text[index];
        if (c == '"' || c == '\'') {
            char quote = c;
            current += c;
            index++;
            while (index < text.size()) {
                current += text[index];
                if (text[index] == '\\' && index + 1 < text.size()) {
                    current += text[index + 1];
                    index += 2;
                    continue;
                }
                if (text[index] == quote) {
                    index++;
                    break;
                }
                index++;
            }
            continue;
        }
        if (c == '(') {
            depth++;
        } else if (c == ')') {
            depth--;
            if (depth == 0) {
                if (any || !trim(current).empty()) {
                    args.push_back(trim(current));
                }
                position = index + 1;
                return true;
            }
        } else if (c == ',' && depth == 1) {
            args.push_back(trim(current));
            current.clear();
            any = true;
            index++;
            continue;
        }
        current += c;
        index++;
    }
    return false;
}

std::string substitute_params(const std::string& body, const std::vector<std::string>& params,
                             const std::vector<std::string>& args) {
    std::string result;
    size_t index = 0;
    while (index < body.size()) {
        char c = body[index];
        if (is_ident_start(c)) {
            size_t start = index;
            while (index < body.size() && is_ident_char(body[index])) {
                index++;
            }
            std::string word = body.substr(start, index - start);
            int found = -1;
            for (size_t param_index = 0; param_index < params.size(); param_index++) {
                if (params[param_index] == word) {
                    found = static_cast<int>(param_index);
                    break;
                }
            }
            if (found >= 0 && static_cast<size_t>(found) < args.size()) {
                result += args[found];
            } else {
                result += word;
            }
            continue;
        }
        if (c == '"' || c == '\'') {
            char quote = c;
            result += c;
            index++;
            while (index < body.size()) {
                result += body[index];
                if (body[index] == '\\' && index + 1 < body.size()) {
                    result += body[index + 1];
                    index += 2;
                    continue;
                }
                if (body[index] == quote) {
                    index++;
                    break;
                }
                index++;
            }
            continue;
        }
        result += c;
        index++;
    }
    return result;
}

std::string expand_macros(const std::string& input, const std::map<std::string, MacroDef>& macros, int depth);

std::string expand_once(const std::string& input, const std::map<std::string, MacroDef>& macros, int depth) {
    if (depth > 64) {
        return input;
    }
    std::string result;
    size_t index = 0;
    while (index < input.size()) {
        char c = input[index];
        if (c == '/' && index + 1 < input.size() && input[index + 1] == '/') {
            size_t end = input.find('\n', index);
            if (end == std::string::npos) {
                result += input.substr(index);
                break;
            }
            result += input.substr(index, end - index);
            index = end;
            continue;
        }
        if (c == '/' && index + 1 < input.size() && input[index + 1] == '*') {
            size_t end = input.find("*/", index + 2);
            if (end == std::string::npos) {
                result += input.substr(index);
                break;
            }
            result += input.substr(index, end + 2 - index);
            index = end + 2;
            continue;
        }
        if (c == '"' || c == '\'') {
            char quote = c;
            result += c;
            index++;
            while (index < input.size()) {
                result += input[index];
                if (input[index] == '\\' && index + 1 < input.size()) {
                    result += input[index + 1];
                    index += 2;
                    continue;
                }
                if (input[index] == quote) {
                    index++;
                    break;
                }
                index++;
            }
            continue;
        }
        if (is_ident_start(c)) {
            size_t start = index;
            while (index < input.size() && is_ident_char(input[index])) {
                index++;
            }
            std::string word = input.substr(start, index - start);
            auto found = macros.find(word);
            if (found == macros.end()) {
                result += word;
                continue;
            }
            const MacroDef& macro = found->second;
            if (macro.has_params) {
                size_t probe = index;
                while (probe < input.size() && std::isspace(static_cast<unsigned char>(input[probe]))) {
                    probe++;
                }
                std::vector<std::string> args;
                size_t arg_end = probe;
                if (parse_macro_args(input, arg_end, args)) {
                    std::string expanded = substitute_params(macro.body, macro.params, args);
                    result += expand_macros(expanded, macros, depth + 1);
                    index = arg_end;
                } else {
                    result += word;
                }
            } else {
                result += expand_macros(macro.body, macros, depth + 1);
            }
            continue;
        }
        result += c;
        index++;
    }
    return result;
}

std::string expand_macros(const std::string& input, const std::map<std::string, MacroDef>& macros, int depth) {
    std::string current = input;
    for (int round = 0; round < 8; round++) {
        std::string next = expand_once(current, macros, depth);
        if (next == current) {
            break;
        }
        current = next;
    }
    return current;
}

bool match_symbol_at(const std::string& source, size_t index, const std::string& symbol) {
    return source.compare(index, symbol.size(), symbol) == 0;
}

const std::vector<std::string>& multi_symbols() {
    static const std::vector<std::string> symbols = {
        "<<=", ">>=", "...", "->", "=>", "::", "==", "!=", "<=", ">=", "&&", "||",
        "++", "--", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<", ">>", "**", ".."
    };
    return symbols;
}

}

void add_preprocessor_define(const std::string& name, const std::string& value) {
    command_line_defines().push_back({name, value});
}

void clear_preprocessor_defines() {
    command_line_defines().clear();
}

std::vector<std::pair<std::string, std::string>> preprocessor_defines() {
    return command_line_defines();
}

std::string preprocess(const std::string& source) {
    std::map<std::string, MacroDef> macros;
    for (const auto& define : command_line_defines()) {
        macros[define.first].body = define.second.empty() ? "1" : define.second;
    }
#if defined(_WIN32)
    macros["JACO_OS"].body = "\"windows\"";
    macros["JACO_OS_WINDOWS"].body = "1";
#elif defined(__APPLE__)
    macros["JACO_OS"].body = "\"macos\"";
    macros["JACO_OS_MACOS"].body = "1";
#else
    macros["JACO_OS"].body = "\"linux\"";
    macros["JACO_OS_LINUX"].body = "1";
#endif

    struct Conditional {
        bool parent_active = true;
        bool taken = false;
        bool active_now = false;
    };
    std::vector<Conditional> conditions;
    auto active = [&conditions]() {
        for (const Conditional& Entry : conditions) {
            if (!Entry.parent_active || !Entry.active_now) {
                return false;
            }
        }
        return true;
    };
    auto eval_condition = [&macros](const std::string& expression) {
        std::string text = trim(expression);
        if (text == "0") {
            return false;
        }
        if (text == "1") {
            return true;
        }
        if (text.rfind("defined(", 0) == 0) {
            size_t close = text.find(')');
            if (close != std::string::npos) {
                return macros.count(trim(text.substr(8, close - 8))) > 0;
            }
        }
        auto Found = macros.find(text);
        if (Found != macros.end()) {
            std::string body = trim(Found->second.body);
            return !body.empty() && body != "0";
        }
        return false;
    };

    std::ostringstream output;
    std::istringstream stream(source);
    std::string line;
    auto rewrite_wildcard = [](const std::string& text) {
        std::string trimmed = trim(text);
        if (trimmed.rfind("import", 0) != 0) {
            return text;
        }
        std::string stripped = trimmed;
        if (!stripped.empty() && stripped.back() == ';') {
            stripped.pop_back();
        }
        stripped = trim(stripped);
        if (stripped.size() < 2 || stripped.substr(stripped.size() - 2) != "/*") {
            return text;
        }
        size_t position = text.rfind("/*");
        if (position == std::string::npos) {
            return text;
        }
        return text.substr(0, position) + "/ *" + text.substr(position + 2);
    };
    while (std::getline(stream, line)) {
        std::string trimmed = trim(line);
        if (!trimmed.empty() && trimmed[0] == '#') {
            size_t split = 1;
            while (split < trimmed.size() && !std::isspace(static_cast<unsigned char>(trimmed[split]))) {
                split++;
            }
            std::string directive = trimmed.substr(1, split - 1);
            std::string rest = trim(trimmed.substr(split));
            if (directive == "ifdef" || directive == "ifndef" || directive == "if") {
                Conditional Entry;
                Entry.parent_active = active();
                bool condition = false;
                if (directive == "ifdef") {
                    condition = macros.count(rest) > 0;
                } else if (directive == "ifndef") {
                    condition = macros.count(rest) == 0;
                } else {
                    condition = eval_condition(rest);
                }
                Entry.active_now = Entry.parent_active && condition;
                Entry.taken = Entry.active_now;
                conditions.push_back(Entry);
                output << "\n";
                continue;
            }
            if (directive == "elif") {
                if (conditions.empty()) {
                    throw CompileError("unexpected #elif");
                }
                Conditional& Entry = conditions.back();
                if (Entry.taken) {
                    Entry.active_now = false;
                } else {
                    Entry.active_now = Entry.parent_active && eval_condition(rest);
                    Entry.taken = Entry.active_now;
                }
                output << "\n";
                continue;
            }
            if (directive == "else") {
                if (conditions.empty()) {
                    throw CompileError("unexpected #else");
                }
                Conditional& Entry = conditions.back();
                Entry.active_now = Entry.parent_active && !Entry.taken;
                Entry.taken = true;
                output << "\n";
                continue;
            }
            if (directive == "endif") {
                if (conditions.empty()) {
                    throw CompileError("unexpected #endif");
                }
                conditions.pop_back();
                output << "\n";
                continue;
            }
            if (!active()) {
                output << "\n";
                continue;
            }
            if (directive == "define") {
                std::string name_text = rest;
                size_t name_end = 0;
                while (name_end < name_text.size() && is_ident_char(name_text[name_end])) {
                    name_end++;
                }
                std::string name = name_text.substr(0, name_end);
                if (!name.empty()) {
                    MacroDef macro;
                    size_t index = name_end;
                    while (index < name_text.size() && std::isspace(static_cast<unsigned char>(name_text[index]))) {
                        index++;
                    }
                    if (index < name_text.size() && name_text[index] == '(') {
                        size_t close = name_text.find(')', index);
                        if (close != std::string::npos) {
                            macro.has_params = true;
                            std::string param_text = name_text.substr(index + 1, close - index - 1);
                            std::istringstream param_stream(param_text);
                            std::string Param;
                            while (std::getline(param_stream, Param, ',')) {
                                std::string clean = trim(Param);
                                if (!clean.empty()) {
                                    macro.params.push_back(clean);
                                }
                            }
                            macro.body = trim(name_text.substr(close + 1));
                        }
                    } else {
                        macro.body = trim(name_text.substr(index));
                    }
                    macros[name] = macro;
                }
                output << "\n";
                continue;
            }
            if (directive == "undef") {
                macros.erase(rest);
                output << "\n";
                continue;
            }
            output << "\n";
            continue;
        }
        output << (active() ? rewrite_wildcard(line) : "") << "\n";
    }
    return expand_macros(output.str(), macros, 0);
}

std::vector<Token> tokenize(const std::string& source) {
    std::vector<Token> tokens;
    size_t index = 0;
    int line = 1;
    size_t line_start = 0;
    size_t token_start = 0;
    auto push = [&](TokenKind kind, const std::string& text) {
        Token tok;
        tok.kind = kind;
        tok.text = text;
        tok.line = line;
        tok.column = static_cast<int>(token_start - line_start + 1);
        tokens.push_back(tok);
    };
    while (index < source.size()) {
        token_start = index;
        char c = source[index];
        if (c == '\n') {
            line++;
            index++;
            line_start = index;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c))) {
            index++;
            continue;
        }
        if (c == '/' && index + 1 < source.size() && source[index + 1] == '/') {
            while (index < source.size() && source[index] != '\n') {
                index++;
            }
            continue;
        }
        if (c == '/' && index + 1 < source.size() && source[index + 1] == '*') {
            size_t end = source.find("*/", index + 2);
            if (end == std::string::npos) {
                throw CompileError("line " + std::to_string(line) + ": unterminated block comment");
            }
            for (size_t pos = index; pos < end; pos++) {
                if (source[pos] == '\n') {
                    line++;
                    line_start = pos + 1;
                }
            }
            index = end + 2;
            continue;
        }
        if (is_ident_start(c)) {
            size_t start = index;
            while (index < source.size() && is_ident_char(source[index])) {
                index++;
            }
            push(TokenKind::Identifier, source.substr(start, index - start));
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(c))) {
            size_t start = index;
            bool is_float = false;
            bool has_float_suffix = false;
            if (c == '0' && index + 1 < source.size() && (source[index + 1] == 'x' || source[index + 1] == 'X')) {
                index += 2;
                while (index < source.size() && (std::isxdigit(static_cast<unsigned char>(source[index])) || source[index] == '_')) {
                    index++;
                }
            } else if (c == '0' && index + 1 < source.size() && (source[index + 1] == 'b' || source[index + 1] == 'B')) {
                index += 2;
                while (index < source.size() && (source[index] == '0' || source[index] == '1' || source[index] == '_')) {
                    index++;
                }
            } else if (c == '0' && index + 1 < source.size() && (source[index + 1] == 'o' || source[index + 1] == 'O')) {
                index += 2;
                while (index < source.size() && ((source[index] >= '0' && source[index] <= '7') || source[index] == '_')) {
                    index++;
                }
            } else {
                while (index < source.size() && (std::isdigit(static_cast<unsigned char>(source[index])) || source[index] == '_')) {
                    index++;
                }
                if (index < source.size() && source[index] == '.' && index + 1 < source.size() &&
                    std::isdigit(static_cast<unsigned char>(source[index + 1]))) {
                    is_float = true;
                    index++;
                    while (index < source.size() && (std::isdigit(static_cast<unsigned char>(source[index])) || source[index] == '_')) {
                        index++;
                    }
                }
                if (index < source.size() && (source[index] == 'e' || source[index] == 'E')) {
                    size_t probe = index + 1;
                    if (probe < source.size() && (source[probe] == '+' || source[probe] == '-')) {
                        probe++;
                    }
                    if (probe < source.size() && std::isdigit(static_cast<unsigned char>(source[probe]))) {
                        is_float = true;
                        index = probe;
                        while (index < source.size() && std::isdigit(static_cast<unsigned char>(source[index]))) {
                            index++;
                        }
                    }
                }
                if (index < source.size() && (source[index] == 'f' || source[index] == 'F')) {
                    is_float = true;
                    has_float_suffix = true;
                    index++;
                }
            }
            std::string text = source.substr(start, index - start);
            std::string clean;
            for (char ch : text) {
                if (ch != '_') {
                    clean += ch;
                }
            }
            Token tok;
            tok.text = text;
            tok.line = line;
            tok.column = static_cast<int>(token_start - line_start + 1);
            if (is_float) {
                tok.kind = TokenKind::Float;
                double parsed = std::strtod(clean.c_str(), nullptr);
                if (has_float_suffix) {
                    parsed = static_cast<double>(static_cast<float>(parsed));
                }
                tok.float_value = parsed;
            } else {
                tok.kind = TokenKind::Int;
                tok.int_value = static_cast<__int128>(std::strtoull(clean.c_str(), nullptr, 0));
            }
            tokens.push_back(tok);
            continue;
        }
        if (c == '"' || c == '\'') {
            char quote = c;
            index++;
            std::string Value;
            bool closed = false;
            while (index < source.size()) {
                char ch = source[index];
                if (ch == '\n') {
                    break;
                }
                if (ch == '\\' && index + 1 < source.size()) {
                    char next = source[index + 1];
                    switch (next) {
                        case 'n': Value += '\n'; break;
                        case 't': Value += '\t'; break;
                        case 'r': Value += '\r'; break;
                        case '0': Value += '\0'; break;
                        case '\\': Value += '\\'; break;
                        case '"': Value += '"'; break;
                        case '\'': Value += '\''; break;
                        case 'x': {
                            int code = 0;
                            size_t probe = index + 2;
                            int count = 0;
                            while (probe < source.size() && count < 2 && std::isxdigit(static_cast<unsigned char>(source[probe]))) {
                                code = code * 16 + (std::isdigit(static_cast<unsigned char>(source[probe]))
                                                       ? source[probe] - '0'
                                                       : std::tolower(source[probe]) - 'a' + 10);
                                probe++;
                                count++;
                            }
                            Value += static_cast<char>(code);
                            index = probe;
                            continue;
                        }
                        default: Value += next; break;
                    }
                    index += 2;
                    continue;
                }
                if (ch == quote) {
                    index++;
                    closed = true;
                    break;
                }
                Value += ch;
                index++;
            }
            if (!closed) {
                throw CompileError("line " + std::to_string(line) + ": unterminated string literal");
            }
            push(TokenKind::String, Value);
            continue;
        }
        bool matched = false;
        for (const std::string& symbol : multi_symbols()) {
            if (match_symbol_at(source, index, symbol)) {
                push(TokenKind::Symbol, symbol);
                index += symbol.size();
                matched = true;
                break;
            }
        }
        if (matched) {
            continue;
        }
        if (std::string("+-*/%(){}[];,.:?<>=!&|^~#@").find(c) != std::string::npos) {
            push(TokenKind::Symbol, std::string(1, c));
            index++;
            continue;
        }
        throw CompileError("line " + std::to_string(line) + ": unexpected character");
    }
    Token eof;
    eof.kind = TokenKind::Eof;
    eof.line = line;
    eof.column = static_cast<int>(index - line_start + 1);
    tokens.push_back(eof);
    return tokens;
}

}

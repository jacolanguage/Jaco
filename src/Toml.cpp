#include "jaco/Toml.hpp"

#include <cctype>
#include <cstdlib>

#include "jaco/Common.hpp"

namespace Jaco {

namespace {

class TomlParser {
public:
    explicit TomlParser(const std::string& text_value) : text(text_value) {}

    TomlValue parse() {
        TomlValue document;
        document.kind = TomlValue::Kind::Table;
        TomlValue* current = &document;
        while (true) {
            skip_space_and_comments();
            if (at_end()) {
                break;
            }
            if (peek() == '[') {
                advance();
                bool array_table = peek() == '[';
                if (array_table) {
                    // [[array of tables]] is not in the subset
                    throw error_at("arrays of tables are not supported");
                }
                std::vector<std::string> path;
                while (true) {
                    skip_inline_space();
                    path.push_back(parse_key());
                    skip_inline_space();
                    if (peek() == '.') {
                        advance();
                        continue;
                    }
                    break;
                }
                expect(']');
                current = &document;
                for (const std::string& part : path) {
                    TomlValue& next = current->table_data[part];
                    next.kind = TomlValue::Kind::Table;
                    current = &next;
                }
                continue;
            }
            std::string key = parse_key();
            skip_inline_space();
            expect('=');
            skip_inline_space();
            current->table_data[key] = parse_value();
        }
        return document;
    }

private:
    const std::string& text;
    size_t position = 0;
    int line = 1;

    bool at_end() const { return position >= text.size(); }
    char peek() const { return at_end() ? '\0' : text[position]; }
    char advance() {
        char c = text[position++];
        if (c == '\n') {
            line++;
        }
        return c;
    }

    CompileError error_at(const std::string& message) const {
        return CompileError("invalid TOML at line " + std::to_string(line) + ": " + message);
    }

    void expect(char wanted) {
        if (at_end() || advance() != wanted) {
            throw error_at(std::string("expected '") + wanted + "'");
        }
    }

    void skip_inline_space() {
        while (!at_end() && (peek() == ' ' || peek() == '\t')) {
            advance();
        }
    }

    void skip_space_and_comments() {
        while (!at_end()) {
            char c = peek();
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                advance();
            } else if (c == '#') {
                while (!at_end() && peek() != '\n') {
                    advance();
                }
            } else {
                break;
            }
        }
    }

    std::string parse_key() {
        if (peek() == '"' || peek() == '\'') {
            return parse_string();
        }
        std::string key;
        while (!at_end()) {
            char c = peek();
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') {
                key += advance();
            } else {
                break;
            }
        }
        if (key.empty()) {
            throw error_at("expected a key");
        }
        return key;
    }

    TomlValue parse_value() {
        char c = peek();
        if (c == '"' || c == '\'') {
            TomlValue value;
            value.kind = TomlValue::Kind::String;
            value.string_data = parse_string();
            return value;
        }
        if (c == '[') {
            return parse_array();
        }
        if (c == '{') {
            return parse_inline_table();
        }
        if (text.compare(position, 4, "true") == 0) {
            position += 4;
            TomlValue value;
            value.kind = TomlValue::Kind::Boolean;
            value.bool_data = true;
            return value;
        }
        if (text.compare(position, 5, "false") == 0) {
            position += 5;
            TomlValue value;
            value.kind = TomlValue::Kind::Boolean;
            value.bool_data = false;
            return value;
        }
        return parse_integer();
    }

    TomlValue parse_integer() {
        size_t start = position;
        if (peek() == '+' || peek() == '-') {
            advance();
        }
        while (!at_end() && std::isdigit(static_cast<unsigned char>(peek()))) {
            advance();
        }
        if (start == position) {
            throw error_at("expected a value");
        }
        TomlValue value;
        value.kind = TomlValue::Kind::Integer;
        value.int_data = std::strtoll(text.substr(start, position - start).c_str(), nullptr, 10);
        return value;
    }

    TomlValue parse_array() {
        expect('[');
        TomlValue value;
        value.kind = TomlValue::Kind::Array;
        while (true) {
            skip_space_and_comments();
            if (peek() == ']') {
                advance();
                return value;
            }
            value.array_data.push_back(parse_value());
            skip_space_and_comments();
            if (peek() == ',') {
                advance();
                continue;
            }
            expect(']');
            return value;
        }
    }

    TomlValue parse_inline_table() {
        expect('{');
        TomlValue value;
        value.kind = TomlValue::Kind::Table;
        while (true) {
            skip_inline_space();
            if (peek() == '}') {
                advance();
                return value;
            }
            std::string key = parse_key();
            skip_inline_space();
            expect('=');
            skip_inline_space();
            value.table_data[key] = parse_value();
            skip_inline_space();
            if (peek() == ',') {
                advance();
                continue;
            }
            expect('}');
            return value;
        }
    }

    std::string parse_string() {
        char quote = advance();
        std::string result;
        while (!at_end() && peek() != quote) {
            char c = advance();
            if (c == '\\' && quote == '"' && !at_end()) {
                char next = advance();
                switch (next) {
                    case 'n': result += '\n'; break;
                    case 't': result += '\t'; break;
                    case 'r': result += '\r'; break;
                    case '"': result += '"'; break;
                    case '\\': result += '\\'; break;
                    default: result += next; break;
                }
            } else {
                result += c;
            }
        }
        if (at_end()) {
            throw error_at("unterminated string");
        }
        advance();
        return result;
    }
};

}

const TomlValue* TomlValue::find(const std::string& key) const {
    if (kind != Kind::Table) {
        return nullptr;
    }
    auto found = table_data.find(key);
    return found == table_data.end() ? nullptr : &found->second;
}

TomlValue parse_toml(const std::string& text) {
    TomlParser Parser(text);
    return Parser.parse();
}

}

#include "jaco/Json.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "jaco/Common.hpp"

namespace Jaco {

namespace {

class JsonParser {
public:
    explicit JsonParser(const std::string& text_value) : text(text_value) {}

    JsonValue parse() {
        skip();
        JsonValue result = parse_value();
        skip();
        return result;
    }

private:
    const std::string& text;
    size_t position = 0;

    void skip() {
        while (position < text.size() &&
               (text[position] == ' ' || text[position] == '\t' ||
                text[position] == '\r' || text[position] == '\n')) {
            position++;
        }
    }

    char peek() const { return position < text.size() ? text[position] : '\0'; }

    JsonValue parse_value() {
        char c = peek();
        if (c == '{') return parse_object();
        if (c == '[') return parse_array();
        if (c == '"') return JsonValue::string(parse_string());
        if (text.compare(position, 4, "true") == 0) {
            position += 4;
            return JsonValue::boolean(true);
        }
        if (text.compare(position, 5, "false") == 0) {
            position += 5;
            return JsonValue::boolean(false);
        }
        if (text.compare(position, 4, "null") == 0) {
            position += 4;
            return JsonValue();
        }
        return parse_number();
    }

    JsonValue parse_object() {
        JsonValue result = JsonValue::object();
        position++;
        skip();
        if (peek() == '}') {
            position++;
            return result;
        }
        while (true) {
            skip();
            std::string key = parse_string();
            skip();
            if (peek() != ':') throw CompileError("invalid JSON: expected ':'");
            position++;
            skip();
            result.set(key, parse_value());
            skip();
            if (peek() == ',') {
                position++;
                continue;
            }
            if (peek() == '}') {
                position++;
                break;
            }
            throw CompileError("invalid JSON: expected ',' or '}'");
        }
        return result;
    }

    JsonValue parse_array() {
        JsonValue result = JsonValue::array();
        position++;
        skip();
        if (peek() == ']') {
            position++;
            return result;
        }
        while (true) {
            skip();
            result.push(parse_value());
            skip();
            if (peek() == ',') {
                position++;
                continue;
            }
            if (peek() == ']') {
                position++;
                break;
            }
            throw CompileError("invalid JSON: expected ',' or ']'");
        }
        return result;
    }

    std::string parse_string() {
        if (peek() != '"') throw CompileError("invalid JSON: expected string");
        position++;
        std::string result;
        while (position < text.size() && text[position] != '"') {
            char c = text[position++];
            if (c != '\\') {
                result += c;
                continue;
            }
            if (position >= text.size()) break;
            char next = text[position++];
            switch (next) {
                case 'n': result += '\n'; break;
                case 't': result += '\t'; break;
                case 'r': result += '\r'; break;
                case 'b': result += '\b'; break;
                case 'f': result += '\f'; break;
                case 'u': {
                    if (position + 4 > text.size()) break;
                    int code = std::strtol(text.substr(position, 4).c_str(), nullptr, 16);
                    position += 4;
                    if (code < 0x80) {
                        result += static_cast<char>(code);
                    } else if (code < 0x800) {
                        result += static_cast<char>(0xC0 | (code >> 6));
                        result += static_cast<char>(0x80 | (code & 0x3F));
                    } else {
                        result += static_cast<char>(0xE0 | (code >> 12));
                        result += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                        result += static_cast<char>(0x80 | (code & 0x3F));
                    }
                    break;
                }
                default: result += next; break;
            }
        }
        if (position >= text.size()) throw CompileError("invalid JSON: unterminated string");
        position++;
        return result;
    }

    JsonValue parse_number() {
        size_t start = position;
        while (position < text.size() &&
               (std::isdigit(static_cast<unsigned char>(text[position])) || text[position] == '-' ||
                text[position] == '+' || text[position] == '.' || text[position] == 'e' ||
                text[position] == 'E')) {
            position++;
        }
        if (start == position) throw CompileError("invalid JSON: expected value");
        double value = std::strtod(text.substr(start, position - start).c_str(), nullptr);
        return JsonValue::number(value);
    }
};

void dump_into(const JsonValue& value, std::string& out) {
    switch (value.kind()) {
        case JsonValue::Kind::Null: out += "null"; break;
        case JsonValue::Kind::Bool: out += value.as_bool() ? "true" : "false"; break;
        case JsonValue::Kind::Number: {
            double number = value.as_number();
            char buffer[64];
            if (number == std::floor(number) && std::fabs(number) < 9007199254740992.0) {
                std::snprintf(buffer, sizeof buffer, "%lld", static_cast<long long>(number));
            } else {
                std::snprintf(buffer, sizeof buffer, "%.17g", number);
            }
            out += buffer;
            break;
        }
        case JsonValue::Kind::String:
            out += '"';
            out += json_escape(value.as_string());
            out += '"';
            break;
        case JsonValue::Kind::Array: {
            out += '[';
            bool first = true;
            for (const JsonValue& item : value.items()) {
                if (!first) out += ',';
                first = false;
                dump_into(item, out);
            }
            out += ']';
            break;
        }
        case JsonValue::Kind::Object: {
            out += '{';
            bool first = true;
            for (const auto& field : value.fields()) {
                if (!first) out += ',';
                first = false;
                out += '"';
                out += json_escape(field.first);
                out += "\":";
                dump_into(field.second, out);
            }
            out += '}';
            break;
        }
    }
}

}

std::string json_escape(const std::string& text) {
    std::string out;
    for (char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\t': out += "\\t"; break;
            case '\r': out += "\\r"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof buffer, "\\u%04x", c);
                    out += buffer;
                } else {
                    out += c;
                }
                break;
        }
    }
    return out;
}

JsonValue JsonValue::boolean(bool value) {
    JsonValue result;
    result.kind_value = Kind::Bool;
    result.bool_data = value;
    return result;
}

JsonValue JsonValue::integer(long long value) {
    return number(static_cast<double>(value));
}

JsonValue JsonValue::number(double value) {
    JsonValue result;
    result.kind_value = Kind::Number;
    result.number_data = value;
    return result;
}

JsonValue JsonValue::string(const std::string& value) {
    JsonValue result;
    result.kind_value = Kind::String;
    result.string_data = value;
    return result;
}

JsonValue JsonValue::array() {
    JsonValue result;
    result.kind_value = Kind::Array;
    return result;
}

JsonValue JsonValue::object() {
    JsonValue result;
    result.kind_value = Kind::Object;
    return result;
}

bool JsonValue::has(const std::string& key) const {
    for (const auto& field : object_data) {
        if (field.first == key) return true;
    }
    return false;
}

const JsonValue& JsonValue::at(const std::string& key) const {
    static const JsonValue empty;
    for (const auto& field : object_data) {
        if (field.first == key) return field.second;
    }
    return empty;
}

JsonValue& JsonValue::set(const std::string& key, JsonValue value) {
    kind_value = Kind::Object;
    for (auto& field : object_data) {
        if (field.first == key) {
            field.second = std::move(value);
            return *this;
        }
    }
    object_data.push_back({key, std::move(value)});
    return *this;
}

void JsonValue::push(JsonValue value) {
    kind_value = Kind::Array;
    array_data.push_back(std::move(value));
}

std::string JsonValue::dump() const {
    std::string out;
    dump_into(*this, out);
    return out;
}

JsonValue JsonValue::parse(const std::string& text) {
    return JsonParser(text).parse();
}

}

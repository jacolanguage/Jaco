#pragma once

#include <map>
#include <string>
#include <vector>

namespace Jaco {

// Minimal JSON value used by the language server (parsing requests and
// writing responses). Objects keep insertion order so responses read nicely.
class JsonValue {
public:
    enum class Kind { Null, Bool, Number, String, Array, Object };

    JsonValue() = default;

    static JsonValue boolean(bool value);
    static JsonValue integer(long long value);
    static JsonValue number(double value);
    static JsonValue string(const std::string& value);
    static JsonValue array();
    static JsonValue object();

    Kind kind() const { return kind_value; }
    bool is_null() const { return kind_value == Kind::Null; }
    bool as_bool() const { return bool_data; }
    long long as_integer() const { return static_cast<long long>(number_data); }
    double as_number() const { return number_data; }
    const std::string& as_string() const { return string_data; }
    const std::vector<JsonValue>& items() const { return array_data; }
    std::vector<JsonValue>& items() { return array_data; }

    bool has(const std::string& key) const;
    const JsonValue& at(const std::string& key) const;
    JsonValue& set(const std::string& key, JsonValue value);
    void push(JsonValue value);
    const std::vector<std::pair<std::string, JsonValue>>& fields() const { return object_data; }

    std::string dump() const;
    static JsonValue parse(const std::string& text);

private:
    Kind kind_value = Kind::Null;
    bool bool_data = false;
    double number_data = 0;
    std::string string_data;
    std::vector<JsonValue> array_data;
    std::vector<std::pair<std::string, JsonValue>> object_data;
};

std::string json_escape(const std::string& text);

}

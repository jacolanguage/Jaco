#pragma once

#include <map>
#include <string>
#include <vector>

namespace Jaco {

// A parsed TOML document. Only the subset a project manifest needs is
// supported: comments, [tables] (nested with dots), key = value pairs with
// basic/literal strings, integers, booleans, arrays and inline tables.
struct TomlValue {
    enum class Kind { String, Integer, Boolean, Array, Table };

    Kind kind = Kind::String;
    std::string string_data;
    long long int_data = 0;
    bool bool_data = false;
    std::vector<TomlValue> array_data;
    std::map<std::string, TomlValue> table_data;

    bool is_string() const { return kind == Kind::String; }
    bool is_table() const { return kind == Kind::Table; }
    bool is_array() const { return kind == Kind::Array; }
    // null when missing or when this is not a table
    const TomlValue* find(const std::string& key) const;
    const std::string& as_string() const { return string_data; }
    const std::vector<TomlValue>& items() const { return array_data; }
    const std::map<std::string, TomlValue>& fields() const { return table_data; }
};

TomlValue parse_toml(const std::string& text);

}

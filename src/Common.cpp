#include "jaco/Common.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>

namespace Jaco {

std::string TypeRef::to_string() const {
    if (is_function) {
        std::string out = "fn(";
        for (size_t index = 0; index < parameters.size(); index++) {
            if (index > 0) {
                out += ", ";
            }
            out += parameters[index].to_string();
        }
        out += ")";
        if (result_type) {
            out += " -> " + result_type->to_string();
        }
        return out;
    }
    std::string result = name;
    if (!arguments.empty()) {
        result += "<";
        for (size_t index = 0; index < arguments.size(); index++) {
            if (index > 0) {
                result += ", ";
            }
            result += arguments[index].to_string();
        }
        result += ">";
    }
    for (int index = 0; index < pointer_depth; index++) {
        result += "*";
    }
    if (is_reference) {
        result += "&";
    }
    if (is_array) {
        result += "[]";
    }
    return result;
}

std::string read_text_file(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        throw CompileError("cannot read file: " + path);
    }
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

void write_text_file(const std::string& path, const std::string& text) {
    std::filesystem::path target(path);
    if (target.has_parent_path()) {
        std::filesystem::create_directories(target.parent_path());
    }
    std::ofstream stream(path, std::ios::binary);
    if (!stream) {
        throw CompileError("cannot write file: " + path);
    }
    stream << text;
}

std::string join_path(const std::string& left, const std::string& right) {
    std::filesystem::path result(left);
    result /= right;
    return result.string();
}

std::string directory_of(const std::string& path) {
    std::filesystem::path target(path);
    auto parent = target.parent_path();
    return parent.empty() ? std::string(".") : parent.string();
}

std::string file_stem(const std::string& path) {
    return std::filesystem::path(path).stem().string();
}

int type_size(const TypeRef& type) {
    if (type.pointer_depth > 0 || type.is_array) {
        return 8;
    }
    const std::string& name = type.name;
    if (name == "i8" || name == "u8" || name == "bool" || name == "i1" || name == "u1" || name == "char") return 1;
    if (name == "i16" || name == "u16" || name == "f16") return 2;
    if (name == "i32" || name == "u32" || name == "f32") return 4;
    if (name == "i64" || name == "u64" || name == "f64") return 8;
    if (name == "i128" || name == "u128") return 16;
    return 8;
}

}

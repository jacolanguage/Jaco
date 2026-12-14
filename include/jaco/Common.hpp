#pragma once

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace Jaco {

class CompileError : public std::runtime_error {
public:
    explicit CompileError(const std::string& message) : std::runtime_error(message) {}
};

class RuntimeError : public std::runtime_error {
public:
    explicit RuntimeError(const std::string& message) : std::runtime_error(message) {}
    // filled in by the VM when the error unwinds out of an instruction
    int line = 0;
    std::string trace;
};

struct TypeRef {
    std::string name;
    std::vector<TypeRef> arguments;
    int pointer_depth = 0;
    bool is_array = false;

    std::string to_string() const;
};

std::string read_text_file(const std::string& path);
void write_text_file(const std::string& path, const std::string& text);
std::string join_path(const std::string& left, const std::string& right);
std::string directory_of(const std::string& path);
std::string file_stem(const std::string& path);
int type_size(const TypeRef& type);

}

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

// Several independent compile errors collected in one pass. `what()` is the
// first message so existing single-error handlers keep working.
class CompileErrors : public CompileError {
public:
    explicit CompileErrors(std::vector<std::string> messages)
        : CompileError(messages.empty() ? "compile failed" : messages.front()),
          error_messages(std::move(messages)) {}
    const std::vector<std::string>& messages() const { return error_messages; }

private:
    std::vector<std::string> error_messages;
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
    // `T&`: a parameter (or local) that refers to the caller's variable
    bool is_reference = false;
    // `fn(i64, f64) -> bool`: parameters and result, with no name of its own
    bool is_function = false;
    std::vector<TypeRef> parameters;
    std::shared_ptr<TypeRef> result_type;

    std::string to_string() const;
};

std::string read_text_file(const std::string& path);
void write_text_file(const std::string& path, const std::string& text);
std::string join_path(const std::string& left, const std::string& right);
std::string directory_of(const std::string& path);
std::string file_stem(const std::string& path);
int type_size(const TypeRef& type);

}

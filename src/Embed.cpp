#include "jaco/Embed.hpp"

#include <memory>
#include <string>
#include <vector>

#include "jaco/BytecodeIO.hpp"
#include "jaco/Compiler.hpp"
#include "jaco/Parser.hpp"
#include "jaco/Project.hpp"
#include "jaco/Vm.hpp"

struct JacoVmHandle {
    std::unique_ptr<Jaco::Vm> machine;
    int last_exit_code = 0;
    std::string last_error;
};

namespace {

std::vector<std::string> collect_arguments(int argc, char** argv) {
    std::vector<std::string> arguments;
    for (int index = 0; index < argc; index++) {
        arguments.push_back(argv && argv[index] ? argv[index] : "");
    }
    return arguments;
}

int run_chunk(JacoVmHandle* handle, const Jaco::Chunk& chunk, int argc, char** argv) {
    try {
        handle->machine = std::make_unique<Jaco::Vm>();
        handle->last_error.clear();
        handle->last_exit_code = handle->machine->run(chunk, collect_arguments(argc, argv));
        return handle->last_exit_code;
    } catch (const std::exception& error) {
        handle->last_error = error.what();
        handle->last_exit_code = -1;
        return -1;
    }
}

}

extern "C" {

JacoVmHandle* jaco_vm_create(void) {
    return new JacoVmHandle();
}

void jaco_vm_destroy(JacoVmHandle* handle) {
    delete handle;
}

int jaco_vm_run_source(JacoVmHandle* handle, const char* source, const char* name, int argc, char** argv) {
    if (!handle) {
        return -1;
    }
    try {
        std::string text = source ? source : "";
        (void)name;
        Jaco::NodePtr program = Jaco::parse_source(text);
        Jaco::Chunk chunk = Jaco::compile_source(program);
        return run_chunk(handle, chunk, argc, argv);
    } catch (const std::exception& error) {
        handle->last_error = error.what();
        handle->last_exit_code = -1;
        return -1;
    }
}

int jaco_vm_run_file(JacoVmHandle* handle, const char* path, int argc, char** argv) {
    if (!handle || !path) {
        return -1;
    }
    try {
        std::string file_path = path;
        std::vector<std::string> sources = {Jaco::directory_of(file_path), "."};
        Jaco::NodePtr program = Jaco::load_program(file_path, sources);
        Jaco::Chunk chunk = Jaco::compile_source(program);
        return run_chunk(handle, chunk, argc, argv);
    } catch (const std::exception& error) {
        handle->last_error = error.what();
        handle->last_exit_code = -1;
        return -1;
    }
}

int jaco_vm_run_bytecode_file(JacoVmHandle* handle, const char* path, int argc, char** argv) {
    if (!handle || !path) {
        return -1;
    }
    try {
        Jaco::Chunk chunk = Jaco::load_chunk(path);
        return run_chunk(handle, chunk, argc, argv);
    } catch (const std::exception& error) {
        handle->last_error = error.what();
        handle->last_exit_code = -1;
        return -1;
    }
}

int jaco_vm_last_exit_code(const JacoVmHandle* handle) {
    return handle ? handle->last_exit_code : -1;
}

const char* jaco_vm_last_error(const JacoVmHandle* handle) {
    if (!handle || handle->last_error.empty()) {
        return "";
    }
    return handle->last_error.c_str();
}

}

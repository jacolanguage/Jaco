#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "jaco/AsmBackend.hpp"
#include "jaco/BytecodeIO.hpp"
#include "jaco/Compiler.hpp"
#include "jaco/Diagnostics.hpp"
#include "jaco/LlvmBackend.hpp"
#include "jaco/Lsp.hpp"
#include "jaco/Parser.hpp"
#include "jaco/Project.hpp"
#include "jaco/Vm.hpp"

namespace Jaco {

namespace {

std::string executable_directory;
std::string active_source_path;

void print_usage() {
    std::cout <<
        "Jaco 0.1.0 - a lenient systems language with a bytecode VM\n"
        "\n"
        "usage:\n"
        "  jaco <file.ja> [args...]           run on the bytecode VM\n"
        "  jaco <file.ja> -o app.exe -O3      compile to a native executable\n"
        "  jaco <file.ja> -o app.jbc          save bytecode\n"
        "  jaco <file.ja> --emit-asm          emit x86-64 assembly\n"
        "  jaco run <file.ja> [flags]         same as above\n"
        "  jaco runbc <file.jbc> [args...]    run saved bytecode\n"
        "  jaco compile <file.ja> [-o out.jbc] [--disasm] [-O2]\n"
        "  jaco disasm <file.ja|file.jbc>     print a bytecode listing\n"
        "  jaco check <file.ja>              parse, resolve and compile only\n"
        "  jaco asm <file.ja> [-o out.asm]    emit native x86-64 assembly\n"
        "  jaco tokens <file.ja>             dump the token stream (colored)\n"
        "  jaco ast <file.ja>                dump the AST (colored)\n"
        "  jaco build [Project.japroj] [--backend vm|asm|llvm] [--run] [-- args...]\n"
        "  jaco lsp                          run the language server (stdio)\n"
        "  jaco init [directory]             create Project.japroj + src/Main.ja\n"
        "  jaco version\n"
        "\n"
        "flags: -o <path>  -O0..-O3  --backend vm|asm|llvm  --emit-asm  --emit-bytecode  --run\n";
}

std::vector<std::string> tail(const std::vector<std::string>& args, size_t start) {
    std::vector<std::string> result;
    for (size_t index = start; index < args.size(); index++) {
        result.push_back(args[index]);
    }
    if (!result.empty() && result[0] == "--") {
        result.erase(result.begin());
    }
    return result;
}

Chunk compile_file(const std::string& path, int optimization = 0, const std::vector<std::string>& extra_sources = {}) {
    active_source_path = path;
    std::vector<std::string> sources = {directory_of(path), "."};
    if (!executable_directory.empty()) {
        sources.push_back(executable_directory);
    }
    sources.insert(sources.end(), extra_sources.begin(), extra_sources.end());
    NodePtr program = load_program(path, sources);
    return compile_source(program, optimization);
}

int run_chunk(const Chunk& compiled, const std::vector<std::string>& arguments) {
    Vm machine;
    return machine.run(compiled, arguments);
}

std::string find_on_path(const std::string& program) {
    const char* path_environment = std::getenv("PATH");
    if (!path_environment) {
        return "";
    }
    std::string paths = path_environment;
    char separator = ':';
#ifdef _WIN32
    separator = ';';
#endif
    std::vector<std::string> names = {program};
#ifdef _WIN32
    names.push_back(program + ".exe");
#endif
    size_t start = 0;
    while (start <= paths.size()) {
        size_t end = paths.find(separator, start);
        std::string directory = paths.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!directory.empty()) {
            for (const std::string& name : names) {
                std::string candidate = join_path(directory, name);
                if (std::filesystem::exists(candidate)) {
                    return candidate;
                }
            }
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    return "";
}

// An embedded executable is jaco.exe with a bytecode payload appended:
//   [jaco executable][payload][i64 payload length][8 byte magic]
// Running it executes the payload on the VM, so it supports the whole
// language instead of the native backend subset.
const char embedded_magic[8] = {'J', 'A', 'C', 'O', 'E', 'M', 'B', '1'};
const std::streamoff embedded_footer_size = 16;

std::string executable_path;

std::string find_executable_file() {
    std::error_code error;
    if (!executable_path.empty() && std::filesystem::exists(executable_path, error)) {
        return std::filesystem::absolute(executable_path).string();
    }
    return find_on_path("jaco");
}

std::string read_binary_file(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        throw CompileError("cannot read file: " + path);
    }
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

int run_embedded_payload(int argument_count, char** argument_values) {
    std::string self = find_executable_file();
    if (self.empty()) {
        return -1;
    }
    std::ifstream stream(self, std::ios::binary);
    if (!stream) {
        return -1;
    }
    stream.seekg(0, std::ios::end);
    std::streamoff size = stream.tellg();
    if (size < embedded_footer_size) {
        return -1;
    }
    stream.seekg(size - embedded_footer_size);
    long long payload_length = 0;
    char magic[8] = {};
    stream.read(reinterpret_cast<char*>(&payload_length), sizeof payload_length);
    stream.read(magic, sizeof magic);
    if (!stream || std::string(magic, sizeof magic) != std::string(embedded_magic, sizeof embedded_magic)) {
        return -1;
    }
    std::streamoff payload_start = size - embedded_footer_size - payload_length;
    if (payload_start < 0) {
        return -1;
    }
    stream.seekg(payload_start);
    std::string payload(static_cast<size_t>(payload_length), '\0');
    stream.read(&payload[0], payload_length);
    if (!stream) {
        return -1;
    }
    Chunk program = chunk_from_bytes(payload);
    std::vector<std::string> arguments;
    for (int index = 0; index < argument_count; index++) {
        arguments.push_back(argument_values[index] ? argument_values[index] : "");
    }
    return run_chunk(program, arguments);
}

void write_embedded_executable(const Chunk& program, const std::string& output) {
    std::string self = find_executable_file();
    if (self.empty()) {
        throw CompileError("cannot locate the jaco executable to embed");
    }
    std::string executable = read_binary_file(self);
    std::string payload = chunk_to_bytes(program);
    std::ofstream stream(output, std::ios::binary);
    if (!stream) {
        throw CompileError("cannot write executable: " + output);
    }
    stream.write(executable.data(), static_cast<std::streamsize>(executable.size()));
    stream.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    long long payload_length = static_cast<long long>(payload.size());
    stream.write(reinterpret_cast<const char*>(&payload_length), sizeof payload_length);
    stream.write(embedded_magic, sizeof embedded_magic);
}

int command_run(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "jaco: run needs a .ja file\n";
        return 1;
    }
    std::string path;
    std::string output;
    std::string backend;
    std::string error;
    int optimization = 0;
    bool emit_asm = false;
    bool emit_bytecode = false;
    bool run_after = false;
    std::vector<std::string> program_args;
    for (size_t index = 0; index < args.size(); index++) {
        const std::string& arg = args[index];
        if (arg == "-o" && index + 1 < args.size()) {
            output = args[++index];
        } else if (arg == "--backend" && index + 1 < args.size()) {
            backend = args[++index];
        } else if (arg == "--emit-asm") {
            emit_asm = true;
        } else if (arg == "--emit-bytecode") {
            emit_bytecode = true;
        } else if (arg == "--run") {
            run_after = true;
        } else if (arg.size() >= 2 && arg[0] == '-' && arg[1] == 'O') {
            std::string level = arg.substr(2);
            optimization = level.empty() ? 2 : std::atoi(level.c_str());
        } else if (arg == "--") {
            for (size_t rest = index + 1; rest < args.size(); rest++) {
                program_args.push_back(args[rest]);
            }
            break;
        } else if (path.empty()) {
            path = arg;
        } else {
            program_args.push_back(arg);
        }
    }
    if (path.empty()) {
        std::cerr << "jaco: run needs a .ja file\n";
        return 1;
    }
    Chunk compiled = compile_file(path, optimization);
    std::string stem = file_stem(path);
    bool wants_output = !output.empty() || emit_asm || emit_bytecode || !backend.empty();
    if (!wants_output) {
        std::vector<std::string> full_arguments = {path};
        full_arguments.insert(full_arguments.end(), program_args.begin(), program_args.end());
        return run_chunk(compiled, full_arguments);
    }

    std::string chosen = backend;
    if (chosen.empty()) {
        bool is_exe = !output.empty() && output.size() >= 4 && output.substr(output.size() - 4) == ".exe";
        if (emit_bytecode || is_exe ||
            (!output.empty() && output.size() >= 4 && output.substr(output.size() - 4) == ".jbc")) {
            chosen = "vm";
        } else {
            chosen = "asm";
        }
    }

    if (chosen == "vm") {
        std::string target = output.empty() ? join_path("build", stem + ".jbc") : output;
        bool is_exe = target.size() >= 4 && target.substr(target.size() - 4) == ".exe";
        if (is_exe) {
            write_embedded_executable(compiled, target);
            std::cout << "executable: " << target << "\n";
            if (run_after) {
                std::string run_command = "\"" + target + "\"";
                for (const std::string& program_arg : program_args) {
                    run_command += " \"" + program_arg + "\"";
                }
                return std::system(run_command.c_str());
            }
            return 0;
        }
        save_chunk(compiled, target);
        std::cout << "bytecode: " << target << "\n";
        if (run_after) {
            std::vector<std::string> full_arguments = {path};
            full_arguments.insert(full_arguments.end(), program_args.begin(), program_args.end());
            return run_chunk(compiled, full_arguments);
        }
        return 0;
    }

    if (chosen == "asm") {
        std::string asm_path;
        if (output.empty()) {
            asm_path = join_path("build", stem + ".asm");
        } else if (output.size() >= 4 && output.substr(output.size() - 4) == ".asm") {
            asm_path = output;
        } else if (output.size() >= 4 && output.substr(output.size() - 4) == ".exe") {
            asm_path = output.substr(0, output.size() - 4) + ".asm";
        } else {
            asm_path = output + ".asm";
        }
        if (!emit_native_assembly(compiled, asm_path, error)) {
            std::cerr << "jaco: " << error << "\n";
            return 1;
        }
        std::cout << "assembly: " << asm_path << "\n";
        if (output.empty() || (output.size() >= 4 && output.substr(output.size() - 4) == ".asm")) {
            return 0;
        }
        std::string exe_path = output;
        std::string c_compiler = find_on_path("clang");
        if (c_compiler.empty()) c_compiler = find_on_path("gcc");
        if (c_compiler.empty()) c_compiler = find_on_path("cc");
        if (c_compiler.empty()) {
            std::cerr << "jaco: no C compiler found to assemble/link the native output\n";
            return 1;
        }
        std::string compiler_name = std::filesystem::path(c_compiler).filename().string();
        std::vector<std::string> link_libraries;
        std::vector<std::string> runtime_libraries;
        {
            std::ifstream stream(asm_path);
            std::string line;
            auto trim_text = [](std::string text) {
                size_t start = text.find_first_not_of(" \t\r\n");
                size_t end = text.find_last_not_of(" \t\r\n");
                if (start == std::string::npos) return std::string();
                return text.substr(start, end - start + 1);
            };
            while (std::getline(stream, line)) {
                if (line.rfind("# jaco-link:", 0) == 0) {
                    link_libraries.push_back(trim_text(line.substr(12)));
                } else if (line.rfind("# jaco-runtime:", 0) == 0) {
                    runtime_libraries.push_back(trim_text(line.substr(15)));
                }
            }
        }
        std::string command = compiler_name + " \"" + asm_path + "\" -o \"" + exe_path + "\"";
        for (const std::string& library : link_libraries) {
            command += " \"" + library + "\"";
        }
        if (std::system(command.c_str()) != 0) {
            std::cerr << "jaco: assembling/linking failed\n";
            return 1;
        }
        std::filesystem::path exe_directory = std::filesystem::path(exe_path).parent_path();
        if (exe_directory.empty()) {
            exe_directory = ".";
        }
        for (const std::string& runtime_library : runtime_libraries) {
            if (std::filesystem::exists(runtime_library)) {
                std::filesystem::copy_file(
                    runtime_library,
                    exe_directory / std::filesystem::path(runtime_library).filename(),
                    std::filesystem::copy_options::overwrite_existing);
            }
        }
        std::cout << "executable: " << exe_path << "\n";
        if (run_after) {
            std::string run_command = "\"" + exe_path + "\"";
            for (const std::string& program_arg : program_args) {
                run_command += " \"" + program_arg + "\"";
            }
            return std::system(run_command.c_str());
        }
        return 0;
    }

    if (chosen == "llvm") {
        std::string target = output.empty() ? join_path("build", stem + ".o") : output;
        if (!emit_llvm_object(compiled, target, error)) {
            std::cerr << "jaco: " << error << "\n";
            return 1;
        }
        std::cout << "object: " << target << "\n";
        return 0;
    }

    std::cerr << "jaco: unknown backend '" << chosen << "' (use vm, asm or llvm)\n";
    return 1;
}

int command_run_bytecode(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "jaco: runbc needs a .jbc file\n";
        return 1;
    }
    std::string path = args[0];
    Chunk loaded = load_chunk(path);
    std::vector<std::string> full_arguments = {path};
    std::vector<std::string> program_args = tail(args, 1);
    full_arguments.insert(full_arguments.end(), program_args.begin(), program_args.end());
    return run_chunk(loaded, full_arguments);
}

int command_compile(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "jaco: compile needs a .ja file\n";
        return 1;
    }
    std::string path = args[0];
    std::string output = join_path("build", file_stem(path) + ".jbc");
    bool show_disassembly = false;
    int optimization = 0;
    for (size_t index = 1; index < args.size(); index++) {
        if (args[index] == "-o" && index + 1 < args.size()) {
            output = args[++index];
        } else if (args[index] == "--disasm") {
            show_disassembly = true;
        } else if (args[index].size() >= 2 && args[index][0] == '-' && args[index][1] == 'O') {
            optimization = std::atoi(args[index].substr(2).c_str());
        }
    }
    Chunk compiled = compile_file(path, optimization);
    save_chunk(compiled, output);
    std::cout << "bytecode: " << output << "\n";
    if (show_disassembly) {
        std::cout << disassemble_chunk(compiled);
    }
    return 0;
}

int command_disassemble(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "jaco: disasm needs a .ja or .jbc file\n";
        return 1;
    }
    std::string path = args[0];
    if (path.size() >= 4 && path.substr(path.size() - 4) == ".jbc") {
        std::cout << disassemble_chunk(load_chunk(path));
    } else {
        std::cout << disassemble_chunk(compile_file(path));
    }
    return 0;
}

int command_check(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "jaco: check needs a .ja file\n";
        return 1;
    }
    compile_file(args[0]);
    std::cout << "ok: " << args[0] << "\n";
    return 0;
}

int command_build(const std::vector<std::string>& args) {
    std::string manifest;
    std::string backend;
    bool run_after = false;
    std::vector<std::string> program_args;
    for (size_t index = 0; index < args.size(); index++) {
        if (args[index] == "--backend" && index + 1 < args.size()) {
            backend = args[++index];
        } else if (args[index] == "--run") {
            run_after = true;
        } else if (args[index] == "--") {
            program_args = tail(args, index + 1);
            break;
        } else if (manifest.empty()) {
            manifest = args[index];
        }
    }
    if (manifest.empty()) {
        if (std::filesystem::exists("Project.japroj")) {
            manifest = "Project.japroj";
        } else if (std::filesystem::exists("jaco.json")) {
            manifest = "jaco.json";
        } else {
            std::cerr << "jaco: no Project.japroj found (run `jaco init` first)\n";
            return 1;
        }
    }
    ProjectConfig config = load_project(manifest);
    std::vector<std::string> project_sources = config.sources;
    if (!executable_directory.empty()) {
        project_sources.push_back(executable_directory);
    }
    NodePtr program = load_program(config.main, project_sources);
    Chunk compiled = compile_source(program);
    std::filesystem::create_directories(config.output);
    std::string base = join_path(config.output, config.name);
    std::string chosen_backend = backend.empty() ? config.target : backend;

    if (chosen_backend == "vm") {
        std::string output = base + ".jbc";
        save_chunk(compiled, output);
        std::cout << "bytecode: " << output << "\n";
        if (run_after) {
            std::vector<std::string> full_arguments = {config.main};
            full_arguments.insert(full_arguments.end(), program_args.begin(), program_args.end());
            return run_chunk(compiled, full_arguments);
        }
        return 0;
    }
    if (chosen_backend == "asm") {
        std::string output = base + ".asm";
        std::string error;
        if (!emit_native_assembly(compiled, output, error)) {
            std::cerr << "jaco: " << error << "\n";
            return 1;
        }
        std::cout << "assembly: " << output << "\n";
        return 0;
    }
    if (chosen_backend == "llvm") {
        std::string output = base + ".o";
        std::string error;
        if (!emit_llvm_object(compiled, output, error)) {
            std::cerr << "jaco: " << error << "\n";
            return 1;
        }
        std::cout << "object: " << output << "\n";
        return 0;
    }
    std::cerr << "jaco: unknown backend '" << chosen_backend << "' (use vm, asm or llvm)\n";
    return 1;
}

int command_asm(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "jaco: asm needs a .ja file\n";
        return 1;
    }
    std::string path = args[0];
    std::string output = join_path("build", file_stem(path) + ".asm");
    for (size_t index = 1; index < args.size(); index++) {
        if (args[index] == "-o" && index + 1 < args.size()) {
            output = args[++index];
        }
    }
    Chunk compiled = compile_file(path);
    std::string error;
    if (!emit_native_assembly(compiled, output, error)) {
        std::cerr << "jaco: " << error << "\n";
        return 1;
    }
    std::cout << "assembly: " << output << "\n";
    return 0;
}

int command_init(const std::vector<std::string>& args) {
    std::string directory = args.empty() ? "." : args[0];
    std::filesystem::create_directories(directory);
    std::string manifest = join_path(directory, "Project.japroj");
    std::string main_file = join_path(join_path(directory, "src"), "Main.ja");
    if (std::filesystem::exists(manifest)) {
        std::cerr << "jaco: " << manifest << " already exists\n";
        return 1;
    }
    write_text_file(manifest,
                  "{\n"
                  "  \"name\": \"HelloWorld\",\n"
                  "  \"version\": \"0.1.0\",\n"
                  "  \"main\": \"src/Main.ja\",\n"
                  "  \"sources\": [\"src\"],\n"
                  "  \"output\": \"build\",\n"
                  "  \"target\": \"vm\"\n"
                  "}\n");
    write_text_file(main_file,
                  "import std/io\n"
                  "\n"
                  "fn main(i32 argc, i8** argv) -> i32 {\n"
                  "    io::println(\"Hello from Jaco!\")\n"
                  "    return 0\n"
                  "}\n");
    std::cout << "created " << manifest << "\n";
    std::cout << "created " << main_file << "\n";
    std::cout << "next: jaco build --run\n";
    return 0;
}

}

int run_cli_unchecked(int argument_count, char** argument_values) {
    enable_console_colors();
    std::vector<std::string> args;
    for (int index = 1; index < argument_count; index++) {
        args.push_back(argument_values[index]);
    }
    if (argument_count > 0 && argument_values[0]) {
        executable_directory = directory_of(argument_values[0]);
        executable_path = argument_values[0];
    }
    int embedded = run_embedded_payload(argument_count, argument_values);
    if (embedded >= 0) {
        return embedded;
    }
    if (args.empty()) {
        print_usage();
        return 0;
    }
    std::string command = args[0];
    std::vector<std::string> rest = tail(args, 1);
    if (command == "run") return command_run(rest);
    if (command == "runbc") return command_run_bytecode(rest);
    if (command == "build") return command_build(rest);
    if (command == "compile") return command_compile(rest);
    if (command == "disasm") return command_disassemble(rest);
    if (command == "check") return command_check(rest);
    if (command == "asm") return command_asm(rest);
    if (command == "lsp") return run_language_server();
    if (command == "tokens" && !rest.empty()) { dump_tokens(rest[0]); return 0; }
    if (command == "ast" && !rest.empty()) { dump_ast(rest[0]); return 0; }
    if (command == "init") return command_init(rest);
    if (command == "version" || command == "--version" || command == "-v") {
        std::cout << "jaco 0.1.0\n";
        return 0;
    }
    if (command == "help" || command == "--help" || command == "-h") {
        print_usage();
        return 0;
    }
    if (command.size() >= 4 && command.substr(command.size() - 4) == ".jbc") {
        return command_run_bytecode(args);
    }
    if (command.size() >= 3 && command.substr(command.size() - 3) == ".ja") {
        return command_run(args);
    }
    std::cerr << "jaco: unknown command '" << command << "'\n";
    print_usage();
    return 1;
}

int run_cli(int argument_count, char** argument_values) {
    try {
        return run_cli_unchecked(argument_count, argument_values);
    } catch (const CompileError& error) {
        report_error(active_source_path, error.what());
        return 1;
    } catch (const RuntimeError& error) {
        std::string message = error.what();
        if (error.line > 0) {
            message = "line " + std::to_string(error.line) + ": " + message;
        }
        report_error(active_source_path, message);
        if (!error.trace.empty()) {
            std::cerr << error.trace;
        }
        return 1;
    } catch (const std::exception& error) {
        std::cerr << styled("bold-red", "error") << ": " << error.what() << "\n";
        return 1;
    }
}

}

int main(int argument_count, char** argument_values) {
    return Jaco::run_cli(argument_count, argument_values);
}

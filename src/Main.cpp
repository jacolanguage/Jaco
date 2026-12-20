#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "jaco/BytecodeIO.hpp"
#include "jaco/Compiler.hpp"
#include "jaco/Diagnostics.hpp"
#include "jaco/Formatter.hpp"
#include "jaco/LlvmBackend.hpp"
#include "jaco/Lsp.hpp"
#include "jaco/Parser.hpp"
#include "jaco/Project.hpp"
#include "jaco/Toml.hpp"
#include "jaco/Vm.hpp"

namespace Jaco {

namespace {

std::string executable_directory;
std::string executable_path;
std::string active_source_path;

// A Jaco executable is either native machine code or a copy of the jaco
// binary with a VM payload appended: [exe][payload][length u64][magic].
// `jaco build` falls back to the second form when the native backend cannot
// compile a program, so a build never fails for a language feature the
// native subset does not cover.
const char embedded_magic[8] = {'J', 'A', 'C', 'O', 'E', 'M', 'B', '1'};

std::string find_on_path(const std::string& program);

std::string self_executable_path() {
    if (executable_path.empty()) {
        return "";
    }
    if (std::filesystem::path(executable_path).is_absolute()) {
        return executable_path;
    }
    std::string found = find_on_path(executable_path);
    if (found.empty()) {
        found = find_on_path(executable_path + ".exe");
    }
    return found.empty() ? executable_path : found;
}

// the bytecode appended to this executable, empty when there is none
std::string read_embedded_payload(const std::string& path) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) {
        return "";
    }
    std::streamsize size = stream.tellg();
    if (size < 16) {
        return "";
    }
    stream.seekg(size - 8);
    char magic[8] = {};
    stream.read(magic, sizeof magic);
    if (std::memcmp(magic, embedded_magic, sizeof magic) != 0) {
        return "";
    }
    uint64_t length = 0;
    stream.seekg(size - 16);
    stream.read(reinterpret_cast<char*>(&length), sizeof length);
    if (length == 0 || static_cast<uint64_t>(size) < length + 16) {
        return "";
    }
    stream.seekg(size - 16 - static_cast<std::streamsize>(length));
    std::string payload(static_cast<size_t>(length), '\0');
    stream.read(payload.data(), static_cast<std::streamsize>(length));
    return payload;
}

// kept for anyone who wants to embed the VM on purpose; builds no longer do it
[[maybe_unused]] int write_embedded_executable(const Chunk& program, const std::string& output_path) {
    std::string self = self_executable_path();
    if (self.empty() || !std::filesystem::exists(self)) {
        std::cerr << "jaco: cannot find my own executable to embed the VM\n";
        return 1;
    }
    std::string payload = chunk_to_bytes(program);
    std::filesystem::path parent = std::filesystem::path(output_path).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent);
    }
    std::filesystem::copy_file(self, output_path,
                              std::filesystem::copy_options::overwrite_existing);
    std::ofstream stream(output_path, std::ios::binary | std::ios::app);
    if (!stream) {
        std::cerr << "jaco: cannot write '" << output_path << "'\n";
        return 1;
    }
    stream.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    uint64_t length = payload.size();
    stream.write(reinterpret_cast<const char*>(&length), sizeof length);
    stream.write(embedded_magic, sizeof embedded_magic);
    std::cout << "executable: " << output_path << " (the VM is embedded)\n";
    return 0;
}

void print_usage() {
    std::cout <<
        "Jaco 0.1.0 - a lenient systems language with a bytecode VM\n"
        "\n"
        "usage:\n"
        "  jaco <file.ja> [args...]           run on the bytecode VM\n"
        "  jaco <file.ja> -o app.exe -O3      compile to a native executable\n"
        "  jaco <file.ja> -o app.jbc          save bytecode\n"
        "  jaco run <file.ja> [flags]         same as above\n"
        "  jaco runbc <file.jbc> [args...]    run saved bytecode\n"
        "  jaco compile <file.ja> [-o out.jbc] [--disasm] [-O2]\n"
        "  jaco disasm <file.ja|file.jbc>     print a bytecode listing\n"
        "  jaco check <file.ja>              parse, resolve and compile only\n"
        "  jaco tokens <file.ja>             dump the token stream (colored)\n"
        "  jaco ast <file.ja>                dump the AST (colored)\n"
        "  jaco build [jaco.toml] [--backend vm|llvm] [--run] [-- args...]\n"
        "  jaco fetch [jaco.toml]           fetch git dependencies into deps/\n"
        "  jaco add <name> --path <dir> | --git <url> [--tag t] [--branch b]\n"
        "  jaco publish [jaco.toml] [--git url] [--tag t] [--description d] [--dry-run]\n"
        "                                    write this package into the registry index\n"
        "  jaco test [manifest] [--dir <tests>]  run every test file\n"
        "  jaco install [manifest]            copy the built executable\n"
        "  jaco lsp                          run the language server (stdio)\n"
        "  jaco init [directory] [--shared|--static]  create a project (a library with --shared/--static)\n"
        "  jaco version\n"
        "\n"
        "flags: -o <path>  -O0..-O3  --backend vm|llvm  --emit-bytecode  --run  --json\n"
        "       -D<name>[=<value>]  define a preprocessor macro (before --)\n";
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

Chunk compile_with_warnings(const NodePtr& program, int optimization = 0) {
    std::vector<std::string> warnings;
    Chunk compiled = compile_source(program, optimization, &warnings);
    for (const std::string& warning : warnings) {
        report_warning(active_source_path, warning);
    }
    return compiled;
}

Chunk compile_file(const std::string& path, int optimization = 0, const std::vector<std::string>& extra_sources = {}) {
    active_source_path = path;
    std::vector<std::string> sources = {directory_of(path), "."};
    if (!executable_directory.empty()) {
        sources.push_back(executable_directory);
    }
    sources.insert(sources.end(), extra_sources.begin(), extra_sources.end());
    NodePtr program = load_program(path, sources);
    return compile_with_warnings(program, optimization);
}

int run_chunk(const Chunk& compiled, const std::vector<std::string>& arguments) {
    Vm machine;
    return machine.run(compiled, arguments);
}

std::string capture_command(const std::string& command) {
    std::string result;
#ifdef _WIN32
    FILE* pipe = _popen(command.c_str(), "r");
#else
    FILE* pipe = popen(command.c_str(), "r");
#endif
    if (!pipe) {
        return result;
    }
    char buffer[256];
    while (std::fgets(buffer, sizeof buffer, pipe)) {
        result += buffer;
    }
#ifdef _WIN32
    _pclose(pipe);
#else
    pclose(pipe);
#endif
    return result;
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

// The CRT flags a native link wants on this toolchain (empty when the
// platform defaults are fine).
std::string native_crt_flags(const std::string& c_compiler) {
#ifdef _WIN32
    // an MSVC-based toolchain links the static CRT by default, which is
    // most of a small executable's size; prefer the system's dynamic CRT
    if (capture_command("\"" + c_compiler + "\" -dumpmachine").find("-msvc") != std::string::npos) {
        return " -Xlinker /NODEFAULTLIB:libcmt -Xlinker /DEFAULTLIB:msvcrt"
               " -Xlinker /DEFAULTLIB:legacy_stdio_definitions";
    }
    return "";
#else
    // math functions (pow, sin, ...) live in libm on Unix systems
    return " -lm";
#endif
}

// The packaged libraries for this platform: dist/bin/<platform>/libs (import
// and static libraries) and dlls (shared libraries). Empty outside a package.
std::vector<std::string> installation_library_directories() {
    std::vector<std::string> result;
    if (executable_directory.empty()) {
        return result;
    }
#ifdef _WIN32
    const char* platform_name = "win";
#elif defined(__APPLE__)
    const char* platform_name = "darwin";
#else
    const char* platform_name = "linux";
#endif
    std::string base = join_path(join_path(executable_directory, "bin"), platform_name);
    for (const char* part : {"libs", "dlls"}) {
        std::string directory = join_path(base, part);
        if (std::filesystem::is_directory(directory)) {
            result.push_back(directory);
        }
    }
    return result;
}

// The linker's libraries: real files by path, bare names (a system import
// library such as user32.lib) handed to the linker's own search.
std::string library_link_arguments(const std::vector<std::string>& libraries) {
    std::string command;
    for (const std::string& library : libraries) {
        if (std::filesystem::exists(library)) {
            command += " \"" + library + "\"";
            continue;
        }
#ifdef _WIN32
        command += " -Xlinker \"" + library + "\"";
#else
        if (!library.empty() && library[0] == '-') {
            command += " " + library;
        } else {
            command += " -l" + library;
        }
#endif
    }
    return command;
}

// Links a native object into an executable, copies the runtime libraries next
// to it and optionally runs it. Shared by `jaco run` and `jaco build`.
int link_native_output(const std::string& object_path, const std::string& exe_path,
                       const NativeLinkInfo& link_info, bool run_after,
                       const std::vector<std::string>& program_args, bool announce = true) {
    std::string c_compiler = find_on_path("clang");
    if (c_compiler.empty()) c_compiler = find_on_path("gcc");
    if (c_compiler.empty()) c_compiler = find_on_path("cc");
    if (c_compiler.empty()) {
        std::cerr << "jaco: no C compiler found to link the LLVM output\n";
        return 1;
    }
    std::string compiler_name = std::filesystem::path(c_compiler).filename().string();
    std::string command = compiler_name + " \"" + object_path + "\" -o \"" + exe_path + "\"";
    command += library_link_arguments(link_info.link_libraries);
    command += native_crt_flags(c_compiler);
#ifndef _WIN32
    if (!link_info.runtime_libraries.empty()) {
#ifdef __linux__
        // shared libraries copied next to the executable are found there
        command += " -Wl,-rpath,'$ORIGIN'";
#endif
    }
#endif
    if (std::system(command.c_str()) != 0) {
        std::cerr << "jaco: linking failed\n";
        return 1;
    }
    std::filesystem::path exe_directory = std::filesystem::path(exe_path).parent_path();
    if (exe_directory.empty()) {
        exe_directory = ".";
    }
    for (const std::string& runtime_library : link_info.runtime_libraries) {
        if (std::filesystem::exists(runtime_library)) {
            std::filesystem::copy_file(
                runtime_library,
                exe_directory / std::filesystem::path(runtime_library).filename(),
                std::filesystem::copy_options::overwrite_existing);
        }
    }
    if (announce && !run_after) {
        std::cout << "executable: " << exe_path << "\n";
    }
    if (run_after) {
        std::string run_target = exe_path;
#ifdef _WIN32
        std::replace(run_target.begin(), run_target.end(), '/', '\\');
#endif
        std::string run_command = "\"" + run_target + "\"";
        for (const std::string& program_arg : program_args) {
            run_command += " \"" + program_arg + "\"";
        }
        return std::system(run_command.c_str());
    }
    return 0;
}

// The artifacts of a library project: a static archive, or a shared library
// (and on Windows its import library).
struct LibraryArtifacts {
    std::string library;
    std::string import_library;
};

LibraryArtifacts library_artifacts(const ProjectConfig& config, const std::string& bin_dir) {
    LibraryArtifacts result;
    bool shared = config.kind == "shared";
#ifdef _WIN32
    if (shared) {
        result.library = join_path(bin_dir, config.name + ".dll");
        result.import_library = join_path(bin_dir, config.name + ".lib");
    } else {
        result.library = join_path(bin_dir, config.name + ".lib");
    }
#elif defined(__APPLE__)
    result.library = join_path(
        bin_dir, shared ? "lib" + config.name + ".dylib" : "lib" + config.name + ".a");
#else
    result.library = join_path(
        bin_dir, shared ? "lib" + config.name + ".so" : "lib" + config.name + ".a");
#endif
    return result;
}

// Builds the library artifact of a library project from its object file.
int link_library_output(const std::string& object_path, const std::string& bin_dir,
                        const ProjectConfig& config, const NativeLinkInfo& link_info) {
    std::filesystem::create_directories(bin_dir);
    LibraryArtifacts artifacts = library_artifacts(config, bin_dir);
    bool shared = config.kind == "shared";
    if (!shared) {
        std::string archiver = find_on_path("llvm-ar");
        if (archiver.empty()) archiver = find_on_path("ar");
        if (archiver.empty()) {
            std::cerr << "jaco: no archiver found (llvm-ar or ar)\n";
            return 1;
        }
        std::string archiver_name = std::filesystem::path(archiver).filename().string();
        // ar replaces members but never drops the old ones: start fresh so a
        // former import library cannot leak into the archive
        std::error_code ignored;
        std::filesystem::remove(artifacts.library, ignored);
        std::string command = archiver_name + " rcs \"" + artifacts.library + "\" \"" +
                              object_path + "\"";
        if (std::system(command.c_str()) != 0) {
            std::cerr << "jaco: archiving failed\n";
            return 1;
        }
        std::cout << "static library: " << artifacts.library << "\n";
        return 0;
    }
    std::string c_compiler = find_on_path("clang");
    if (c_compiler.empty()) c_compiler = find_on_path("gcc");
    if (c_compiler.empty()) c_compiler = find_on_path("cc");
    if (c_compiler.empty()) {
        std::cerr << "jaco: no C compiler found to link the library\n";
        return 1;
    }
    std::string compiler_name = std::filesystem::path(c_compiler).filename().string();
    std::string command = compiler_name + " -shared \"" + object_path + "\" -o \"" +
                          artifacts.library + "\"";
#ifdef _WIN32
    bool msvc = capture_command("\"" + c_compiler + "\" -dumpmachine").find("-msvc") !=
        std::string::npos;
    if (msvc) {
        command += " -Xlinker \"/IMPLIB:" + artifacts.import_library + "\"";
    } else {
        command += " \"-Wl,--out-implib," + artifacts.import_library + "\"";
    }
#endif
    command += library_link_arguments(link_info.link_libraries);
    command += native_crt_flags(c_compiler);
    if (std::system(command.c_str()) != 0) {
        std::cerr << "jaco: linking the shared library failed\n";
        return 1;
    }
    // the libraries it needs at run time sit next to it
    std::filesystem::path library_directory = std::filesystem::path(artifacts.library).parent_path();
    if (library_directory.empty()) {
        library_directory = ".";
    }
    for (const std::string& runtime_library : link_info.runtime_libraries) {
        if (std::filesystem::exists(runtime_library)) {
            std::filesystem::copy_file(
                runtime_library,
                library_directory / std::filesystem::path(runtime_library).filename(),
                std::filesystem::copy_options::overwrite_existing);
        }
    }
    std::cout << "shared library: " << artifacts.library << "\n";
    if (!artifacts.import_library.empty()) {
        std::cout << "import library: " << artifacts.import_library << "\n";
    }
    return 0;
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
    bool optimization_given = false;
    bool emit_bytecode = false;
    bool run_after = false;
    std::vector<std::string> program_args;
    for (size_t index = 0; index < args.size(); index++) {
        const std::string& arg = args[index];
        if (arg == "-o" && index + 1 < args.size()) {
            output = args[++index];
        } else if (arg == "--backend" && index + 1 < args.size()) {
            backend = args[++index];
        } else if (arg == "--emit-bytecode") {
            emit_bytecode = true;
        } else if (arg == "--run") {
            run_after = true;
        } else if (arg.size() >= 2 && arg[0] == '-' && arg[1] == 'O') {
            std::string level = arg.substr(2);
            optimization = level.empty() ? 2 : std::atoi(level.c_str());
            optimization_given = true;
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
    bool wants_output = !output.empty() || emit_bytecode || !backend.empty();
    if (!wants_output) {
        std::vector<std::string> full_arguments = {path};
        full_arguments.insert(full_arguments.end(), program_args.begin(), program_args.end());
        return run_chunk(compiled, full_arguments);
    }

    std::string chosen = backend;
    if (chosen.empty()) {
        if (emit_bytecode || (!output.empty() && output.size() >= 4 && output.substr(output.size() - 4) == ".jbc")) {
            chosen = "vm";
        } else {
            chosen = "llvm";
        }
    }

    if (chosen == "vm") {
        std::string target = output.empty() ? join_path("build", stem + ".jbc") : output;
        save_chunk(compiled, target);
        if (!run_after) {
            std::cout << "bytecode: " << target << "\n";
        }
        if (run_after) {
            std::vector<std::string> full_arguments = {path};
            full_arguments.insert(full_arguments.end(), program_args.begin(), program_args.end());
            return run_chunk(compiled, full_arguments);
        }
        return 0;
    }

    if (chosen == "llvm") {
        std::string object_path;
        if (output.empty()) {
            object_path = join_path(join_path("build", "obj"), stem + ".obj");
        } else if (output.size() >= 4 && output.substr(output.size() - 4) == ".obj") {
            object_path = output;
        } else if (output.size() >= 4 && output.substr(output.size() - 4) == ".exe") {
            object_path = output.substr(0, output.size() - 4) + ".obj";
        } else {
            object_path = output + ".obj";
        }
        NativeLinkInfo link_info;
        // the native backend optimizes at O2 unless -O asks for something else
        int native_optimization = optimization_given ? optimization : 2;
        std::filesystem::path object_directory =
            std::filesystem::path(object_path).parent_path();
        if (!object_directory.empty()) {
            std::filesystem::create_directories(object_directory);
        }
        if (!emit_llvm_object(compiled, object_path, error, &link_info,
                              NativeOptions{native_optimization, false, false,
                                            installation_library_directories()})) {
            std::cerr << "jaco: " << error << "\n";
            return 1;
        }
        if (!run_after) {
            std::cout << "object: " << object_path << "\n";
        }
        if (output.empty() || (output.size() >= 4 && output.substr(output.size() - 4) == ".obj")) {
            return 0;
        }
        return link_native_output(object_path, output, link_info, run_after, program_args);
    }

    std::cerr << "jaco: unknown backend '" << chosen << "' (use vm or llvm)\n";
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

// runs a [hooks] command in the project directory
int run_hook(const std::string& command, const std::string& directory) {
    if (command.empty()) {
        return 0;
    }
    std::cout << "> " << command << "\n";
    std::cout.flush();
    std::filesystem::path previous = std::filesystem::current_path();
    std::error_code ignored;
    if (!directory.empty()) {
        std::filesystem::current_path(directory, ignored);
    }
    int code = std::system(command.c_str());
    std::filesystem::current_path(previous, ignored);
    if (code != 0) {
        std::cerr << "jaco: hook failed with exit code " << code << ": " << command << "\n";
    }
    return code;
}

// a stable fingerprint of the manifest and every source file: an edit rebuilds,
// nothing else does
std::string build_fingerprint(const std::string& manifest,
                              const std::vector<std::string>& directories,
                              const std::vector<std::string>& targets,
                              const std::string& optimization) {
    std::string text = read_text_file(manifest) + "|" + optimization;
    for (const auto& define : preprocessor_defines()) {
        text += "|D" + define.first + "=" + define.second;
    }
    for (const std::string& target : targets) {
        text += "|" + target;
    }
    for (const std::string& directory : directories) {
        if (!std::filesystem::is_directory(directory)) {
            continue;
        }
        std::error_code ignored;
        for (const auto& entry :
             std::filesystem::recursive_directory_iterator(directory, ignored)) {
            if (!entry.is_regular_file() || entry.path().extension() != ".ja") {
                continue;
            }
            text += "|" + entry.path().string() + ":" +
                std::to_string(entry.file_size()) + ":" +
                std::to_string(entry.last_write_time().time_since_epoch().count());
        }
    }
    unsigned long long hash = 1469598103934665603ull;
    for (unsigned char character : text) {
        hash ^= character;
        hash *= 1099511628211ull;
    }
    return std::to_string(hash);
}

// Build directories a workspace root hands to its members. A set (non-empty)
// path is resolved against the root directory so every member writes to the
// same place, like one shared target directory.
struct WorkspaceBuildDirectories {
    std::string directory;
    std::string output;
    std::string bin_output;
    std::string obj_output;
    std::string bc_output;
};

int command_build(const std::vector<std::string>& args,
                  const WorkspaceBuildDirectories* workspace_directories = nullptr) {
    std::string manifest;
    std::string backend;
    std::string profile_name;
    bool run_after = false;
    bool no_llvm = false;
    bool no_bytecode = false;
    bool force = false;
    std::vector<std::string> program_args;
    for (size_t index = 0; index < args.size(); index++) {
        if (args[index] == "--backend" && index + 1 < args.size()) {
            backend = args[++index];
        } else if (args[index] == "--run") {
            run_after = true;
        } else if (args[index] == "--profile" && index + 1 < args.size()) {
            profile_name = args[++index];
        } else if (args[index] == "--release") {
            profile_name = "release";
        } else if (args[index] == "--debug") {
            profile_name = "debug";
        } else if (args[index] == "--force" || args[index] == "-f") {
            force = true;
        } else if (args[index] == "--no_llvm" || args[index] == "--no-llvm") {
            no_llvm = true;
        } else if (args[index] == "--no_bytecode" || args[index] == "--no-bytecode") {
            no_bytecode = true;
        } else if (args[index] == "--") {
            program_args = tail(args, index + 1);
            break;
        } else if (manifest.empty()) {
            manifest = args[index];
        }
    }
    if (manifest.empty()) {
        if (std::filesystem::exists("jaco.toml")) {
            manifest = "jaco.toml";
        } else if (std::filesystem::exists("Project.japroj")) {
            manifest = "Project.japroj";
        } else if (std::filesystem::exists("jaco.json")) {
            manifest = "jaco.json";
        } else {
            std::cerr << "jaco: no jaco.toml found (run `jaco init` first)\n";
            return 1;
        }
    }
    ProjectConfig config = load_project(manifest);
    std::string project_directory = directory_of(manifest);
    if (workspace_directories) {
        // the workspace root's explicit build directories apply to every
        // member; they are relative to the root, not to the member
        auto resolve = [&](const std::string& path) {
            return std::filesystem::absolute(join_path(workspace_directories->directory, path))
                .lexically_normal().string();
        };
        if (!workspace_directories->output.empty()) {
            config.output = resolve(workspace_directories->output);
        }
        if (!workspace_directories->bin_output.empty()) {
            config.bin_output = resolve(workspace_directories->bin_output);
        }
        if (!workspace_directories->obj_output.empty()) {
            config.obj_output = resolve(workspace_directories->obj_output);
        }
        if (!workspace_directories->bc_output.empty()) {
            config.bc_output = resolve(workspace_directories->bc_output);
        }
    }
    // a library dependency builds this project again; a cycle or a repeated
    // path must not recurse forever
    static std::set<std::string> building_projects;
    std::string project_key =
        std::filesystem::absolute(manifest).lexically_normal().string();
    bool first_build = building_projects.insert(project_key).second;
    struct BuildingGuard {
        std::set<std::string>& projects;
        std::string key;
        bool added;
        ~BuildingGuard() {
            if (added) {
                projects.erase(key);
            }
        }
    } building_guard{building_projects, project_key, first_build};
    if (!first_build) {
        return 0;
    }
    const bool library = config.is_library();
    const bool shared_library = config.kind == "shared";
    // a workspace root builds every member first
    if (!config.workspace_members.empty()) {
        WorkspaceBuildDirectories member_directories;
        // absolute: the member build changes the working directory
        member_directories.directory =
            std::filesystem::absolute(project_directory).lexically_normal().string();
        if (config.output_set) member_directories.output = config.output;
        if (config.bin_output_set) member_directories.bin_output = config.bin_output;
        if (config.obj_output_set) member_directories.obj_output = config.obj_output;
        if (config.bc_output_set) member_directories.bc_output = config.bc_output;
        for (const std::string& member : config.workspace_members) {
            std::string member_manifest = join_path(member, "jaco.toml");
            if (!std::filesystem::exists(member_manifest)) {
                std::cerr << "jaco: workspace member '" << member << "' has no jaco.toml\n";
                return 1;
            }
            std::vector<std::string> member_args = {"jaco.toml"};
            if (!backend.empty()) {
                member_args.push_back("--backend");
                member_args.push_back(backend);
            }
            if (!profile_name.empty()) {
                member_args.push_back("--profile");
                member_args.push_back(profile_name);
            }
            if (run_after) member_args.push_back("--run");
            if (no_llvm) member_args.push_back("--no_llvm");
            if (no_bytecode) member_args.push_back("--no_bytecode");
            if (force) member_args.push_back("--force");
            std::filesystem::path previous = std::filesystem::current_path();
            std::error_code ignored;
            std::filesystem::current_path(member, ignored);
            int code = command_build(member_args, &member_directories);
            std::filesystem::current_path(previous, ignored);
            if (code != 0) {
                return code;
            }
        }
        // a workspace root with no program of its own is only its members
        if (!std::filesystem::exists(config.main)) {
            return 0;
        }
    }
    // a named profile overrides the package settings
    std::string optimization;
    if (!profile_name.empty()) {
        auto found = config.profiles.find(profile_name);
        if (found == config.profiles.end()) {
            std::cerr << "jaco: unknown profile '" << profile_name << "'\n";
            return 1;
        }
        const ProfileConfig& profile = found->second;
        if (!profile.targets.empty()) config.targets = profile.targets;
        if (!profile.bin_output.empty()) config.bin_output = profile.bin_output;
        if (!profile.obj_output.empty()) config.obj_output = profile.obj_output;
        if (!profile.bc_output.empty()) config.bc_output = profile.bc_output;
        optimization = profile.optimization;
    }
    std::vector<std::string> project_sources = config.sources;
    if (!executable_directory.empty()) {
        project_sources.push_back(executable_directory);
    }
    for (const std::string& source : dependency_sources(config, project_directory)) {
        project_sources.push_back(source);
    }
    // library dependencies are built first; their link and runtime artifacts
    // are attached to this project's executable
    std::vector<std::string> dependency_link_libraries;
    std::vector<std::string> dependency_runtime_libraries;
    for (const DependencyConfig& dependency : config.dependencies) {
        std::string root;
        if (!dependency.path.empty()) {
            root = dependency.path;
            if (!std::filesystem::path(root).is_absolute()) {
                root = join_path(project_directory, root);
            }
        } else if (!dependency.git.empty()) {
            root = join_path(join_path(project_directory, "deps"), dependency.name);
        } else {
            continue;   // a registry dependency has no local directory yet
        }
        std::string dependency_manifest = join_path(root, "jaco.toml");
        if (!std::filesystem::exists(dependency_manifest)) {
            continue;
        }
        ProjectConfig dependency_config = load_project(dependency_manifest);
        if (!dependency_config.is_library()) {
            continue;
        }
        std::vector<std::string> dependency_args = {"jaco.toml"};
        if (!profile_name.empty()) {
            dependency_args.push_back("--profile");
            dependency_args.push_back(profile_name);
        }
        if (force) {
            dependency_args.push_back("--force");
        }
        std::filesystem::path previous = std::filesystem::current_path();
        std::error_code ignored;
        std::filesystem::current_path(root, ignored);
        int code = command_build(dependency_args);
        std::filesystem::current_path(previous, ignored);
        if (code != 0) {
            return code;
        }
        std::string dependency_bin = dependency_config.bin_output.empty()
            ? join_path(dependency_config.output, "dist") : dependency_config.bin_output;
        LibraryArtifacts artifacts =
            library_artifacts(dependency_config, join_path(root, dependency_bin));
        dependency_link_libraries.push_back(
            artifacts.import_library.empty() ? artifacts.library : artifacts.import_library);
        if (dependency_config.kind == "shared") {
            dependency_runtime_libraries.push_back(artifacts.library);
        }
    }
    std::filesystem::create_directories(config.output);
    // each artifact has its own directory; old manifests only set `output`
    std::string bin_dir = config.bin_output.empty()
        ? join_path(config.output, "dist") : config.bin_output;
    std::string obj_dir = config.obj_output.empty()
        ? join_path(config.output, "obj") : config.obj_output;
    std::string bc_dir = config.bc_output.empty() ? config.output : config.bc_output;
    std::filesystem::create_directories(bin_dir);
    std::filesystem::create_directories(obj_dir);
    std::filesystem::create_directories(bc_dir);

    // what to build: --backend picks one, otherwise every listed target (or
    // the old single `target`); the --no_* flags remove one
    std::vector<std::string> targets = config.targets;
    if (!backend.empty()) {
        targets = {backend};
    } else if (targets.empty()) {
        targets = {config.target.empty() ? "vm" : config.target};
    }
    for (std::string& target : targets) {
        if (target == "vm") {
            target = "bytecode";
        }
    }
    auto drop_target = [&targets](const std::string& name) {
        targets.erase(std::remove(targets.begin(), targets.end(), name), targets.end());
    };
    if (no_llvm) {
        drop_target("llvm");
    }
    if (no_bytecode) {
        drop_target("bytecode");
    }
    if (targets.empty()) {
        std::cerr << "jaco: nothing to build (every target was disabled)\n";
        return 1;
    }

    // incremental: skip everything when the sources and settings are unchanged
    std::vector<std::string> fingerprint_dirs = config.sources;
    fingerprint_dirs.push_back(directory_of(config.main));
    for (const std::string& source : dependency_sources(config, project_directory)) {
        fingerprint_dirs.push_back(source);
    }
    std::string fingerprint = build_fingerprint(manifest, fingerprint_dirs, targets, optimization);
    std::string stamp_path = join_path(obj_dir, config.name + ".stamp");
    bool outputs_present = true;
    std::string executable_path;
    for (const std::string& target : targets) {
        if (target == "bytecode") {
            outputs_present = outputs_present &&
                std::filesystem::exists(join_path(bc_dir, config.name + ".jbc"));
        } else if (target == "llvm") {
            if (library) {
                LibraryArtifacts artifacts = library_artifacts(config, bin_dir);
                outputs_present = outputs_present &&
                    std::filesystem::exists(join_path(obj_dir, config.name + ".o")) &&
                    std::filesystem::exists(artifacts.library) &&
                    (artifacts.import_library.empty() ||
                     std::filesystem::exists(artifacts.import_library));
            } else {
#ifdef _WIN32
                executable_path = join_path(bin_dir, config.name + ".exe");
#else
                executable_path = join_path(bin_dir, config.name);
#endif
                outputs_present = outputs_present &&
                    std::filesystem::exists(join_path(obj_dir, config.name + ".o")) &&
                    std::filesystem::exists(executable_path);
            }
        }
    }
    bool up_to_date = !force && outputs_present &&
        std::filesystem::exists(stamp_path) && read_text_file(stamp_path) == fingerprint;
    if (up_to_date) {
        if (!run_after || library) {
            std::cout << "up to date: " << config.name << "\n";
            return 0;
        }
        if (!executable_path.empty()) {
            std::string run_target = executable_path;
#ifdef _WIN32
            std::replace(run_target.begin(), run_target.end(), '/', '\\');
#endif
            std::string run_command = "\"" + run_target + "\"";
            for (const std::string& argument : program_args) {
                run_command += " \"" + argument + "\"";
            }
            return std::system(run_command.c_str());
        }
        Chunk loaded = load_chunk(join_path(bc_dir, config.name + ".jbc"));
        std::vector<std::string> full_arguments = {config.main};
        full_arguments.insert(full_arguments.end(), program_args.begin(), program_args.end());
        return run_chunk(loaded, full_arguments);
    }

    if (run_hook(config.pre_build, project_directory) != 0) {
        return 1;
    }
    NodePtr program = load_program(config.main, project_sources);
    Chunk compiled = compile_with_warnings(program);

    std::string built_executable;
    for (const std::string& target : targets) {
        if (target == "bytecode") {
            std::string output = join_path(bc_dir, config.name + ".jbc");
            save_chunk(compiled, output);
            if (!run_after) {
                std::cout << "bytecode: " << output << "\n";
            }
            continue;
        }
        if (target == "llvm") {
            std::string output = join_path(obj_dir, config.name + ".o");
            std::string error;
            NativeLinkInfo link_info;
            int native_optimization = optimization.empty() ? 2 : std::atoi(optimization.c_str());
            if (!emit_llvm_object(compiled, output, error, &link_info,
                                  NativeOptions{native_optimization, library, shared_library,
                                                installation_library_directories()})) {
                std::cerr << "jaco: " << error << "\n";
                return 1;
            }
            // the backend reports the libraries the externs named; library
            // dependencies add theirs on top
            link_info.link_libraries.insert(link_info.link_libraries.end(),
                                            dependency_link_libraries.begin(),
                                            dependency_link_libraries.end());
            link_info.runtime_libraries.insert(link_info.runtime_libraries.end(),
                                               dependency_runtime_libraries.begin(),
                                               dependency_runtime_libraries.end());
            if (!run_after) {
                std::cout << "object: " << output << "\n";
            }
            if (library) {
                int code = link_library_output(output, bin_dir, config, link_info);
                if (code != 0) {
                    return code;
                }
                continue;
            }
#ifdef _WIN32
            std::string executable = join_path(bin_dir, config.name + ".exe");
#else
            std::string executable = join_path(bin_dir, config.name);
#endif
            int code = link_native_output(output, executable, link_info, false, program_args,
                                        !run_after);
            if (code != 0) {
                return code;
            }
            built_executable = executable;
            continue;
        }
        std::cerr << "jaco: unknown target '" << target
                  << "' (use llvm or bytecode)\n";
        return 1;
    }

    write_text_file(stamp_path, fingerprint);
    if (run_hook(config.post_build, project_directory) != 0) {
        return 1;
    }

    if (run_after && !library) {
        std::vector<std::string> full_arguments = {config.main};
        full_arguments.insert(full_arguments.end(), program_args.begin(), program_args.end());
        if (built_executable.empty()) {
            return run_chunk(compiled, full_arguments);
        }
        std::string run_target = built_executable;
#ifdef _WIN32
        // cmd.exe does not accept forward slashes in a program path
        std::replace(run_target.begin(), run_target.end(), '/', '\\');
#endif
        std::string run_command = "\"" + run_target + "\"";
        for (const std::string& argument : program_args) {
            run_command += " \"" + argument + "\"";
        }
        return std::system(run_command.c_str());
    }
    return 0;
}

std::string default_manifest() {
    if (std::filesystem::exists("jaco.toml")) {
        return "jaco.toml";
    }
    if (std::filesystem::exists("Project.japroj")) {
        return "Project.japroj";
    }
    if (std::filesystem::exists("jaco.json")) {
        return "jaco.json";
    }
    return "";
}

// runs every *.ja under the test directory; a test passes when it exits 0
int command_test(const std::vector<std::string>& args) {
    std::string manifest;
    std::string directory;
    for (size_t index = 0; index < args.size(); index++) {
        if (args[index] == "--dir" && index + 1 < args.size()) {
            directory = args[++index];
        } else if (manifest.empty()) {
            manifest = args[index];
        }
    }
    if (manifest.empty()) {
        manifest = default_manifest();
    }
    if (manifest.empty()) {
        std::cerr << "jaco: no jaco.toml found (run `jaco init` first)\n";
        return 1;
    }
    ProjectConfig config = load_project(manifest);
    std::string test_directory = directory.empty() ? config.test_dir : directory;
    if (!std::filesystem::is_directory(test_directory)) {
        std::cerr << "jaco: no test directory '" << test_directory << "'\n";
        return 1;
    }
    std::vector<std::string> files;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(test_directory)) {
        if (entry.is_regular_file() && entry.path().extension() == ".ja") {
            files.push_back(entry.path().string());
        }
    }
    std::sort(files.begin(), files.end());
    int failures = 0;
    for (const std::string& file : files) {
        try {
            Chunk compiled = compile_file(file);
            std::vector<std::string> arguments = {file};
            int code = run_chunk(compiled, arguments);
            if (code == 0) {
                std::cout << "ok " << file << "\n";
            } else {
                std::cout << "FAIL " << file << " (exit " << code << ")\n";
                failures++;
            }
        } catch (const std::exception& error) {
            std::cout << "FAIL " << file << ": " << error.what() << "\n";
            failures++;
        }
    }
    std::cout << files.size() << " test(s), " << failures << " failure(s)\n";
    return failures == 0 ? 0 : 1;
}

// copies the built executable into the install directory
int command_install(const std::vector<std::string>& args) {
    std::string manifest = args.empty() ? default_manifest() : args[0];
    if (manifest.empty()) {
        std::cerr << "jaco: no jaco.toml found (run `jaco init` first)\n";
        return 1;
    }
    ProjectConfig config = load_project(manifest);
    std::string install_directory = config.install_dir;
    if (install_directory.empty()) {
        const char* home = std::getenv("USERPROFILE");
        if (!home || !*home) {
            home = std::getenv("HOME");
        }
        install_directory = home && *home ? join_path(home, ".jaco/bin") : ".";
    }
    std::string bin_dir = config.bin_output.empty()
        ? join_path(config.output, "dist") : config.bin_output;
#ifdef _WIN32
    std::string executable = join_path(bin_dir, config.name + ".exe");
#else
    std::string executable = join_path(bin_dir, config.name);
#endif
    if (!std::filesystem::exists(executable)) {
        std::cerr << "jaco: " << executable << " does not exist; run `jaco build` first\n";
        return 1;
    }
    std::filesystem::create_directories(install_directory);
    std::filesystem::path destination = std::filesystem::path(install_directory) /
        std::filesystem::path(executable).filename();
    std::filesystem::copy_file(executable, destination,
                              std::filesystem::copy_options::overwrite_existing);
    std::cout << "installed " << destination.string() << "\n";
    return 0;
}

int command_format(const std::vector<std::string>& args) {
    bool check_only = false;
    std::string path;
    for (const std::string& argument : args) {
        if (argument == "--check") {
            check_only = true;
        } else if (path.empty()) {
            path = argument;
        }
    }
    if (path.empty()) {
        std::cerr << "jaco: fmt needs a .ja file\n";
        return 1;
    }
    std::string source = read_text_file(path);
    std::string formatted = format_source(source, load_format_options(path));
    if (check_only) {
        if (formatted != source) {
            std::cout << path << " is not formatted\n";
            return 1;
        }
        std::cout << path << " is formatted\n";
        return 0;
    }
    if (formatted == source) {
        std::cout << path << " is already formatted\n";
        return 0;
    }
    write_text_file(path, formatted);
    std::cout << "formatted " << path << "\n";
    return 0;
}

int command_init(const std::vector<std::string>& args) {
    std::string directory;
    std::string kind = "exe";
    for (size_t index = 0; index < args.size(); index++) {
        if (args[index] == "--shared" || args[index] == "--dll") {
            kind = "shared";
        } else if (args[index] == "--static") {
            kind = "static";
        } else if (directory.empty()) {
            directory = args[index];
        }
    }
    if (directory.empty()) {
        directory = ".";
    }
    std::filesystem::create_directories(directory);
    std::string manifest = join_path(directory, "jaco.toml");
    std::string main_file = join_path(join_path(directory, "source"), "main.ja");
    if (std::filesystem::exists(manifest)) {
        std::cerr << "jaco: " << manifest << " already exists\n";
        return 1;
    }
    std::string project_name = std::filesystem::path(
        std::filesystem::absolute(directory)).filename().string();
    if (project_name.empty()) {
        project_name = "test_program";
    }
    write_text_file(manifest,
                  "[package]\n"
                  "name = \"" + project_name + "\"\n"
                  "version = \"0.1.0\"\n" +
                  (kind == "exe" ? std::string() : "kind = \"" + kind + "\"\n") +
                  "main = \"source/main.ja\"\n"
                  "sources = [\"source\"]\n"
                  "bin_output = \"build/dist\"\n"
                  "obj_output = \"build/obj\"\n"
                  "bc_output = \"build/bc\"\n"
                  "targets = [\"llvm\", \"bytecode\"]\n"
                  "\n"
                  "[dependencies]\n");
    if (kind == "exe") {
        write_text_file(main_file,
                      "import std/io\n"
                      "\n"
                      "fn main(i32 argc, i8** argv) -> i32 {\n"
                      "    std::io::println(\"Hello from Jaco!\")\n"
                      "    return 0\n"
                      "}\n");
    } else {
        write_text_file(main_file,
                      "import std/windows\n"
                      "\n"
                      "// `export fn` is what a library exposes with a C ABI.\n"
                      "export fn add(i64 a, i64 b) -> i64 {\n"
                      "    return a + b\n"
                      "}\n"
                      "\n"
                      "// Runs when the library loads (a DLL needs it on Windows).\n"
                      "fn dll_main(HINSTANCE instance, DWORD reason, LPVOID reserved) -> void {\n"
                      "    if (reason == windows::DLL_PROCESS_ATTACH) {\n"
                      "        __writeln(\"library loaded\")\n"
                      "    }\n"
                      "}\n");
    }
    std::cout << "created " << manifest << "\n";
    std::cout << "created " << main_file << "\n";
    std::cout << "next: jaco build" << (kind == "exe" ? " --run" : "") << "\n";
    return 0;
}


std::string shell_quote(const std::string& text) {
    return "\"" + text + "\"";
}

// The registry index directory: JACO_INDEX wins over [registry] index, and a
// git URL is cloned once into deps/.index. Empty when none is configured.
std::string registry_index(const ProjectConfig& config) {
    std::string index;
    if (const char* from_env = std::getenv("JACO_INDEX"); from_env && *from_env) {
        index = from_env;
    }
    if (index.empty()) {
        index = config.registry_index;
    }
    if (index.empty()) {
        return "";
    }
    if (!std::filesystem::is_directory(index)) {
        std::string target = join_path("deps", ".index");
        if (!std::filesystem::is_directory(target)) {
            std::filesystem::create_directories("deps");
            std::string command = "git clone " + shell_quote(index) + " " + shell_quote(target);
            if (std::system(command.c_str()) != 0) {
                return "";
            }
        }
        index = target;
    }
    return index;
}

// A package's index entry (<index>/<name>.toml) as git/tag/branch. Returns
// false with an error when the index has no entry for it.
bool registry_lookup(const ProjectConfig& config, const std::string& name,
                     std::string& git, std::string& tag, std::string& branch,
                     std::string& error) {
    std::string index = registry_index(config);
    if (index.empty()) {
        error = "no package registry is configured (set JACO_INDEX or "
                "[registry] index, or use --path/--git)";
        return false;
    }
    std::string manifest_path = join_path(index, name + ".toml");
    if (!std::filesystem::exists(manifest_path)) {
        error = "package '" + name + "' is not in the index at '" + index + "'";
        return false;
    }
    TomlValue manifest = parse_toml(read_text_file(manifest_path));
    auto field = [&manifest](const std::string& key) {
        const TomlValue* found = manifest.find(key);
        return found && found->is_string() ? found->as_string() : std::string();
    };
    git = field("repository");
    if (git.empty()) {
        git = field("git");
    }
    tag = field("tag");
    branch = field("branch");
    if (git.empty()) {
        error = "package '" + name + "' has no repository in its index entry";
        return false;
    }
    return true;
}

// Fetches git dependencies into deps/<name> next to the manifest.
int command_fetch(const std::vector<std::string>& args) {
    std::string manifest = args.empty() ? default_manifest() : args[0];
    if (manifest.empty()) {
        std::cerr << "jaco: no jaco.toml found (run `jaco init` first)\n";
        return 1;
    }
    ProjectConfig config = load_project(manifest);
    std::string base = directory_of(manifest);
    // jaco.lock pins the resolved revisions, so a fetch is reproducible
    std::string lock_path = join_path(base, "jaco.lock");
    std::map<std::string, std::string> locked;
    if (std::filesystem::exists(lock_path)) {
        TomlValue lock = parse_toml(read_text_file(lock_path));
        const TomlValue* entries = lock.find("dependencies");
        if (entries && entries->is_table()) {
            for (const auto& entry : entries->fields()) {
                if (entry.second.is_string()) {
                    locked[entry.first] = entry.second.as_string();
                }
            }
        }
    }
    std::map<std::string, std::string> resolved;
    if (config.dependencies.empty()) {
        std::cout << "no dependencies\n";
        return 0;
    }
    std::string deps_directory = join_path(base, "deps");
    int failures = 0;
    for (const DependencyConfig& dependency : config.dependencies) {
        if (!dependency.path.empty()) {
            std::string path = dependency.path;
            if (!std::filesystem::path(path).is_absolute()) {
                path = join_path(base, path);
            }
            if (!std::filesystem::is_directory(path)) {
                std::cerr << "jaco: dependency '" << dependency.name << "' is not at '"
                          << path << "'\n";
                failures++;
            } else {
                std::cout << dependency.name << ": path dependency at " << path << "\n";
            }
            continue;
        }
        std::string git = dependency.git;
        std::string tag = dependency.tag;
        std::string branch = dependency.branch;
        if (git.empty()) {
            // a version-only dependency resolves through the registry index
            std::string error;
            if (!registry_lookup(config, dependency.name, git, tag, branch, error)) {
                std::cerr << "jaco: dependency '" << dependency.name << "': " << error << "\n";
                failures++;
                continue;
            }
        }
        std::string target = join_path(deps_directory, dependency.name);
        auto pinned = locked.find(dependency.name);
        if (std::filesystem::is_directory(target)) {
            std::cout << dependency.name << ": already fetched at " << target << "\n";
            std::string rev = capture_command("git -C " + shell_quote(target) + " rev-parse HEAD");
            while (!rev.empty() && (rev.back() == '\n' || rev.back() == '\r' || rev.back() == ' ')) {
                rev.pop_back();
            }
            if (!rev.empty()) {
                resolved[dependency.name] = rev;
            }
            continue;
        }
        std::filesystem::create_directories(deps_directory);
        std::string command = "git clone " + shell_quote(git) + " " + shell_quote(target);
        if (pinned != locked.end()) {
            // the lockfile wins: a fetch reproduces the locked revision
            command += " && git -C " + shell_quote(target) + " checkout " +
                shell_quote(pinned->second);
        } else if (!tag.empty()) {
            command += " && git -C " + shell_quote(target) + " checkout " + shell_quote(tag);
        } else if (!branch.empty()) {
            command += " && git -C " + shell_quote(target) + " checkout " + shell_quote(branch);
        }
        std::cout << dependency.name << ": " << command << "\n";
        if (std::system(command.c_str()) != 0) {
            std::cerr << "jaco: fetching '" << dependency.name << "' failed\n";
            failures++;
            continue;
        }
        std::string rev = capture_command("git -C " + shell_quote(target) + " rev-parse HEAD");
        while (!rev.empty() && (rev.back() == '\n' || rev.back() == '\r' || rev.back() == ' ')) {
            rev.pop_back();
        }
        if (!rev.empty()) {
            resolved[dependency.name] = rev;
        }
    }
    if (!resolved.empty()) {
        std::string lock_text =
            "# generated by `jaco fetch` - the resolved dependency revisions\n"
            "[dependencies]\n";
        for (const auto& entry : resolved) {
            lock_text += entry.first + " = \"" + entry.second + "\"\n";
        }
        write_text_file(lock_path, lock_text);
    }
    return failures == 0 ? 0 : 1;
}

// Adds an entry to [dependencies] in jaco.toml (creating the section).
int command_add(const std::vector<std::string>& args) {
    std::string name;
    std::string path;
    std::string git;
    std::string tag;
    std::string branch;
    for (size_t index = 0; index < args.size(); index++) {
        const std::string& argument = args[index];
        if (argument == "--path" && index + 1 < args.size()) {
            path = args[++index];
        } else if (argument == "--git" && index + 1 < args.size()) {
            git = args[++index];
        } else if (argument == "--tag" && index + 1 < args.size()) {
            tag = args[++index];
        } else if (argument == "--branch" && index + 1 < args.size()) {
            branch = args[++index];
        } else if (name.empty()) {
            name = argument;
        }
    }
    if (name.empty()) {
        std::cerr << "usage: jaco add <name> [--path <dir> | --git <url> [--tag t] [--branch b]]\n";
        return 1;
    }
    if (path.empty() && git.empty()) {
        // look the package up in the registry index: a directory of
        // <name>.toml files (name/description/repository/tag), or a git URL
        // cloned into deps/.index
        ProjectConfig config = std::filesystem::exists("jaco.toml")
            ? load_project("jaco.toml")
            : ProjectConfig{};
        std::string error;
        if (!registry_lookup(config, name, git, tag, branch, error)) {
            std::cerr << "jaco: " << error << "\n";
            return 1;
        }
        std::cout << name << ": " << git
                  << (tag.empty() ? "" : (" at " + tag)) << " (from the index)\n";
    }
    if (path.empty() && git.empty()) {
        std::cerr << "usage: jaco add <name> --path <dir> | --git <url> [--tag t] [--branch b]\n";
        return 1;
    }
    if (!std::filesystem::exists("jaco.toml")) {
        std::cerr << "jaco: jaco add needs a jaco.toml manifest (run `jaco init` first)\n";
        return 1;
    }
    std::string entry = name + " = { ";
    if (!path.empty()) {
        entry += "path = " + shell_quote(path);
    } else {
        entry += "git = " + shell_quote(git);
        if (!tag.empty()) {
            entry += ", tag = " + shell_quote(tag);
        }
        if (!branch.empty()) {
            entry += ", branch = " + shell_quote(branch);
        }
    }
    entry += " }";

    std::string text = read_text_file("jaco.toml");
    std::vector<std::string> lines;
    std::istringstream stream(text);
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(line);
    }
    int section = -1;
    for (size_t index = 0; index < lines.size(); index++) {
        std::string trimmed = lines[index];
        while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
            trimmed.erase(trimmed.begin());
        }
        while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) {
            trimmed.pop_back();
        }
        if (trimmed == "[dependencies]") {
            section = static_cast<int>(index);
            break;
        }
    }
    if (section < 0) {
        lines.push_back("");
        lines.push_back("[dependencies]");
        lines.push_back(entry);
    } else {
        lines.insert(lines.begin() + section + 1, entry);
    }
    std::string updated;
    for (const std::string& current : lines) {
        updated += current + "\n";
    }
    write_text_file("jaco.toml", updated);
    std::cout << "added " << entry << " to jaco.toml\n";
    std::cout << "next: jaco fetch\n";
    return 0;
}

// jaco publish: write this package's entry (<name>.toml) into the registry
// index. A git index is committed locally; pushing it is the user's call.
int command_publish(const std::vector<std::string>& args) {
    std::string manifest = default_manifest();
    std::string repository;
    std::string description;
    std::string tag;
    bool dry_run = false;
    bool no_commit = false;
    bool force = false;
    for (size_t index = 0; index < args.size(); index++) {
        const std::string& argument = args[index];
        if (argument == "--dry-run") {
            dry_run = true;
        } else if (argument == "--no-commit") {
            no_commit = true;
        } else if (argument == "--force") {
            force = true;
        } else if (argument == "--git" && index + 1 < args.size()) {
            repository = args[++index];
        } else if (argument == "--description" && index + 1 < args.size()) {
            description = args[++index];
        } else if (argument == "--tag" && index + 1 < args.size()) {
            tag = args[++index];
        } else if (!argument.empty() && argument[0] != '-') {
            manifest = argument;
        }
    }
    if (manifest.empty()) {
        std::cerr << "jaco: no jaco.toml found (run `jaco init` first)\n";
        return 1;
    }
    ProjectConfig config = load_project(manifest);
    if (repository.empty()) {
        repository = config.repository;
    }
    if (description.empty()) {
        description = config.description;
    }
    if (repository.empty()) {
        std::cerr << "jaco: add repository = \"<url>\" to [package] (or pass --git) "
                     "so the index can point at the sources\n";
        return 1;
    }
    const std::string& name = config.name;
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                                               "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                               "0123456789_.-") != std::string::npos) {
        std::cerr << "jaco: package name '" << name
                  << "' is not a plain identifier (letters, digits, _ . -)\n";
        return 1;
    }
    std::string index = registry_index(config);
    if (index.empty()) {
        std::cerr << "jaco: no package registry is configured (set JACO_INDEX or "
                     "[registry] index in jaco.toml)\n";
        return 1;
    }
    auto quote = [](const std::string& text) {
        std::string result = "\"";
        for (char ch : text) {
            if (ch == '"' || ch == '\\') {
                result += '\\';
            }
            result += ch;
        }
        result += "\"";
        return result;
    };
    std::string entry = "name = " + quote(name) + "\n";
    if (!description.empty()) {
        entry += "description = " + quote(description) + "\n";
    }
    entry += "repository = " + quote(repository) + "\n";
    if (!tag.empty()) {
        entry += "tag = " + quote(tag) + "\n";
    }
    entry += "version = " + quote(config.version) + "\n";
    std::string entry_path = join_path(index, name + ".toml");
    if (std::filesystem::exists(entry_path) && !force && !dry_run) {
        std::cerr << "jaco: '" << entry_path << "' already exists (pass --force to replace it)\n";
        return 1;
    }
    if (dry_run) {
        std::cout << entry;
        std::cout << "would write " << entry_path << "\n";
        return 0;
    }
    write_text_file(entry_path, entry);
    std::cout << "wrote " << entry_path << "\n";
    if (!no_commit && std::filesystem::is_directory(join_path(index, ".git"))) {
        std::string commit = "git -C " + shell_quote(index) + " add " +
                             shell_quote(name + ".toml") + " && git -C " +
                             shell_quote(index) + " commit -m " +
                             shell_quote("publish " + name + " " + config.version);
        if (std::system(commit.c_str()) != 0) {
            std::cerr << "jaco: could not commit the index entry (commit it yourself)\n";
        } else {
            std::cout << "committed in " << index << " - push it to share the package\n";
        }
    }
    return 0;
}

}

int run_cli_unchecked(int argument_count, char** argument_values) {
    enable_console_colors();
    std::vector<std::string> args;
    for (int index = 1; index < argument_count; index++) {
        args.push_back(argument_values[index]);
    }
    // --json switches diagnostics to one JSON object per line; it is a tool
    // flag, not a program argument, so it is removed before the first "--".
    // -Dname[=value] defines a preprocessor macro the same way.
    for (size_t index = 0; index < args.size();) {
        if (args[index] == "--") {
            break;
        }
        if (args[index] == "--json") {
            set_json_diagnostics(true);
            args.erase(args.begin() + static_cast<std::ptrdiff_t>(index));
            continue;
        }
        if (args[index].size() > 2 && args[index].compare(0, 2, "-D") == 0) {
            std::string definition = args[index].substr(2);
            size_t equals = definition.find('=');
            if (equals == std::string::npos) {
                add_preprocessor_define(definition, "1");
            } else {
                add_preprocessor_define(definition.substr(0, equals),
                                        definition.substr(equals + 1));
            }
            args.erase(args.begin() + static_cast<std::ptrdiff_t>(index));
            continue;
        }
        index++;
    }
    if (argument_count > 0 && argument_values[0]) {
        executable_path = argument_values[0];
        executable_directory = directory_of(argument_values[0]);
        // an executable produced by the VM fallback carries its bytecode
        std::string payload = read_embedded_payload(self_executable_path());
        if (!payload.empty()) {
            Chunk program = chunk_from_bytes(payload);
            std::vector<std::string> program_arguments = {argument_values[0]};
            for (int index = 1; index < argument_count; index++) {
                program_arguments.push_back(argument_values[index]);
            }
            return run_chunk(program, program_arguments);
        }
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
    if (command == "test") return command_test(rest);
    if (command == "install") return command_install(rest);
    if (command == "fetch") return command_fetch(rest);
    if (command == "add") return command_add(rest);
    if (command == "publish") return command_publish(rest);
    if (command == "compile") return command_compile(rest);
    if (command == "disasm") return command_disassemble(rest);
    if (command == "check") return command_check(rest);
    if (command == "lsp") return run_language_server();
    if (command == "tokens" && !rest.empty()) { dump_tokens(rest[0]); return 0; }
    if (command == "ast" && !rest.empty()) { dump_ast(rest[0]); return 0; }
    if (command == "init") return command_init(rest);
    if (command == "fmt") return command_format(rest);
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
    } catch (const CompileErrors& errors) {
        for (const std::string& message : errors.messages()) {
            report_error(active_source_path, message);
        }
        return 1;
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

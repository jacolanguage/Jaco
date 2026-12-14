#include "jaco/Ffi.hpp"

#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "jaco/Common.hpp"
#include "jaco/Vm.hpp"

namespace Jaco {

namespace {

struct ExternTarget {
    void* symbol = nullptr;
    int arg_count = 0;
    char return_kind = 'v';
    std::vector<char> arg_kinds;
};

#ifdef _WIN32
using LibraryHandle = HMODULE;
#else
using LibraryHandle = void*;
#endif

std::map<std::string, LibraryHandle>& loaded_libraries() {
    static std::map<std::string, LibraryHandle> handles;
    return handles;
}

std::string platform_library_name(const std::string& name) {
    std::filesystem::path path(name);
    std::string extension =
#ifdef _WIN32
        ".dll";
#elif defined(__APPLE__)
        ".dylib";
#else
        ".so";
#endif
    std::string current = path.extension().string();
    if (current == ".dll" || current == ".so" || current == ".dylib") {
        path.replace_extension(extension);
    } else if (current.empty()) {
        path += extension;
    }
    return path.string();
}

std::vector<std::string> library_candidates(const std::string& name) {
    std::filesystem::path path(name);
    std::vector<std::string> candidates = {name, platform_library_name(name)};
    std::filesystem::path platform_path = platform_library_name(name);
    std::string directory = platform_path.parent_path().string();
    std::string stem = platform_path.stem().string();
    std::string extension = platform_path.extension().string();
    if (stem.rfind("lib", 0) != 0) {
        std::string prefixed = (std::filesystem::path(directory) / ("lib" + stem + extension)).string();
        candidates.push_back(prefixed);
    } else {
        std::string unprefixed = (std::filesystem::path(directory) / (stem.substr(3) + extension)).string();
        candidates.push_back(unprefixed);
    }
    return candidates;
}

LibraryHandle load_library(const std::string& name) {
    auto& cache = loaded_libraries();
    auto found = cache.find(name);
    if (found != cache.end()) {
        return found->second;
    }
    std::string chosen = name;
    std::vector<std::string> roots;
    std::filesystem::path current = std::filesystem::current_path();
    while (true) {
        roots.push_back(current.string());
        if (!current.has_parent_path() || current.parent_path() == current) {
            break;
        }
        current = current.parent_path();
    }
    bool found_path = false;
    for (const std::string& candidate : library_candidates(name)) {
        for (const std::string& root : roots) {
            std::string full = (std::filesystem::path(root) / candidate).string();
            if (std::filesystem::exists(full)) {
                chosen = full;
                found_path = true;
                break;
            }
        }
        if (found_path) {
            break;
        }
    }
#ifdef _WIN32
    LibraryHandle handle = LoadLibraryA(chosen.c_str());
    if (!handle) {
        handle = LoadLibraryA(name.c_str());
    }
#else
    LibraryHandle handle = dlopen(chosen.c_str(), RTLD_LAZY | RTLD_LOCAL);
    if (!handle) {
        handle = dlopen(name.c_str(), RTLD_LAZY | RTLD_LOCAL);
    }
#endif
    if (!handle) {
        throw RuntimeError("cannot load shared library '" + name + "'");
    }
    cache[name] = handle;
    return handle;
}

void* find_symbol(const std::string& library, const std::string& symbol) {
    LibraryHandle handle = load_library(library);
#ifdef _WIN32
    void* address = reinterpret_cast<void*>(GetProcAddress(handle, symbol.c_str()));
#else
    void* address = dlsym(handle, symbol.c_str());
#endif
    if (!address) {
        throw RuntimeError("cannot find symbol '" + symbol + "' in '" + library + "'");
    }
    return address;
}

long long call_int(void* fn, int argc, long long* values) {
    switch (argc) {
        case 0: return reinterpret_cast<long long (*)()>(fn)();
        case 1: return reinterpret_cast<long long (*)(long long)>(fn)(values[0]);
        case 2: return reinterpret_cast<long long (*)(long long, long long)>(fn)(values[0], values[1]);
        case 3: return reinterpret_cast<long long (*)(long long, long long, long long)>(fn)(values[0], values[1], values[2]);
        case 4: return reinterpret_cast<long long (*)(long long, long long, long long, long long)>(fn)(values[0], values[1], values[2], values[3]);
        case 5: return reinterpret_cast<long long (*)(long long, long long, long long, long long, long long)>(fn)(values[0], values[1], values[2], values[3], values[4]);
        case 6: return reinterpret_cast<long long (*)(long long, long long, long long, long long, long long, long long)>(fn)(values[0], values[1], values[2], values[3], values[4], values[5]);
        default: throw RuntimeError("too many arguments for an FFI call");
    }
}

void call_void(void* fn, int argc, long long* values) {
    switch (argc) {
        case 0: reinterpret_cast<void (*)()>(fn)(); return;
        case 1: reinterpret_cast<void (*)(long long)>(fn)(values[0]); return;
        case 2: reinterpret_cast<void (*)(long long, long long)>(fn)(values[0], values[1]); return;
        case 3: reinterpret_cast<void (*)(long long, long long, long long)>(fn)(values[0], values[1], values[2]); return;
        case 4: reinterpret_cast<void (*)(long long, long long, long long, long long)>(fn)(values[0], values[1], values[2], values[3]); return;
        case 5: reinterpret_cast<void (*)(long long, long long, long long, long long, long long)>(fn)(values[0], values[1], values[2], values[3], values[4]); return;
        case 6: reinterpret_cast<void (*)(long long, long long, long long, long long, long long, long long)>(fn)(values[0], values[1], values[2], values[3], values[4], values[5]); return;
        default: throw RuntimeError("too many arguments for an FFI call");
    }
}

Value invoke_extern(const std::shared_ptr<ExternTarget>& target, const std::vector<Value>& args) {
    if (static_cast<int>(args.size()) < target->arg_count) {
        throw RuntimeError("extern function expects " + std::to_string(target->arg_count) + " arguments");
    }
    std::vector<std::string> strings(args.size());
    for (int index = 0; index < target->arg_count; index++) {
        if (target->arg_kinds[static_cast<size_t>(index)] == 'p') {
            strings[static_cast<size_t>(index)] = to_string(args[static_cast<size_t>(index)]);
        }
    }
    std::vector<long long> values;
    values.reserve(static_cast<size_t>(target->arg_count));
    for (int index = 0; index < target->arg_count; index++) {
        char kind = target->arg_kinds[static_cast<size_t>(index)];
        if (kind == 'p') {
            values.push_back(reinterpret_cast<long long>(strings[static_cast<size_t>(index)].c_str()));
        } else {
            values.push_back(to_int(args[static_cast<size_t>(index)]));
        }
    }
    long long* data = values.empty() ? nullptr : values.data();
    if (target->return_kind == 'v') {
        call_void(target->symbol, target->arg_count, data);
        return null_value();
    }
    long long result = call_int(target->symbol, target->arg_count, data);
    if (target->return_kind == 'p') {
        const char* text = reinterpret_cast<const char*>(result);
        return string_value(text ? text : "");
    }
    if (target->return_kind == 'b') {
        return int_number(static_cast<unsigned char>(result));
    }
    return int_number(result);
}

}

Value bind_extern(const std::string& library, const std::string& symbol, const std::string& signature) {
    auto target = std::make_shared<ExternTarget>();
    target->symbol = find_symbol(library, symbol);
    size_t colon = signature.find(':');
    std::string argument_part = colon == std::string::npos ? signature : signature.substr(0, colon);
    char return_kind = colon == std::string::npos ? 'v' : signature[colon + 1];
    for (char kind : argument_part) {
        if (kind == 'f') {
            throw RuntimeError("float arguments are not supported by the FFI yet");
        }
        if (kind != 'i' && kind != 'p' && kind != 'P' && kind != 'b') {
            throw RuntimeError(std::string("unsupported FFI argument type '") + kind + "'");
        }
        target->arg_kinds.push_back(kind);
    }
    target->arg_count = static_cast<int>(argument_part.size());
    if (return_kind == 'f') {
        throw RuntimeError("float returns are not supported by the FFI yet");
    }
    target->return_kind = return_kind;
    std::string name = symbol;
    return native_value(name, [target](Vm&, std::vector<Value>& inner) {
        return invoke_extern(target, inner);
    });
}

void install_ffi(Vm& machine) {
    machine.set_global("__bind_extern", native_value("__bind_extern", [](Vm&, std::vector<Value>& args) {
        std::string library = args.size() > 0 ? to_string(args[0]) : "";
        std::string symbol = args.size() > 1 ? to_string(args[1]) : "";
        std::string signature = args.size() > 2 ? to_string(args[2]) : ":v";
        return bind_extern(library, symbol, signature);
    }));
}

}

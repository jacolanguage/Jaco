#include "jaco/Ffi.hpp"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#ifdef JACO_ENABLE_LIBFFI
#include <ffi.h>
#endif

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "jaco/Common.hpp"
#include "jaco/ExternSignature.hpp"
#include "jaco/Vm.hpp"

namespace Jaco {

namespace {

struct ExternTarget {
    void* symbol = nullptr;
    std::string library;
    std::string symbol_name;
    ExternSignature signature;
#ifdef JACO_ENABLE_LIBFFI
    ffi_cif cif;
    std::vector<ffi_type*> argument_types;
    ffi_type* return_type = nullptr;
    std::vector<std::unique_ptr<ffi_type>> owned_types;
    std::vector<std::unique_ptr<ffi_type*[]>> owned_elements;
#endif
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
        // a path baked in at compile time may be stale; retry by file name
        std::filesystem::path bare = std::filesystem::path(name).filename();
        if (!bare.empty() && bare.string() != name) {
            for (const std::string& candidate : library_candidates(bare.string())) {
                for (const std::string& root : roots) {
                    std::string full = (std::filesystem::path(root) / candidate).string();
                    if (!std::filesystem::exists(full)) {
                        continue;
                    }
#ifdef _WIN32
                    handle = LoadLibraryA(full.c_str());
#else
                    handle = dlopen(full.c_str(), RTLD_LAZY | RTLD_LOCAL);
#endif
                    if (handle) {
                        break;
                    }
                }
                if (handle) {
                    break;
                }
            }
        }
    }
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

#ifdef JACO_ENABLE_LIBFFI

ffi_type* build_ffi_type(const ExternType& type, ExternTarget& target) {
    using Kind = ExternType::Kind;
    switch (type.kind) {
        case Kind::Void: return &ffi_type_void;
        case Kind::Bool: return &ffi_type_uint8;
        case Kind::Int:
            if (type.bits <= 8) return type.is_signed ? &ffi_type_sint8 : &ffi_type_uint8;
            if (type.bits <= 16) return type.is_signed ? &ffi_type_sint16 : &ffi_type_uint16;
            if (type.bits <= 32) return type.is_signed ? &ffi_type_sint32 : &ffi_type_uint32;
            return type.is_signed ? &ffi_type_sint64 : &ffi_type_uint64;
        case Kind::Float:
            return type.bits == 32 ? &ffi_type_float : &ffi_type_double;
        case Kind::Pointer:
        case Kind::String:
            return &ffi_type_pointer;
        case Kind::Unsupported:
            throw RuntimeError("128-bit integers are not supported by the FFI");
        case Kind::Struct: {
            auto struct_type = std::make_unique<ffi_type>();
            struct_type->size = 0;
            struct_type->alignment = 0;
            struct_type->type = FFI_TYPE_STRUCT;
            auto elements = std::make_unique<ffi_type*[]>(type.fields.size() + 1);
            for (size_t index = 0; index < type.fields.size(); index++) {
                elements[index] = build_ffi_type(type.fields[index].second, target);
            }
            elements[type.fields.size()] = nullptr;
            struct_type->elements = elements.get();
            target.owned_elements.push_back(std::move(elements));
            ffi_type* result = struct_type.get();
            target.owned_types.push_back(std::move(struct_type));
            return result;
        }
    }
    return &ffi_type_sint64;
}

void write_extern_value(unsigned char* destination, const ExternType& type, const Value& value,
                        std::deque<std::string>& strings) {
    using Kind = ExternType::Kind;
    switch (type.kind) {
        case Kind::Int: {
            long long raw = to_int(value);
            if (type.bits <= 8) {
                *reinterpret_cast<int8_t*>(destination) = static_cast<int8_t>(raw);
            } else if (type.bits <= 16) {
                *reinterpret_cast<int16_t*>(destination) = static_cast<int16_t>(raw);
            } else if (type.bits <= 32) {
                *reinterpret_cast<int32_t*>(destination) = static_cast<int32_t>(raw);
            } else {
                *reinterpret_cast<int64_t*>(destination) = static_cast<int64_t>(raw);
            }
            break;
        }
        case Kind::Float:
            if (type.bits == 32) {
                *reinterpret_cast<float*>(destination) = static_cast<float>(to_double(value));
            } else {
                *reinterpret_cast<double*>(destination) = to_double(value);
            }
            break;
        case Kind::Bool:
            *destination = truthy(value) ? 1 : 0;
            break;
        case Kind::String:
            // a C char* is a string, an output buffer or null: a string value
            // passes its text, an integer is a raw address, null is nullptr
            if (value.kind == ValueKind::String) {
                strings.push_back(*value.string_data);
                *reinterpret_cast<char**>(destination) = const_cast<char*>(strings.back().c_str());
            } else if (value.kind == ValueKind::Null) {
                *reinterpret_cast<char**>(destination) = nullptr;
            } else {
                *reinterpret_cast<void**>(destination) =
                    reinterpret_cast<void*>(static_cast<intptr_t>(to_int(value)));
            }
            break;
        case Kind::Pointer:
            *reinterpret_cast<void**>(destination) =
                reinterpret_cast<void*>(static_cast<intptr_t>(to_int(value)));
            break;
        case Kind::Struct: {
            size_t offset = 0;
            for (const auto& field : type.fields) {
                int alignment = field.second.alignment();
                offset = (offset + static_cast<size_t>(alignment) - 1) /
                         static_cast<size_t>(alignment) * static_cast<size_t>(alignment);
                Value field_value = null_value();
                if (value.kind == ValueKind::Object && value.object_data) {
                    auto found = value.object_data->fields.find(field.first);
                    if (found != value.object_data->fields.end()) {
                        field_value = found->second;
                    }
                }
                write_extern_value(destination + offset, field.second, field_value, strings);
                offset += static_cast<size_t>(field.second.size());
            }
            break;
        }
        case Kind::Void:
            break;
        case Kind::Unsupported:
            throw RuntimeError("unsupported type in an FFI call");
    }
}

Value read_extern_value(const unsigned char* source, const ExternType& type, Vm& machine) {
    using Kind = ExternType::Kind;
    switch (type.kind) {
        case Kind::Int: {
            __int128 raw = 0;
            if (type.bits <= 8) {
                raw = type.is_signed ? static_cast<__int128>(*reinterpret_cast<const int8_t*>(source))
                                     : static_cast<__int128>(*reinterpret_cast<const uint8_t*>(source));
            } else if (type.bits <= 16) {
                raw = type.is_signed ? static_cast<__int128>(*reinterpret_cast<const int16_t*>(source))
                                     : static_cast<__int128>(*reinterpret_cast<const uint16_t*>(source));
            } else if (type.bits <= 32) {
                raw = type.is_signed ? static_cast<__int128>(*reinterpret_cast<const int32_t*>(source))
                                     : static_cast<__int128>(*reinterpret_cast<const uint32_t*>(source));
            } else {
                raw = type.is_signed ? static_cast<__int128>(*reinterpret_cast<const int64_t*>(source))
                                     : static_cast<__int128>(*reinterpret_cast<const uint64_t*>(source));
            }
            return wide_number(raw, type.bits, type.is_signed);
        }
        case Kind::Float:
            if (type.bits == 32) {
                return float_number(static_cast<double>(*reinterpret_cast<const float*>(source)));
            }
            return float_number(*reinterpret_cast<const double*>(source));
        case Kind::Bool:
            return bool_value(*source != 0);
        case Kind::String: {
            const char* text = *reinterpret_cast<char* const*>(source);
            return string_value(text ? std::string(text) : std::string());
        }
        case Kind::Pointer:
            return int_number(static_cast<long long>(
                reinterpret_cast<intptr_t>(*reinterpret_cast<void* const*>(source))));
        case Kind::Struct: {
            Value klass = machine.get_global(type.name);
            if (klass.kind != ValueKind::Class) {
                throw RuntimeError("cannot build struct '" + type.name + "': the class is not defined");
            }
            Value instance = object_value(klass.class_data);
            size_t offset = 0;
            for (const auto& field : type.fields) {
                int alignment = field.second.alignment();
                offset = (offset + static_cast<size_t>(alignment) - 1) /
                         static_cast<size_t>(alignment) * static_cast<size_t>(alignment);
                instance.object_data->fields[field.first] =
                    read_extern_value(source + offset, field.second, machine);
                offset += static_cast<size_t>(field.second.size());
            }
            return instance;
        }
        case Kind::Void:
            return null_value();
        case Kind::Unsupported:
            throw RuntimeError("unsupported type in an FFI call");
    }
    return null_value();
}

ExternType variadic_type_of(const Value& value) {
    ExternType type;
    switch (value.kind) {
        case ValueKind::Bool:
            type.kind = ExternType::Kind::Int;
            type.bits = 32;
            break;
        case ValueKind::Int:
            type.kind = ExternType::Kind::Int;
            type.bits = 64;
            break;
        case ValueKind::Float:
            type.kind = ExternType::Kind::Float;
            type.bits = 64;
            break;
        case ValueKind::String:
            type.kind = ExternType::Kind::String;
            break;
        case ValueKind::Null:
            type.kind = ExternType::Kind::Pointer;
            break;
        default:
            throw RuntimeError("this value cannot be passed through FFI varargs");
    }
    return type;
}

#endif

Value invoke_extern(const std::shared_ptr<ExternTarget>& target, Vm& machine,
                    const std::vector<Value>& args) {
    if (!target->symbol) {
        target->symbol = find_symbol(target->library, target->symbol_name);
    }
    const ExternSignature& signature = target->signature;
    if (args.size() < signature.params.size()) {
        throw RuntimeError("extern function expects " + std::to_string(signature.params.size()) +
                           " arguments");
    }
#ifdef JACO_ENABLE_LIBFFI
    std::vector<ffi_type*> types = target->argument_types;
    std::vector<ExternType> type_of = signature.params;
    ffi_cif variadic_cif;
    ffi_cif* cif = &target->cif;
    if (signature.variadic) {
        if (signature.params.empty()) {
            throw RuntimeError("a fully variadic extern function is not supported");
        }
        for (size_t index = signature.params.size(); index < args.size(); index++) {
            ExternType extra = variadic_type_of(args[index]);
            types.push_back(build_ffi_type(extra, *target));
            type_of.push_back(extra);
        }
        if (ffi_prep_cif_var(&variadic_cif, FFI_DEFAULT_ABI,
                             static_cast<unsigned>(signature.params.size()),
                             static_cast<unsigned>(types.size()),
                             target->return_type, types.data()) != FFI_OK) {
            throw RuntimeError("cannot prepare a variadic FFI call");
        }
        cif = &variadic_cif;
    }
    size_t count = types.size();
    std::vector<std::vector<unsigned char>> buffers(count);
    std::vector<void*> pointers(count);
    std::deque<std::string> strings;
    for (size_t index = 0; index < count; index++) {
        size_t size = types[index]->size > 0 ? types[index]->size : 8;
        buffers[index].resize(std::max<size_t>(size, 8));
        write_extern_value(buffers[index].data(), type_of[index], args[index], strings);
        pointers[index] = buffers[index].data();
    }
    std::vector<unsigned char> result_buffer(
        std::max<size_t>(target->return_type->size, 8));
    ffi_call(cif, FFI_FN(target->symbol), result_buffer.data(), pointers.data());
    return read_extern_value(result_buffer.data(), signature.result, machine);
#else
    std::vector<long long> values;
    std::vector<std::string> strings(args.size());
    for (size_t index = 0; index < signature.params.size(); index++) {
        const ExternType& type = signature.params[index];
        if (type.kind == ExternType::Kind::Float) {
            throw RuntimeError("float arguments are not supported by the FFI yet");
        }
        if (type.kind == ExternType::Kind::Struct || type.kind == ExternType::Kind::Unsupported) {
            throw RuntimeError("this argument type is not supported by the FFI yet");
        }
        if (type.kind == ExternType::Kind::String) {
            if (args[index].kind == ValueKind::String) {
                strings[index] = *args[index].string_data;
                values.push_back(reinterpret_cast<long long>(strings[index].c_str()));
            } else if (args[index].kind == ValueKind::Null) {
                values.push_back(0);
            } else {
                values.push_back(to_int(args[index]));
            }
        } else {
            values.push_back(to_int(args[index]));
        }
    }
    long long* data = values.empty() ? nullptr : values.data();
    int arg_count = static_cast<int>(values.size());
    if (signature.result.kind == ExternType::Kind::Void) {
        switch (arg_count) {
            case 0: reinterpret_cast<void (*)()>(target->symbol)(); break;
            case 1: reinterpret_cast<void (*)(long long)>(target->symbol)(data[0]); break;
            case 2: reinterpret_cast<void (*)(long long, long long)>(target->symbol)(data[0], data[1]); break;
            case 3: reinterpret_cast<void (*)(long long, long long, long long)>(target->symbol)(data[0], data[1], data[2]); break;
            case 4: reinterpret_cast<void (*)(long long, long long, long long, long long)>(target->symbol)(data[0], data[1], data[2], data[3]); break;
            case 5: reinterpret_cast<void (*)(long long, long long, long long, long long, long long)>(target->symbol)(data[0], data[1], data[2], data[3], data[4]); break;
            case 6: reinterpret_cast<void (*)(long long, long long, long long, long long, long long, long long)>(target->symbol)(data[0], data[1], data[2], data[3], data[4], data[5]); break;
            default: throw RuntimeError("too many arguments for an FFI call");
        }
        return null_value();
    }
    long long result = 0;
    switch (arg_count) {
        case 0: result = reinterpret_cast<long long (*)()>(target->symbol)(); break;
        case 1: result = reinterpret_cast<long long (*)(long long)>(target->symbol)(data[0]); break;
        case 2: result = reinterpret_cast<long long (*)(long long, long long)>(target->symbol)(data[0], data[1]); break;
        case 3: result = reinterpret_cast<long long (*)(long long, long long, long long)>(target->symbol)(data[0], data[1], data[2]); break;
        case 4: result = reinterpret_cast<long long (*)(long long, long long, long long, long long)>(target->symbol)(data[0], data[1], data[2], data[3]); break;
        case 5: result = reinterpret_cast<long long (*)(long long, long long, long long, long long, long long)>(target->symbol)(data[0], data[1], data[2], data[3], data[4]); break;
        case 6: result = reinterpret_cast<long long (*)(long long, long long, long long, long long, long long, long long)>(target->symbol)(data[0], data[1], data[2], data[3], data[4], data[5]); break;
        default: throw RuntimeError("too many arguments for an FFI call");
    }
    if (signature.result.kind == ExternType::Kind::String) {
        const char* text = reinterpret_cast<const char*>(result);
        return string_value(text ? text : "");
    }
    if (signature.result.kind == ExternType::Kind::Bool) {
        return bool_value(result != 0);
    }
    return int_number(result);
#endif
}

}

Value bind_extern(const std::string& library, const std::string& symbol,
                  const std::string& signature) {
    auto target = std::make_shared<ExternTarget>();
    target->library = library;
    target->symbol_name = symbol;
    target->signature = parse_extern_signature(signature);
#ifdef JACO_ENABLE_LIBFFI
    for (const ExternType& parameter : target->signature.params) {
        target->argument_types.push_back(build_ffi_type(parameter, *target));
    }
    target->return_type = build_ffi_type(target->signature.result, *target);
    if (!target->signature.variadic) {
        if (ffi_prep_cif(&target->cif, FFI_DEFAULT_ABI,
                         static_cast<unsigned>(target->argument_types.size()),
                         target->return_type, target->argument_types.data()) != FFI_OK) {
            throw RuntimeError("cannot prepare the FFI call for '" + symbol + "'");
        }
    }
#endif
    std::string name = symbol;
    return native_value(name, [target](Vm& machine, std::vector<Value>& inner) {
        return invoke_extern(target, machine, inner);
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

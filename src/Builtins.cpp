#include "jaco/Builtins.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include "jaco/Vm.hpp"

#include "jaco/Gc.hpp"

namespace Jaco {

namespace {

std::string arg_string(const std::vector<Value>& args, size_t index) {
    return index < args.size() ? to_string(args[index]) : std::string();
}

double arg_double(const std::vector<Value>& args, size_t index) {
    return index < args.size() ? to_double(args[index]) : 0;
}

long long arg_int(const std::vector<Value>& args, size_t index) {
    return index < args.size() ? to_int(args[index]) : 0;
}

}

void install_standard_library(Vm& machine) {
    auto add = [&machine](const std::string& name, NativeFn fn) {
        machine.set_global(name, native_value(name, fn));
    };

    add("__write", [](Vm&, std::vector<Value>& args) {
        std::cout << arg_string(args, 0);
        std::cout.flush();
        return null_value();
    });
    add("error", [](Vm&, std::vector<Value>& args) -> Value {
        throw RuntimeError(arg_string(args, 0));
    });
    add("__gc_objects", [](Vm&, std::vector<Value>&) {
        return int_number(static_cast<long long>(gc_live_objects()));
    });
    add("__gc_collect", [](Vm&, std::vector<Value>&) {
        gc_request_collection();
        return null_value();
    });
    add("__writeln", [](Vm&, std::vector<Value>& args) {
        std::cout << arg_string(args, 0) << '\n';
        return null_value();
    });
    add("__ewrite", [](Vm&, std::vector<Value>& args) {
        std::cerr << arg_string(args, 0);
        return null_value();
    });
    add("__ewriteln", [](Vm&, std::vector<Value>& args) {
        std::cerr << arg_string(args, 0) << '\n';
        return null_value();
    });
    add("__input", [](Vm&, std::vector<Value>& args) {
        std::cout << arg_string(args, 0);
        std::cout.flush();
        std::string line;
        if (!std::getline(std::cin, line)) {
            return null_value();
        }
        return string_value(line);
    });
    add("__read_line", [](Vm&, std::vector<Value>&) {
        std::string line;
        if (!std::getline(std::cin, line)) {
            return null_value();
        }
        return string_value(line);
    });
    add("__os", [](Vm&, std::vector<Value>&) {
#if defined(_WIN32)
        return string_value("windows");
#elif defined(__APPLE__)
        return string_value("macos");
#else
        return string_value("linux");
#endif
    });
    add("__pow", [](Vm&, std::vector<Value>& args) { return float_number(std::pow(arg_double(args, 0), arg_double(args, 1))); });
    add("__log", [](Vm&, std::vector<Value>& args) { return float_number(std::log(arg_double(args, 0))); });
    add("__exp", [](Vm&, std::vector<Value>& args) { return float_number(std::exp(arg_double(args, 0))); });
    add("__sin", [](Vm&, std::vector<Value>& args) { return float_number(std::sin(arg_double(args, 0))); });
    add("__cos", [](Vm&, std::vector<Value>& args) { return float_number(std::cos(arg_double(args, 0))); });
    add("__tan", [](Vm&, std::vector<Value>& args) { return float_number(std::tan(arg_double(args, 0))); });
    add("__read_file", [](Vm&, std::vector<Value>& args) {
        std::ifstream stream(arg_string(args, 0), std::ios::binary);
        if (!stream) return null_value();
        std::ostringstream buffer;
        buffer << stream.rdbuf();
        return string_value(buffer.str());
    });
    add("__write_file", [](Vm&, std::vector<Value>& args) {
        std::ofstream stream(arg_string(args, 0), std::ios::binary);
        if (!stream) return bool_value(false);
        stream << arg_string(args, 1);
        return bool_value(true);
    });
    add("__exists", [](Vm&, std::vector<Value>& args) {
        return bool_value(std::filesystem::exists(arg_string(args, 0)));
    });
    add("__new_array", [](Vm&, std::vector<Value>& args) {
        long long size = arg_int(args, 0);
        if (size < 0) size = 0;
        std::vector<Value> items(static_cast<size_t>(size), null_value());
        return array_value(std::move(items));
    });
    add("__alloc", [](Vm&, std::vector<Value>& args) {
        void* memory = std::malloc(static_cast<size_t>(arg_int(args, 0)));
        return int_number(static_cast<long long>(reinterpret_cast<intptr_t>(memory)));
    });
    add("__free", [](Vm&, std::vector<Value>& args) {
        std::free(reinterpret_cast<void*>(static_cast<intptr_t>(arg_int(args, 0))));
        return null_value();
    });
    add("__cstr", [](Vm&, std::vector<Value>& args) {
        intptr_t address = static_cast<intptr_t>(arg_int(args, 0));
        if (address == 0) throw RuntimeError("null pointer passed to __cstr");
        const char* text = reinterpret_cast<const char*>(address);
        return string_value(text ? std::string(text) : std::string());
    });
    add("__peek_i32", [](Vm&, std::vector<Value>& args) {
        int32_t value = 0;
        intptr_t base = static_cast<intptr_t>(arg_int(args, 0));
        if (base == 0) throw RuntimeError("null pointer passed to __peek_i32");
        char* address = reinterpret_cast<char*>(base) + arg_int(args, 1);
        std::memcpy(&value, address, sizeof value);
        return int_number(value);
    });
    add("__poke_i32", [](Vm&, std::vector<Value>& args) {
        int32_t value = static_cast<int32_t>(arg_int(args, 2));
        intptr_t base = static_cast<intptr_t>(arg_int(args, 0));
        if (base == 0) throw RuntimeError("null pointer passed to __poke_i32");
        char* address = reinterpret_cast<char*>(base) + arg_int(args, 1);
        std::memcpy(address, &value, sizeof value);
        return null_value();
    });
    add("__peek_i64", [](Vm&, std::vector<Value>& args) {
        int64_t value = 0;
        intptr_t base = static_cast<intptr_t>(arg_int(args, 0));
        if (base == 0) throw RuntimeError("null pointer passed to __peek_i64");
        char* address = reinterpret_cast<char*>(base) + arg_int(args, 1);
        std::memcpy(&value, address, sizeof value);
        return int_number(static_cast<long long>(value));
    });
    add("__poke_i64", [](Vm&, std::vector<Value>& args) {
        int64_t value = static_cast<int64_t>(arg_int(args, 2));
        intptr_t base = static_cast<intptr_t>(arg_int(args, 0));
        if (base == 0) throw RuntimeError("null pointer passed to __poke_i64");
        char* address = reinterpret_cast<char*>(base) + arg_int(args, 1);
        std::memcpy(address, &value, sizeof value);
        return null_value();
    });
    add("__peek_f32", [](Vm&, std::vector<Value>& args) {
        float value = 0;
        intptr_t base = static_cast<intptr_t>(arg_int(args, 0));
        if (base == 0) throw RuntimeError("null pointer passed to __peek_f32");
        char* address = reinterpret_cast<char*>(base) + arg_int(args, 1);
        std::memcpy(&value, address, sizeof value);
        return float_number(value);
    });
    add("__poke_f32", [](Vm&, std::vector<Value>& args) {
        float value = static_cast<float>(arg_double(args, 2));
        intptr_t base = static_cast<intptr_t>(arg_int(args, 0));
        if (base == 0) throw RuntimeError("null pointer passed to __poke_f32");
        char* address = reinterpret_cast<char*>(base) + arg_int(args, 1);
        std::memcpy(address, &value, sizeof value);
        return null_value();
    });
    add("__peek_f64", [](Vm&, std::vector<Value>& args) {
        double value = 0;
        intptr_t base = static_cast<intptr_t>(arg_int(args, 0));
        if (base == 0) throw RuntimeError("null pointer passed to __peek_f64");
        char* address = reinterpret_cast<char*>(base) + arg_int(args, 1);
        std::memcpy(&value, address, sizeof value);
        return float_number(value);
    });
    add("__poke_f64", [](Vm&, std::vector<Value>& args) {
        double value = arg_double(args, 2);
        intptr_t base = static_cast<intptr_t>(arg_int(args, 0));
        if (base == 0) throw RuntimeError("null pointer passed to __poke_f64");
        char* address = reinterpret_cast<char*>(base) + arg_int(args, 1);
        std::memcpy(address, &value, sizeof value);
        return null_value();
    });
}

}

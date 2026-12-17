#include "jaco/Builtins.hpp"

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <atomic>
#include <sstream>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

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

std::string kind_name(ValueKind kind) {
    switch (kind) {
        case ValueKind::Null: return "null";
        case ValueKind::Bool: return "bool";
        case ValueKind::Int: return "int";
        case ValueKind::Float: return "float";
        case ValueKind::String: return "string";
        case ValueKind::Array: return "array";
        case ValueKind::Object: return "object";
        case ValueKind::Class: return "class";
        case ValueKind::Function: return "function";
        case ValueKind::Native: return "native";
        case ValueKind::Reference: return "reference";
    }
    return "unknown";
}

// Process-wide handles for the concurrency primitives. A worker thread gets
// its own Vm; these ids are what crosses between threads (an integer in a
// Value, or inside a std class). The registry is never destroyed because
// worker threads may still be running at process exit.
struct WorkerHandle {
    std::thread thread;
    std::shared_ptr<Value> result;
};

struct ConcurrencyRegistry {
    std::mutex mutex;
    std::unordered_map<long long, WorkerHandle> threads;
    std::unordered_map<long long, std::shared_ptr<std::mutex>> mutexes;
    std::unordered_map<long long, std::shared_ptr<std::condition_variable>> conditions;
    std::unordered_map<long long, std::shared_ptr<std::atomic<long long>>> atomics;
    long long next_id = 1;
};

ConcurrencyRegistry& concurrency_registry() {
    static ConcurrencyRegistry* registry = new ConcurrencyRegistry();
    return *registry;
}

std::shared_ptr<std::mutex> find_mutex(long long id) {
    ConcurrencyRegistry& registry = concurrency_registry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto found = registry.mutexes.find(id);
    return found == registry.mutexes.end() ? nullptr : found->second;
}

std::shared_ptr<std::condition_variable> find_condition(long long id) {
    ConcurrencyRegistry& registry = concurrency_registry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto found = registry.conditions.find(id);
    return found == registry.conditions.end() ? nullptr : found->second;
}

std::shared_ptr<std::atomic<long long>> find_atomic(long long id) {
    ConcurrencyRegistry& registry = concurrency_registry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto found = registry.atomics.find(id);
    return found == registry.atomics.end() ? nullptr : found->second;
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
    add("__type", [](Vm&, std::vector<Value>& args) {
        return string_value(kind_name(args.empty() ? ValueKind::Null : args[0].kind));
    });
    add("__byte_at", [](Vm&, std::vector<Value>& args) {
        // the byte at an index of a string, -1 out of range (UTF-8 is bytes)
        std::string text = arg_string(args, 0);
        long long index = arg_int(args, 1);
        if (index < 0 || index >= static_cast<long long>(text.size())) {
            return int_number(-1);
        }
        return int_number(static_cast<unsigned char>(text[static_cast<size_t>(index)]));
    });
    add("__time_ms", [](Vm&, std::vector<Value>&) {
        auto since_epoch = std::chrono::system_clock::now().time_since_epoch();
        auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(since_epoch).count();
        return int_number(static_cast<__int128>(millis));
    });
    add("__sleep_ms", [](Vm&, std::vector<Value>& args) {
        long long millis = arg_int(args, 0);
        if (millis > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(millis));
        }
        return null_value();
    });

    // Concurrency. A spawned thread owns a fresh Vm (its own stack, frames and
    // a snapshot of the globals) and shares only the immutable program and the
    // values passed to it; a channel built on the mutex/condition primitives
    // below is how values move between threads. Sharing a mutable object
    // without a channel is a data race, and the cycle collector is still
    // single-threaded (a stop-the-world scheme is the later step).
    add("__thread_spawn", [](Vm& machine, std::vector<Value>& args) -> Value {
        Value callee = args.empty() ? null_value() : args[0];
        std::vector<Value> call_args(args.begin() + (args.empty() ? 0 : 1), args.end());
        auto globals = machine.globals_snapshot();
        auto result = std::make_shared<Value>(null_value());
        ConcurrencyRegistry& registry = concurrency_registry();
        std::lock_guard<std::mutex> lock(registry.mutex);
        long long id = registry.next_id++;
        registry.threads[id] = WorkerHandle{
            std::thread([callee, call_args, globals, result]() {
                try {
                    Vm worker;
                    worker.import_globals(globals);
                    *result = worker.invoke(callee, call_args);
                } catch (const std::exception& error) {
                    std::cerr << "error: " << error.what() << std::endl;
                }
            }),
            result};
        return int_number(id);
    });
    add("__thread_join", [](Vm&, std::vector<Value>& args) -> Value {
        long long id = arg_int(args, 0);
        WorkerHandle handle;
        {
            ConcurrencyRegistry& registry = concurrency_registry();
            std::lock_guard<std::mutex> lock(registry.mutex);
            auto found = registry.threads.find(id);
            if (found == registry.threads.end()) {
                return null_value();
            }
            handle = std::move(found->second);
            registry.threads.erase(found);
        }
        // the registry lock is released before joining, or the worker could
        // never finish while another spawn waits
        if (handle.thread.joinable()) {
            handle.thread.join();
        }
        return handle.result ? *handle.result : null_value();
    });
    add("__mutex_new", [](Vm&, std::vector<Value>&) -> Value {
        ConcurrencyRegistry& registry = concurrency_registry();
        std::lock_guard<std::mutex> lock(registry.mutex);
        long long id = registry.next_id++;
        registry.mutexes[id] = std::make_shared<std::mutex>();
        return int_number(id);
    });
    add("__mutex_lock", [](Vm&, std::vector<Value>& args) -> Value {
        std::shared_ptr<std::mutex> target = find_mutex(arg_int(args, 0));
        if (target) {
            target->lock();
        }
        return null_value();
    });
    add("__mutex_unlock", [](Vm&, std::vector<Value>& args) -> Value {
        std::shared_ptr<std::mutex> target = find_mutex(arg_int(args, 0));
        if (target) {
            target->unlock();
        }
        return null_value();
    });
    add("__mutex_try_lock", [](Vm&, std::vector<Value>& args) -> Value {
        std::shared_ptr<std::mutex> target = find_mutex(arg_int(args, 0));
        return bool_value(target && target->try_lock());
    });
    add("__cond_new", [](Vm&, std::vector<Value>&) -> Value {
        ConcurrencyRegistry& registry = concurrency_registry();
        std::lock_guard<std::mutex> lock(registry.mutex);
        long long id = registry.next_id++;
        registry.conditions[id] = std::make_shared<std::condition_variable>();
        return int_number(id);
    });
    add("__cond_wait", [](Vm&, std::vector<Value>& args) -> Value {
        std::shared_ptr<std::condition_variable> condition = find_condition(arg_int(args, 0));
        std::shared_ptr<std::mutex> target = find_mutex(arg_int(args, 1));
        if (condition && target) {
            // the mutex is already locked by this thread (like pthread_cond_wait)
            std::unique_lock<std::mutex> lock(*target, std::adopt_lock);
            condition->wait(lock);
            lock.release();  // it is locked again when wait returns
        }
        return null_value();
    });
    add("__cond_signal", [](Vm&, std::vector<Value>& args) -> Value {
        std::shared_ptr<std::condition_variable> condition = find_condition(arg_int(args, 0));
        if (condition) {
            condition->notify_one();
        }
        return null_value();
    });
    add("__cond_broadcast", [](Vm&, std::vector<Value>& args) -> Value {
        std::shared_ptr<std::condition_variable> condition = find_condition(arg_int(args, 0));
        if (condition) {
            condition->notify_all();
        }
        return null_value();
    });
    add("__atomic_new", [](Vm&, std::vector<Value>& args) -> Value {
        ConcurrencyRegistry& registry = concurrency_registry();
        std::lock_guard<std::mutex> lock(registry.mutex);
        long long id = registry.next_id++;
        registry.atomics[id] = std::make_shared<std::atomic<long long>>(arg_int(args, 0));
        return int_number(id);
    });
    add("__atomic_load", [](Vm&, std::vector<Value>& args) -> Value {
        std::shared_ptr<std::atomic<long long>> target = find_atomic(arg_int(args, 0));
        return int_number(target ? target->load() : 0);
    });
    add("__atomic_store", [](Vm&, std::vector<Value>& args) -> Value {
        std::shared_ptr<std::atomic<long long>> target = find_atomic(arg_int(args, 0));
        if (target) {
            target->store(arg_int(args, 1));
        }
        return null_value();
    });
    add("__atomic_add", [](Vm&, std::vector<Value>& args) -> Value {
        std::shared_ptr<std::atomic<long long>> target = find_atomic(arg_int(args, 0));
        return int_number(target ? target->fetch_add(arg_int(args, 1)) : 0);
    });
    add("__atomic_exchange", [](Vm&, std::vector<Value>& args) -> Value {
        std::shared_ptr<std::atomic<long long>> target = find_atomic(arg_int(args, 0));
        return int_number(target ? target->exchange(arg_int(args, 1)) : 0);
    });
    add("__atomic_compare_exchange", [](Vm&, std::vector<Value>& args) -> Value {
        std::shared_ptr<std::atomic<long long>> target = find_atomic(arg_int(args, 0));
        long long expected = arg_int(args, 1);
        if (target) {
            target->compare_exchange_strong(expected, arg_int(args, 2));
        }
        return int_number(expected);  // the value that was there
    });
    add("syscall", [](Vm&, std::vector<Value>& args) -> Value {
        long long number = arg_int(args, 0);
        auto pointer_arg = [&args](size_t index) -> char* {
            if (index >= args.size()) {
                return nullptr;
            }
            if (args[index].kind == ValueKind::String && args[index].string_data) {
                return const_cast<char*>(args[index].string_data->c_str());
            }
            return reinterpret_cast<char*>(static_cast<intptr_t>(to_int(args[index])));
        };
        long long first = arg_int(args, 1);
        long long second = arg_int(args, 2);
        long long third = arg_int(args, 3);
        long long fourth = arg_int(args, 4);
        switch (number) {
            case 0: {  // read(fd, buffer, count)
                std::cout.flush();
                char* buffer = pointer_arg(2);
                return int_number(
#ifdef _WIN32
                    _read(static_cast<int>(first), buffer, static_cast<unsigned>(third))
#else
                    ::read(static_cast<int>(first), buffer, static_cast<size_t>(third))
#endif
                );
            }
            case 1: {  // write(fd, buffer, count)
                std::cout.flush();
                char* buffer = pointer_arg(2);
                return int_number(
#ifdef _WIN32
                    _write(static_cast<int>(first), buffer, static_cast<unsigned>(third))
#else
                    ::write(static_cast<int>(first), buffer, static_cast<size_t>(third))
#endif
                );
            }
            case 2: {  // open(path, mode) -> fd, mode 0 read, 1 write, 2 append
                char* path = pointer_arg(1);
                long long mode = second;
#ifdef _WIN32
                int flags = mode == 0 ? _O_RDONLY
                          : mode == 2 ? (_O_WRONLY | _O_CREAT | _O_APPEND)
                                      : (_O_WRONLY | _O_CREAT | _O_TRUNC);
                return int_number(_open(path, flags, 0644));
#else
                int flags = mode == 0 ? O_RDONLY
                          : mode == 2 ? (O_WRONLY | O_CREAT | O_APPEND)
                                      : (O_WRONLY | O_CREAT | O_TRUNC);
                return int_number(::open(path, flags, 0644));
#endif
            }
            case 3:  // close(fd)
#ifdef _WIN32
                return int_number(_close(static_cast<int>(first)));
#else
                return int_number(::close(static_cast<int>(first)));
#endif
            case 4:  // seek(fd, offset, whence)
#ifdef _WIN32
                return int_number(_lseeki64(static_cast<int>(first), second, static_cast<int>(third)));
#else
                return int_number(::lseek(static_cast<int>(first), second, static_cast<int>(third)));
#endif
            case 5: {  // remove(path)
                char* path = pointer_arg(1);
#ifdef _WIN32
                return int_number(_unlink(path));
#else
                return int_number(::unlink(path));
#endif
            }
            case 6: {  // exists(path) -> 0 when it exists
                char* path = pointer_arg(1);
#ifdef _WIN32
                return int_number(_access(path, 0));
#else
                return int_number(::access(path, F_OK));
#endif
            }
            case 7: {  // getcwd(buffer, size)
                char* buffer = pointer_arg(1);
#ifdef _WIN32
                return int_number(_getcwd(buffer, static_cast<int>(second)) == nullptr ? -1 : 0);
#else
                return int_number(::getcwd(buffer, static_cast<size_t>(second)) == nullptr ? -1 : 0);
#endif
            }
            case 8:  // exit(code)
                std::exit(static_cast<int>(first));
            default:
                throw RuntimeError("unknown syscall number " + std::to_string(number));
        }
        (void)fourth;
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
        if (!args.empty() && args[0].kind == ValueKind::String) {
            return args[0];
        }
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

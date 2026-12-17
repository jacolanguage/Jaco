#pragma once

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "jaco/Value.hpp"

namespace Jaco {

class Vm {
public:
    Vm();
    ~Vm();

    int run(const Chunk& program, const std::vector<std::string>& arguments);
    Value invoke(Value callee, std::vector<Value> args);

    Value get_global(const std::string& name) const;
    void set_global(const std::string& name, Value Value);

    // A worker thread runs on its own Vm: the spawner snapshots its globals
    // (functions and classes are shared values) and the worker imports them,
    // so later writes stay per-thread.
    std::unordered_map<std::string, Value> globals_snapshot() const;
    void import_globals(const std::unordered_map<std::string, Value>& values);

    // Safe between runs, never while the VM is executing an instruction.
    void collect_garbage();

private:
    struct CallFrame {
        std::shared_ptr<FunctionProto> proto;
        std::shared_ptr<Frame> frame_pointer;
        size_t program_counter = 0;
        int arg_count = 0;
    };

    std::unordered_map<std::string, Value> global_values;
    std::vector<Value> stack;
    std::vector<CallFrame> frames;
    const Chunk* current_chunk = nullptr;
    Value default_argument_marker;
    int root_provider_id = 0;

    void push(Value Value);
    Value pop();
    Value& peek(int distance = 0);

    Value execute(size_t stop_depth);
    void call_into(Value callee, std::vector<Value> args);
    void setup_function_call(Value callee, const std::vector<Value>& args);
    void construct_class(const Value& callee, const std::vector<Value>& args);
    void apply_defaults(const std::shared_ptr<ClassObject>& klass, const Value& instance);
    std::vector<std::string> all_field_names(const std::shared_ptr<ClassObject>& klass) const;
    Value find_method(const std::shared_ptr<ClassObject>& klass, const std::string& name) const;
    Value bind_method(Value method, Value this_) const;
    Value get_field(Value object, const std::string& name);
    void set_field(Value object, const std::string& name, Value new_value);
    Value get_index(Value object, Value index);
    void set_index(Value object, Value index, Value new_value);
    long long length_of(const Value& object) const;
    Value binary_add(const Value& left, const Value& right);
    Value binary_compare(OpCode op, const Value& left, const Value& right);
    Value cast_value(const Value& input, const std::string& type, int mode);
};

}

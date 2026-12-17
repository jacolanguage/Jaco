#include "jaco/Vm.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <sstream>

#include "jaco/Builtins.hpp"
#include "jaco/Ffi.hpp"
#include "jaco/Gc.hpp"

#ifdef _WIN32
extern "C" char** _environ;
#else
extern "C" char** environ;
#endif

namespace Jaco {

Vm::Vm() {
    install_standard_library(*this);
    install_ffi(*this);
    default_argument_marker = native_value("default", [](Vm&, std::vector<Value>&) {
        return null_value();
    });
    set_global("default", default_argument_marker);
    root_provider_id = gc_add_root_provider([this](GcMarker& marker) {
        for (const Value& value : stack) {
            marker.value(value);
        }
        for (const CallFrame& frame : frames) {
            marker.frame(frame.frame_pointer);
        }
        for (const auto& pair : global_values) {
            marker.value(pair.second);
        }
        marker.value(default_argument_marker);
    });
}

Vm::~Vm() {
    gc_remove_root_provider(root_provider_id);
}

void Vm::collect_garbage() {
    gc_collect();
}

Value Vm::get_global(const std::string& name) const {
    auto found = global_values.find(name);
    return found == global_values.end() ? null_value() : found->second;
}

void Vm::set_global(const std::string& name, Value Value) {
    global_values[name] = Value;
}

std::unordered_map<std::string, Value> Vm::globals_snapshot() const {
    return global_values;
}

void Vm::import_globals(const std::unordered_map<std::string, Value>& values) {
    for (const auto& pair : values) {
        global_values.emplace(pair.first, pair.second);
    }
}

void Vm::push(Value Value) {
    stack.push_back(Value);
}

Value Vm::pop() {
    if (stack.empty()) {
        return null_value();
    }
    Value result = stack.back();
    stack.pop_back();
    return result;
}

Value& Vm::peek(int distance) {
    static Value dummy;
    if (stack.empty() || distance >= static_cast<int>(stack.size())) {
        dummy = null_value();
        return dummy;
    }
    return stack[stack.size() - 1 - distance];
}

namespace {

std::vector<std::string> environment_entries();

}

int Vm::run(const Chunk& program, const std::vector<std::string>& arguments) {
    if (program.entry < 0 || program.entry >= static_cast<int>(program.functions.size())) {
        return 1;
    }
    current_chunk = &program;
    auto entry_proto = program.functions[program.entry];
    auto entry_frame = std::make_shared<Frame>();
    gc_track(entry_frame);
    entry_frame->slots.assign(entry_proto->locals.size(), null_value());
    CallFrame entry_call;
    entry_call.proto = entry_proto;
    entry_call.frame_pointer = entry_frame;
    frames.push_back(entry_call);
    execute(0);

    Value main = get_global("main");
    if (main.kind == ValueKind::Function) {
        size_t param_count = main.function_data->proto->params.size();
        std::vector<Value> args;
        if (param_count >= 2) {
            args.push_back(int_number(static_cast<long long>(arguments.size())));
            std::vector<Value> argv;
            for (const std::string& argument : arguments) {
                argv.push_back(string_value(argument));
            }
            args.push_back(array_value(argv));
        } else if (param_count == 1) {
            args.push_back(int_number(static_cast<long long>(arguments.size())));
        }
        if (param_count >= 3) {
            std::vector<Value> envp;
            for (const std::string& entry : environment_entries()) {
                envp.push_back(string_value(entry));
            }
            args.push_back(array_value(envp));
        }
        Value result = invoke(main, args);
        return static_cast<int>(to_int(result));
    }
    return 0;
}

Value Vm::invoke(Value callee, std::vector<Value> args) {
    size_t base = frames.size();
    call_into(callee, std::move(args));
    if (frames.size() > base) {
        return execute(base);
    }
    return pop();
}

void Vm::call_into(Value callee, std::vector<Value> args) {
    if (callee.kind == ValueKind::Function) {
        setup_function_call(callee, args);
        return;
    }
    if (callee.kind == ValueKind::Native) {
        push(callee.native_data->fn(*this, args));
        return;
    }
    if (callee.kind == ValueKind::Class) {
        construct_class(callee, args);
        return;
    }
    push(null_value());
}

void Vm::setup_function_call(Value callee, const std::vector<Value>& args) {
    auto function = callee.function_data;
    auto new_frame = std::make_shared<Frame>();
    gc_track(new_frame);
    new_frame->parent = function->captured;
    new_frame->slots.assign(function->proto->locals.size(), null_value());
    int offset = function->has_bound_this ? 1 : 0;
    if (offset > 0 && !new_frame->slots.empty()) {
        new_frame->slots[0] = function->bound_this;
    }
    int variadic_index = function->proto->variadic_index;
    size_t fixed_count = variadic_index >= 0 ? static_cast<size_t>(variadic_index) : args.size();
    for (size_t index = 0; index < args.size() && index < fixed_count; index++) {
        size_t slot = static_cast<size_t>(offset) + index;
        if (slot < new_frame->slots.size() && !values_equal(args[index], default_argument_marker)) {
            new_frame->slots[slot] = args[index];
        }
    }
    if (variadic_index >= 0) {
        std::vector<Value> rest;
        if (args.size() > fixed_count) {
            rest.assign(args.begin() + static_cast<long>(fixed_count), args.end());
        }
        size_t slot = static_cast<size_t>(offset) + fixed_count;
        if (slot < new_frame->slots.size()) {
            new_frame->slots[slot] = array_value(std::move(rest));
        }
    }
    CallFrame new_call;
    new_call.proto = function->proto;
    new_call.frame_pointer = new_frame;
    new_call.arg_count = static_cast<int>(args.size());
    frames.push_back(new_call);
}

void Vm::apply_defaults(const std::shared_ptr<ClassObject>& klass, const Value& instance) {
    if (!klass || instance.kind != ValueKind::Object) {
        return;
    }
    if (klass->parent) {
        apply_defaults(klass->parent, instance);
    }
    for (const auto& pair : klass->default_fields) {
        instance.object_data->fields[pair.first] = pair.second;
    }
}

std::vector<std::string> Vm::all_field_names(const std::shared_ptr<ClassObject>& klass) const {
    std::vector<std::string> names;
    if (klass->parent) {
        names = all_field_names(klass->parent);
    }
    for (const std::string& name : klass->field_order) {
        if (std::find(names.begin(), names.end(), name) == names.end()) {
            names.push_back(name);
        }
    }
    return names;
}

void Vm::construct_class(const Value& callee, const std::vector<Value>& args) {
    auto klass = callee.class_data;
    Value instance = object_value(klass);
    apply_defaults(klass, instance);
    if (klass->constructor) {
        Value constructor = function_value(klass->constructor->proto, klass->constructor->captured);
        constructor.function_data->bound_this = instance;
        constructor.function_data->has_bound_this = true;
        setup_function_call(constructor, args);
        return;
    }
    std::vector<std::string> fields = all_field_names(klass);
    for (size_t index = 0; index < args.size() && index < fields.size(); index++) {
        instance.object_data->fields[fields[index]] = args[index];
    }
    push(instance);
}

Value Vm::find_method(const std::shared_ptr<ClassObject>& klass, const std::string& name) const {
    std::shared_ptr<ClassObject> current = klass;
    while (current) {
        auto found = current->methods.find(name);
        if (found != current->methods.end()) {
            return found->second;
        }
        current = current->parent;
    }
    return null_value();
}

Value Vm::bind_method(Value method, Value this_) const {
    if (method.kind != ValueKind::Function) {
        return method;
    }
    Value result = method;
    result.function_data = std::make_shared<FunctionObject>(*method.function_data);
    gc_track(result.function_data);
    result.function_data->bound_this = this_;
    result.function_data->has_bound_this = true;
    return result;
}

Value Vm::get_field(Value object, const std::string& name) {
    if (object.kind == ValueKind::Object) {
        auto found = object.object_data->fields.find(name);
        if (found != object.object_data->fields.end()) {
            return found->second;
        }
        Value method = find_method(object.object_data->klass, name);
        if (method.kind == ValueKind::Function) {
            return bind_method(method, object);
        }
        if (name == "Class" && object.object_data->klass) {
            return string_value(object.object_data->klass->name);
        }
        return null_value();
    }
    if (object.kind == ValueKind::Class) {
        // static methods get the class value as `this`, like instance
        // methods get the object (their first local slot is `this` too)
        Value method = find_method(object.class_data, name);
        return bind_method(method, object);
    }
    if (object.kind == ValueKind::Array) {
        if (name == "Length" || name == "len") {
            return int_number(static_cast<long long>(object.array_data->items.size()));
        }
        return null_value();
    }
    if (object.kind == ValueKind::String) {
        if (name == "Length" || name == "len") {
            return int_number(static_cast<long long>(object.string_data->size()));
        }
        return null_value();
    }
    return null_value();
}

void Vm::set_field(Value object, const std::string& name, Value new_value) {
    if (object.kind == ValueKind::Object) {
        object.object_data->fields[name] = new_value;
    } else if (object.kind == ValueKind::Class) {
        object.class_data->methods[name] = new_value;
    }
}

Value Vm::get_index(Value object, Value index) {
    if (object.kind == ValueKind::Array) {
        long long position = to_int(index);
        long long size = static_cast<long long>(object.array_data->items.size());
        if (position < 0) {
            position += size;
        }
        if (position < 0 || position >= size) {
            return null_value();
        }
        return object.array_data->items[static_cast<size_t>(position)];
    }
    if (object.kind == ValueKind::String) {
        long long position = to_int(index);
        long long size = static_cast<long long>(object.string_data->size());
        if (position < 0) {
            position += size;
        }
        if (position < 0 || position >= size) {
            return null_value();
        }
        return string_value(std::string(1, (*object.string_data)[static_cast<size_t>(position)]));
    }
    if (object.kind == ValueKind::Object) {
        return get_field(object, to_string(index));
    }
    return null_value();
}

void Vm::set_index(Value object, Value index, Value new_value) {
    if (object.kind == ValueKind::Array) {
        long long position = to_int(index);
        long long size = static_cast<long long>(object.array_data->items.size());
        if (position < 0) {
            position += size;
        }
        if (position >= 0 && position < size) {
            object.array_data->items[static_cast<size_t>(position)] = new_value;
        }
        return;
    }
    if (object.kind == ValueKind::Object) {
        object.object_data->fields[to_string(index)] = new_value;
    }
}

long long Vm::length_of(const Value& object) const {
    switch (object.kind) {
        case ValueKind::Array: return static_cast<long long>(object.array_data->items.size());
        case ValueKind::String: return static_cast<long long>(object.string_data->size());
        case ValueKind::Object: return static_cast<long long>(object.object_data->fields.size());
        default: return 0;
    }
}

Value Vm::binary_add(const Value& left, const Value& right) {
    if (left.kind == ValueKind::String || right.kind == ValueKind::String) {
        return string_value(to_string(left) + to_string(right));
    }
    if (left.kind == ValueKind::Array && right.kind == ValueKind::Array) {
        std::vector<Value> items = left.array_data->items;
        items.insert(items.end(), right.array_data->items.begin(), right.array_data->items.end());
        return array_value(items);
    }
    if (left.kind == ValueKind::Int && right.kind == ValueKind::Int) {
        return wide_number(left.int_data + right.int_data);
    }
    return float_number(to_double(left) + to_double(right));
}

Value Vm::binary_compare(OpCode op, const Value& left, const Value& right) {
    if (op == OpCode::Eq) {
        return bool_value(values_equal(left, right));
    }
    if (op == OpCode::Ne) {
        return bool_value(!values_equal(left, right));
    }
    int comparison = 0;
    if (left.kind == ValueKind::String && right.kind == ValueKind::String) {
        comparison = left.string_data->compare(*right.string_data);
        comparison = (comparison > 0) - (comparison < 0);
    } else if (left.kind == ValueKind::Int && right.kind == ValueKind::Int) {
        comparison = (left.int_data > right.int_data) - (left.int_data < right.int_data);
    } else {
        double a = to_double(left);
        double b = to_double(right);
        comparison = (a > b) - (a < b);
    }
    switch (op) {
        case OpCode::Lt: return bool_value(comparison < 0);
        case OpCode::Le: return bool_value(comparison <= 0);
        case OpCode::Gt: return bool_value(comparison > 0);
        case OpCode::Ge: return bool_value(comparison >= 0);
        default: return bool_value(false);
    }
}

namespace {

std::vector<std::string> environment_entries() {
    std::vector<std::string> result;
#ifdef _WIN32
    char** environment = _environ;
#else
    char** environment = environ;
#endif
    for (char** entry = environment; entry && *entry; entry++) {
        result.push_back(*entry);
    }
    return result;
}

__int128 wide_of(const Value& value) {
    switch (value.kind) {
        case ValueKind::Bool: return value.bool_data ? 1 : 0;
        case ValueKind::Int: return value.int_data;
        case ValueKind::Float: return wide_from_double(value.float_data);
        case ValueKind::String: return static_cast<__int128>(std::strtoll(value.string_data->c_str(), nullptr, 10));
        default: return 0;
    }
}

__int128 mask_integer(__int128 value, int bits, bool is_signed) {
    if (bits <= 0 || bits >= 128) {
        return value;
    }
    __int128 mask = (static_cast<__int128>(1) << bits) - 1;
    value &= mask;
    if (is_signed && (value & (static_cast<__int128>(1) << (bits - 1)))) {
        value |= ~mask;
    }
    return value;
}

}

Value Vm::cast_value(const Value& input, const std::string& type, int mode) {
    std::string base = type;
    size_t cut = base.find_first_of("<*[");
    if (cut != std::string::npos) {
        base = base.substr(0, cut);
    }

    if (mode == 2) {
        if (base == "f64" || base == "f32") {
            double number = 0;
            if (input.kind == ValueKind::Float) {
                number = input.float_data;
            } else {
                unsigned long long bits = static_cast<unsigned long long>(wide_of(input));
                std::memcpy(&number, &bits, sizeof number);
            }
            if (base == "f32") {
                number = static_cast<double>(static_cast<float>(number));
            }
            return float_number(number);
        }
        int bits = 64;
        bool is_signed = true;
        if (base.size() > 1 && (base[0] == 'i' || base[0] == 'u')) {
            try { bits = std::stoi(base.substr(1)); } catch (...) { bits = 64; }
            is_signed = base[0] == 'i';
        }
        unsigned long long raw = 0;
        if (input.kind == ValueKind::Float) {
            double number = input.float_data;
            std::memcpy(&raw, &number, sizeof raw);
        } else {
            raw = static_cast<unsigned long long>(wide_of(input));
        }
        return wide_number(mask_integer(static_cast<__int128>(raw), bits, is_signed), bits, is_signed);
    }

    if (mode == 1 && input.kind == ValueKind::Object && input.object_data && input.object_data->klass) {
        std::shared_ptr<ClassObject> klass = input.object_data->klass;
        while (klass) {
            if (klass->name == base) {
                return input;
            }
            klass = klass->parent;
        }
        return null_value();
    }

    if (base == "bool") {
        return bool_value(truthy(input));
    }
    if (base.size() > 1 && (base[0] == 'i' || base[0] == 'u') &&
        std::isdigit(static_cast<unsigned char>(base[1]))) {
        int bits = 64;
        try { bits = std::stoi(base.substr(1)); } catch (...) { bits = 64; }
        bool is_signed = base[0] == 'i';
        return wide_number(mask_integer(wide_of(input), bits, is_signed), bits, is_signed);
    }
    if (base == "f32") {
        return float_number(static_cast<double>(static_cast<float>(to_double(input))));
    }
    if (base == "f64" || base == "float" || base == "double") {
        return float_number(to_double(input));
    }
    if (base == "string") {
        return string_value(to_string(input));
    }
    if (base == "char") {
        return string_value(std::string(1, static_cast<char>(to_int(input))));
    }
    return input;
}

Value Vm::execute(size_t stop_depth) {
    while (frames.size() > stop_depth) {
        if (gc_should_collect()) {
            gc_collect();
        }
        Instruction inst;
        {
            CallFrame& current_frame = frames.back();
            if (current_frame.program_counter >= current_frame.proto->code.size()) {
                frames.pop_back();
                if (frames.size() <= stop_depth) {
                    return null_value();
                }
                push(null_value());
                continue;
            }
            inst = current_frame.proto->code[current_frame.program_counter++];
        }
        try {
        switch (inst.op) {
            case OpCode::Constant: {
                const Constant& c = frames.back().proto->constants[inst.operand];
                if (c.kind_value == ConstantKind::Int) push(wide_number(c.int_value));
                else if (c.kind_value == ConstantKind::Float) push(float_number(c.float_value));
                else push(string_value(c.string_value));
                break;
            }
            case OpCode::Null: push(null_value()); break;
            case OpCode::True: push(bool_value(true)); break;
            case OpCode::False: push(bool_value(false)); break;
            case OpCode::Pop: pop(); break;
            case OpCode::Dup: push(peek()); break;
            case OpCode::Dup2: {
                Value first = peek(1);
                Value second = peek(0);
                push(first);
                push(second);
                break;
            }
            case OpCode::Swap: {
                if (stack.size() >= 2) {
                    std::swap(stack[stack.size() - 1], stack[stack.size() - 2]);
                }
                break;
            }
            case OpCode::GetLocal: {
                auto target = frames.back().frame_pointer;
                for (int depth = 0; depth < inst.operand && target; depth++) {
                    target = target->parent;
                }
                if (!target || inst.operand2 < 0 || inst.operand2 >= static_cast<int>(target->slots.size())) {
                    push(null_value());
                } else {
                    push(target->slots[inst.operand2]);
                }
                break;
            }
            case OpCode::SetLocal: {
                auto target = frames.back().frame_pointer;
                for (int depth = 0; depth < inst.operand && target; depth++) {
                    target = target->parent;
                }
                if (target && inst.operand2 >= 0 && inst.operand2 < static_cast<int>(target->slots.size())) {
                    target->slots[inst.operand2] = peek();
                }
                break;
            }
            case OpCode::GetRef: {
                auto target = frames.back().frame_pointer;
                for (int depth = 0; depth < inst.operand && target; depth++) {
                    target = target->parent;
                }
                if (!target || inst.operand2 < 0 ||
                    inst.operand2 >= static_cast<int>(target->slots.size())) {
                    push(null_value());
                } else {
                    push(reference_value(target, inst.operand2));
                }
                break;
            }
            case OpCode::LoadRef: {
                Value ref = pop();
                if (ref.kind != ValueKind::Reference) {
                    push(null_value());
                    break;
                }
                ReferenceObject& data = *ref.reference_data;
                switch (data.target) {
                    case ReferenceObject::Target::Slot:
                        if (data.frame && data.slot >= 0 &&
                            data.slot < static_cast<int>(data.frame->slots.size())) {
                            push(data.frame->slots[data.slot]);
                        } else {
                            push(null_value());
                        }
                        break;
                    case ReferenceObject::Target::Global:
                        push(get_global(data.name));
                        break;
                    case ReferenceObject::Target::Field:
                        push(get_field(data.container, data.name));
                        break;
                    case ReferenceObject::Target::Element:
                        if (data.container.kind == ValueKind::Array && data.index >= 0 &&
                            data.index < static_cast<int>(data.container.array_data->items.size())) {
                            push(data.container.array_data->items[data.index]);
                        } else {
                            push(null_value());
                        }
                        break;
                }
                break;
            }
            case OpCode::StoreRef: {
                Value new_value = pop();
                Value ref = pop();
                if (ref.kind == ValueKind::Reference) {
                    ReferenceObject& data = *ref.reference_data;
                    switch (data.target) {
                        case ReferenceObject::Target::Slot:
                            if (data.frame && data.slot >= 0 &&
                                data.slot < static_cast<int>(data.frame->slots.size())) {
                                data.frame->slots[data.slot] = new_value;
                            }
                            break;
                        case ReferenceObject::Target::Global:
                            global_values[data.name] = new_value;
                            break;
                        case ReferenceObject::Target::Field:
                            set_field(data.container, data.name, new_value);
                            break;
                        case ReferenceObject::Target::Element:
                            if (data.container.kind == ValueKind::Array && data.index >= 0 &&
                                data.index < static_cast<int>(data.container.array_data->items.size())) {
                                data.container.array_data->items[data.index] = new_value;
                            }
                            break;
                    }
                }
                push(new_value);
                break;
            }
            case OpCode::GetGlobalRef: {
                std::string name = frames.back().proto->constants[inst.operand].string_value;
                push(global_reference_value(name));
                break;
            }
            case OpCode::GetFieldRef: {
                Value object = pop();
                std::string name = frames.back().proto->constants[inst.operand].string_value;
                push(field_reference_value(object, name));
                break;
            }
            case OpCode::GetIndexRef: {
                Value index = pop();
                Value container = pop();
                if (container.kind == ValueKind::Array) {
                    push(element_reference_value(container, static_cast<int>(to_int(index))));
                } else {
                    push(null_value());
                }
                break;
            }
            case OpCode::GetGlobal: {
                std::string name = frames.back().proto->constants[inst.operand].string_value;
                push(get_global(name));
                break;
            }
            case OpCode::DefineGlobal: {
                std::string name = frames.back().proto->constants[inst.operand].string_value;
                global_values[name] = pop();
                break;
            }
            case OpCode::SetGlobal: {
                std::string name = frames.back().proto->constants[inst.operand].string_value;
                global_values[name] = peek();
                break;
            }
            case OpCode::GetField: {
                Value object = pop();
                std::string name = frames.back().proto->constants[inst.operand].string_value;
                push(get_field(object, name));
                break;
            }
            case OpCode::SetField: {
                std::string name = frames.back().proto->constants[inst.operand].string_value;
                Value new_value = pop();
                Value object = pop();
                set_field(object, name, new_value);
                push(new_value);
                break;
            }
            case OpCode::GetIndex: {
                Value index = pop();
                Value object = pop();
                push(get_index(object, index));
                break;
            }
            case OpCode::SetIndex: {
                Value new_value = pop();
                Value index = pop();
                Value object = pop();
                set_index(object, index, new_value);
                push(new_value);
                break;
            }
            case OpCode::SuperGet: {
                std::string name = frames.back().proto->constants[inst.operand].string_value;
                Value this_ = pop();
                if (this_.kind == ValueKind::Object && this_.object_data->klass && this_.object_data->klass->parent) {
                    Value method = find_method(this_.object_data->klass->parent, name);
                    if (method.kind == ValueKind::Function) {
                        push(bind_method(method, this_));
                    } else {
                        push(null_value());
                    }
                } else {
                    push(null_value());
                }
                break;
            }
            case OpCode::Add: {
                Value right = pop();
                Value left = pop();
                push(binary_add(left, right));
                break;
            }
            case OpCode::Sub: case OpCode::Mul: case OpCode::Div: case OpCode::Mod: {
                Value right = pop();
                Value left = pop();
                bool both_int = left.kind == ValueKind::Int && right.kind == ValueKind::Int;
                if (inst.op == OpCode::Sub) {
                    push(both_int ? wide_number(left.int_data - right.int_data) : float_number(to_double(left) - to_double(right)));
                } else if (inst.op == OpCode::Mul) {
                    push(both_int ? wide_number(left.int_data * right.int_data) : float_number(to_double(left) * to_double(right)));
                } else if (inst.op == OpCode::Div) {
                    if (both_int) {
                        if (right.int_data == 0) {
                            push(null_value());
                        } else {
                            __int128 quotient = 0;
                            __int128 remainder = 0;
                            wide_divmod(left.int_data, right.int_data, quotient, remainder);
                            push(wide_number(inst.op == OpCode::Div ? quotient : remainder));
                        }
                    } else {
                        double divisor = to_double(right);
                        if (divisor == 0) push(null_value());
                        else push(float_number(to_double(left) / divisor));
                    }
                } else {
                    if (both_int) {
                        if (right.int_data == 0) {
                            push(null_value());
                        } else {
                            __int128 quotient = 0;
                            __int128 remainder = 0;
                            wide_divmod(left.int_data, right.int_data, quotient, remainder);
                            push(wide_number(remainder));
                        }
                    } else {
                        double divisor = to_double(right);
                        if (divisor == 0) push(null_value());
                        else push(float_number(std::fmod(to_double(left), divisor)));
                    }
                }
                break;
            }
            case OpCode::Pow: {
                Value right = pop();
                Value left = pop();
                push(float_number(std::pow(to_double(left), to_double(right))));
                break;
            }
            case OpCode::Neg: {
                Value input = pop();
                if (input.kind == ValueKind::Int) push(wide_number(-input.int_data));
                else push(float_number(-to_double(input)));
                break;
            }
            case OpCode::Not: push(bool_value(!truthy(pop()))); break;
            case OpCode::BitNot: push(wide_number(~wide_of(pop()))); break;
            case OpCode::BitAnd: { __int128 b = wide_of(pop()), a = wide_of(pop()); push(wide_number(a & b)); break; }
            case OpCode::BitOr: { __int128 b = wide_of(pop()), a = wide_of(pop()); push(wide_number(a | b)); break; }
            case OpCode::BitXor: { __int128 b = wide_of(pop()), a = wide_of(pop()); push(wide_number(a ^ b)); break; }
            case OpCode::Shl: { __int128 b = wide_of(pop()), a = wide_of(pop()); push(wide_number(a << (static_cast<int>(b) & 127))); break; }
            case OpCode::Shr: { __int128 b = wide_of(pop()), a = wide_of(pop()); push(wide_number(a >> (static_cast<int>(b) & 127))); break; }
            case OpCode::Eq: case OpCode::Ne: case OpCode::Lt: case OpCode::Le: case OpCode::Gt: case OpCode::Ge: {
                Value right = pop();
                Value left = pop();
                push(binary_compare(inst.op, left, right));
                break;
            }
            case OpCode::Jump:
            case OpCode::Loop:
                frames.back().program_counter = static_cast<size_t>(inst.operand);
                break;
            case OpCode::JumpIfFalse: {
                Value condition = pop();
                if (!truthy(condition)) frames.back().program_counter = static_cast<size_t>(inst.operand);
                break;
            }
            case OpCode::JumpIfTrue: {
                Value condition = pop();
                if (truthy(condition)) frames.back().program_counter = static_cast<size_t>(inst.operand);
                break;
            }
            case OpCode::Call: {
                std::vector<Value> args(static_cast<size_t>(inst.operand));
                for (int index = inst.operand - 1; index >= 0; index--) {
                    args[static_cast<size_t>(index)] = pop();
                }
                Value callee = pop();
                call_into(callee, std::move(args));
                break;
            }
            case OpCode::Return: {
                Value result = pop();
                frames.pop_back();
                if (frames.size() <= stop_depth) {
                    return result;
                }
                push(result);
                break;
            }
            case OpCode::Argc:
                push(int_number(frames.back().arg_count));
                break;
            case OpCode::MakeArray: {
                std::vector<Value> items(static_cast<size_t>(inst.operand));
                for (int index = inst.operand - 1; index >= 0; index--) {
                    items[static_cast<size_t>(index)] = pop();
                }
                push(array_value(std::move(items)));
                break;
            }
            case OpCode::MakeRange: {
                long long high = to_int(pop());
                long long low = to_int(pop());
                std::vector<Value> items;
                if (low <= high) {
                    for (long long number = low; number <= high; number++) items.push_back(int_number(number));
                } else {
                    for (long long number = low; number >= high; number--) items.push_back(int_number(number));
                }
                push(array_value(std::move(items)));
                break;
            }
            case OpCode::MakeClass: {
                std::string name = frames.back().proto->constants[inst.operand].string_value;
                auto klass = std::make_shared<ClassObject>();
                gc_track(klass);
                klass->name = name;
                push(class_value(klass));
                break;
            }
            case OpCode::Inherit: {
                Value parent = pop();
                if (peek().kind == ValueKind::Class && parent.kind == ValueKind::Class) {
                    peek().class_data->parent = parent.class_data;
                }
                break;
            }
            case OpCode::Method: {
                std::string name = frames.back().proto->constants[inst.operand].string_value;
                Value closure = pop();
                Value class_ = pop();
                if (class_.kind == ValueKind::Class) {
                    if (name == "constructor") {
                        class_.class_data->constructor = closure.function_data;
                        class_.class_data->methods[name] = closure;
                    } else {
                        class_.class_data->methods[name] = closure;
                    }
                }
                break;
            }
            case OpCode::ClassField: {
                std::string name = frames.back().proto->constants[inst.operand].string_value;
                Value initial = pop();
                Value class_ = pop();
                if (class_.kind == ValueKind::Class) {
                    class_.class_data->default_fields[name] = initial;
                    if (std::find(class_.class_data->field_order.begin(), class_.class_data->field_order.end(), name) ==
                        class_.class_data->field_order.end()) {
                        class_.class_data->field_order.push_back(name);
                    }
                }
                break;
            }
            case OpCode::NewInstance: {
                Value class_ = pop();
                if (class_.kind != ValueKind::Class) {
                    push(null_value());
                    break;
                }
                Value instance = object_value(class_.class_data);
                apply_defaults(class_.class_data, instance);
                push(instance);
                break;
            }
            case OpCode::MarkStruct: {
                bool flag = truthy(pop());
                if (peek().kind == ValueKind::Class) {
                    peek().class_data->is_struct = flag;
                }
                break;
            }
            case OpCode::Closure: {
                auto proto = current_chunk->functions[static_cast<size_t>(inst.operand)];
                push(function_value(proto, frames.back().frame_pointer));
                break;
            }
            case OpCode::Length:
                push(int_number(length_of(pop())));
                break;
            case OpCode::Cast: {
                std::string type = frames.back().proto->constants[inst.operand].string_value;
                push(cast_value(pop(), type, inst.operand2));
                break;
            }
        }
        } catch (RuntimeError& error) {
            if (error.line == 0) {
                error.line = inst.line;
                std::ostringstream trace;
                trace << "trace (most recent call first):\n";
                for (size_t index = frames.size(); index > 0; index--) {
                    const CallFrame& frame = frames[index - 1];
                    int frame_line = 0;
                    if (index == frames.size()) {
                        frame_line = inst.line;
                    } else if (frame.program_counter > 0 &&
                               frame.program_counter <= frame.proto->code.size()) {
                        frame_line = frame.proto->code[frame.program_counter - 1].line;
                    }
                    trace << "  " << (frame.proto ? frame.proto->name : std::string("<unknown>"))
                          << " (line " << frame_line << ")\n";
                }
                trace << "stack depth: " << stack.size() << "\n";
                error.trace = trace.str();
            }
            throw;
        }
    }
    return null_value();
}

}

#include "jaco/Compiler.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <functional>
#include <map>
#include <sstream>

namespace Jaco {

namespace {

// `T&[]` is an array whose elements are references; a bare `is_reference`
// flag on an array type does not make the array itself a reference value.
bool is_reference_value(const TypeRef& type) {
    return type.is_reference && !type.is_array;
}

// A library path in an extern declaration is resolved next to the .ja file
// that declares it (walking up the directory tree), so std/raylib can keep its
// DLL and import library beside raylib.ja and still work from any directory.
std::string resolve_declared_library(const std::string& name, const std::string& source_file) {
    if (name.empty() || source_file.empty() || std::filesystem::path(name).is_absolute()) {
        return name;
    }
    std::error_code probe_error;
    std::filesystem::path current = std::filesystem::absolute(source_file, probe_error).parent_path();
    while (!current.empty()) {
        std::filesystem::path candidate = current / name;
        // a library is a file, not a same-named directory
        if (std::filesystem::is_regular_file(candidate, probe_error)) {
            return candidate.string();
        }
        if (!current.has_parent_path() || current.parent_path() == current) {
            break;
        }
        current = current.parent_path();
    }
    return name;
}

std::string join_names(const std::vector<std::string>& parts, const std::string& separator) {
    std::string result;
    for (size_t index = 0; index < parts.size(); index++) {
        if (index > 0) {
            result += separator;
        }
        result += parts[index];
    }
    return result;
}

int EditDistance(const std::string& Left, const std::string& Right) {
    std::vector<int> Previous(Right.size() + 1);
    std::vector<int> Current(Right.size() + 1);
    for (size_t Index = 0; Index <= Right.size(); Index++) {
        Previous[Index] = static_cast<int>(Index);
    }
    for (size_t Row = 1; Row <= Left.size(); Row++) {
        Current[0] = static_cast<int>(Row);
        for (size_t Column = 1; Column <= Right.size(); Column++) {
            int Cost = Left[Row - 1] == Right[Column - 1] ? 0 : 1;
            Current[Column] = std::min({
                Previous[Column] + 1,
                Current[Column - 1] + 1,
                Previous[Column - 1] + Cost
            });
        }
        Previous.swap(Current);
    }
    return Previous[Right.size()];
}

}

Chunk compile_source(const NodePtr& program, int level, std::vector<std::string>* warnings) {
    Compiler instance;
    return instance.compile(program, level, warnings);
}

Chunk Compiler::compile(const NodePtr& program, int level, std::vector<std::string>* warnings) {
    optimization_level = level;
    warnings_out = warnings;
    static const char* native_names[] = {
        "__write", "__writeln", "__ewrite", "__ewriteln", "__input", "__read_line",
        "__read_file", "__write_file", "__exists", "__os", "default", "__bind_extern", "__new_array",
        "__alloc", "__free", "__cstr",
        "__peek_i32", "__poke_i32", "__peek_i64", "__poke_i64",
        "__peek_f32", "__poke_f32", "__peek_f64", "__poke_f64",
        "__pow", "__log", "__exp", "__sin", "__cos", "__tan", "error",
        "__gc_objects", "__gc_collect", "syscall", "__type", "__byte_at", "__time_ms", "__sleep_ms",
        "__thread_spawn", "__thread_join", "__mutex_new", "__mutex_lock", "__mutex_unlock",
        "__mutex_try_lock", "__cond_new", "__cond_wait", "__cond_signal", "__cond_broadcast",
        "__atomic_new", "__atomic_load", "__atomic_store", "__atomic_add",
        "__atomic_exchange", "__atomic_compare_exchange"
    };
    for (const char* name : native_names) {
        global_names.insert(name);
    }
    collect_globals(program->body, "");

    auto module_proto = std::make_shared<FunctionProto>();
    module_proto->name = "<module>";
    output.functions.push_back(module_proto);
    output.entry = 0;

    FunctionState module_state;
    module_state.proto = module_proto;
    functions.push_back(module_state);
    push_scope();

    // One broken top-level item must not hide the others: compile each item,
    // collect its error, restore the module state and continue. Errors inside
    // statements are already collected by compile_statements.
    for (const NodePtr& item : program->body) {
        if (collected_errors.size() >= 20) {
            break;
        }
        FunctionState saved_state = functions[0];
        std::vector<std::string> saved_namespaces = namespace_stack;
        std::vector<std::string> saved_usings = using_namespaces;
        std::string saved_class = current_class;
        std::string saved_context = class_context;
        std::set<std::string> saved_mutables = mutable_fields;
        try {
            compile_item(item);
        } catch (const CompileError& error) {
            if (collected_errors.size() < 20) {
                collected_errors.push_back(error.what());
            }
            functions.resize(1);
            functions[0] = saved_state;
            namespace_stack = saved_namespaces;
            using_namespaces = saved_usings;
            current_class = saved_class;
            class_context = saved_context;
            mutable_fields = saved_mutables;
        }
    }
    if (!collected_errors.empty()) {
        throw CompileErrors(collected_errors);
    }

    emit(OpCode::Null);
    emit(OpCode::Return);
    pop_scope();
    functions.pop_back();
    return output;
}

Compiler::FunctionState& Compiler::current() {
    return functions.back();
}
FunctionProto& Compiler::proto() {
    return *functions.back().proto;
}

int Compiler::code_size() const {
    return static_cast<int>(functions.back().proto->code.size());
}

void Compiler::emit(OpCode op, int operand, int operand2) {
    Instruction inst;
    inst.op = op;
    inst.operand = operand;
    inst.operand2 = operand2;
    inst.line = current_line;
    functions.back().proto->code.push_back(inst);
    if ((op == OpCode::GetLocal || op == OpCode::GetRef) && operand >= 0 &&
        operand < static_cast<int>(functions.size()) && operand2 >= 0) {
        // a read of an outer function's local (a closure) counts there
        functions[functions.size() - 1 - operand].read_slots.insert(operand2);
    }
}

int Compiler::emit_jump(OpCode op) {
    emit(op);
    return code_size() - 1;
}

void Compiler::patch_jump(int index) {
    functions.back().proto->code[index].operand = code_size();
}

int Compiler::add_constant(const Constant& Value) {
    FunctionProto& current_proto = proto();
    for (size_t index = 0; index < current_proto.constants.size(); index++) {
        const Constant& existing = current_proto.constants[index];
        if (existing.kind_value != Value.kind_value) {
            continue;
        }
        if (Value.kind_value == ConstantKind::Int && existing.int_value == Value.int_value) {
            return static_cast<int>(index);
        }
        if (Value.kind_value == ConstantKind::Float && existing.float_value == Value.float_value) {
            return static_cast<int>(index);
        }
        if (Value.kind_value == ConstantKind::String && existing.string_value == Value.string_value) {
            return static_cast<int>(index);
        }
    }
    current_proto.constants.push_back(Value);
    return static_cast<int>(current_proto.constants.size() - 1);
}

int Compiler::string_constant(const std::string& Value) {
    Constant c;
    c.kind_value = ConstantKind::String;
    c.string_value = Value;
    return add_constant(c);
}

int Compiler::int_constant(long long Value) {
    Constant c;
    c.kind_value = ConstantKind::Int;
    c.int_value = Value;
    return add_constant(c);
}

void Compiler::collect_globals(const std::vector<NodePtr>& items, const std::string& prefix) {
    for (const NodePtr& item : items) {
        if (!item) {
            continue;
        }
        switch (item->kind) {
            case NodeKind::FnDecl:
            case NodeKind::StructDecl:
            case NodeKind::ClassDecl:
            case NodeKind::InterfaceDecl:
            case NodeKind::GlobalVar:
                global_names.insert(prefix + item->name);
                if (item->kind == NodeKind::FnDecl) {
                    function_return_types[prefix + item->name] = item->type;
                    std::vector<TypeRef> parameters;
                    for (const Param& parameter : item->params) {
                        parameters.push_back(parameter.type);
                    }
                    function_param_types[prefix + item->name] = parameters;
                }
                if (item->kind == NodeKind::InterfaceDecl) {
                    interface_names.insert(prefix + item->name);
                    interface_names.insert(item->name);
                }
                if (item->kind == NodeKind::StructDecl || item->kind == NodeKind::ClassDecl ||
                    item->kind == NodeKind::InterfaceDecl) {
                    type_names.insert(item->name);
                    class_qualified[item->name] = prefix + item->name;
                    generic_arity[item->name] = static_cast<int>(item->names.size());
                    generic_arity[prefix + item->name] = static_cast<int>(item->names.size());
                    if (!item->text.empty()) {
                        class_parents[prefix + item->name] = prefix + item->text;
                        class_parents[item->name] = item->text;
                    }
                    for (const NodePtr& member : item->children) {
                        if (member->visibility == "private" &&
                            (member->kind == NodeKind::Field || member->kind == NodeKind::FnDecl)) {
                            private_members[prefix + item->name].insert(member->name);
                        }
                        if (member->kind == NodeKind::FnDecl) {
                            class_methods[prefix + item->name].insert(member->name);
                            class_method_returns[prefix + item->name + "." + member->name] = member->type;
                            std::vector<TypeRef> parameters;
                            for (const Param& parameter : member->params) {
                                parameters.push_back(parameter.type);
                            }
                            class_method_params[prefix + item->name + "." + member->name] =
                                parameters;
                            if (member->flag) {
                                static_methods[prefix + item->name].insert(member->name);
                            } else if (member->text == "const") {
                                const_methods[prefix + item->name].insert(member->name);
                            }
                        }
                        if (member->kind != NodeKind::Field) {
                            continue;
                        }
                        if (member->text == "static") {
                            global_names.insert(prefix + item->name + "." + member->name);
                        } else {
                            class_fields[prefix + item->name + "." + member->name] = member->type;
                            class_fields[item->name + "." + member->name] = member->type;
                            class_field_order[prefix + item->name].push_back(member->name);
                            if (prefix + item->name != item->name) {
                                class_field_order[item->name].push_back(member->name);
                            }
                        }
                    }
                }
                break;
            case NodeKind::EnumDecl: {
                type_names.insert(item->name);
                std::vector<std::string> members;
                for (const NodePtr& member : item->children) {
                    global_names.insert(prefix + item->name + "." + member->name);
                    members.push_back(member->name);
                }
                enum_members[prefix + item->name] = members;
                enum_members[item->name] = members;
                break;
            }
            case NodeKind::TypedefDecl:
                type_names.insert(item->name);
                if (!item->type.name.empty() && item->type.name != item->name) {
                    typedef_aliases[item->name] = item->type;
                }
                break;
            case NodeKind::Namespace:
                collect_globals(item->body, prefix + item->name + ".");
                break;
            case NodeKind::Block:
                if (item->text == "extern") {
                    collect_globals(item->body, prefix);
                }
                break;
            default:
                break;
        }
    }
}

void Compiler::check_type(const TypeRef& type, int line) {
    static const std::set<std::string> primitives = {
        "i1", "i2", "i4", "i8", "i16", "i32", "i64", "i128",
        "u1", "u2", "u4", "u8", "u16", "u32", "u64", "u128",
        "f16", "f32", "f64", "bool", "char", "string", "void", "any", "auto",
        "null", "nullptr", "nullref"
    };
    if (type.is_function) {
        for (const TypeRef& parameter : type.parameters) {
            check_type(parameter, line);
        }
        if (type.result_type) {
            check_type(*type.result_type, line);
        }
        return;
    }
    if (type.name.empty()) {
        return;
    }
    if (!primitives.count(type.name) && !type_names.count(type.name) &&
        !current_generics.count(type.name)) {
        std::string suggestion = suggest_name(type.name, true);
        std::string message = "line " + std::to_string(line) + ": unknown type '" + type.name + "'";
        if (!suggestion.empty()) {
            message += " (did you mean '" + suggestion + "'?)";
        }
        throw CompileError(message);
    }
    if (!type.arguments.empty()) {
        auto arity = generic_arity.find(type.name);
        if (arity == generic_arity.end()) {
            throw CompileError("line " + std::to_string(line) + ": type '" + type.name +
                               "' is not generic");
        }
        if (static_cast<int>(type.arguments.size()) != arity->second) {
            throw CompileError("line " + std::to_string(line) + ": generic type '" + type.name +
                               "' expects " + std::to_string(arity->second) +
                               " type argument(s), got " + std::to_string(type.arguments.size()));
        }
    }
    for (const TypeRef& argument : type.arguments) {
        check_type(argument, line);
    }
}

void Compiler::emit_numeric_cast(const TypeRef& type) {
    if (type.is_array || type.pointer_depth > 0 || type.is_reference) {
        return;
    }
    static const std::set<std::string> castable = {
        "i1", "i2", "i4", "i8", "i16", "i32", "i64", "i128",
        "u1", "u2", "u4", "u8", "u16", "u32", "u64", "u128",
        "f16", "f32", "f64", "bool"
    };
    if (!castable.count(type.name)) {
        return;
    }
    emit(OpCode::Cast, string_constant(type.to_string()), 0);
}

TypeRef* Compiler::variable_type(const ResolvedName& resolved) {
    if (resolved.kind_value == ResolvedKind::Local) {
        FunctionState& state = functions[functions.size() - 1 - resolved.depth];
        auto found = state.slot_types.find(resolved.slot);
        return found == state.slot_types.end() ? nullptr : &found->second;
    }
    if (resolved.kind_value == ResolvedKind::Global) {
        auto found = global_types.find(resolved.global_name);
        return found == global_types.end() ? nullptr : &found->second;
    }
    if (resolved.kind_value == ResolvedKind::Field) {
        return field_type(current_class, resolved.member_name);
    }
    if (resolved.kind_value == ResolvedKind::Member) {
        auto found = global_types.find(resolved.global_name);
        return found == global_types.end() ? nullptr : &found->second;
    }
    return nullptr;
}

TypeRef* Compiler::field_type(const std::string& class_name, const std::string& field_name) {
    std::string current_name = class_name;
    for (int depth = 0; depth < 32 && !current_name.empty(); depth++) {
        auto found = class_fields.find(current_name + "." + field_name);
        if (found != class_fields.end()) {
            return &found->second;
        }
        auto parent = class_parents.find(current_name);
        if (parent == class_parents.end()) {
            break;
        }
        current_name = parent->second;
    }
    return nullptr;
}

std::string Compiler::normalize_class(const std::string& name) {
    auto found = class_qualified.find(name);
    return found == class_qualified.end() ? name : found->second;
}

std::string Compiler::private_owner(const std::string& class_name, const std::string& member_name) {
    std::string current_name = normalize_class(class_name);
    for (int depth = 0; depth < 32 && !current_name.empty(); depth++) {
        auto found = private_members.find(current_name);
        if (found != private_members.end() && found->second.count(member_name)) {
            return current_name;
        }
        auto parent = class_parents.find(current_name);
        if (parent == class_parents.end()) {
            break;
        }
        current_name = normalize_class(parent->second);
    }
    return "";
}

void Compiler::check_member_visibility(const std::string& class_name, const std::string& member_name,
                                       int line) {
    if (class_name.empty()) {
        return;
    }
    std::string owner = private_owner(class_name, member_name);
    if (owner.empty() || normalize_class(class_context) == owner) {
        return;
    }
    throw CompileError("line " + std::to_string(line) + ": '" + member_name +
                       "' is private in class '" + owner + "'");
}

void Compiler::check_static_member_visibility(const std::string& resolved_path, int line) {
    // "Ns::Class::member" resolves to "Ns.Class.member"; the class is the
    // longest known class prefix of that path.
    std::string owner_class;
    std::string member_name;
    for (const auto& entry : class_qualified) {
        const std::string& qualified = entry.second;
        if (qualified.size() > owner_class.size() && resolved_path.size() > qualified.size() + 1 &&
            resolved_path.compare(0, qualified.size(), qualified) == 0 &&
            resolved_path[qualified.size()] == '.') {
            owner_class = qualified;
            member_name = resolved_path.substr(qualified.size() + 1);
        }
    }
    if (!owner_class.empty()) {
        check_member_visibility(owner_class, member_name, line);
    }
}

std::string Compiler::method_owner(const std::string& class_name, const std::string& method_name) {
    std::string current_name = normalize_class(class_name);
    for (int depth = 0; depth < 32 && !current_name.empty(); depth++) {
        auto found = class_methods.find(current_name);
        if (found != class_methods.end() && found->second.count(method_name)) {
            return current_name;
        }
        auto parent = class_parents.find(current_name);
        if (parent == class_parents.end()) {
            break;
        }
        current_name = normalize_class(parent->second);
    }
    return "";
}

TypeRef* Compiler::method_return_type(const std::string& class_name, const std::string& method_name) {
    std::string current_name = normalize_class(class_name);
    for (int depth = 0; depth < 32 && !current_name.empty(); depth++) {
        auto found = class_method_returns.find(current_name + "." + method_name);
        if (found != class_method_returns.end()) {
            return &found->second;
        }
        auto parent = class_parents.find(current_name);
        if (parent == class_parents.end()) {
            break;
        }
        current_name = normalize_class(parent->second);
    }
    return nullptr;
}

void Compiler::check_const_method_call(const std::string& class_name, const std::string& method_name,
                                       int line) {
    if (!current().is_const_method) {
        return;
    }
    std::string owner = method_owner(class_name, method_name);
    if (owner.empty()) {
        return;
    }
    auto statics = static_methods.find(owner);
    if (statics != static_methods.end() && statics->second.count(method_name)) {
        return;
    }
    auto found = const_methods.find(owner);
    if (found != const_methods.end() && found->second.count(method_name)) {
        return;
    }
    throw CompileError("line " + std::to_string(line) + ": cannot call non-const method '" +
                       method_name + "' from a const method");
}

bool Compiler::is_known_class(const std::string& name) {
    if (class_qualified.count(name)) {
        return true;
    }
    for (const auto& entry : class_qualified) {
        if (entry.second == name) {
            return true;
        }
    }
    return false;
}

// Storing a known class value into an interface-typed destination: the class
// must implement the interface. Unknown/dynamic values stay lenient.
void Compiler::check_interface_destination(const TypeRef& declared, const NodePtr& value,
                                           int line) {
    if (declared.is_reference || declared.is_array || declared.pointer_depth > 0) {
        return;
    }
    std::string wanted = normalize_class(declared.name);
    if (!interface_names.count(wanted)) {
        return;
    }
    std::optional<TypeRef> actual = expression_type(value);
    if (!actual) {
        return;
    }
    std::string current = normalize_class(actual->name);
    if (!is_known_class(current)) {
        return;
    }
    for (int depth = 0; depth < 32 && !current.empty(); depth++) {
        if (current == wanted) {
            return;
        }
        auto parent = class_parents.find(current);
        if (parent == class_parents.end()) {
            break;
        }
        current = normalize_class(parent->second);
    }
    throw CompileError("line " + std::to_string(line) + ": class '" + actual->name +
                       "' does not implement interface '" + declared.name + "'");
}

// True when the class (or one of its non-interface ancestors) defines the
// method. An interface's declaration does not count as an implementation.
bool Compiler::class_provides(const std::string& class_name, const std::string& method) {
    std::string current = normalize_class(class_name);
    for (int depth = 0; depth < 32 && !current.empty(); depth++) {
        if (interface_names.count(current)) {
            return false;
        }
        auto found = class_methods.find(current);
        if (found != class_methods.end() && found->second.count(method)) {
            return true;
        }
        auto parent = class_parents.find(current);
        if (parent == class_parents.end()) {
            return false;
        }
        current = normalize_class(parent->second);
    }
    return false;
}

void Compiler::check_known_member(const TypeRef& base_type, const std::string& member_name,
                                  int line) {
    // an array's .Length is built in; only a plain class value has members
    if (base_type.is_array || !is_known_class(base_type.name) || member_name == "Class") {
        return;
    }
    if (field_type(base_type.name, member_name) != nullptr) {
        return;
    }
    if (!method_owner(base_type.name, member_name).empty()) {
        return;
    }
    warn(line, "class '" + base_type.name + "' has no member '" + member_name + "'");
}

std::optional<TypeRef> Compiler::element_type(const TypeRef& container) {
    if (container.is_array) {
        TypeRef element = container;
        element.is_array = false;
        element.pointer_depth = 0;
        return element;
    }
    if (container.arguments.size() == 1 && field_type(container.name, "items")) {
        return container.arguments[0];
    }
    return std::nullopt;
}

std::optional<TypeRef> Compiler::expression_type(const NodePtr& expression) {
    if (!expression) {
        return std::nullopt;
    }
    switch (expression->kind) {
        case NodeKind::Ident: {
            ResolvedName resolved = resolve_name(expression->name);
            TypeRef* declared = variable_type(resolved);
            if (declared) {
                return *declared;
            }
            return std::nullopt;
        }
        case NodeKind::Member: {
            std::vector<std::string> path = flatten_path(expression);
            if (path.size() > 1) {
                std::string joined = join_names(path, ".");
                auto global = global_types.find(joined);
                if (global != global_types.end()) {
                    return global->second;
                }
            }
            std::optional<TypeRef> base = expression_type(expression->children[0]);
            if (!base) {
                return std::nullopt;
            }
            TypeRef* declared = field_type(base->name, expression->name);
            if (declared) {
                return *declared;
            }
            TypeRef* returned = method_return_type(base->name, expression->name);
            if (returned) {
                return *returned;
            }
            return std::nullopt;
        }
        case NodeKind::Binary: {
            if (expression->children.size() < 2) {
                return std::nullopt;
            }
            std::optional<TypeRef> left = expression_type(expression->children[0]);
            if (!left) {
                return std::nullopt;
            }
            TypeRef* returned = method_return_type(left->name, "operator" + expression->text);
            if (returned) {
                return *returned;
            }
            return std::nullopt;
        }
        case NodeKind::ObjectLit:
        case NodeKind::Cast:
            return expression->type;
        case NodeKind::Call: {
            if (expression->children.empty() ||
                expression->children[0]->kind != NodeKind::Ident) {
                return std::nullopt;
            }
            const std::string& callee = expression->children[0]->name;
            ResolvedName resolved = resolve_name(callee);
            if (resolved.kind_value != ResolvedKind::Global) {
                return std::nullopt;
            }
            // a constructor call has the class type of its result
            if (is_known_class(resolved.global_name)) {
                TypeRef type;
                type.name = resolved.global_name;
                return type;
            }
            auto returned = function_return_types.find(resolved.global_name);
            if (returned != function_return_types.end()) {
                return returned->second;
            }
            return std::nullopt;
        }
        case NodeKind::Index: {
            std::optional<TypeRef> container = expression_type(expression->children[0]);
            if (!container) {
                return std::nullopt;
            }
            return element_type(*container);
        }
        case NodeKind::Unary: {
            if (expression->children.empty()) {
                return std::nullopt;
            }
            std::optional<TypeRef> inner = expression_type(expression->children[0]);
            if (!inner) {
                return std::nullopt;
            }
            if (expression->text == "&") {
                TypeRef pointer = *inner;
                pointer.pointer_depth++;
                return pointer;
            }
            if (expression->text == "*") {
                if (inner->pointer_depth == 0) {
                    return std::nullopt;
                }
                TypeRef pointee = *inner;
                pointee.pointer_depth--;
                return pointee;
            }
            return std::nullopt;
        }
        default:
            return std::nullopt;
    }
}

std::string Compiler::qualified_name(const std::string& name) {
    if (namespace_stack.empty()) {
        return name;
    }
    std::string result;
    for (const std::string& part : namespace_stack) {
        result += part + ".";
    }
    return result + name;
}

std::string Compiler::resolve_global_path(const std::string& name) {
    if (global_names.count(name)) {
        return name;
    }
    for (auto entry = using_namespaces.rbegin(); entry != using_namespaces.rend(); ++entry) {
        std::string candidate = *entry + "." + name;
        if (global_names.count(candidate)) {
            return candidate;
        }
    }
    std::vector<std::string> parts;
    for (const std::string& part : namespace_stack) {
        std::string current;
        for (char character : part) {
            if (character == '.') {
                if (!current.empty()) {
                    parts.push_back(current);
                    current.clear();
                }
            } else {
                current += character;
            }
        }
        if (!current.empty()) {
            parts.push_back(current);
        }
    }
    for (size_t count = parts.size() + 1; count > 0; count--) {
        std::string prefix;
        for (size_t index = 0; index + 1 < count; index++) {
            prefix += parts[index] + ".";
        }
        std::string candidate = prefix + name;
        if (global_names.count(candidate)) {
            return candidate;
        }
    }
    // same last-place std fallback as resolve_name
    if (global_names.count("std." + name)) {
        return "std." + name;
    }
    return "";
}

int Compiler::add_local(const std::string& name) {
    if (!functions.back().scopes.empty()) {
        auto& scope = functions.back().scopes.back();
        auto found = scope.find(name);
        if (found != scope.end()) {
            return found->second;
        }
    }
    auto& locals = functions.back().proto->locals;
    locals.push_back(name);
    int slot = static_cast<int>(locals.size() - 1);
    functions.back().slot_lines[slot] = current_line;
    if (!functions.back().scopes.empty()) {
        functions.back().scopes.back()[name] = slot;
    }
    return slot;
}

void Compiler::push_scope() {
    functions.back().scopes.push_back({});
}

void Compiler::pop_scope() {
    functions.back().scopes.pop_back();
}

int Compiler::find_local_in_function(const FunctionState& state, const std::string& name) {
    const auto& locals = state.proto->locals;
    for (size_t index = 0; index < locals.size(); index++) {
        if (locals[index] == name) {
            return static_cast<int>(index);
        }
    }
    return -1;
}

std::string Compiler::hidden_name(const std::string& base) {
    hidden_counter++;
    return "$" + base + std::to_string(hidden_counter);
}

Compiler::ResolvedName Compiler::resolve_name(const std::string& name) {
    ResolvedName result;
    for (int depth = 0; depth < static_cast<int>(functions.size()); depth++) {
        const FunctionState& state = functions[functions.size() - 1 - depth];
        for (auto scope = state.scopes.rbegin(); scope != state.scopes.rend(); ++scope) {
            auto found = scope->find(name);
            if (found != scope->end()) {
                result.kind_value = ResolvedKind::Local;
                result.depth = depth;
                result.slot = found->second;
                return result;
            }
        }
    }

    if (!current_class.empty()) {
        std::string candidate = current_class + "." + name;
        if (global_names.count(candidate)) {
            result.kind_value = ResolvedKind::Global;
            result.global_name = candidate;
            return result;
        }
    }

    for (auto entry = using_namespaces.rbegin(); entry != using_namespaces.rend(); ++entry) {
        std::string candidate = *entry + "." + name;
        if (global_names.count(candidate)) {
            result.kind_value = ResolvedKind::Global;
            result.global_name = candidate;
            return result;
        }
    }

    std::vector<std::string> namespace_parts;
    for (const std::string& part : namespace_stack) {
        std::string current;
        for (char character : part) {
            if (character == '.') {
                if (!current.empty()) {
                    namespace_parts.push_back(current);
                    current.clear();
                }
            } else {
                current += character;
            }
        }
        if (!current.empty()) {
            namespace_parts.push_back(current);
        }
    }
    for (size_t count = namespace_parts.size() + 1; count > 0; count--) {
        std::string prefix;
        for (size_t index = 0; index + 1 < count; index++) {
            prefix += namespace_parts[index] + ".";
        }
        std::string candidate = prefix + name;
        if (global_names.count(candidate)) {
            result.kind_value = ResolvedKind::Global;
            result.global_name = candidate;
            return result;
        }
    }

    // std is searched last: an imported standard library name is reachable
    // without its prefix, but never shadows a local, a class member, an
    // explicit using directive or the current namespace.
    if (global_names.count("std." + name)) {
        result.kind_value = ResolvedKind::Global;
        result.global_name = "std." + name;
        return result;
    }
    return result;
}

std::string Compiler::suggest_name(const std::string& name, bool include_types) {
    auto Lower = [](std::string Text) {
        for (char& Character : Text) {
            Character = static_cast<char>(std::tolower(static_cast<unsigned char>(Character)));
        }
        return Text;
    };
    // innermost scope first: those names are the ones the user most likely
    // meant; type names only when the context is a type
    std::vector<std::string> Candidates;
    for (int depth = static_cast<int>(functions.size()) - 1; depth >= 0; depth--) {
        const FunctionState& State = functions[static_cast<size_t>(depth)];
        for (auto scope = State.scopes.rbegin(); scope != State.scopes.rend(); ++scope) {
            for (const auto& entry : *scope) {
                Candidates.push_back(entry.first);
            }
        }
        for (const std::string& Local : State.proto->locals) {
            Candidates.push_back(Local);
        }
    }
    for (const std::string& Global : global_names) {
        Candidates.push_back(Global);
    }
    if (include_types) {
        for (const std::string& Type : type_names) {
            Candidates.push_back(Type);
        }
    }
    std::string Lowered = Lower(name);
    std::string Best;
    int BestDistance = 1 << 20;
    for (const std::string& Candidate : Candidates) {
        if (Candidate == name) {
            continue;
        }
        int Distance = EditDistance(Lowered, Lower(Candidate));
        if (Distance < BestDistance) {
            BestDistance = Distance;
            Best = Candidate;
        }
    }
    // a one- or two-character name only takes an exact (case-folded) match:
    // suggesting something for every single letter is noise
    int Threshold = 0;
    if (name.size() == 3) {
        Threshold = 1;
    } else if (name.size() > 3) {
        Threshold = std::max(2, static_cast<int>(name.size()) / 3);
    }
    if (BestDistance <= Threshold) {
        return Best;
    }
    return "";
}

void Compiler::prescan_locals(const NodePtr& Node) {
    if (!Node) {
        return;
    }
    switch (Node->kind) {
        case NodeKind::FnDecl:
            add_local(Node->name);
            return;
        case NodeKind::Lambda:
            return;
        case NodeKind::LetStmt:
            add_local(Node->name);
            break;
        case NodeKind::ForeachStmt:
            for (const std::string& name : Node->names) {
                add_local(name);
            }
            break;
        case NodeKind::StructDecl:
        case NodeKind::ClassDecl:
        case NodeKind::EnumDecl:
        case NodeKind::TypedefDecl:
            return;
        default:
            break;
    }
    for (const NodePtr& child : Node->children) {
        prescan_locals(child);
    }
    for (const NodePtr& child : Node->body) {
        prescan_locals(child);
    }
}

void Compiler::push_loop(bool is_switch) {
    LoopState state;
    state.is_switch = is_switch;
    current().loops.push_back(state);
}

void Compiler::pop_loop() {
    current().loops.pop_back();
}

Compiler::LoopState& Compiler::loop() {
    return current().loops.back();
}

void Compiler::compile_break() {
    for (auto it = current().loops.rbegin(); it != current().loops.rend(); ++it) {
        it->break_jumps.push_back(emit_jump(OpCode::Jump));
        return;
    }
}

void Compiler::compile_continue() {
    for (auto it = current().loops.rbegin(); it != current().loops.rend(); ++it) {
        if (!it->is_switch) {
            it->continue_jumps.push_back(emit_jump(OpCode::Jump));
            return;
        }
    }
}

// true when control cannot reach the statement after `statement` (it always
// returns, breaks or continues on every path). conservative by design: loops
// are not assumed to terminate and a switch only counts when every clause ends
// in a return and a default exists.
bool Compiler::statement_returns(const NodePtr& statement) {
    if (!statement) {
        return false;
    }
    switch (statement->kind) {
        case NodeKind::ReturnStmt:
        case NodeKind::BreakStmt:
        case NodeKind::ContinueStmt:
            return true;
        case NodeKind::Block:
            for (const NodePtr& inner : statement->body) {
                if (statement_returns(inner)) {
                    return true;
                }
            }
            return false;
        case NodeKind::IfStmt:
            if (statement->children.size() < 3 || !statement->children[2]) {
                return false;
            }
            return statement_returns(statement->children[1]) &&
                   statement_returns(statement->children[2]);
        case NodeKind::MatchStmt: {
            bool has_wildcard = false;
            for (const NodePtr& arm : statement->body) {
                NodePtr pattern = arm->children[0];
                if (pattern->kind == NodeKind::Ident && pattern->name == "_") {
                    has_wildcard = true;
                }
                if (!statement_returns(arm->children[1])) {
                    return false;
                }
            }
            return has_wildcard && !statement->body.empty();
        }
        case NodeKind::SwitchStmt: {
            // walk clauses backwards: a clause that does not end in a return
            // falls through into the next one (or exits on break)
            bool has_default = false;
            bool following_returns = false;
            bool all_return = true;
            for (auto it = statement->body.rbegin(); it != statement->body.rend(); ++it) {
                const NodePtr& case_ = *it;
                if (case_->children.empty() || !case_->children[0]) {
                    has_default = true;
                }
                bool clause_returns = following_returns;
                if (!case_->body.empty()) {
                    const NodePtr& last = case_->body.back();
                    if (last->kind == NodeKind::BreakStmt) {
                        clause_returns = false;
                    } else if (statement_returns(last)) {
                        clause_returns = true;
                    }
                }
                if (!clause_returns) {
                    all_return = false;
                }
                following_returns = clause_returns;
            }
            return has_default && all_return;
        }
        default:
            return false;
    }
}

void Compiler::compile_item(const NodePtr& item) {
    if (!item) {
        return;
    }
    current_line = item->line;
    switch (item->kind) {
        case NodeKind::Import:
            break;
        case NodeKind::Namespace: {
            namespace_stack.push_back(item->name);
            size_t using_mark = using_namespaces.size();
            for (const NodePtr& inner : item->body) {
                compile_item(inner);
            }
            using_namespaces.resize(using_mark);
            namespace_stack.pop_back();
            break;
        }
        case NodeKind::UsingDirective:
            using_namespaces.push_back(item->name);
            break;
        case NodeKind::FnDecl: {
            if (item->flag) {
                if (item->text.empty()) {
                    break;
                }
                emit_extern_binding(item);
                break;
            }
            int proto_index = compile_function(item, false, false);
            emit(OpCode::Closure, proto_index);
            emit(OpCode::DefineGlobal, string_constant(qualified_name(item->name)));
            break;
        }
        case NodeKind::StructDecl:
            compile_class(item, true);
            break;
        case NodeKind::ClassDecl:
            compile_class(item, false);
            break;
        case NodeKind::InterfaceDecl:
            compile_class(item, false);
            break;
        case NodeKind::EnumDecl:
            compile_enum(item);
            break;
        case NodeKind::TypedefDecl:
            break;
        case NodeKind::GlobalVar: {
            if (!item->children.empty()) {
                if (is_reference_value(item->type)) {
                    // `T& g = x` binds the global to x instead of copying it
                    compile_reference(item->children[0]);
                } else {
                    compile_expression(item->children[0]);
                }
            } else {
                emit(OpCode::Null);
            }
            global_types[qualified_name(item->name)] = item->type;
            emit_numeric_cast(item->type);
            emit(OpCode::DefineGlobal, string_constant(qualified_name(item->name)));
            break;
        }
        default:
            compile_statement(item);
            break;
    }
}

void Compiler::warn(int line, const std::string& message) {
    if (!warnings_out) {
        return;
    }
    warnings_out->push_back("line " + std::to_string(line) + ": " + message);
}

void Compiler::check_shadowing(const std::string& name, int line) {
    if (name.empty() || name[0] == '$' || name == "this") {
        return;
    }
    for (int depth = 0; depth < static_cast<int>(functions.size()); depth++) {
        const FunctionState& state = functions[functions.size() - 1 - depth];
        for (const auto& scope : state.scopes) {
            if (scope.count(name)) {
                warn(line, "declaration of '" + name + "' shadows an earlier declaration");
                return;
            }
        }
    }
}

bool Compiler::statement_terminates(const NodePtr& statement) {
    if (!statement) {
        return false;
    }
    switch (statement->kind) {
        case NodeKind::ReturnStmt:
        case NodeKind::BreakStmt:
        case NodeKind::ContinueStmt:
            return true;
        case NodeKind::Block:
            return !statement->body.empty() && statement_terminates(statement->body.back());
        default:
            return false;
    }
}

void Compiler::compile_statements(const std::vector<NodePtr>& statements) {
    bool terminated = false;
    for (const NodePtr& statement : statements) {
        if (terminated) {
            warn(statement->line, "unreachable code");
            terminated = false;
        }
        // one broken statement must not hide the rest of the block: record
        // the error, restore the compiler state and keep going
        size_t saved_function_count = functions.size();
        FunctionState saved_state = functions.back();
        std::vector<std::string> saved_namespaces = namespace_stack;
        std::vector<std::string> saved_usings = using_namespaces;
        std::string saved_class = current_class;
        std::string saved_context = class_context;
        std::set<std::string> saved_mutables = mutable_fields;
        try {
            compile_statement(statement);
        } catch (const CompileError& error) {
            if (collected_errors.size() < 20) {
                collected_errors.push_back(error.what());
            }
            functions.resize(saved_function_count);
            functions.back() = saved_state;
            namespace_stack = saved_namespaces;
            using_namespaces = saved_usings;
            current_class = saved_class;
            class_context = saved_context;
            mutable_fields = saved_mutables;
        }
        if (statement_terminates(statement)) {
            terminated = true;
        }
    }
}

void Compiler::compile_block(const NodePtr& block) {
    push_scope();
    size_t using_mark = using_namespaces.size();
    compile_statements(block->body);
    using_namespaces.resize(using_mark);
    pop_scope();
}

void Compiler::compile_statement(const NodePtr& statement) {
    if (!statement) {
        return;
    }
    current_line = statement->line;
    switch (statement->kind) {
        case NodeKind::Block:
            compile_block(statement);
            break;
        case NodeKind::LetStmt: {
            check_type(statement->type, statement->line);
            check_shadowing(statement->name, statement->line);
            if (!statement->children.empty()) {
                check_interface_destination(statement->type, statement->children[0],
                                            statement->line);
            }
            // the initializer is compiled before the new name enters scope, so
            // `queue q = queue()` calls the class, not the half-declared local
            if (!statement->children.empty()) {
                if (is_reference_value(statement->type)) {
                    // `T& r = x` binds r to x instead of copying the value
                    compile_reference(statement->children[0]);
                } else {
                    compile_expression(statement->children[0]);
                }
            } else {
                emit(OpCode::Null);
            }
            int slot = add_local(statement->name);
            current().slot_types[slot] = statement->type;
            if (!statement->children.empty() && statement->type.name == "auto") {
                // auto takes the type of the initializer when it is known;
                // like C++ it deduces the value type, not a reference
                std::optional<TypeRef> inferred = expression_type(statement->children[0]);
                if (inferred) {
                    inferred->is_reference = false;
                    current().slot_types[slot] = *inferred;
                }
            }
            emit_numeric_cast(statement->type);
            emit(OpCode::SetLocal, 0, slot);
            emit(OpCode::Pop);
            break;
        }
        case NodeKind::GlobalVar: {
            if (!statement->children.empty()) {
                if (is_reference_value(statement->type)) {
                    // `T& g = x` binds the global to x instead of copying it
                    compile_reference(statement->children[0]);
                } else {
                    compile_expression(statement->children[0]);
                }
            } else {
                emit(OpCode::Null);
            }
            global_types[qualified_name(statement->name)] = statement->type;
            emit_numeric_cast(statement->type);
            emit(OpCode::DefineGlobal, string_constant(qualified_name(statement->name)));
            break;
        }
        case NodeKind::ExprStmt:
            compile_expression(statement->children[0]);
            emit(OpCode::Pop);
            break;
        case NodeKind::IfStmt: {
            compile_expression(statement->children[0]);
            int else_jump = emit_jump(OpCode::JumpIfFalse);
            compile_block(statement->children[1]);
            if (statement->children[2]) {
                int end_jump = emit_jump(OpCode::Jump);
                patch_jump(else_jump);
                compile_statement(statement->children[2]);
                patch_jump(end_jump);
            } else {
                patch_jump(else_jump);
            }
            break;
        }
        case NodeKind::WhileStmt: {
            int start = code_size();
            push_loop(false);
            compile_expression(statement->children[0]);
            int exit = emit_jump(OpCode::JumpIfFalse);
            compile_block(statement->children[1]);
            emit(OpCode::Loop, start);
            patch_jump(exit);
            for (int jump : loop().break_jumps) {
                patch_jump(jump);
            }
            for (int jump : loop().continue_jumps) {
                functions.back().proto->code[jump].operand = start;
            }
            pop_loop();
            break;
        }
        case NodeKind::DoWhileStmt: {
            int start = code_size();
            push_loop(false);
            compile_block(statement->children[0]);
            int condition_start = code_size();
            for (int jump : loop().continue_jumps) {
                functions.back().proto->code[jump].operand = condition_start;
            }
            compile_expression(statement->children[1]);
            emit(OpCode::JumpIfTrue, start);
            for (int jump : loop().break_jumps) {
                patch_jump(jump);
            }
            pop_loop();
            break;
        }
        case NodeKind::ForStmt: {
            if (statement->children[0]) {
                compile_statement(statement->children[0]);
            }
            int start = code_size();
            push_loop(false);
            if (statement->children[1]) {
                compile_expression(statement->children[1]);
            } else {
                emit(OpCode::True);
            }
            int exit = emit_jump(OpCode::JumpIfFalse);
            compile_block(statement->children[3]);
            int continue_target = code_size();
            if (statement->children[2]) {
                compile_expression(statement->children[2]);
                emit(OpCode::Pop);
            }
            emit(OpCode::Loop, start);
            patch_jump(exit);
            for (int jump : loop().break_jumps) {
                patch_jump(jump);
            }
            for (int jump : loop().continue_jumps) {
                functions.back().proto->code[jump].operand = continue_target;
            }
            pop_loop();
            break;
        }
        case NodeKind::ForeachStmt: {
            int iter_slot = add_local(hidden_name("iter"));
            int index_slot = add_local(hidden_name("index"));
            compile_expression(statement->children[0]);
            emit(OpCode::SetLocal, 0, iter_slot);
            emit(OpCode::Pop);
            emit(OpCode::Constant, int_constant(0));
            emit(OpCode::SetLocal, 0, index_slot);
            emit(OpCode::Pop);
            int start = code_size();
            emit(OpCode::GetLocal, 0, index_slot);
            emit(OpCode::GetLocal, 0, iter_slot);
            emit(OpCode::Length);
            emit(OpCode::Lt);
            int exit = emit_jump(OpCode::JumpIfFalse);
            push_loop(false);
            int first_slot = add_local(statement->names[0]);
            if (statement->names.size() > 1) {
                int second_slot = add_local(statement->names[1]);
                emit(OpCode::GetLocal, 0, index_slot);
                emit(OpCode::SetLocal, 0, first_slot);
                emit(OpCode::Pop);
                emit(OpCode::GetLocal, 0, iter_slot);
                emit(OpCode::GetLocal, 0, index_slot);
                emit(OpCode::GetIndex);
                emit(OpCode::SetLocal, 0, second_slot);
                emit(OpCode::Pop);
            } else {
                emit(OpCode::GetLocal, 0, iter_slot);
                emit(OpCode::GetLocal, 0, index_slot);
                emit(OpCode::GetIndex);
                emit(OpCode::SetLocal, 0, first_slot);
                emit(OpCode::Pop);
            }
            compile_block(statement->children[1]);
            int continue_target = code_size();
            for (int jump : loop().continue_jumps) {
                functions.back().proto->code[jump].operand = continue_target;
            }
            emit(OpCode::GetLocal, 0, index_slot);
            emit(OpCode::Constant, int_constant(1));
            emit(OpCode::Add);
            emit(OpCode::SetLocal, 0, index_slot);
            emit(OpCode::Pop);
            emit(OpCode::Loop, start);
            patch_jump(exit);
            for (int jump : loop().break_jumps) {
                patch_jump(jump);
            }
            pop_loop();
            break;
        }
        case NodeKind::SwitchStmt: {
            int subject_slot = add_local(hidden_name("switch"));
            compile_expression(statement->children[0]);
            emit(OpCode::SetLocal, 0, subject_slot);
            emit(OpCode::Pop);
            push_loop(true);
            std::vector<int> case_jumps;
            int default_jump = -1;
            for (const NodePtr& case_ : statement->body) {
                if (case_->children[0]) {
                    emit(OpCode::GetLocal, 0, subject_slot);
                    compile_expression(case_->children[0]);
                    emit(OpCode::Eq);
                    case_jumps.push_back(emit_jump(OpCode::JumpIfTrue));
                } else {
                    default_jump = emit_jump(OpCode::Jump);
                }
            }
            int end_jump = emit_jump(OpCode::Jump);
            size_t case_index = 0;
            for (const NodePtr& case_ : statement->body) {
                int label = code_size();
                if (case_->children[0]) {
                    patch_jump(case_jumps[case_index]);
                    case_index++;
                } else {
                    patch_jump(default_jump);
                }
                (void)label;
                for (const NodePtr& inner : case_->body) {
                    compile_statement(inner);
                }
            }
            patch_jump(end_jump);
            for (int jump : loop().break_jumps) {
                patch_jump(jump);
            }
            pop_loop();
            break;
        }
        case NodeKind::MatchStmt: {
            int subject_slot = add_local(hidden_name("match"));
            compile_expression(statement->children[0]);
            emit(OpCode::SetLocal, 0, subject_slot);
            emit(OpCode::Pop);
            std::vector<int> end_jumps;
            for (const NodePtr& arm : statement->body) {
                NodePtr pattern = arm->children[0];
                NodePtr body = arm->children[1];
                if (pattern->kind == NodeKind::Ident && pattern->name == "_") {
                    if (body->kind == NodeKind::Block) {
                        compile_block(body);
                    } else {
                        compile_expression(body);
                        emit(OpCode::Pop);
                    }
                    break;
                }
                std::vector<int> next_jumps;
                if (pattern->kind == NodeKind::Range) {
                    emit(OpCode::GetLocal, 0, subject_slot);
                    compile_expression(pattern->children[0]);
                    emit(OpCode::Ge);
                    next_jumps.push_back(emit_jump(OpCode::JumpIfFalse));
                    emit(OpCode::GetLocal, 0, subject_slot);
                    compile_expression(pattern->children[1]);
                    emit(OpCode::Le);
                    next_jumps.push_back(emit_jump(OpCode::JumpIfFalse));
                } else {
                    emit(OpCode::GetLocal, 0, subject_slot);
                    compile_expression(pattern);
                    emit(OpCode::Eq);
                    next_jumps.push_back(emit_jump(OpCode::JumpIfFalse));
                }
                if (body->kind == NodeKind::Block) {
                    compile_block(body);
                } else {
                    compile_expression(body);
                    emit(OpCode::Pop);
                }
                end_jumps.push_back(emit_jump(OpCode::Jump));
                for (int jump : next_jumps) {
                    patch_jump(jump);
                }
            }
            for (int jump : end_jumps) {
                patch_jump(jump);
            }
            break;
        }
        case NodeKind::ReturnStmt: {
            if (statement->children.empty()) {
                if (current().is_constructor) {
                    emit(OpCode::GetLocal, 0, 0);
                } else if (!current().return_type.name.empty() && current().return_type.name != "void") {
                    throw CompileError("line " + std::to_string(statement->line) +
                                       ": return without a value in function returning '" +
                                       current().return_type.to_string() + "'");
                } else {
                    emit(OpCode::Null);
                }
            } else {
                if (is_reference_value(current().return_type)) {
                    // `T& f()` returns the reference the expression names
                    compile_reference(statement->children[0]);
                } else {
                    compile_expression(statement->children[0]);
                    emit_numeric_cast(current().return_type);
                }
            }
            emit(OpCode::Return);
            break;
        }
        case NodeKind::BreakStmt:
            compile_break();
            break;
        case NodeKind::ContinueStmt:
            compile_continue();
            break;
        case NodeKind::FnDecl: {
            if (statement->flag) {
                if (!statement->text.empty()) {
                    emit_extern_binding(statement);
                }
                break;
            }
            int slot = add_local(statement->name);
            int proto_index = compile_function(statement, false, false);
            emit(OpCode::Closure, proto_index);
            emit(OpCode::SetLocal, 0, slot);
            emit(OpCode::Pop);
            break;
        }
        case NodeKind::Import:
            compile_item(statement);
            break;
        case NodeKind::UsingDirective:
            using_namespaces.push_back(statement->name);
            break;
        default:
            break;
    }
}

void Compiler::compile_expression(const NodePtr& expression) {
    if (!expression) {
        emit(OpCode::Null);
        return;
    }
    current_line = expression->line;
    switch (expression->kind) {
        case NodeKind::IntLit:
            emit(OpCode::Constant, int_constant(expression->int_value));
            break;
        case NodeKind::FloatLit: {
            Constant c;
            c.kind_value = ConstantKind::Float;
            c.float_value = expression->float_value;
            emit(OpCode::Constant, add_constant(c));
            break;
        }
        case NodeKind::StringLit:
            emit(OpCode::Constant, string_constant(expression->text));
            break;
        case NodeKind::BoolLit:
            emit(expression->flag ? OpCode::True : OpCode::False);
            break;
        case NodeKind::NullLit:
            emit(OpCode::Null);
            break;
        case NodeKind::Ident: {
            ResolvedName resolved = resolve_name(expression->name);
            switch (resolved.kind_value) {
                case ResolvedKind::Local: {
                    emit(OpCode::GetLocal, resolved.depth, resolved.slot);
                    // reading through a `T&` parameter loads the referent
                    TypeRef* declared = variable_type(resolved);
                    if (declared && is_reference_value(*declared)) {
                        emit(OpCode::LoadRef);
                    }
                    break;
                }
                case ResolvedKind::Field:
                    emit(OpCode::GetLocal, resolved.depth, resolved.slot);
                    emit(OpCode::GetField, string_constant(resolved.member_name));
                    break;
                case ResolvedKind::Member:
                    emit(OpCode::GetGlobal, string_constant(resolved.global_name));
                    emit(OpCode::GetField, string_constant(resolved.member_name));
                    break;
                case ResolvedKind::Global:
                    emit(OpCode::GetGlobal, string_constant(resolved.global_name));
                    // reading a `T&` global loads the referent, like a local
                    if (TypeRef* declared = variable_type(resolved);
                        declared && is_reference_value(*declared)) {
                        emit(OpCode::LoadRef);
                    }
                    break;
                case ResolvedKind::None: {
                    std::string suggestion = suggest_name(expression->name);
                    int error_line = expression->line > 0 ? expression->line : current_line;
                    std::string message = "line " + std::to_string(error_line) +
                                          ": undefined name '" + expression->name + "'";
                    if (!suggestion.empty()) {
                        message += " (did you mean '" + suggestion + "'?)";
                    }
                    throw CompileError(message);
                }
            }
            break;
        }
        case NodeKind::ArrayLit: {
            for (const NodePtr& element : expression->children) {
                compile_expression(element);
            }
            emit(OpCode::MakeArray, static_cast<int>(expression->children.size()));
            break;
        }
        case NodeKind::ObjectLit: {
            ResolvedName type = resolve_name(expression->type.name);
            if (type.kind_value == ResolvedKind::Local) {
                emit(OpCode::GetLocal, type.depth, type.slot);
            } else if (type.kind_value == ResolvedKind::Global) {
                emit(OpCode::GetGlobal, string_constant(type.global_name));
            } else {
                emit(OpCode::GetGlobal, string_constant(expression->type.name));
            }
            emit(OpCode::NewInstance);
            for (size_t index = 0; index < expression->names.size(); index++) {
                emit(OpCode::Dup);
                compile_expression(expression->children[index]);
                TypeRef* declared = field_type(expression->type.name, expression->names[index]);
                if (declared) {
                    emit_numeric_cast(*declared);
                }
                emit(OpCode::SetField, string_constant(expression->names[index]));
                emit(OpCode::Pop);
            }
            break;
        }
        case NodeKind::Call: {
            if (expression->children[0]->kind == NodeKind::Ident) {
                ResolvedName callee_resolved = resolve_name(expression->children[0]->name);
                if (callee_resolved.kind_value == ResolvedKind::Global &&
                    interface_names.count(callee_resolved.global_name)) {
                    throw CompileError(
                        "line " + std::to_string(expression->line) + ": interface '" +
                        expression->children[0]->name +
                        "' cannot be constructed (implement it in a class)");
                }
            }
            // a function-typed callee checks how many arguments it takes
            std::optional<TypeRef> callee_type = expression_type(expression->children[0]);
            bool suppress_reference_load = reference_load_suppressed;
            reference_load_suppressed = false;
            if (callee_type && callee_type->is_function) {
                size_t given = expression->children.size() - 1;
                if (given != callee_type->parameters.size()) {
                    throw CompileError(
                        "line " + std::to_string(expression->line) + ": '" +
                        callee_type->to_string() + "' expects " +
                        std::to_string(callee_type->parameters.size()) +
                        " argument(s), got " + std::to_string(given));
                }
            }
            compile_expression(expression->children[0]);
            std::vector<TypeRef>* parameter_types = call_param_types(expression->children[0]);
            if (!parameter_types && callee_type && callee_type->is_function) {
                // a call through a function-typed value knows its parameters
                parameter_types = &callee_type->parameters;
            }
            for (size_t index = 1; index < expression->children.size(); index++) {
                size_t parameter = index - 1;
                if (parameter_types && parameter < parameter_types->size() &&
                    is_reference_value((*parameter_types)[parameter])) {
                    compile_reference(expression->children[index], true);
                } else {
                    if (parameter_types && parameter < parameter_types->size() &&
                        (*parameter_types)[parameter].is_function) {
                        check_function_argument((*parameter_types)[parameter],
                                                expression->children[index],
                                                expression->line);
                    }
                    compile_expression(expression->children[index]);
                }
            }
            emit(OpCode::Call, static_cast<int>(expression->children.size() - 1));
            reference_load_suppressed = suppress_reference_load;
            // a `T&` result read as a value loads the referent, like a `T&`
            // variable; compile_reference asks for the reference itself
            TypeRef* returned = call_return_type(expression->children[0]);
            if (returned && is_reference_value(*returned) && !suppress_reference_load) {
                emit(OpCode::LoadRef);
            }
            break;
        }
        case NodeKind::Member:
            compile_member(expression);
            break;
        case NodeKind::Index: {
            compile_expression(expression->children[0]);
            compile_expression(expression->children[1]);
            emit(OpCode::GetIndex);
            // an element of a `T&[]` holds a reference: reading it loads the
            // referent, like reading a `T&` variable
            std::optional<TypeRef> container = expression_type(expression->children[0]);
            std::optional<TypeRef> element = container ? element_type(*container) : std::nullopt;
            if (element && is_reference_value(*element)) {
                emit(OpCode::LoadRef);
            }
            break;
        }
        case NodeKind::Unary:
            if (optimization_level > 0 && expression->text == "-" &&
                expression->children[0]->kind == NodeKind::IntLit) {
                emit(OpCode::Constant, int_constant(-expression->children[0]->int_value));
                break;
            }
            if (expression->text == "&") {
                compile_reference(expression->children[0]);
                break;
            }
            compile_expression(expression->children[0]);
            if (expression->text == "-") emit(OpCode::Neg);
            else if (expression->text == "!") emit(OpCode::Not);
            else if (expression->text == "~") emit(OpCode::BitNot);
            else if (expression->text == "*") emit(OpCode::LoadRef);
            break;
        case NodeKind::Binary:
            if (optimization_level > 0 && expression->children.size() == 2 &&
                expression->children[0]->kind == NodeKind::IntLit &&
                expression->children[1]->kind == NodeKind::IntLit) {
                __int128 left = expression->children[0]->int_value;
                __int128 right = expression->children[1]->int_value;
                __int128 result = 0;
                bool folded = true;
                const std::string& op = expression->text;
                if (op == "+") result = left + right;
                else if (op == "-") result = left - right;
                else if (op == "*") result = left * right;
                else if (op == "&") result = left & right;
                else if (op == "|") result = left | right;
                else if (op == "^") result = left ^ right;
                else if (op == "<<") result = left << (static_cast<int>(right) & 127);
                else if (op == ">>") result = left >> (static_cast<int>(right) & 127);
                else folded = false;
                if (folded) {
                    emit(OpCode::Constant, int_constant(result));
                    break;
                }
            }
            compile_binary(expression);
            break;
        case NodeKind::Assign:
            compile_assign(expression);
            break;
        case NodeKind::IncDec:
            compile_inc_dec(expression);
            break;
        case NodeKind::Ternary: {
            // A ternary joins two paths into one slot. When one branch is a
            // float and the other an integer, both paths must store the same
            // representation (the native backend keeps one static kind per
            // slot), so cast the branches to f64.
            auto float_like = [&](const NodePtr& node) {
                if (!node) return false;
                if (node->kind == NodeKind::FloatLit) return true;
                std::optional<TypeRef> type = expression_type(node);
                return type && (type->name == "f16" || type->name == "f32" ||
                                type->name == "f64");
            };
            bool float_branches = float_like(expression->children[1]) ||
                                  float_like(expression->children[2]);
            TypeRef as_float;
            as_float.name = "f64";
            compile_expression(expression->children[0]);
            int else_jump = emit_jump(OpCode::JumpIfFalse);
            compile_expression(expression->children[1]);
            if (float_branches) emit_numeric_cast(as_float);
            int end_jump = emit_jump(OpCode::Jump);
            patch_jump(else_jump);
            compile_expression(expression->children[2]);
            if (float_branches) emit_numeric_cast(as_float);
            patch_jump(end_jump);
            break;
        }
        case NodeKind::Lambda: {
            NodePtr fn = make_node(NodeKind::FnDecl, expression->line);
            fn->name = "<lambda>";
            fn->params = expression->params;
            fn->type = expression->type;
            NodePtr child = expression->children[0];
            if (child->kind == NodeKind::Block) {
                fn->children.push_back(child);
            } else {
                NodePtr block = make_node(NodeKind::Block, expression->line);
                NodePtr return_ = make_node(NodeKind::ReturnStmt, expression->line);
                return_->children.push_back(child);
                block->body.push_back(return_);
                fn->children.push_back(block);
            }
            int proto_index = compile_function(fn, false, false);
            emit(OpCode::Closure, proto_index);
            break;
        }
        case NodeKind::Cast: {
            compile_expression(expression->children[0]);
            int mode = 0;
            if (expression->text == "dynamic_cast") mode = 1;
            else if (expression->text == "bit_cast") mode = 2;
            std::string cast_type = expression->type.to_string();
            if (mode == 1) {
                // runtime class names are qualified ("std.Map"), so the check
                // has to compare against the resolved class name
                cast_type = normalize_class(expression->type.name);
            }
            emit(OpCode::Cast, string_constant(cast_type), mode);
            break;
        }
        case NodeKind::Range:
            compile_expression(expression->children[0]);
            compile_expression(expression->children[1]);
            emit(OpCode::MakeRange);
            break;
        case NodeKind::MatchExpr:
            compile_match_expr(expression);
            break;
        default:
            emit(OpCode::Null);
            break;
    }
}

void Compiler::check_match_exhaustive(const NodePtr& match) {
    bool has_wildcard = false;
    std::set<std::string> covered;
    std::set<std::string> enum_candidates;
    for (const NodePtr& arm : match->body) {
        NodePtr pattern = arm->children[0];
        if (pattern->kind == NodeKind::Ident && pattern->name == "_") {
            has_wildcard = true;
            continue;
        }
        std::vector<std::string> path = flatten_path(pattern);
        if (path.size() >= 2) {
            const std::string& owner = path[path.size() - 2];
            const std::string& member = path.back();
            covered.insert(owner + "." + member);
            std::vector<std::string> full_owner(path.begin(), path.end() - 1);
            covered.insert(join_names(full_owner, ".") + "." + member);
            enum_candidates.insert(owner);
        }
    }
    if (has_wildcard) {
        return;
    }
    std::string enum_name;
    std::optional<TypeRef> subject_type = expression_type(match->children[0]);
    if (subject_type && enum_members.count(subject_type->name)) {
        enum_name = subject_type->name;
    } else if (enum_candidates.size() == 1 && enum_members.count(*enum_candidates.begin())) {
        enum_name = *enum_candidates.begin();
    }
    std::string message = "line " + std::to_string(match->line) + ": ";
    if (enum_name.empty()) {
        throw CompileError(message + "match expression needs a '_' arm");
    }
    std::vector<std::string> missing;
    for (const std::string& member : enum_members[enum_name]) {
        if (!covered.count(enum_name + "." + member)) {
            missing.push_back(enum_name + "::" + member);
        }
    }
    if (!missing.empty()) {
        throw CompileError(message + "match expression is not exhaustive: missing " +
                           join_names(missing, ", ") + " (add a '_' arm)");
    }
}

void Compiler::compile_match_expr(const NodePtr& match) {
    check_match_exhaustive(match);
    int subject_slot = add_local(hidden_name("match"));
    compile_expression(match->children[0]);
    emit(OpCode::SetLocal, 0, subject_slot);
    emit(OpCode::Pop);
    auto compile_arm_value = [this](const NodePtr& body) {
        if (body->kind != NodeKind::Block) {
            compile_expression(body);
            return;
        }
        push_scope();
        size_t using_mark = using_namespaces.size();
        bool leaves_value = false;
        for (size_t index = 0; index < body->body.size(); index++) {
            bool is_last = index + 1 == body->body.size();
            if (is_last && body->body[index]->kind == NodeKind::ExprStmt) {
                compile_expression(body->body[index]->children[0]);
                leaves_value = true;
            } else {
                compile_statement(body->body[index]);
            }
        }
        using_namespaces.resize(using_mark);
        pop_scope();
        if (!leaves_value) {
            emit(OpCode::Null);
        }
    };
    std::vector<int> end_jumps;
    for (const NodePtr& arm : match->body) {
        NodePtr pattern = arm->children[0];
        NodePtr body = arm->children[1];
        bool wildcard = pattern->kind == NodeKind::Ident && pattern->name == "_";
        if (!wildcard) {
            std::vector<int> next_jumps;
            if (pattern->kind == NodeKind::Range) {
                emit(OpCode::GetLocal, 0, subject_slot);
                compile_expression(pattern->children[0]);
                emit(OpCode::Ge);
                next_jumps.push_back(emit_jump(OpCode::JumpIfFalse));
                emit(OpCode::GetLocal, 0, subject_slot);
                compile_expression(pattern->children[1]);
                emit(OpCode::Le);
                next_jumps.push_back(emit_jump(OpCode::JumpIfFalse));
            } else {
                emit(OpCode::GetLocal, 0, subject_slot);
                compile_expression(pattern);
                emit(OpCode::Eq);
                next_jumps.push_back(emit_jump(OpCode::JumpIfFalse));
            }
            compile_arm_value(body);
            end_jumps.push_back(emit_jump(OpCode::Jump));
            for (int jump : next_jumps) {
                patch_jump(jump);
            }
        } else {
            compile_arm_value(body);
            end_jumps.push_back(emit_jump(OpCode::Jump));
            break;
        }
    }
    // no arm matched: the expression is null
    emit(OpCode::Null);
    for (int jump : end_jumps) {
        patch_jump(jump);
    }
}

void Compiler::compile_binary(const NodePtr& Node) {
    const std::string& op = Node->text;
    if (op == "&&" || op == "||") {
        compile_expression(Node->children[0]);
        if (op == "&&") {
            int false_jump = emit_jump(OpCode::JumpIfFalse);
            compile_expression(Node->children[1]);
            emit(OpCode::Not);
            emit(OpCode::Not);
            int end_jump = emit_jump(OpCode::Jump);
            patch_jump(false_jump);
            emit(OpCode::False);
            patch_jump(end_jump);
        } else {
            int true_jump = emit_jump(OpCode::JumpIfTrue);
            compile_expression(Node->children[1]);
            emit(OpCode::Not);
            emit(OpCode::Not);
            int end_jump = emit_jump(OpCode::Jump);
            patch_jump(true_jump);
            emit(OpCode::True);
            patch_jump(end_jump);
        }
        return;
    }
    if (compile_operator_call(Node)) {
        return;
    }
    compile_expression(Node->children[0]);
    compile_expression(Node->children[1]);
    if (op == "+") emit(OpCode::Add);
    else if (op == "-") emit(OpCode::Sub);
    else if (op == "*") emit(OpCode::Mul);
    else if (op == "/") emit(OpCode::Div);
    else if (op == "%") emit(OpCode::Mod);
    else if (op == "**") emit(OpCode::Pow);
    else if (op == "&") emit(OpCode::BitAnd);
    else if (op == "|") emit(OpCode::BitOr);
    else if (op == "^") emit(OpCode::BitXor);
    else if (op == "<<") emit(OpCode::Shl);
    else if (op == ">>") emit(OpCode::Shr);
    else if (op == "==") emit(OpCode::Eq);
    else if (op == "!=") emit(OpCode::Ne);
    else if (op == "<") emit(OpCode::Lt);
    else if (op == "<=") emit(OpCode::Le);
    else if (op == ">") emit(OpCode::Gt);
    else if (op == ">=") emit(OpCode::Ge);
    else emit(OpCode::Null);
}

// a + b becomes a.operator+(b) when a's static type declares it
bool Compiler::compile_operator_call(const NodePtr& Node) {
    if (Node->children.size() < 2) {
        return false;
    }
    std::optional<TypeRef> left = expression_type(Node->children[0]);
    if (!left) {
        return false;
    }
    std::string method = "operator" + Node->text;
    if (method_owner(left->name, method).empty()) {
        return false;
    }
    check_member_visibility(left->name, method, Node->line);
    if (Node->children[0]->kind == NodeKind::Ident && Node->children[0]->name == "this") {
        check_const_method_call(left->name, method, Node->line);
    }
    compile_expression(Node->children[0]);
    emit(OpCode::GetField, string_constant(method));
    compile_expression(Node->children[1]);
    emit(OpCode::Call, 1);
    return true;
}

void Compiler::check_mutation(const NodePtr& target, int line) {
    if (!current().is_const_method || target->kind != NodeKind::Member) {
        return;
    }
    NodePtr base = target->children[0];
    if (!(base->kind == NodeKind::Ident && base->name == "this")) {
        return;
    }
    if (mutable_fields.count(target->name)) {
        return;
    }
    throw CompileError("line " + std::to_string(line) + ": cannot modify field '" + target->name +
                       "' in a const function (mark the field mutable)");
}

// The declared parameter types of the function or method a call names, so a
// `T&` argument can be passed as a reference instead of a value.
std::vector<TypeRef>* Compiler::call_param_types(const NodePtr& callee) {
    if (!callee) {
        return nullptr;
    }
    if (callee->kind == NodeKind::Ident) {
        ResolvedName resolved = resolve_name(callee->name);
        if (resolved.kind_value == ResolvedKind::Global) {
            auto found = function_param_types.find(resolved.global_name);
            if (found != function_param_types.end()) {
                return &found->second;
            }
            if (is_known_class(resolved.global_name)) {
                auto constructor =
                    class_method_params.find(normalize_class(resolved.global_name) + ".constructor");
                if (constructor != class_method_params.end()) {
                    return &constructor->second;
                }
            }
        }
        return nullptr;
    }
    if (callee->kind == NodeKind::Member) {
        std::optional<TypeRef> base = expression_type(callee->children[0]);
        if (!base) {
            return nullptr;
        }
        std::string current = normalize_class(base->name);
        for (int depth = 0; depth < 32 && !current.empty(); depth++) {
            auto found = class_method_params.find(current + "." + callee->name);
            if (found != class_method_params.end()) {
                return &found->second;
            }
            auto parent = class_parents.find(current);
            if (parent == class_parents.end()) {
                break;
            }
            current = normalize_class(parent->second);
        }
    }
    return nullptr;
}

// The declared return type of the function or method a call names.
TypeRef* Compiler::call_return_type(const NodePtr& callee) {
    if (!callee) {
        return nullptr;
    }
    if (callee->kind == NodeKind::Ident) {
        ResolvedName resolved = resolve_name(callee->name);
        if (resolved.kind_value == ResolvedKind::Global) {
            auto found = function_return_types.find(resolved.global_name);
            if (found != function_return_types.end()) {
                return &found->second;
            }
        }
        return nullptr;
    }
    if (callee->kind == NodeKind::Member) {
        std::optional<TypeRef> base = expression_type(callee->children[0]);
        if (base) {
            return method_return_type(base->name, callee->name);
        }
    }
    return nullptr;
}

// Compile an lvalue as a reference value (what a `T&` parameter slot gets).
void Compiler::compile_reference(const NodePtr& target, bool for_argument) {
    if (target->kind == NodeKind::Ident) {
        ResolvedName resolved = resolve_name(target->name);
        TypeRef* declared = variable_type(resolved);
        bool already = declared && is_reference_value(*declared);
        switch (resolved.kind_value) {
            case ResolvedKind::Local:
                if (already) {
                    // a reference to a reference is the same reference
                    emit(OpCode::GetLocal, resolved.depth, resolved.slot);
                } else {
                    emit(OpCode::GetRef, resolved.depth, resolved.slot);
                }
                return;
            case ResolvedKind::Global:
                if (already) {
                    emit(OpCode::GetGlobal, string_constant(resolved.global_name));
                } else {
                    emit(OpCode::GetGlobalRef, string_constant(resolved.global_name));
                }
                return;
            case ResolvedKind::Field:
                emit(OpCode::GetLocal, resolved.depth, resolved.slot);
                if (already) {
                    emit(OpCode::GetField, string_constant(resolved.member_name));
                } else {
                    emit(OpCode::GetFieldRef, string_constant(resolved.member_name));
                }
                return;
            case ResolvedKind::Member:
                emit(OpCode::GetGlobal, string_constant(resolved.global_name));
                if (already) {
                    emit(OpCode::GetField, string_constant(resolved.member_name));
                } else {
                    emit(OpCode::GetFieldRef, string_constant(resolved.member_name));
                }
                return;
            default:
                break;
        }
    }
    if (target->kind == NodeKind::Unary && target->text == "*") {
        // *p is an lvalue; the reference to it is the pointer p
        compile_expression(target->children[0]);
        return;
    }
    if (target->kind == NodeKind::Unary && target->text == "&") {
        // an explicit `&x`: compile_expression already produces the reference
        compile_expression(target);
        return;
    }
    if (target->kind == NodeKind::Call) {
        TypeRef* returned = call_return_type(target->children[0]);
        if (returned && is_reference_value(*returned)) {
            // a `T&` result stays a reference here instead of being loaded
            bool saved = reference_load_suppressed;
            reference_load_suppressed = true;
            compile_expression(target);
            reference_load_suppressed = saved;
            return;
        }
    }
    if (target->kind == NodeKind::Member) {
        std::vector<std::string> path = flatten_path(target);
        if (path.size() > 1) {
            std::string resolved_path = resolve_global_path(join_names(path, "."));
            if (!resolved_path.empty()) {
                TypeRef* declared = nullptr;
                auto found = global_types.find(resolved_path);
                if (found != global_types.end()) declared = &found->second;
                if (declared && is_reference_value(*declared)) {
                    emit(OpCode::GetGlobal, string_constant(resolved_path));
                } else {
                    emit(OpCode::GetGlobalRef, string_constant(resolved_path));
                }
                return;
            }
        }
        compile_expression(target->children[0]);
        TypeRef* declared = nullptr;
        std::optional<TypeRef> base_type = expression_type(target->children[0]);
        if (base_type) {
            declared = field_type(base_type->name, target->name);
        }
        if (declared && is_reference_value(*declared)) {
            emit(OpCode::GetField, string_constant(target->name));
        } else {
            emit(OpCode::GetFieldRef, string_constant(target->name));
        }
        return;
    }
    if (target->kind == NodeKind::Index) {
        std::optional<TypeRef> container = expression_type(target->children[0]);
        std::optional<TypeRef> element = container ? element_type(*container) : std::nullopt;
        compile_expression(target->children[0]);
        compile_expression(target->children[1]);
        if (element && is_reference_value(*element)) {
            // the element already holds a reference: reuse it
            emit(OpCode::GetIndex);
        } else {
            emit(OpCode::GetIndexRef);
        }
        return;
    }
    throw CompileError("line " + std::to_string(target->line) +
                       (for_argument ? ": a reference argument must be"
                                     : ": '&' needs") +
                       " a variable, a field or an array element");
}

// A function value passed where a function type is expected: the parameter
// shapes must agree on which arguments are references (the call ABI differs -
// a reference is the address of a slot, a value is the value).
void Compiler::check_function_argument(const TypeRef& expected, const NodePtr& argument,
                                       int line) {
    std::vector<TypeRef> given;
    bool known = false;
    if (argument->kind == NodeKind::Lambda) {
        for (const Param& parameter : argument->params) {
            given.push_back(parameter.type);
        }
        known = true;
    } else if (argument->kind == NodeKind::Ident) {
        ResolvedName resolved = resolve_name(argument->name);
        if (resolved.kind_value == ResolvedKind::Global) {
            auto found = function_param_types.find(resolved.global_name);
            if (found != function_param_types.end()) {
                given = found->second;
                known = true;
            }
        } else if (resolved.kind_value == ResolvedKind::Local) {
            TypeRef* declared = variable_type(resolved);
            if (declared && declared->is_function) {
                given = declared->parameters;
                known = true;
            }
        }
    }
    if (!known) {
        return;
    }
    for (size_t index = 0; index < expected.parameters.size() && index < given.size();
         index++) {
        if (is_reference_value(expected.parameters[index]) !=
            is_reference_value(given[index])) {
            throw CompileError(
                "line " + std::to_string(line) + ": parameter " +
                std::to_string(index + 1) + " of the function type '" +
                expected.to_string() + "' does not match '" + given[index].to_string() +
                "' (reference and value parameters are not interchangeable)");
        }
    }
}

void Compiler::compile_assign(const NodePtr& Node) {
    check_mutation(Node->children[0], Node->line);
    NodePtr target = Node->children[0];
    NodePtr Value = Node->children[1];
    const std::string& op = Node->text;
    bool is_simple = op == "=";

    OpCode arithmetic = OpCode::Add;
    if (op == "-=") arithmetic = OpCode::Sub;
    else if (op == "*=") arithmetic = OpCode::Mul;
    else if (op == "/=") arithmetic = OpCode::Div;
    else if (op == "%=") arithmetic = OpCode::Mod;
    else if (op == "&=") arithmetic = OpCode::BitAnd;
    else if (op == "|=") arithmetic = OpCode::BitOr;
    else if (op == "^=") arithmetic = OpCode::BitXor;
    else if (op == "<<=") arithmetic = OpCode::Shl;
    else if (op == ">>=") arithmetic = OpCode::Shr;

    if (target->kind == NodeKind::Call) {
        TypeRef* returned = call_return_type(target->children[0]);
        if (returned && is_reference_value(*returned)) {
            bool saved = reference_load_suppressed;
            reference_load_suppressed = true;
            compile_expression(target);
            reference_load_suppressed = saved;
            if (is_simple) {
                compile_expression(Value);
            } else {
                emit(OpCode::Dup);
                emit(OpCode::LoadRef);
                compile_expression(Value);
                emit(arithmetic);
            }
            emit(OpCode::StoreRef);
            return;
        }
    }

    if (target->kind == NodeKind::Ident) {
        ResolvedName resolved = resolve_name(target->name);
        if (resolved.kind_value == ResolvedKind::None) {
            throw CompileError("line " + std::to_string(Node->line) + ": undefined variable '" +
                               target->name + "' (declare it first, or use this->" + target->name + " for a field)");
        }

        // a `T&` slot points at the referent: writes go through it
        TypeRef* target_type = variable_type(resolved);
        if (target_type && is_reference_value(*target_type)) {
            compile_reference(target);
            if (is_simple) {
                compile_expression(Value);
            } else {
                emit(OpCode::Dup);
                emit(OpCode::LoadRef);
                compile_expression(Value);
                emit(arithmetic);
            }
            emit(OpCode::StoreRef);
            return;
        }

        if (is_simple) {
            if (resolved.kind_value == ResolvedKind::Field) {
                emit(OpCode::GetLocal, resolved.depth, resolved.slot);
                compile_expression(Value);
                TypeRef* declared = variable_type(resolved);
                if (declared) {
                    emit_numeric_cast(*declared);
                }
                emit(OpCode::SetField, string_constant(resolved.member_name));
            } else {
                compile_expression(Value);
                TypeRef* declared = variable_type(resolved);
                if (declared) {
                    emit_numeric_cast(*declared);
                }
                switch (resolved.kind_value) {
                    case ResolvedKind::Local:
                        emit(OpCode::SetLocal, resolved.depth, resolved.slot);
                        break;
                    case ResolvedKind::Global:
                        emit(OpCode::SetGlobal, string_constant(resolved.global_name));
                        break;
                    case ResolvedKind::Member:
                        emit(OpCode::GetGlobal, string_constant(resolved.global_name));
                        emit(OpCode::Swap);
                        emit(OpCode::SetField, string_constant(resolved.member_name));
                        break;
                    default:
                        break;
                }
            }
            return;
        }

        if (resolved.kind_value == ResolvedKind::Field) {
            emit(OpCode::GetLocal, resolved.depth, resolved.slot);
            emit(OpCode::Dup);
            emit(OpCode::GetField, string_constant(resolved.member_name));
            compile_expression(Value);
            emit(arithmetic);
            TypeRef* declared = variable_type(resolved);
            if (declared) {
                emit_numeric_cast(*declared);
            }
            emit(OpCode::SetField, string_constant(resolved.member_name));
            return;
        }
        if (resolved.kind_value == ResolvedKind::Member) {
            emit(OpCode::GetGlobal, string_constant(resolved.global_name));
            emit(OpCode::Dup);
            emit(OpCode::GetField, string_constant(resolved.member_name));
            compile_expression(Value);
            emit(arithmetic);
            {
                TypeRef* declared = variable_type(resolved);
                if (declared) emit_numeric_cast(*declared);
            }
            emit(OpCode::SetField, string_constant(resolved.member_name));
            return;
        }
        if (resolved.kind_value == ResolvedKind::Global) {
            emit(OpCode::GetGlobal, string_constant(resolved.global_name));
        } else {
            emit(OpCode::GetLocal, resolved.depth, resolved.slot);
        }
        compile_expression(Value);
        emit(arithmetic);
        TypeRef* declared = variable_type(resolved);
        if (declared) {
            emit_numeric_cast(*declared);
        }
        if (resolved.kind_value == ResolvedKind::Global) {
            emit(OpCode::SetGlobal, string_constant(resolved.global_name));
        } else {
            emit(OpCode::SetLocal, resolved.depth, resolved.slot);
        }
        return;
    }

    if (target->kind == NodeKind::Unary && target->text == "*") {
        compile_expression(target->children[0]);
        if (is_simple) {
            compile_expression(Value);
            emit(OpCode::StoreRef);
        } else {
            emit(OpCode::Dup);
            emit(OpCode::LoadRef);
            compile_expression(Value);
            emit(arithmetic);
            emit(OpCode::StoreRef);
        }
        return;
    }

    if (target->kind == NodeKind::Member) {
        std::vector<std::string> path = flatten_path(target);
        if (path.size() > 1) {
            std::string joined = join_names(path, ".");
            std::string resolved_path = resolve_global_path(joined);
            if (!resolved_path.empty()) {
                check_static_member_visibility(resolved_path, Node->line);
                TypeRef* declared = nullptr;
                auto found = global_types.find(resolved_path);
                if (found != global_types.end()) {
                    declared = &found->second;
                }
                if (declared && is_reference_value(*declared)) {
                    // a `T&` static field: store through the reference
                    emit(OpCode::GetGlobal, string_constant(resolved_path));
                    if (is_simple) {
                        compile_expression(Value);
                    } else {
                        emit(OpCode::Dup);
                        emit(OpCode::LoadRef);
                        compile_expression(Value);
                        emit(arithmetic);
                    }
                    emit(OpCode::StoreRef);
                    return;
                }
                if (is_simple) {
                    compile_expression(Value);
                    if (declared) {
                        emit_numeric_cast(*declared);
                    }
                    emit(OpCode::SetGlobal, string_constant(resolved_path));
                } else {
                    emit(OpCode::GetGlobal, string_constant(resolved_path));
                    compile_expression(Value);
                    emit(arithmetic);
                    if (declared) {
                        emit_numeric_cast(*declared);
                    }
                    emit(OpCode::SetGlobal, string_constant(resolved_path));
                }
                return;
            }
        }
        compile_expression(target->children[0]);
        std::optional<TypeRef> base_type = expression_type(target->children[0]);
        if (base_type) {
            check_member_visibility(base_type->name, target->name, Node->line);
            if (!is_simple) {
                check_known_member(*base_type, target->name, Node->line);
            }
        }
        TypeRef* declared = nullptr;
        if (base_type) {
            declared = field_type(base_type->name, target->name);
        }
        if (declared && is_reference_value(*declared)) {
            // a `T&` field: store through the reference
            emit(OpCode::GetField, string_constant(target->name));
            if (is_simple) {
                compile_expression(Value);
            } else {
                emit(OpCode::Dup);
                emit(OpCode::LoadRef);
                compile_expression(Value);
                emit(arithmetic);
            }
            emit(OpCode::StoreRef);
            return;
        }
        if (is_simple) {
            compile_expression(Value);
            if (declared) {
                emit_numeric_cast(*declared);
            }
            emit(OpCode::SetField, string_constant(target->name));
        } else {
            emit(OpCode::Dup);
            emit(OpCode::GetField, string_constant(target->name));
            compile_expression(Value);
            emit(arithmetic);
            if (declared) {
                emit_numeric_cast(*declared);
            }
            emit(OpCode::SetField, string_constant(target->name));
        }
        return;
    }

    if (target->kind == NodeKind::Index) {
        std::optional<TypeRef> element;
        std::optional<TypeRef> container = expression_type(target->children[0]);
        if (container) {
            element = element_type(*container);
        }
        compile_expression(target->children[0]);
        compile_expression(target->children[1]);
        if (element && is_reference_value(*element)) {
            // the element holds a reference: a write stores through it
            emit(OpCode::GetIndex);
            if (is_simple) {
                compile_expression(Value);
            } else {
                emit(OpCode::Dup);
                emit(OpCode::LoadRef);
                compile_expression(Value);
                emit(arithmetic);
            }
            emit(OpCode::StoreRef);
            return;
        }
        if (is_simple) {
            compile_expression(Value);
            if (element) {
                emit_numeric_cast(*element);
            }
            emit(OpCode::SetIndex);
        } else {
            emit(OpCode::Dup2);
            emit(OpCode::GetIndex);
            compile_expression(Value);
            emit(arithmetic);
            if (element) {
                emit_numeric_cast(*element);
            }
            emit(OpCode::SetIndex);
        }
        return;
    }

    throw CompileError("line " + std::to_string(Node->line) + ": invalid assignment target");
}

void Compiler::compile_inc_dec(const NodePtr& Node) {
    NodePtr target = Node->children[0];
    bool is_increment = Node->text == "++";
    bool is_prefix = Node->flag;
    // The reference is on the stack; leaves the new value (prefix) or the old
    // one (postfix), like the other targets.
    auto emit_through_reference = [&]() {
        if (is_prefix) {
            emit(OpCode::Dup);
            emit(OpCode::LoadRef);
            emit(OpCode::Constant, int_constant(1));
            emit(is_increment ? OpCode::Add : OpCode::Sub);
            emit(OpCode::StoreRef);
            return;
        }
        int saved = add_local(hidden_name("post"));
        emit(OpCode::Dup);
        emit(OpCode::LoadRef);
        emit(OpCode::SetLocal, 0, saved);
        emit(OpCode::Constant, int_constant(1));
        emit(is_increment ? OpCode::Add : OpCode::Sub);
        emit(OpCode::StoreRef);
        emit(OpCode::Pop);
        emit(OpCode::GetLocal, 0, saved);
    };
    // Each target leaves the value on the stack: the new one for a prefix
    // operation, the old one for a postfix operation.
    if (target->kind == NodeKind::Call) {
        TypeRef* returned = call_return_type(target->children[0]);
        if (returned && is_reference_value(*returned)) {
            bool saved = reference_load_suppressed;
            reference_load_suppressed = true;
            compile_expression(target);
            reference_load_suppressed = saved;
            emit_through_reference();
            return;
        }
    }
    if (target->kind == NodeKind::Ident) {
        ResolvedName resolved = resolve_name(target->name);
        if (resolved.kind_value == ResolvedKind::None) {
            throw CompileError("line " + std::to_string(Node->line) +
                               ": undefined variable '" + target->name + "'");
        }
        if (resolved.kind_value == ResolvedKind::Field ||
            resolved.kind_value == ResolvedKind::Member) {
            throw CompileError("line " + std::to_string(Node->line) +
                               ": ++/-- needs this->field for a member");
        }
        TypeRef* target_type = variable_type(resolved);
        if (target_type && is_reference_value(*target_type)) {
            compile_reference(target);
            emit_through_reference();
            return;
        }
        if (resolved.kind_value == ResolvedKind::Local) {
            emit(OpCode::GetLocal, resolved.depth, resolved.slot);
        } else {
            emit(OpCode::GetGlobal, string_constant(resolved.global_name));
        }
        if (!is_prefix) {
            emit(OpCode::Dup);
        }
        emit(OpCode::Constant, int_constant(1));
        emit(is_increment ? OpCode::Add : OpCode::Sub);
        {
            TypeRef* declared = variable_type(resolved);
            if (declared) emit_numeric_cast(*declared);
        }
        if (is_prefix) {
            emit(OpCode::Dup);
        }
        if (resolved.kind_value == ResolvedKind::Local) {
            emit(OpCode::SetLocal, resolved.depth, resolved.slot);
        } else {
            emit(OpCode::SetGlobal, string_constant(resolved.global_name));
        }
        emit(OpCode::Pop);
        return;
    }

    if (target->kind == NodeKind::Member) {
        check_mutation(target, Node->line);
        std::vector<std::string> path = flatten_path(target);
        if (path.size() > 1) {
            std::string resolved_path = resolve_global_path(join_names(path, "."));
            if (!resolved_path.empty()) {
                TypeRef* declared = nullptr;
                auto found = global_types.find(resolved_path);
                if (found != global_types.end()) {
                    declared = &found->second;
                }
                if (declared && is_reference_value(*declared)) {
                    emit(OpCode::GetGlobal, string_constant(resolved_path));
                    emit_through_reference();
                    return;
                }
                emit(OpCode::GetGlobal, string_constant(resolved_path));
                if (!is_prefix) {
                    emit(OpCode::Dup);
                }
                emit(OpCode::Constant, int_constant(1));
                emit(is_increment ? OpCode::Add : OpCode::Sub);
                if (declared) emit_numeric_cast(*declared);
                if (is_prefix) {
                    emit(OpCode::Dup);
                }
                emit(OpCode::SetGlobal, string_constant(resolved_path));
                emit(OpCode::Pop);
                return;
            }
        }
        compile_expression(target->children[0]);
        std::optional<TypeRef> base_type = expression_type(target->children[0]);
        TypeRef* declared = base_type ? field_type(base_type->name, target->name) : nullptr;
        if (declared && is_reference_value(*declared)) {
            emit(OpCode::GetField, string_constant(target->name));
            emit_through_reference();
            return;
        }
        emit(OpCode::Dup);
        emit(OpCode::GetField, string_constant(target->name));
        if (is_prefix) {
            emit(OpCode::Constant, int_constant(1));
            emit(is_increment ? OpCode::Add : OpCode::Sub);
            if (declared) emit_numeric_cast(*declared);
            emit(OpCode::SetField, string_constant(target->name));
            return;
        }
        // postfix: keep the old value in a hidden slot because SetField pops
        // the object and the new value together
        int saved = add_local(hidden_name("post"));
        emit(OpCode::SetLocal, 0, saved);
        emit(OpCode::Constant, int_constant(1));
        emit(is_increment ? OpCode::Add : OpCode::Sub);
        if (declared) emit_numeric_cast(*declared);
        emit(OpCode::SetField, string_constant(target->name));
        emit(OpCode::Pop);
        emit(OpCode::GetLocal, 0, saved);
        return;
    }

    if (target->kind == NodeKind::Index) {
        std::optional<TypeRef> container = expression_type(target->children[0]);
        std::optional<TypeRef> element;
        if (container) {
            element = element_type(*container);
        }
        compile_expression(target->children[0]);
        compile_expression(target->children[1]);
        if (element && is_reference_value(*element)) {
            // the element is a reference: ++/-- operates on the referent
            emit(OpCode::GetIndex);
            emit_through_reference();
            return;
        }
        emit(OpCode::Dup2);
        emit(OpCode::GetIndex);
        if (is_prefix) {
            emit(OpCode::Constant, int_constant(1));
            emit(is_increment ? OpCode::Add : OpCode::Sub);
            if (element) {
                emit_numeric_cast(*element);
            }
            emit(OpCode::SetIndex);
            return;
        }
        int saved = add_local(hidden_name("post"));
        emit(OpCode::SetLocal, 0, saved);
        emit(OpCode::Constant, int_constant(1));
        emit(is_increment ? OpCode::Add : OpCode::Sub);
        if (element) {
            emit_numeric_cast(*element);
        }
        emit(OpCode::SetIndex);
        emit(OpCode::Pop);
        emit(OpCode::GetLocal, 0, saved);
        return;
    }

    throw CompileError("line " + std::to_string(Node->line) + ": invalid ++/-- target");
}

void Compiler::compile_member(const NodePtr& Node) {
    NodePtr base = Node->children[0];
    if (base->kind == NodeKind::Ident && base->name == "super") {
        ResolvedName this_ = resolve_name("this");
        if (this_.kind_value == ResolvedKind::Local) {
            emit(OpCode::GetLocal, this_.depth, this_.slot);
        } else {
            emit(OpCode::GetGlobal, string_constant("this"));
        }
        std::string parent;
        auto found = class_parents.find(normalize_class(class_context));
        if (found != class_parents.end()) {
            parent = found->second;
        }
        check_member_visibility(parent, Node->name, Node->line);
        check_const_method_call(parent, Node->name, Node->line);
        emit(OpCode::SuperGet, string_constant(Node->name));
        return;
    }
    std::vector<std::string> path = flatten_path(Node);
    if (path.size() > 1) {
        std::string joined = join_names(path, ".");
        std::string resolved_path = resolve_global_path(joined);
        if (!resolved_path.empty()) {
            check_static_member_visibility(resolved_path, Node->line);
            emit(OpCode::GetGlobal, string_constant(resolved_path));
            auto found = global_types.find(resolved_path);
            if (found != global_types.end() && is_reference_value(found->second)) {
                emit(OpCode::LoadRef);
            }
            return;
        }
        if (resolve_name(path[0]).kind_value == ResolvedKind::None) {
            // name the whole expression but quote the missing part first, so
            // the message and the caret both point at it
            std::string suggestion = suggest_name(path[0]);
            int error_line = Node->line > 0 ? Node->line : current_line;
            std::string message = "line " + std::to_string(error_line) +
                                  ": undefined name '" + path[0] + "' (used in '" + joined + "')";
            if (!suggestion.empty()) {
                message += " (did you mean '" + suggestion + "'?)";
            }
            throw CompileError(message);
        }
    }
    compile_expression(base);
    std::optional<TypeRef> base_type = expression_type(base);
    if (base_type) {
        check_member_visibility(base_type->name, Node->name, Node->line);
        check_known_member(*base_type, Node->name, Node->line);
        if (base->kind == NodeKind::Ident && base->name == "this") {
            check_const_method_call(base_type->name, Node->name, Node->line);
        }
    }
    emit(OpCode::GetField, string_constant(Node->name));
    if (base_type) {
        // reading a `T&` field loads the referent, like a `T&` variable
        TypeRef* declared = field_type(base_type->name, Node->name);
        if (declared && is_reference_value(*declared)) {
            emit(OpCode::LoadRef);
        }
    }
}

std::vector<std::string> Compiler::flatten_path(const NodePtr& Node) const {
    if (!Node) {
        return {};
    }
    if (Node->kind == NodeKind::Ident) {
        return {Node->name};
    }
    if (Node->kind == NodeKind::Member) {
        std::vector<std::string> base = flatten_path(Node->children[0]);
        if (base.empty()) {
            return {};
        }
        base.push_back(Node->name);
        return base;
    }
    return {};
}

void Compiler::compile_class(const NodePtr& Node, bool is_struct) {
    std::string qualified = qualified_name(Node->name);
    bool is_interface = Node->kind == NodeKind::InterfaceDecl;
    std::string saved_context = class_context;
    class_context = qualified;
    std::set<std::string> saved_generics = current_generics;
    for (const std::string& generic : Node->names) {
        current_generics.insert(generic);
    }
    emit(OpCode::MakeClass, string_constant(qualified));
    emit(OpCode::DefineGlobal, string_constant(qualified));

    ClassInfo class_info;
    class_info.name = qualified;
    class_info.is_struct = is_struct;
    if (!Node->text.empty()) {
        class_info.parent = Node->text;
        if (global_names.count(qualified_name(class_info.parent))) {
            class_info.parent = qualified_name(class_info.parent);
        }
    }
    if (!class_info.parent.empty()) {
        if (interface_names.count(class_info.parent)) {
            // a class naming an interface as its parent must implement every
            // method the interface declares
            std::vector<std::string> missing;
            auto methods = class_methods.find(class_info.parent);
            if (methods != class_methods.end()) {
                for (const std::string& method : methods->second) {
                    if (!class_provides(qualified, method)) {
                        missing.push_back(method);
                    }
                }
            }
            if (!missing.empty()) {
                std::string list;
                for (size_t index = 0; index < missing.size(); index++) {
                    list += (index > 0 ? ", " : "") + std::string("'") + missing[index] + "'";
                }
                throw CompileError(
                    "line " + std::to_string(Node->line) + ": class '" + Node->name +
                    "' does not implement " + list + " required by interface '" +
                    class_info.parent + "'");
            }
        }
        emit(OpCode::GetGlobal, string_constant(qualified));
        emit(OpCode::GetGlobal, string_constant(class_info.parent));
        emit(OpCode::Inherit);
        emit(OpCode::Pop);
    }
    if (is_struct) {
        emit(OpCode::GetGlobal, string_constant(qualified));
        emit(OpCode::True);
        emit(OpCode::MarkStruct);
        emit(OpCode::Pop);
    }

    for (const NodePtr& member : Node->children) {
        if (member->kind == NodeKind::Field) {
            check_type(member->type, member->line);
            if (member->text == "static") {
                if (!member->children.empty()) {
                    compile_expression(member->children[0]);
                } else {
                    emit(OpCode::Null);
                }
                global_types[qualified + "." + member->name] = member->type;
                emit_numeric_cast(member->type);
                emit(OpCode::DefineGlobal, string_constant(qualified + "." + member->name));
                continue;
            }
            emit(OpCode::GetGlobal, string_constant(qualified));
            if (!member->children.empty()) {
                compile_expression(member->children[0]);
            } else {
                emit(OpCode::Null);
            }
            emit_numeric_cast(member->type);
            emit(OpCode::ClassField, string_constant(member->name));
        }
    }
    for (const NodePtr& member : Node->children) {
        if (member->kind == NodeKind::Field && member->text != "static") {
            class_info.fields.push_back(member->name);
            class_info.field_types.push_back(member->type.to_string());
            if (!member->children.empty()) {
                class_info.has_field_defaults = true;
            }
        } else if (member->kind == NodeKind::Constructor ||
                   (member->kind == NodeKind::FnDecl && member->name == "constructor")) {
            // both `Class(...)` and `fn constructor(...)` are constructors
            class_info.has_constructor = true;
        }
    }
    output.classes.push_back(class_info);

    std::vector<std::string> field_names;
    for (const NodePtr& member : Node->children) {
        if (member->kind == NodeKind::Field && member->text != "static") {
            field_names.push_back(member->name);
        }
    }

    mutable_fields.clear();
    for (const NodePtr& member : Node->children) {
        if (member->kind == NodeKind::Field && member->flag && member->text != "static") {
            mutable_fields.insert(member->name);
        }
    }
    std::string saved_class = current_class;
    current_class = qualified;

    for (const NodePtr& member : Node->children) {
        if (member->kind == NodeKind::FnDecl) {
            if (is_interface) {
                // a declaration only: the implementing class provides the body
                check_type(member->type, member->line);
                for (const Param& parameter : member->params) {
                    check_type(parameter.type, member->line);
                }
                continue;
            }
            int proto_index = compile_function(member, true, false);
            emit(OpCode::GetGlobal, string_constant(qualified));
            emit(OpCode::Closure, proto_index);
            emit(OpCode::Method, string_constant(member->name));
        } else if (member->kind == NodeKind::Constructor) {
            NodePtr fn = make_node(NodeKind::FnDecl, member->line);
            fn->name = "constructor";
            fn->params = member->params;
            if (member->text.empty()) {
                fn->children = member->children;
            } else {
                NodePtr body = make_node(NodeKind::Block, member->line);
                auto add_assign = [&](const std::string& field, NodePtr value) {
                    NodePtr target = make_node(NodeKind::Member, member->line);
                    NodePtr this_expr = make_node(NodeKind::Ident, member->line);
                    this_expr->name = "this";
                    target->children.push_back(this_expr);
                    target->name = field;
                    NodePtr assign = make_node(NodeKind::Assign, member->line);
                    assign->text = "=";
                    assign->children.push_back(target);
                    assign->children.push_back(value);
                    NodePtr statement = make_node(NodeKind::ExprStmt, member->line);
                    statement->children.push_back(assign);
                    body->body.push_back(statement);
                };
                if (member->text == "set_all") {
                    for (size_t index = 0; index < field_names.size() && index < member->params.size(); index++) {
                        NodePtr value = make_node(NodeKind::Ident, member->line);
                        value->name = "$arg" + std::to_string(index);
                        add_assign(field_names[index], value);
                    }
                } else if (member->text == "zero_all") {
                    for (const std::string& field : field_names) {
                        add_assign(field, make_node(NodeKind::NullLit, member->line));
                    }
                }
                for (const NodePtr& statement : member->children[0]->body) {
                    body->body.push_back(statement);
                }
                fn->children.push_back(body);
            }
            int proto_index = compile_function(fn, true, true);
            emit(OpCode::GetGlobal, string_constant(qualified));
            emit(OpCode::Closure, proto_index);
            emit(OpCode::Method, string_constant("constructor"));
        }
    }
    current_class = saved_class;
    class_context = saved_context;
    current_generics = saved_generics;
}

std::string Compiler::extern_type_code(const TypeRef& type) {
    std::function<std::string(TypeRef, int)> encode = [&](TypeRef current, int depth) -> std::string {
        for (int guard = 0; guard < 16; guard++) {
            auto alias = typedef_aliases.find(current.name);
            if (alias == typedef_aliases.end() || alias->second.name == current.name) {
                break;
            }
            current.pointer_depth += alias->second.pointer_depth;
            if (alias->second.is_array) {
                current.is_array = true;
            }
            current.name = alias->second.name;
        }
        if (current.is_array) {
            return "P";
        }
        if (current.pointer_depth > 0) {
            if (current.name == "char" && current.pointer_depth == 1) {
                return "p";
            }
            return "P";
        }
        if (current.name == "string") {
            return "p";
        }
        if (current.name == "void") {
            return "v";
        }
        if (current.name == "bool") {
            return "b";
        }
        if (current.name == "f32" || current.name == "f16") {
            return "F32";
        }
        if (current.name == "f64") {
            return "f";
        }
        if (current.name.size() > 1 && (current.name[0] == 'i' || current.name[0] == 'u') &&
            std::isdigit(static_cast<unsigned char>(current.name[1]))) {
            bool is_signed = current.name[0] == 'i';
            int bits = 64;
            try {
                bits = std::stoi(current.name.substr(1));
            } catch (...) {
                bits = 64;
            }
            if (bits >= 128) {
                return "Q";
            }
            if (bits == 64) {
                return is_signed ? "i" : "U64";
            }
            return std::string(is_signed ? "I" : "U") + std::to_string(bits);
        }
        auto order = class_field_order.find(current.name);
        if (order != class_field_order.end() && !order->second.empty()) {
            if (depth > 16) {
                throw CompileError("struct '" + current.name + "' is recursive by value and cannot be passed to extern functions");
            }
            std::string qualified = current.name;
            auto known = class_qualified.find(current.name);
            if (known != class_qualified.end()) {
                qualified = known->second;
            }
            std::string code = "S" + qualified + "{";
            for (const std::string& field : order->second) {
                auto field_type = class_fields.find(current.name + "." + field);
                if (field_type == class_fields.end()) {
                    continue;
                }
                code += field + ":" + encode(field_type->second, depth + 1) + ",";
            }
            code += "}";
            return code;
        }
        return "i";
    };
    return encode(type, 0);
}

void Compiler::emit_extern_binding(const NodePtr& fn) {
    std::string library = resolve_declared_library(fn->text, fn->source_file);
    std::string import_library = resolve_declared_library(fn->import_library, fn->source_file);
    emit(OpCode::GetGlobal, string_constant("__bind_extern"));
    emit(OpCode::Constant, string_constant(library));
    emit(OpCode::Constant, string_constant(fn->name));
    std::string signature;
    for (const Param& parameter : fn->params) {
        if (parameter.is_variadic) {
            signature += "...";
            continue;
        }
        signature += extern_type_code(parameter.type);
    }
    signature += ":";
    signature += extern_type_code(fn->type);
    emit(OpCode::Constant, string_constant(signature));
    emit(OpCode::Constant, string_constant(import_library));
    emit(OpCode::Call, 4);
    emit(OpCode::DefineGlobal, string_constant(qualified_name(fn->name)));
}

void Compiler::compile_enum(const NodePtr& Node) {
    std::string qualified = qualified_name(Node->name);
    __int128 next_value = 0;
    bool next_known = true;
    EnumInfo enum_info;
    enum_info.name = qualified;
    for (const NodePtr& member : Node->children) {
        EnumMemberInfo entry;
        entry.name = member->name;
        if (!member->children.empty()) {
            compile_expression(member->children[0]);
            if (member->children[0]->kind == NodeKind::IntLit) {
                next_value = member->children[0]->int_value + 1;
                next_known = true;
                entry.has_value = true;
                entry.value = member->children[0]->int_value;
            } else {
                next_value++;
                next_known = false;
            }
        } else {
            emit(OpCode::Constant, int_constant(next_value));
            if (next_known) {
                entry.has_value = true;
                entry.value = next_value;
            }
            next_value++;
        }
        enum_info.members.push_back(entry);
        emit(OpCode::DefineGlobal, string_constant(qualified + "." + member->name));
    }
    output.enums.push_back(enum_info);
}

int Compiler::compile_function(const NodePtr& fn, bool is_method, bool is_constructor) {
    auto proto_ptr = std::make_shared<FunctionProto>();
    proto_ptr->name = fn->name.empty() ? "<lambda>" : fn->name;
    proto_ptr->is_method = is_method;
    proto_ptr->is_constructor = is_constructor;
    proto_ptr->is_exported = fn->text.find("export") != std::string::npos;
    int proto_index = static_cast<int>(output.functions.size());
    output.functions.push_back(proto_ptr);

    FunctionState state;
    state.proto = proto_ptr;
    state.is_constructor = is_constructor;
    state.is_const_method = fn->text == "const";
    functions.push_back(state);
    size_t errors_before = collected_errors.size();
    std::set<std::string> saved_generics = current_generics;
    for (const std::string& generic : fn->names) {
        current_generics.insert(generic);
    }
    push_scope();

    int offset = 0;
    if (is_method || is_constructor) {
        int this_slot = add_local("this");
        TypeRef this_type;
        this_type.name = current_class;
        current().slot_types[this_slot] = this_type;
        offset = 1;
    }
    for (size_t index = 0; index < fn->params.size(); index++) {
        const Param& parameter = fn->params[index];
        check_type(parameter.type, fn->line);
        std::string parameter_name = parameter.name.empty()
            ? "$arg" + std::to_string(index)
            : parameter.name;
        add_local(parameter_name);
        current().slot_types[static_cast<int>(proto_ptr->locals.size()) - 1] = parameter.type;
        proto_ptr->params.push_back(parameter_name);
        proto_ptr->param_types.push_back(parameter.type.to_string());
        if (parameter.is_variadic) {
            proto_ptr->variadic_index = static_cast<int>(proto_ptr->params.size() - 1);
        }
    }
    check_type(fn->type, fn->line);
    current().return_type = fn->type;
    proto_ptr->return_type = fn->type.to_string();

    NodePtr body = fn->children[0];

    for (size_t index = 0; index < fn->params.size(); index++) {
        const Param& parameter = fn->params[index];
        if (!parameter.default_) {
            continue;
        }
        emit(OpCode::Argc);
        emit(OpCode::Constant, int_constant(static_cast<long long>(index)));
        emit(OpCode::Gt);
        int not_provided_jump = emit_jump(OpCode::JumpIfFalse);
        emit(OpCode::GetLocal, 0, static_cast<int>(index) + offset);
        int is_null_jump = emit_jump(OpCode::JumpIfFalse);
        int end_jump = emit_jump(OpCode::Jump);
        patch_jump(not_provided_jump);
        patch_jump(is_null_jump);
        compile_expression(parameter.default_);
        emit(OpCode::SetLocal, 0, static_cast<int>(index) + offset);
        emit(OpCode::Pop);
        patch_jump(end_jump);
    }

    for (size_t index = 0; index < fn->params.size(); index++) {
        const Param& parameter = fn->params[index];
        if (parameter.is_variadic) {
            continue;
        }
        int slot = static_cast<int>(index) + offset;
        emit(OpCode::GetLocal, 0, slot);
        emit_numeric_cast(parameter.type);
        emit(OpCode::SetLocal, 0, slot);
        emit(OpCode::Pop);
    }

    if (body->kind == NodeKind::Block) {
        compile_statements(body->body);
    } else {
        compile_statement(body);
    }

    bool returns_value = is_constructor || fn->type.name.empty() || fn->type.name == "void";
    bool had_error = collected_errors.size() > errors_before;
    if (!returns_value && !had_error && !statement_returns(body)) {
        throw CompileError("line " + std::to_string(fn->line) + ": non-void function '" +
                           proto_ptr->name + "' can reach the end without returning a value");
    }

    // unused locals: declared but never read (parameters and hidden names are
    // not reported)
    int parameter_count = offset + static_cast<int>(fn->params.size());
    for (size_t slot = 0; slot < proto_ptr->locals.size(); slot++) {
        const std::string& name = proto_ptr->locals[slot];
        if (static_cast<int>(slot) < parameter_count || name.empty() || name == "this" ||
            name[0] == '$' || current().read_slots.count(static_cast<int>(slot))) {
            continue;
        }
        auto declared_at = current().slot_lines.find(static_cast<int>(slot));
        warn(declared_at == current().slot_lines.end() ? fn->line : declared_at->second,
             "unused variable '" + name + "'");
    }

    if (is_constructor) {
        emit(OpCode::GetLocal, 0, 0);
        emit(OpCode::Return);
    } else {
        emit(OpCode::Null);
        emit(OpCode::Return);
    }

    pop_scope();
    functions.pop_back();
    current_generics = saved_generics;
    return proto_index;
}

}

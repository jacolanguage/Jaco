#pragma once

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "jaco/Ast.hpp"
#include "jaco/Bytecode.hpp"

namespace Jaco {

enum class ResolvedKind { Local, Global, Member, Field, None };

class Compiler {
public:
    Chunk compile(const NodePtr& program, int level = 0,
                  std::vector<std::string>* warnings = nullptr);

private:
    struct LoopState {
        bool is_switch = false;
        std::vector<int> break_jumps;
        std::vector<int> continue_jumps;
    };

    struct FunctionState {
        std::shared_ptr<FunctionProto> proto;
        std::vector<LoopState> loops;
        std::vector<std::map<std::string, int>> scopes;
        std::map<int, TypeRef> slot_types;
        std::set<int> read_slots;
        std::map<int, int> slot_lines;
        TypeRef return_type;
        bool is_constructor = false;
        bool is_const_method = false;
    };

    struct ResolvedName {
        ResolvedKind kind_value = ResolvedKind::None;
        int depth = 0;
        int slot = 0;
        std::string global_name;
        std::string member_name;
    };

    Chunk output;
    std::vector<FunctionState> functions;
    std::vector<std::string> namespace_stack;
    std::set<std::string> global_names;
    std::set<std::string> type_names;
    std::set<std::string> mutable_fields;
    std::string current_class;
    std::string class_context;
    std::vector<std::string> using_namespaces;
    std::map<std::string, TypeRef> global_types;
    std::map<std::string, TypeRef> function_return_types;
    std::map<std::string, std::vector<TypeRef>> function_param_types;
    std::map<std::string, TypeRef> class_fields;
    std::map<std::string, std::vector<std::string>> class_field_order;
    std::map<std::string, std::string> class_qualified;
    std::map<std::string, std::string> class_parents;
    // interfaces are compile-time classes: no fields, methods without bodies
    std::set<std::string> interface_names;
    std::map<std::string, int> generic_arity;
    std::set<std::string> current_generics;
    std::map<std::string, std::set<std::string>> private_members;
    std::map<std::string, std::set<std::string>> class_methods;
    std::map<std::string, std::set<std::string>> const_methods;
    std::map<std::string, std::set<std::string>> static_methods;
    std::map<std::string, TypeRef> class_method_returns;
    std::map<std::string, std::vector<TypeRef>> class_method_params;
    std::map<std::string, std::vector<std::string>> enum_members;
    std::map<std::string, TypeRef> typedef_aliases;    int hidden_counter = 0;
    int optimization_level = 0;
    int current_line = 1;
    std::vector<std::string> collected_errors;
    std::vector<std::string>* warnings_out = nullptr;
    // set while compile_reference compiles a call whose `T&` result must stay
    // a reference instead of being loaded
    bool reference_load_suppressed = false;

    FunctionState& current();
    FunctionProto& proto();
    int code_size() const;
    void emit(OpCode op, int operand = 0, int operand2 = 0);
    int emit_jump(OpCode op);
    void patch_jump(int index);
    int add_constant(const Constant& Value);
    int string_constant(const std::string& Value);
    int int_constant(long long Value);

    void collect_globals(const std::vector<NodePtr>& items, const std::string& prefix);
    void check_type(const TypeRef& type, int line);
    std::string suggest_name(const std::string& name, bool include_types = false);
    std::string qualified_name(const std::string& name);
    std::string resolve_global_path(const std::string& name);
    int add_local(const std::string& name);
    void push_scope();
    void pop_scope();
    int find_local_in_function(const FunctionState& state, const std::string& name);
    ResolvedName resolve_name(const std::string& name);
    std::string hidden_name(const std::string& base);
    void prescan_locals(const NodePtr& Node);

    void compile_item(const NodePtr& item);
    void compile_statement(const NodePtr& statement);
    void compile_statements(const std::vector<NodePtr>& statements);
    void warn(int line, const std::string& message);
    void check_shadowing(const std::string& name, int line);
    bool statement_terminates(const NodePtr& statement);
    void compile_match_expr(const NodePtr& match);
    void check_match_exhaustive(const NodePtr& match);
    void compile_block(const NodePtr& block);
    void compile_expression(const NodePtr& expression);
    void compile_binary(const NodePtr& Node);
    void emit_numeric_cast(const TypeRef& type);
    TypeRef* variable_type(const ResolvedName& resolved);
    TypeRef* field_type(const std::string& class_name, const std::string& field_name);
    std::string normalize_class(const std::string& name);
    std::string private_owner(const std::string& class_name, const std::string& member_name);
    void check_member_visibility(const std::string& class_name, const std::string& member_name, int line);
    void check_static_member_visibility(const std::string& resolved_path, int line);
    std::string method_owner(const std::string& class_name, const std::string& method_name);
    TypeRef* method_return_type(const std::string& class_name, const std::string& method_name);
    bool compile_operator_call(const NodePtr& Node);
    void check_const_method_call(const std::string& class_name, const std::string& method_name, int line);
    bool is_known_class(const std::string& name);
    bool class_provides(const std::string& class_name, const std::string& method);
    void check_interface_destination(const TypeRef& declared, const NodePtr& value, int line);
    void check_known_member(const TypeRef& base_type, const std::string& member_name, int line);
    std::optional<TypeRef> expression_type(const NodePtr& expression);
    std::optional<TypeRef> element_type(const TypeRef& container);
    void compile_assign(const NodePtr& Node);
    void compile_reference(const NodePtr& target, bool for_argument = false);
    TypeRef* call_return_type(const NodePtr& callee);
    std::vector<TypeRef>* call_param_types(const NodePtr& callee);
    void check_function_argument(const TypeRef& expected, const NodePtr& argument, int line);
    void check_mutation(const NodePtr& target, int line);
    void compile_inc_dec(const NodePtr& Node);
    void compile_member(const NodePtr& Node);
    void compile_class(const NodePtr& Node, bool is_struct);
    void compile_enum(const NodePtr& Node);
    int compile_function(const NodePtr& fn, bool is_method, bool is_constructor);
    std::string extern_type_code(const TypeRef& type);
    void emit_extern_binding(const NodePtr& fn);

    void push_loop(bool is_switch);
    void pop_loop();
    LoopState& loop();
    void compile_break();
    void compile_continue();
    bool statement_returns(const NodePtr& statement);

    std::vector<std::string> flatten_path(const NodePtr& Node) const;
};

Chunk compile_source(const NodePtr& program, int level = 0,
                     std::vector<std::string>* warnings = nullptr);

}

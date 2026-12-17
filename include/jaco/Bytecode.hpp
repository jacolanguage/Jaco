#pragma once

#include <memory>
#include <string>
#include <vector>

#include "jaco/Common.hpp"

namespace Jaco {

enum class OpCode : uint8_t {
    Constant, Null, True, False,
    Pop, Dup, Dup2, Swap,
    GetLocal, SetLocal, GetGlobal, DefineGlobal, SetGlobal,
    GetField, SetField, GetIndex, SetIndex, SuperGet,
    Add, Sub, Mul, Div, Mod, Pow, Neg, Not, BitNot, BitAnd, BitOr, BitXor, Shl, Shr,
    Eq, Ne, Lt, Le, Gt, Ge,
    Jump, JumpIfFalse, JumpIfTrue, Loop,
    Call, Return, Argc,
    MakeArray, MakeRange, MakeClass, Inherit, Method, ClassField, NewInstance, MarkStruct,
    Closure, Length, Cast,
    GetRef, LoadRef, StoreRef,
    GetGlobalRef, GetFieldRef, GetIndexRef
};

struct Instruction {
    OpCode op = OpCode::Null;
    int operand = 0;
    int operand2 = 0;
    int line = 1;
};

enum class ConstantKind { Int, Float, String };

struct Constant {
    ConstantKind kind_value = ConstantKind::Int;
    __int128 int_value = 0;
    double float_value = 0;
    std::string string_value;
};

struct FunctionProto {
    std::string name;
    std::vector<std::string> params;
    std::vector<std::string> param_types;   // parallel to params
    std::string return_type;
    std::vector<std::string> locals;
    std::vector<Instruction> code;
    std::vector<Constant> constants;
    bool is_method = false;
    bool is_constructor = false;
    int variadic_index = -1;
    // `export fn f(...)`: a library exposes it as a C symbol
    bool is_exported = false;
};

// Compile-time class metadata, serialized with the bytecode so a native
// backend does not have to reverse-engineer the MakeClass/Method/ClassField
// instructions. Fields are the class's own instance fields in declaration
// order; inherited ones are reached through parent.
struct ClassInfo {
    std::string name;
    std::string parent;
    std::vector<std::string> fields;
    std::vector<std::string> field_types;   // parallel to fields
    bool is_struct = false;
    bool has_constructor = false;
    bool has_field_defaults = false;
};

struct EnumMemberInfo {
    std::string name;
    bool has_value = false;
    __int128 value = 0;
};

struct EnumInfo {
    std::string name;
    std::vector<EnumMemberInfo> members;
};

struct Chunk {
    std::vector<std::shared_ptr<FunctionProto>> functions;
    std::vector<ClassInfo> classes;
    std::vector<EnumInfo> enums;
    int entry = -1;
};

std::string op_code_name(OpCode op);

}

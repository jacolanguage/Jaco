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
    Closure, Length, Cast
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
    std::vector<std::string> locals;
    std::vector<Instruction> code;
    std::vector<Constant> constants;
    bool is_method = false;
    bool is_constructor = false;
    int variadic_index = -1;
};

struct Chunk {
    std::vector<std::shared_ptr<FunctionProto>> functions;
    int entry = -1;
};

std::string op_code_name(OpCode op);

}

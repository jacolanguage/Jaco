#include "jaco/Value.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "jaco/Gc.hpp"

namespace Jaco {

Value null_value() {
    return Value();
}

Value bool_value(bool data) {
    Value result;
    result.kind = ValueKind::Bool;
    result.bool_data = data;
    return result;
}

Value int_number(long long data) {
    return wide_number(data, 64, true);
}

Value wide_number(__int128 data, int bits, bool is_signed) {
    Value result;
    result.kind = ValueKind::Int;
    result.int_data = data;
    result.int_bits = bits;
    result.int_signed = is_signed;
    return result;
}

Value float_number(double data) {
    Value result;
    result.kind = ValueKind::Float;
    result.float_data = data;
    return result;
}

Value string_value(const std::string& data) {
    Value result;
    result.kind = ValueKind::String;
    result.string_data = std::make_shared<std::string>(data);
    return result;
}

Value array_value(std::vector<Value> items) {
    Value result;
    result.kind = ValueKind::Array;
    result.array_data = std::make_shared<ArrayObject>();
    gc_track(result.array_data);
    result.array_data->items = std::move(items);
    return result;
}

Value object_value(std::shared_ptr<ClassObject> klass) {
    Value result;
    result.kind = ValueKind::Object;
    result.object_data = std::make_shared<ObjectInstance>();
    gc_track(result.object_data);
    result.object_data->klass = std::move(klass);
    return result;
}

Value class_value(std::shared_ptr<ClassObject> klass) {
    Value result;
    result.kind = ValueKind::Class;
    result.class_data = std::move(klass);
    gc_track(result.class_data);
    return result;
}

Value function_value(const std::shared_ptr<FunctionProto>& proto, std::shared_ptr<Frame> captured) {
    Value result;
    result.kind = ValueKind::Function;
    result.function_data = std::make_shared<FunctionObject>();
    gc_track(result.function_data);
    result.function_data->proto = proto;
    result.function_data->captured = std::move(captured);
    return result;
}

Value native_value(const std::string& name, NativeFn fn) {
    Value result;
    result.kind = ValueKind::Native;
    result.native_data = std::make_shared<NativeFunction>();
    result.native_data->name = name;
    result.native_data->fn = std::move(fn);
    return result;
}

Value reference_value(std::shared_ptr<Frame> frame, int slot) {
    Value result;
    result.kind = ValueKind::Reference;
    result.reference_data = std::make_shared<ReferenceObject>();
    result.reference_data->frame = std::move(frame);
    result.reference_data->slot = slot;
    return result;
}

Value global_reference_value(const std::string& name) {
    Value result;
    result.kind = ValueKind::Reference;
    result.reference_data = std::make_shared<ReferenceObject>();
    result.reference_data->target = ReferenceObject::Target::Global;
    result.reference_data->name = name;
    return result;
}

Value field_reference_value(Value object, const std::string& name) {
    Value result;
    result.kind = ValueKind::Reference;
    result.reference_data = std::make_shared<ReferenceObject>();
    result.reference_data->target = ReferenceObject::Target::Field;
    result.reference_data->container = std::move(object);
    result.reference_data->name = name;
    return result;
}

Value element_reference_value(Value array, int index) {
    Value result;
    result.kind = ValueKind::Reference;
    result.reference_data = std::make_shared<ReferenceObject>();
    result.reference_data->target = ReferenceObject::Target::Element;
    result.reference_data->container = std::move(array);
    result.reference_data->index = index;
    return result;
}

bool truthy(const Value& input) {
    switch (input.kind) {
        case ValueKind::Null: return false;
        case ValueKind::Bool: return input.bool_data;
        case ValueKind::Int: return input.int_data != 0;
        case ValueKind::Float: return input.float_data != 0;
        case ValueKind::String: return input.string_data && !input.string_data->empty();
        case ValueKind::Array: return input.array_data && !input.array_data->items.empty();
        default: return true;
    }
}

long long to_int(const Value& input) {
    switch (input.kind) {
        case ValueKind::Bool: return input.bool_data ? 1 : 0;
        case ValueKind::Int: return static_cast<long long>(input.int_data);
        case ValueKind::Float: return static_cast<long long>(input.float_data);
        case ValueKind::String: return std::strtoll(input.string_data->c_str(), nullptr, 10);
        default: return 0;
    }
}

double to_double(const Value& input) {
    switch (input.kind) {
        case ValueKind::Bool: return input.bool_data ? 1.0 : 0.0;
        case ValueKind::Int: return wide_to_double(input.int_data);
        case ValueKind::Float: return input.float_data;
        case ValueKind::String: return std::strtod(input.string_data->c_str(), nullptr);
        default: return 0;
    }
}

namespace {

void format_number(double number, std::string& out) {
    char buffer[64];
    if (std::isnan(number)) {
        out += "nan";
        return;
    }
    if (std::isinf(number)) {
        out += number > 0 ? "inf" : "-inf";
        return;
    }
    if (std::fabs(number) < 1e15 && number == static_cast<double>(static_cast<long long>(number))) {
        std::snprintf(buffer, sizeof buffer, "%lld", static_cast<long long>(number));
    } else {
        std::snprintf(buffer, sizeof buffer, "%.15g", number);
    }
    out += buffer;
}

void quote_string(const std::string& text, std::string& out) {
    out += '"';
    for (char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\t': out += "\\t"; break;
            case '\r': out += "\\r"; break;
            default: out += c; break;
        }
    }
    out += '"';
}

void repr_into(const Value& input, bool nested, std::string& out) {
    switch (input.kind) {
        case ValueKind::Null: out += "null"; break;
        case ValueKind::Bool: out += input.bool_data ? "true" : "false"; break;
        case ValueKind::Int: out += wide_to_string(input.int_data, input.int_signed); break;
        case ValueKind::Float: format_number(input.float_data, out); break;
        case ValueKind::String:
            if (nested) quote_string(*input.string_data, out);
            else out += *input.string_data;
            break;
        case ValueKind::Array: {
            out += '[';
            for (size_t index = 0; index < input.array_data->items.size(); index++) {
                if (index) out += ", ";
                repr_into(input.array_data->items[index], true, out);
            }
            out += ']';
            break;
        }
        case ValueKind::Object:
            if (input.object_data->klass) {
                out += "<Object " + input.object_data->klass->name + ">";
            } else {
                out += "<Object>";
            }
            break;
        case ValueKind::Class: out += "<Class " + input.class_data->name + ">"; break;
        case ValueKind::Function:
            out += "<fn " + (input.function_data->proto ? input.function_data->proto->name : std::string("?")) + ">";
            break;
        case ValueKind::Native:
            out += "<native " + (input.native_data ? input.native_data->name : std::string("?")) + ">";
            break;
        case ValueKind::Reference:
            out += "<Reference>";
            break;
    }
}

bool is_numeric(const Value& input) {
    return input.kind == ValueKind::Int || input.kind == ValueKind::Float || input.kind == ValueKind::Bool;
}

}

static void unsigned_divmod(unsigned __int128 a, unsigned __int128 b,
                            unsigned __int128& q, unsigned __int128& r) {
    q = 0;
    r = 0;
    if (b == 0) {
        return;
    }
    for (int bit = 127; bit >= 0; bit--) {
        r = (r << 1) | ((a >> bit) & 1);
        if (r >= b) {
            r -= b;
            q |= (static_cast<unsigned __int128>(1) << bit);
        }
    }
}

std::string wide_to_string(__int128 data, bool is_signed) {
    if (data == 0) {
        return "0";
    }
    bool negative = is_signed && data < 0;
    unsigned __int128 magnitude;
    if (negative) {
        magnitude = static_cast<unsigned __int128>(-(data + 1)) + 1;
    } else {
        magnitude = static_cast<unsigned __int128>(data);
    }
    std::string digits;
    while (magnitude > 0) {
        unsigned __int128 quotient = 0;
        unsigned __int128 remainder = 0;
        unsigned_divmod(magnitude, 10, quotient, remainder);
        digits += static_cast<char>('0' + static_cast<int>(remainder));
        magnitude = quotient;
    }
    if (negative) {
        digits += '-';
    }
    std::reverse(digits.begin(), digits.end());
    return digits;
}

double wide_to_double(__int128 data) {
    bool negative = data < 0;
    unsigned __int128 magnitude = negative
        ? static_cast<unsigned __int128>(-(data + 1)) + 1
        : static_cast<unsigned __int128>(data);
    unsigned long long high = static_cast<unsigned long long>(magnitude >> 64);
    unsigned long long low = static_cast<unsigned long long>(magnitude);
    double result = static_cast<double>(high) * 18446744073709551616.0 + static_cast<double>(low);
    return negative ? -result : result;
}

__int128 wide_from_double(double data) {
    if (data != data) {
        return 0;
    }
    bool negative = data < 0;
    double magnitude = negative ? -data : data;
    __int128 result;
    if (magnitude < 9223372036854775808.0) {
        result = static_cast<long long>(magnitude);
    } else {
        const double scale = 18446744073709551616.0;
        double high_part = std::floor(magnitude / scale);
        double low_part = magnitude - high_part * scale;
        unsigned long long high = static_cast<unsigned long long>(high_part);
        unsigned long long low = static_cast<unsigned long long>(low_part);
        unsigned __int128 bits = (static_cast<unsigned __int128>(high) << 64) | low;
        result = static_cast<__int128>(bits);
    }
    return negative ? -result : result;
}

void wide_divmod(__int128 left, __int128 right, __int128& quotient, __int128& remainder) {
    quotient = 0;
    remainder = 0;
    if (right == 0) {
        return;
    }
    bool left_negative = left < 0;
    bool right_negative = right < 0;
    unsigned __int128 a = left_negative
        ? static_cast<unsigned __int128>(-(left + 1)) + 1
        : static_cast<unsigned __int128>(left);
    unsigned __int128 b = right_negative
        ? static_cast<unsigned __int128>(-(right + 1)) + 1
        : static_cast<unsigned __int128>(right);
    unsigned __int128 q = 0;
    unsigned __int128 r = 0;
    unsigned_divmod(a, b, q, r);
    __int128 signed_q = static_cast<__int128>(q);
    __int128 signed_r = static_cast<__int128>(r);
    if (left_negative != right_negative) {
        signed_q = -signed_q;
    }
    if (left_negative) {
        signed_r = -signed_r;
    }
    quotient = signed_q;
    remainder = signed_r;
}

std::string to_string(const Value& input) {
    std::string out;
    repr_into(input, false, out);
    return out;
}

std::string type_name(const Value& input) {
    switch (input.kind) {
        case ValueKind::Null: return "null";
        case ValueKind::Bool: return "bool";
        case ValueKind::Int: return "i64";
        case ValueKind::Float: return "f64";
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

bool values_equal(const Value& left, const Value& right) {
    if (is_numeric(left) && is_numeric(right)) {
        bool left_integer = left.kind == ValueKind::Int || left.kind == ValueKind::Bool;
        bool right_integer = right.kind == ValueKind::Int || right.kind == ValueKind::Bool;
        if (left_integer && right_integer) {
            __int128 left_value = left.kind == ValueKind::Bool ? (left.bool_data ? 1 : 0) : left.int_data;
            __int128 right_value = right.kind == ValueKind::Bool ? (right.bool_data ? 1 : 0) : right.int_data;
            return left_value == right_value;
        }
        return to_double(left) == to_double(right);
    }
    if (left.kind != right.kind) {
        return false;
    }
    switch (left.kind) {
        case ValueKind::Null: return true;
        case ValueKind::String: return *left.string_data == *right.string_data;
        case ValueKind::Array: {
            if (left.array_data->items.size() != right.array_data->items.size()) return false;
            for (size_t index = 0; index < left.array_data->items.size(); index++) {
                if (!values_equal(left.array_data->items[index], right.array_data->items[index])) return false;
            }
            return true;
        }
        case ValueKind::Object: return left.object_data == right.object_data;
        case ValueKind::Class: return left.class_data == right.class_data;
        case ValueKind::Function: return left.function_data == right.function_data;
        case ValueKind::Native: return left.native_data == right.native_data;
        case ValueKind::Reference: {
            const auto& left_ref = *left.reference_data;
            const auto& right_ref = *right.reference_data;
            // a generalized reference has no stable address to compare; it is
            // only equal to itself
            if (left_ref.target != ReferenceObject::Target::Slot ||
                right_ref.target != ReferenceObject::Target::Slot) {
                return left.reference_data == right.reference_data;
            }
            return left_ref.frame == right_ref.frame && left_ref.slot == right_ref.slot;
        }
        default: return false;
    }
}

std::string op_code_name(OpCode op) {
    switch (op) {
        case OpCode::Constant: return "Constant";
        case OpCode::Null: return "Null";
        case OpCode::True: return "True";
        case OpCode::False: return "False";
        case OpCode::Pop: return "Pop";
        case OpCode::Dup: return "Dup";
        case OpCode::Dup2: return "Dup2";
        case OpCode::Swap: return "Swap";
        case OpCode::GetLocal: return "GetLocal";
        case OpCode::SetLocal: return "SetLocal";
        case OpCode::GetGlobal: return "GetGlobal";
        case OpCode::DefineGlobal: return "DefineGlobal";
        case OpCode::SetGlobal: return "SetGlobal";
        case OpCode::GetField: return "GetField";
        case OpCode::SetField: return "SetField";
        case OpCode::GetIndex: return "GetIndex";
        case OpCode::SetIndex: return "SetIndex";
        case OpCode::SuperGet: return "SuperGet";
        case OpCode::Add: return "Add";
        case OpCode::Sub: return "Sub";
        case OpCode::Mul: return "Mul";
        case OpCode::Div: return "Div";
        case OpCode::Mod: return "Mod";
        case OpCode::Pow: return "Pow";
        case OpCode::Neg: return "Neg";
        case OpCode::Not: return "Not";
        case OpCode::BitNot: return "BitNot";
        case OpCode::BitAnd: return "BitAnd";
        case OpCode::BitOr: return "BitOr";
        case OpCode::BitXor: return "BitXor";
        case OpCode::Shl: return "Shl";
        case OpCode::Shr: return "Shr";
        case OpCode::Eq: return "Eq";
        case OpCode::Ne: return "Ne";
        case OpCode::Lt: return "Lt";
        case OpCode::Le: return "Le";
        case OpCode::Gt: return "Gt";
        case OpCode::Ge: return "Ge";
        case OpCode::Jump: return "Jump";
        case OpCode::JumpIfFalse: return "JumpIfFalse";
        case OpCode::JumpIfTrue: return "JumpIfTrue";
        case OpCode::Loop: return "Loop";
        case OpCode::Call: return "Call";
        case OpCode::Return: return "Return";
        case OpCode::Argc: return "Argc";
        case OpCode::MakeArray: return "MakeArray";
        case OpCode::MakeRange: return "MakeRange";
        case OpCode::MakeClass: return "MakeClass";
        case OpCode::Inherit: return "Inherit";
        case OpCode::Method: return "Method";
        case OpCode::ClassField: return "ClassField";
        case OpCode::NewInstance: return "NewInstance";
        case OpCode::MarkStruct: return "MarkStruct";
        case OpCode::Closure: return "Closure";
        case OpCode::Length: return "Length";
        case OpCode::Cast: return "Cast";
        case OpCode::GetRef: return "GetRef";
        case OpCode::LoadRef: return "LoadRef";
        case OpCode::StoreRef: return "StoreRef";
        case OpCode::GetGlobalRef: return "GetGlobalRef";
        case OpCode::GetFieldRef: return "GetFieldRef";
        case OpCode::GetIndexRef: return "GetIndexRef";
    }
    return "?";
}

}

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "jaco/Bytecode.hpp"
#include "jaco/Common.hpp"

namespace Jaco {

class Vm;

enum class ValueKind {
    Null, Bool, Int, Float, String, Array, Object, Class, Function, Native, Reference
};

struct Value;
struct Frame;
struct ClassObject;
struct FunctionObject;
struct ArrayObject;
struct ObjectInstance;
struct ReferenceObject;

struct Value {
    ValueKind kind = ValueKind::Null;
    bool bool_data = false;
    __int128 int_data = 0;
    int int_bits = 64;
    bool int_signed = true;
    double float_data = 0;
    std::shared_ptr<std::string> string_data;
    std::shared_ptr<ArrayObject> array_data;
    std::shared_ptr<ObjectInstance> object_data;
    std::shared_ptr<ClassObject> class_data;
    std::shared_ptr<FunctionObject> function_data;
    std::shared_ptr<struct NativeFunction> native_data;
    std::shared_ptr<ReferenceObject> reference_data;
};

struct ArrayObject {
    std::vector<Value> items;
};

struct ObjectInstance {
    std::shared_ptr<ClassObject> klass;
    std::unordered_map<std::string, Value> fields;
};

struct FunctionObject {
    std::shared_ptr<FunctionProto> proto;
    std::shared_ptr<Frame> captured;
    Value bound_this;
    bool has_bound_this = false;
};

struct ClassObject {
    std::string name;
    std::shared_ptr<ClassObject> parent;
    std::unordered_map<std::string, Value> methods;
    std::unordered_map<std::string, Value> default_fields;
    std::vector<std::string> field_order;
    std::shared_ptr<FunctionObject> constructor;
    bool is_struct = false;
};

struct Frame {
    std::shared_ptr<Frame> parent;
    std::vector<Value> slots;
};

// `&x` points at a mutable location. The common case is one slot of a frame
// (the shared_ptr keeps that frame alive for as long as the reference
// exists); a global variable, an object field and an array element are the
// others, addressed by name / by the container value and a name or index.
struct ReferenceObject {
    enum class Target { Slot, Global, Field, Element };
    Target target = Target::Slot;
    std::shared_ptr<Frame> frame;
    int slot = 0;
    std::string name;   // Global: the variable name; Field: the field name
    Value container;    // Field: the object; Element: the array
    int index = 0;      // Element
};

using NativeFn = std::function<Value(Vm&, std::vector<Value>&)>;

struct NativeFunction {
    std::string name;
    NativeFn fn;
};

Value null_value();
Value bool_value(bool data);
Value int_number(long long data);
Value wide_number(__int128 data, int bits = 64, bool is_signed = true);
Value float_number(double data);
Value string_value(const std::string& data);
Value array_value(std::vector<Value> items);
Value object_value(std::shared_ptr<ClassObject> klass);
Value class_value(std::shared_ptr<ClassObject> klass);
Value function_value(const std::shared_ptr<FunctionProto>& proto, std::shared_ptr<Frame> captured);
Value native_value(const std::string& name, NativeFn fn);
Value reference_value(std::shared_ptr<Frame> frame, int slot);
Value global_reference_value(const std::string& name);
Value field_reference_value(Value object, const std::string& name);
Value element_reference_value(Value array, int index);

std::string wide_to_string(__int128 data, bool is_signed = true);
double wide_to_double(__int128 data);
__int128 wide_from_double(double data);
void wide_divmod(__int128 left, __int128 right, __int128& quotient, __int128& remainder);

bool truthy(const Value& input);
long long to_int(const Value& input);
double to_double(const Value& input);
std::string to_string(const Value& input);
std::string type_name(const Value& input);
bool values_equal(const Value& left, const Value& right);

std::string op_code_name(OpCode op);

}

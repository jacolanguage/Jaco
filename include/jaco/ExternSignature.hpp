#pragma once

#include <string>
#include <utility>
#include <vector>

namespace Jaco {

// One type in an extern signature. The compiler encodes a declaration as text
// (see Compiler::extern_type_code) and the VM FFI and the native backend both
// decode it with parse_extern_signature.
//
// Grammar, one token per argument, then ':' and the return type:
//   v        void
//   i        i64                 I8/I16/I32   signed integers of that width
//   U8/U16/U32/U64               unsigned integers of that width
//   f        f64                 F4           f32
//   b        bool (one byte)
//   p        string / char*      P            raw pointer
//   Q        128-bit integer (unsupported by the FFI)
//   SName{field:type,field:type}  struct by value, fields in layout order
//   ...      variadic marker, only before ':'
struct ExternType {
    enum class Kind { Void, Int, Float, Bool, Pointer, String, Struct, Unsupported };

    Kind kind = Kind::Void;
    int bits = 64;
    bool is_signed = true;
    std::string name;
    std::vector<std::pair<std::string, ExternType>> fields;

    int size() const;
    int alignment() const;
};

struct ExternSignature {
    std::vector<ExternType> params;
    ExternType result;
    bool variadic = false;
};

ExternSignature parse_extern_signature(const std::string& text);

}

#include "jaco/BytecodeIO.hpp"

#include <cstdint>
#include <cstring>
#include <fstream>
#include <sstream>

#include "jaco/Common.hpp"
#include "jaco/Value.hpp"

namespace Jaco {

// The bytecode file layout is fixed and endian-independent:
//
//   header   magic[6] = "JACOBC", u16 version (little-endian)
//   entry    i32 (function index, -1 when there is no entry)
//   count    i32 number of functions
//   function name(str), is_method(u8), is_constructor(u8), variadic(i32),
//            params: count(i32) + str*, param types: count(i32) + str*,
//            return type(str), locals: count(i32) + str*,
//            constants: count(i32) + (kind u8, payload),
//            code: count(i32) + (op i32, operand i32, operand2 i32, line i32)
//   classes  count(i32) + (name str, parent str, is_struct u8,
//                          has_constructor u8, has_field_defaults u8,
//                          fields count(i32) + (name str, type str))
//   enums    count(i32) + (name str, members count(i32) +
//                          (name str, has_value u8, value i128?))
//
// str      = i32 byte length + raw bytes
// constant = kind 0: i128 as two u64 (low, high);
//            kind 1: f64 as its u64 bit pattern;
//            kind 2: str
//
// Everything numeric is little-endian and fixed width, so a saved file reads
// back exactly on any host. Bump format_version whenever the layout changes;
// the reader rejects anything else instead of misreading it.

namespace {

const char magic[6] = {'J', 'A', 'C', 'O', 'B', 'C'};
constexpr uint16_t format_version = 6;

// The old unversioned files were "JACOBC01": magic followed by the ASCII "01".
constexpr uint16_t legacy_version = ('0' | ('1' << 8));

// Counts and lengths come from the file, so a corrupt file must not be able to
// request an absurd allocation.
constexpr int32_t max_count = 1 << 28;

void write_u8(std::ostream& stream, uint8_t Value) {
    stream.put(static_cast<char>(Value));
}

uint8_t read_u8(std::istream& stream) {
    char Value = 0;
    stream.get(Value);
    if (!stream) {
        throw CompileError("truncated bytecode file");
    }
    return static_cast<uint8_t>(Value);
}

void write_u16(std::ostream& stream, uint16_t Value) {
    for (int byte = 0; byte < 2; byte++) {
        write_u8(stream, static_cast<uint8_t>(Value >> (byte * 8)));
    }
}

uint16_t read_u16(std::istream& stream) {
    uint16_t Value = 0;
    for (int byte = 0; byte < 2; byte++) {
        Value |= static_cast<uint16_t>(read_u8(stream)) << (byte * 8);
    }
    return Value;
}

void write_u32(std::ostream& stream, uint32_t Value) {
    for (int byte = 0; byte < 4; byte++) {
        write_u8(stream, static_cast<uint8_t>(Value >> (byte * 8)));
    }
}

uint32_t read_u32(std::istream& stream) {
    uint32_t Value = 0;
    for (int byte = 0; byte < 4; byte++) {
        Value |= static_cast<uint32_t>(read_u8(stream)) << (byte * 8);
    }
    return Value;
}

void write_u64(std::ostream& stream, uint64_t Value) {
    for (int byte = 0; byte < 8; byte++) {
        write_u8(stream, static_cast<uint8_t>(Value >> (byte * 8)));
    }
}

uint64_t read_u64(std::istream& stream) {
    uint64_t Value = 0;
    for (int byte = 0; byte < 8; byte++) {
        Value |= static_cast<uint64_t>(read_u8(stream)) << (byte * 8);
    }
    return Value;
}

void write_int32(std::ostream& stream, int32_t Value) {
    write_u32(stream, static_cast<uint32_t>(Value));
}

int32_t read_int32(std::istream& stream) {
    return static_cast<int32_t>(read_u32(stream));
}

void write_double(std::ostream& stream, double Value) {
    uint64_t bits = 0;
    std::memcpy(&bits, &Value, sizeof bits);
    write_u64(stream, bits);
}

double read_double(std::istream& stream) {
    uint64_t bits = read_u64(stream);
    double Value = 0;
    std::memcpy(&Value, &bits, sizeof Value);
    return Value;
}

void write_wide(std::ostream& stream, __int128 value) {
    // two's complement, exactly 128 bits: low half first, then the high half
    uint64_t low = static_cast<uint64_t>(value);
    uint64_t high = static_cast<uint64_t>(static_cast<unsigned __int128>(value) >> 64);
    write_u64(stream, low);
    write_u64(stream, high);
}

__int128 read_wide(std::istream& stream) {
    uint64_t low = read_u64(stream);
    uint64_t high = read_u64(stream);
    unsigned __int128 bits = (static_cast<unsigned __int128>(high) << 64) | low;
    return static_cast<__int128>(bits);
}

void write_string(std::ostream& stream, const std::string& text) {
    write_int32(stream, static_cast<int32_t>(text.size()));
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string read_string(std::istream& stream) {
    int32_t length = read_int32(stream);
    if (length < 0 || length > max_count) {
        throw CompileError("invalid string length in bytecode file");
    }
    // never allocate for bytes the file cannot contain
    std::streampos here = stream.tellg();
    if (here != std::streampos(-1)) {
        stream.seekg(0, std::ios::end);
        std::streampos end = stream.tellg();
        stream.seekg(here);
        if (end != std::streampos(-1) && length > (end - here)) {
            throw CompileError("truncated bytecode file");
        }
    }
    std::string text(static_cast<size_t>(length), '\0');
    stream.read(text.data(), length);
    if (!stream) {
        throw CompileError("truncated bytecode file");
    }
    return text;
}

int32_t read_count(std::istream& stream, const char* what) {
    int32_t count = read_int32(stream);
    if (count < 0 || count > max_count) {
        throw CompileError(std::string("invalid ") + what + " count in bytecode file");
    }
    return count;
}

void write_bool(std::ostream& stream, bool Value) {
    write_u8(stream, Value ? 1 : 0);
}

bool read_bool(std::istream& stream) {
    return read_u8(stream) != 0;
}

} // namespace

namespace {

void write_chunk(std::ostream& stream, const Chunk& program) {
    stream.write(magic, sizeof magic);
    write_u16(stream, format_version);
    write_int32(stream, program.entry);
    write_int32(stream, static_cast<int32_t>(program.functions.size()));
    for (const auto& function : program.functions) {
        write_string(stream, function->name);
        write_bool(stream, function->is_method);
        write_bool(stream, function->is_constructor);
        write_bool(stream, function->is_exported);
        write_int32(stream, function->variadic_index);
        write_int32(stream, static_cast<int32_t>(function->params.size()));
        for (const std::string& Param : function->params) {
            write_string(stream, Param);
        }
        write_int32(stream, static_cast<int32_t>(function->param_types.size()));
        for (const std::string& type : function->param_types) {
            write_string(stream, type);
        }
        write_string(stream, function->return_type);
        write_int32(stream, static_cast<int32_t>(function->locals.size()));
        for (const std::string& local : function->locals) {
            write_string(stream, local);
        }
        write_int32(stream, static_cast<int32_t>(function->constants.size()));
        for (const Constant& item : function->constants) {
            write_u8(stream, static_cast<uint8_t>(item.kind_value));
            if (item.kind_value == ConstantKind::Int) {
                write_wide(stream, item.int_value);
            } else if (item.kind_value == ConstantKind::Float) {
                write_double(stream, item.float_value);
            } else {
                write_string(stream, item.string_value);
            }
        }
        write_int32(stream, static_cast<int32_t>(function->code.size()));
        for (const Instruction& inst : function->code) {
            write_int32(stream, static_cast<int32_t>(inst.op));
            write_int32(stream, inst.operand);
            write_int32(stream, inst.operand2);
            write_int32(stream, inst.line);
        }
    }
    write_int32(stream, static_cast<int32_t>(program.classes.size()));
    for (const ClassInfo& klass : program.classes) {
        write_string(stream, klass.name);
        write_string(stream, klass.parent);
        write_bool(stream, klass.is_struct);
        write_bool(stream, klass.has_constructor);
        write_bool(stream, klass.has_field_defaults);
        write_int32(stream, static_cast<int32_t>(klass.fields.size()));
        for (size_t index = 0; index < klass.fields.size(); index++) {
            write_string(stream, klass.fields[index]);
            write_string(stream, index < klass.field_types.size() ? klass.field_types[index] : "");
        }
    }
    write_int32(stream, static_cast<int32_t>(program.enums.size()));
    for (const EnumInfo& item : program.enums) {
        write_string(stream, item.name);
        write_int32(stream, static_cast<int32_t>(item.members.size()));
        for (const EnumMemberInfo& member : item.members) {
            write_string(stream, member.name);
            write_bool(stream, member.has_value);
            if (member.has_value) {
                write_wide(stream, member.value);
            }
        }
    }
}

Chunk read_chunk(std::istream& stream) {
    char header[sizeof magic] = {};
    stream.read(header, sizeof header);
    if (!stream || std::memcmp(header, magic, sizeof magic) != 0) {
        throw CompileError("not a Jaco bytecode file");
    }
    uint16_t version = read_u16(stream);
    if (version != format_version) {
        if (version == legacy_version) {
            throw CompileError("bytecode file uses the old unversioned format; recompile it from source");
        }
        throw CompileError("unsupported Jaco bytecode version " + std::to_string(version) +
                           " (this build reads version " + std::to_string(format_version) + ")");
    }
    Chunk program;
    program.entry = read_int32(stream);
    int32_t function_count = read_count(stream, "function");
    for (int32_t index = 0; index < function_count; index++) {
        auto function = std::make_shared<FunctionProto>();
        function->name = read_string(stream);
        function->is_method = read_bool(stream);
        function->is_constructor = read_bool(stream);
        function->is_exported = read_bool(stream);
        function->variadic_index = read_int32(stream);
        int32_t param_count = read_count(stream, "parameter");
        for (int32_t Param = 0; Param < param_count; Param++) {
            function->params.push_back(read_string(stream));
        }
        int32_t param_type_count = read_count(stream, "parameter type");
        for (int32_t type = 0; type < param_type_count; type++) {
            function->param_types.push_back(read_string(stream));
        }
        function->return_type = read_string(stream);
        int32_t local_count = read_count(stream, "local");
        for (int32_t local = 0; local < local_count; local++) {
            function->locals.push_back(read_string(stream));
        }
        int32_t constant_count = read_count(stream, "constant");
        for (int32_t constant_index = 0; constant_index < constant_count; constant_index++) {
            Constant item;
            uint8_t kind = read_u8(stream);
            if (kind > static_cast<uint8_t>(ConstantKind::String)) {
                throw CompileError("invalid constant kind in bytecode file");
            }
            item.kind_value = static_cast<ConstantKind>(kind);
            if (item.kind_value == ConstantKind::Int) {
                item.int_value = read_wide(stream);
            } else if (item.kind_value == ConstantKind::Float) {
                item.float_value = read_double(stream);
            } else {
                item.string_value = read_string(stream);
            }
            function->constants.push_back(item);
        }
        int32_t code_count = read_count(stream, "code");
        for (int32_t code_index = 0; code_index < code_count; code_index++) {
            Instruction inst;
            inst.op = static_cast<OpCode>(read_int32(stream));
            inst.operand = read_int32(stream);
            inst.operand2 = read_int32(stream);
            inst.line = read_int32(stream);
            function->code.push_back(inst);
        }
        program.functions.push_back(function);
    }
    int32_t class_count = read_count(stream, "class");
    for (int32_t index = 0; index < class_count; index++) {
        ClassInfo klass;
        klass.name = read_string(stream);
        klass.parent = read_string(stream);
        klass.is_struct = read_bool(stream);
        klass.has_constructor = read_bool(stream);
        klass.has_field_defaults = read_bool(stream);
        int32_t field_count = read_count(stream, "field");
        for (int32_t field = 0; field < field_count; field++) {
            klass.fields.push_back(read_string(stream));
            klass.field_types.push_back(read_string(stream));
        }
        program.classes.push_back(klass);
    }
    int32_t enum_count = read_count(stream, "enum");
    for (int32_t index = 0; index < enum_count; index++) {
        EnumInfo item;
        item.name = read_string(stream);
        int32_t member_count = read_count(stream, "enum member");
        for (int32_t member = 0; member < member_count; member++) {
            EnumMemberInfo entry;
            entry.name = read_string(stream);
            entry.has_value = read_bool(stream);
            if (entry.has_value) {
                entry.value = read_wide(stream);
            }
            item.members.push_back(entry);
        }
        program.enums.push_back(item);
    }
    return program;
}

} // namespace

void save_chunk(const Chunk& program, const std::string& path) {
    std::ofstream stream(path, std::ios::binary);
    if (!stream) {
        throw CompileError("cannot write bytecode: " + path);
    }
    write_chunk(stream, program);
}

Chunk load_chunk(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        throw CompileError("cannot read bytecode: " + path);
    }
    return read_chunk(stream);
}

std::string chunk_to_bytes(const Chunk& program) {
    std::ostringstream stream(std::ios::binary);
    write_chunk(stream, program);
    return stream.str();
}

Chunk chunk_from_bytes(const std::string& bytes) {
    std::istringstream stream(bytes, std::ios::binary);
    return read_chunk(stream);
}

std::string disassemble_chunk(const Chunk& program) {
    std::ostringstream out;
    out << "; Jaco bytecode - entry function " << program.entry << "\n";
    for (size_t index = 0; index < program.functions.size(); index++) {
        const auto& function = program.functions[index];
        out << "\nfn " << index << " " << function->name
            << " params=" << function->params.size()
            << " locals=" << function->locals.size() << "\n";
        if (!function->locals.empty()) {
            out << "  locals:";
            for (const std::string& local : function->locals) {
                out << " " << local;
            }
            out << "\n";
        }
        if (!function->constants.empty()) {
            out << "  constants:\n";
            for (size_t constant_index = 0; constant_index < function->constants.size(); constant_index++) {
                const Constant& item = function->constants[constant_index];
                out << "    " << constant_index << " ";
                if (item.kind_value == ConstantKind::Int) {
                    out << "int " << wide_to_string(item.int_value);
                } else if (item.kind_value == ConstantKind::Float) {
                    out << "float " << item.float_value;
                } else {
                    out << "string \"" << item.string_value << "\"";
                }
                out << "\n";
            }
        }
        out << "  code:\n";
        for (size_t code_index = 0; code_index < function->code.size(); code_index++) {
            const Instruction& inst = function->code[code_index];
            char buffer[16];
            std::snprintf(buffer, sizeof buffer, "%04zu", code_index);
            out << "    " << buffer << " " << op_code_name(inst.op);
            if (inst.op == OpCode::GetLocal || inst.op == OpCode::SetLocal) {
                out << " depth=" << inst.operand << " slot=" << inst.operand2;
            } else if (inst.operand != 0) {
                out << " " << inst.operand;
            }
            out << "\n";
        }
    }
    for (const ClassInfo& klass : program.classes) {
        out << "\nclass " << klass.name;
        if (!klass.parent.empty()) {
            out << " : " << klass.parent;
        }
        if (klass.is_struct) {
            out << " (struct)";
        }
        out << "\n";
        for (const std::string& field : klass.fields) {
            out << "  field " << field << "\n";
        }
    }
    for (const EnumInfo& item : program.enums) {
        out << "\nenum " << item.name << "\n";
        for (const EnumMemberInfo& member : item.members) {
            out << "  " << member.name;
            if (member.has_value) {
                out << " = " << wide_to_string(member.value);
            }
            out << "\n";
        }
    }
    return out.str();
}

} // namespace Jaco

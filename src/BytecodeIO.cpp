#include "jaco/BytecodeIO.hpp"

#include <cstdint>
#include <fstream>
#include <sstream>

#include "jaco/Common.hpp"
#include "jaco/Value.hpp"

namespace Jaco {

namespace {

const char magic[8] = {'J', 'A', 'C', 'O', 'B', 'C', '0', '1'};

void write_int32(std::ostream& stream, int32_t Value) {
    stream.write(reinterpret_cast<const char*>(&Value), sizeof Value);
}

int32_t read_int32(std::istream& stream) {
    int32_t Value = 0;
    stream.read(reinterpret_cast<char*>(&Value), sizeof Value);
    if (!stream) {
        throw CompileError("truncated bytecode file");
    }
    return Value;
}

void write_int64(std::ostream& stream, int64_t Value) {
    stream.write(reinterpret_cast<const char*>(&Value), sizeof Value);
}

int64_t read_int64(std::istream& stream) {
    int64_t Value = 0;
    stream.read(reinterpret_cast<char*>(&Value), sizeof Value);
    if (!stream) {
        throw CompileError("truncated bytecode file");
    }
    return Value;
}

void write_double(std::ostream& stream, double Value) {
    stream.write(reinterpret_cast<const char*>(&Value), sizeof Value);
}

double read_double(std::istream& stream) {
    double Value = 0;
    stream.read(reinterpret_cast<char*>(&Value), sizeof Value);
    if (!stream) {
        throw CompileError("truncated bytecode file");
    }
    return Value;
}

void write_wide(std::ostream& stream, __int128 value) {
    stream.write(reinterpret_cast<const char*>(&value), sizeof value);
}

__int128 read_wide(std::istream& stream) {
    __int128 value = 0;
    stream.read(reinterpret_cast<char*>(&value), sizeof value);
    if (!stream) {
        throw CompileError("truncated bytecode file");
    }
    return value;
}

void write_string(std::ostream& stream, const std::string& text) {
    write_int32(stream, static_cast<int32_t>(text.size()));
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string read_string(std::istream& stream) {
    int32_t length = read_int32(stream);
    if (length < 0) {
        throw CompileError("invalid string length in bytecode file");
    }
    std::string text(static_cast<size_t>(length), '\0');
    stream.read(text.data(), length);
    if (!stream) {
        throw CompileError("truncated bytecode file");
    }
    return text;
}

void write_bool(std::ostream& stream, bool Value) {
    stream.put(Value ? 1 : 0);
}

bool read_bool(std::istream& stream) {
    char Value = 0;
    stream.get(Value);
    if (!stream) {
        throw CompileError("truncated bytecode file");
    }
    return Value != 0;
}

}

namespace {

void write_chunk(std::ostream& stream, const Chunk& program) {
    stream.write(magic, sizeof magic);
    write_int32(stream, program.entry);
    write_int32(stream, static_cast<int32_t>(program.functions.size()));
    for (const auto& function : program.functions) {
        write_string(stream, function->name);
        write_bool(stream, function->is_method);
        write_bool(stream, function->is_constructor);
        write_int32(stream, function->variadic_index);
        write_int32(stream, static_cast<int32_t>(function->params.size()));
        for (const std::string& Param : function->params) {
            write_string(stream, Param);
        }
        write_int32(stream, static_cast<int32_t>(function->locals.size()));
        for (const std::string& local : function->locals) {
            write_string(stream, local);
        }
        write_int32(stream, static_cast<int32_t>(function->constants.size()));
        for (const Constant& item : function->constants) {
            stream.put(static_cast<char>(item.kind_value));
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
}

Chunk read_chunk(std::istream& stream) {
    char header[8] = {};
    stream.read(header, sizeof header);
    for (size_t index = 0; index < sizeof magic; index++) {
        if (header[index] != magic[index]) {
            throw CompileError("not a Jaco bytecode file");
        }
    }
    Chunk program;
    program.entry = read_int32(stream);
    int32_t function_count = read_int32(stream);
    for (int32_t index = 0; index < function_count; index++) {
        auto function = std::make_shared<FunctionProto>();
        function->name = read_string(stream);
        function->is_method = read_bool(stream);
        function->is_constructor = read_bool(stream);
        function->variadic_index = read_int32(stream);
        int32_t param_count = read_int32(stream);
        for (int32_t Param = 0; Param < param_count; Param++) {
            function->params.push_back(read_string(stream));
        }
        int32_t local_count = read_int32(stream);
        for (int32_t local = 0; local < local_count; local++) {
            function->locals.push_back(read_string(stream));
        }
        int32_t constant_count = read_int32(stream);
        for (int32_t constant_index = 0; constant_index < constant_count; constant_index++) {
            Constant item;
            char kind = 0;
            stream.get(kind);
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
        int32_t code_count = read_int32(stream);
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
    return program;
}

}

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
    return out.str();
}

}

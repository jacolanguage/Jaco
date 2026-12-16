// Bytecode format tests: the on-disk layout is versioned, explicitly
// little-endian and exactly 128-bit, so it must not depend on the host.
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

#include "jaco/BytecodeIO.hpp"
#include "jaco/Common.hpp"

using namespace Jaco;

namespace {

int failures = 0;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);     \
            failures++;                                                         \
        }                                                                       \
    } while (0)

template <typename Action>
void expect_error(Action&& action, const char* needle) {
    try {
        action();
        std::printf("FAIL: expected an error containing \"%s\"\n", needle);
        failures++;
    } catch (const CompileError& error) {
        if (std::string(error.what()).find(needle) == std::string::npos) {
            std::printf("FAIL: error \"%s\" does not contain \"%s\"\n", error.what(), needle);
            failures++;
        }
    }
}

template <typename Action>
void expect_any_error(Action&& action) {
    try {
        action();
        std::printf("FAIL: expected an error\n");
        failures++;
    } catch (const CompileError&) {
    }
}

bool contains_bytes(const std::string& haystack, const unsigned char* needle, size_t length) {
    return haystack.find(std::string(reinterpret_cast<const char*>(needle), length)) != std::string::npos;
}

void check_constant(const Constant& actual, const Constant& expected) {
    CHECK(actual.kind_value == expected.kind_value);
    if (expected.kind_value == ConstantKind::Int) {
        CHECK(actual.int_value == expected.int_value);
    } else if (expected.kind_value == ConstantKind::Float) {
        CHECK(actual.float_value == expected.float_value);
    } else {
        CHECK(actual.string_value == expected.string_value);
    }
}

} // namespace

int main() {
    const __int128 wide_value = (static_cast<__int128>(0x0123456789ABCDEFULL) << 64) |
                                static_cast<__int128>(0xFEDCBA9876543210ULL);

    Chunk chunk;
    chunk.entry = 0;
    auto function = std::make_shared<FunctionProto>();
    function->name = "main";
    function->params = {"first", "second"};
    function->param_types = {"i64", "string"};
    function->return_type = "i64";
    function->locals = {"counter"};
    function->is_method = true;
    function->is_constructor = false;
    function->variadic_index = 2;
    Constant wide;
    wide.kind_value = ConstantKind::Int;
    wide.int_value = wide_value;
    Constant negative;
    negative.kind_value = ConstantKind::Int;
    negative.int_value = -2;
    Constant real;
    real.kind_value = ConstantKind::Float;
    real.float_value = 1.5;
    Constant text;
    text.kind_value = ConstantKind::String;
    text.string_value = std::string("line\r\nnul\0end", 13);
    function->constants = {wide, negative, real, text};
    Instruction push;
    push.op = OpCode::Constant;
    push.operand = 0;
    push.operand2 = 0;
    push.line = 7;
    Instruction local;
    local.op = OpCode::GetLocal;
    local.operand = 1;
    local.operand2 = 3;
    local.line = 8;
    function->code = {push, local};
    chunk.functions.push_back(function);

    ClassInfo shape;
    shape.name = "Geometry.Shape";
    shape.parent = "Geometry.Base";
    shape.fields = {"width", "height"};
    shape.field_types = {"i64", "f64"};
    shape.is_struct = true;
    shape.has_constructor = true;
    shape.has_field_defaults = true;
    chunk.classes.push_back(shape);

    EnumInfo color;
    color.name = "Color";
    EnumMemberInfo red;
    red.name = "Red";
    red.has_value = true;
    red.value = 0;
    EnumMemberInfo blue;
    blue.name = "Blue";
    blue.has_value = true;
    blue.value = wide_value;
    EnumMemberInfo dynamic;
    dynamic.name = "Dynamic";
    color.members = {red, blue, dynamic};
    chunk.enums.push_back(color);

    std::string bytes = chunk_to_bytes(chunk);

    // header: "JACOBC" plus the little-endian format version
    CHECK(bytes.size() > 8);
    CHECK(bytes.compare(0, 6, "JACOBC") == 0);
    CHECK(static_cast<unsigned char>(bytes[6]) == 5);
    CHECK(static_cast<unsigned char>(bytes[7]) == 0);

    // 128-bit constants are stored low half first, exactly two's complement
    const unsigned char wide_bytes[16] = {
        0x10, 0x32, 0x54, 0x76, 0x98, 0xBA, 0xDC, 0xFE,
        0xEF, 0xCD, 0xAB, 0x89, 0x67, 0x45, 0x23, 0x01,
    };
    CHECK(contains_bytes(bytes, wide_bytes, sizeof wide_bytes));
    const unsigned char negative_bytes[16] = {
        0xFE, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    };
    CHECK(contains_bytes(bytes, negative_bytes, sizeof negative_bytes));
    // f64 1.5 = 0x3FF8000000000000, stored little-endian
    const unsigned char float_bytes[8] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF8, 0x3F};
    CHECK(contains_bytes(bytes, float_bytes, sizeof float_bytes));

    // full round-trip through memory
    Chunk loaded = chunk_from_bytes(bytes);
    CHECK(loaded.entry == chunk.entry);
    CHECK(loaded.functions.size() == 1);
    if (loaded.functions.size() == 1) {
        const FunctionProto& actual = *loaded.functions[0];
        const FunctionProto& expected = *function;
        CHECK(actual.name == expected.name);
        CHECK(actual.params == expected.params);
        CHECK(actual.param_types == expected.param_types);
        CHECK(actual.return_type == expected.return_type);
        CHECK(actual.locals == expected.locals);
        CHECK(actual.is_method == expected.is_method);
        CHECK(actual.is_constructor == expected.is_constructor);
        CHECK(actual.variadic_index == expected.variadic_index);
        CHECK(actual.constants.size() == expected.constants.size());
        for (size_t index = 0; index < actual.constants.size() && index < expected.constants.size(); index++) {
            check_constant(actual.constants[index], expected.constants[index]);
        }
        CHECK(actual.code.size() == expected.code.size());
        for (size_t index = 0; index < actual.code.size() && index < expected.code.size(); index++) {
            CHECK(actual.code[index].op == expected.code[index].op);
            CHECK(actual.code[index].operand == expected.code[index].operand);
            CHECK(actual.code[index].operand2 == expected.code[index].operand2);
            CHECK(actual.code[index].line == expected.code[index].line);
        }
    }

    // class and enum metadata round-trips too
    CHECK(loaded.classes.size() == 1);
    if (loaded.classes.size() == 1) {
        CHECK(loaded.classes[0].name == shape.name);
        CHECK(loaded.classes[0].parent == shape.parent);
        CHECK(loaded.classes[0].fields == shape.fields);
        CHECK(loaded.classes[0].field_types == shape.field_types);
        CHECK(loaded.classes[0].is_struct == shape.is_struct);
        CHECK(loaded.classes[0].has_constructor == shape.has_constructor);
        CHECK(loaded.classes[0].has_field_defaults == shape.has_field_defaults);
    }
    CHECK(loaded.enums.size() == 1);
    if (loaded.enums.size() == 1) {
        const EnumInfo& actual = loaded.enums[0];
        CHECK(actual.name == color.name);
        CHECK(actual.members.size() == 3);
        if (actual.members.size() == 3) {
            CHECK(actual.members[0].name == "Red");
            CHECK(actual.members[0].has_value);
            CHECK(actual.members[0].value == 0);
            CHECK(actual.members[1].name == "Blue");
            CHECK(actual.members[1].has_value);
            CHECK(actual.members[1].value == wide_value);
            CHECK(actual.members[2].name == "Dynamic");
            CHECK(!actual.members[2].has_value);
        }
    }

    // round-trip through a real file (binary mode: no newline translation)
    const std::string path = "bytecode_test_tmp.jbc";
    save_chunk(chunk, path);
    Chunk from_file = load_chunk(path);
    std::remove(path.c_str());
    CHECK(from_file.functions.size() == 1);
    if (from_file.functions.size() == 1 && from_file.functions[0]->constants.size() == 4) {
        check_constant(from_file.functions[0]->constants[3], text);
    }

    // version and magic errors are specific
    expect_error([&] { chunk_from_bytes("JACOBC" + std::string({99, 0})); }, "unsupported Jaco bytecode version 99");
    expect_error([&] { chunk_from_bytes("JACOBC01"); }, "old unversioned format");
    expect_error([&] { chunk_from_bytes("NOTJACOBC"); }, "not a Jaco bytecode file");
    expect_error([&] { chunk_from_bytes(""); }, "not a Jaco bytecode file");
    // truncation anywhere is a clean error, never a crash or a misread
    expect_any_error([&] { chunk_from_bytes(bytes.substr(0, 9)); });
    expect_any_error([&] { chunk_from_bytes(bytes.substr(0, bytes.size() / 2)); });

    if (failures != 0) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("bytecode format tests pass\n");
    return 0;
}

#include "jaco/ExternSignature.hpp"

#include <algorithm>

namespace Jaco {

namespace {

int read_bits(const std::string& text, size_t& index) {
    int bits = 0;
    while (index < text.size() && text[index] >= '0' && text[index] <= '9') {
        bits = bits * 10 + (text[index] - '0');
        index++;
    }
    return bits == 0 ? 64 : bits;
}

ExternType parse_type(const std::string& text, size_t& index) {
    ExternType type;
    if (index >= text.size()) {
        return type;
    }
    char code = text[index++];
    switch (code) {
        case 'v':
            type.kind = ExternType::Kind::Void;
            break;
        case 'i':
            type.kind = ExternType::Kind::Int;
            type.bits = 64;
            type.is_signed = true;
            break;
        case 'I':
            type.kind = ExternType::Kind::Int;
            type.bits = read_bits(text, index);
            type.is_signed = true;
            break;
        case 'U':
            type.kind = ExternType::Kind::Int;
            type.bits = read_bits(text, index);
            type.is_signed = false;
            break;
        case 'f':
            type.kind = ExternType::Kind::Float;
            type.bits = 64;
            break;
        case 'F':
            type.kind = ExternType::Kind::Float;
            type.bits = read_bits(text, index);
            break;
        case 'b':
            type.kind = ExternType::Kind::Bool;
            type.bits = 8;
            break;
        case 'p':
            type.kind = ExternType::Kind::String;
            break;
        case 'P':
            type.kind = ExternType::Kind::Pointer;
            break;
        case 'Q':
            type.kind = ExternType::Kind::Unsupported;
            type.bits = 128;
            break;
        case 'S': {
            type.kind = ExternType::Kind::Struct;
            while (index < text.size() && text[index] != '{') {
                type.name += text[index++];
            }
            if (index < text.size()) {
                index++;  // '{'
            }
            while (index < text.size() && text[index] != '}') {
                std::string field_name;
                while (index < text.size() && text[index] != ':') {
                    field_name += text[index++];
                }
                if (index < text.size()) {
                    index++;  // ':'
                }
                ExternType field = parse_type(text, index);
                type.fields.push_back({field_name, field});
                if (index < text.size() && text[index] == ',') {
                    index++;
                }
            }
            if (index < text.size()) {
                index++;  // '}'
            }
            break;
        }
        default:
            type.kind = ExternType::Kind::Unsupported;
            break;
    }
    return type;
}

}

int ExternType::size() const {
    switch (kind) {
        case Kind::Void: return 0;
        case Kind::Bool: return 1;
        case Kind::Int: return std::max(1, bits / 8);
        case Kind::Float: return bits == 32 ? 4 : 8;
        case Kind::Pointer:
        case Kind::String: return 8;
        case Kind::Unsupported: return bits / 8;
        case Kind::Struct: {
            size_t offset = 0;
            int alignment_value = 1;
            for (const auto& field : fields) {
                int field_alignment = field.second.alignment();
                alignment_value = std::max(alignment_value, field_alignment);
                offset = (offset + field_alignment - 1) / field_alignment * field_alignment;
                offset += static_cast<size_t>(field.second.size());
            }
            return static_cast<int>((offset + alignment_value - 1) / alignment_value * alignment_value);
        }
    }
    return 8;
}

int ExternType::alignment() const {
    switch (kind) {
        case Kind::Struct: {
            int alignment_value = 1;
            for (const auto& field : fields) {
                alignment_value = std::max(alignment_value, field.second.alignment());
            }
            return alignment_value;
        }
        default:
            return std::min(std::max(1, size()), 8);
    }
}

ExternSignature parse_extern_signature(const std::string& text) {
    ExternSignature signature;
    size_t index = 0;
    while (index < text.size()) {
        if (text.compare(index, 3, "...") == 0) {
            signature.variadic = true;
            index += 3;
            continue;
        }
        if (text[index] == ':') {
            index++;
            signature.result = parse_type(text, index);
            return signature;
        }
        signature.params.push_back(parse_type(text, index));
    }
    signature.result.kind = ExternType::Kind::Void;
    return signature;
}

}

#include "jaco/AsmBackend.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>
#include <vector>

#include "jaco/Value.hpp"

namespace Jaco {

namespace {

std::string escape_asm_string(const std::string& text) {
    std::string result;
    for (char c : text) {
        switch (c) {
            case '\\': result += "\\\\"; break;
            case '"': result += "\\\""; break;
            case '\n': result += "\\n"; break;
            case '\t': result += "\\t"; break;
            case '\r': result += "\\r"; break;
            default: result += c; break;
        }
    }
    return result;
}

int align16(int Value) {
    return (Value + 15) & ~15;
}

std::string resolve_existing(const std::string& relative) {
    std::filesystem::path current = std::filesystem::current_path();
    while (true) {
        std::filesystem::path candidate = current / relative;
        if (std::filesystem::exists(candidate)) {
            return candidate.string();
        }
        if (!current.has_parent_path() || current.parent_path() == current) {
            break;
        }
        current = current.parent_path();
    }
    return "";
}

enum class SlotKind { None, Function, String, Float };

struct SlotMeta {
    SlotKind kind_value = SlotKind::None;
    std::string text;
};

class NativeEmitter {
public:
    bool emit(const Chunk& program_value, std::string& output_text, std::string& error_text);

private:
    const Chunk* program_chunk = nullptr;
    std::map<std::string, int> function_indices;
    std::map<std::string, std::string> extern_symbols;
    std::map<std::string, char> extern_returns;
    std::vector<std::string> link_libraries;
    std::vector<std::string> runtime_libraries;
    std::set<int> compiled_functions;
    std::vector<int> call_queue;
    std::map<std::string, std::string> string_labels;
    std::ostringstream function_text;
    std::ostringstream data_text;
    int string_counter = 0;
    int label_counter = 0;

    bool compile_function(int proto_index, std::string& error_text);
    std::string intern_string(const std::string& text);
    std::string constant_string(const FunctionProto& proto, int index) const;
    std::string slot_address(int slot) const;
};

std::string NativeEmitter::intern_string(const std::string& text) {
    auto found = string_labels.find(text);
    if (found != string_labels.end()) {
        return found->second;
    }
    std::string label = ".Lstr" + std::to_string(string_counter++);
    string_labels[text] = label;
    data_text << label << ":\n    .asciz \"" << escape_asm_string(text) << "\"\n";
    return label;
}

std::string NativeEmitter::constant_string(const FunctionProto& proto, int index) const {
    if (index < 0 || index >= static_cast<int>(proto.constants.size())) {
        return std::string();
    }
    return proto.constants[static_cast<size_t>(index)].string_value;
}

std::string NativeEmitter::slot_address(int slot) const {
    return std::to_string(-8 * (slot + 1)) + "(%rbp)";
}

bool NativeEmitter::emit(const Chunk& program_value, std::string& output_text, std::string& error_text) {
    program_chunk = &program_value;
    const FunctionProto& entry = *program_value.functions[static_cast<size_t>(program_value.entry)];
    for (size_t index = 0; index + 1 < entry.code.size(); index++) {
        if (entry.code[index].op == OpCode::Closure && entry.code[index + 1].op == OpCode::DefineGlobal) {
            std::string name = constant_string(entry, entry.code[index + 1].operand);
            function_indices[name] = entry.code[index].operand;
        }
    }
    for (size_t index = 0; index + 6 < entry.code.size(); index++) {
        if (entry.code[index].op != OpCode::GetGlobal) {
            continue;
        }
        if (constant_string(entry, entry.code[index].operand) != "__bind_extern") {
            continue;
        }
        if (entry.code[index + 1].op != OpCode::Constant ||
            entry.code[index + 2].op != OpCode::Constant ||
            entry.code[index + 3].op != OpCode::Constant) {
            continue;
        }
        size_t call_index = index + 4;
        if (entry.code[call_index].op == OpCode::Constant) {
            call_index++;
        }
        if (entry.code[call_index].op != OpCode::Call ||
            entry.code[call_index + 1].op != OpCode::DefineGlobal) {
            continue;
        }
        std::string library = constant_string(entry, entry.code[index + 1].operand);
        std::string symbol = constant_string(entry, entry.code[index + 2].operand);
        std::string signature = constant_string(entry, entry.code[index + 3].operand);
        std::string import_library;
        if (call_index == index + 5) {
            import_library = constant_string(entry, entry.code[index + 4].operand);
        }
        std::string name = constant_string(entry, entry.code[call_index + 1].operand);
        extern_symbols[name] = symbol;
        size_t colon = signature.find(':');
        extern_returns[name] = colon == std::string::npos ? 'v' : signature[colon + 1];
        std::string resolved_runtime = resolve_existing(library);
        runtime_libraries.push_back(resolved_runtime.empty() ? library : resolved_runtime);
        if (!import_library.empty()) {
            std::string resolved_import = resolve_existing(import_library);
            link_libraries.push_back(resolved_import.empty() ? import_library : resolved_import);
        } else {
            std::filesystem::path library_path(library);
            std::string stem = library_path.stem().string();
            std::string directory = library_path.parent_path().string();
            std::vector<std::string> candidates;
#ifdef _WIN32
            candidates.push_back((std::filesystem::path(directory) / (stem + "dll.lib")).string());
            candidates.push_back((std::filesystem::path(directory) / (stem + ".lib")).string());
#else
            candidates.push_back((std::filesystem::path(directory) / ("lib" + stem + ".so")).string());
            candidates.push_back((std::filesystem::path(directory) / (stem + ".so")).string());
            candidates.push_back((std::filesystem::path(directory) / ("lib" + stem + ".a")).string());
#endif
            for (const std::string& candidate : candidates) {
                std::string resolved = resolve_existing(candidate);
                if (!resolved.empty()) {
                    link_libraries.push_back(resolved);
                    break;
                }
            }
        }
    }
    auto main = function_indices.find("main");
    if (main == function_indices.end()) {
        error_text = "native backend: no main function found";
        return false;
    }
    call_queue.push_back(main->second);
    while (!call_queue.empty()) {
        int index = call_queue.front();
        call_queue.erase(call_queue.begin());
        if (compiled_functions.count(index)) {
            continue;
        }
        compiled_functions.insert(index);
        if (!compile_function(index, error_text)) {
            return false;
        }
    }

    std::ostringstream out;
    out << ".text\n";
    out << ".globl main\n";
    out << "main:\n";
    out << "    subq $40, %rsp\n";
    out << "    movl %ecx, %ecx\n";
    out << "    movq %rcx, %r10\n";
    out << "    call fn_" << main->second << "\n";
    out << "    addq $40, %rsp\n";
    out << "    ret\n\n";
    out << function_text.str();
    if (!data_text.str().empty()) {
        out << ".data\n" << data_text.str();
    }
    std::set<std::string> emitted_directives;
    for (const std::string& library : link_libraries) {
        if (emitted_directives.insert("link:" + library).second) {
            out << "# jaco-link: " << library << "\n";
        }
    }
    for (const std::string& library : runtime_libraries) {
        if (emitted_directives.insert("runtime:" + library).second) {
            out << "# jaco-runtime: " << library << "\n";
        }
    }
    output_text = out.str();
    return true;
}

bool NativeEmitter::compile_function(int proto_index, std::string& error_text) {
    const std::shared_ptr<FunctionProto>& proto_ptr = program_chunk->functions[static_cast<size_t>(proto_index)];
    const FunctionProto& proto = *proto_ptr;
    if (proto.is_method || proto.variadic_index >= 0) {
        error_text = "native backend: methods and variadic functions are not supported yet (" + proto.name + ")";
        return false;
    }
    if (proto.params.size() > 4) {
        error_text = "native backend: at most 4 parameters are supported (" + proto.name + ")";
        return false;
    }
    const int locals_count = static_cast<int>(proto.locals.size());

    std::ostringstream body;
    int eval_depth = 0;
    int max_depth = 1;
    std::vector<SlotMeta> meta(512);
    std::vector<bool> slot_float(static_cast<size_t>(locals_count), false);

    auto emit = [&body](const std::string& line) { body << "    " << line << "\n"; };
    auto label = [proto_index](size_t pc) {
        return ".L" + std::to_string(proto_index) + "_" + std::to_string(pc);
    };
    auto temp_address = [&](int depth) { return slot_address(locals_count + 1 + depth); };
    auto new_label = [this](const std::string& prefix) {
        return ".L" + prefix + std::to_string(label_counter++);
    };
    auto fail = [&error_text, &proto](const std::string& message) {
        error_text = "native backend: " + message + " in function '" + proto.name + "'";
        return false;
    };

    for (size_t pc = 0; pc < proto.code.size(); pc++) {
        const Instruction& inst = proto.code[pc];
        body << label(pc) << ":\n";
        switch (inst.op) {
            case OpCode::Constant: {
                const Constant& c = proto.constants[static_cast<size_t>(inst.operand)];
                if (c.kind_value == ConstantKind::Int) {
                    if (c.int_value > static_cast<__int128>(9223372036854775807LL) ||
                        c.int_value < static_cast<__int128>(-9223372036854775807LL - 1)) {
                        return fail("integer constant does not fit in the native 64-bit subset");
                    }
                    emit("movq $" + wide_to_string(c.int_value) + ", %rax");
                    emit("movq %rax, " + temp_address(eval_depth));
                    meta[static_cast<size_t>(eval_depth)] = SlotMeta{};
                    eval_depth++;
                } else if (c.kind_value == ConstantKind::String) {
                    std::string label_name = intern_string(c.string_value);
                    emit("leaq " + label_name + "(%rip), %rax");
                    emit("movq %rax, " + temp_address(eval_depth));
                    SlotMeta m;
                    m.kind_value = SlotKind::String;
                    m.text = c.string_value;
                    meta[static_cast<size_t>(eval_depth)] = m;
                    eval_depth++;
                } else {
                    unsigned long long bits = 0;
                    double number = c.float_value;
                    std::memcpy(&bits, &number, sizeof bits);
                    emit("movabsq $" + std::to_string(bits) + ", %rax");
                    emit("movq %rax, " + temp_address(eval_depth));
                    SlotMeta m;
                    m.kind_value = SlotKind::Float;
                    meta[static_cast<size_t>(eval_depth)] = m;
                    eval_depth++;
                }
                break;
            }
            case OpCode::Null:
            case OpCode::False:
                emit("movq $0, " + temp_address(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = SlotMeta{};
                eval_depth++;
                break;
            case OpCode::True:
                emit("movq $1, " + temp_address(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = SlotMeta{};
                eval_depth++;
                break;
            case OpCode::Pop:
                eval_depth--;
                break;
            case OpCode::Dup:
                emit("movq " + temp_address(eval_depth - 1) + ", %rax");
                emit("movq %rax, " + temp_address(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = meta[static_cast<size_t>(eval_depth - 1)];
                eval_depth++;
                break;
            case OpCode::GetLocal: {
                if (inst.operand != 0) {
                    return fail("closures are not supported");
                }
                emit("movq " + slot_address(inst.operand2) + ", %rax");
                emit("movq %rax, " + temp_address(eval_depth));
                SlotMeta local_meta;
                if (inst.operand2 >= 0 && inst.operand2 < locals_count &&
                    slot_float[static_cast<size_t>(inst.operand2)]) {
                    local_meta.kind_value = SlotKind::Float;
                }
                meta[static_cast<size_t>(eval_depth)] = local_meta;
                eval_depth++;
                break;
            }
            case OpCode::SetLocal: {
                if (inst.operand != 0) {
                    return fail("closures are not supported");
                }
                if (meta[static_cast<size_t>(eval_depth - 1)].kind_value == SlotKind::Function) {
                    return fail("function values cannot be stored in the native subset");
                }
                emit("movq " + temp_address(eval_depth - 1) + ", %rax");
                if (inst.operand2 >= 0 && inst.operand2 < locals_count) {
                    slot_float[static_cast<size_t>(inst.operand2)] =
                        meta[static_cast<size_t>(eval_depth - 1)].kind_value == SlotKind::Float;
                }
                emit("movq %rax, " + slot_address(inst.operand2));
                break;
            }
            case OpCode::GetGlobal: {
                std::string name = constant_string(proto, inst.operand);
                if (function_indices.count(name) || extern_symbols.count(name) ||
                    name == "__writeln" || name == "__write" || name == "__new_array") {
                    meta[static_cast<size_t>(eval_depth)] = SlotMeta{SlotKind::Function, name};
                    eval_depth++;
                } else {
                    return fail("global '" + name + "' is not supported");
                }
                break;
            }
            case OpCode::Add:
            case OpCode::Sub:
            case OpCode::Mul:
            case OpCode::BitAnd:
            case OpCode::BitOr:
            case OpCode::BitXor: {
                std::string op_text = inst.op == OpCode::Add ? "addq"
                                   : inst.op == OpCode::Sub ? "subq"
                                   : inst.op == OpCode::Mul ? "imulq"
                                   : inst.op == OpCode::BitAnd ? "andq"
                                   : inst.op == OpCode::BitOr ? "orq" : "xorq";
                eval_depth -= 2;
                bool left_float = meta[static_cast<size_t>(eval_depth)].kind_value == SlotKind::Float;
                bool right_float = meta[static_cast<size_t>(eval_depth + 1)].kind_value == SlotKind::Float;
                if ((inst.op == OpCode::Add || inst.op == OpCode::Sub || inst.op == OpCode::Mul) &&
                    (left_float || right_float)) {
                    if (left_float) {
                        emit("movq " + temp_address(eval_depth) + ", %xmm0");
                    } else {
                        emit("movq " + temp_address(eval_depth) + ", %rax");
                        emit("cvtsi2sdq %rax, %xmm0");
                    }
                    if (right_float) {
                        emit("movq " + temp_address(eval_depth + 1) + ", %xmm1");
                    } else {
                        emit("movq " + temp_address(eval_depth + 1) + ", %rax");
                        emit("cvtsi2sdq %rax, %xmm1");
                    }
                    emit(std::string(inst.op == OpCode::Add ? "addsd" : inst.op == OpCode::Sub ? "subsd" : "mulsd") + " %xmm1, %xmm0");
                    emit("movq %xmm0, " + temp_address(eval_depth));
                    SlotMeta m;
                    m.kind_value = SlotKind::Float;
                    meta[static_cast<size_t>(eval_depth)] = m;
                    eval_depth++;
                    break;
                }
                emit("movq " + temp_address(eval_depth) + ", %rax");
                emit(op_text + " " + temp_address(eval_depth + 1) + ", %rax");
                emit("movq %rax, " + temp_address(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = SlotMeta{};
                eval_depth++;
                break;
            }
            case OpCode::Shl:
            case OpCode::Shr: {
                eval_depth -= 2;
                emit("movq " + temp_address(eval_depth + 1) + ", %rcx");
                emit("movq " + temp_address(eval_depth) + ", %rax");
                emit(inst.op == OpCode::Shl ? "shlq %cl, %rax" : "sarq %cl, %rax");
                emit("movq %rax, " + temp_address(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = SlotMeta{};
                eval_depth++;
                break;
            }
            case OpCode::Div:
            case OpCode::Mod: {
                eval_depth -= 2;
                std::string done = new_label("divdone");
                std::string do_div = new_label("dodiv");
                emit("movq " + temp_address(eval_depth + 1) + ", %rcx");
                emit("testq %rcx, %rcx");
                emit("jne " + do_div);
                emit("xorl %eax, %eax");
                emit("jmp " + done);
                body << do_div << ":\n";
                emit("movq " + temp_address(eval_depth) + ", %rax");
                emit("cqto");
                emit("idivq %rcx");
                if (inst.op == OpCode::Mod) {
                    emit("movq %rdx, %rax");
                }
                body << done << ":\n";
                emit("movq %rax, " + temp_address(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = SlotMeta{};
                eval_depth++;
                break;
            }
            case OpCode::Neg:
                if (meta[static_cast<size_t>(eval_depth - 1)].kind_value == SlotKind::Float) {
                    emit("movq " + temp_address(eval_depth - 1) + ", %xmm0");
                    emit("movabsq $0x8000000000000000, %rax");
                    emit("movq %rax, %xmm1");
                    emit("xorpd %xmm1, %xmm0");
                    emit("movq %xmm0, " + temp_address(eval_depth - 1));
                    break;
                }
                emit("movq " + temp_address(eval_depth - 1) + ", %rax");
                emit("negq %rax");
                emit("movq %rax, " + temp_address(eval_depth - 1));
                break;
            case OpCode::Not:
                emit("cmpq $0, " + temp_address(eval_depth - 1));
                emit("sete %al");
                emit("movzbq %al, %rax");
                emit("movq %rax, " + temp_address(eval_depth - 1));
                meta[static_cast<size_t>(eval_depth - 1)] = SlotMeta{};
                break;
            case OpCode::BitNot:
                emit("movq " + temp_address(eval_depth - 1) + ", %rax");
                emit("notq %rax");
                emit("movq %rax, " + temp_address(eval_depth - 1));
                break;
            case OpCode::Eq:
            case OpCode::Ne:
            case OpCode::Lt:
            case OpCode::Le:
            case OpCode::Gt:
            case OpCode::Ge: {
                const char* suffix = inst.op == OpCode::Eq ? "e"
                                   : inst.op == OpCode::Ne ? "ne"
                                   : inst.op == OpCode::Lt ? "l"
                                   : inst.op == OpCode::Le ? "le"
                                   : inst.op == OpCode::Gt ? "g" : "ge";
                eval_depth -= 2;
                emit("movq " + temp_address(eval_depth) + ", %rax");
                emit("cmpq " + temp_address(eval_depth + 1) + ", %rax");
                emit(std::string("set") + suffix + " %al");
                emit("movzbq %al, %rax");
                emit("movq %rax, " + temp_address(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = SlotMeta{};
                eval_depth++;
                break;
            }
            case OpCode::Jump:
            case OpCode::Loop:
                emit("jmp " + label(static_cast<size_t>(inst.operand)));
                break;
            case OpCode::JumpIfFalse:
            case OpCode::JumpIfTrue: {
                eval_depth--;
                emit("movq " + temp_address(eval_depth) + ", %rax");
                emit("testq %rax, %rax");
                emit(std::string(inst.op == OpCode::JumpIfFalse ? "je " : "jne ") +
                     label(static_cast<size_t>(inst.operand)));
                break;
            }
            case OpCode::Call: {
                int arg_count = inst.operand;
                int callee_index = eval_depth - arg_count - 1;
                if (callee_index < 0 ||
                    meta[static_cast<size_t>(callee_index)].kind_value != SlotKind::Function) {
                    return fail("indirect calls are not supported");
                }
                std::string name = meta[static_cast<size_t>(callee_index)].text;
                if (name == "__new_array") {
                    if (arg_count != 1) {
                        return fail("__new_array needs one argument");
                    }
                    std::string loop_label = new_label("na_loop");
                    std::string done_label = new_label("na_done");
                    emit("movq " + temp_address(callee_index + 1) + ", %rax");
                    emit("movq %rax, " + temp_address(callee_index));
                    emit("addq $2, %rax");
                    emit("shlq $3, %rax");
                    emit("movq %rax, %rcx");
                    emit("call malloc");
                    emit("movq " + temp_address(callee_index) + ", %rdx");
                    emit("movq %rdx, 0(%rax)");
                    emit("movq %rdx, 8(%rax)");
                    emit("xorl %ecx, %ecx");
                    body << loop_label << ":\n";
                    emit("cmpq %rdx, %rcx");
                    emit("jge " + done_label);
                    emit("movq $0, 16(%rax,%rcx,8)");
                    emit("incq %rcx");
                    emit("jmp " + loop_label);
                    body << done_label << ":\n";
                    emit("movq %rax, " + temp_address(callee_index));
                    eval_depth = callee_index + 1;
                    meta[static_cast<size_t>(callee_index)] = SlotMeta{};
                    break;
                }
                bool is_println = name == "__writeln" || name == "io.println";
                bool is_print = name == "__write" || name == "io.print";
                if (is_println || is_print) {
                    if (arg_count != 1) {
                        return fail("print needs exactly one argument in the native subset");
                    }
                    bool is_string = meta[static_cast<size_t>(callee_index + 1)].kind_value == SlotKind::String;
                    std::string format = is_string
                        ? (is_println ? "%s\n" : "%s")
                        : (is_println ? "%lld\n" : "%lld");
                    std::string format_label = intern_string(format);
                    emit("leaq " + format_label + "(%rip), %rcx");
                    emit("movq " + temp_address(callee_index + 1) + ", %rdx");
                    emit("xorl %eax, %eax");
                    emit("call printf");
                    emit("xorl %eax, %eax");
                    emit("movq %rax, " + temp_address(callee_index));
                    eval_depth = callee_index + 1;
                    meta[static_cast<size_t>(callee_index)] = SlotMeta{};
                    break;
                }
                auto external = extern_symbols.find(name);
                if (external != extern_symbols.end()) {
                    if (arg_count > 6) {
                        return fail("at most 6 external arguments are supported");
                    }
                    static const char* extern_registers[4] = {"%rcx", "%rdx", "%r8", "%r9"};
                    for (int index = 0; index < arg_count; index++) {
                        if (index < 4) {
                            emit("movq " + temp_address(callee_index + 1 + index) + ", " + extern_registers[index]);
                        } else {
                            emit("movq " + temp_address(callee_index + 1 + index) + ", %rax");
                            emit("movq %rax, " + std::to_string(32 + 8 * (index - 4)) + "(%rsp)");
                        }
                    }
                    emit("call " + external->second);
                    if (extern_returns[name] == 'v') {
                        emit("xorl %eax, %eax");
                    } else if (extern_returns[name] == 'b') {
                        emit("movzbq %al, %rax");
                    }
                    emit("movq %rax, " + temp_address(callee_index));
                    eval_depth = callee_index + 1;
                    meta[static_cast<size_t>(callee_index)] = SlotMeta{};
                    break;
                }
                auto target = function_indices.find(name);
                if (target == function_indices.end()) {
                    return fail("unknown function '" + name + "'");
                }
                static const char* registers[4] = {"%rcx", "%rdx", "%r8", "%r9"};
                if (arg_count > 4) {
                    return fail("at most 4 call arguments are supported");
                }
                for (int index = 0; index < arg_count; index++) {
                    emit("movq " + temp_address(callee_index + 1 + index) + ", " + registers[index]);
                }
                call_queue.push_back(target->second);
                emit("movq $" + std::to_string(arg_count) + ", %r10");
                emit("call fn_" + std::to_string(target->second));
                emit("movq %rax, " + temp_address(callee_index));
                eval_depth = callee_index + 1;
                meta[static_cast<size_t>(callee_index)] = SlotMeta{};
                break;
            }
            case OpCode::Cast: {
                std::string type = proto.constants[static_cast<size_t>(inst.operand)].string_value;
                std::string base = type.substr(0, type.find_first_of("<*["));
                emit("movq " + temp_address(eval_depth - 1) + ", %rax");
                bool operand_float = meta[static_cast<size_t>(eval_depth - 1)].kind_value == SlotKind::Float;
                if (base == "f32" || base == "f64" || base == "f16") {
                    if (!operand_float) {
                        emit("cvtsi2sdq %rax, %xmm0");
                        emit("movq %xmm0, %rax");
                    }
                    if (base == "f32" || base == "f16") {
                        emit("movq %rax, %xmm0");
                        emit("cvtsd2ss %xmm0, %xmm0");
                        emit("cvtss2sd %xmm0, %xmm0");
                        emit("movq %xmm0, %rax");
                    }
                    meta[static_cast<size_t>(eval_depth - 1)].kind_value = SlotKind::Float;
                    emit("movq %rax, " + temp_address(eval_depth - 1));
                    break;
                }
                if (operand_float) {
                    emit("movq %rax, %xmm0");
                    emit("cvttsd2si %xmm0, %rax");
                    meta[static_cast<size_t>(eval_depth - 1)] = SlotMeta{};
                }
                if (base == "bool") {
                    emit("testq %rax, %rax");
                    emit("setne %al");
                    emit("movzbq %al, %rax");
                } else if (base == "i1") {
                    emit("andq $1, %rax");
                    emit("negq %rax");
                } else if (base == "u1") {
                    emit("andq $1, %rax");
                } else if (base == "i8") {
                    emit("movsbq %al, %rax");
                } else if (base == "u8") {
                    emit("movzbq %al, %rax");
                } else if (base == "i16") {
                    emit("movswq %ax, %rax");
                } else if (base == "u16") {
                    emit("movzwq %ax, %rax");
                } else if (base == "i32") {
                    emit("movslq %eax, %rax");
                } else if (base == "u32") {
                    emit("movl %eax, %eax");
                }
                emit("movq %rax, " + temp_address(eval_depth - 1));
                break;
            }
            case OpCode::Argc:
                emit("movq " + slot_address(locals_count) + ", %rax");
                emit("movq %rax, " + temp_address(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = SlotMeta{};
                eval_depth++;
                break;
            case OpCode::MakeArray: {
                int count = inst.operand;
                int base = eval_depth - count;
                emit("movq $" + std::to_string((count + 2) * 8) + ", %rcx");
                emit("call malloc");
                emit("movq $" + std::to_string(count) + ", 0(%rax)");
                emit("movq $" + std::to_string(count) + ", 8(%rax)");
                for (int index = 0; index < count; index++) {
                    emit("movq " + temp_address(base + index) + ", %rcx");
                    emit("movq %rcx, " + std::to_string(16 + 8 * index) + "(%rax)");
                }
                emit("movq %rax, " + temp_address(base));
                meta[static_cast<size_t>(base)] = SlotMeta{};
                eval_depth = base + 1;
                break;
            }
            case OpCode::GetIndex: {
                eval_depth -= 2;
                std::string non_negative = new_label("idxnn");
                std::string out_of_range = new_label("idxout");
                std::string done = new_label("idxdone");
                emit("movq " + temp_address(eval_depth) + ", %rax");
                emit("movq " + temp_address(eval_depth + 1) + ", %rcx");
                emit("movq 0(%rax), %rdx");
                emit("testq %rcx, %rcx");
                emit("jns " + non_negative);
                emit("addq %rdx, %rcx");
                body << non_negative << ":\n";
                emit("cmpq %rdx, %rcx");
                emit("jae " + out_of_range);
                emit("movq 16(%rax,%rcx,8), %rax");
                emit("jmp " + done);
                body << out_of_range << ":\n";
                emit("xorl %eax, %eax");
                body << done << ":\n";
                emit("movq %rax, " + temp_address(eval_depth));
                eval_depth++;
                break;
            }
            case OpCode::SetIndex: {
                eval_depth -= 3;
                std::string non_negative = new_label("setnn");
                std::string store = new_label("setstore");
                std::string done = new_label("setdone");
                emit("movq " + temp_address(eval_depth) + ", %rax");
                emit("movq " + temp_address(eval_depth + 1) + ", %rcx");
                emit("movq 0(%rax), %rdx");
                emit("testq %rcx, %rcx");
                emit("jns " + non_negative);
                emit("addq %rdx, %rcx");
                body << non_negative << ":\n";
                emit("cmpq %rdx, %rcx");
                emit("jb " + store);
                emit("jmp " + done);
                body << store << ":\n";
                emit("movq " + temp_address(eval_depth + 2) + ", %rdx");
                emit("movq %rdx, 16(%rax,%rcx,8)");
                body << done << ":\n";
                emit("movq " + temp_address(eval_depth + 2) + ", %rax");
                emit("movq %rax, " + temp_address(eval_depth));
                eval_depth++;
                break;
            }
            case OpCode::Return: {
                if (eval_depth > 0) {
                    emit("movq " + temp_address(eval_depth - 1) + ", %rax");
                } else {
                    emit("xorl %eax, %eax");
                }
                emit("leave");
                emit("ret");
                eval_depth = 0;
                break;
            }
            default:
                return fail("unsupported opcode " + op_code_name(inst.op));
        }
        if (eval_depth > 500) {
            return fail("expression too deep");
        }
        max_depth = std::max(max_depth, eval_depth);
    }

    int frame_size = align16(48 + 8 * (locals_count + max_depth + 2));
    std::ostringstream function;
    function << "fn_" << proto_index << ":\n";
    function << "    pushq %rbp\n";
    function << "    movq %rsp, %rbp\n";
    function << "    subq $" << frame_size << ", %rsp\n";
    for (int slot = 0; slot < locals_count; slot++) {
        function << "    movq $0, " << slot_address(slot) << "\n";
    }
    static const char* param_registers[4] = {"%rcx", "%rdx", "%r8", "%r9"};
    for (size_t index = 0; index < proto.params.size(); index++) {
        function << "    movq " << param_registers[index] << ", " << slot_address(static_cast<int>(index)) << "\n";
    }
    function << "    movq %r10, " << slot_address(locals_count) << "\n";
    function << body.str();
    function << "    leave\n";
    function << "    ret\n\n";
    function_text << function.str();
    return true;
}

}

bool emit_native_assembly(const Chunk& program, const std::string& path, std::string& error) {
    NativeEmitter emitter;
    std::string assembly;
    if (!emitter.emit(program, assembly, error)) {
        return false;
    }
    write_text_file(path, assembly);
    return true;
}

}

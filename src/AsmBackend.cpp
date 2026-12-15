#include "jaco/AsmBackend.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>
#include <vector>

#include "jaco/Value.hpp"
#include "jaco/ExternSignature.hpp"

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

enum class SlotKind { None, Function, String, StringArray, Float, Bool, Null };

struct SlotMeta {
    SlotKind kind_value = SlotKind::None;
    std::string text;
    bool unsigned_value = false;
    bool is_constant = false;
    long long constant_value = 0;
};

class NativeEmitter {
public:
    bool emit(const Chunk& program_value, std::string& output_text, std::string& error_text);

private:
    const Chunk* program_chunk = nullptr;
    std::map<std::string, int> function_indices;
    std::map<std::string, std::string> extern_symbols;
    std::map<std::string, ExternSignature> extern_signatures;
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
        extern_signatures[name] = parse_extern_signature(signature);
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
    // 72 bytes = 32 bytes of shadow space for calls plus five saved slots at
    // 32..64(%rsp); 72 + 8 (the return address) keeps rsp 16-byte aligned.
    out << "    subq $72, %rsp\n";
    out << "    movl %ecx, %ecx\n";
    int main_params = static_cast<int>(
        program_value.functions[static_cast<size_t>(main->second)]->params.size());
    if (main_params >= 2) {
        // materialize the VM's argv (an array of strings) from the OS argv
        out << "    movq %rcx, 32(%rsp)\n";
        out << "    movq %rdx, 40(%rsp)\n";
        if (main_params >= 3) {
            // %r8 is caller-saved: keep envp before the first malloc
            out << "    movq %r8, 56(%rsp)\n";
        }
        out << "    leaq 2(%rcx), %rax\n";
        out << "    shlq $3, %rax\n";
        out << "    movq %rax, %rcx\n";
        out << "    call malloc\n";
        out << "    movq 32(%rsp), %rcx\n";
        out << "    movq 40(%rsp), %rdx\n";
        out << "    movq %rcx, 0(%rax)\n";
        out << "    movq %rcx, 8(%rax)\n";
        out << "    xorl %esi, %esi\n";
        out << ".Largv_copy:\n";
        out << "    cmpq %rcx, %rsi\n";
        out << "    jge .Largv_done\n";
        out << "    movq (%rdx,%rsi,8), %rdi\n";
        out << "    movq %rdi, 16(%rax,%rsi,8)\n";
        out << "    incq %rsi\n";
        out << "    jmp .Largv_copy\n";
        out << ".Largv_done:\n";
        out << "    movq %rax, 48(%rsp)\n";
        if (main_params >= 3) {
            // the environment vector is a NULL-terminated array of strings
            out << "    movq 56(%rsp), %r8\n";
            out << "    xorl %esi, %esi\n";
            out << ".Lenv_count:\n";
            out << "    cmpq $0, (%r8,%rsi,8)\n";
            out << "    je .Lenv_counted\n";
            out << "    incq %rsi\n";
            out << "    jmp .Lenv_count\n";
            out << ".Lenv_counted:\n";
            out << "    leaq 2(%rsi), %rax\n";
            out << "    shlq $3, %rax\n";
            out << "    movq %rax, %rcx\n";
            out << "    call malloc\n";
            out << "    movq 56(%rsp), %rdx\n";
            out << "    xorl %esi, %esi\n";
            out << ".Lenv_count2:\n";
            out << "    cmpq $0, (%rdx,%rsi,8)\n";
            out << "    je .Lenv_counted2\n";
            out << "    incq %rsi\n";
            out << "    jmp .Lenv_count2\n";
            out << ".Lenv_counted2:\n";
            out << "    movq %rsi, 0(%rax)\n";
            out << "    movq %rsi, 8(%rax)\n";
            out << "    xorl %edi, %edi\n";
            out << ".Lenv_copy:\n";
            out << "    cmpq %rsi, %rdi\n";
            out << "    jge .Lenv_done\n";
            out << "    movq (%rdx,%rdi,8), %r11\n";
            out << "    movq %r11, 16(%rax,%rdi,8)\n";
            out << "    incq %rdi\n";
            out << "    jmp .Lenv_copy\n";
            out << ".Lenv_done:\n";
            out << "    movq %rax, 64(%rsp)\n";
            out << "    movq 64(%rsp), %r8\n";
        }
        out << "    movq 48(%rsp), %rdx\n";
        out << "    movq 32(%rsp), %rcx\n";
    }
    out << "    movq %rcx, %r10\n";
    out << "    call fn_" << main->second << "\n";
    out << "    addq $72, %rsp\n";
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
    std::vector<SlotMeta> slot_meta(static_cast<size_t>(locals_count));
    std::map<size_t, int> target_depth;
    std::map<size_t, std::vector<SlotMeta>> target_meta;
    std::map<size_t, int> passed_depth;
    bool reachable = true;

    auto emit = [&body](const std::string& line) { body << "    " << line << "\n"; };
    auto label = [proto_index](size_t pc) {
        return ".L" + std::to_string(proto_index) + "_" + std::to_string(pc);
    };
    auto temp_address = [&](int depth) { return slot_address(locals_count + 1 + depth); };
    auto new_label = [this](const std::string& prefix) {
        return ".L" + prefix + std::to_string(label_counter++);
    };
    if (proto.name == "main" && proto.params.size() >= 2 && slot_meta.size() >= 2) {
        // the entry wrapper hands main VM-style arrays of strings (the
        // [count][capacity][elements] layout, not C strings)
        slot_meta[1].kind_value = SlotKind::StringArray;
        if (proto.params.size() >= 3) {
            slot_meta[2].kind_value = SlotKind::StringArray;
        }
    }
    auto fail = [&error_text, &proto](const std::string& message) {
        error_text = "native backend: " + message + " in function '" + proto.name + "'";
        return false;
    };

    // keep the simulated evaluation stack exact across jumps: every target must
    // be reached with one stack depth (and one value shape), never two
    auto record_target = [&](size_t target) {
        if (!reachable) {
            return true;
        }
        auto passed = passed_depth.find(target);
        if (passed != passed_depth.end()) {
            return passed->second == eval_depth;
        }
        auto found = target_depth.find(target);
        if (found != target_depth.end()) {
            if (found->second != eval_depth) {
                return false;
            }
            std::vector<SlotMeta>& snapshot = target_meta[target];
            for (int index = 0; index < eval_depth && index < static_cast<int>(snapshot.size()); index++) {
                if (snapshot[static_cast<size_t>(index)].kind_value != meta[static_cast<size_t>(index)].kind_value) {
                    snapshot[static_cast<size_t>(index)].kind_value = SlotKind::None;
                }
            }
            return true;
        }
        target_depth[target] = eval_depth;
        target_meta[target].assign(meta.begin(), meta.begin() + eval_depth);
        return true;
    };

    auto load_double = [&](int depth, const std::string& xmm) {
        SlotKind kind = meta[static_cast<size_t>(depth)].kind_value;
        if (kind == SlotKind::Float) {
            emit("movq " + temp_address(depth) + ", " + xmm);
        } else if (kind == SlotKind::Null) {
            emit("xorpd " + xmm + ", " + xmm);
        } else {
            emit("movq " + temp_address(depth) + ", %rax");
            emit("cvtsi2sdq %rax, " + xmm);
        }
    };

    auto load_int = [&](int depth, const std::string& reg) {
        if (meta[static_cast<size_t>(depth)].kind_value == SlotKind::Float) {
            emit("movq " + temp_address(depth) + ", %xmm0");
            emit("cvttsd2si %xmm0, " + reg);
        } else {
            emit("movq " + temp_address(depth) + ", " + reg);
        }
    };

    // vm truthiness: null/false/0/0.0/"" are false, NaN is true
    auto emit_condition_jump = [&](bool jump_if_true, size_t target) {
        SlotMeta& condition = meta[static_cast<size_t>(eval_depth)];
        std::string target_label = label(target);
        switch (condition.kind_value) {
            case SlotKind::String:
                emit("movq " + temp_address(eval_depth) + ", %rax");
                emit("cmpb $0, (%rax)");
                emit((jump_if_true ? "jne " : "je ") + target_label);
                break;
            case SlotKind::Float: {
                std::string skip = new_label("cond");
                emit("movq " + temp_address(eval_depth) + ", %xmm0");
                emit("xorpd %xmm1, %xmm1");
                emit("ucomisd %xmm1, %xmm0");
                if (jump_if_true) {
                    emit("jp " + target_label);
                    emit("jne " + target_label);
                } else {
                    emit("jp " + skip);
                    emit("je " + target_label);
                    body << skip << ":\n";
                }
                break;
            }
            case SlotKind::Null:
                if (!jump_if_true) {
                    emit("jmp " + target_label);
                }
                break;
            case SlotKind::Function:
                return fail("cannot branch on a function value");
            default:
                emit("movq " + temp_address(eval_depth) + ", %rax");
                emit("testq %rax, %rax");
                emit((jump_if_true ? "jne " : "je ") + target_label);
                break;
        }
        return true;
    };

    auto emit_print = [&](int depth, bool newline) {
        std::string suffix = newline ? "\n" : "";
        switch (meta[static_cast<size_t>(depth)].kind_value) {
            case SlotKind::String: {
                std::string format = intern_string("%s" + suffix);
                emit("leaq " + format + "(%rip), %rcx");
                emit("movq " + temp_address(depth) + ", %rdx");
                emit("xorl %eax, %eax");
                emit("call printf");
                break;
            }
            case SlotKind::Float: {
                std::string format = intern_string("%.15g" + suffix);
                emit("leaq " + format + "(%rip), %rcx");
                emit("movq " + temp_address(depth) + ", %xmm0");
                emit("movq %xmm0, %rdx");
                emit("movl $1, %eax");
                emit("call printf");
                break;
            }
            case SlotKind::Bool: {
                std::string true_label = intern_string("true" + suffix);
                std::string false_label = intern_string("false" + suffix);
                std::string print_label = new_label("boolprint");
                std::string false_branch = new_label("boolfalse");
                emit("movq " + temp_address(depth) + ", %rax");
                emit("testq %rax, %rax");
                emit("je " + false_branch);
                emit("leaq " + true_label + "(%rip), %rcx");
                emit("jmp " + print_label);
                body << false_branch << ":\n";
                emit("leaq " + false_label + "(%rip), %rcx");
                body << print_label << ":\n";
                emit("xorl %eax, %eax");
                emit("call printf");
                break;
            }
            case SlotKind::Null: {
                std::string text = intern_string("null" + suffix);
                emit("leaq " + text + "(%rip), %rcx");
                emit("xorl %eax, %eax");
                emit("call printf");
                break;
            }
            case SlotKind::Function:
                return fail("cannot print a function value");
            default: {
                std::string format = intern_string((meta[static_cast<size_t>(depth)].unsigned_value ? "%llu" : "%lld") + suffix);
                emit("leaq " + format + "(%rip), %rcx");
                emit("movq " + temp_address(depth) + ", %rdx");
                emit("xorl %eax, %eax");
                emit("call printf");
                break;
            }
        }
        return true;
    };

    for (size_t pc = 0; pc < proto.code.size(); pc++) {
        const Instruction& inst = proto.code[pc];
        auto recorded = target_depth.find(pc);
        if (recorded != target_depth.end()) {
            if (reachable && recorded->second != eval_depth) {
                return fail("inconsistent stack depth at a jump target");
            }
            eval_depth = recorded->second;
            std::vector<SlotMeta>& snapshot = target_meta[pc];
            for (int index = 0; index < eval_depth && index < static_cast<int>(snapshot.size()); index++) {
                meta[static_cast<size_t>(index)] = snapshot[static_cast<size_t>(index)];
            }
            reachable = true;
        }
        passed_depth[pc] = eval_depth;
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
                    SlotMeta constant_meta;
                    constant_meta.is_constant = true;
                    constant_meta.constant_value = static_cast<long long>(c.int_value);
                    meta[static_cast<size_t>(eval_depth)] = constant_meta;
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
            case OpCode::Null: {
                emit("movq $0, " + temp_address(eval_depth));
                SlotMeta m;
                m.kind_value = SlotKind::Null;
                meta[static_cast<size_t>(eval_depth)] = m;
                eval_depth++;
                break;
            }
            case OpCode::False:
            case OpCode::True: {
                emit("movq $" + std::string(inst.op == OpCode::True ? "1" : "0") + ", " + temp_address(eval_depth));
                SlotMeta m;
                m.kind_value = SlotKind::Bool;
                meta[static_cast<size_t>(eval_depth)] = m;
                eval_depth++;
                break;
            }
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
                if (inst.operand2 >= 0 && inst.operand2 < locals_count) {
                    local_meta = slot_meta[static_cast<size_t>(inst.operand2)];
                }
                meta[static_cast<size_t>(eval_depth)] = local_meta;
                eval_depth++;
                break;
            }
            case OpCode::SetLocal: {
                if (inst.operand != 0) {
                    return fail("closures are not supported");
                }
                SlotKind incoming = meta[static_cast<size_t>(eval_depth - 1)].kind_value;
                if (incoming == SlotKind::Function) {
                    return fail("function values cannot be stored in the native subset");
                }
                emit("movq " + temp_address(eval_depth - 1) + ", %rax");
                if (inst.operand2 >= 0 && inst.operand2 < locals_count) {
                    SlotMeta& stored = slot_meta[static_cast<size_t>(inst.operand2)];
                    const SlotMeta& stored_from = meta[static_cast<size_t>(eval_depth - 1)];
                    if (stored.kind_value == SlotKind::None) {
                        stored.kind_value = incoming;
                        stored.unsigned_value = stored_from.unsigned_value;
                    } else if (stored.kind_value != incoming) {
                        stored.kind_value = SlotKind::None;
                        stored.unsigned_value = false;
                    } else if (stored.unsigned_value != stored_from.unsigned_value) {
                        stored.unsigned_value = false;
                    }
                }
                emit("movq %rax, " + slot_address(inst.operand2));
                break;
            }
            case OpCode::GetGlobal: {
                std::string name = constant_string(proto, inst.operand);
                static const std::set<std::string> native_core = {
                    "__pow", "__log", "__exp", "__sin", "__cos", "__tan",
                    "__alloc", "__free", "__cstr", "__os", "syscall",
                    "__peek_i32", "__poke_i32", "__peek_i64", "__poke_i64",
                    "__peek_f32", "__poke_f32", "__peek_f64", "__poke_f64"
                };
                if (function_indices.count(name) || extern_symbols.count(name) ||
                    name == "__writeln" || name == "__write" || name == "__new_array" ||
                    native_core.count(name)) {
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
                SlotMeta left = meta[static_cast<size_t>(eval_depth)];
                SlotMeta right = meta[static_cast<size_t>(eval_depth + 1)];
                bool arithmetic_op = inst.op == OpCode::Add ||
                                     inst.op == OpCode::Sub ||
                                     inst.op == OpCode::Mul;
                if (left.kind_value == SlotKind::String || right.kind_value == SlotKind::String) {
                    return fail(arithmetic_op && inst.op == OpCode::Add
                        ? "string concatenation is not supported"
                        : "string arithmetic is not supported");
                }
                if (arithmetic_op &&
                    (left.kind_value == SlotKind::Float || right.kind_value == SlotKind::Float)) {
                    load_double(eval_depth, "%xmm0");
                    load_double(eval_depth + 1, "%xmm1");
                    emit(std::string(inst.op == OpCode::Add ? "addsd"
                                     : inst.op == OpCode::Sub ? "subsd" : "mulsd") + " %xmm1, %xmm0");
                    emit("movq %xmm0, " + temp_address(eval_depth));
                    SlotMeta m;
                    m.kind_value = SlotKind::Float;
                    meta[static_cast<size_t>(eval_depth)] = m;
                    eval_depth++;
                    break;
                }
                if (!arithmetic_op &&
                    (left.kind_value == SlotKind::Float || right.kind_value == SlotKind::Float)) {
                    load_int(eval_depth, "%rax");
                    load_int(eval_depth + 1, "%rcx");
                    emit(op_text + " %rcx, %rax");
                } else {
                    emit("movq " + temp_address(eval_depth) + ", %rax");
                    emit(op_text + " " + temp_address(eval_depth + 1) + ", %rax");
                }
                emit("movq %rax, " + temp_address(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = SlotMeta{};
                eval_depth++;
                break;
            }
            case OpCode::Shl:
            case OpCode::Shr: {
                eval_depth -= 2;
                if (meta[static_cast<size_t>(eval_depth)].kind_value == SlotKind::String ||
                    meta[static_cast<size_t>(eval_depth + 1)].kind_value == SlotKind::String) {
                    return fail("shifting a string is not supported");
                }
                load_int(eval_depth, "%rax");
                load_int(eval_depth + 1, "%rcx");
                emit(inst.op == OpCode::Shl ? "shlq %cl, %rax" : "sarq %cl, %rax");
                emit("movq %rax, " + temp_address(eval_depth));
                meta[static_cast<size_t>(eval_depth)] = SlotMeta{};
                eval_depth++;
                break;
            }
            case OpCode::Div:
            case OpCode::Mod: {
                eval_depth -= 2;
                SlotMeta left = meta[static_cast<size_t>(eval_depth)];
                SlotMeta right = meta[static_cast<size_t>(eval_depth + 1)];
                if (left.kind_value == SlotKind::String || right.kind_value == SlotKind::String) {
                    return fail("string division is not supported");
                }
                bool use_float = left.kind_value == SlotKind::Float ||
                                 right.kind_value == SlotKind::Float ||
                                 left.kind_value == SlotKind::Bool ||
                                 right.kind_value == SlotKind::Bool ||
                                 left.kind_value == SlotKind::Null ||
                                 right.kind_value == SlotKind::Null;
                if (use_float) {
                    load_double(eval_depth, "%xmm0");
                    load_double(eval_depth + 1, "%xmm1");
                    if (inst.op == OpCode::Mod) {
                        emit("call fmod");
                    } else {
                        emit("divsd %xmm1, %xmm0");
                    }
                    emit("movq %xmm0, " + temp_address(eval_depth));
                    SlotMeta m;
                    m.kind_value = SlotKind::Float;
                    meta[static_cast<size_t>(eval_depth)] = m;
                    eval_depth++;
                    break;
                }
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
            case OpCode::Pow: {
                eval_depth -= 2;
                load_double(eval_depth, "%xmm0");
                load_double(eval_depth + 1, "%xmm1");
                emit("call pow");
                emit("movq %xmm0, " + temp_address(eval_depth));
                SlotMeta m;
                m.kind_value = SlotKind::Float;
                meta[static_cast<size_t>(eval_depth)] = m;
                eval_depth++;
                break;
            }
            case OpCode::Neg:
                if (meta[static_cast<size_t>(eval_depth - 1)].kind_value == SlotKind::String) {
                    return fail("negating a string is not supported");
                }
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
                meta[static_cast<size_t>(eval_depth - 1)] = SlotMeta{};
                break;
            case OpCode::Not: {
                SlotMeta& operand = meta[static_cast<size_t>(eval_depth - 1)];
                if (operand.kind_value == SlotKind::String) {
                    emit("movq " + temp_address(eval_depth - 1) + ", %rax");
                    emit("cmpb $0, (%rax)");
                    emit("sete %al");
                    emit("movzbq %al, %rax");
                } else if (operand.kind_value == SlotKind::Float) {
                    emit("movq " + temp_address(eval_depth - 1) + ", %xmm0");
                    emit("xorpd %xmm1, %xmm1");
                    emit("ucomisd %xmm1, %xmm0");
                    emit("sete %al");
                    emit("setnp %cl");
                    emit("andb %cl, %al");
                    emit("movzbq %al, %rax");
                } else if (operand.kind_value == SlotKind::Null) {
                    emit("movq $1, %rax");
                } else {
                    emit("cmpq $0, " + temp_address(eval_depth - 1));
                    emit("sete %al");
                    emit("movzbq %al, %rax");
                }
                emit("movq %rax, " + temp_address(eval_depth - 1));
                SlotMeta m;
                m.kind_value = SlotKind::Bool;
                meta[static_cast<size_t>(eval_depth - 1)] = m;
                break;
            }
            case OpCode::BitNot: {
                SlotKind kind = meta[static_cast<size_t>(eval_depth - 1)].kind_value;
                if (kind == SlotKind::String) {
                    return fail("bitwise not of a string is not supported");
                }
                load_int(eval_depth - 1, "%rax");
                emit("notq %rax");
                emit("movq %rax, " + temp_address(eval_depth - 1));
                meta[static_cast<size_t>(eval_depth - 1)] = SlotMeta{};
                break;
            }
            case OpCode::Eq:
            case OpCode::Ne:
            case OpCode::Lt:
            case OpCode::Le:
            case OpCode::Gt:
            case OpCode::Ge: {
                eval_depth -= 2;
                SlotMeta left = meta[static_cast<size_t>(eval_depth)];
                SlotMeta right = meta[static_cast<size_t>(eval_depth + 1)];
                bool equality = inst.op == OpCode::Eq || inst.op == OpCode::Ne;
                if (left.kind_value == SlotKind::Function || right.kind_value == SlotKind::Function) {
                    return fail("cannot compare a function value");
                }
                if (left.kind_value == SlotKind::String || right.kind_value == SlotKind::String) {
                    if (left.kind_value == SlotKind::String && right.kind_value == SlotKind::String) {
                        emit("movq " + temp_address(eval_depth) + ", %rcx");
                        emit("movq " + temp_address(eval_depth + 1) + ", %rdx");
                        emit("call strcmp");
                        emit("cmpq $0, %rax");
                        const char* suffix = inst.op == OpCode::Eq ? "e"
                                           : inst.op == OpCode::Ne ? "ne"
                                           : inst.op == OpCode::Lt ? "l"
                                           : inst.op == OpCode::Le ? "le"
                                           : inst.op == OpCode::Gt ? "g" : "ge";
                        emit(std::string("set") + suffix + " %al");
                        emit("movzbq %al, %rax");
                    } else if (equality) {
                        emit("movq $" + std::string(inst.op == OpCode::Eq ? "0" : "1") + ", %rax");
                    } else {
                        return fail("ordering between a string and a non-string is not supported");
                    }
                } else if ((left.kind_value == SlotKind::Null || right.kind_value == SlotKind::Null) &&
                           equality) {
                    bool equal = left.kind_value == SlotKind::Null && right.kind_value == SlotKind::Null;
                    if (inst.op == OpCode::Ne) {
                        equal = !equal;
                    }
                    emit("movq $" + std::to_string(equal ? 1 : 0) + ", %rax");
                } else if (left.kind_value == SlotKind::Float || right.kind_value == SlotKind::Float ||
                           left.kind_value == SlotKind::Null || right.kind_value == SlotKind::Null) {
                    load_double(eval_depth, "%xmm0");
                    load_double(eval_depth + 1, "%xmm1");
                    emit("ucomisd %xmm1, %xmm0");
                    if (inst.op == OpCode::Eq) {
                        emit("sete %al");
                        emit("setnp %cl");
                        emit("andb %cl, %al");
                    } else if (inst.op == OpCode::Ne) {
                        emit("setne %al");
                        emit("setp %cl");
                        emit("orb %cl, %al");
                    } else if (inst.op == OpCode::Lt) {
                        emit("setb %al");
                        emit("setnp %cl");
                        emit("andb %cl, %al");
                    } else if (inst.op == OpCode::Le) {
                        emit("setbe %al");
                        emit("setnp %cl");
                        emit("andb %cl, %al");
                    } else if (inst.op == OpCode::Gt) {
                        emit("seta %al");
                    } else {
                        emit("setae %al");
                    }
                    emit("movzbq %al, %rax");
                } else {
                    const char* suffix = inst.op == OpCode::Eq ? "e"
                                       : inst.op == OpCode::Ne ? "ne"
                                       : inst.op == OpCode::Lt ? "l"
                                       : inst.op == OpCode::Le ? "le"
                                       : inst.op == OpCode::Gt ? "g" : "ge";
                    emit("movq " + temp_address(eval_depth) + ", %rax");
                    emit("cmpq " + temp_address(eval_depth + 1) + ", %rax");
                    emit(std::string("set") + suffix + " %al");
                    emit("movzbq %al, %rax");
                }
                emit("movq %rax, " + temp_address(eval_depth));
                SlotMeta m;
                m.kind_value = SlotKind::Bool;
                meta[static_cast<size_t>(eval_depth)] = m;
                eval_depth++;
                break;
            }
            case OpCode::Jump:
            case OpCode::Loop:
                if (!record_target(static_cast<size_t>(inst.operand))) {
                    return fail("inconsistent stack depth at a jump target");
                }
                emit("jmp " + label(static_cast<size_t>(inst.operand)));
                reachable = false;
                break;
            case OpCode::JumpIfFalse:
            case OpCode::JumpIfTrue: {
                eval_depth--;
                if (!emit_condition_jump(inst.op == OpCode::JumpIfTrue,
                                         static_cast<size_t>(inst.operand))) {
                    return false;
                }
                if (!record_target(static_cast<size_t>(inst.operand))) {
                    return fail("inconsistent stack depth at a jump target");
                }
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
                bool is_println = name == "__writeln" || name == "io.println" || name == "std.io.println";
                bool is_print = name == "__write" || name == "io.print" || name == "std.io.print";
                if (is_println || is_print) {
                    for (int index = 0; index < arg_count; index++) {
                        if (index > 0) {
                            std::string space = intern_string(" ");
                            emit("leaq " + space + "(%rip), %rcx");
                            emit("xorl %eax, %eax");
                            emit("call printf");
                        }
                        bool last = index + 1 == arg_count;
                        if (!emit_print(callee_index + 1 + index, is_println && last)) {
                            return false;
                        }
                    }
                    if (is_println && arg_count == 0) {
                        std::string newline = intern_string("\n");
                        emit("leaq " + newline + "(%rip), %rcx");
                        emit("xorl %eax, %eax");
                        emit("call printf");
                    }
                    emit("xorl %eax, %eax");
                    emit("movq %rax, " + temp_address(callee_index));
                    eval_depth = callee_index + 1;
                    SlotMeta result;
                    result.kind_value = SlotKind::Null;
                    meta[static_cast<size_t>(callee_index)] = result;
                    break;
                }
                auto external = extern_symbols.find(name);
                if (external != extern_symbols.end()) {
                    if (arg_count > 6) {
                        return fail("at most 6 external arguments are supported");
                    }
                    const ExternSignature& signature = extern_signatures[name];
                    if (signature.variadic) {
                        return fail("variadic external calls are not supported");
                    }
                    static const char* int_registers[4] = {"%rcx", "%rdx", "%r8", "%r9"};
                    static const char* float_registers[4] = {"%xmm0", "%xmm1", "%xmm2", "%xmm3"};
                    int int_used = 0;
                    int float_used = 0;
                    int stack_used = 0;
                    for (int index = 0; index < arg_count; index++) {
                        ExternType type;
                        if (index < static_cast<int>(signature.params.size())) {
                            type = signature.params[static_cast<size_t>(index)];
                        }
                        SlotMeta& argument = meta[static_cast<size_t>(callee_index + 1 + index)];
                        if (argument.kind_value == SlotKind::Function) {
                            return fail("function values cannot be passed to external functions");
                        }
                        if (type.kind == ExternType::Kind::Struct ||
                            type.kind == ExternType::Kind::Unsupported) {
                            return fail("struct arguments to external functions are not supported");
                        }
                        if (type.kind == ExternType::Kind::Float) {
                            if (float_used >= 4) {
                                return fail("at most 4 float external arguments are supported");
                            }
                            if (argument.kind_value == SlotKind::Float) {
                                emit("movq " + temp_address(callee_index + 1 + index) + ", %xmm0");
                            } else {
                                emit("movq " + temp_address(callee_index + 1 + index) + ", %rax");
                                emit("cvtsi2sdq %rax, %xmm0");
                            }
                            if (type.bits == 32) {
                                emit("cvtsd2ss %xmm0, %xmm0");
                            }
                            emit("movq %xmm0, " + std::string(float_registers[float_used]));
                            float_used++;
                        } else if (int_used < 4) {
                            emit("movq " + temp_address(callee_index + 1 + index) + ", " +
                                 int_registers[int_used]);
                            int_used++;
                        } else {
                            emit("movq " + temp_address(callee_index + 1 + index) + ", %rax");
                            emit("movq %rax, " + std::to_string(32 + 8 * stack_used) + "(%rsp)");
                            stack_used++;
                        }
                    }
                    emit("call " + external->second);
                    const ExternType& returned = signature.result;
                    SlotMeta result;
                    if (returned.kind == ExternType::Kind::Void) {
                        emit("xorl %eax, %eax");
                        result.kind_value = SlotKind::Null;
                    } else if (returned.kind == ExternType::Kind::Bool) {
                        emit("movzbq %al, %rax");
                        result.kind_value = SlotKind::Bool;
                    } else if (returned.kind == ExternType::Kind::Float) {
                        if (returned.bits == 32) {
                            emit("cvtss2sd %xmm0, %xmm0");
                        }
                        emit("movq %xmm0, %rax");
                        result.kind_value = SlotKind::Float;
                    } else if (returned.kind == ExternType::Kind::String) {
                        result.kind_value = SlotKind::String;
                    } else if (returned.kind == ExternType::Kind::Struct) {
                        return fail("struct returns from external functions are not supported");
                    } else if (returned.kind == ExternType::Kind::Int) {
                        if (returned.bits <= 8) {
                            emit(returned.is_signed ? "movsbq %al, %rax" : "movzbq %al, %rax");
                        } else if (returned.bits <= 16) {
                            emit(returned.is_signed ? "movswq %ax, %rax" : "movzwq %ax, %rax");
                        } else if (returned.bits <= 32) {
                            if (returned.is_signed) emit("movslq %eax, %rax");
                            else emit("movl %eax, %eax");
                        }
                    }
                    emit("movq %rax, " + temp_address(callee_index));
                    eval_depth = callee_index + 1;
                    meta[static_cast<size_t>(callee_index)] = result;
                    break;
                }
                static const std::map<std::string, std::string> double_functions = {
                    {"__pow", "pow"}, {"__log", "log"}, {"__exp", "exp"},
                    {"__sin", "sin"}, {"__cos", "cos"}, {"__tan", "tan"}
                };
                auto double_function = double_functions.find(name);
                if (double_function != double_functions.end()) {
                    if (arg_count > 4) {
                        return fail("too many arguments to " + name);
                    }
                    for (int index = 0; index < arg_count; index++) {
                        load_double(callee_index + 1 + index, "%xmm" + std::to_string(index));
                    }
                    emit("call " + double_function->second);
                    emit("movq %xmm0, " + temp_address(callee_index));
                    eval_depth = callee_index + 1;
                    SlotMeta m;
                    m.kind_value = SlotKind::Float;
                    meta[static_cast<size_t>(callee_index)] = m;
                    break;
                }
                if (name == "__alloc" || name == "__free") {
                    if (arg_count != 1) {
                        return fail(name + " needs one argument");
                    }
                    emit("movq " + temp_address(callee_index + 1) + ", %rcx");
                    emit("call " + std::string(name == "__alloc" ? "malloc" : "free"));
                    if (name == "__free") {
                        emit("xorl %eax, %eax");
                    }
                    emit("movq %rax, " + temp_address(callee_index));
                    eval_depth = callee_index + 1;
                    meta[static_cast<size_t>(callee_index)] = SlotMeta{};
                    break;
                }
                if (name == "__cstr") {
                    if (arg_count != 1) {
                        return fail("__cstr needs one argument");
                    }
                    emit("movq " + temp_address(callee_index + 1) + ", %rax");
                    emit("movq %rax, " + temp_address(callee_index));
                    eval_depth = callee_index + 1;
                    SlotMeta m;
                    m.kind_value = SlotKind::String;
                    meta[static_cast<size_t>(callee_index)] = m;
                    break;
                }
                if (name == "__os") {
                    std::string platform =
#if defined(_WIN32)
                        "windows";
#elif defined(__APPLE__)
                        "macos";
#else
                        "linux";
#endif
                    std::string platform_label = intern_string(platform);
                    emit("leaq " + platform_label + "(%rip), %rax");
                    emit("movq %rax, " + temp_address(callee_index));
                    eval_depth = callee_index + 1;
                    SlotMeta m;
                    m.kind_value = SlotKind::String;
                    meta[static_cast<size_t>(callee_index)] = m;
                    break;
                }
                if (name == "syscall") {
                    if (arg_count < 1 || !meta[static_cast<size_t>(callee_index + 1)].is_constant) {
                        return fail("the syscall number must be a constant in the native backend");
                    }
                    long long number = meta[static_cast<size_t>(callee_index + 1)].constant_value;
                    int supplied = arg_count - 1;
#if defined(_WIN32)
                    const char* symbol = nullptr;
                    int needed = 0;
                    switch (number) {
                        case 0: symbol = "_read"; needed = 3; break;
                        case 1: symbol = "_write"; needed = 3; break;
                        case 2: symbol = "_open"; needed = 3; break;
                        case 3: symbol = "_close"; needed = 1; break;
                        case 4: symbol = "_lseeki64"; needed = 3; break;
                        case 5: symbol = "_unlink"; needed = 1; break;
                        case 6: symbol = "_access"; needed = 2; break;
                        case 7: symbol = "_getcwd"; needed = 2; break;
                        case 8: symbol = "exit"; needed = 1; break;
                        default: return fail("unknown syscall number " + std::to_string(number));
                    }
                    static const char* argument_registers[4] = {"%rcx", "%rdx", "%r8", "%r9"};
                    for (int index = 0; index < needed && index < 4; index++) {
                        if (index < supplied) {
                            emit("movq " + temp_address(callee_index + 2 + index) + ", " +
                                 argument_registers[index]);
                        } else if (number == 2 && index == 2) {
                            emit("movq $420, %r8");
                        } else {
                            emit("xorl %eax, %eax");
                            emit("movq %rax, " + std::string(argument_registers[index]));
                        }
                    }
                    emit("call " + std::string(symbol));
#else
                    long long system_number = -1;
                    switch (number) {
                        case 0: system_number = 0; break;    // read
                        case 1: system_number = 1; break;    // write
                        case 2: system_number = 2; break;    // open
                        case 3: system_number = 3; break;    // close
                        case 4: system_number = 8; break;    // lseek
                        case 5: system_number = 87; break;   // unlink
                        case 6: system_number = 21; break;   // access
                        case 7: system_number = 79; break;   // getcwd
                        case 8: system_number = 231; break;  // exit_group
                        default: return fail("unknown syscall number " + std::to_string(number));
                    }
                    static const char* syscall_registers[6] = {"%rdi", "%rsi", "%rdx", "%r10", "%r8", "%r9"};
                    for (int index = 0; index < supplied && index < 6; index++) {
                        emit("movq " + temp_address(callee_index + 2 + index) + ", " +
                             syscall_registers[index]);
                    }
                    if (number == 2 && supplied < 3) {
                        emit("movq $420, %rdx");
                    }
                    emit("movq $" + std::to_string(system_number) + ", %rax");
                    emit("syscall");
#endif
                    emit("movq %rax, " + temp_address(callee_index));
                    eval_depth = callee_index + 1;
                    meta[static_cast<size_t>(callee_index)] = SlotMeta{};
                    break;
                }
                if (name == "__peek_i32" || name == "__peek_i64" || name == "__peek_f32" ||
                    name == "__peek_f64" || name == "__poke_i32" || name == "__poke_i64" ||
                    name == "__poke_f32" || name == "__poke_f64") {
                    bool is_poke = name.rfind("__poke", 0) == 0;
                    if (arg_count != (is_poke ? 3 : 2)) {
                        return fail(name + " expects " + (is_poke ? "3" : "2") + " arguments");
                    }
                    std::string width = name.substr(name.size() - 3);
                    emit("movq " + temp_address(callee_index + 1) + ", %rax");
                    emit("movq " + temp_address(callee_index + 2) + ", %rcx");
                    if (is_poke) {
                        std::string value_address = temp_address(callee_index + 3);
                        if (width == "i32") {
                            emit("movq " + value_address + ", %rdx");
                            emit("movl %edx, (%rax,%rcx)");
                        } else if (width == "i64") {
                            emit("movq " + value_address + ", %rdx");
                            emit("movq %rdx, (%rax,%rcx)");
                        } else if (width == "f32") {
                            emit("movq " + value_address + ", %xmm0");
                            emit("cvtsd2ss %xmm0, %xmm0");
                            emit("movss %xmm0, (%rax,%rcx)");
                        } else {
                            emit("movq " + value_address + ", %xmm0");
                            emit("movsd %xmm0, (%rax,%rcx)");
                        }
                        emit("xorl %eax, %eax");
                    } else if (width == "i32") {
                        emit("movslq (%rax,%rcx), %rax");
                    } else if (width == "i64") {
                        emit("movq (%rax,%rcx), %rax");
                    } else if (width == "f32") {
                        emit("movss (%rax,%rcx), %xmm0");
                        emit("cvtss2sd %xmm0, %xmm0");
                        emit("movq %xmm0, %rax");
                    } else {
                        emit("movsd (%rax,%rcx), %xmm0");
                        emit("movq %xmm0, %rax");
                    }
                    emit("movq %rax, " + temp_address(callee_index));
                    eval_depth = callee_index + 1;
                    SlotMeta m;
                    if (width == "f32" || width == "f64") {
                        m.kind_value = SlotKind::Float;
                    }
                    meta[static_cast<size_t>(callee_index)] = m;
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
                    SlotKind kind = meta[static_cast<size_t>(callee_index + 1 + index)].kind_value;
                    if (kind == SlotKind::Float) {
                        return fail("float arguments to user functions are not supported");
                    }
                    if (kind == SlotKind::Function) {
                        return fail("function values cannot be passed as arguments");
                    }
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
                SlotMeta& operand = meta[static_cast<size_t>(eval_depth - 1)];
                bool operand_float = operand.kind_value == SlotKind::Float;
                bool operand_string = operand.kind_value == SlotKind::String;
                bool target_float = base == "f32" || base == "f64" || base == "f16";
                bool target_bool = base == "bool";
                bool target_string = base == "string" || base == "char";
                if (base == "i128" || base == "u128") {
                    return fail("128-bit integers are not supported");
                }
                if (target_string && !operand_string) {
                    return fail("casting to string is not supported");
                }
                if (operand_string && !target_string && !target_bool) {
                    return fail("casting a string to a number is not supported");
                }
                emit("movq " + temp_address(eval_depth - 1) + ", %rax");
                if (target_float) {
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
                    SlotMeta m;
                    m.kind_value = SlotKind::Float;
                    meta[static_cast<size_t>(eval_depth - 1)] = m;
                    emit("movq %rax, " + temp_address(eval_depth - 1));
                    break;
                }
                if (target_bool && operand_string) {
                    emit("cmpb $0, (%rax)");
                    emit("setne %al");
                    emit("movzbq %al, %rax");
                    SlotMeta m;
                    m.kind_value = SlotKind::Bool;
                    meta[static_cast<size_t>(eval_depth - 1)] = m;
                    emit("movq %rax, " + temp_address(eval_depth - 1));
                    break;
                }
                if (operand_float) {
                    emit("movq %rax, %xmm0");
                    emit("cvttsd2si %xmm0, %rax");
                }
                SlotMeta m;
                if (base == "bool") {
                    m.kind_value = SlotKind::Bool;
                } else if (target_string) {
                    m.kind_value = SlotKind::String;
                }
                m.unsigned_value = base == "u64";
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
                meta[static_cast<size_t>(eval_depth - 1)] = m;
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
            case OpCode::GetField: {
                // in the native subset the only field-like value is Length:
                // arrays are [count][capacity][elements...] and strings are C strings
                if (meta[static_cast<size_t>(eval_depth - 1)].kind_value == SlotKind::String) {
                    emit("movq " + temp_address(eval_depth - 1) + ", %rcx");
                    emit("call strlen");
                } else {
                    emit("movq " + temp_address(eval_depth - 1) + ", %rax");
                    emit("movq 0(%rax), %rax");
                }
                emit("movq %rax, " + temp_address(eval_depth - 1));
                meta[static_cast<size_t>(eval_depth - 1)] = SlotMeta{};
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
                SlotMeta result;
                if (meta[static_cast<size_t>(eval_depth)].kind_value == SlotKind::String ||
                    meta[static_cast<size_t>(eval_depth)].kind_value == SlotKind::StringArray) {
                    // indexing a string, or an array the backend knows holds strings
                    result.kind_value = SlotKind::String;
                }
                meta[static_cast<size_t>(eval_depth)] = result;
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
                meta[static_cast<size_t>(eval_depth)] = meta[static_cast<size_t>(eval_depth + 2)];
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
                reachable = false;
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
